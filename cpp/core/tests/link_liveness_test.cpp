/**
 * @file
 * @brief RFC-0014 §4 S5 (#492) — the link-liveness ENGINE drives `link_state_t` through
 *        its DIAL state machine: dormant creation, a dial kicked by an op that is itself
 *        a counted drop (Amendment 5), self-heal with `backoff` while a standing binding
 *        holds, fail-fast on `RECONNECTING`, and close-to-dormant on the last release.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every transition is exercised DETERMINISTICALLY: the scripted transport factory below
 * starts each dial with its connect IN FLIGHT until the test queues its outcome, as a real
 * nonblocking dial does (#2857), so the in-flight states (`DIALING`, `RECONNECTING`
 * mid-attempt) are held open for inspection rather than raced; the published transitions
 * are then awaited on the connection vertex itself (`graph_t::await` in a re-read loop —
 * edge-triggered, no sleeps as rendezvous). Built under the sanitizer set like every
 * threaded test here.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/self_heal_link.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/tracer.hpp"
#include "link_teardown_table.hpp"
#include "own_thread_links.hpp"
#include "test_await.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"
#include "transport_vertex_test_access.hpp"

namespace {

using namespace std::chrono_literals;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::status_t;
using tr::net::conn_role_t;
using tr::net::fwd_router_t;
using tr::net::link_state_t;
using tr::net::transport_vertex_t;

using tr::testing::check;

/** @brief Live fake sockets — release-to-dormant must reap down to zero. */
std::atomic<int> g_socks_alive{0};
/** @brief Live fake sockets not yet shut down: a removal shuts every one down at once, so its
 *         peer sees the close, and `collect()` frees them (#2813, #2815). */
std::atomic<int> g_socks_open{0};

/**
 * @brief The engine's inner socket, controllable from the test: counts sends and can
 *        `die()` on demand (firing the down-notifier exactly as a remote hangup would).
 */
struct fake_sock_t final : tr::net::transport_t {
    /** @brief Frames this socket carried — the "the op was SERVED" census. */
    std::atomic<std::size_t> sent{0};

    fake_sock_t() {
        g_socks_alive.fetch_add(1);
        g_socks_open.fetch_add(1);
    }
    ~fake_sock_t() {
        if (on_destroy) on_destroy(this);
        shut_down();
        g_socks_alive.fetch_sub(1);
    }
    fake_sock_t(const fake_sock_t&) = delete;
    fake_sock_t& operator=(const fake_sock_t&) = delete;

    /** @brief Record the frame, then run @ref on_send; the wire itself is not under test. */
    void send(std::span<const std::byte>) override {
        sent.fetch_add(1);
        if (on_send) on_send();
    }
    void send(std::span<const std::span<const std::byte>>) override {
        sent.fetch_add(1);
        if (on_send) on_send();
    }
    /** @brief Run inside a send, while the engine's send holds this socket. */
    std::function<void()> on_send;

    /** @brief The connection closes; its peer would see it here. Idempotent. */
    void shut_down() override {
        if (!shut.exchange(true)) g_socks_open.fetch_sub(1);
    }
    /** @brief @ref shut_down has run. */
    std::atomic<bool> shut{false};

    /** @brief The remote hangup: fire the down-notifier (a protected base seam). */
    void die() { notify_down(); }
    /** @brief A frame from the far side, delivered on the calling thread as a receive thread
     *         would deliver it. */
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    /** @brief The connection coming up: fire the link-state notifier with `up = true`
     *         (#2147). */
    void come_up() {
        in_flight.store(false);
        notify_up();
    }

    /** @brief A dial whose connect is still in flight (#2857): not up until @ref come_up. */
    std::atomic<bool> in_flight{false};
    [[nodiscard]] bool link_up() const noexcept override { return !in_flight.load(); }
    /** @brief Set once the engine wired its notifier and started the socket. */
    std::atomic<bool> started{false};
    /** @brief Run by the destructor: the script forgets a socket the engine destroyed. */
    std::function<void(fake_sock_t*)> on_destroy;
    [[nodiscard]] bool start_receiving() override {
        started.store(true);
        return true;
    }
    /** @brief This socket's shed counts, as a stream link's tally would report them. */
    tr::net::transport_drop_stats_t drops{};
    [[nodiscard]] tr::net::transport_drop_stats_t drop_stats() const noexcept override {
        return drops;
    }
};

/**
 * @brief The scripted dial: each factory run REGISTERS itself (`attempts`) and takes the next
 *        queued verdict. With none queued, the dial's connect stays IN FLIGHT until the test
 *        queues one (@ref script), so an attempt in flight is a state the test holds open and
 *        inspects, not a race it hopes to win.
 */
struct dial_script_t {
    std::mutex m;
    std::condition_variable cv;
    std::deque<bool> outcomes;        /**< @brief Next attempts' verdicts (FIFO). */
    std::deque<fake_sock_t*> pending; /**< @brief Dials whose connect awaits a verdict. */
    bool auto_fail = false;           /**< @brief Empty queue answers DOWN immediately —
                                                  armed before a teardown, so no dial is
                                                  left in flight. */
    bool hold = false;                /**< @brief Keep the factory running until a verdict
                                                  is queued: the build window, in which the
                                                  engine holds no socket yet. Only from a
                                                  thread the test can let block. */
    int attempts = 0;                 /**< @brief Factory runs so far. */
    bool in_flight = false;           /**< @brief Build each socket with its connect in
                                                  flight (#2857), not up at construction. */
    std::vector<fake_sock_t*> built;  /**< @brief Every socket ever constructed. */
    tr::net::conn_settings_t last;    /**< @brief The settings the factory last saw. */

    /** @brief The next attempt's verdict: concludes the oldest dial in flight that awaits
     *         one (its connect comes up or fails), or else is queued for the next dial. */
    void script(bool up) {
        fake_sock_t* sock = nullptr;
        {
            const std::lock_guard l(m);
            if (pending.empty()) {
                outcomes.push_back(up);
            } else {
                sock = pending.front();
                pending.pop_front();
            }
            cv.notify_all();
        }
        if (sock == nullptr) return;
        if (up) {
            sock->come_up();
        } else {
            sock->die();
        }
    }

    /** @brief Block until the factory has run @p n times total (the attempt rendezvous). */
    [[nodiscard]] bool await_attempts(int n) {
        std::unique_lock l(m);
        return cv.wait_for(l, 10s, [&] { return attempts >= n; });
    }
};

/**
 * @brief Arms the script's auto-fail on scope exit — declared AFTER the
 *        `transport_vertex_t`, so it runs BEFORE the engines' teardown: a dial a teardown
 *        starts is refused at once instead of being left in flight.
 */
struct script_guard_t {
    dial_script_t& s;
    ~script_guard_t() {
        const std::lock_guard l(s.m);
        s.auto_fail = true;
        s.cv.notify_all();
    }
};

/** @brief The `fake` kind's factory over @p s : each run is one attempt, answered by the
 *         script. */
tr::net::transport_factory_t fake_factory(dial_script_t* s) {
    return [s](const tr::net::conn_settings_t& settings, const tr::wire::tlv_node_t*,
               tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
        std::unique_lock l(s->m);
        s->last = settings;
        ++s->attempts;
        s->cv.notify_all();
        if (s->hold) s->cv.wait(l, [&] { return !s->outcomes.empty() || s->auto_fail; });
        const bool pending = s->outcomes.empty();
        if (pending && s->auto_fail) return std::unexpected(status_t::TRANSPORT_DOWN);
        const bool up = pending || s->outcomes.front();
        if (!pending) s->outcomes.pop_front();
        if (!up) return std::unexpected(status_t::TRANSPORT_DOWN);
        auto sock = tr::mem::make_poly<fake_sock_t>(src);
        sock->in_flight.store(pending || s->in_flight);
        sock->on_destroy = [s](fake_sock_t* gone) {
            const std::lock_guard g(s->m);
            std::erase(s->pending, gone);
        };
        s->built.push_back(sock.get());
        if (pending) s->pending.push_back(sock.get());
        return sock;
    };
}

/**
 * @brief Register the scripted `fake` kind (engine-managed) and its DIAL module.
 *
 * @p script MUST be declared before the `transport_vertex_t` (the engine's factory copy
 * holds its address for the engine's lifetime — the usual test stack order).
 */
void declare_fake_engine_module(transport_vertex_t& net, dial_script_t& script) {
    net.register_transport_type(
        "fake", fake_factory(&script),
        tr::net::transport_kind_traits_t{.self_heal_dial = true, .delivers_ropes = false});
    (void)net.register_module("fake-client", "fake", conn_role_t::DIAL);
}

/** @brief The published 1-byte liveness VALUE at @p path (0xFF = absent/unwritten). */
std::uint8_t state_byte(graph_t& g, std::string_view path) {
    const auto h = g.find(path_t::parse(path)->key());
    if (!h) return 0xFF;
    const auto v = g.read(*h);
    if (!v) return 0xFF;
    const auto bytes = (*v)->materialize().bytes();
    return bytes.empty() ? 0xFF : static_cast<std::uint8_t>(bytes.back());
}

/**
 * @brief Await the vertex publishing @p want — the edge-triggered rendezvous: re-read,
 *        and between reads block on `graph_t::await` (never a sleep). The 10 s cap is a
 *        BACKSTOP for a genuinely broken engine, not a synchronization window.
 */
[[nodiscard]] bool await_state(graph_t& g, std::string_view path, link_state_t want) {
    const auto parsed = path_t::parse(path);
    if (!parsed) return false;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (state_byte(g, path) != static_cast<std::uint8_t>(want)) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        (void)tr::testing::await_within(g, *parsed, 100ms);
    }
    return true;
}

/** @brief One dropped-frame census read off the engine link. */
std::uint64_t dropped_tx(transport_vertex_t& net, std::string_view qualified) {
    tr::net::transport_t* const link = tr::testing::link_of(net, qualified);
    return link != nullptr ? link->drop_stats().dropped_tx : ~0ULL;
}

/** @brief The creating SPEC for the engine-managed `fake` kind, endpoint-door spelling. */
tr::view::view_t fake_spec(std::string_view name, std::uint32_t backoff_ms,
                           std::uint32_t connect_timeout_ms = 0) {
    tr::net::conn_spec_t spec(name);
    spec.kind("fake").addr("203.0.113.1").port(9);
    if (backoff_ms != 0) spec.backoff_ms(backoff_ms);
    if (connect_timeout_ms != 0) spec.connect_timeout_ms(connect_timeout_ms);
    return spec.view();
}

void test_engine_creation_is_dormant() {
    std::printf("S5: an engine-managed DIAL creation mints the vertex DORMANT, no socket:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test

    const auto w = node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));
    check(w.has_value(), "SPEC{a, kind=fake} creates via the creator endpoint");
    check(node.find(path_t::parse("/net/fake-client/a")->key()).has_value(),
          "the connection vertex exists (creation is explicit, RFC-0014 §3)");
    check(
        state_byte(node, "/net/fake-client/a") == static_cast<std::uint8_t>(link_state_t::DORMANT),
        "the vertex value is DORMANT (0x00) — refcount 0, no socket (RFC-0014 §4)");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 0, "the factory has NOT run — creation dials nothing");
    }
    check(net.settings_of("net/fake-client/a").has_value() &&
              net.settings_of("net/fake-client/a")->backoff_ms == 1,
          "the parsed settings carry the SPEC's backoff");

    // A misconfigured SPEC is refused AT CREATION, not deferred to the first dial: the
    // universal DIAL keys are gated even though the factory does not run.
    tr::net::conn_spec_t bad("b");
    bad.kind("fake");  // no addr, no port
    const auto wb = node.write(path_t("/net/fake-client/conn"), bad.view());
    check(!wb.has_value() && wb.error() == status_t::TYPE_MISMATCH,
          "a DIAL SPEC without addr/port refuses TYPE_MISMATCH at the write");
}

/**
 * @brief A pass-through source that runs a hook once, on the draw of the birth write's value.
 *
 * The hook runs in creation's phase 2, after the link is routable and before the birth state
 * is written: the window #2353 is about, held open without a sleep. `learn` records what a
 * liveness value's segment draws, so the test names no allocator layout.
 */
class birth_window_source_t final : public tr::mem::block_source_t {
   public:
    birth_window_source_t() noexcept : block_source_t("birth_window") {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (learning_) learned_ = bytes;
        if (armed_ && bytes == learned_ && armed_.exchange(false)) hook_();
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }

    /** @brief Record the size a 5-byte liveness value's segment draws from this source. */
    void learn(tr::mem::mem_backend_t& backend) {
        learning_ = true;
        (void)tr::view::segment_alloc(backend, 5);
        learning_ = false;
    }
    /** @brief Run @p hook on the next draw of the learned size. */
    void arm(std::function<void()> hook) {
        hook_ = std::move(hook);
        armed_ = true;
    }

   private:
    bool learning_ = false;
    std::size_t learned_ = 0;
    std::atomic<bool> armed_{false};
    std::function<void()> hook_;
};

void test_send_before_birth_write_is_not_hidden() {
    std::printf("#2353: a send before the birth write does not hide the first state change:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    birth_window_source_t src;
    graph_t node(src);
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    script.script(true);
    src.learn(node.value_backend());

    bool routable = false;
    src.arm([&] {
        tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");
        routable = link != nullptr;
        if (!routable) return;
        const std::byte frame[1] = {std::byte{0x00}};
        link->send(frame);
        // Give a dial the send started every chance to report before the birth write: its UP
        // would then be the write the birth state overwrites.
        {
            std::unique_lock l(script.m);
            if (!script.cv.wait_for(l, 300ms, [&] { return script.attempts >= 1; })) return;
        }
        (void)await_state(node, "/net/fake-client/a", link_state_t::UP);
    });
    const auto w = node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));
    check(w.has_value(), "the connection is created");
    check(routable, "the send ran inside the window, on the routable link");
    check(dropped_tx(net, "net/fake-client/a") == 1, "the early send is a counted drop");
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "the vertex leaves DORMANT and reads UP once the link is up");
    const std::lock_guard l(script.m);
    check(script.attempts == 1, "the early send kicked exactly one dial");
}

void test_op_autowakes_and_dials() {
    std::printf("S5: an op on a dormant link is a counted drop that kicks the dial (Am. 5):\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    // An 8 s connect_timeout, so a send that waited out the attempt in flight would take all of
    // it; the never-wait path performs no wait at all — half of it is margin, not a window.
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1, 8000));
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");
    check(link != nullptr, "link_of answers the engine link");
    check(!link->link_up(), "link_up() is false while dormant (#1059)");

    // RFC-0014 Amendment 5: the op never waits. It is dropped and counted on the calling
    // thread, and the dial it kicked starts there with its connect in flight, so DIALING is
    // held open for the second send below.
    const std::byte frame[1] = {std::byte{0x00}};
    const auto t0 = std::chrono::steady_clock::now();
    link->send(frame);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    check(elapsed < 4s, "a send on a DORMANT link returns at once — no connect_timeout wait");
    check(dropped_tx(net, "net/fake-client/a") == 1, "...and its frame is a counted drop");
    check(script.await_attempts(1), "the send kicked a dial (the factory ran)");
    check(await_state(node, "/net/fake-client/a", link_state_t::DIALING),
          "the vertex publishes DIALING (0x01) while the attempt is in flight");
    const auto t1 = std::chrono::steady_clock::now();
    link->send(frame);
    check(std::chrono::steady_clock::now() - t1 < 4s && dropped_tx(net, "net/fake-client/a") == 2,
          "a send on a DIALING link is a counted drop at once, too");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "...and starts no second attempt");
    }
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "the vertex publishes UP (0x03) on the successful dial");
    check(link->link_up(), "link_up() is true once UP");
    check(link->sweep(100, 50) == 0 && link->sweep(200, 150) == 0 && link->link_up(),
          "the engine forwards the liveness check (#2198) and an idle socket is kept");
    check(script.built.size() == 1 && script.built[0]->sent.load() == 0,
          "neither dropped frame reached the new socket");

    // While UP, ops go straight through — no second dial.
    link->send(frame);
    check(script.built[0]->sent.load() == 1, "an op on an UP link sends directly");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "no re-dial happened for an op on an UP link");
    }
    check(script.last.connect_timeout_ms == 8000, "the factory sees the SPEC's connect_timeout");
}

void test_lone_oneshot_failure_redormants() {
    std::printf("S5: a lone one-shot's failed dial re-dormants — NO background retry:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");

    script.script(false);  // pre-queued: the attempt concludes without blocking
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);  // returns at once: link-down, dropped; the kicked attempt fails
    check(dropped_tx(net, "net/fake-client/a") == 1, "the op was dropped (link-down) and counted");
    check(script.await_attempts(1), "...and kicked one dial");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "the vertex re-publishes DORMANT — refcount 0 means no self-heal (RFC-0014 §4)");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "exactly ONE attempt ran — no background retry began");
    }
    check(script.last.connect_timeout_ms == tr::net::kDefaultConnectTimeoutMs,
          "an absent connect_timeout resolves to the engine default (RFC-0014 §4)");
}

void test_loss_at_refcount_zero_redormants() {
    std::printf("S5: loss while UP at refcount 0 → DORMANT, NO background retry (§4.1 MUST 2):\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");

    // Wake by op only — NO acquire, so the socket comes up with refcount 0 the whole
    // time. Keeping it up past the op is §4.1's MAY, which this engine exercises.
    script.script(true);  // pre-queued: the attempt concludes without blocking
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);  // dropped (Amendment 5); it kicks the dial
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "the op-woken link is UP with no standing binding (§4.1's MAY: up until loss)");
    link->send(frame);
    check(script.built.size() == 1 && script.built[0]->sent.load() == 1, "an op once UP is SERVED");

    // The remote hangs up with nothing holding the link: dormant, and the retry loop must
    // never start (§4.1 MUST 1/MUST 2 — the arm the S7 vectors pin).
    script.built[0]->die();
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "loss at refcount 0 re-publishes DORMANT — no self-heal (RFC-0014 §4.1)");
    // The reap is the bounded POSITIVE rendezvous for "the engine has finished handling
    // the loss"; with backoff at 1 ms a retry loop would have dialed many times over by
    // the time the dead socket is destroyed. Same backstop shape as the release path.
    (void)net.sweep(0, 0);  // the application's call destroys the parked sockets (#2304)
    check(g_socks_alive.load() == 0, "the dead socket was destroyed (no socket at rest)");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "exactly ONE attempt ever ran — no background retry began");
    }

    // Dormant again means dormant in full: the NEXT op wakes it exactly as the first did.
    script.script(true);
    link->send(frame);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "an op after the loss re-wakes the link");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 2, "the fresh dial is the op's own — the second attempt overall");
    }
    link->send(frame);
    check(script.built.size() == 2 && script.built[1]->sent.load() == 1,
          "an op once UP again is served on a freshly constructed socket");
}

void test_standing_binding_selfheals() {
    std::printf("S5: loss while a standing binding holds → RECONNECTING, backoff retry, UP:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"),
                     fake_spec("a", /*backoff_ms=*/1, /*connect_timeout_ms=*/8000));

    // The standing binding (RFC-0014 §4): acquire kicks the dormant link toward UP.
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");

    // Remote hangup: the engine must self-heal, not evict. First retry FAILS (backoff
    // path), second succeeds.
    script.built[0]->die();
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING),
          "loss with refcount > 0 publishes RECONNECTING (0x02)");
    check(script.await_attempts(2), "the self-heal loop dialed again");
    // While the retry attempt's connect is in flight, ops FAIL FAST — never block on a
    // dead peer (RFC-0014 §4). The elapsed bound is what distinguishes fail-fast from a
    // timeout-drop: this connection's connect_timeout is 8 s (see fake_spec below), so a
    // send that waited out the in-flight attempt would take all of it, while the genuine
    // fail-fast path performs no wait at all — half the timeout is margin, not a window.
    const std::uint64_t drops_before = dropped_tx(net, "net/fake-client/a");
    const std::byte frame[1] = {std::byte{0x00}};
    const auto t0 = std::chrono::steady_clock::now();
    tr::testing::link_of(net, "net/fake-client/a")->send(frame);
    const auto elapsed = std::chrono::steady_clock::now() - t0;
    check(dropped_tx(net, "net/fake-client/a") == drops_before + 1,
          "an op on a RECONNECTING link is dropped and counted");
    check(elapsed < 4s, "and it failed FAST — no connect_timeout wait on a healing link");
    // No app clock drives this link (no `sweep` call), so that op, an event, released the
    // next attempt (#2304): retry #1 concludes down and retry #2 follows at once.
    script.script(false);
    check(script.await_attempts(3), "the op on the healing link released the next retry");
    script.script(true);  // retry #2 succeeds
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "self-heal reaches UP again (up → reconnecting → up)");
    check(script.built.size() == 3, "the heal constructed a fresh socket per dial");

    // The last release closes the healthy socket: refcount → 0 → close, dormant (§4).
    check(net.release_link("net/fake-client/a").has_value(), "release_link drops the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "the last release re-dormants the link");
    (void)net.sweep(0, 0);  // the application's call destroys the parked sockets (#2304)
    check(g_socks_alive.load() == 0, "the closed socket was destroyed (no socket at rest)");
}

/**
 * @brief A retired socket's drops stay the link's (#2788, #2816): the counts a socket shed
 *        before it went down are still in the link's `drop_stats` once the heal has a new
 *        socket up, and the new socket's add to them.
 */
void test_drops_survive_a_redial() {
    std::printf("S5: a retired socket's shed counts survive the re-dial:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");
    script.built[0]->drops = {.dropped_rx = 2, .malformed_rx = 1, .dropped_tx = 3};
    check(link->drop_stats().dropped_tx == 3, "the live socket's drops are the link's");

    script.built[0]->die();
    check(script.await_attempts(2), "the loss re-dialled");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the heal is UP again");
    check(script.built.size() == 2, "on a fresh socket");
    script.built[1]->drops = {.dropped_rx = 1, .malformed_rx = 0, .dropped_tx = 4};
    const tr::net::transport_drop_stats_t after = link->drop_stats();
    check(after.dropped_tx == 7 && after.dropped_rx == 3 && after.malformed_rx == 1,
          "the retired socket's three counts are kept, the new socket's added");

    check(net.release_link("net/fake-client/a").has_value(), "release_link drops the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT), "dormant again");
    check(link->drop_stats().dropped_tx == 7, "a release keeps them too");
    (void)net.sweep(0, 0);
}

/**
 * @brief A drop a send sheds on a socket after its retirement is the link's too (#2788,
 *        #2816): the send holds the old socket while it goes down, sheds on it after the
 *        engine took its counts, and the engine adds that when the socket's last hold goes.
 */
void test_a_drop_after_retirement_survives() {
    std::printf("S5: a drop shed on a retired socket by a send still holding it survives:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");
    fake_sock_t* const old = script.built[0];
    old->drops = {.dropped_rx = 0, .malformed_rx = 0, .dropped_tx = 2};
    // Inside the send: the socket goes down (the engine retires it and takes its 2), then this
    // send sheds 5 more on it while it still holds the socket.
    old->on_send = [old] {
        old->on_send = nullptr;
        old->die();
        old->drops.dropped_tx += 5;
    };
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);
    check(link->drop_stats().dropped_tx == 2, "the retired socket's count at its retirement");
    (void)net.sweep(0, 0);  // the reap drops the last hold on the retired socket
    check(link->drop_stats().dropped_tx == 7,
          "the drops it shed after its retirement joined the link's when its last hold went");
    check(net.release_link("net/fake-client/a").has_value(), "release_link drops the hold");
    (void)net.sweep(0, 0);
}

/** @brief An up from the live socket is not a loss (#2147): no heal, no retry, no state
 *         change, and the next op is served on the same socket. */
void test_up_from_live_socket_heals_nothing() {
    std::printf("S5: an up from the live socket heals nothing — still UP, no retry:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));

    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");

    script.built[0]->come_up();
    // A loss here would flip the state at once (ops fail fast), so the op right after the up
    // tells a heal apart without waiting for one: it is served, not dropped.
    const std::uint64_t drops_before = dropped_tx(net, "net/fake-client/a");
    const std::byte frame[1] = {std::byte{0x00}};
    tr::testing::link_of(net, "net/fake-client/a")->send(frame);
    check(dropped_tx(net, "net/fake-client/a") == drops_before && script.built[0]->sent.load() == 1,
          "the op after the up is served on the same socket, not dropped");
    check(state_byte(node, "/net/fake-client/a") == static_cast<std::uint8_t>(link_state_t::UP),
          "the published state is still UP");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1 && script.built.size() == 1,
              "no retry was dialed and no socket built");
    }
    check(net.release_link("net/fake-client/a").has_value(), "release_link drops the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "the last release re-dormants the link");
}

void test_release_during_heal_stops_retry() {
    std::printf("S5: the last release DURING a heal stops the retry loop (dormant, no dial):\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));

    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");
    script.built[0]->die();
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING), "the heal begins");
    check(script.await_attempts(2), "a retry attempt is in flight (its connect pending)");
    // Release while the attempt is in flight: the loop must stop at its next gate.
    check(net.release_link("net/fake-client/a").has_value(), "release during the heal");
    script.script(false);  // the in-flight attempt concludes down
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "refcount 0 at the gate → dormant, stop retrying (RFC-0014 §4)");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 2, "no further attempt ran after the last release");
    }
}

void test_remove_while_healing_tears_down() {
    std::printf("S5: NAME-removal during a heal stops the engine and retires the vertex:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));

    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(false);  // first attempt fails → heal loop (refs > 0)
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING),
          "the engine is healing");
    // The engine joins its in-flight attempt on teardown, so the script must keep
    // answering: arm auto-fail BEFORE the remove (a real factory's own connect deadline
    // is what bounds this wait in production — the join is bounded, not instant).
    {
        const std::lock_guard l(script.m);
        script.auto_fail = true;
        script.cv.notify_all();
    }
    const auto rm = node.write(path_t("/net/fake-client/conn"), tr::net::conn_remove("a"));
    check(rm.has_value(), "NAME{a} removes the healing connection (hard teardown)");
    check(!node.find(path_t::parse("/net/fake-client/a")->key()).has_value(),
          "the vertex is retired — no ghost engine keeps publishing");
    check(g_socks_open.load() == 0, "the removal shut every socket down: the peer sees the close");
    node.collect();
    check(g_socks_alive.load() == 0, "collect() frees every socket the removal shut down");
}

/**
 * @brief #2304 — the heal's retries are spaced by `backoff` on the APPLICATION's clock: a fake
 *        `now` passed to `sweep` is the only time the engine sees, and a pending reconnect
 *        always answers a non-zero next-due time.
 */
void test_backoff_runs_on_the_app_now() {
    std::printf("#2304: backoff is compared against the app's now through the node door:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/100));
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");

    // Every call below goes through the door an application uses, transport_vertex_t::sweep.
    check(net.sweep(1000, 1000) == 0, "a dormant link answers nothing due");
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");

    // The loss starts the heal's first attempt at once; it fails.
    script.script(false);
    if (!script.built.empty()) script.built[0]->die();
    check(script.await_attempts(2), "the loss started the first retry");
    check(net.sweep(1000, 1000) == 1100, "the first sweep stamps the wait: now + backoff");
    check(net.sweep(1099, 1099) == 1100, "one tick short of backoff: still due at the stamp");
    // Retry #2 is released by the clock; its connect stays in flight (no outcome queued), and
    // the wait is now the dial's own: `connect_timeout`, the 5 s default, from this call.
    check(net.sweep(1100, 1100) == 6100,
          "backoff elapsed on the app's clock: the retry starts, bounded by connect_timeout");
    check(script.await_attempts(3), "...and the factory ran the retry");
    // The app drives the clock now, so traffic no longer starts retries. An op or acquire that
    // did would also restart the wait's stamp, which the next answer would show at once.
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);
    check(net.acquire_link("net/fake-client/a").has_value(), "a second standing binding");
    check(net.sweep(1150, 1150) == 6100,
          "neither the op nor the acquire touched the clock's stamp");
    check(net.sweep(6099, 6099) == 6100, "one tick short of connect_timeout: still in flight");
    // An attempt older than connect_timeout on the app's clock is abandoned, a failed one.
    check(net.sweep(6100, 6100) == 6200, "the dial is abandoned, and the next waits backoff");
    check(state_byte(node, "/net/fake-client/a") ==
              static_cast<std::uint8_t>(link_state_t::RECONNECTING),
          "the abandoned dial leaves the link RECONNECTING");
    check(net.sweep(6150, 6150) == 6200, "and nothing is due before the stamp");

    // The next retry comes UP; the abandoned dial's late verdict changes nothing.
    script.script(true);
    check(net.sweep(6200, 6200) == 0, "the clock released the retry, which came UP at once");
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the heal reaches UP");
    check(net.sweep(9000, 9000) == 0, "an UP link with an idle socket answers nothing due");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 4,
              "four attempts: the acquire's, the loss's, and two the app's clock released");
    }
    (void)net.release_link("net/fake-client/a");
    (void)net.release_link("net/fake-client/a");
}

/**
 * @brief #2304 — with no `sweep` ever called, a standing binding still heals: each op or
 *        acquire on the reconnecting link starts one attempt, and nothing else does (no spin).
 */
void test_unclocked_heal_retries_on_events() {
    std::printf("#2304: with no app clock, a heal retries on events and never spins:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");

    script.script(false);
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING),
          "the acquire's dial failed under a standing binding: RECONNECTING");
    // A spinning retry would dial thousands of times in this window; a time-driven one,
    // with backoff at 1 ms, hundreds. The engine has no clock, so it dials none.
    const auto until = std::chrono::steady_clock::now() + 50ms;
    while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "no event, no attempt: the heal waits without a timer");
    }

    script.script(false);
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);
    check(script.await_attempts(2), "an op on the reconnecting link started one retry");
    script.script(true);
    check(net.acquire_link("net/fake-client/a").has_value(), "a second standing binding");
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "the acquire started the next retry, which came UP");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 3, "one attempt per event");
    }
    (void)net.release_link("net/fake-client/a");
    (void)net.release_link("net/fake-client/a");
}

/**
 * @brief #2857 — traffic during a dial in flight is remembered: if that dial fails, ONE retry
 *        starts at once, as the traffic would have started it. That retry consumes the
 *        memory: when it is refused at once, nothing retries again until another event.
 */
void test_traffic_during_a_dial_retries_once() {
    std::printf("#2857: traffic during a dial in flight earns exactly one immediate retry:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");
    const auto attempts = [&] {
        const std::lock_guard l(script.m);
        return script.attempts;
    };
    const auto quiet = [] {  // a spinning retry would dial thousands of times in this window
        const auto until = std::chrono::steady_clock::now() + 100ms;
        while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
    };

    script.script(true);
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the first dial came UP");

    // The loss starts one attempt, whose connect stays in flight.
    {
        const std::lock_guard l(script.m);
        script.in_flight = true;
    }
    script.script(true);
    script.built[0]->die();
    check(script.await_attempts(2), "the loss started one attempt");
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING),
          "RECONNECTING while its connect is in flight");
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);  // traffic during the dial: remembered, not a second dial
    quiet();
    check(attempts() == 2, "no second dial while one is in flight");

    // That connect is refused: the remembered traffic starts ONE retry, at once...
    script.script(false);  // ...which the factory refuses at once.
    script.built[1]->die();
    check(script.await_attempts(3), "the refused connect was followed by one immediate retry");
    quiet();
    check(attempts() == 3, "and that retry, refused at once, did not re-arm itself");
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING), "RECONNECTING");

    // Only another event starts the next one. Its connect stays in flight too, and traffic
    // during it is remembered again.
    script.script(true);
    link->send(frame);
    check(script.await_attempts(4), "the next traffic started the next attempt");
    link->send(frame);
    // Refused: the remembered traffic's one retry, whose own connect is refused in turn.
    script.script(true);
    script.built[2]->die();
    check(script.await_attempts(5), "one immediate retry for the traffic during attempt 4");
    script.built[3]->die();
    quiet();
    check(attempts() == 5, "that retry's own refusal starts nothing: the memory was spent");

    {
        const std::lock_guard l(script.m);
        script.in_flight = false;
    }
    script.script(true);
    link->send(frame);
    check(script.await_attempts(6), "the next traffic started the next attempt");
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "which came UP");
    check(attempts() == 6, "one attempt per event, and one per remembered traffic");

    // Traffic while the attempt is still being built (before the engine holds its socket)
    // is remembered the same way. The factory is held, so the loss that starts the dial is
    // reported from a thread of its own.
    {
        const std::lock_guard l(script.m);
        script.hold = true;
        script.in_flight = true;
    }
    std::thread loss([&] { script.built[4]->die(); });
    check(script.await_attempts(7), "the loss started one attempt");
    link->send(frame);  // the factory is still running
    script.script(true);
    loss.join();
    {
        const std::lock_guard l(script.m);
        script.hold = false;
        script.in_flight = false;  // the retry connects at once
    }
    script.script(true);
    script.built[5]->die();
    check(script.await_attempts(8), "its failure was followed by one immediate retry");
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "which came UP");
    check(attempts() == 8, "exactly one");
    (void)net.release_link("net/fake-client/a");
}

/**
 * @brief RFC-0014 §4 close-on-last-release, with the dial still being built: the last
 *        standing release lands while the factory runs, and the socket it returns is
 *        parked. The link ends `DORMANT` and never comes `UP` at refcount 0.
 */
void test_last_release_during_a_build_closes() {
    std::printf("RFC-0014 §4: the last release during a dial's build closes it:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    {
        const std::lock_guard l(script.m);
        script.hold = true;  // the factory runs until a verdict is queued
    }
    // The binding's own thread runs the dial it demands, so it blocks in the build window.
    std::thread binder([&] { (void)net.acquire_link("net/fake-client/a"); });
    check(script.await_attempts(1), "the binding started a dial, still being built");
    check(net.release_link("net/fake-client/a").has_value(),
          "the last standing release lands during the build");
    {
        const std::lock_guard l(script.m);
        script.hold = false;
    }
    script.script(true);  // the factory returns a socket that is already up
    binder.join();
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT), "the link ends DORMANT");
    (void)net.sweep(0, 0);  // destroys the parked socket off a callback thread
    check(
        state_byte(node, "/net/fake-client/a") == static_cast<std::uint8_t>(link_state_t::DORMANT),
        "and does not come UP at refcount 0");
    check(script.attempts == 1, "nothing dials again");
    check(g_socks_alive.load() == 0, "the built socket was parked and destroyed, never adopted");
}

/**
 * @brief A publish the owner refuses (its thread holds the owner's lock) stays owed: the next
 *        send publishes it, then the state after it, though the socket came up at adoption
 *        and no up report follows.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_refused_publish_is_sent_by_the_next_op() {
    if constexpr (kOn) {
        std::printf("a refused publish goes out with the next op:\n");
        tr::net::conn_settings_t settings;
        settings.addr = "203.0.113.1";
        settings.port = 9;
        auto engine = std::make_unique<tr::net::self_heal_link_t>(
            [](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
               tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                return tr::mem::make_poly<fake_sock_t>(src);  // up at construction
            },
            settings, std::span<const std::byte>{}, false, tr::mem::default_root());
        bool refuse = true;
        std::vector<link_state_t> written;
        engine->set_liveness_publisher([&](link_state_t s) {
            if (refuse) return false;
            written.push_back(s);
            return true;
        });
        for (auto s = engine->born(); s; s = engine->born()) written.push_back(*s);
        written.clear();  // the birth state, if any, is not under test
        const std::byte frame[1] = {std::byte{0x01}};
        engine->send(std::span<const std::byte>(frame));  // dials; its DIALING is refused
        check(written.empty(), "the refused DIALING was not written");
        refuse = false;
        engine->send(std::span<const std::byte>(frame));
        check(written.size() == 2 && written[0] == link_state_t::DIALING &&
                  written[1] == link_state_t::UP,
              "the next send publishes DIALING, then UP");
        engine->stop();
    }
}

/** @brief The `:subscribers[N]` eviction sentinel — an empty `STATUS` (RFC-0009 §D.1). */
tr::view::view_t evict_sentinel() {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, tr::wire::type_t::STATUS, tr::wire::opt_t{},
                       std::span<const std::byte>{});
    return tr::testing::make_value(out);
}

/** @brief Clear `:subscribers[slot]` of @p producer, the way an unsubscribing peer does. */
[[nodiscard]] bool clear_slot(graph_t& g, std::string_view producer, std::size_t slot) {
    std::string spelled(producer);
    spelled += ":subscribers[" + std::to_string(slot) + "]";
    const auto field = path_t::parse(spelled);
    const auto v = g.find(path_t::parse(producer)->key());
    return field.has_value() && v.has_value() &&
           g.write(*v, field->field(), evict_sentinel()).has_value();
}

/** @brief The producer's own subscription over a link that heals: it stays when a connection
 *         closes. */
constexpr tr::graph::delivery_policy_t kPermanent{tr::graph::delivery_policy_t::kPermanent};

/**
 * @brief #1816 — the routing plane drives the refcount: a subscription routed through a
 *        dormant engine link brings it up, keeps it self-healing, and its teardown is the
 *        last standing release. No `acquire_link` / `release_link` call appears here.
 */
void test_routed_subscription_holds_the_link() {
    std::printf("#1816: a routed subscription holds the link through the refcount alone:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    (void)node.register_vertex(path_t("/sensor"), tr::graph::role_t::STORED_VALUE);

    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/display/val"), kPermanent)
              .has_value(),
          "the owner's subscribe binds an edge through the dormant mount");
    check(script.await_attempts(1), "establishing the subscription kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");

    // The subscription is the standing binding: loss self-heals instead of re-dormanting.
    // Guarded so a regression fails the checks below instead of crashing the suite.
    if (!script.built.empty()) script.built[0]->die();
    check(await_state(node, "/net/fake-client/a", link_state_t::RECONNECTING),
          "loss under a routed subscription publishes RECONNECTING");
    check(script.await_attempts(2), "the self-heal loop dialed again");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP),
          "the subscription's link heals back to UP");

    // Tearing the subscription down is the last standing release (§4.1 MUST 3).
    check(clear_slot(node, "/sensor", 0), "the `:subscribers[0]` clear lands");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "the subscription's teardown re-dormants the link");
    (void)net.sweep(0, 0);  // the application's call destroys the parked sockets (#2304)
    check(g_socks_alive.load() == 0, "the closed socket was destroyed");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 2, "nothing dials once the subscription is gone");
    }
}

/**
 * @brief #1816 — one hold per subscription, counted by the engine's existing refcount: the
 *        link stays up until the LAST routed subscription goes, and a connection removed
 *        under live subscriptions tears down without a stray hold or a hang.
 */
void test_each_routed_subscription_is_one_hold() {
    std::printf("#1816: each routed subscription is one hold; removal under them is clean:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    (void)node.register_vertex(path_t("/sensor"), tr::graph::role_t::STORED_VALUE);

    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/x")).has_value(),
          "first routed subscription");
    check(script.await_attempts(1), "the first subscription kicked the dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");
    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/y")).has_value(),
          "second routed subscription over the same link");

    check(clear_slot(node, "/sensor", 0), "the first subscription is torn down");
    check(state_byte(node, "/net/fake-client/a") == static_cast<std::uint8_t>(link_state_t::UP),
          "the second subscription still holds the link UP");
    check(clear_slot(node, "/sensor", 1), "the second subscription is torn down");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "the last routed subscription's teardown re-dormants the link");

    // Bring it back under two holds, then remove the connection out from under them: the
    // departure eviction gives both holds back to a connection that is already gone.
    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/x")).has_value(),
          "re-subscribe wakes the dormant link");
    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/y")).has_value(),
          "and a second hold");
    check(script.await_attempts(2), "the re-subscription dialed");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "UP again");
    {
        const std::lock_guard l(script.m);
        script.auto_fail = true;  // bound the teardown join, as in the removal case above
        script.cv.notify_all();
    }
    const auto rm = node.write(path_t("/net/fake-client/conn"), tr::net::conn_remove("a"));
    check(rm.has_value(), "NAME{a} removes the connection while subscriptions route through it");
    check(!node.find(path_t::parse("/net/fake-client/a")->key()).has_value(),
          "the connection vertex is retired");
    check(node.link_edge_candidates("net/fake-client/a") == 0,
          "the departure evicted the routed edges with it");
    check(g_socks_open.load() == 0, "the removal shut every socket down: the peer sees the close");
    node.collect();
    check(g_socks_alive.load() == 0, "collect() frees every socket the removal shut down");
}

/**
 * @brief #1816 — retiring the PRODUCER drops its routed edges, and each gives its hold back:
 *        the link re-dormants (RFC-0014 §4.1 MUST 3) and nothing dials again.
 */
void test_retiring_the_producer_releases_its_holds() {
    std::printf("#1816: retiring the producer gives its routed subscriptions' holds back:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    (void)node.register_vertex(path_t("/sensor"), tr::graph::role_t::STORED_VALUE);
    const auto sensor = node.find(path_t::parse("/sensor")->key());
    check(sensor.has_value(), "the producer registers");

    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/x")).has_value(),
          "first routed subscription");
    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/y")).has_value(),
          "second routed subscription");
    check(script.await_attempts(1), "the subscriptions kicked the dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "the link comes UP");

    check(sensor.has_value() && node.retire(*sensor).has_value(), "the producer retires");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT),
          "both dropped edges gave their holds back — the link re-dormants");
    {
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "nothing dials after the producer is gone");
    }
}

/**
 * @brief The FLIP itself (#1548): the BUILT-IN `tcp` kind, end to end through the engine —
 *        a real socket, a real listener, a real remote hangup, a real heal.
 *
 * Every test above scripts a fake kind, which pins the ENGINE but says nothing about whether
 * any kind the library ships actually reaches it — and until this flip none did. This case is
 * the gate on that: it drives `tcp`, registered by the stock `transport_vertex_t` ctor, and
 * asserts the four claims the flip makes.
 *
 *  1. **Creation with the peer DOWN succeeds** and mints the vertex `DORMANT`. This is the
 *     behaviour change embedders see (`cpp/core/CHANGELOG.md`): the same SPEC used to answer
 *     `TRANSPORT_DOWN` because the factory ran a synchronous `connect` on the creation path.
 *  2. **The link IS the engine** (`self_heal_link_t`), and it answers `delivers_ropes()` the
 *     way `tcp_transport_t` does — the static declaration in `kBuiltinPointToPointTraits`
 *     has to match the socket it stands in for, because `fwd_router_t::add_child` installs
 *     the matching receiver ONCE, on the engine, before any socket exists.
 *  3. **A standing binding brings a REAL socket up** against a real listener.
 *  4. **FACTORY RE-RUNNABILITY, demonstrated rather than asserted**: the listener is
 *     destroyed under the live connection and a fresh one bound on the same port. The engine
 *     re-runs the built-in `tcp` factory — the same lambda, a second and later time — and the
 *     connection returns to `UP` on a freshly constructed socket, with the vertex never
 *     retired and the routing identity never rebound.
 *
 * The LISTEN half is checked to be UNTOUCHED (RFC-0014 §4: a LISTEN link ignores refcount and
 * binds eagerly) — it is created here and reports `LISTENING` at creation, with a real
 * `tcp_server_transport_t` behind it, not an engine.
 */
void test_builtin_tcp_kind_runs_through_the_engine() {
    std::printf("S5 flip (#1548): the BUILT-IN `tcp` kind is engine-managed end to end:\n");
    graph_t node;
    fwd_router_t router(node);
    // The FULL ctor — the one that registers the built-in udp/tcp/ws catalog entries.
    transport_vertex_t net(node, router);
    check(net.register_module("tcp-client", "tcp", conn_role_t::DIAL).has_value(),
          "the application declares the tcp DIAL module (ADR-0073 §4)");
    check(net.register_module("tcp-server", "tcp", conn_role_t::LISTEN).has_value(),
          "and the tcp LISTEN module");

    // A port with nothing behind it: bind an ephemeral listener, take the port it was
    // granted, and drop it. A connect there is refused, which is exactly the "peer is down"
    // condition creation used to fail on.
    std::uint16_t port = 0;
    {
        const tr::net::tcp_server_transport_t probe(0);
        check(probe.ok(), "an ephemeral probe listener bound");
        port = probe.local_port();
    }
    check(port != 0, "the probe reported its granted port");

    // 1. Creation against a DEAD peer.
    tr::net::conn_spec_t spec("a");
    spec.kind("tcp").addr("127.0.0.1").port(port).backoff_ms(5).connect_timeout_ms(4000);
    const auto w = node.write(path_t("/net/tcp-client/conn"), spec.view());
    check(w.has_value(), "SPEC{a, kind=tcp} SUCCEEDS with nothing listening (the #1548 change)");
    check(state_byte(node, "/net/tcp-client/a") == static_cast<std::uint8_t>(link_state_t::DORMANT),
          "the built-in kind's DIAL vertex is minted DORMANT — no socket at creation");

    // 2. The link is the engine, answering the statically declared capability.
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/tcp-client/a");
    check(dynamic_cast<tr::net::self_heal_link_t*>(link) != nullptr,
          "the connection's link IS the S5 engine, not a tcp_transport_t");
    check(link != nullptr && link->delivers_ropes(),
          "and it declares delivers_ropes — the value tcp_transport_t itself answers");
    check(!link->link_up(), "link_up() is false while dormant");

    // 3. The peer comes up; a standing binding dials a REAL socket.
    auto peer = std::make_unique<tr::net::tcp_server_transport_t>(port);
    check(peer->ok(), "a real listener bound the same port");
    check(net.acquire_link("net/tcp-client/a").has_value(), "acquire_link takes the standing hold");
    check(await_state(node, "/net/tcp-client/a", link_state_t::UP),
          "the engine ran the BUILT-IN factory and reached UP over a real TCP socket");
    check(link->link_up(), "link_up() is true once UP");

    // 4. Re-runnability: kill the listener under the live connection, bind a fresh one, and
    // the engine's re-run of the same factory lambda brings the link back.
    peer.reset();
    check(await_state(node, "/net/tcp-client/a", link_state_t::RECONNECTING),
          "the remote hangup is seen and, with a standing binding held, publishes RECONNECTING");
    peer = std::make_unique<tr::net::tcp_server_transport_t>(port);
    check(peer->ok(), "a replacement listener bound the same port (SO_REUSEADDR)");
    // The loss started one attempt, which may have run before the new listener bound. No app
    // clock drives this link, so an op is the event that starts the next one (#2304).
    const std::byte frame[1] = {std::byte{0x00}};
    link->send(frame);
    check(await_state(node, "/net/tcp-client/a", link_state_t::UP),
          "the RE-RUN built-in factory produced a fresh live socket — UP again, same vertex");
    check(node.find(path_t::parse("/net/tcp-client/a")->key()).has_value(),
          "the connection vertex was never retired across the heal (stable routing identity)");

    // The last release closes the socket and re-dormants (RFC-0014 §4).
    check(net.release_link("net/tcp-client/a").has_value(), "release_link drops the hold");
    check(await_state(node, "/net/tcp-client/a", link_state_t::DORMANT),
          "the last release closes the socket and re-dormants the built-in link");

    // The LISTEN half of the SAME built-in kind is untouched: eager, and not an engine.
    const auto wl = node.write(path_t("/net/tcp-server/conn"),
                               tr::net::conn_spec_t("srv").kind("tcp").port(0).view());
    check(wl.has_value(),
          "SPEC{srv, kind=tcp} on the LISTEN module's endpoint creates the listener");
    check(state_byte(node, "/net/tcp-server/srv") ==
              static_cast<std::uint8_t>(link_state_t::LISTENING),
          "a LISTEN link still binds EAGERLY and reports LISTENING at creation (RFC-0014 §4)");
    check(dynamic_cast<tr::net::tcp_server_transport_t*>(
              tr::testing::link_of(net, "net/tcp-server/srv")) != nullptr,
          "and its link is the real listener — the flip is DIAL-only");
}

/** @brief A loopback listener the test accepts on by hand, so it can drop one connection
 *         while the listener stays up. */
struct loopback_listener_t {
    int fd = -1;            /**< @brief The listening socket. */
    std::uint16_t port = 0; /**< @brief Its bound port. */
    loopback_listener_t() {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        (void)::listen(fd, 4);
        socklen_t len = sizeof(a);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    ~loopback_listener_t() {
        if (fd >= 0) ::close(fd);
    }
    loopback_listener_t(const loopback_listener_t&) = delete;
    loopback_listener_t& operator=(const loopback_listener_t&) = delete;

    /** @brief The next connection, or -1 if none arrives within @p ms. */
    [[nodiscard]] int accept_within(int ms) const {
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        return ::poll(&p, 1, ms) == 1 ? ::accept(fd, nullptr, nullptr) : -1;
    }
};

/** @brief True once @p want has arrived on @p fd; the 10 s cap is a backstop. */
[[nodiscard]] bool receives(int fd, std::span<const std::byte> want) {
    std::vector<std::byte> got;
    std::array<std::byte, 4096> buf{};
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&p, 1, 100) != 1) continue;
        const ssize_t r = ::recv(fd, buf.data(), buf.size(), 0);
        if (r <= 0) return false;
        got.insert(got.end(), buf.begin(), buf.begin() + r);
        if (std::search(got.begin(), got.end(), want.begin(), want.end()) != got.end()) return true;
    }
    return false;
}

/**
 * @brief RFC-0014 §Teardown, the soft half: a permanent subscription survives a transient loss. A
 *        subscription bound over an UP `tcp` link, the connection lost and redialed under its
 *        standing binding, then the producer written: the record arrives on the new connection,
 *        and nothing is dropped.
 *
 * The far end is a plain loopback listener: the test closes the accepted connection while the
 * listener stays up, so the redial lands on it. The application's clock (`sweep`) drives the
 * retries; its deadline is 0, so no idle connection is closed for lack of progress.
 */
void test_subscription_is_delivered_after_a_heal() {
    std::printf("RFC-0014 §Teardown: a subscription over the link is delivered after a heal:\n");
    const loopback_listener_t far;
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    check(net.register_module("tcp-client", "tcp", conn_role_t::DIAL).has_value(),
          "the application declares the tcp DIAL module");
    tr::net::conn_spec_t spec("a");
    spec.kind("tcp").addr("127.0.0.1").port(far.port).backoff_ms(5).connect_timeout_ms(4000);
    check(node.write(path_t("/net/tcp-client/conn"), spec.view()).has_value(),
          "SPEC{a, kind=tcp} creates the connection");
    (void)node.register_vertex(path_t("/sensor"), tr::graph::role_t::STORED_VALUE);

    check(net.acquire_link("net/tcp-client/a").has_value(), "acquire_link takes the standing hold");
    int conn = far.accept_within(10000);
    check(conn >= 0, "the far end accepts the first connection");
    check(await_state(node, "/net/tcp-client/a", link_state_t::UP), "the link comes UP");
    check(node.subscribe(path_t("/sensor"), path_t("/net/tcp-client/a/display"), kPermanent)
              .has_value(),
          "a subscription is bound over the UP link");

    // The loss: the far end closes its connection; the listener stays up for the redial.
    if (conn >= 0) ::close(conn);
    conn = -1;
    for (std::uint64_t now = 1000; conn < 0 && now < 1000 + 2000 * 5; now += 5) {
        (void)net.sweep(now, 0);
        conn = far.accept_within(5);
    }
    check(conn >= 0, "the heal redials, and the far end accepts the new connection");
    check(await_state(node, "/net/tcp-client/a", link_state_t::UP), "the link is UP again");

    std::vector<std::byte> record;
    const std::array<std::byte, 6> payload{std::byte{'h'}, std::byte{'e'}, std::byte{'a'},
                                           std::byte{'l'}, std::byte{'e'}, std::byte{'d'}};
    tr::wire::emit_tlv(record, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    const std::uint64_t drops_before = dropped_tx(net, "net/tcp-client/a");
    check(node.write(path_t("/sensor"), tr::testing::make_value(record)).has_value(),
          "the producer is written after the heal");
    check(conn >= 0 && receives(conn, payload),
          "the subscription's record arrives on the new connection");
    check(dropped_tx(net, "net/tcp-client/a") == drops_before, "and the link dropped nothing");

    (void)net.release_link("net/tcp-client/a");
    if (conn >= 0) ::close(conn);
}

/** @brief The TLV @p type over @p body (a `pl` container when @p pl). */
std::vector<std::byte> b_tlv(tr::wire::type_t type, std::span<const std::byte> body,
                             bool pl = false) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type, tr::wire::opt_t{.pl = pl}, body);
    return out;
}

/** @brief `FWD{WRITE, dst=/<target>:subscribers[], src=/cli, SUBSCRIBER{}}`: the far
 *         side subscribes itself to @p target over the link. */
std::vector<std::byte> b_subscribe(std::string_view target) {
    constexpr std::string_view kField = "subscribers";
    std::vector<std::byte> field =
        b_tlv(tr::wire::type_t::NAME,
              std::span(reinterpret_cast<const std::byte*>(kField.data()), kField.size()));
    const std::byte element{1};
    tr::testing::detail::append(field, b_tlv(tr::wire::type_t::VALUE, std::span(&element, 1)));
    return tr::testing::b_fwd(
        tr::graph::fwd_op_t::WRITE, tr::testing::b_path({target}), tr::testing::b_path({"cli"}),
        b_tlv(tr::wire::type_t::FIELD, field, true), b_tlv(tr::wire::type_t::SUBSCRIBER, {}, true));
}

/** @brief `FWD{AWAIT, dst=/sink, src=/cli}` with a 10 s `await_timeout` hint. */
std::vector<std::byte> b_await_sink() {
    std::array<std::byte, 8> ten_s{};
    tr::detail::store_le<std::uint64_t>(ten_s, 10'000'000'000ULL);
    return tr::testing::b_fwd(tr::graph::fwd_op_t::AWAIT, tr::testing::b_path({"sink"}),
                              tr::testing::b_path({"cli"}), {},
                              b_tlv(tr::wire::type_t::VALUE, ten_s));
}

/**
 * @brief What the far side made over one connection ends with its departure: a send with a
 *        token read while it delivered is dropped and counted, and its deferred `AWAIT` and its
 *        subscription are released; a send with no token goes to the connection now.
 */
void test_departed_connection_token_is_refused() {
    std::printf("S5: what a connection made ends with its departure:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    (void)node.register_vertex(path_t("/sink"), tr::graph::role_t::STORED_VALUE);
    const std::byte frame[1] = {std::byte{0x00}};
    std::vector<std::byte> record;
    tr::wire::emit_tlv(record, tr::wire::type_t::VALUE, tr::wire::opt_t{}, frame);
    (void)node.write(path_t("/sink"), tr::testing::make_value(record));  // a READ has a value
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "connection 1 comes UP");
    tr::net::transport_t* const link = tr::testing::link_of(net, "net/fake-client/a");
    fake_sock_t* const first = script.built[0];

    // The far side, over connection 1: a READ (its reply carries the connection's token), an
    // AWAIT on /sink, and a subscription to /sink.
    std::uint64_t token = 0;
    first->on_send = [&] { token = link->inbound_reply_to(); };
    first->inject(tr::testing::b_fwd(tr::graph::fwd_op_t::READ, tr::testing::b_path({"sink"}),
                                     tr::testing::b_path({"cli"})));
    first->inject(b_await_sink());
    first->inject(b_subscribe("sink"));
    first->on_send = nullptr;
    check(token != 0, "a reply made while connection 1 delivers carries its token");
    check(router.pending_awaits() == 1, "connection 1's AWAIT is pending");

    // Connection 1 dies; the heal dials connection 2.
    first->die();
    check(script.await_attempts(2), "the loss re-dialled");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "connection 2 is UP");
    fake_sock_t* const second = script.built[1];
    check(router.pending_awaits() == 0, "connection 1's departure released its AWAIT");

    const std::size_t sent_before = second->sent.load();
    const std::uint64_t drops_before = dropped_tx(net, "net/fake-client/a");
    const std::span<const std::byte> one[1] = {frame};
    link->send_on(token, one);
    link->send_to(token, one);
    check(node.write(path_t("/sink"), tr::testing::make_value(record)).has_value(),
          "/sink is written after the redial");
    check(second->sent.load() == sent_before,
          "connection 1's edges, AWAIT and token ended with it");
    check(dropped_tx(net, "net/fake-client/a") == drops_before + 2,
          "the two sends with connection 1's token were dropped and counted");
    link->send_on(0, one);
    check(second->sent.load() == sent_before + 1, "a send with no token reaches connection 2");

    check(net.release_link("net/fake-client/a").has_value(), "release_link drops the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT), "dormant again");
    (void)net.sweep(0, 0);
}

/**
 * @brief The deferred `AWAIT`s one connection parked are released when it departs, and the
 *        per-link bound (`kMaxAwaitsPerLink`) is whole again for the connection after it.
 */
void test_departed_connection_returns_its_await_credit() {
    std::printf("S5: a departed connection's AWAITs are released and their bound returned:\n");
    constexpr std::size_t kCap = tr::graph::config_t::kMaxAwaitsPerLink;
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    (void)node.register_vertex(path_t("/sink"), tr::graph::role_t::STORED_VALUE);
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    check(net.acquire_link("net/fake-client/a").has_value(), "acquire_link takes the hold");
    check(script.await_attempts(1), "the acquire kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "connection 1 comes UP");

    for (std::size_t i = 0; i <= kCap; ++i) script.built[0]->inject(b_await_sink());
    check(router.pending_awaits() == kCap, "connection 1 parks AWAITs up to the bound, no more");

    script.built[0]->die();
    check(script.await_attempts(2), "the loss re-dialled");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "connection 2 is UP");
    check(router.pending_awaits() == 0, "connection 1's departure released all of its AWAITs");

    for (std::size_t i = 0; i < kCap; ++i) script.built[1]->inject(b_await_sink());
    check(router.pending_awaits() == kCap, "connection 2 parks a whole bound of its own");

    check(net.release_link("net/fake-client/a").has_value(), "release_link drops the hold");
    check(await_state(node, "/net/fake-client/a", link_state_t::DORMANT), "dormant again");
    check(router.pending_awaits() == 0, "the release departs connection 2 and its AWAITs");
    (void)net.sweep(0, 0);
}

/** @brief The session events the test's hook saw, and the charge an embedder would keep. */
struct charge_ledger_t {
    int admits = 0;
    int releases = 0;
    int ends = 0;
    int charge = 0; /**< @brief ADMITs less RELEASEs, zeroed by an END. */

    static bool hook(void* ctx, const tr::graph::session_event_t& e) {
        auto* const l = static_cast<charge_ledger_t*>(ctx);
        using kind_t = tr::graph::session_event_t::kind_t;
        l->admits += static_cast<int>(e.kind == kind_t::ADMIT);
        l->releases += static_cast<int>(e.kind == kind_t::RELEASE);
        l->ends += static_cast<int>(e.kind == kind_t::END);
        l->charge =
            e.kind == kind_t::END
                ? 0
                : std::max(0, l->charge + (e.kind == kind_t::ADMIT) - (e.kind == kind_t::RELEASE));
        return true;
    }
};

/**
 * @brief A connection's departure ends what was made in it and nothing else: the edge bound on
 *        the link itself keeps its departure-index entry and its charge, so the link's removal
 *        still evicts it, while the departed connection's subscription is evicted and its
 *        charge alone goes back.
 */
void test_departure_keeps_the_links_own_edges() {
    std::printf("S5: a connection's departure keeps the link's own edges indexed and charged:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};
    charge_ledger_t ledger;
    [&node, &ledger](const auto& hook) {
        using hook_t = std::remove_cvref_t<decltype(hook)>;
        if constexpr (requires { hook.fn; })
            node.set_hook(&tr::graph::graph_hooks_t::session_admission,
                          hook_t{&charge_ledger_t::hook, &ledger});
    }(tr::graph::graph_hooks_t{}.session_admission);
    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", /*backoff_ms=*/1));
    (void)node.register_vertex(path_t("/sensor"), tr::graph::role_t::STORED_VALUE);
    (void)node.register_vertex(path_t("/sink"), tr::graph::role_t::STORED_VALUE);
    const auto sensor = node.find(path_t::parse("/sensor")->key());
    const auto sink = node.find(path_t::parse("/sink")->key());

    check(node.subscribe(path_t("/sensor"), path_t("/net/fake-client/a/display/val"), kPermanent)
              .has_value(),
          "an edge is bound on the link itself");
    check(script.await_attempts(1), "the binding kicked a dial");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "connection 1 comes UP");
    const int charge_before = ledger.charge;
    script.built[0]->inject(b_subscribe("sink"));
    check(sink && node.has_subscribers(*sink), "the far side subscribes over connection 1");
    const int releases_before = ledger.releases;

    script.built[0]->die();
    check(script.await_attempts(2), "the loss re-dialled");
    script.script(true);
    check(await_state(node, "/net/fake-client/a", link_state_t::UP), "connection 2 is UP");
    check(sink && !node.has_subscribers(*sink), "connection 1's subscription left with it");
    check(sensor && node.has_subscribers(*sensor), "the link's own edge stays");
    check(node.link_edge_candidates("net/fake-client/a") >= 1,
          "and the link's departure index still names its vertex");
    if constexpr (tr::graph::kSessionAdmission) {
        check(ledger.ends == 0, "a connection's departure does not end the link's session");
        check(ledger.releases - releases_before == 1,
              "the departure releases exactly the one edge connection 1 made");
        check(ledger.charge == charge_before,
              "only connection 1's charge went back; the link's own edge stays charged");
    }

    {
        const std::lock_guard l(script.m);
        script.auto_fail = true;
        script.cv.notify_all();
    }
    check(node.write(path_t("/net/fake-client/conn"), tr::net::conn_remove("a")).has_value(),
          "NAME{a} removes the connection");
    check(sensor && !node.has_subscribers(*sensor), "the removal evicts the link's own edge");
    if constexpr (tr::graph::kSessionAdmission)
        check(ledger.ends >= 1, "and the link's departure ends its session");
    node.collect();
}

using tr::testing::vector_bytes;

/** @brief The whole published VALUE TLV at @p path — the bytes a peer's read serves. */
std::vector<std::byte> published_bytes(graph_t& g, std::string_view path) {
    const auto h = g.find(path_t::parse(path)->key());
    if (!h) return {};
    const auto v = g.read(*h);
    if (!v) return {};
    const auto bytes = (*v)->materialize().bytes();
    return {bytes.begin(), bytes.end()};
}

/**
 * @brief RFC-0014 S7-B — the `conn/liveness-enum` vector bound to the live connection vertex.
 *
 * The harness that scores the vector decodes and re-encodes its five bytes and stops there
 * (HARNESS.md §"What a vector gates"). For this vector that boundary is unusually sharp: a
 * one-byte `VALUE` round-trips in ANY conforming core no matter what the byte means to it, so
 * `input.bin` alone cannot tell `DORMANT = 0x00` from any other assignment of the six states.
 * Reverse the enum outright and the vector still scores `ok` in all three cores. This is where
 * that claim can be false.
 *
 * Two things are asserted, and they are different claims:
 *
 * - **The vector's own bytes** are what the production door emits — not a hand-written TLV that
 *   merely happens to decode the same. A fresh engine-managed `DIAL` creation is read back
 *   through `graph_t::read` and compared to `input.bin` in full, header included, so the
 *   envelope (`VALUE`, `opt = 0`, length 1) is pinned as well as the payload byte.
 * - **All six enumerators**, driven through `set_link_state` — the public liveness door a
 *   provided link reports on — and read back off the vertex. This is the arm that fails when
 *   the mapping moves: the vector file is silent about `UP`, and `UP = 0x03` (not `0x01`) is
 *   exactly the kind of "obvious" reassignment a second core would make unprompted.
 *
 * `BIND_FAILED` (0x05) is driven here through the same public door even though no reference
 * code path assigns it yet — a peer must be able to read it, so the byte is pinned rather than
 * left for the first implementation that needs it to choose.
 *
 * The **transitions** (`dormant→dialing→up`, `up→reconnecting→up`, `listen→listening`) are the
 * engine tests above; the `refcount-0→dormant` clauses are `test_lone_oneshot_failure_redormants`,
 * `test_loss_at_refcount_zero_redormants` and `test_standing_binding_selfheals` — and they pin
 * RFC-0014 §4.1's three MUSTs ONLY, never its MAY. See the HARNESS.md row.
 */
void test_conformance_vectors() {
    std::printf("S7-B: the conn/liveness-enum vector is the live vertex's own value bytes:\n");
    dial_script_t script;  // outlives `net`: the engine's factory copy holds its address
    graph_t node;
    fwd_router_t router(node);
    transport_vertex_t net(node, router);
    declare_fake_engine_module(net, script);
    const script_guard_t guard{script};  // bounded teardown even on a failing test

    const auto vec = vector_bytes("conn/liveness-enum");
    check(vec.size() == 5, "the conn/liveness-enum vector loaded (5 bytes)");

    (void)node.write(path_t("/net/fake-client/conn"), fake_spec("a", 1));
    check(published_bytes(node, "/net/fake-client/a") == vec,
          "a fresh DIAL creation publishes the vector's bytes EXACTLY — envelope included");

    // The six-value sweep. `set_link_state` is the public liveness door (the one a provided
    // link reports through), so this is the production emitter, not a test builder.
    struct case_t {
        link_state_t state;
        std::uint8_t byte;
        const char* name;
    };
    static constexpr case_t kTable[] = {
        {link_state_t::DORMANT, 0x00, "DORMANT"},
        {link_state_t::DIALING, 0x01, "DIALING"},
        {link_state_t::RECONNECTING, 0x02, "RECONNECTING"},
        {link_state_t::UP, 0x03, "UP"},
        {link_state_t::LISTENING, 0x04, "LISTENING"},
        {link_state_t::BIND_FAILED, 0x05, "BIND_FAILED"},
    };
    for (const case_t& c : kTable) {
        std::printf("  link_state_t::%s\n", c.name);
        check(net.set_link_state("net/fake-client/a", c.state).has_value(),
              "... set_link_state publishes the state");
        const auto pub = published_bytes(node, "/net/fake-client/a");
        const bool ok = pub.size() == 5 && pub[0] == std::byte{0x01} && pub[1] == std::byte{0x00} &&
                        pub[2] == std::byte{0x01} && pub[3] == std::byte{0x00} &&
                        pub[4] == std::byte{c.byte};
        check(ok, "... reads back as a 1-byte VALUE carrying RFC-0014 §4's table byte");
    }

    // The enum is SIX values and no seventh: every table byte is distinct, they are exactly
    // 0..5, and nothing sits between them. A phantom seventh state (RFC-0014 §4's prose names
    // a `healing` that no enumerator has ever had — PR #1475's erratum) could not be placed
    // anywhere in this range without moving a byte the vector and the sweep above already pin.
    std::uint32_t seen = 0;
    for (const case_t& c : kTable) seen |= 1u << (static_cast<std::uint8_t>(c.state) & 0x1Fu);
    check(seen == 0x3F, "the six ENUMERATORS are exactly 0x00..0x05 — dense, distinct, no seventh");
    check(static_cast<std::uint8_t>(link_state_t::DORMANT) == 0,
          "DORMANT is the FALSY default the superseded binary set_link_state(name,bool) used");
}

}  // namespace

namespace {

/**
 * @brief A socket whose send BLOCKS until the test opens the gate, so a caller in flight
 *        holds the engine's socket reference for as long as the test wants.
 */
struct gated_sock_t final : tr::net::transport_t {
    std::mutex m;
    std::condition_variable cv;
    bool entered = false; /**< @brief A send is parked on the gate. */
    bool open = false;    /**< @brief The gate: sends return once it is set. */
    bool shut = false;    /**< @brief shut_down() has run (the receive side is joined). */
    std::atomic<bool>* alive = nullptr;
    std::atomic<bool>* died_on_callback = nullptr; /**< @brief Set when destroyed on a thread
                                                               that runs link callbacks. */

    explicit gated_sock_t(std::atomic<bool>* a, std::atomic<bool>* d = nullptr)
        : alive(a), died_on_callback(d) {
        alive->store(true);
    }
    ~gated_sock_t() {
        if (died_on_callback != nullptr && tr::net::on_callback_thread())
            died_on_callback->store(true);
        alive->store(false);
    }
    gated_sock_t(const gated_sock_t&) = delete;
    gated_sock_t& operator=(const gated_sock_t&) = delete;

    void send(std::span<const std::byte>) override {
        std::unique_lock l(m);
        entered = true;
        cv.notify_all();
        cv.wait(l, [&] { return open; });
    }
    void send(std::span<const std::span<const std::byte>>) override {
        std::unique_lock l(m);
        entered = true;
        cv.notify_all();
        cv.wait(l, [&] { return open; });
    }
    void shut_down() override {
        const std::lock_guard l(m);
        shut = true;
    }
};

/** @brief What the gated factory and the test share. */
struct gate_rig_t {
    gated_sock_t* sock = nullptr;
    std::atomic<bool> alive{false};
    std::atomic<bool> died_on_callback{false};
};

}  // namespace

/**
 * @brief #2288, #2813 — a socket a direct send still holds when the engine is destroyed: the
 *        destructor shuts it down, waits for that send's one write to leave, and destroys the
 *        socket before it returns, so no receive on it outlives the engine.
 *
 * A template so that, on a `kSelfHealLinks = false` build, the discarded body names no
 * engine symbol: that image has no engine to link against (`main` skips before the call).
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_socket_ref_outlives_engine() {
    if constexpr (kOn) {
        std::printf("#2288: a socket a send holds when the engine is destroyed:\n");
        gate_rig_t rig;
        gate_rig_t* const r = &rig;
        tr::net::conn_settings_t settings;
        settings.addr = "203.0.113.1";
        settings.port = 9;
        auto engine = std::make_unique<tr::net::self_heal_link_t>(
            [r](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
                tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                auto sock = tr::mem::make_poly<gated_sock_t>(src, &r->alive);
                r->sock = sock.get();
                return sock;
            },
            settings, std::span<const std::byte>{}, false, tr::mem::default_root());
        std::promise<void> up;
        std::atomic<bool> fired{false};
        const auto publish = [&up, &fired](link_state_t s) {
            if (s == link_state_t::UP && !fired.exchange(true)) up.set_value();
            return true;
        };
        engine->set_liveness_publisher(publish);
        // The owner's part: each state handed back is written, then `born` asks for the next.
        // A standing binding: the engine dials and reaches UP.
        for (auto s = engine->born(); s; s = engine->born()) publish(*s);
        for (auto s = engine->acquire(); s; s = engine->born()) publish(*s);
        check(up.get_future().wait_for(10s) == std::future_status::ready, "the engine reached UP");

        const std::byte frame[1] = {std::byte{0x01}};
        std::thread sender([&] { engine.get()->send(std::span<const std::byte>(frame)); });
        {
            std::unique_lock l(rig.sock->m);
            check(rig.sock->cv.wait_for(l, 10s, [&] { return rig.sock->entered; }),
                  "a send is in flight, holding the socket");
        }
        gated_sock_t* const sock = rig.sock;
        tr::net::self_heal_link_t* const raw = engine.release();
        std::atomic<bool> gone{false};
        std::atomic<bool> alive_at_return{true};
        std::thread deleter([&] {
            delete raw;  // the engine goes while the send still holds its socket
            alive_at_return.store(rig.alive.load());
            gone.store(true);
        });
        bool shut = false;
        for (int i = 0; i < 5000 && !shut; ++i) {
            {
                const std::lock_guard l(sock->m);
                shut = sock->shut;
            }
            if (!shut) std::this_thread::sleep_for(1ms);
        }
        check(shut, "the engine's destructor shut the held socket down");
        std::this_thread::sleep_for(100ms);
        check(!gone.load(), "and has not returned while the send still holds the socket");
        check(rig.alive.load(), "the in-flight send still holds the socket");
        {
            const std::lock_guard l(sock->m);
            sock->open = true;
            sock->cv.notify_all();
        }
        sender.join();
        deleter.join();
        check(!alive_at_return.load(),
              "the destructor destroyed the socket once the send let go, before it returned");
    }
}

/**
 * @brief A socket with a receive thread of its own, as a built-in kind without a wait module
 *        has: the thread reports the socket down when the test kills it, and exits once the
 *        socket is shut down. The destructor joins it.
 */
struct threaded_sock_t final : tr::net::transport_t {
    static inline std::atomic<int> alive{0}; /**< @brief Live sockets of this type. */
    std::mutex m;
    std::condition_variable cv;
    bool killed = false; /**< @brief The remote hangup the thread reports. */
    bool shut = false;   /**< @brief @ref shut_down ran. */
    std::thread rx;

    threaded_sock_t() { alive.fetch_add(1); }
    ~threaded_sock_t() {
        shut_down();
        if (rx.joinable()) rx.join();
        alive.fetch_sub(1);
    }
    threaded_sock_t(const threaded_sock_t&) = delete;
    threaded_sock_t& operator=(const threaded_sock_t&) = delete;
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    [[nodiscard]] bool start_receiving() override {
        rx = std::thread([this] {
            std::unique_lock l(m);
            cv.wait(l, [&] { return killed || shut; });
            if (shut) return;
            l.unlock();
            notify_down();  // the engine's heal runs here, on this socket's own thread
            l.lock();
            cv.wait(l, [&] { return shut; });
        });
        return true;
    }
    void shut_down() override {
        const std::lock_guard l(m);
        shut = true;
        cv.notify_all();
    }
    /** @brief The remote hangup, reported from the socket's own thread. */
    void kill() {
        const std::lock_guard l(m);
        killed = true;
        cv.notify_all();
    }
};

/**
 * @brief The engine's destructor frees a socket a dial in flight on a receive thread builds
 *        during the teardown: the dial started before the stop, and parks what it built only
 *        once the teardown has shut its own socket down.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_destructor_frees_a_dial_built_during_it() {
    if constexpr (kOn) {
        std::printf("the destructor frees the socket of a dial built during it:\n");
        struct rig_t {
            std::mutex m;
            std::condition_variable cv;
            int dials = 0;
            threaded_sock_t* first = nullptr;
        } rig;
        rig_t* const r = &rig;
        tr::net::conn_settings_t settings;
        settings.addr = "203.0.113.1";
        settings.port = 9;
        auto engine = std::make_unique<tr::net::self_heal_link_t>(
            [r](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
                tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                std::unique_lock l(r->m);
                if (++r->dials == 2) {
                    // The heal's dial, on the first socket's thread: it returns only once the
                    // teardown has shut that socket down.
                    r->cv.notify_all();
                    threaded_sock_t* const first = r->first;
                    l.unlock();
                    std::unique_lock g(first->m);
                    first->cv.wait(g, [&] { return first->shut; });
                    return tr::mem::make_poly<threaded_sock_t>(src);
                }
                auto sock = tr::mem::make_poly<threaded_sock_t>(src);
                r->first = sock.get();
                return sock;
            },
            settings, std::span<const std::byte>{}, false, tr::mem::default_root());
        engine->set_liveness_publisher([](link_state_t) { return true; });
        for (auto s = engine->born(); s; s = engine->born()) {
        }
        for (auto s = engine->acquire(); s; s = engine->born()) {
        }
        check(engine->state() == link_state_t::UP, "a standing binding brought the link UP");
        rig.first->kill();
        {
            std::unique_lock l(rig.m);
            check(rig.cv.wait_for(l, 10s, [&] { return rig.dials == 2; }),
                  "the loss started a dial on the socket's own thread");
        }
        engine.reset();  // the dial is still in flight
        check(threaded_sock_t::alive.load() == 0,
              "the destructor freed both sockets, the one the dial built during it included");
    }
}

/**
 * @brief The last hold on a self-heal socket is never a send's on a callback thread: a send
 *        made on a thread that runs link callbacks still holds the socket when the engine
 *        retires it, and the socket is destroyed by the engine, not by that send's release.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_last_socket_hold_is_never_a_callback_send() {
    if constexpr (kOn) {
        std::printf("a socket retired while a callback's send holds it:\n");
        gate_rig_t rig;
        gate_rig_t* const r = &rig;
        tr::net::conn_settings_t settings;
        settings.addr = "203.0.113.1";
        settings.port = 9;
        auto engine = std::make_unique<tr::net::self_heal_link_t>(
            [r](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
                tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                auto sock = tr::mem::make_poly<gated_sock_t>(src, &r->alive, &r->died_on_callback);
                r->sock = sock.get();
                return sock;
            },
            settings, std::span<const std::byte>{}, false, tr::mem::default_root());
        struct publish_t {
            std::promise<void> up;
            std::atomic<bool> fired{false};
        } pub;
        publish_t* const p = &pub;
        const auto publish = [p](link_state_t s) {
            if (s == link_state_t::UP && !p->fired.exchange(true)) p->up.set_value();
            return true;
        };
        engine->set_liveness_publisher(publish);
        for (auto s = engine->born(); s; s = engine->born()) publish(*s);
        for (auto s = engine->acquire(); s; s = engine->born()) publish(*s);
        check(pub.up.get_future().wait_for(10s) == std::future_status::ready,
              "the engine reached UP");

        const std::byte frame[1] = {std::byte{0x01}};
        std::thread sender([&] {
            const tr::net::callback_thread_scope_t delivering;  // as a wait module's run does
            engine->send(std::span<const std::byte>(frame));
        });
        gated_sock_t* const sock = rig.sock;
        {
            std::unique_lock l(sock->m);
            check(sock->cv.wait_for(l, 10s, [&] { return sock->entered; }),
                  "a send on a callback thread holds the socket");
        }
        // The last standing hold: the engine retires the UP socket.
        for (auto s = engine->release(); s; s = engine->born()) publish(*s);
        bool shut = false;
        for (int i = 0; i < 5000 && !shut; ++i) {
            {
                const std::lock_guard l(sock->m);
                shut = sock->shut;
            }
            if (!shut) std::this_thread::sleep_for(1ms);
        }
        check(shut, "the release shut the retired socket down");
        {
            const std::lock_guard l(sock->m);
            sock->open = true;
            sock->cv.notify_all();
        }
        sender.join();
        check(rig.alive.load(), "the send's release was not the last hold");
        engine.reset();
        check(!rig.alive.load(), "the engine's destructor destroyed the socket");
        check(!rig.died_on_callback.load(), "no socket was destroyed on a callback thread");
    }
}

/**
 * @brief The teardown table's self-heal rig (#2813, #2815): the engine over a real TCP dial
 *        to a one-peer listener that sends it frames, on a thread of its own per socket
 *        (@p kOn false) or on a node wait module that another thread drives. The engine is
 *        brought UP by a standing binding before the table runs.
 */
template <bool kOn>
struct self_heal_rig_t {
    static constexpr const char* name =
        kOn ? "self-heal over tcp dial on a wait module" : "self-heal over tcp dial";
    self_heal_rig_t() {
        if constexpr (kOn) driver_ = std::thread([this] { module_.run(); });
        tr::net::wait_module_t* const wait = kOn ? &module_ : nullptr;
        peer_ = std::make_unique<tr::net::tcp_transport_t>(0);
        peer_->set_receiver(heard_rx_);
        tr::net::conn_settings_t settings;
        settings.addr = "127.0.0.1";
        settings.port = peer_->local_port();
        link_ = std::make_unique<tr::net::self_heal_link_t>(
            [wait](const tr::net::conn_settings_t& s, const tr::wire::tlv_node_t*,
                   tr::mem::block_source_t& src) -> tr::graph::result_t<tr::net::transport_ptr_t> {
                return tr::mem::make_poly<tr::net::tcp_transport_t>(
                    src, s.addr, s.port, tr::net::tcp_config_t{.wait = wait});
            },
            settings, std::span<const std::byte>{}, true, tr::mem::default_root());
        link_->set_liveness_publisher([](link_state_t) { return true; });
        for (auto st = link_->born(); st; st = link_->born()) {
        }
        for (auto st = link_->acquire(); st; st = link_->born()) {
        }
        // The listener sends only once its accept has finished: a frame it heard from the
        // engine was read on the session that accept opened.
        const std::byte hello[1] = {std::byte{0x01}};
        up_ = tr::testing::teardown::eventually([&] {
            link_->send(std::span<const std::byte>(hello));
            std::this_thread::sleep_for(5ms);
            return heard_.load() != 0;
        });
    }
    ~self_heal_rig_t() {
        link_.reset();
        peer_.reset();
        if constexpr (kOn) {
            module_.stop();
            driver_.join();
        }
    }
    self_heal_rig_t(const self_heal_rig_t&) = delete;
    self_heal_rig_t& operator=(const self_heal_rig_t&) = delete;
    bool ok() { return up_ && link_->link_up() && peer_->ok(); }
    tr::net::transport_t& link() { return *link_; }
    void poke() {
        const std::byte frame[1] = {std::byte{0x02}};
        peer_->send(std::span<const std::byte>(frame));
    }
    void destroy_link() { link_.reset(); }
    /** @brief The one-peer listener is between peers again. */
    bool peer_saw_close() { return !peer_->link_up(); }
    tr::net::wait_module_t module_;
    std::thread driver_;
    std::atomic<int> heard_{0};
    std::function<void(std::span<const std::byte>)> heard_rx_ = [this](std::span<const std::byte>) {
        heard_.fetch_add(1);
    };
    std::unique_ptr<tr::net::tcp_transport_t> peer_;
    std::unique_ptr<tr::net::self_heal_link_t> link_;
    bool up_ = false;
};

/**
 * @brief #2813, #2815: the engine against the one teardown table. Its stop is the disarm
 *        every link makes: it waits for nothing and frees nothing on any thread, and its
 *        destructor is the one free. Rows 1-4; row 5 needs the read wraps of
 *        `link_teardown_table_test`.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_teardown_table() {
    if constexpr (kOn) {
        const auto report = [](bool ok, std::string_view what) { check(ok, what); };
        tr::testing::teardown::run_table<self_heal_rig_t<false>>(report);
        tr::testing::teardown::run_table<self_heal_rig_t<true>>(report);
    }
}

/** @brief Every state an engine hands its owner or publishes, in order, from any thread. */
struct state_log_t {
    std::mutex m;
    std::vector<link_state_t> seen;
    bool operator()(link_state_t s) {
        const std::lock_guard l(m);
        seen.push_back(s);
        return true;
    }
    std::vector<link_state_t> take() {
        const std::lock_guard l(m);
        return std::exchange(seen, {});
    }
};

/** @brief An engine over the `fake` kind, driven directly (no `transport_vertex_t`). A
 *         template, so a build with the engine closed out never instantiates it. */
template <bool kOn = tr::net::kSelfHealLinks>
std::unique_ptr<tr::net::self_heal_link_t> direct_engine(dial_script_t& script) {
    tr::net::conn_settings_t settings;
    settings.addr = "203.0.113.1";
    settings.port = 9;
    return std::make_unique<tr::net::self_heal_link_t>(fake_factory(&script), settings,
                                                       std::span<const std::byte>{}, false,
                                                       tr::mem::default_root());
}

/**
 * @brief A binding taken and given back before the birth write leaves nothing owed (#3445):
 *        the owner, which wrote `DORMANT` at birth, is handed no `DIALING` then `DORMANT`,
 *        and nothing dials.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_hold_round_trip_before_birth_owes_nothing() {
    if constexpr (kOn) {
        std::printf("#3445: a hold taken and given back before birth owes nothing:\n");
        dial_script_t script;
        state_log_t log;
        state_log_t* const lp = &log;
        auto engine = direct_engine<kOn>(script);
        engine->set_liveness_publisher([lp](link_state_t s) { return (*lp)(s); });
        check(!engine->acquire().has_value(), "an acquire before birth hands nothing back");
        check(!engine->release().has_value(), "nor does its release");
        for (auto s = engine->born(); s; s = engine->born()) log(*s);
        check(log.take().empty(), "the birth hands the owner nothing: no DIALING/DORMANT flap");
        check(engine->state() == link_state_t::DORMANT, "the engine rests DORMANT");
        const std::lock_guard l(script.m);
        check(script.attempts == 0, "and nothing dialed");
    }
}

/**
 * @brief A dial refused after the last release, with a send's demand made during its build,
 *        is a one-shot's failed dial (#3445): `DORMANT` is published once, and no second dial
 *        runs only to be closed.
 */
template <bool kOn = tr::net::kSelfHealLinks>
void test_build_failed_after_release_rests_once() {
    if constexpr (kOn) {
        std::printf("#3445: a build refused after the last release rests DORMANT once:\n");
        dial_script_t script;
        script.hold = true;  // the factory waits for its verdict: the build window
        state_log_t log;
        state_log_t* const lp = &log;
        auto engine = direct_engine<kOn>(script);
        engine->set_liveness_publisher([lp](link_state_t s) { return (*lp)(s); });
        for (auto s = engine->born(); s; s = engine->born()) log(*s);
        std::thread owner([&] {
            for (auto s = engine->acquire(); s; s = engine->born()) log(*s);
        });
        check(script.await_attempts(1), "the binding's dial is being built");
        for (auto s = engine->release(); s; s = engine->born()) log(*s);
        const std::byte frame[1] = {std::byte{0x00}};
        engine->send(std::span<const std::byte>(frame));  // demands a dial during the build
        {
            const std::lock_guard l(script.m);
            script.hold = false;  // a second dial, if any, is not held
        }
        script.script(false);  // the build is refused
        owner.join();
        const std::vector<link_state_t> seen = log.take();
        check(seen == std::vector<link_state_t>{link_state_t::DIALING, link_state_t::DORMANT},
              "DIALING, then DORMANT once");
        check(engine->state() == link_state_t::DORMANT, "the engine rests DORMANT");
        const std::lock_guard l(script.m);
        check(script.attempts == 1, "and no second dial ran");
    }
}

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    // The subject is a MODULE (#1470): with `kSelfHealLinks = false` the engine is not in
    // this image and `register_transport_type` refuses the `self_heal_dial` kind every case
    // below registers, so there is nothing here to exercise. State the skip rather than
    // crash about a feature the binary was never built with (the `bus` suites' #1438 shape).
    if constexpr (!tr::net::kSelfHealLinks)
        return tr::testing::skipped("link_liveness",
                                    "kSelfHealLinks = false — the RFC-0014 S5 engine is not "
                                    "in this build");
    std::printf("== RFC-0014 §4 S5: the link-liveness engine (#492) ==\n");
    test_engine_creation_is_dormant();
    test_send_before_birth_write_is_not_hidden();
    test_op_autowakes_and_dials();
    test_lone_oneshot_failure_redormants();
    test_loss_at_refcount_zero_redormants();
    test_drops_survive_a_redial();
    test_a_drop_after_retirement_survives();
    test_standing_binding_selfheals();
    test_up_from_live_socket_heals_nothing();
    test_release_during_heal_stops_retry();
    test_remove_while_healing_tears_down();
    test_backoff_runs_on_the_app_now();
    test_unclocked_heal_retries_on_events();
    test_traffic_during_a_dial_retries_once();
    test_last_release_during_a_build_closes();
    test_refused_publish_is_sent_by_the_next_op();
    test_hold_round_trip_before_birth_owes_nothing();
    test_build_failed_after_release_rests_once();
    test_routed_subscription_holds_the_link();
    test_each_routed_subscription_is_one_hold();
    test_retiring_the_producer_releases_its_holds();
    test_builtin_tcp_kind_runs_through_the_engine();
    test_subscription_is_delivered_after_a_heal();
    test_departed_connection_token_is_refused();
    test_departed_connection_returns_its_await_credit();
    test_departure_keeps_the_links_own_edges();
    test_conformance_vectors();
    test_socket_ref_outlives_engine();
    test_last_socket_hold_is_never_a_callback_send();
    test_destructor_frees_a_dial_built_during_it();
    test_teardown_table();
    return tr::testing::summary("link_liveness");
}
