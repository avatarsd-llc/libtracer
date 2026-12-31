/**
 * @file
 * @brief The latest value is delivered once there is room (#2252): a SAMPLE shed because the
 *        link's store refused it the block to wait in is owed, and the vertex's CURRENT value is
 *        sent when the peer's socket takes bytes again, with no further write and no timer.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One real node (graph, router, TCP link) and one raw client that subscribes and then stops
 * reading. Each case fills the socket, turns the link's `memory.io` off, writes, and only then
 * reads:
 *
 *  1. two SAMPLE vertices written twice each: every write returns at once, every shed is
 *     counted, and after the peer reads it gets each vertex's LAST value, once;
 *  2. a STREAM vertex's shed samples stay lost: nothing is owed;
 *  3. writes from a second thread racing the store's refusals and the resends: the last value
 *     the peer sees is the last one written;
 *  4. a write made inside a resend, on a link of the application's own: the router asks for
 *     another turn, so the older value is never the last one.
 *
 * Cases 1 and 2 run on the three shapes of the seam: a peer-named listener (the edge names a
 * session), a flat listener (it names the link) and a dialer.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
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
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "pumped_io.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"

namespace {

using namespace std::chrono_literals;
using tr::graph::fwd_op_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::testing::check;
using tr::testing::pump;
using tr::testing::pump_beside;
using tr::wire::opt_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;
using clock_t_ = std::chrono::steady_clock;

/** @brief The longest one write may take into a full socket, with slack for a sanitizer. */
constexpr auto kNoWait = 250ms;

/** @brief The link's `memory.io`: the heap, until it is told to refuse. */
class refusing_io_t final : public tr::mem::block_source_t {
   public:
    refusing_io_t() noexcept : block_source_t("refusing-io") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        return refuse.load(std::memory_order_relaxed)
                   ? nullptr
                   : tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }
    std::atomic<bool> refuse{false}; /**< @brief Refuse every draw. */
};

/** @brief A VALUE TLV of @p n bytes that opens with @p v, little-endian. */
bytes_t value_of(std::uint32_t v, std::size_t n = 4) {
    bytes_t p(n);
    tr::detail::store_le<std::uint32_t>(p, v);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, p);
    return out;
}

/** @brief A PATH TLV of the one segment @p s. */
bytes_t path_of(std::string_view s) {
    bytes_t body;
    (void)tr::wire::emit_path_segment(body, s);
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}

/** @brief `FIELD{ NAME "subscribers", VALUE index_mode=ELEMENT }`: the `:subscribers[]` append. */
bytes_t subscribers_append() {
    bytes_t body;
    tr::wire::emit_name(body, "subscribers");
    const std::byte one{1};
    tr::wire::emit_tlv(body, type_t::VALUE, opt_t{}, std::span<const std::byte>(&one, 1));
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief The `FWD{WRITE}` that subscribes its sender to `/<name>`, delivered at `<name>`. */
bytes_t subscribe_frame(std::string_view name) {
    bytes_t sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, opt_t{.pl = true}, {});
    return tr::testing::b_fwd(fwd_op_t::WRITE, path_of(name), path_of(name), subscribers_append(),
                              sub);
}

/** @brief Which shape of link publishes. */
enum class shape_t : std::uint8_t { PEER_NAMED, FLAT, DIALER };

/** @brief One node, its link, and a raw client that reads only when told to. */
struct node_t {
    explicit node_t(shape_t shape) {
        const tr::net::link_memory_t memory{.io = &store};
        listener = ::socket(AF_INET, SOCK_STREAM, 0);
        const int small = 4096;
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(at);
        if (shape == shape_t::DIALER) {
            ::setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
            (void)::bind(listener, reinterpret_cast<sockaddr*>(&at), sizeof(at));
            (void)::listen(listener, 1);
            (void)::getsockname(listener, reinterpret_cast<sockaddr*>(&at), &len);
            dialer = std::make_unique<tr::net::tcp_transport_t>(
                "127.0.0.1", ntohs(at.sin_port),
                tr::net::tcp_config_t{.memory = memory, .wait = &io});
            check(router.attach_link("link", *dialer), "the node mounts its dialer");
            (void)dialer->start_receiving();
            peer = ::accept(listener, nullptr, nullptr);
            check(pump(io, [&] { return dialer->link_up(); }), "the dial is up");
            return;
        }
        server = std::make_unique<tr::net::tcp_server_transport_t>(
            0, tr::net::tcp_server_config_t{
                   .memory = memory, .peer_named = shape == shape_t::PEER_NAMED, .wait = &io});
        check(router.attach_link("link", *server), "the node mounts its listener");
        (void)server->start_receiving();
        peer = std::exchange(listener, -1);
        ::setsockopt(peer, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        at.sin_port = htons(server->local_port());
        check(::connect(peer, reinterpret_cast<sockaddr*>(&at), sizeof(at)) == 0,
              "the client connected");
    }
    ~node_t() {
        dialer.reset();
        server.reset();
        if (peer >= 0) ::close(peer);
        if (listener >= 0) ::close(listener);
    }
    node_t(const node_t&) = delete;
    node_t& operator=(const node_t&) = delete;

    /** @brief A vertex `/<name>` the client subscribes to, delivered at `<name>` over there. */
    tr::graph::vertex_handle_t subscribed(std::string_view name, role_t role,
                                          std::uint32_t depth = 1) {
        const auto v = graph.register_vertex(*path_t::parse("/" + std::string(name)), role);
        if (depth > 1)
            (void)graph.set_policy(v, {.retention = tr::graph::retention_t::N, .depth = depth});
        const bytes_t f = subscribe_frame(name);
        bytes_t rec(4);
        tr::detail::store_le<std::uint32_t>(rec, static_cast<std::uint32_t>(f.size()));
        rec.insert(rec.end(), f.begin(), f.end());
        check(
            ::send(peer, rec.data(), rec.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(rec.size()),
            "the client subscribes");
        check(pump(io,
                   [&] {
                       const auto s = tr::testing::read_subscribers(graph, v);
                       return s && s->size() == 1;
                   }),
              "and the node holds its edge");
        return v;
    }

    /** @brief Write @p v, and answer whether the write returned at once. */
    bool write(tr::graph::vertex_handle_t at, const bytes_t& v) {
        const auto t0 = clock_t_::now();
        (void)graph.write(at, tr::testing::make_value(v));
        return clock_t_::now() - t0 < kNoWait;
    }

    [[nodiscard]] std::uint64_t shed() const {
        return (server ? server->drop_stats() : dialer->drop_stats()).dropped_tx;
    }

    /** @brief Take what the socket has now, without waiting, and file each delivery by its
     *         target's name. */
    void read_some() {
        std::byte buf[16384];
        for (ssize_t n; (n = ::recv(peer, buf, sizeof(buf), MSG_DONTWAIT)) > 0;)
            in.insert(in.end(), buf, buf + n);
        std::size_t off = 0;
        while (in.size() - off >= 4) {
            const std::size_t len =
                tr::detail::load_le<std::uint32_t>(std::span<const std::byte>(in).subspan(off, 4));
            if (in.size() - off - 4 < len) break;
            file(std::span<const std::byte>(in).subspan(off + 4, len));
            off += 4 + len;
        }
        in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(off));
    }
    /** @brief One record: the first four value bytes of a FWD{WRITE}, under its `dst` name. */
    void file(std::span<const std::byte> f) {
        const auto d = tr::wire::decode(f);
        if (!d || d->type != type_t::FWD || d->children.size() < 3) return;
        const auto& op = d->children[0].payload;
        if (op.empty() || op[0] != std::byte{std::to_underlying(fwd_op_t::WRITE)}) return;
        const auto& last = d->children.back();
        if (last.type != type_t::VALUE || last.payload.size() < 4) return;
        const auto& dst = d->children[1].payload;
        got[std::string(1, static_cast<char>(dst.back()))].push_back(
            tr::detail::load_le<std::uint32_t>(std::span<const std::byte>(last.payload).first(4)));
    }
    /** @brief Read and drive the link until @p done, or for @p limit. */
    template <class Done>
    bool read_until(Done done, std::chrono::milliseconds limit = 20s) {
        return pump(
            io,
            [&] {
                read_some();
                return done();
            },
            limit);
    }

    refusing_io_t store;
    tr::net::wait_module_t io;
    tr::graph::graph_t graph;
    tr::net::fwd_router_t router{graph};
    std::unique_ptr<tr::net::tcp_server_transport_t> server;
    std::unique_ptr<tr::net::tcp_transport_t> dialer;
    int listener = -1;
    int peer = -1;
    bytes_t in;                                            /**< @brief Bytes not yet a record. */
    std::map<std::string, std::vector<std::uint32_t>> got; /**< @brief Deliveries by vertex. */
};

using seen_t = std::vector<std::uint32_t>;

/** @brief A value no socket buffer here takes whole. */
constexpr std::size_t kBig = 8 * 1024 * 1024;

void test_shed_samples_arrive_later(shape_t shape, const char* what) {
    std::printf("%s: a shed latest value arrives once there is room:\n", what);
    node_t n(shape);
    const auto a = n.subscribed("a", role_t::STORED_VALUE);
    const auto b = n.subscribed("b", role_t::STORED_VALUE);
    const auto c = n.subscribed("c", role_t::STORED_VALUE);

    check(n.write(a, value_of(1, kBig)), "a write the socket cannot finish returned at once");
    check(n.shed() == 0, "its rest is held, nothing is shed");
    n.store.refuse = true;
    check(n.write(b, value_of(10)) && n.write(b, value_of(11)) && n.write(c, value_of(20)) &&
              n.write(c, value_of(21)),
          "four writes behind it returned at once with the store dry");
    check(n.shed() == 4, "and each was shed, counted");

    // The store stays dry: a resend goes out through the socket, not through a block.
    check(n.read_until([&] { return !n.got["b"].empty() && !n.got["c"].empty(); }),
          "the peer reads, and both vertices reach it with no further write");
    tr::testing::pump_for(n.io, 50ms);
    n.read_some();
    check(n.got["a"] == seen_t{1}, "the held record first");
    check(n.got["b"] == seen_t{11} && n.got["c"] == seen_t{21},
          "each owed vertex sent its LAST value, once");
    check(n.shed() == 4, "nothing more was shed");

    n.store.refuse = false;
    check(n.write(b, value_of(12)) && n.read_until([&] { return n.got["b"].size() == 2; }) &&
              n.got["b"].back() == 12,
          "and the next write is delivered as ever");
}

void test_stream_samples_stay_lost(shape_t shape, const char* what) {
    std::printf("%s: a STREAM owes nothing:\n", what);
    node_t n(shape);
    const auto a = n.subscribed("a", role_t::STORED_VALUE);
    const auto s = n.subscribed("s", role_t::STREAM, 8);
    check(n.write(a, value_of(1, kBig)), "the socket is full");
    n.store.refuse = true;
    check(n.write(s, value_of(30)) && n.write(s, value_of(31)), "two samples returned at once");
    check(n.shed() == 2, "both shed, counted");
    n.store.refuse = false;
    check(n.read_until([&] { return !n.got["a"].empty(); }), "the peer reads the held record");
    tr::testing::pump_for(n.io, 100ms);
    n.read_some();
    check(n.got["s"].empty(), "and no stream sample is sent again");
    check(n.write(s, value_of(32)) && n.read_until([&] { return !n.got["s"].empty(); }) &&
              n.got["s"] == seen_t{32},
          "the next one is delivered");
}

void test_the_last_write_wins_a_race(shape_t shape, const char* what) {
    std::printf("%s: writes racing refusals and resends:\n", what);
    node_t n(shape);
    const auto b = n.subscribed("b", role_t::STORED_VALUE);
    const auto a = n.subscribed("a", role_t::STORED_VALUE);
    constexpr std::uint32_t kRounds = 12;
    constexpr std::uint32_t kPerRound = 2000;
    constexpr std::uint32_t kWrites = kRounds * kPerRound;
    std::atomic<bool> written{false};
    std::mutex reading;  // held by the reader, and by a round until its first writes are shed
    std::thread reader([&] {
        while (!written.load(std::memory_order_acquire)) {
            const std::lock_guard lock(reading);
            n.read_some();
        }
    });
    // Each round holds one big record, then writes on a dry store while the peer reads it: the
    // first writes are shed, the later ones race the resends the freed socket brings.
    pump_beside(n.io, [&] {
        for (std::uint32_t i = 0; i < kWrites; ++i) {
            const std::uint32_t at = i % kPerRound;
            if (at == 0) {
                reading.lock();
                n.store.refuse.store(false, std::memory_order_relaxed);
                (void)n.write(a, value_of(i, kBig));
                n.store.refuse.store(true, std::memory_order_relaxed);
            }
            (void)n.write(b, value_of(i + 1));
            if (at == 4) reading.unlock();
        }
        written.store(true, std::memory_order_release);
    });
    reader.join();
    const std::uint64_t shed = n.shed();
    check(n.read_until([&] { return !n.got["b"].empty() && n.got["b"].back() == kWrites; }),
          "the last value written is the last one delivered, with the store still dry");
    tr::testing::pump_for(n.io, 50ms);
    n.read_some();
    check(!n.got["b"].empty() && n.got["b"].back() == kWrites, "and nothing older follows it");
    check(shed != 0, "the race did shed");
    std::printf("  delivered %zu of %u, shed %llu\n", n.got["b"].size(), kWrites,
                static_cast<unsigned long long>(shed));
}

/** @brief A link with a queue of its own making: sheds what it is told to, marking the edge, and
 *         can run a write inside a send. */
class queueing_link_t final : public tr::net::transport_t {
   public:
    void send(std::span<const std::byte>) override {}
    void send(std::span<const std::span<const std::byte>>) override {}
    void send(std::span<const std::span<const std::byte>>, const tr::graph::value_t& value,
              const tr::graph::delivery_lane_t& lane) override {
        if (full) {
            (void)lane.owe();
            return;
        }
        if (inside) std::exchange(inside, nullptr)();
        const std::span<const std::byte> v = value.links()[0].bytes();
        sent.push_back(tr::detail::load_le<std::uint32_t>(v.last(4)));
    }
    void set_room_notifier(room_fn_t fn) noexcept override { room = fn; }
    void inject(std::span<const std::byte> f) { rx_.deliver_borrowed(f); }
    /** @brief Report room; whether the router asks to be called again. */
    bool report() { return notify_room(room, {}); }

    bool full = false;               /**< @brief Shed every delivery. */
    std::function<void()> inside;    /**< @brief Run once, before the next value goes out. */
    room_fn_t room = nullptr;        /**< @brief What the router installed. */
    std::vector<std::uint32_t> sent; /**< @brief The values that went out, in order. */
};

void test_a_write_overtaking_a_resend_is_sent_again() {
    std::printf("a write that overtakes a resend is not left behind the older value:\n");
    tr::graph::graph_t graph;
    tr::net::fwd_router_t router(graph);
    queueing_link_t link;
    check(router.attach_link("link", link), "the node mounts a link of the application's own");
    const auto v = graph.register_vertex(*path_t::parse("/a"), role_t::STORED_VALUE);
    link.inject(subscribe_frame("a"));
    const auto write = [&](std::uint32_t x) {
        (void)graph.write(v, tr::testing::make_value(value_of(x)));
    };
    link.full = true;
    write(1);
    write(2);
    check(link.sent.empty(), "two writes were shed");
    link.full = false;
    link.inside = [&] { write(3); };  // stored and sent while the resend holds value 2
    check(link.report(), "the router asks for another turn");
    check(link.sent == seen_t{3, 2}, "since the older value went out last");
    check(!link.report() && link.sent == seen_t{3, 2, 3}, "and on that turn sends the current one");
    check(!link.report() && link.sent.size() == 3, "after which nothing is owed");
}

}  // namespace

int main() {
    constexpr struct {
        shape_t shape;
        const char* what;
    } kShapes[] = {{shape_t::PEER_NAMED, "peer-named listener"},
                   {shape_t::FLAT, "flat listener"},
                   {shape_t::DIALER, "dialer"}};
    for (const auto& s : kShapes) {
        test_shed_samples_arrive_later(s.shape, s.what);
        test_stream_samples_stay_lost(s.shape, s.what);
        test_the_last_write_wins_a_race(s.shape, s.what);
    }
    test_a_write_overtaking_a_resend_is_sent_again();
    return tr::testing::summary("latest_value_owed");
}
