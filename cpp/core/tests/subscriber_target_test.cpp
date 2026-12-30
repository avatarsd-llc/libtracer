/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief What a subscription's target is, and how long the subscription lives (RFC-0021
 *        Amendments 2 and 3, #3517, #3460).
 *
 * Driven at the terminus with the `subscriber/` vectors' own bytes: frames are injected on
 * in-memory links and the replies and deliveries decoded.
 *
 *   - a `PATH` is a place on the producer, whoever wrote it: a vertex of it, or nothing;
 *   - one target has one entry, whoever wrote it, and a changed policy replaces it in its slot;
 *   - a permanent entry outlives the connection in its path, a temporary one does not, and an
 *     entry into a vertex of the producer outlives them all;
 *   - a peer with no lasting name takes no permanent entry.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
using tr::net::peer_handle_t;
using tr::net::transport_t;
using tr::testing::b_fwd;
using tr::testing::check;
using tr::testing::make_value;
using tr::testing::vector_bytes;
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
    ~fake_link_t() = default;
    void send(std::span<const std::byte> frame) override {
        const std::lock_guard lock(m_);
        if (up_) sent_.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        const std::lock_guard lock(m_);
        bytes_t flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        if (up_) sent_.push_back(std::move(flat));
    }
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    /** @brief The connection closes: what is sent from here on is lost, as on a real link. */
    void close() {
        up_ = false;
        notify_down();
    }
    /** @brief The same link is connected again. */
    void open() {
        up_ = true;
        notify_up();
    }
    [[nodiscard]] bool link_up() const noexcept override { return up_; }
    std::vector<bytes_t> drain() {
        const std::lock_guard lock(m_);
        return std::exchange(sent_, {});
    }

   private:
    std::atomic<bool> up_{true};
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
    bytes_t delivered_to{};          ///< the last delivery's `dst` body
    bytes_t payload{};               ///< the RESULT payload, a whole TLV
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
            a.delivered_to.assign(d->children[1].payload.begin(), d->children[1].payload.end());
            continue;
        }
        if (op != static_cast<std::uint8_t>(fwd_op_t::REPLY) || d->children.size() < 4) continue;
        a.replied = true;
        a.ok = std::to_integer<std::uint8_t>(d->children[3].payload[0]) ==
               static_cast<std::uint8_t>(tr::graph::reply_kind_t::RESULT);
        if (d->children.size() < 5) continue;
        const tr::wire::tlv_t& p = d->children[4];
        a.payload_type = p.type;
        a.payload = tr::wire::encode(p);
        if (a.ok && p.type == type_t::VALUE && p.payload.size() == tr::wire::kPairBytes)
            a.identity = tr::wire::pair_load_le(p.payload);
        if (!a.ok && p.type == type_t::STATUS && !p.children.empty() &&
            !p.children[0].children.empty())
            a.error = tr::detail::load_le<std::uint16_t>(p.children[0].children[0].payload);
    }
    return a;
}

constexpr std::uint16_t code(err_t e) { return static_cast<std::uint16_t>(e); }

/** @brief A listener whose peers share its name; the frame being delivered is @ref from's. */
class flat_link_t final : public fake_link_t {
   public:
    peer_handle_t from = peer_handle_t::from_bits(std::uint64_t{1} << 32);
    [[nodiscard]] peer_handle_t inbound_peer() const noexcept override { return from; }
    [[nodiscard]] bool unnamed_peers() const noexcept override { return true; }
};

/** @brief A peer-named listener with one peer, whose name it made up for this connection. */
class named_link_t final : public transport_t, public tr::net::bus_link_t {
   public:
    fake_link_t peer;
    std::string name = "p0~1";
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    bus_link_t* bus() override { return this; }
    void enumerate_peers(const peer_visitor_t& visit) const override { visit(name); }
    transport_t* peer_link_of(peer_handle_t p) override { return p == handle ? &peer : nullptr; }
    transport_t* peer_link(std::string_view p) override { return p == name ? &peer : nullptr; }
    tr::net::peer_route_t peer_route(std::string_view p) override {
        if (p != name) return {};
        return {.link = &peer, .session = handle};
    }
    std::string_view peer_name(peer_handle_t p, std::span<char>) const override {
        return p == handle ? std::string_view{name} : std::string_view{};
    }
    void arrive() { notify_peer_up(handle, name); }
    void leave() { notify_peer_down(handle, name); }
    void inject(std::span<const std::byte> frame) { peer_rx_.deliver_borrowed(handle, frame); }

   private:
    static constexpr peer_handle_t handle = peer_handle_t::from_bits(std::uint64_t{1} << 32);
};

bytes_t body_of(const bytes_t& path_tlv) { return {path_tlv.begin() + 4, path_tlv.end()}; }

/** @brief The producer `/sensor/temp`, a local `/control/input`, and the mounts the vectors
 *         spell. `a` is the link a request arrives on, `other` a second writer's. */
struct node_t {
    fake_link_t a;  // the links before the router, so the router is destroyed first
    fake_link_t other;
    fake_link_t client1;
    fake_link_t b;
    flat_link_t flat;
    named_link_t named;
    graph_t graph;
    fwd_router_t router{graph};
    tr::graph::vertex_handle_t temp =
        graph.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    tr::graph::vertex_handle_t input =
        graph.register_vertex(*path_t::parse("/control/input"), role_t::STORED_VALUE);
    std::uint32_t next = 1;

    node_t() {
        const bool up = router.attach_link("a", a) && router.attach_link("other", other) &&
                        router.attach_link("net/ws-client/client1", client1) &&
                        router.attach_link("net/ws-client/b", b) &&
                        router.attach_link("net/flat", flat) &&
                        router.attach_link("net/named", named);
        check(up, "  (the node is wired)");
        named.arrive();
    }
    template <class L>
    answer_t send(L& link, fake_link_t& replies, const bytes_t& frame) {
        link.inject(frame);
        return answer_of(replies);
    }
    answer_t send(fake_link_t& link, const bytes_t& frame) { return send(link, link, frame); }
    /** @brief One op on `/sensor/temp` with @p field, from `/x`. */
    answer_t op(fake_link_t& link, fwd_op_t o, const bytes_t& field, const bytes_t& payload = {},
                const bytes_t& src = b_path({"x"})) {
        return send(link, b_fwd(o, b_path({"sensor", "temp"}), src, field, payload));
    }
    answer_t subscribe(fake_link_t& link, const bytes_t& record,
                       const bytes_t& src = b_path({"x"})) {
        return op(link, fwd_op_t::WRITE, f_append(), record, src);
    }
    /** @brief Write the producer once; did the value land in `/control/input`? */
    bool publish() {
        const bytes_t value = b_value(next++, 4);
        (void)graph.write(temp, make_value(value));
        const auto held = graph.read(input);
        return held && std::ranges::equal((*held)->only().bytes(), value);
    }
    /** @brief How many entries the producer has. */
    std::size_t entries() { return tr::testing::read_subscribers(graph, temp)->size(); }
};

bool same(const answer_t& x, const answer_t& y) {
    return x.identity && y.identity && x.identity->index == y.identity->index &&
           x.identity->generation == y.identity->generation;
}
bool replaced(const answer_t& old, const answer_t& now) {
    return old.identity && now.identity && old.identity->index == now.identity->index &&
           old.identity->generation != now.identity->generation;
}

// --- tests -------------------------------------------------------------------------------------

void test_target_local() {
    std::printf("a peer's PATH that names a vertex of the producer delivers into it\n");
    node_t n;
    const answer_t made = n.send(n.a, vector_bytes("subscriber/target-local"));
    check(made.ok && made.identity.has_value(), "  RESULT with the entry's identity");
    check(n.publish(), "  the next write lands in /control/input");
    check(answer_of(n.a).deliveries == 0, "  and the writer is sent nothing");
    const answer_t listed = n.op(n.a, fwd_op_t::READ, f_slot(0));
    check(listed.payload == b_subscriber(b_path({"control", "input"})),
          "  the entry reads back with its PATH");
    n.a.close();
    check(n.entries() == 1 && n.publish(), "  the writer leaving changes nothing");
}

void test_target_unresolved() {
    std::printf("a peer's PATH that names nothing is refused not_found\n");
    node_t n;
    const answer_t r = n.send(n.a, vector_bytes("subscriber/target-unresolved"));
    check(!r.ok && r.error == code(err_t::PATH_NOT_FOUND), "  ERROR{not_found}");
    (void)n.publish();
    check(n.entries() == 0 && answer_of(n.a).deliveries == 0,
          "  no entry, and no fallback to the writer");
    const answer_t slot =
        n.op(n.a, fwd_op_t::WRITE, f_slot(0), b_subscriber(b_path({"control", "missing"})));
    check(!slot.ok, "  nor through a slot");
    check(n.graph.subscribe(*path_t::parse("/sensor/temp"), *path_t::parse("/control/missing"))
              .has_value(),
          "  the owner may name a vertex that does not exist yet");
}

void test_duplicate_other_party() {
    std::printf("the same record from two parties is one entry\n");
    node_t n;
    const bytes_t frame = vector_bytes("subscriber/duplicate-other-party");
    const answer_t first = n.send(n.a, frame);
    const answer_t second = n.send(n.other, frame);
    check(first.ok && same(first, second), "  both answer one identity");
    // The target itself says "me": the hops spelled the same address into `src`.
    const answer_t itself = n.subscribe(n.client1, b_subscriber({}), b_path({"control", "input"}));
    check(same(first, itself), "  and so does the target's own append, which names no PATH");
    check(n.entries() == 1, "  one entry");
    (void)n.publish();
    const answer_t got = answer_of(n.client1);
    check(got.deliveries == 1 && got.delivered_to == body_of(b_path({"control", "input"})),
          "  one delivery, over the mount, to the path below it");
    check(answer_of(n.a).deliveries == 0 && answer_of(n.other).deliveries == 0,
          "  and none to either writer");
    n.a.close();
    check(n.entries() == 1, "  the first writer leaving changes nothing");
    n.client1.close();
    check(n.entries() == 0, "  the connection in the path closing ends the entry");
}

void test_composed_path_is_listed() {
    std::printf("a record with no PATH is listed with the one the producer composed\n");
    node_t n;
    const auto listing = [&n](std::uint32_t slot) {
        return n.op(n.a, fwd_op_t::READ, f_slot(slot)).payload;
    };
    check(n.subscribe(n.client1, b_subscriber({}, 0x0001), b_path({"control", "input"})).ok,
          "  over a mount");
    check(listing(0) ==
              b_subscriber(b_path({"net", "ws-client", "client1", "control", "input"}), 0x0001),
          "  the mount run, then src, then the options as written");
    if constexpr (tr::net::kBusLinks) {
        const answer_t peer = n.send(n.named, n.named.peer,
                                     b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}),
                                           b_path({"ui", "x"}), f_append(), b_subscriber({})));
        check(peer.ok, "  over a peer-named listener");
        check(listing(1) == b_subscriber(b_path({"net", "named", "p0~1", "ui", "x"})),
              "  the listener's mount, the peer's segment, then src");
    }
    const answer_t flat = n.subscribe(n.flat, b_subscriber({}));
    check(flat.ok &&
              listing(tr::net::kBusLinks ? 2 : 1) == b_subscriber(b_path({"net", "flat", "x"})),
          "  over a flat listener: its name, then src");
    // `[N]` with no PATH means the writer as `[]` does.
    const answer_t slot = n.op(n.b, fwd_op_t::WRITE, f_slot(0), b_subscriber({}));
    check(slot.ok && listing(0) == b_subscriber(b_path({"net", "ws-client", "b", "x"})),
          "  a slot replace with no PATH names its writer");
    (void)n.publish();
    check(answer_of(n.b).deliveries == 1 && answer_of(n.client1).deliveries == 0,
          "  and delivers there");
}

void test_unnamed_peers() {
    std::printf("a listener whose peers have no names\n");
    node_t n;
    const answer_t first = n.subscribe(n.flat, b_subscriber({}));
    n.flat.from = peer_handle_t::from_bits((std::uint64_t{1} << 32) | 1);
    check(first.ok && n.subscribe(n.flat, b_subscriber({})).ok, "  each peer may subscribe itself");
    const answer_t spelled = n.subscribe(n.a, b_subscriber(b_path({"net", "flat", "x"})));
    check(!spelled.ok && spelled.error == code(err_t::PATH_INVALID),
          "  a path spelled through it names no peer, and is refused");
}

void test_same_target_replaces() {
    std::printf("the same target with another policy replaces the entry in its slot\n");
    node_t n;
    const answer_t first = n.send(n.a, vector_bytes("subscriber/target-local"));
    const bytes_t other = vector_bytes("subscriber/same-target-replaces");
    const answer_t second = n.send(n.other, other);
    check(replaced(first, second), "  the same slot, a new generation");
    check(n.entries() == 1 && n.publish(), "  one entry, and it delivers");
    check(first.identity &&
              n.op(n.a, fwd_op_t::WRITE, f_entry(first.identity->index, first.identity->generation),
                   b_clear())
                      .error == code(err_t::PATH_NOT_FOUND),
          "  the first writer's guarded clear names nothing now");
    check(same(second, n.send(n.a, other)), "  a repeat answers the live entry");
    const bytes_t input = b_path({"control", "input"});
    check(same(second, n.subscribe(n.a, b_subscriber(input, 0x0201))),
          "  the suspended bit is no difference");
    // The owner's append is the same append.
    const auto mine = n.graph.subscribe(*path_t::parse("/sensor/temp"),
                                        *path_t::parse("/control/input"), {.bits = 0x0001});
    check(mine && second.identity && mine->slot == second.identity->index &&
              mine->generation == second.identity->generation && n.entries() == 1,
          "  whoever writes it, the owner included");
}

void test_policy_permanent() {
    std::printf("a permanent entry outlives the connection in its path\n");
    node_t n;
    const answer_t made = n.subscribe(n.b, vector_bytes("subscriber/policy-permanent"));
    check(made.ok, "  admitted from the peer itself");
    const bytes_t before = n.op(n.a, fwd_op_t::READ, f_slot(0)).payload;
    // The same target from another mount, temporary: the control.
    check(n.subscribe(n.client1, b_subscriber({})).ok, "  beside a temporary one");
    (void)n.publish();
    check(answer_of(n.b).deliveries == 1 && answer_of(n.client1).deliveries == 1,
          "  both deliver while up");
    n.b.close();
    n.client1.close();
    check(n.entries() == 1, "  both connections close: only the permanent one stays");
    (void)n.publish();
    n.b.open();
    n.client1.open();
    check(answer_of(n.b).deliveries == 0, "  what was written while down is not queued");
    (void)n.publish();
    const answer_t after = answer_of(n.b);
    check(after.deliveries == 1 && after.delivered_to == body_of(b_path({"control", "input"})),
          "  the next write is delivered");
    check(answer_of(n.client1).deliveries == 0, "  the temporary one is gone");
    check(made.identity &&
              n.op(n.a, fwd_op_t::READ, f_entry(made.identity->index, made.identity->generation))
                      .payload == before,
          "  with the slot, generation, target and options it had");
    n.b.close();
    n.b.open();
    (void)n.publish();
    check(answer_of(n.b).deliveries == 1, "  and again after a second reconnect");
    n.b.close();
    const answer_t down =
        n.subscribe(n.a, b_subscriber(b_path({"net", "ws-client", "b", "other"}), 0x0400));
    check(down.ok && n.entries() == 2, "  one written while the connection is down is kept");
    n.b.open();
    (void)n.publish();
    check(answer_of(n.b).deliveries == 2, "  and delivers once it is up");
    check(n.router.remove_child("net/ws-client/b") && n.entries() == 0,
          "  removing the link itself ends both");
}

void test_permanent_unnamed_peer() {
    std::printf("a permanent entry needs a target that can come back\n");
    node_t n;
    const bytes_t frame = vector_bytes("subscriber/permanent-unnamed-peer");
    const answer_t flat = n.send(n.flat, frame);
    check(!flat.ok && flat.error == code(err_t::PATH_INVALID), "  not a flat listener's peer");
    if constexpr (tr::net::kBusLinks) {
        const answer_t fleeting = n.send(n.named, n.named.peer, frame);
        check(!fleeting.ok && fleeting.error == code(err_t::PATH_INVALID),
              "  nor one named for this connection only");
        n.named.name = "ip-10-0-0-5~41";
        check(n.send(n.named, n.named.peer, frame).error == code(err_t::PATH_INVALID),
              "  also when the name shows an address");
        n.named.name = "p0~1";
        const answer_t third =
            n.subscribe(n.a, b_subscriber(b_path({"net", "named", "p0~1", "ui"}), 0x0400));
        check(!third.ok && third.error == code(err_t::PATH_INVALID), "  whoever writes it");
    }
    check(n.entries() == 0, "  and no entry is added");
    check(n.subscribe(n.a, b_subscriber(b_path({"net", "named", "p0~1", "ui"}))).ok,
          "  a temporary one is admitted");
    check(n.subscribe(n.a, b_subscriber({}, 0x0400)).ok, "  and so is a lasting link's");
    if constexpr (tr::net::kBusLinks) {
        n.named.leave();
        check(n.entries() == 1, "  the peer leaving takes its temporary entry");
    }
}

void test_subject_is_not_a_connection() {
    std::printf("an entry's subject never ends it, even one spelled like a connection\n");
    node_t n;
    const bytes_t record = b_subscriber(b_path({"control", "input"}));
    const auto field = path_t::parse("/sensor/temp:subscribers[]");
    check(field && n.graph.write(n.temp, field->field(), tr::view::rope_t{make_value(record)}, "b")
                       .has_value(),
          "  written in process under the subject `net/ws-client/b`'s name");
    n.b.close();
    n.a.close();
    check(n.entries() == 1 && n.publish(), "  no departure takes it");
}

}  // namespace

int main() {
    test_target_local();
    test_target_unresolved();
    test_duplicate_other_party();
    test_composed_path_is_listed();
    test_unnamed_peers();
    test_same_target_replaces();
    test_policy_permanent();
    test_permanent_unnamed_peer();
    test_subject_is_not_a_connection();
    return tr::testing::summary("subscriber_target");
}
