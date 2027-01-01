/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The lasting names of a listener's sessions (RFC-0031 Amendment 1, #3513).
 *
 * The name table alone, then a node with an in-memory listener whose sessions come and go:
 *
 *   - a permanent entry through a lasting name pauses and resumes with the name, in any slot,
 *     and whoever is in the old slot meanwhile gets nothing;
 *   - a name in use refuses the newcomer, and a rename moves what was made through the old name;
 *   - the owner may write an entry for a name no session has, a peer may not;
 *   - paths show the name in effect, and `p<slot>~<gen>` goes on resolving.
 */

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/peer_names.hpp"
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
using tr::graph::status_t;
using tr::net::fwd_router_t;
using tr::net::name_verdict_t;
using tr::net::peer_handle_t;
using tr::net::peer_names_t;
using tr::net::transport_t;
using tr::testing::b_fwd;
using tr::testing::check;
using tr::testing::make_value;
using tr::wire::opt_t;
using tr::wire::type_t;

using bytes_t = std::vector<std::byte>;
using records_t = std::vector<bytes_t>;

constexpr std::uint16_t kPermanent = 0x0400;

peer_handle_t session(std::uint32_t slot, std::uint32_t gen) {
    return {{.index = slot, .generation = gen}};
}

// --- the table alone -------------------------------------------------------------------------

/** @brief The ids the test says are used. */
struct used_t {
    std::vector<std::uint64_t> ids;
    static bool ask(void* ctx, peer_handle_t id) {
        const auto& ids = static_cast<used_t*>(ctx)->ids;
        return std::ranges::find(ids, id.bits()) != ids.end();
    }
};

void test_table() {
    std::printf("the name table\n");
    used_t used;
    peer_names_t names(tr::mem::heap_source(), &used_t::ask, &used);
    std::array<char, tr::net::kPeerNameChars> buf;
    const peer_handle_t a = session(0, 1);
    const peer_handle_t b = session(1, 1);
    const auto give = [&](peer_handle_t s, std::string_view n) { return names.give(s, n); };

    check(names.name_of(a, buf).empty() && !names.holder("cam").valid() &&
              !names.keep(a, {}).valid() && !peer_names_t::is_id(names.keep(a, {})),
          "  empty: nobody has a name");
    for (const std::string_view bad :
         {std::string_view{}, std::string_view{"a~1"}, std::string_view{"a/b"},
          std::string_view{"123456789012345678901234567890123"}})
        check(give(a, bad) == name_verdict_t::ILLEGAL, "  not a lasting name");
    const std::string_view longest = "12345678901234567890123456789012";
    check(give(a, longest) == name_verdict_t::TAKEN && names.name_of(a, buf) == longest &&
              names.holder(longest) == a,
          "  32 characters are one");
    check(give(a, "cam") == name_verdict_t::TAKEN && !names.holder(longest).valid() &&
              names.holder("cam") == a,
          "  a rename: the first name stops resolving");
    check(give(b, "cam") == name_verdict_t::IN_USE && names.name_of(b, buf).empty(),
          "  a live session's name is refused");
    check(give(a, "cam") == name_verdict_t::TAKEN, "  its own again is no change");

    const peer_handle_t cam = names.keep(a, {});
    check(peer_names_t::is_id(cam) && names.session_of(cam) == a && names.entry_of(a) == cam,
          "  kept: an id that leads to the session");
    names.settle();
    names.depart(a);
    check(!names.session_of(cam).valid() && names.name_of(cam, buf) == "cam" &&
              !names.holder("cam").valid(),
          "  departed: paused, and still named");
    check(give(b, "cam") == name_verdict_t::TAKEN && names.session_of(cam) == b,
          "  the next session of the name takes it up");
    check(give(b, "door") == name_verdict_t::TAKEN && names.session_of(cam) == b &&
              names.name_of(cam, buf) == "door" && names.entry_of(cam) == names.entry_of(b),
          "  a rename leads the id on");
    check(give(b, "gate") == name_verdict_t::TAKEN && names.name_of(cam, buf) == "gate",
          "  and so does a second one");

    // Four entries: `cam` and `door` lead on to `gate`, which `b` has.
    used.ids = {cam.bits()};
    const peer_handle_t c = session(2, 1);
    const peer_handle_t d = session(3, 1);
    check(give(c, "one") == name_verdict_t::TAKEN && give(d, "two") == name_verdict_t::TAKEN,
          "  room for two more: the unused `door` was dropped");
    check(give(session(4, 1), "three") == name_verdict_t::FULL, "  full");
    names.depart(c);
    check(give(session(4, 1), "three") == name_verdict_t::TAKEN,
          "  a departed name nobody subscribed through leaves at once");
    const peer_handle_t two = names.keep(d, {});
    names.depart(d);
    check(give(d, "four") == name_verdict_t::FULL, "  full while a subscription is being made");
    names.settle();
    used.ids.push_back(two.bits());
    check(give(d, "four") == name_verdict_t::FULL, "  a paused one in use stays");
    used.ids.pop_back();
    check(give(d, "four") == name_verdict_t::TAKEN && !names.session_of(two).valid() &&
              names.name_of(two, buf).empty() && !peer_names_t::is_id(names.entry_of(two)),
          "  a paused one nobody uses gives way, and its id names nothing");
}

/** @brief Readers beside a writer that names, renames, drops and reuses: a name is read whole, and
 *         an id leads only to a session that had the name. */
void test_table_threads() {
    std::printf("the name table, read while it changes\n");
    used_t used;
    peer_names_t names(tr::mem::heap_source(), &used_t::ask, &used);
    std::atomic<bool> stop{false};
    std::atomic<int> torn{0};
    std::atomic<std::uint64_t> seen{0};
    const std::string a(32, 'a');
    const std::string b(32, 'b');
    // The first word of `b`, which nobody is ever given: a name half written must not match it.
    const std::string half(4, 'b');
    const peer_handle_t still = session(2, 1);
    check(names.give(still, "still") == name_verdict_t::TAKEN, "  one that never changes");
    check(names.give(session(0, 1), a) == name_verdict_t::TAKEN, "  one name");
    const peer_handle_t id = names.keep(session(0, 1), {});
    names.settle();
    const auto read = [&] {
        std::array<char, tr::net::kPeerNameChars> buf;
        while (!stop.load(std::memory_order_relaxed)) {
            for (const peer_handle_t p : {id, session(0, 1), session(1, 1)}) {
                const std::string_view n = names.name_of(p, buf);
                if (!n.empty() && n != a && n != b) torn.fetch_add(1);
                if (!n.empty()) seen.fetch_add(1, std::memory_order_relaxed);
            }
            const peer_handle_t s = names.session_of(id);
            if (s.valid() && s != session(0, 1) && s != session(1, 1)) torn.fetch_add(1);
            if (names.holder(b) == still || names.holder(half).valid()) torn.fetch_add(1);
            if (names.holder("still") != still || names.name_of(still, buf) != "still")
                torn.fetch_add(1);
            (void)names.entry_of(id);
        }
    };
    std::thread one(read);
    std::thread two(read);
    for (int i = 0; i < 20000; ++i) {
        const peer_handle_t s = session(static_cast<std::uint32_t>(i & 1), 1);
        (void)names.give(s, (i & 2) != 0 ? a : b);
        (void)names.give(s, (i & 2) != 0 ? b : a);
        names.depart(s);
    }
    while (seen.load() == 0) (void)names.give(session(0, 1), a);
    stop.store(true);
    one.join();
    two.join();
    check(torn.load() == 0, "  every name and session read belonged together");
}

// --- wire builders -----------------------------------------------------------------------------

void append(bytes_t& dst, const bytes_t& src) { dst.insert(dst.end(), src.begin(), src.end()); }

template <class Segs>
bytes_t b_path_of(const Segs& segs) {
    bytes_t body;
    for (std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}
bytes_t b_path(std::initializer_list<std::string_view> segs) { return b_path_of(segs); }

bytes_t b_value(std::uint32_t v, std::size_t width) {
    bytes_t raw(width);
    tr::detail::store_le(std::span<std::byte>(raw), std::uint64_t{v}, width);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief `:subscribers[]`. */
bytes_t f_append() {
    bytes_t body;
    tr::wire::emit_name(body, "subscribers");
    append(body, b_value(1, 1));
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief SUBSCRIBER{ [PATH] [, SETTINGS{ delivery_policy }] }. */
bytes_t b_subscriber(const bytes_t& target, std::uint16_t policy = 0) {
    bytes_t body = target;
    if (policy != 0) {
        bytes_t qos;
        tr::wire::emit_name(qos, "delivery_policy");
        append(qos, b_value(policy, 2));
        bytes_t settings;
        tr::wire::emit_tlv(settings, type_t::SETTINGS, opt_t{.pl = true}, qos);
        append(body, settings);
    }
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, body);
    return out;
}

// --- an in-memory listener ---------------------------------------------------------------------

/** @brief Keeps what it is sent. */
class wire_t final : public transport_t {
   public:
    ~wire_t() = default;
    void send(std::span<const std::byte> f) override { sent_.emplace_back(f.begin(), f.end()); }
    void send(std::span<const std::span<const std::byte>> iov) override {
        bytes_t flat;
        for (const auto& s : iov) flat.insert(flat.end(), s.begin(), s.end());
        sent_.push_back(std::move(flat));
    }
    void inject(std::span<const std::byte> f) { rx_.deliver_borrowed(f); }
    std::vector<bytes_t> drain() { return std::exchange(sent_, {}); }

   private:
    std::vector<bytes_t> sent_;
};

/** @brief A peer-named listener of six slots, whose sessions the test brings and takes. */
class hall_t final : public transport_t, public tr::net::session_bus_link_t {
   public:
    struct seat_t {
        wire_t wire;
        std::uint32_t gen = 0;
        bool live = false;
        std::string name{};
    };
    std::array<seat_t, 6> seats;

    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    bus_link_t* bus() override { return this; }
    void enumerate_peers(const peer_visitor_t& visit) const override {
        for (const seat_t& s : seats)
            if (s.live) visit(s.name);
    }
    transport_t* peer_link_of(peer_handle_t p) override {
        return live(p) ? &seats[p.index].wire : nullptr;
    }
    transport_t* peer_link(std::string_view p) override { return peer_route(p).link; }
    tr::net::peer_route_t peer_route(std::string_view p) override {
        peer_handle_t at = peer_names() != nullptr ? peer_names()->holder(p) : peer_handle_t{};
        for (std::uint32_t i = 0; i < seats.size(); ++i)
            if (seats[i].live && seats[i].name == p) at = session(i, seats[i].gen);
        return {.link = peer_link_of(at), .session = at};
    }
    std::string_view peer_name(peer_handle_t p, std::span<char>) const override {
        return live(p) ? std::string_view{seats[p.index].name} : std::string_view{};
    }
    /** @brief A session opens in slot @p i, with @p name from its admission; was it served? */
    bool arrive(std::uint32_t i, std::string_view name = {}) {
        const peer_handle_t s = session(i, seats[i].gen + 1);
        if (!name.empty() && peer_names()->give(s, name) != name_verdict_t::TAKEN) return false;
        seats[i].gen = s.generation;
        seats[i].name = "p" + std::to_string(i) + "~" + std::to_string(s.generation);
        seats[i].live = true;
        notify_peer_up(s, seats[i].name);
        return true;
    }
    void leave(std::uint32_t i) {
        seats[i].live = false;
        notify_peer_down(session(i, seats[i].gen), seats[i].name);
    }
    void inject(std::uint32_t i, std::span<const std::byte> frame) {
        peer_rx_.deliver_borrowed(session(i, seats[i].gen), frame);
    }

   private:
    [[nodiscard]] bool live(peer_handle_t p) const {
        return p.index < seats.size() && seats[p.index].live && seats[p.index].gen == p.generation;
    }
};

/** @brief What a session or a link was sent. */
struct got_t {
    bool ok = false;                 ///< a REPLY that is a RESULT
    std::uint16_t error = 0;         ///< a REPLY's error code
    bytes_t payload{};               ///< the RESULT's payload
    std::size_t deliveries = 0;      ///< FWD{WRITE} frames
    std::vector<std::string> src{};  ///< a forwarded request's `src`
};

std::vector<std::string> segments(std::span<const std::byte> body) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < body.size();) {
        const auto n = std::to_integer<std::size_t>(body[at]);
        out.emplace_back(reinterpret_cast<const char*>(body.data()) + at + 1, n);
        at += 1 + n;
    }
    return out;
}

got_t got(wire_t& w) {
    got_t g;
    for (const bytes_t& f : w.drain()) {
        const auto d = tr::wire::decode(f);
        if (!d || d->type != type_t::FWD || d->children.size() < 3) continue;
        const auto op = static_cast<fwd_op_t>(std::to_integer<int>(d->children[0].payload[0]));
        g.src = segments(d->children[2].payload);
        if (op == fwd_op_t::WRITE) ++g.deliveries;
        if (op != fwd_op_t::REPLY || d->children.size() < 4) continue;
        g.ok = std::to_integer<int>(d->children[3].payload[0]) ==
               static_cast<int>(tr::graph::reply_kind_t::RESULT);
        if (d->children.size() < 5) continue;
        const tr::wire::tlv_t& p = d->children[4];
        g.payload = tr::wire::encode(p);
        if (!g.ok && p.type == type_t::STATUS && !p.children.empty() &&
            !p.children[0].children.empty())
            g.error = tr::detail::load_le<std::uint16_t>(p.children[0].children[0].payload);
    }
    return g;
}

constexpr auto kInvalidPath = static_cast<std::uint16_t>(tr::wire::err_t::PATH_INVALID);

struct node_t {
    hall_t hall;  // the links before the router, so the router is destroyed first
    wire_t up;
    graph_t graph;
    fwd_router_t router{graph};
    tr::graph::vertex_handle_t temp =
        graph.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    std::uint32_t next = 1;

    node_t() {
        check(router.attach_link("net/hall", hall) && router.attach_link("up", up),
              "  (the node is wired)");
    }
    /** @brief Session @p i appends @p record, with return address `/x`. */
    got_t subscribe(std::uint32_t i, const bytes_t& record) {
        hall.inject(i, b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"x"}), f_append(),
                             record));
        return got(hall.seats[i].wire);
    }
    /** @brief The owner's own append. */
    std::optional<status_t> own(std::string_view target, std::uint16_t policy) {
        const auto r = graph.subscribe(*path_t::parse("/sensor/temp"), *path_t::parse(target),
                                       {.bits = policy});
        return r ? std::nullopt : std::optional{r.error()};
    }
    /** @brief The owner clears the entry in @p slot. */
    bool clear(std::size_t slot) {
        const auto field = path_t::parse("/sensor/temp:subscribers[" + std::to_string(slot) + "]");
        const bytes_t none{std::byte{0x09}, std::byte{0}, std::byte{0}, std::byte{0}};
        return field &&
               graph.write(temp, field->field(), tr::view::rope_t{make_value(none)}).has_value();
    }
    /** @brief Write once; how many copies did each of the first four slots get? */
    std::array<std::size_t, 4> publish() {
        (void)graph.write(temp, make_value(b_value(next++, 4)));
        std::array<std::size_t, 4> n{};
        for (std::size_t i = 0; i < n.size(); ++i) n[i] = got(hall.seats[i].wire).deliveries;
        return n;
    }
    /** @brief The live entries' records. */
    records_t listed() {
        records_t out;
        const auto held = tr::testing::read_subscribers(graph, temp);
        for (const auto& v : *held) out.emplace_back(v.bytes().begin(), v.bytes().end());
        return out;
    }
    std::optional<status_t> name(std::string_view peer, std::string_view lasting) {
        const auto r = router.name_peer("net/hall", peer, lasting);
        return r ? std::nullopt : std::optional{r.error()};
    }
};

using counts_t = std::array<std::size_t, 4>;

// --- the node ------------------------------------------------------------------------------------

void test_pause_and_resume() {
    std::printf("a permanent entry waits for its name, in whatever slot it returns\n");
    node_t n;
    check(n.hall.arrive(0, "cam") && n.hall.arrive(1), "  one named session, one without a name");
    n.hall.inject(0, tr::testing::vector_bytes("subscriber/permanent-named-peer"));
    check(got(n.hall.seats[0].wire).ok, "  the named one is given a permanent entry");
    const got_t refused = n.subscribe(1, b_subscriber({}, kPermanent));
    check(!refused.ok && refused.error == kInvalidPath, "  the other is refused it");
    check(n.subscribe(1, b_subscriber({})).ok, "  and given a temporary one");
    const auto listed = n.listed();
    check(listed.size() == 2 &&
              listed[0] == b_subscriber(b_path({"net", "hall", "cam", "x"}), kPermanent) &&
              listed[1] == b_subscriber(b_path({"net", "hall", "p1~1", "x"})),
          "  each path shows the name in effect");
    check(n.publish() == counts_t{1, 1}, "  both deliver");
    n.hall.leave(0);
    n.hall.leave(1);
    check(n.listed() == records_t{listed[0]}, "  both leave: the permanent one stays as it was");
    check(n.hall.arrive(0) && n.publish() == counts_t{},
          "  a stranger in the old slot is sent nothing");
    check(n.hall.arrive(2, "cam") && n.publish() == counts_t{0, 0, 1},
          "  the name returns in another slot, and so do its deliveries");
    check(n.listed() == records_t{listed[0]}, "  through the same entry");
    check(n.subscribe(2, b_subscriber({}, kPermanent)).ok && n.listed().size() == 1,
          "  asked for again, it is answered with the live one");
    check(n.subscribe(2, b_subscriber({})).ok &&
              n.listed() == records_t{b_subscriber(b_path({"net", "hall", "cam", "x"}))},
          "  asked for as temporary, it is replaced: one entry for one target");
    check(n.subscribe(2, b_subscriber({}, kPermanent)).ok && n.listed() == records_t{listed[0]},
          "  and back");
    check(n.router.remove_child("net/hall") && n.listed().empty(),
          "  removing the listener itself ends it");
}

void test_refused_newcomer() {
    std::printf("a name in use refuses the newcomer\n");
    node_t n;
    check(n.hall.arrive(0, "cam") && n.subscribe(0, b_subscriber({}, kPermanent)).ok,
          "  `cam` has a permanent entry");
    check(!n.hall.arrive(1, "cam") && n.publish() == counts_t{1}, "  the holder goes on");
    check(n.hall.arrive(1) && n.name("p1~1", "cam") == status_t::PATH_IN_USE,
          "  and a rename to it is refused");
    check(n.name("p1~1", "a~b") == status_t::INVALID_PATH, "  as is no name at all");
    check(n.name("p9~9", "x") == status_t::NOT_FOUND, "  and no such session");
    check(n.router.name_peer("up", "x", "y").error() == status_t::SCHEMA_NOT_FOUND,
          "  and a link that is no listener");
    n.hall.leave(0);
    check(!n.name("p1~1", "cam") && n.publish() == counts_t{0, 1},
          "  once it has left, the name is free, with what waits for it");
}

void test_rename() {
    std::printf("a rename keeps the session and moves its name\n");
    node_t n;
    check(n.hall.arrive(0) && n.subscribe(0, b_subscriber({})).ok, "  a temporary entry first");
    check(!n.name("p0~1", "cam"), "  the session is named");
    const auto shown = [&](std::string_view name, std::uint16_t policy) {
        return n.listed() == records_t{b_subscriber(b_path({"net", "hall", name, "x"}), policy)};
    };
    check(shown("cam", 0) && n.publish() == counts_t{1}, "  its entry shows the name");
    check(n.subscribe(0, b_subscriber({}, kPermanent)).ok && shown("cam", kPermanent),
          "  a permanent one now replaces it");
    check(!n.name("cam", "door") && shown("door", kPermanent) && n.publish() == counts_t{1},
          "  renamed by its name: listed with the new one, still delivering");
    check(n.name("cam", "x") == status_t::NOT_FOUND, "  the old one stops resolving at once");
    check(!n.name("p0~1", "gate") && shown("gate", kPermanent), "  `p0~1` goes on resolving");
    n.hall.leave(0);
    check(n.hall.arrive(1, "cam") && n.publish() == counts_t{},
          "  the first name returns without the entries");
    check(n.hall.arrive(2, "gate") && n.publish() == counts_t{0, 0, 1}, "  the last one has them");
}

void test_owner_entry() {
    std::printf("the owner may subscribe a name no session has\n");
    node_t n;
    const bytes_t frame =
        b_subscriber(b_path({"net", "hall", "cam", "x"}), kPermanent);  // from a peer
    check(n.hall.arrive(1), "  a session with no lasting name");
    const got_t peer = n.subscribe(1, frame);
    check(!peer.ok && peer.error == kInvalidPath && n.listed().empty(), "  a peer may not");
    check(n.own("/net/hall/cam/x", 0).has_value(), "  nor is it for a temporary entry");
    check(n.own("/net/hall/p7~1/x", kPermanent).has_value(), "  nor for a passing name");
    check(!n.own("/net/hall/cam/x", kPermanent) && n.listed() == records_t{frame},
          "  the owner is given the entry");
    check(n.publish() == counts_t{}, "  which waits");
    check(n.hall.arrive(0, "cam") && n.publish() == counts_t{1}, "  for the name to arrive");
    check(n.subscribe(1, frame).ok && n.listed().size() == 1,
          "  now a peer may write it too, and it is the same entry");
}

void test_twins() {
    std::printf("two entries that become one\n");
    node_t n;
    check(!n.own("/net/hall/cam/x", kPermanent), "  one waits for `cam`");
    check(n.hall.arrive(0) && n.subscribe(0, b_subscriber({})).ok, "  a session has its own");
    check(n.publish() == counts_t{1}, "  and gets the data once");
    const bytes_t waiting = n.listed().front();
    check(!n.name("p0~1", "cam"), "  the session is named `cam`");
    check(n.listed() == records_t{waiting}, "  the waiting one stays, its own ends");
    check(n.publish() == counts_t{1}, "  the data still comes once");
    // The same with a permanent one of its own, under another name.
    check(n.hall.arrive(1, "door") && n.subscribe(1, b_subscriber({}, kPermanent)).ok &&
              !n.own("/net/hall/gate/x", kPermanent) && n.listed().size() == 3,
          "  `door` has a permanent one, and one waits for `gate`");
    check(!n.name("door", "gate") && n.listed().size() == 2 && n.publish() == counts_t{1, 1},
          "  `door` becomes `gate`: one entry, one copy");
}

void test_full() {
    std::printf("more names than the build keeps\n");
    node_t n;
    for (const char* t : {"/net/hall/a/x", "/net/hall/b/x", "/net/hall/c/x"})
        check(!n.own(t, kPermanent), "  a name to wait for");
    const auto last = n.graph.subscribe(*path_t::parse("/sensor/temp"),
                                        *path_t::parse("/net/hall/d/x"), {.bits = kPermanent});
    check(last.has_value(), "  the fourth");
    check(n.own("/net/hall/e/x", kPermanent) == status_t::BACKPRESSURE && n.listed().size() == 4,
          "  the fifth is refused, and nothing changed");
    check(!n.hall.arrive(0, "e"), "  so is a session that brings one");
    check(n.clear(last->slot) && n.hall.arrive(0, "e"), "  an entry ended makes room");
    check(n.hall.arrive(1, "a") && n.publish() == counts_t{0, 1}, "  the others still wait");
}

void test_forwarded() {
    std::printf("a request through the node carries the name, so its answers find the device\n");
    node_t n;
    check(n.hall.arrive(0, "cam") && n.hall.arrive(1), "  one named, one not");
    const bytes_t read = b_fwd(fwd_op_t::READ, b_path({"up", "v"}), b_path({"x"}));
    n.hall.inject(0, read);
    const std::vector<std::string> route = got(n.up).src;
    check(route == std::vector<std::string>{"net", "hall", "cam", "x"}, "  the lasting name");
    n.hall.inject(1, read);
    check(got(n.up).src == std::vector<std::string>{"net", "hall", "p1~1", "x"},
          "  the other's passing one");
    // A delivery along that route reaches the name's next session.
    const bytes_t delivery =
        b_fwd(fwd_op_t::WRITE, b_path_of(route), b_path({}), {}, b_value(1, 4));
    n.up.inject(delivery);
    check(got(n.hall.seats[0].wire).deliveries == 1, "  a write back arrives");
    n.hall.leave(0);
    check(n.hall.arrive(2, "cam"), "  the device returns in another slot");
    n.up.inject(delivery);
    check(got(n.hall.seats[2].wire).deliveries == 1 && got(n.hall.seats[0].wire).deliveries == 0,
          "  and the same address reaches it there");
}

/** @brief Counts the replies a pending handle is given. */
void count_reply(void* ctx, const tr::view::rope_t&) { ++*static_cast<int*>(ctx); }

void test_door() {
    std::printf("a request through the door to a name no session holds is refused (#1944)\n");
    node_t n;
    int replies = 0;
    tr::graph::pending_t slot{&count_reply, &replies};
    const auto dst = n.graph.make_path("/net/hall/cam/sensor/temp");
    check(dst.has_value(), "  (a path object below the listener)");
    check(n.graph.read(*dst, slot).error() == status_t::INVALID_PATH && !slot.armed(),
          "  dst: a read of `cam`, which no session holds, is refused, nothing armed");
    check(n.graph.write(*dst, make_value(b_value(1, 4))).error() == status_t::INVALID_PATH,
          "  dst: so is a write");
    check(n.router.drop_stats().door_refused == 2, "  dst: both are counted");
    const path_t back = *path_t::parse("/net/hall/cam/x");
    tr::graph::pending_t via{&count_reply, &replies, &back};
    const auto up = n.graph.make_path("/up/v");
    check(n.graph.read(*up, via).error() == status_t::INVALID_PATH && !via.armed(),
          "  reply_to: a return route through `cam` is refused, nothing armed");
    check(n.up.drain().empty() && n.hall.seats[0].wire.drain().empty() && replies == 0,
          "  nothing was sent on any link");
    check(n.hall.arrive(0, "cam") && n.graph.read(*dst, slot).has_value() && slot.armed(),
          "  once `cam` arrives, the read goes through the door");
    check(n.hall.seats[0].wire.drain().size() == 1, "  ... to its session");
    check(n.graph.read(*up, via).error() == status_t::INVALID_PATH && !via.armed(),
          "  a return route through a mount is refused even when the name is held");
}

}  // namespace

int main() {
    if constexpr (tr::graph::kLastingNames != 4) {
        return tr::testing::skipped("lasting_names", "the build keeps no lasting names");
    } else {
        test_table();
        test_table_threads();
        test_pause_and_resume();
        test_refused_newcomer();
        test_rename();
        test_owner_entry();
        test_twins();
        test_full();
        test_forwarded();
        test_door();
        return tr::testing::summary("lasting_names");
    }
}
