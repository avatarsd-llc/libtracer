/**
 * @file
 * @brief #2923: a subscription push to a peer-named session reaches that session and no other;
 *        #3512: the accepting node subscribes toward a vertex of an inbound peer over its session.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A session on a peer-named TCP or WS listener subscribes to `/sink`; a write pushes the value
 * to it over its own directed endpoint. Between the push resolving that endpoint and offering
 * the frame to the session's egress, the session leaves and a new connection takes the same
 * slot. The new session did not subscribe, so it must not receive the push, and the push is
 * dropped and counted in `dropped_tx`.
 *
 * The push is parked at that point by the fault-injection seam `directed_send_hook_t::hook`. The
 * server's own thread reaches the seam too, replying to the clients' READs, so the hook is
 * installed before the server starts and cleared after it stops, and acts only on the test's
 * thread once armed (#3330). A FLAT listener's subscription belongs to the listener as a whole
 * (ADR-0082), so its pushes go to the listener and are not directed to a session; it has nothing to
 * check here.
 */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#if defined(LIBTRACER_TEST_HAS_TCP)
#include "libtracer/tcp/transport_tcp.hpp"
#endif
#if defined(LIBTRACER_TEST_HAS_WS)
#include "libtracer/ws/transport_ws.hpp"
#endif
#include "own_thread_links.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::status_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::check;
using tr::testing::make_value;
using tr::testing::session_in_slot;

using namespace std::chrono_literals;

/** @brief Records every frame a client receives. */
struct frame_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::vector<std::byte>> frames;

    /** @brief The receiver callable (bound by address via set_receiver(F&)). */
    void operator()(std::span<const std::byte> f) {
        {
            const std::lock_guard lock(m);
            frames.emplace_back(f.begin(), f.end());
        }
        cv.notify_all();
    }
    /** @brief True once a frame containing @p bytes arrived before @p timeout. */
    bool wait_holds(std::span<const std::byte> bytes, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return holds_locked(bytes); });
    }
    /** @brief True if any frame received so far contains @p bytes. */
    bool holds(std::span<const std::byte> bytes) {
        const std::lock_guard lock(m);
        return holds_locked(bytes);
    }

   private:
    bool holds_locked(std::span<const std::byte> bytes) const {
        return std::ranges::any_of(frames, [&](const std::vector<std::byte>& f) {
            return !std::ranges::search(f, bytes).empty();
        });
    }
};

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> raw(4);
    tr::detail::store_le<std::uint32_t>(raw, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief `FWD{WRITE /sink:subscribers[], SUBSCRIBER{PATH /display}}`: subscribe to `/sink`,
 *         delivered over the arrival session (the target names no mount here). */
std::vector<std::byte> b_subscribe() {
    std::vector<std::byte> field_body;
    tr::wire::emit_name(field_body, "subscribers");
    const std::byte element[1] = {std::byte{1}};  // index_mode = ELEMENT (append)
    tr::wire::emit_tlv(field_body, type_t::VALUE, opt_t{}, element);
    std::vector<std::byte> field;
    tr::wire::emit_tlv(field, type_t::FIELD, opt_t{.pl = true}, field_body);
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path({"display"}));
    return b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"cli"}), field, sub);
}

/** @brief `FWD{READ, dst=/other, src=/cli}`. */
std::vector<std::byte> b_read_other() {
    return b_fwd(fwd_op_t::READ, b_path({"other"}), b_path({"cli"}));
}

/** @brief `FWD{WRITE /sink:subscribers[<slot>], SUBSCRIBER{PATH <target>}}`: the append for no
 *         @p slot, else the `[N]` replace of that slot. */
std::vector<std::byte> b_subscribe_to(std::initializer_list<std::string_view> target,
                                      std::optional<std::uint32_t> slot) {
    std::vector<std::byte> field_body;
    tr::wire::emit_name(field_body, "subscribers");
    if (slot) {
        std::byte index[4];
        tr::detail::store_le<std::uint32_t>(index, *slot);
        tr::wire::emit_tlv(field_body, type_t::VALUE, opt_t{}, index);
    }
    const std::byte element[1] = {std::byte{1}};  // index_mode = ELEMENT
    tr::wire::emit_tlv(field_body, type_t::VALUE, opt_t{}, element);
    std::vector<std::byte> field;
    tr::wire::emit_tlv(field, type_t::FIELD, opt_t{.pl = true}, field_body);
    std::vector<std::byte> sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path(target));
    return b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"cli"}), field, sub);
}

/** @brief Poll until @p pred holds or @p limit passes. */
template <class Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

/** @brief Open @p c and wait until a READ of `/other` is answered: the session is up. */
template <class Client>
bool answered(Client& c, frame_sink_t& rx) {
    return eventually(
        [&] {
            c.send(b_read_other());
            return rx.wait_holds(b_value_u32(2), 50ms);
        },
        3s);
}

/** @brief Write @p mark to `/other`, then READ it over @p c until the answer carries it: every
 *         frame @p c sent before has been handled, since one session's frames run in order. */
template <class Client>
bool synced(Client& c, frame_sink_t& rx, graph_t& g, vertex_handle_t other, std::uint32_t mark) {
    (void)g.write(other, make_value(b_value_u32(mark)));
    return eventually(
        [&] {
            c.send(b_read_other());
            return rx.wait_holds(b_value_u32(mark), 50ms);
        },
        3s);
}

/**
 * @brief What the directed-send seam does once: A leaves and C takes A's slot.
 *
 * Set before the server starts. While it runs, only `driver` is read off the test's thread;
 * the rest is touched by the test's thread alone.
 */
struct reuse_t {
    std::thread::id driver;        /**< @brief The test's thread, the one the push runs on. */
    void (*leave)() = nullptr;     /**< @brief Drop A's client. */
    bool (*take_slot)() = nullptr; /**< @brief Connect C and wait until it holds slot 0. */
    bool armed = false;
    bool fired = false;
    bool reused = false;
};
reuse_t g_reuse;

/** @brief The seam: once armed, on the test's thread, A leaves and C holds A's slot. */
void reuse_slot() {
    if (std::this_thread::get_id() != g_reuse.driver || !std::exchange(g_reuse.armed, false)) {
        return;
    }
    g_reuse.fired = true;
    g_reuse.leave();                       // A leaves ...
    g_reuse.reused = g_reuse.take_slot();  // ... and C holds A's slot, next tenancy
}

/** @brief Clears the seam when it leaves scope, after the server declared later has stopped. */
struct hook_installed_t {
    hook_installed_t() { tr::net::detail::directed_send_hook_t::hook = reuse_slot; }
    ~hook_installed_t() { tr::net::detail::directed_send_hook_t::hook = nullptr; }
    hook_installed_t(const hook_installed_t&) = delete;
    hook_installed_t& operator=(const hook_installed_t&) = delete;
};

/** @brief The per-kind state the seam's plain-function callbacks reach. */
template <class Server, class Client>
struct kind_state_t {
    static inline std::unique_ptr<Client> a;
    static inline std::unique_ptr<Client> c;
    static inline frame_sink_t* rx_c = nullptr;
    static inline Server* server = nullptr;
    static inline std::uint16_t port = 0;
    static inline std::string a_name; /**< @brief A's session name, read once A is open. */
};

template <class Server, class Client, class Config>
void push_to_a_reused_slot(const char* kind) {
    std::printf("%s listener (peer-named): a slot reused between a push's resolve and its send:\n",
                kind);
    if constexpr (!tr::graph::kFaultInjection || !tr::net::kBusLinks) {
        std::printf("  SKIP: this build binds no fault-injection seams or no bus links\n");
        return;
    } else {
        using st = kind_state_t<Server, Client>;
        graph_t g;
        const vertex_handle_t sink =
            g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
        const vertex_handle_t other =
            g.register_vertex(*path_t::parse("/other"), role_t::STORED_VALUE);
        (void)g.write(sink, make_value(b_value_u32(1)));
        (void)g.write(other, make_value(b_value_u32(2)));
        fwd_router_t router(g);
        g_reuse = reuse_t{
            .driver = std::this_thread::get_id(),
            .leave = [] { st::a.reset(); },
            .take_slot =
                [] {
                    st::c = std::make_unique<Client>("127.0.0.1", st::port);
                    st::c->set_receiver(*st::rx_c);
                    (void)st::c->start_receiving();
                    if (!answered(*st::c, *st::rx_c)) return false;
                    const std::string now = session_in_slot(*st::server, 0);
                    return !now.empty() && now != st::a_name;
                },
        };
        const hook_installed_t hook;  // before the server's thread exists, cleared after it ends
        Server server(0, Config{.max_peers = 4, .peer_named = true});
        check(router.attach_link("cli", server), "  the listener is a routed child");
        frame_sink_t rx_a;
        frame_sink_t rx_c;
        st::server = &server;
        st::port = server.local_port();
        st::rx_c = &rx_c;
        st::a = std::make_unique<Client>("127.0.0.1", st::port);
        st::a->set_receiver(rx_a);
        (void)st::a->start_receiving();
        check(answered(*st::a, rx_a), "  session A is open and answered");
        st::a_name = session_in_slot(server, 0);
        st::a->send(b_subscribe());
        check(eventually(
                  [&] {
                      (void)g.write(sink, make_value(b_value_u32(5)));
                      return rx_a.wait_holds(b_value_u32(5), 50ms);
                  },
                  3s),
              "  A subscribed: a write pushes to A");

        const std::uint64_t dropped0 = server.drop_stats().dropped_tx;
        g_reuse.armed = true;
        (void)g.write(sink, make_value(b_value_u32(9)));
        g_reuse.armed = false;
        check(g_reuse.fired && g_reuse.reused, "  C took A's slot while the push was in flight");
        std::this_thread::sleep_for(300ms);
        check(!rx_c.holds(b_value_u32(9)), "  and C never receives A's push");
        check(server.drop_stats().dropped_tx > dropped0, "  the push is dropped and counted");
        st::c.reset();
        st::a.reset();
        (void)router.remove_child("cli");
    }
}

/**
 * @brief #3512: one connection used both ways. The accepting node's producer subscribes toward
 *        `/cli/<peer>/<vertex>`, a vertex of the peer that dialed it, and the push goes over that
 *        peer's own inbound session. The edge leaves with the session, a later session never
 *        receives it, and the listener's own name with a residual is still refused (RFC-0020).
 *        A bus-peer first hop binds only for the producer's owner: a peer's subscribe or `[N]`
 *        replace naming a sibling session's vertex is refused.
 *
 * Before #3512 the subscribe answered INVALID_PATH: the mount split refused every bus-peer first
 * hop, on the ground that the edge would broadcast, which stopped being true when an edge began
 * to store its peer's pair (#1941).
 */
template <class Server, class Client, class Config>
void subscribe_toward_an_inbound_peer(const char* kind) {
    std::printf("%s listener (peer-named): a subscription toward an inbound peer's vertex:\n",
                kind);
    if constexpr (!tr::net::kBusLinks) {
        std::printf("  SKIP: this build binds no bus links\n");
        return;
    } else {
        graph_t g;
        const vertex_handle_t sink =
            g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
        const vertex_handle_t other =
            g.register_vertex(*path_t::parse("/other"), role_t::STORED_VALUE);
        (void)g.write(other, make_value(b_value_u32(2)));
        fwd_router_t router(g);
        Server server(0, Config{.max_peers = 4, .peer_named = true});
        check(router.attach_link("cli", server), "  the listener is a routed child");
        frame_sink_t rx_a;
        auto a = std::make_unique<Client>("127.0.0.1", server.local_port());
        a->set_receiver(rx_a);
        (void)a->start_receiving();
        check(answered(*a, rx_a), "  session A is open and answered");
        const std::string a_name = session_in_slot(server, 0);
        check(!a_name.empty(), "  A holds slot 0");

        const auto bound = g.subscribe(*path_t::parse("/sink"),
                                       *path_t::parse("/cli/" + a_name + "/clock/offset"));
        check(bound.has_value(),
              "  the producer subscribes toward A's /clock/offset over A's session");
        check(eventually(
                  [&] {
                      (void)g.write(sink, make_value(b_value_u32(7)));
                      return rx_a.wait_holds(b_value_u32(7), 50ms);
                  },
                  3s),
              "  a producer write reaches A over its own inbound session");

        const auto bare = g.subscribe(*path_t::parse("/sink"), *path_t::parse("/cli/clock/offset"));
        check(!bare && bare.error() == status_t::INVALID_PATH,
              "  the listener's own name with a residual names no peer: INVALID_PATH (RFC-0020)");

        // A bus-peer first hop binds only for the producer's owner: a peer's subscribe naming a
        // sibling session's vertex is refused, by the append and by a `[N]` replace alike.
        frame_sink_t rx_b;
        auto b = std::make_unique<Client>("127.0.0.1", server.local_port());
        b->set_receiver(rx_b);
        (void)b->start_receiving();
        check(answered(*b, rx_b), "  session B is open and answered");
        const std::string b_name = session_in_slot(server, 1);
        check(!b_name.empty(), "  B holds slot 1");
        a->send(b_subscribe_to({"cli", b_name, "clock", "offset"}, std::nullopt));
        check(synced(*a, rx_a, g, other, 101) && g.own_subs(sink) == 1,
              "  A's subscribe toward B's vertex is refused: no edge is added");
        a->send(b_subscribe());  // an edge of A's own, delivered over A's session
        check(synced(*a, rx_a, g, other, 102) && g.own_subs(sink) == 2,
              "  A's subscribe of its own lands as slot 1");
        a->send(b_subscribe_to({"cli", b_name, "clock", "offset"}, 1u));
        check(synced(*a, rx_a, g, other, 103) && g.own_subs(sink) == 2,
              "  A's [1] replace toward B's vertex is refused: slot 1 keeps A's own edge");
        (void)g.write(sink, make_value(b_value_u32(11)));
        check(rx_a.wait_holds(b_value_u32(11), 1s), "  a write still reaches A");
        std::this_thread::sleep_for(300ms);
        check(!rx_b.holds(b_value_u32(11)), "  and never reaches B");

        a.reset();  // A's session ends; its departure evicts both edges that deliver to it
        check(eventually([&] { return g.own_subs(sink) == 0; }, 3s),
              "  A's departure evicts the edges toward A");
        frame_sink_t rx_c;
        auto c = std::make_unique<Client>("127.0.0.1", server.local_port());
        c->set_receiver(rx_c);
        (void)c->start_receiving();
        // `/other` now holds the last sync mark, not the 2 `answered` waits for.
        check(synced(*c, rx_c, g, other, 104), "  session C is open and answered");
        (void)g.write(sink, make_value(b_value_u32(8)));
        std::this_thread::sleep_for(300ms);
        check(!rx_c.holds(b_value_u32(8)), "  and a later session never receives A's push");
        c.reset();
        b.reset();
        (void)router.remove_child("cli");
    }
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
#if defined(LIBTRACER_TEST_HAS_TCP)
    push_to_a_reused_slot<tr::net::tcp_server_transport_t, tr::net::tcp_transport_t,
                          tr::net::tcp_server_config_t>("tcp");
    subscribe_toward_an_inbound_peer<tr::net::tcp_server_transport_t, tr::net::tcp_transport_t,
                                     tr::net::tcp_server_config_t>("tcp");
#endif
#if defined(LIBTRACER_TEST_HAS_WS)
    push_to_a_reused_slot<tr::net::ws_server_transport_t, tr::net::ws_client_transport_t,
                          tr::net::ws_server_config_t>("ws");
    subscribe_toward_an_inbound_peer<tr::net::ws_server_transport_t, tr::net::ws_client_transport_t,
                                     tr::net::ws_server_config_t>("ws");
#endif
    return tr::testing::summary("peer_push_tenancy");
}
