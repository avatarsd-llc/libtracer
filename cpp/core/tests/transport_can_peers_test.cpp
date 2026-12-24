/**
 * @file
 * @brief ADR-0044 — stateless transport-peer enumeration + transparent per-peer FWD over the CAN
 *        bus binding, proven over the in-memory fake link (no kernel CAN):
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 *     client --loopback--> transit T (node 1) --CAN bus--> peer P (node 5)
 *                                             \--(same bus)-- bystander Q (node 7)
 *
 * Assertions:
 *   - P and Q announce at join (hello advertise); a read of the transit's
 *     /net/can/can0:children[] synthesizes exactly {n5, n7} — from live traffic, with
 *     NO vertex created for any peer (the transit graph holds only /net + /net/can/can0);
 *   - the same listing is reachable remotely: FWD{READ, dst=/net/can/can0, :children[]}
 *     from the client returns the peer POINTs;
 *   - FWD{READ, dst=/n5/a/b} forwards through T DIRECTED to P (bystander Q, on the
 *     same broadcast bus, delivers nothing), resolves at P's terminus, and the
 *     REPLY routes back per-peer (P answers over `n1`, T forwards to `cli`) —
 *     byte-exact stored VALUE at the client, zero per-request state anywhere;
 *   - a silent peer expires from the enumeration after `peer_ttl` (design (b) of
 *     ADR-0044's implementation note: passive last-heard table);
 *   - the peer table grows one entry per DISTINCT announcing node (structurally
 *     bounded by the 13-bit id space) and re-announcing is idempotent.
 */

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/can/can_framing.hpp"
#include "libtracer/can/transport_can.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

/** @brief A whole advertise frame in a `std::vector`: the stack header from
 *         `can::encode_advertise_header`, then the path bytes; empty when the advertise
 *         is unencodable. */
[[maybe_unused]] std::vector<std::byte> advertise_vec(const tr::net::can::advertise_t& a) {
    std::array<std::byte, tr::net::can::kAdvertiseHeaderSize> header{};
    if (!tr::net::can::encode_advertise_header(header, a, a.path)) return {};
    std::vector<std::byte> out(header.begin(), header.end());
    for (const char c : a.path) out.push_back(static_cast<std::byte>(c));
    return out;
}

using namespace std::chrono_literals;
namespace can = tr::net::can;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::reply_kind_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::transport_vertex_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::tlv_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::mailbox_t;

constexpr auto kBudget = 5000ms;

// ---------------------------------------------------------------------------
// In-memory fake CAN bus + link (the transport_can_test.cpp test seam).
// ---------------------------------------------------------------------------

class fake_link_t;

class fake_can_bus_t {
   public:
    void attach(fake_link_t* l) {
        const std::lock_guard lock(m_);
        links_.push_back(l);
    }
    void detach(fake_link_t* l) {
        const std::lock_guard lock(m_);
        for (auto it = links_.begin(); it != links_.end(); ++it) {
            if (*it == l) {
                links_.erase(it);
                break;
            }
        }
    }
    void broadcast(fake_link_t* from, const tr::net::can_frame_data_t& f);

   private:
    std::mutex m_;
    std::vector<fake_link_t*> links_;
};

class fake_link_t : public tr::net::can_link_t {
   public:
    explicit fake_link_t(fake_can_bus_t& bus) : bus_(bus) { bus_.attach(this); }
    ~fake_link_t() {
        bus_.detach(this);
        {
            const std::lock_guard lock(m_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    fake_link_t(const fake_link_t&) = delete;
    fake_link_t& operator=(const fake_link_t&) = delete;

    void write_raw(const tr::net::can_frame_data_t& f) override { bus_.broadcast(this, f); }
    void on_receive(rx_fn_t rx) override {
        const std::lock_guard lock(m_);
        rx_ = std::move(rx);
    }
    /** @brief The seam's second phase (#1186): nothing is delivered before this. */
    void start() override {
        if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
    }
    void enqueue(const tr::net::can_frame_data_t& f) {
        const std::lock_guard lock(m_);
        q_.push_back(f);
        cv_.notify_one();
    }

   private:
    void run() {
        std::unique_lock lock(m_);
        while (true) {
            cv_.wait(lock, [this] { return stop_ || !q_.empty(); });
            if (stop_ && q_.empty()) return;
            tr::net::can_frame_data_t f = q_.front();
            q_.pop_front();
            rx_fn_t rx = rx_;
            lock.unlock();
            if (rx) rx(f);
            lock.lock();
        }
    }

    fake_can_bus_t& bus_;
    rx_fn_t rx_;
    std::deque<tr::net::can_frame_data_t> q_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread worker_;
};

void fake_can_bus_t::broadcast(fake_link_t* from, const tr::net::can_frame_data_t& f) {
    const std::lock_guard lock(m_);
    for (auto* l : links_) {
        if (l != from) l->enqueue(f);
    }
}

// ---------------------------------------------------------------------------
// Wire builders (the fwd_multihop_test.cpp idiom, canonical emit helpers).
// ---------------------------------------------------------------------------

std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (std::string_view s : segs) (void)tr::wire::emit_path_segment(body, s);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> p(4);
    tr::detail::store_le<std::uint32_t>(p, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, p);
    return out;
}

/**
 * @brief A FIELD selector for the whole-array ":children[]" (RFC-0004 §C: NAME + index_mode VALUE
 *        u8 = ELEMENT with no index — the append/whole-array form).
 */
std::vector<std::byte> b_field_children() {
    std::vector<std::byte> body;
    tr::wire::emit_name(body, "children");
    const std::byte mode{1};  // index_mode ELEMENT, no index => "[]"
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, std::span<const std::byte>(&mode, 1));
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

using tr::testing::b_fwd;

view_t owned(std::span<const std::byte> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    if (!bytes.empty()) std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    return view_t::over(std::move(seg));
}

/** @brief SPEC{ name } with no config — the provide_link-staged connection form. */
view_t conn_spec(std::string_view name) { return tr::net::conn_spec_t(name).view(); }

/** @brief The peer names inside a members POINT (POINT{ POINT{NAME}... }) view/TLV. */
std::set<std::string> member_names(const tlv_t& point) {
    std::set<std::string> names;
    for (const tlv_t& m : point.children) {
        if (m.type == type_t::POINT && !m.children.empty() && m.children[0].type == type_t::NAME) {
            names.emplace(tr::detail::as_string_view(m.children[0].payload));
        }
    }
    return names;
}

std::set<std::string> enumerate_local(graph_t& g, const char* path) {
    const auto r = g.read(*path_t::parse(path));
    if (!r) return {};
    // A generic member listing is a FOLDED scatter-gather rope (L4 fold); flatten to
    // decode. The synthesized (on_children) listing stays single-link either way.
    const tr::view::view_t flat = (*r)->flatten();
    const auto dec = tr::wire::decode(flat.bytes());
    if (!dec || dec->type != type_t::POINT) return {};
    return member_names(*dec);
}

/**
 * @brief Poll until `pred` holds (the enumeration is fed by live announce traffic on worker
 *        threads) — deadline-bounded, no fixed sleeps on the success path.
 */
template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(5ms);
    }
    return pred();
}

std::uint8_t value_u8(const tlv_t& v) { return tr::detail::load_le<std::uint8_t>(v.payload); }

// ---------------------------------------------------------------------------
// The end-to-end topology test.
// ---------------------------------------------------------------------------

void test_enumeration_and_forwarding() {
    std::printf("ADR-0044 end to end (enumerate + FWD through, directed):\n");

    fake_can_bus_t bus;

    // ----- transit node T (CAN node 1): graph + router + /net/can/can0. ----------
    // Declaration = reverse teardown order (the RAII idiom of fwd_multihop_test):
    // the CAN transports are declared LAST so their receive threads stop first —
    // no frame can be forwarded into a half-destroyed loopback/mailbox. The other
    // direction is the loopback's own thread forwarding INTO tcan_t; declaration
    // order cannot cover both, so the test shuts the channel down at its end (#2396).
    graph_t graph_t_;
    fwd_router_t router_t(graph_t_);
    transport_vertex_t net_t(graph_t_, router_t);

    // The client link: a raw loopback endpoint on the far side. The named
    // receiver lambda is declared before the channel it is installed on (the
    // slot binds it by address).
    mailbox_t inbox;
    auto cli_rx = [&](std::span<const std::byte> f) {
        inbox.push(std::vector<std::byte>(f.begin(), f.end()));
    };
    tr::net::loopback_channel_t channel;
    (void)router_t.attach_link("cli", channel.a());
    channel.b().set_receiver(cli_rx);

    tr::net::can_transport_t tcan_t(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                                    {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "transit"});
    // A bus has no dial/listen asymmetry, so `can` is ONE module for both roles (RFC-0014 §1).
    // Declaring it mints the creator endpoint /net/can/conn this SPEC is written to.
    check(net_t.register_module("can", "can", tr::net::conn_role_t::DIAL).has_value(),
          "the CAN module is declared");
    net_t.provide_link("can", "can0", tcan_t);
    const auto made = graph_t_.write(path_t("/net/can/conn"), conn_spec("can0"));
    check(made.has_value(), "the CAN connection vertex /net/can/can0 is SPEC-created");

    // ----- peer P (CAN node 5): terminus with /a/b holding a known VALUE. ----
    graph_t graph_p;
    const std::uint32_t kStored = 0xCAFEF00Du;
    tr::graph::vertex_handle_t vp = graph_p.register_vertex(path_t("/a/b"), role_t::STORED_VALUE);
    (void)graph_p.write(vp, owned(b_value_u32(kStored)));
    fwd_router_t router_p(graph_p);
    tr::net::can_transport_t tcan_p(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                                    {0, 5, tr::net::can::can_frame_mode_t::CLASSIC, "boardB"});
    (void)router_p.attach_link("can0", tcan_p);

    // ----- bystander Q (CAN node 7): same bus, must never deliver n5 traffic. -
    std::atomic<int> q_deliveries{0};
    auto q_rx = [&](std::span<const std::byte>) { ++q_deliveries; };
    tr::net::can_transport_t tcan_q(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                                    {0, 7, tr::net::can::can_frame_mode_t::CLASSIC, "boardC"});
    tcan_q.set_receiver(q_rx);

    // ----- 1) local enumeration: /net/can/can0:children[] == {n5, n7}. ------------
    const bool heard = wait_until(
        [&] {
            return enumerate_local(graph_t_, "/net/can/can0:children[]") ==
                   std::set<std::string>{"n5", "n7"};
        },
        kBudget);
    check(heard, "reading /net/can/can0:children[] synthesizes exactly {n5, n7} (join hellos)");

    // No vertex was created for any peer — the transit graph holds only what the
    // test created (ADR-0044 §1: peers never mutate any node's graph).
    check(!graph_t_.find(path_t::parse("/n5")->key()).has_value() &&
              !graph_t_.find(path_t::parse("/net/can/can0/n5")->key()).has_value(),
          "no vertex exists for peer n5 anywhere on the transit node");
    // RFC-0014 §1: /net enumerates the MODULES, and each module enumerates its member
    // connections — so the connection now appears one level down, under its module.
    check(enumerate_local(graph_t_, "/net:children[]") == std::set<std::string>{"can"},
          "/net:children[] lists the module");
    check(enumerate_local(graph_t_, "/net/can:children[]") == std::set<std::string>{"can0"},
          "/net/can:children[] lists the member connection");

    // ----- 2) remote enumeration: FWD{READ /net/can/can0 :children[]} from the client.
    channel.b().send(b_fwd(fwd_op_t::READ, b_path({"net", "can", "can0"}), b_path({"reply-ep"}),
                           b_field_children()));
    const auto r_enum = inbox.wait(kBudget);
    check(r_enum.has_value(), "client received a REPLY for the remote :children[] READ");
    if (r_enum) {
        const auto dec = tr::wire::decode(*r_enum);
        check(dec && dec->type == type_t::FWD && dec->children.size() == 5 &&
                  value_u8(dec->children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT) &&
                  dec->children[4].type == type_t::POINT &&
                  member_names(dec->children[4]) == std::set<std::string>{"n5", "n7"},
              "the REPLY carries POINT{ POINT{NAME n5}, POINT{NAME n7} }");
    }

    // ----- 3) FWD READ through: /n5/a/b resolves at P, reply routes back. -----
    channel.b().send(b_fwd(fwd_op_t::READ, b_path({"net", "can", "can0", "n5", "a", "b"}),
                           b_path({"reply-ep"})));
    const auto r_read = inbox.wait(kBudget);
    check(r_read.has_value(), "client received a REPLY for the forwarded READ via peer n5");
    if (r_read) {
        const auto dec = tr::wire::decode(*r_read);
        check(dec && dec->type == type_t::FWD && dec->children.size() == 5,
              "REPLY decodes as FWD (op,dst,src,kind,value)");
        if (dec && dec->children.size() == 5) {
            const tlv_t& r = *dec;
            check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
                  "kind == RESULT");
            check(tr::wire::equal(r.children[1], *tr::wire::decode(b_path({"reply-ep"}))),
                  "REPLY dst fully consumed to /reply-ep at the client");
            check(r.children[4].type == type_t::VALUE && r.children[4].payload.size() == 4 &&
                      tr::detail::load_le<std::uint32_t>(r.children[4].payload) == kStored,
                  "REPLY payload == P's stored VALUE (byte-exact through the bus)");
        }
    }
    check(q_deliveries.load() == 0,
          "bystander Q delivered NOTHING (directed groups skip non-addressed peers)");

    // ----- 4) FWD WRITE through: the peer's LKV updates, RESULT acks. ---------
    const std::uint32_t kWritten = 0x0BADF00Du;
    {
        channel.b().send(b_fwd(fwd_op_t::WRITE, b_path({"net", "can", "can0", "n5", "a", "b"}),
                               b_path({"reply-ep"}), {}, b_value_u32(kWritten)));
    }
    const auto r_write = inbox.wait(kBudget);
    check(r_write.has_value(), "client received a REPLY for the forwarded WRITE via n5");
    if (r_write) {
        const auto dec = tr::wire::decode(*r_write);
        check(dec && dec->children.size() == 4 &&
                  value_u8(dec->children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "WRITE REPLY kind == RESULT (no payload)");
    }
    const auto stored = graph_p.read(vp);
    std::optional<tlv_t> inner;
    if (stored) {
        if (auto t = tr::wire::decode((*stored)->only())) inner = std::move(*t);
    }
    check(inner && inner->type == type_t::VALUE && inner->payload.size() == 4 &&
              tr::detail::load_le<std::uint32_t>(inner->payload) == kWritten,
          "P's /a/b LKV updated to the forwarded value (byte-exact)");

    // Statelessness of the transit: still no peer vertices, no label state.
    check(!graph_t_.find(path_t::parse("/n5")->key()).has_value(),
          "transit graph still untouched after forwarded READ+WRITE");

    // The loopback's receive thread is the one that forwarded the client's frames into
    // tcan_t, and it may still be finishing that send after the reply has come back. A
    // transport is not destroyed under a sender: its owner quiesces the senders first.
    // shutdown() joins that thread while tcan_t is alive; a CAN thread that still answers
    // "cli" afterwards only queues onto the stopped endpoint (#2396).
    channel.shutdown();
}

// ---------------------------------------------------------------------------
// Expiry: a silent peer leaves the enumeration after peer_ttl.
// ---------------------------------------------------------------------------

void test_peer_expiry() {
    std::printf("ADR-0044 expiry (silent peer leaves the listing):\n");

    fake_can_bus_t bus;
    tr::net::can_transport_t observer(
        tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
        {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "obs", std::chrono::milliseconds(150)});

    std::optional<tr::net::can_transport_t> ghost;
    ghost.emplace(
        tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
        tr::net::transport_can_config_t{0, 9, tr::net::can::can_frame_mode_t::CLASSIC, "ghost"});

    const auto names = [&] {
        std::set<std::string> out;
        observer.enumerate_peers([&](std::string_view p) { out.emplace(p); });
        return out;
    };
    check(wait_until([&] { return names() == std::set<std::string>{"n9"}; }, kBudget),
          "the announcing peer n9 is enumerated");
    ghost.reset();  // silence (a rebooted/unplugged board)
    check(wait_until([&] { return names().empty(); }, kBudget),
          "after peer_ttl of silence the peer expires from the enumeration");
}

// ---------------------------------------------------------------------------
// #1153 — a resolved endpoint is IDENTITY-scoped on this bus.
//
// The pointer keeps meaning the node it was resolved for: across that node's
// expiry, across a DIFFERENT peer arriving while it is gone, and across its own
// return. This is exactly the property a slot-named server (slot_server_t's
// `p<slot>`) does not have — there, a departed peer's name is inherited by
// whoever claims the freed slot, so a cached endpoint silently changes who it
// addresses. Pinning it here keeps the per-kind split documented on
// bus_link_t::peer_link honest: a future move to positional CAN naming would
// have to redden this test to land.
// ---------------------------------------------------------------------------

void test_resolved_endpoint_is_identity_scoped() {
    std::printf("#1153 identity-scoped endpoint (a cached pointer never inherits a stranger):\n");

    fake_can_bus_t bus;
    tr::net::can_transport_t observer(
        tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
        {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "obs", std::chrono::milliseconds(150)});

    const auto names = [&] {
        std::set<std::string> out;
        observer.enumerate_peers([&](std::string_view p) { out.emplace(p); });
        return out;
    };

    // --- n9 announces; resolve it ONCE and keep the pointer. ------------------
    std::atomic<int> n9_deliveries{0};
    auto n9_rx = [&](std::span<const std::byte>) { ++n9_deliveries; };
    std::optional<tr::net::can_transport_t> peer9;
    peer9.emplace(
        tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
        tr::net::transport_can_config_t{0, 9, tr::net::can::can_frame_mode_t::CLASSIC, "n9-first"});
    peer9->set_receiver(n9_rx);
    check(wait_until([&] { return names().count("n9") == 1; }, kBudget),
          "n9 announced, enumerates");

    tr::net::transport_t* const cached = observer.peer_link("n9");
    check(cached != nullptr, "n9 resolves to a directed endpoint");

    // #2237: the delivery path resolves by HANDLE, and answers what the name answers.
    const tr::net::peer_handle_t h9{9, tr::net::can_transport_t::kAnnouncedPeerGeneration};
    check(observer.peer_link_of(h9) == cached, "peer_link_of(n9's handle) is that endpoint");
    check(observer.peer_link_of(tr::net::peer_handle_t{}) == nullptr,
          "an invalid handle resolves to nothing");
    check(observer.peer_link_of(tr::net::peer_handle_t{can::kNodeMax + 1u, 1}) == nullptr,
          "a handle past the node-id space resolves to nothing");
    check(observer.peer_link_of(tr::net::peer_handle_t{9, 2}) == nullptr,
          "a handle at any other generation names no CAN peer");
    check(observer.peer_link_of(tr::net::peer_handle_t{3, 1}) == nullptr,
          "a node never heard resolves to nothing");

    // --- n9 falls silent: it stops RESOLVING, but the entry is never freed. ---
    peer9.reset();
    check(wait_until([&] { return names().count("n9") == 0; }, kBudget),
          "after peer_ttl of silence n9 leaves the enumeration");
    check(observer.peer_link("n9") == nullptr, "and a FRESH resolution of n9 now fails");
    check(observer.peer_link_of(h9) == nullptr, "and so does its handle (#2237)");

    // --- a different peer arrives while n9 is gone. It cannot inherit the name.
    std::atomic<int> n7_deliveries{0};
    auto n7_rx = [&](std::span<const std::byte>) { ++n7_deliveries; };
    tr::net::can_transport_t peer7(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                                   {0, 7, tr::net::can::can_frame_mode_t::CLASSIC, "n7-newcomer",
                                    std::chrono::milliseconds(150)});
    peer7.set_receiver(n7_rx);
    check(wait_until([&] { return names().count("n7") == 1; }, kBudget),
          "the newcomer n7 enumerates");
    check(observer.peer_link("n9") == nullptr,
          "n9 STILL does not resolve — an arriving peer inherits no departed peer's name");

    // --- n9 returns on the same node id: the CACHED pointer still means n9. ---
    peer9.emplace(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                  tr::net::transport_can_config_t{0, 9, tr::net::can::can_frame_mode_t::CLASSIC,
                                                  "n9-returned"});
    peer9->set_receiver(n9_rx);
    check(wait_until([&] { return names().count("n9") == 1; }, kBudget), "n9 returns to the bus");
    check(observer.peer_link_of(h9) == cached,
          "the returned n9's handle resolves to the same endpoint (#2237)");

    const std::vector<std::byte> directed(18, std::byte{0x5A});
    cached->send(directed);
    check(wait_until([&] { return n9_deliveries.load() >= 1; }, kBudget),
          "the pointer cached BEFORE the expiry delivered to the returned n9");
    // Sized to what this sink can actually have seen: n7 has been up throughout the
    // directed send and would have counted it had the endpoint addressed the newcomer.
    check(n7_deliveries.load() == 0, "and the newcomer n7 received nothing addressed to n9");
}

// ---------------------------------------------------------------------------
// #2237 — the by-handle door on a real CAN mount accepts only a handle this bus mints.
// ---------------------------------------------------------------------------

void test_peer_door_takes_only_minted_handles() {
    std::printf("#2237 by-handle door on a CAN mount (minted handles only):\n");
    fake_can_bus_t bus;
    graph_t graph;
    fwd_router_t router(graph);
    tr::net::can_transport_t tcan(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                                  {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "obs"});
    (void)router.attach_link("can0", tcan);

    constexpr std::uint32_t kGen = tr::net::can_transport_t::kAnnouncedPeerGeneration;
    std::array<char, tr::net::kPeerNameChars> scratch{};
    check(tcan.peer_name(tr::net::peer_handle_t{9, kGen + 1}, scratch).empty(),
          "peer_name refuses a generation this bus never mints");
    check(router.link_down("can0", tr::net::peer_handle_t{9, kGen + 1}) == 0,
          "so the door refuses that handle and evicts nothing");
    check(router.link_down("can0", tr::net::peer_handle_t{can::kNodeMax + 1u, kGen}) == 0,
          "and a node id past the bus's id space");
    check(router.link_down("can0", tr::net::peer_handle_t{9, kGen}) == 0,
          "a minted handle is accepted, heard or not, and reclaims 0 edges it never held");
}

// ---------------------------------------------------------------------------
// Per-distinct-node growth: many announcers all enumerate; re-announce is idempotent.
// ---------------------------------------------------------------------------

void test_peer_table_growth() {
    std::printf("ADR-0044 peer table (per-distinct-node growth, idempotent refresh):\n");

    fake_can_bus_t bus;
    tr::net::can_transport_t observer(tr::mem::make_poly<fake_link_t>(tr::mem::net_source(), bus),
                                      {0, 1, tr::net::can::can_frame_mode_t::CLASSIC, "obs"});

    // A raw injector announces hellos from many distinct nodes — TWICE, so a
    // re-announce refreshes its entry instead of growing the table.
    fake_link_t injector(bus);
    const std::uint16_t first = 100;
    const std::uint16_t last = 120;  // 21 nodes
    const auto flood = [&] {
        for (std::uint16_t node = first; node <= last; ++node) {
            can::advertise_t hello;
            hello.can_id = can::encode_can_id({0, node, tr::net::kCanControlEndpoint});
            hello.slice_count = 0;  // presence only
            const std::vector<std::byte> bytes = advertise_vec(hello);
            std::size_t off = 0;
            while (off < bytes.size()) {
                const std::size_t n =
                    std::min<std::size_t>(tr::net::can::kCanClassicMaxData, bytes.size() - off);
                tr::net::can_frame_data_t f;
                f.id = can::encode_can_id({0, node, tr::net::kCanControlEndpoint});
                f.fd = false;
                f.len = static_cast<std::uint8_t>(n);
                std::memcpy(f.data.data(), bytes.data() + off, n);
                injector.write_raw(f);
                off += n;
            }
        }
    };
    flood();
    flood();

    const auto names = [&] {
        std::set<std::string> out;
        observer.enumerate_peers([&](std::string_view p) { out.emplace(p); });
        return out;
    };
    std::set<std::string> expect;
    for (std::uint16_t node = first; node <= last; ++node)
        expect.insert("n" + std::to_string(node));
    check(wait_until([&] { return names() == expect; }, kBudget),
          "all 21 distinct announcers are enumerated (no artificial capacity)");
    check(names().size() == expect.size(),
          "re-announcing grew nothing — one entry per distinct node id");
}

}  // namespace

int main() {
    test_enumeration_and_forwarding();
    test_peer_expiry();
    test_resolved_endpoint_is_identity_scoped();
    test_peer_door_takes_only_minted_handles();
    test_peer_table_growth();
    return tr::testing::summary("transport_can_peers");
}
