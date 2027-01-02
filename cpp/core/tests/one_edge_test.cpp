/**
 * @file
 * @brief One edge, one delivery call (#3564): a callback, a local target vertex
 *        and a target below a mount are the same published entry, delivered by the same loop.
 *
 * The same subscription is made three ways on one producer: an in-process callback, a local
 * HANDLER target, and a target below a point-to-point mount. Each is one `edge_view_t`, a bound
 * call and its context, so the record edges (local target and mount) bind the same delivery
 * step and differ only in the pair their element 0 names. One write reaches all three, in slot
 * order, in the one fan-out loop, and nothing is dropped.
 */

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__unix__)
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#endif

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/platform/router_release.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"

namespace {

using tr::graph::edge_view_t;
using tr::graph::graph_t;
using tr::graph::handlers_t;
using tr::graph::path_t;
using tr::graph::pub_edge_t;
using tr::graph::role_t;
using tr::graph::subscriber_fn_t;
using tr::graph::value_t;
using tr::graph::write_ctx_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::testing::check;
using tr::testing::make_value;

/** @brief The order the three deliveries of a write arrive in: `c`, `t` and `m`. */
std::string g_order;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

/** @brief The mount's link: it records an `m` per frame it is handed. */
class order_link_t : public transport_t {
   public:
    /** @brief Record one contiguous frame. */
    void send(std::span<const std::byte> /*frame*/) override { note(); }
    /** @brief Record one gathered frame. */
    void send(std::span<const std::span<const std::byte>> /*iov*/) override { note(); }

   private:
    /** @brief One `m`, under the lock a link's send may be called under from any thread. */
    void note() {
        const std::lock_guard lock(m_);
        g_order += 'm';
    }
    std::mutex m_; /**< @brief Guards @ref g_order from this side. */
};

/** @brief The one entry type: a bound call, its context and the record that keeps it alive. */
static_assert(sizeof(edge_view_t) == 3 * sizeof(void*),
              "an edge is one bound call and its record, whatever it delivers to");
static_assert(sizeof(pub_edge_t) == 3 * sizeof(void*) + 8,
              "a published entry is the same bound call plus its slot flags and generation");

/** @brief The three ways, one producer, one write. */
void test_three_ways_one_loop() {
    std::printf("a callback, a local target and a mount target are one edge:\n");
    graph_t g;
    fwd_router_t router{g};
    order_link_t link;
    check(router.attach_link("net/tcp/x", link), "the point-to-point mount is attached");
    const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    handlers_t h;
    h.on_write = {[](void*, const value_t&, const write_ctx_t&) -> tr::graph::result_t<void> {
                      g_order += 't';
                      return {};
                  },
                  nullptr};
    (void)g.register_vertex(path_t("/local"), role_t::HANDLER, h);

    // Slot 0: the in-process callback.
    const subscriber_fn_t callback = [](void*, const value_t&) { g_order += 'c'; };
    check(g.subscribe(path_t("/src"), callback, nullptr).has_value(), "way 1: a callback");
    // Slot 1: a local target vertex.
    check(g.subscribe(path_t("/src"), path_t("/local")).has_value(), "way 2: a local target");
    // Slot 2: a target below the mount, which the router's descent makes a routed edge.
    check(g.subscribe(path_t("/src"), path_t("/net/tcp/x/far")).has_value(),
          "way 3: a target below a mount");

    g_order.clear();
    check(g.write(src, make_value({0x01})).has_value(), "the producer writes once");
    check(g_order == "ctm", "one fan-out reaches all three, one call each, in slot order");
    check(g.delivery_drops().no_target == 0 && g.delivery_drops().denied == 0,
          "nothing is dropped on any of the three");

    // The routed edge sends by its connection vertex: with the link gone, nothing is sent and
    // the other two still deliver.
    check(router.remove_child("net/tcp/x"), "the mount is removed");
    g_order.clear();
    check(g.write(src, make_value({0x02})).has_value(), "the producer writes again");
    check(g_order == "ct", "the callback and the local target still deliver; the link does not");
}

/** @brief A link that counts the frames it is handed. */
class count_link_t : public transport_t {
   public:
    /** @brief Count one contiguous frame. */
    void send(std::span<const std::byte> /*frame*/) override { ++sent; }
    /** @brief Count one gathered frame. */
    void send(std::span<const std::span<const std::byte>> /*iov*/) override { ++sent; }
    std::atomic<std::size_t> sent{0}; /**< @brief Frames handed to this link. */
};

/** @brief What the held delivery does to the connection: removes it and adds it again. */
struct readd_t {
    fwd_router_t* router = nullptr; /**< @brief The router the connection is on. */
    count_link_t* next = nullptr;   /**< @brief The link the same name is re-added with. */
    bool fired = false;             /**< @brief The hook ran. */
};
readd_t g_readd;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

/**
 * @brief A TEMPORARY routed edge checks its connection's generation after the egress load
 *        (RFC-0029 Amendment 2): with the generation moved between the door and the egress, it
 *        counts one `no_target` drop and sends nothing.
 */
void test_a_held_delivery_ends_with_its_connection() {
    std::printf("a temporary edge checks its connection's generation after the egress load:\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seam\n");
        return;
    }
    count_link_t first;
    count_link_t second;
    graph_t g;
    fwd_router_t router{g};
    check(router.attach_link("net/tcp/x", first), "the point-to-point mount is attached");
    const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), path_t("/net/tcp/x/far")).has_value(),
          "a temporary edge below the mount");
    check(g.write(src, make_value({0x01})).has_value() && first.sent == 1,
          "a write leaves on the connection");
    g_readd = {.router = &router, .next = &second};
    tr::detail::routed_delivery_held_hook_t::hook = []() noexcept {
        if (g_readd.fired) return;
        g_readd.fired = true;
        (void)g_readd.router->remove_child("net/tcp/x");
        (void)g_readd.router->add_child("net/tcp/x", *g_readd.next);
    };
    const std::uint64_t lost = g.delivery_drops().no_target;
    check(g.write(src, make_value({0x02})).has_value(), "the producer writes again");
    tr::detail::routed_delivery_held_hook_t::hook = nullptr;
    check(g_readd.fired, "the generation moved between the door and the egress load");
    check(second.sent == 0 && first.sent == 1, "no frame is sent once the generation moved");
    check(g.delivery_drops().no_target == lost + 1, "the delivery is counted as no_target");
    (void)router.remove_child("net/tcp/x");
}

/**
 * @brief A fan-out racing the destruction of the router whose sends its routed edges name
 *        (#3564): no delivery may reach the router's storage once it is gone, whether it was
 *        in flight when the destructor started or starts after it returned. Run under ASan.
 */
void test_a_fan_out_racing_router_destruction() {
    std::printf("a fan-out racing the router's teardown touches nothing freed:\n");
    constexpr int kRounds = 256;
    int clean = 0;
    for (int round = 0; round < kRounds; ++round) {
        count_link_t link;  // outlives the router, as a transport does
        graph_t g;
        auto router = std::make_unique<fwd_router_t>(g);
        const bool attached = router->attach_link("net/tcp/x", link);
        const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
        // A wide fan-out, so a write is mid-loop over routed edges for most of its time.
        bool subscribed = true;
        for (int i = 0; i < 32; ++i)
            subscribed &=
                g.subscribe(path_t("/src"), path_t(("/net/tcp/x/far" + std::to_string(i)).c_str()))
                    .has_value();
        std::atomic<bool> stop{false};
        std::atomic<int> writes{0};
        std::thread writer([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)g.write(src, make_value({0x01}));
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
        while (writes.load(std::memory_order_relaxed) < 8) std::this_thread::yield();
        tr::platform::release_router(*router);  // the writer keeps writing through it
        router.reset();
        const int after = writes.load(std::memory_order_relaxed);
        while (writes.load(std::memory_order_relaxed) < after + 8) std::this_thread::yield();
        stop.store(true, std::memory_order_relaxed);
        writer.join();
        const std::size_t sent = link.sent;
        (void)g.write(src, make_value({0x02}));
        clean += static_cast<int>(attached && subscribed && sent != 0 && link.sent == sent);
    }
    check(clean == kRounds,
          "every round delivered while the router lived and nothing once it was gone");
}

/**
 * @brief Admissions racing the router's teardown (#3564): an edge admitted with one of the
 *        router's sends while it tears down is one the teardown disarms.
 */
void test_admissions_racing_router_teardown() {
    std::printf("admissions racing the router's teardown leave no edge armed:\n");
    constexpr int kRounds = 128;
    int clean = 0;
    for (int round = 0; round < kRounds; ++round) {
        count_link_t link;
        graph_t g;
        auto router = std::make_unique<fwd_router_t>(g);
        const bool attached = router->attach_link("net/tcp/x", link);
        const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
        std::atomic<bool> stop{false};
        std::atomic<int> tries{0};
        std::thread admitter([&] {
            for (int i = 0; !stop.load(std::memory_order_relaxed); ++i) {
                (void)g.subscribe(path_t("/src"),
                                  path_t(("/net/tcp/x/far" + std::to_string(i % 64)).c_str()));
                tries.fetch_add(1, std::memory_order_relaxed);
            }
        });
        while (tries.load(std::memory_order_relaxed) < 4) std::this_thread::yield();
        tr::platform::release_router(*router);
        stop.store(true, std::memory_order_relaxed);
        admitter.join();
        const std::size_t sent = link.sent;
        (void)g.write(src, make_value({0x02}));
        clean += static_cast<int>(attached && link.sent == sent);
        router.reset();
    }
    check(clean == kRounds, "no write after the release is sent on any edge admitted meanwhile");
}

/**
 * @brief `released` does not starve on a busy process (#3564): with several threads writing
 *        without a pause, each closes its bracket between writes, so the grace completes.
 */
void test_released_completes_under_continuous_writes() {
    std::printf("released answers true while other threads keep writing:\n");
    constexpr int kWriters = 4;
    count_link_t link;
    graph_t g;
    fwd_router_t router{g};
    check(router.attach_link("net/tcp/x", link), "the point-to-point mount is attached");
    const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), path_t("/net/tcp/x/far")).has_value(), "a routed edge");
    graph_t other;  // an unrelated graph: the grace is process-wide
    const auto other_src = other.register_vertex(path_t("/o"), role_t::STORED_VALUE);
    const subscriber_fn_t sink = [](void*, const value_t&) {};
    (void)other.subscribe(path_t("/o"), sink, nullptr);
    std::atomic<bool> stop{false};
    std::atomic<int> writes{0};
    std::vector<std::thread> writers;
    for (int i = 0; i < kWriters; ++i)
        writers.emplace_back([&, i] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (i % 2 == 0)
                    (void)g.write(src, make_value({0x01}));
                else
                    (void)other.write(other_src, make_value({0x01}));
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
    while (writes.load(std::memory_order_relaxed) < 64) std::this_thread::yield();
    router.disarm();
    bool released = false;
    for (long polls = 0; polls < 10'000'000 && !released; ++polls) {
        released = router.released();
        if (!released) std::this_thread::yield();
    }
    const int at_release = writes.load(std::memory_order_relaxed);
    while (writes.load(std::memory_order_relaxed) < at_release + 64) std::this_thread::yield();
    stop.store(true, std::memory_order_relaxed);
    for (std::thread& t : writers) t.join();
    check(released, "the grace completes with every writer still writing");
}

/** @brief `disarm` is idempotent, and `released` moves from false to true across a grace. */
void test_disarm_then_released_across_a_grace() {
    std::printf("disarm is idempotent, released answers true once a grace has passed:\n");
    count_link_t link;
    graph_t g;
    fwd_router_t router{g};
    check(router.attach_link("net/tcp/x", link), "the point-to-point mount is attached");
    const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/src"), path_t("/net/tcp/x/far")).has_value(), "a routed edge");
    check(!router.released(), "an armed router is not released");
    std::atomic<int> phase{0};
    std::thread reader([&] {
        const tr::graph::detail_qsbr::frame_scope_t bracket;  // a delivery in flight
        phase.store(1, std::memory_order_release);
        while (phase.load(std::memory_order_acquire) != 2) std::this_thread::yield();
    });
    while (phase.load(std::memory_order_acquire) != 1) std::this_thread::yield();
    router.disarm();
    router.disarm();
    check(!router.released() && !router.released(), "not released while a bracket is open");
    phase.store(2, std::memory_order_release);
    reader.join();
    bool released = false;
    for (int i = 0; i < 4 && !released; ++i) released = router.released();
    check(released, "released once the bracket open at the disarm has closed");
    router.disarm();
    check(router.released(), "a later disarm does nothing, and it stays released");
    const std::size_t sent = link.sent;
    (void)g.write(src, make_value({0x01}));
    check(link.sent == sent, "a released router's edges send nothing");
}

#if defined(__unix__)
/** @brief Run @p body in a forked child with stderr captured; answer what it printed and
 *         whether it died of SIGABRT. */
template <class Body>
bool aborts_with(Body body, std::string& err) {
    int fds[2];
    if (::pipe(fds) != 0) return false;
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::dup2(fds[1], 2);
        ::close(fds[0]);
        body();
        ::_exit(0);  // not reached when the body aborts
    }
    ::close(fds[1]);
    std::array<char, 512> buf{};
    for (ssize_t n; (n = ::read(fds[0], buf.data(), buf.size())) > 0;)
        err.append(buf.data(), static_cast<std::size_t>(n));
    ::close(fds[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/** @brief Destroying a router that is not released fails loudly, and never waits. */
void test_destroying_an_unreleased_router_fails_loudly() {
    std::printf("destroying a router before it is released aborts, naming the error:\n");
    constexpr std::string_view kNamed = "destroyed before released()";
    std::string err;
    const bool racing = aborts_with(
        [] {
            graph_t g;
            auto router = std::make_unique<fwd_router_t>(g);
            std::atomic<bool> open{false};
            std::thread reader([&] {
                const tr::graph::detail_qsbr::frame_scope_t bracket;  // a delivery in flight
                open.store(true, std::memory_order_release);
                for (;;) std::this_thread::yield();
            });
            reader.detach();
            while (!open.load(std::memory_order_acquire)) std::this_thread::yield();
            router.reset();
        },
        err);
    check(racing && err.find(kNamed) != std::string::npos,
          "with a delivery in flight on another thread, the destructor aborts");
    err.clear();
    const bool inside = aborts_with(
        [] {
            static count_link_t link;
            static graph_t g;
            static std::unique_ptr<fwd_router_t> router;
            router = std::make_unique<fwd_router_t>(g);
            (void)router->attach_link("net/tcp/x", link);
            const auto src = g.register_vertex(path_t("/src"), role_t::STORED_VALUE);
            // A routed edge first, so the fan-out's bracket is open in every reclaim build.
            (void)g.subscribe(path_t("/src"), path_t("/net/tcp/x/far"));
            const subscriber_fn_t destroy = [](void*, const value_t&) { router.reset(); };
            (void)g.subscribe(path_t("/src"), destroy, nullptr);
            (void)g.write(src, make_value({0x01}));
        },
        err);
    check(inside && err.find(kNamed) != std::string::npos,
          "from inside a callback the graph runs, the destructor aborts the same way");
}
#endif

}  // namespace

int main() {
    test_three_ways_one_loop();
    test_a_held_delivery_ends_with_its_connection();
    test_a_fan_out_racing_router_destruction();
    test_admissions_racing_router_teardown();
    test_disarm_then_released_across_a_grace();
    test_released_completes_under_continuous_writes();
#if defined(__unix__)
    test_destroying_an_unreleased_router_fails_loudly();
#endif
    return tr::testing::summary("one_edge");
}
