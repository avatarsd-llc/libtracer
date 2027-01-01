/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief A `:subscribers[]` append answers its entry's identity, a duplicate append is
 *        idempotent, and an address that carries a generation names that one entry
 *        (RFC-0030 §9.7, #1932).
 *
 * Driven at the terminus: frames are injected on in-memory links and the replies decoded.
 *
 *   - an append's RESULT is one 8-byte VALUE, the u32 slot then the u32 generation;
 *   - a retry after a lost reply answers the same identity and adds no second edge, while a
 *     different delivery policy replaces the entry in its slot (RFC-0021 Amendment 3 rule 7);
 *   - two appends racing from two receive contexts each get their own identity, and each one's
 *     retry gets it again;
 *   - a clear, a replace and a read that carry a generation reach the entry only while it
 *     holds the slot, and answer not_found once it was cleared or the slot reused;
 *   - a generation on any other field names nothing, and a malformed one is refused.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/error.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/pair.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::testing::b_fwd;
using tr::testing::check;
using tr::testing::make_value;
using tr::wire::err_t;
using tr::wire::opt_t;
using tr::wire::pair_t;
using tr::wire::type_t;

using bytes_t = std::vector<std::byte>;

// --- wire builders ---------------------------------------------------------------------------

void append(bytes_t& dst, const bytes_t& src) { dst.insert(dst.end(), src.begin(), src.end()); }

bytes_t b_name(std::string_view s) {
    bytes_t out;
    tr::wire::emit_name(out, s);
    return out;
}

bytes_t b_path(std::initializer_list<std::string_view> segs) {
    bytes_t body;
    for (std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

bytes_t b_value(std::uint32_t v, std::size_t width) {
    bytes_t raw(width);
    tr::detail::store_le(std::span<std::byte>(raw), std::uint64_t{v}, width);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief One FIELD level: NAME, then the given VALUEs, each `(value, width)`. */
bytes_t b_field(std::string_view name,
                std::initializer_list<std::pair<std::uint32_t, std::size_t>> values) {
    bytes_t body = b_name(name);
    for (const auto& [v, w] : values) append(body, b_value(v, w));
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

constexpr std::uint32_t kElement = 1;

/** @brief `:subscribers[]`. */
bytes_t f_append() { return b_field("subscribers", {{kElement, 1}}); }
/** @brief `:subscribers[N]`. */
bytes_t f_slot(std::uint32_t n) { return b_field("subscribers", {{n, 4}, {kElement, 1}}); }
/** @brief `:subscribers[N]` naming the entry of generation @p g. */
bytes_t f_entry(std::uint32_t n, std::uint32_t g) {
    return b_field("subscribers", {{n, 4}, {g, 4}, {kElement, 1}});
}

/** @brief SUBSCRIBER{ [PATH target] [, SETTINGS{ NAME "delivery_policy" VALUE u16 }] }. */
bytes_t b_subscriber(const bytes_t& target, std::uint16_t policy = 0) {
    bytes_t body = target;
    if (policy != 0) {
        bytes_t qos = b_name("delivery_policy");
        append(qos, b_value(policy, 2));
        bytes_t settings;
        tr::wire::emit_tlv(settings, type_t::SETTINGS, opt_t{.pl = true}, qos);
        append(body, settings);
    }
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

/** @brief The eviction sentinel: an empty STATUS. */
bytes_t b_clear() { return {std::byte{0x09}, std::byte{0}, std::byte{0}, std::byte{0}}; }

// --- an in-memory link -------------------------------------------------------------------------

class fake_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        const std::lock_guard lock(m_);
        sent_.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        const std::lock_guard lock(m_);
        bytes_t flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        sent_.push_back(std::move(flat));
    }
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    std::vector<bytes_t> drain() {
        const std::lock_guard lock(m_);
        return std::exchange(sent_, {});
    }

   private:
    std::mutex m_;
    std::vector<bytes_t> sent_;
};

// --- reply decoding ----------------------------------------------------------------------------

/** @brief What one REPLY said: RESULT or an error code, and the RESULT's payload. */
struct answer_t {
    bool replied = false;
    bool ok = false;
    std::uint16_t error = 0;
    std::optional<pair_t> identity;  ///< an 8-byte VALUE payload
    type_t payload_type{};           ///< the RESULT payload's type, if any
    std::size_t deliveries = 0;      ///< FWD{WRITE} frames seen beside the reply
};

/** @brief Decode the frames @p link sent: its one REPLY and any deliveries. */
answer_t answer_of(fake_link_t& link) {
    answer_t a;
    for (const bytes_t& f : link.drain()) {
        const auto d = tr::wire::decode(f);
        if (!d || d->type != type_t::FWD || d->children.empty()) continue;
        const auto op = std::to_integer<std::uint8_t>(d->children[0].payload[0]);
        if (op == static_cast<std::uint8_t>(fwd_op_t::WRITE)) {
            ++a.deliveries;
            continue;
        }
        if (op != static_cast<std::uint8_t>(fwd_op_t::REPLY) || d->children.size() < 4) continue;
        a.replied = true;
        a.ok = std::to_integer<std::uint8_t>(d->children[3].payload[0]) ==
               static_cast<std::uint8_t>(tr::graph::reply_kind_t::RESULT);
        if (d->children.size() < 5) continue;
        const tr::wire::tlv_t& p = d->children[4];
        a.payload_type = p.type;
        if (a.ok && p.type == type_t::VALUE && p.payload.size() == tr::wire::kPairBytes)
            a.identity = tr::wire::pair_load_le(p.payload);
        if (!a.ok && p.type == type_t::STATUS && !p.children.empty() &&
            !p.children[0].children.empty())
            a.error = tr::detail::load_le<std::uint16_t>(p.children[0].children[0].payload);
    }
    return a;
}

constexpr std::uint16_t code(err_t e) { return static_cast<std::uint16_t>(e); }

/** @brief The REPLY among the frames @p link sent, as sent; empty when there was none. */
bytes_t reply_frame(fake_link_t& link) {
    for (bytes_t& f : link.drain()) {
        const auto d = tr::wire::decode(f);
        if (d && d->type == type_t::FWD && !d->children.empty() &&
            std::to_integer<std::uint8_t>(d->children[0].payload[0]) ==
                static_cast<std::uint8_t>(fwd_op_t::REPLY))
            return std::move(f);
    }
    return {};
}

/** @brief Print @p b as one hex line, so a vector that disagrees shows the bytes it should hold. */
void print_hex(const char* what, const bytes_t& b) {
    std::printf("    %s: ", what);
    for (const std::byte x : b) std::printf("%02X", std::to_integer<unsigned>(x));
    std::printf("\n");
}

/** @brief A node with one producer `/sensor/temp` and two links, `a` and `b`. */
struct node_t {
    graph_t graph;
    fwd_router_t router{graph};
    fake_link_t a;
    fake_link_t b;
    tr::graph::vertex_handle_t temp =
        graph.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    node_t() {
        (void)router.attach_link("a", a);
        (void)router.attach_link("b", b);
    }
    /** @brief "Subscribe me" over @p link from the return route `/<from>`: a record with no
     *         PATH, whose target is that address (RFC-0021 Amendment 2 rule 2). */
    answer_t subscribe(fake_link_t& link, std::string_view from, std::uint16_t policy = 0) {
        link.inject(b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({from}), f_append(),
                          b_subscriber({}, policy)));
        return answer_of(link);
    }
    /** @brief One op on `/sensor/temp` with @p field over @p link from `/<from>`. */
    answer_t op(fake_link_t& link, fwd_op_t o, const bytes_t& field, const bytes_t& payload = {},
                std::string_view from = "c") {
        link.inject(b_fwd(o, b_path({"sensor", "temp"}), b_path({from}), field, payload));
        return answer_of(link);
    }
    /** @brief Write once and count the deliveries each link got. */
    std::pair<std::size_t, std::size_t> publish(std::uint32_t v) {
        (void)graph.write(temp, make_value(b_value(v, 4)));
        return {answer_of(a).deliveries, answer_of(b).deliveries};
    }
};

// --- tests -------------------------------------------------------------------------------------

void test_append_answers_its_identity() {
    std::printf("an append answers its entry's slot and generation\n");
    node_t n;
    const answer_t first = n.subscribe(n.a, "x");
    check(first.ok && first.identity.has_value(), "  RESULT carries an 8-byte VALUE");
    check(first.identity && first.identity->index == 0 && first.identity->generation != 0,
          "  first entry: slot 0, a non-zero generation");
    const answer_t second = n.subscribe(n.a, "y");
    check(second.identity && second.identity->index == 1, "  a second target takes slot 1");
    check(first.identity && second.identity &&
              second.identity->generation != first.identity->generation,
          "  and its own generation");
    check(n.publish(7).first == 2, "  both edges deliver");
}

void test_retry_is_idempotent() {
    std::printf("a retry after a lost reply answers the same entry and adds no edge\n");
    node_t n;
    const answer_t first = n.subscribe(n.a, "x");
    const answer_t retry = n.subscribe(n.a, "x");  // the reply to `first` was "lost"
    check(retry.ok && retry.identity && first.identity &&
              retry.identity->index == first.identity->index &&
              retry.identity->generation == first.identity->generation,
          "  the retry answers the same slot and generation");
    check(n.publish(1).first == 1, "  one delivery per write, not two");
    // One target has one entry: another delivery policy takes the slot over.
    const answer_t other = n.subscribe(n.a, "x", /*policy=*/0x0001);
    check(other.identity && first.identity && other.identity->index == first.identity->index &&
              other.identity->generation != first.identity->generation,
          "  a different delivery policy replaces the entry in its slot");
    check(n.publish(2).first == 1, "  and one delivery per write remains");
    // The same route over another link is another subscription.
    const answer_t elsewhere = n.subscribe(n.b, "x");
    check(elsewhere.identity && elsewhere.identity->index == 1, "  another link is a new entry");
}

void test_concurrent_appenders_each_get_their_own() {
    std::printf("two appends racing from two receive contexts each resolve to their own\n");
    constexpr int kRounds = 64;
    int distinct = 0;
    int retried = 0;
    for (int round = 0; round < kRounds; ++round) {
        node_t n;
        answer_t ra;
        answer_t rb;
        {
            std::thread ta([&] { ra = n.subscribe(n.a, "x"); });
            std::thread tb([&] { rb = n.subscribe(n.b, "y"); });
            ta.join();
            tb.join();
        }
        if (ra.identity && rb.identity && ra.identity->index != rb.identity->index &&
            ra.identity->generation != rb.identity->generation)
            ++distinct;
        // Each appender's lost reply, retried concurrently, finds its own entry again.
        answer_t ra2;
        answer_t rb2;
        {
            std::thread ta([&] { ra2 = n.subscribe(n.a, "x"); });
            std::thread tb([&] { rb2 = n.subscribe(n.b, "y"); });
            ta.join();
            tb.join();
        }
        if (ra.identity && ra2.identity && rb.identity && rb2.identity &&
            ra2.identity->index == ra.identity->index &&
            ra2.identity->generation == ra.identity->generation &&
            rb2.identity->index == rb.identity->index &&
            rb2.identity->generation == rb.identity->generation &&
            n.publish(static_cast<std::uint32_t>(round)) ==
                std::pair<std::size_t, std::size_t>{1, 1})
            ++retried;
    }
    check(distinct == kRounds, "  every round: two slots, two generations");
    check(retried == kRounds, "  every round: each retry answers its own entry, one edge each");
}

void test_identical_appends_racing_land_once() {
    std::printf("the same append racing from two contexts on one link lands as one entry\n");
    constexpr int kRounds = 64;
    static const std::vector<std::string> kLinks{"a"};
    const bytes_t sub = b_subscriber({});
    const bytes_t route = b_path({"x"});
    int once = 0;
    for (int round = 0; round < kRounds; ++round) {
        graph_t g;
        tr::testing::name_test_links(g, kLinks);
        const tr::graph::vertex_handle_t p =
            g.register_vertex(*path_t::parse("/p"), role_t::STORED_VALUE);
        tr::graph::subscriber_entry_t e1;
        tr::graph::subscriber_entry_t e2;
        tr::graph::result_t<void> r1;
        tr::graph::result_t<void> r2;
        const tr::graph::link_pair_t a = tr::testing::test_link(g, "a");  // made before the race
        const auto append_once = [&](tr::graph::result_t<void>& r,
                                     tr::graph::subscriber_entry_t& e) {
            r = g.subscribe_wire(p, make_value(sub), make_value(route), "a", {}, "a", {}, a, &e);
        };
        {
            std::thread t1([&] { append_once(r1, e1); });
            std::thread t2([&] { append_once(r2, e2); });
            t1.join();
            t2.join();
        }
        if (r1 && r2 && e1.slot == e2.slot && e1.generation == e2.generation &&
            tr::testing::evict_test_link(g, "a") == 1)
            ++once;
    }
    check(once == kRounds, "  every round: one entry, and both appends answer it");
}

void test_removal_by_identity() {
    std::printf("a clear that carries a generation removes that entry only\n");
    node_t n;
    const pair_t id = *n.subscribe(n.a, "x").identity;
    const answer_t wrong =
        n.op(n.a, fwd_op_t::WRITE, f_entry(id.index, id.generation + 1), b_clear());
    check(!wrong.ok && wrong.error == code(err_t::PATH_NOT_FOUND),
          "  another generation: not_found");
    check(n.publish(1).first == 1, "  and the edge still delivers");
    const answer_t right = n.op(n.a, fwd_op_t::WRITE, f_entry(id.index, id.generation), b_clear());
    check(right.ok, "  its own generation: cleared");
    check(n.publish(2).first == 0, "  nothing delivers");
    // The slot is reused; the old identity no longer reaches it.
    const pair_t next = *n.subscribe(n.a, "y").identity;
    check(next.index == id.index && next.generation != id.generation,
          "  a new append reuses the slot under a new generation");
    const answer_t stale = n.op(n.a, fwd_op_t::WRITE, f_entry(id.index, id.generation), b_clear());
    check(!stale.ok && stale.error == code(err_t::PATH_NOT_FOUND), "  the old identity: not_found");
    check(n.publish(3).first == 1, "  and the new entry still delivers");
}

void test_generation_names_the_entry_for_every_verb() {
    std::printf("read, replace and clear all resolve a generation the same way\n");
    node_t n;
    const pair_t id = *n.subscribe(n.a, "x").identity;
    const pair_t off{.index = id.index, .generation = id.generation + 1};

    const answer_t read_off = n.op(n.a, fwd_op_t::READ, f_entry(off.index, off.generation));
    check(!read_off.ok && read_off.error == code(err_t::PATH_NOT_FOUND), "  read, mismatch");
    const answer_t read_on = n.op(n.a, fwd_op_t::READ, f_entry(id.index, id.generation));
    check(read_on.ok && read_on.payload_type == type_t::SUBSCRIBER, "  read, match: the record");

    const bytes_t replacement = b_subscriber({});
    const answer_t rep_off =
        n.op(n.a, fwd_op_t::WRITE, f_entry(off.index, off.generation), replacement);
    check(!rep_off.ok && rep_off.error == code(err_t::PATH_NOT_FOUND), "  replace, mismatch");
    const answer_t rep_on =
        n.op(n.a, fwd_op_t::WRITE, f_entry(id.index, id.generation), replacement);
    check(rep_on.ok && rep_on.identity && rep_on.identity->index == id.index &&
              rep_on.identity->generation != id.generation,
          "  replace, match: answers the slot and the new entry's generation");
    const pair_t fresh = rep_on.identity.value_or(pair_t{});
    const answer_t read_new = n.op(n.a, fwd_op_t::READ, f_entry(fresh.index, fresh.generation));
    check(read_new.ok && read_new.payload_type == type_t::SUBSCRIBER,
          "  the new generation names the replacement");

    // The replace installed a new entry: the old generation names nothing now, for every verb.
    const answer_t read_old = n.op(n.a, fwd_op_t::READ, f_entry(id.index, id.generation));
    check(!read_old.ok && read_old.error == code(err_t::PATH_NOT_FOUND),
          "  read of the replaced entry: not_found");
    const answer_t clear_old =
        n.op(n.a, fwd_op_t::WRITE, f_entry(id.index, id.generation), b_clear());
    check(!clear_old.ok && clear_old.error == code(err_t::PATH_NOT_FOUND),
          "  clear of the replaced entry: not_found");
    const answer_t read_slot = n.op(n.a, fwd_op_t::READ, f_slot(id.index));
    check(read_slot.ok && read_slot.payload_type == type_t::SUBSCRIBER,
          "  the slot itself still holds the replacement");
    const answer_t clear_new =
        n.op(n.a, fwd_op_t::WRITE, f_entry(fresh.index, fresh.generation), b_clear());
    check(clear_new.ok && !clear_new.identity, "  a clear by the new generation: the empty result");
}

void test_generation_zero_names_nothing() {
    std::printf("generation 0 is never minted, so it names nothing, not an owner's edge\n");
    node_t n;
    (void)n.graph.register_vertex(*path_t::parse("/sensor/copy"), role_t::STORED_VALUE);
    check(n.graph.subscribe(*path_t::parse("/sensor/temp"), *path_t::parse("/sensor/copy"))
              .has_value(),
          "  an owner's local edge, which has no cold half, in slot 0");
    const answer_t read = n.op(n.a, fwd_op_t::READ, f_entry(0, 0));
    check(!read.ok && read.error == code(err_t::PATH_NOT_FOUND), "  read with 0: not_found");
    const answer_t clear = n.op(n.a, fwd_op_t::WRITE, f_entry(0, 0), b_clear());
    check(!clear.ok && clear.error == code(err_t::PATH_NOT_FOUND), "  clear with 0: not_found");
    check(n.publish(1) == std::pair<std::size_t, std::size_t>{0, 0} &&
              n.graph.read(*path_t::parse("/sensor/copy")).has_value(),
          "  the owner's edge still delivers");
}

void test_generation_on_another_field_names_nothing() {
    std::printf("a generation on any field but :subscribers names nothing\n");
    node_t n;
    const answer_t plain = n.op(n.a, fwd_op_t::READ, b_field("acl", {{0, 4}, {kElement, 1}}));
    check(!plain.ok && plain.error == code(err_t::SCHEMA_NOT_FOUND),
          "  :acl[0] without one: schema not found");
    const answer_t with =
        n.op(n.a, fwd_op_t::READ, b_field("acl", {{0, 4}, {1, 4}, {kElement, 1}}));
    check(!with.ok && with.error == code(err_t::PATH_NOT_FOUND), "  :acl[0] with one: not_found");
    // The range check runs at the decode, before any field is looked up: an index no slot can
    // take names nothing on any field.
    const answer_t far = n.op(n.a, fwd_op_t::READ, b_field("acl", {{70000u, 4}, {kElement, 1}}));
    check(!far.ok && far.error == code(err_t::PATH_NOT_FOUND), "  :acl[70000]: not_found");
}

void test_index_outside_the_slot_range_names_nothing() {
    std::printf("an index outside the slot range names no entry\n");
    node_t n;
    (void)n.subscribe(n.a, "x");  // slot 0, which 0x10000's low 16 bits would spell
    const answer_t read =
        n.op(n.a, fwd_op_t::READ, b_field("subscribers", {{0x10000u, 4}, {kElement, 1}}));
    check(!read.ok && read.error == code(err_t::PATH_NOT_FOUND), "  read [0x10000]: not_found");
    const answer_t wide =
        n.op(n.a, fwd_op_t::READ, b_field("subscribers", {{0u, 8}, {kElement, 1}}));
    check(!wide.ok && wide.error == code(err_t::PATH_NOT_FOUND),
          "  an index wider than its u32 names no slot either");
    const answer_t clear = n.op(n.a, fwd_op_t::WRITE,
                                b_field("subscribers", {{0x10000u, 4}, {kElement, 1}}), b_clear());
    check(!clear.ok && clear.error == code(err_t::PATH_NOT_FOUND), "  clear [0x10000]: not_found");
    check(n.publish(1) == std::pair<std::size_t, std::size_t>{1, 0}, "  and slot 0 still delivers");
}

void test_generation_of_another_width_is_malformed() {
    std::printf("a generation VALUE that is not 4 bytes is malformed\n");
    node_t n;
    const pair_t id = *n.subscribe(n.a, "x").identity;
    for (const std::size_t width : {std::size_t{1}, std::size_t{2}, std::size_t{8}}) {
        const answer_t r =
            n.op(n.a, fwd_op_t::READ,
                 b_field("subscribers", {{id.index, 4}, {id.generation, width}, {kElement, 1}}));
        check(!r.ok && r.error == code(err_t::PATH_INVALID), "  a generation of another width");
    }
}

void test_malformed_generation_is_refused() {
    std::printf("a generation outside one ELEMENT index is malformed\n");
    node_t n;
    (void)n.subscribe(n.a, "x");
    const answer_t wildcard =
        n.op(n.a, fwd_op_t::READ, b_field("subscribers", {{0, 4}, {1, 4}, {2, 1}}));
    check(!wildcard.ok && wildcard.error == code(err_t::PATH_INVALID), "  with WILDCARD");
    const answer_t four =
        n.op(n.a, fwd_op_t::READ, b_field("subscribers", {{0, 4}, {1, 4}, {1, 4}, {kElement, 1}}));
    check(!four.ok && four.error == code(err_t::PATH_INVALID), "  a fourth VALUE");
    // Two levels, each naming an entry: one selector names at most one.
    bytes_t body = b_name("subscribers");
    for (const auto& [v, w] : {std::pair{0u, std::size_t{4}}, {1u, 4}, {kElement, 1}})
        append(body, b_value(v, w));
    append(body, b_name("x"));
    for (const auto& [v, w] : {std::pair{0u, std::size_t{4}}, {1u, 4}, {kElement, 1}})
        append(body, b_value(v, w));
    bytes_t twice;
    tr::wire::emit_tlv(twice, type_t::FIELD, opt_t{.pl = true}, body);
    const answer_t two = n.op(n.a, fwd_op_t::READ, twice);
    check(!two.ok && two.error == code(err_t::PATH_INVALID), "  a second generation");
}

/**
 * @brief The three RFC-0030 §9.7 vectors are the reference's own bytes: the append request,
 *        the REPLY it draws, and the `[N]` selector that carries the generation it answered.
 */
void test_conformance_vectors() {
    std::printf("the RFC-0030 §9.7 vectors, against the reference implementation\n");
    node_t n;
    // Its target is a vertex of the producer: the PATH is read in the producer's frame.
    const auto x = n.graph.register_vertex(*path_t::parse("/x"), role_t::STORED_VALUE);
    const bytes_t request = tr::testing::vector_bytes("subscriber/append-idempotent");
    const bytes_t built = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"x"}),
                                f_append(), b_subscriber(b_path({"x"})));
    check(request == built, "  append-idempotent: an append of SUBSCRIBER{/x} from /x");
    if (request != built) print_hex("built", built);

    n.a.inject(request);
    const bytes_t reply = reply_frame(n.a);
    const bytes_t want = tr::testing::vector_bytes("subscriber/append-returns-identity");
    check(reply == want, "  append-returns-identity: the terminus's REPLY to it");
    if (reply != want) print_hex("reply", reply);
    n.a.inject(request);
    check(reply_frame(n.a) == reply, "  the same append again answers the same bytes");
    check(n.graph.own_subs(n.temp) == 1, "  and installs no second edge");
    check(n.publish(1).first == 0 && n.graph.read(x).has_value(),
          "  a write lands in /x, and nothing goes over the link");

    const auto d = tr::wire::decode(reply);
    const bool has_id = d && d->children.size() >= 5 && d->children[4].type == type_t::VALUE &&
                        d->children[4].payload.size() == tr::wire::kPairBytes;
    check(has_id, "  the REPLY's payload is one 8-byte VALUE");
    if (!has_id) return;
    const pair_t id = tr::wire::pair_load_le(d->children[4].payload);
    const bytes_t field = tr::testing::vector_bytes("field/element-generation");
    const bytes_t entry = f_entry(id.index, id.generation);
    check(field == entry, "  element-generation: :subscribers[slot] carrying that generation");
    if (field != entry) print_hex("entry", entry);
    const answer_t read = n.op(n.a, fwd_op_t::READ, field);
    check(read.ok && read.payload_type == type_t::SUBSCRIBER, "  it reads the entry");
    const answer_t clear = n.op(n.a, fwd_op_t::WRITE, field, b_clear());
    check(clear.ok, "  it clears the entry");
    const answer_t again = n.op(n.a, fwd_op_t::READ, field);
    check(!again.ok && again.error == code(err_t::PATH_NOT_FOUND), "  and then names nothing");
}

}  // namespace

int main() {
    test_append_answers_its_identity();
    test_retry_is_idempotent();
    test_concurrent_appenders_each_get_their_own();
    test_identical_appends_racing_land_once();
    test_removal_by_identity();
    test_generation_names_the_entry_for_every_verb();
    test_generation_zero_names_nothing();
    test_index_outside_the_slot_range_names_nothing();
    test_generation_of_another_width_is_malformed();
    test_generation_on_another_field_names_nothing();
    test_malformed_generation_is_refused();
    test_conformance_vectors();
    return tr::testing::summary("subscriber_identity");
}
