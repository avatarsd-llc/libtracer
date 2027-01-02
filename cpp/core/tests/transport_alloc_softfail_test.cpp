/**
 * @file
 * @brief #848 — the transport EGRESS framing path never aborts on a tight heap: a refusing
 *        allocator must produce a DROPPED FRAME AND A LIVE NODE, never `abort()`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * ## Why this TU owns `operator new` rather than leaning on `probe_fail_hook_t::hook`
 *
 * `tr::detail::probe_fail_hook_t::hook` (`%mem_heap.hpp`) is consulted only inside `probe_bytes` /
 * `probe_hook_ok` — i.e. only by code that ALREADY went through a `try_*` seam. An
 * **unguarded** `std::vector::reserve`/`resize`/`push_back` never touches it, so a test built
 * on that hook alone passes vacuously on the broken code at exactly the sites that matter.
 * These tests therefore fail the REAL allocator: the TU overrides the global
 * `operator new`/`delete` family with a fail-the-k-th-allocation injector, which is the one
 * thing every allocation on the path goes through. The hook seam is exercised too (
 * `iov_table_t::acquire` honours it), so the cheaper injection point stays live and tested.
 *
 * The arming state is `thread_local`, so only the test thread's allocations are affected —
 * the transports' recv threads run untouched, and the test can drive a live socket pair while
 * its own `send()` call sees an exhausted heap.
 *
 * A host build has exceptions ON, so an unguarded allocation failure surfaces here as an
 * escaping `std::bad_alloc`. That is the SAME failure the shipping `-fno-exceptions` MCU
 * profile turns into `abort()`: an escaping `bad_alloc` at injection point k is a mechanical
 * proof that allocation k on that path is unguarded.
 *
 * Coverage — one behavioural case per transport, plus the RFC 6455 §5.5 control-frame rules
 * that make the PONG reply unfailable rather than droppable:
 *   - ws server `send(span)` / `send(iov)` / the directed peer facade (A2, A3, B1, B2);
 *   - ws client `send(span)` — the one nothrow twin (A5);
 *   - tcp `send(iov)` and the multi-peer broadcast scratch;
 *   - udp `send(iov)`;
 *   - can `can_transport_t::send` — its advertise and its payload (A1, #2661 — both
 *     allocations are DELETED, not guarded, so the cases are a zero-allocation census on the
 *     transport and a send under refusing stores, not a drop leg), and its native gather
 *     (#2679): the iov and retained forms draw nothing either, and their wire is held to the
 *     contiguous `can_frame_at` cut at span joins mid-slice and on slice edges;
 *   - loopback `send(iov)` (#2679): one block per frame, the receiver's, never the egress store;
 *   - the oversized / non-final control frame fails the connection instead of being echoed;
 *   - #1780: the transports' own growth sites on the allocation seam — the ws server's
 *     session and handshake store, a factory's link object, the CAN reassembler and the CAN
 *     receive tables — each refused at an injected `block_source_t`.
 *
 * ## What this harness deliberately does NOT gate: three sites, named
 *
 * **The two PING→PONG call sites.** The two PONG replies
 * (the server framing's `PING` case — reached only from `on_readable` —
 * and the client `serve` loop's) build
 * their frame with `ws::encode_server_control` / `ws::encode_client_control` into a stack
 * `std::array`. That the ENCODERS allocate nothing is gated — `bench_failable_census guard`
 * holds both to `NOALLOC`. That these two call sites CHOSE the stack encoder is not gated
 * here, and cannot be: the injector state above is `thread_local` to the test thread, while
 * a PONG is built on the transport's own poll / recv thread, so no arming this test can do
 * is visible to it. Swapping either call site back to a heap encoder would therefore not
 * redden anything in this file. Gating it would mean a process-wide injector, which would
 * also arm the transports' unrelated receive allocations and make every case here flaky — a
 * worse instrument than the census arm plus this note.
 *
 * **`can_transport_t::emit_hello`'s dropped `hello.path = cfg_.path`.** #848 dropped the same
 * `std::string` path copy in TWO places, and only one of them is gated. MEASURED, by putting
 * each line back and rebuilding:
 *   - `send_impl`'s `adv.path = cfg_.path` restored => A1 REDDENS (91 PASS / 1 FAIL, rc=1):
 *     "a CAN send allocates NOTHING — payload, framing and advertise alike".
 *   - `emit_hello`'s `hello.path = cfg_.path` restored (`cpp/links/can/src/transport_can.cpp:224`)
 *     => everything stays green: 92 PASS / 0 FAIL here, 88/88 under `ctest`.
 * That gap is a DIFFERENT reason from the two PONG sites above, not a weaker version of it.
 * `emit_hello` is called exactly once, from the constructor
 * (`cpp/links/can/src/transport_can.cpp:99`), so it is neither per-send nor peer-reachable, and the
 * wire is unchanged either way
 * (`emit_advertise` never reads `advertise_t::path` — it walks `cfg_.path` in place). It is
 * outside what A1's per-send allocation BUDGET is a budget over. The copy A1 does cover is
 * the one a peer can provoke: `send_impl` calls `emit_advertise` on every send that carries
 * bytes (`cpp/links/can/src/transport_can.cpp:262`).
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
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/can/can.hpp"
#include "libtracer/can/can_framing.hpp"
#include "libtracer/can/can_reassembly.hpp"
#include "libtracer/can/transport_can.hpp"
#include "libtracer/common/builtin_transports.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_slab_pool.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/loopback.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "own_thread_links.hpp"
#include "route_frame_builder.hpp"  // host-only frame builders (#1779)
#include "test_support.hpp"

// --- the fail-the-k-th-allocation injector (this TU owns the override) -------

namespace {

/** @brief The endpoint run a test group may span: the whole CAN data window. */
constexpr std::uint32_t kRun = 4095;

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

thread_local bool t_armed = false;      /**< @brief Count/fail only on the arming thread. */
thread_local std::size_t t_allocs = 0;  /**< @brief Allocations seen since arming. */
thread_local std::size_t t_fail_at = 0; /**< @brief Fail this allocation index; 0 = never. */

/** @brief `malloc`, but counted and (when armed at index @ref t_fail_at) refused. */
void* counted_alloc(std::size_t size, std::size_t align) {
    if (t_armed) {
        ++t_allocs;
        if (t_fail_at != 0 && t_allocs == t_fail_at) return nullptr;
    }
    const std::size_t n = size != 0 ? size : 1;
    if (align <= alignof(std::max_align_t)) return std::malloc(n);
    // aligned_alloc requires a size that is a whole multiple of the alignment.
    return std::aligned_alloc(align, ((n + align - 1) / align) * align);
}

}  // namespace

void* operator new(std::size_t size) {
    void* p = counted_alloc(size, alignof(std::max_align_t));
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t size) {
    void* p = counted_alloc(size, alignof(std::max_align_t));
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return counted_alloc(size, alignof(std::max_align_t));
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return counted_alloc(size, alignof(std::max_align_t));
}
void* operator new(std::size_t size, std::align_val_t a) {
    void* p = counted_alloc(size, static_cast<std::size_t>(a));
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t size, std::align_val_t a) {
    void* p = counted_alloc(size, static_cast<std::size_t>(a));
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new(std::size_t size, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_alloc(size, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t size, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_alloc(size, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { std::free(p); }

namespace {

using namespace std::chrono_literals;
namespace ws = tr::net::ws;
namespace can = tr::net::can;

using tr::testing::check;

/**
 * @brief A ws client's memory on the RAW platform heap (#1777).
 *
 * A link's egress store defaults to the host net sub-pool, which asks the platform allocator
 * only for whole slabs and keeps a couple warm, so the k-th-allocation injector would reach a
 * cold slab once and then nothing. Every link in this TU is put on the raw heap instead (the
 * servers, tcp and udp links through `set_egress_source`), where each egress block is one
 * `operator new` the injector can refuse — the instrument the cases below are built on.
 */
const tr::net::ws_client_config_t kRawWs{.memory = {.io = &tr::mem::heap_source()}};

/** @brief One armed window: allocation @p fail_at on THIS thread returns null / throws. */
struct arm_t {
    explicit arm_t(std::size_t fail_at) noexcept {
        t_allocs = 0;
        t_fail_at = fail_at;
        t_armed = true;
    }
    ~arm_t() {
        t_armed = false;
        t_fail_at = 0;
    }
    arm_t(const arm_t&) = delete;
    arm_t& operator=(const arm_t&) = delete;
};

/**
 * @brief Run @p op with allocation @p k refused; report whether the failure ESCAPED.
 *
 * An escape is the defect: on the MCU profile the same failure is `abort()`.
 */
template <class F>
bool escapes_at(std::size_t k, F&& op) {
    try {
        const arm_t arm(k);
        op();
    } catch (const std::bad_alloc&) {
        return true;
    }
    return false;
}

/** @brief Run @p op with the allocator counting but never refusing; return the count. */
template <class F>
std::size_t count_allocs(F&& op) {
    const arm_t arm(0);
    op();
    return t_allocs;
}

/**
 * @brief Sweep injection points 1..@p n and report how many ESCAPED; @p refused, when given,
 *        is raised once per send whose refusal FIRED.
 *
 * A refusal fires when the send reaches its k-th allocation. One that makes fewer, because it
 * found the peer idle where the count was taken with the peer busy, is not refused and goes
 * whole, so a row that asserts the drops (#3080) asserts them on the sends counted here.
 */
template <class F>
std::size_t escape_sweep(std::size_t n, F&& op, std::size_t* refused = nullptr) {
    std::size_t escaped = 0;
    std::size_t fired = 0;
    for (std::size_t k = 1; k <= n; ++k)
        if (escapes_at(k, [&] {
                op();
                fired += t_allocs >= k ? 1U : 0U;
            }))
            ++escaped;
    if (refused != nullptr) *refused += fired;
    return escaped;
}

/** @brief `tr::detail::probe_fail_hook_t::hook` set for the guard's lifetime, cleared after. */
struct hook_guard_t {
    explicit hook_guard_t(bool (*hook)(std::size_t) noexcept) noexcept {
        tr::detail::probe_fail_hook_t::hook = hook;
    }
    ~hook_guard_t() { tr::detail::probe_fail_hook_t::hook = nullptr; }
    hook_guard_t(const hook_guard_t&) = delete;
    hook_guard_t& operator=(const hook_guard_t&) = delete;
};

/** @brief A frame sink a transport receiver pushes into (count + last bytes). */
struct sink_t {
    mutable std::mutex m;
    std::size_t count = 0;
    std::vector<std::byte> last;

    void push(std::span<const std::byte> f) {
        const std::lock_guard lock(m);
        ++count;
        last.assign(f.begin(), f.end());
    }
    [[nodiscard]] std::size_t n() const {
        const std::lock_guard lock(m);
        return count;
    }
    [[nodiscard]] std::vector<std::byte> bytes() const {
        const std::lock_guard lock(m);
        return last;
    }
    [[nodiscard]] bool wait_for(std::size_t want, std::chrono::milliseconds budget) const {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (std::chrono::steady_clock::now() < deadline) {
            if (n() >= want) return true;
            std::this_thread::sleep_for(5ms);
        }
        return n() >= want;
    }
};

// --- raw-socket helpers (the ws_transport_test idiom) -----------------------

/** @brief Connect a raw TCP client to `127.0.0.1:port`; -1 on failure. */
int tcp_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/** @brief Write every byte of @p b to @p fd. */
void write_bytes(int fd, std::span<const std::byte> b) {
    std::size_t off = 0;
    while (off < b.size()) {
        const ssize_t n = ::send(fd, b.data() + off, b.size() - off, 0);
        if (n <= 0) return;
        off += static_cast<std::size_t>(n);
    }
}

/** @brief Read until @p done or the budget expires; `*closed` is set on a clean peer FIN. */
template <typename Done>
std::vector<std::byte> read_until(int fd, Done done, std::chrono::milliseconds budget,
                                  bool* closed = nullptr) {
    std::vector<std::byte> buf;
    std::array<std::byte, 4096> chunk;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!done(buf) && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 25) <= 0) continue;
        const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (n <= 0) {
            // poll() said readable, so this is a real end-of-connection: a clean FIN (0) or
            // an RST (-1), which is what a close with unread bytes still queued produces.
            if (closed != nullptr) *closed = true;
            break;
        }
        buf.insert(buf.end(), chunk.data(), chunk.data() + n);
    }
    return buf;
}

/** @brief A MASKED client→server frame (RFC 6455 §5.3), 7-bit or 16-bit length. */
std::vector<std::byte> masked_client_frame(ws::opcode_t op, std::span<const std::byte> payload,
                                           bool fin = true) {
    static constexpr std::array<std::uint8_t, 4> mask{0x37, 0xFA, 0x21, 0x3D};
    std::vector<std::byte> out;
    out.push_back(static_cast<std::byte>((fin ? 0x80u : 0x00u) | static_cast<std::uint8_t>(op)));
    const std::size_t len = payload.size();
    if (len < 126) {
        out.push_back(static_cast<std::byte>(0x80u | static_cast<std::uint8_t>(len)));
    } else {
        out.push_back(static_cast<std::byte>(0x80u | 126u));
        out.push_back(static_cast<std::byte>((len >> 8) & 0xFFu));
        out.push_back(static_cast<std::byte>(len & 0xFFu));
    }
    for (std::uint8_t m : mask) out.push_back(static_cast<std::byte>(m));
    for (std::size_t i = 0; i < len; ++i)
        out.push_back(
            static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[i]) ^ mask[i % 4]));
    return out;
}

/** @brief Drive the RFC 6455 opening handshake on a raw client fd; true on 101. */
bool raw_handshake(int cfd) {
    static constexpr std::string_view kUpgrade =
        "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    write_bytes(cfd, std::span<const std::byte>(reinterpret_cast<const std::byte*>(kUpgrade.data()),
                                                kUpgrade.size()));
    const auto resp = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                       .find("\r\n\r\n") != std::string_view::npos;
        },
        2s);
    return std::string_view(reinterpret_cast<const char*>(resp.data()), resp.size())
               .find("101 Switching Protocols") != std::string_view::npos;
}

/**
 * @brief Block until @p server counts at least @p want OPEN peers.
 *
 * `raw_handshake` returning means the CLIENT read the 101 — which is one instruction earlier
 * than the server publishing the slot, since `on_readable` writes the response and only then
 * opens the session (its egress, then `open = true`). A broadcast in that instant skips the
 * slot, so a `send` here could be lost (#2144). This barrier asserts the predicate DIRECTLY:
 * `enumerate_peers` visits exactly the open, named slots, which is the same predicate `send`
 * broadcasts over. (The peer's routable `p<slot>~<gen>` name is stamped at accept regardless of the
 * server's `peer_named` setting, so this works on a default server too.)
 */
template <class Server>
[[nodiscard]] bool wait_for_peers(const Server& server, std::size_t want,
                                  std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        std::size_t n = 0;
        server.enumerate_peers([&n](std::string_view) { ++n; });
        if (n >= want) return true;
        std::this_thread::sleep_for(2ms);
    }
    return false;
}

/**
 * @brief Wait until a ws server's egress toward the one raw client @p cfd is idle.
 *
 * The `101` is the session's first egress frame (#2144), and the poll thread can still hold
 * the peer's writer role for an instant after the client has read it. A send in that instant
 * queues, which needs a frame: so a test that counts a send's allocations first settles the
 * peer. A one-byte send that finds it idle allocates nothing, and the sender lets the role go
 * itself. Each probe is read off the socket before the next is sent, so a probe that queued has
 * been written and the poll thread has had its turn to let the role go: probes sent back to back
 * would all queue behind the one the poll thread is still writing. Nothing is refused here, so
 * every probe arrives, three bytes each (a 2-byte header and its one byte), and is dropped.
 */
template <class Send>
[[nodiscard]] bool settle(int cfd, Send&& send) {
    const std::array<std::byte, 1> one{std::byte{0x5A}};
    for (int attempt = 0; attempt < 100; ++attempt) {
        const bool idle = count_allocs([&] { send(std::span<const std::byte>(one)); }) == 0;
        if (read_until(
                cfd, [](const std::vector<std::byte>& b) { return b.size() >= 3; }, 2s)
                .size() != 3)
            return false;
        if (idle) return true;
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

/** @brief > `kMaxInlineIov` (16) + the header entry, so the egress table must overflow. */
constexpr std::size_t kWideSpans = 24;

/** @brief The wire size of a `kWideSpans`-byte server frame: a 2-byte header (len < 126). */
constexpr std::size_t kWideFrameBytes = kWideSpans + 2;

/**
 * @brief Read @p frames wide server frames off @p cfd; true when that is exactly what came:
 *        each a whole `kWideSpans`-byte frame, back to back, with nothing between them.
 *
 * The wire half of a "dropped" row (#3080), with no silence window to wait out: the row ends
 * on an unrefused send, and a TCP stream keeps the order, so a refused frame torn onto the
 * wire would sit ahead of the last whole one and misframe what follows it.
 */
[[nodiscard]] bool whole_wide_frames(int cfd, std::size_t frames) {
    const std::size_t want = frames * kWideFrameBytes;
    std::vector<std::byte> got =
        read_until(cfd, [want](const std::vector<std::byte>& b) { return b.size() >= want; }, 2s);
    bool whole = got.size() == want;
    for (std::size_t off = 0; whole && off < want; off += kWideFrameBytes) {
        const auto dec = ws::decode_frame(std::span<std::byte>(got).subspan(off));
        whole = dec.has_value() && dec->second == kWideFrameBytes &&
                dec->first.payload.size() == kWideSpans;
    }
    return whole;
}

/** @brief A gather of @p n one-byte spans over @p storage — a deliberately wide iov. */
std::vector<std::span<const std::byte>> wide_gather(const std::vector<std::byte>& storage,
                                                    std::size_t n) {
    std::vector<std::span<const std::byte>> iov;
    iov.reserve(n);
    for (std::size_t i = 0; i < n; ++i) iov.emplace_back(storage.data() + i, 1);
    return iov;
}

// ---------------------------------------------------------------------------
// WS server (A2, A3, B1, B2)
// ---------------------------------------------------------------------------

/**
 * @brief A2/A3: the single-span server send now rides the gathered path, so it allocates
 *        NOTHING — it used to build a whole `std::vector` frame on every send.
 */
void test_ws_server_send_span_is_allocation_free() {
    std::printf("ws server send(span) — allocation-free (A2/A3):\n");
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "server bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");
    check(settle(cfd, [&](std::span<const std::byte> b) { server.send(b); }),
          "the peer's egress is idle");

    std::array<std::byte, 8> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i + 1);

    // The sentinel start (not 0) keeps the count assertion honest: if the send throws, the
    // assignment below never runs, and a zero-initialised counter would still read as PASS.
    std::size_t allocs = static_cast<std::size_t>(-1);
    const bool escaped = escapes_at(1, [&] {
        server.send(std::span<const std::byte>(payload));
        allocs = t_allocs;
    });
    check(!escaped, "send(span) with the FIRST allocation refused does not throw");
    check(allocs == 0, "send(span) performs ZERO heap allocations");

    auto got = read_until(cfd, [](const std::vector<std::byte>& b) { return b.size() >= 10; }, 2s);
    const auto dec = ws::decode_frame(got);
    check(dec.has_value() && dec->first.payload.size() == payload.size() &&
              std::memcmp(dec->first.payload.data(), payload.data(), payload.size()) == 0,
          "the peer received the frame intact");
    ::close(cfd);
}

/**
 * @brief B1/B2: an overflowing gather — whose entry count is the SENDING peer's choice —
 *        drops the frame and leaves the node live. It used to `resize()` a throwing vector.
 */
void test_ws_server_send_iov_overflow_drops() {
    std::printf("ws server send(iov) — overflow gather drops, node lives (B1/B2):\n");
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "server bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");
    check(settle(cfd, [&](std::span<const std::byte> b) { server.send(b); }),
          "the peer's egress is idle");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0xAB});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { server.send(std::span<const std::span<const std::byte>>(iov)); };

    // How many allocations this send makes bounds the sweep: injecting past the last one
    // would merely let the send succeed and make the "nothing arrived" assertion vacuous.
    const std::size_t n_allocs = count_allocs(send_wide);
    check(n_allocs >= 1, "the wide gather really does reach the overflow store");
    const auto baseline = read_until(
        cfd, [](const std::vector<std::byte>& b) { return b.size() >= kWideFrameBytes; }, 2s);
    check(baseline.size() == kWideFrameBytes, "the unrefused baseline frame arrived whole");

    // EVERY injection point on the send path, not just the first.
    const std::uint64_t shed = server.drop_stats().dropped_tx;
    std::size_t refused = 0;
    const std::size_t escaped = escape_sweep(n_allocs, send_wide, &refused);
    check(escaped == 0, "no allocation failure escapes send(iov) at any injection point");
    check(refused >= 1, "the sweep refused at least one send");

    // The probe_fail_hook_t::hook seam iov_table_t::acquire honours reaches the same drop leg.
    {
        const hook_guard_t hook([](std::size_t) noexcept { return false; });
        send_wide();
    }
    ++refused;
    check(server.drop_stats().dropped_tx == shed + refused,
          "every refused frame was DROPPED, and counted");

    // ... and the node is still live: the next send, unrefused, arrives whole, right behind
    // the sends the sweep did not refuse, with no torn frame ahead of it.
    // Sent since the baseline: the sweep's n_allocs, the hook's one and this one.
    send_wide();
    check(whole_wide_frames(cfd, n_allocs + 2 - refused),
          "the node is LIVE: the next gather arrives whole, and nothing torn came before it");
    ::close(cfd);
}

/**
 * @brief The directed per-peer facade: its single-span send allocates NOTHING (the A2/A3
 *        twin of `test_ws_server_send_span_is_allocation_free`), and its gather takes the
 *        same overflow store, and the same answer.
 *
 * Both halves are needed. Delivery through `peer_endpoint_t::send(span)` is already
 * asserted by `ws_transport_test`'s directed-send case — but delivery is equally true of
 * the pre-#848 body, which built a whole `std::vector` frame per send. Only the allocation
 * assertion below distinguishes them, so without it the #848 property of THIS site is
 * ungated while its behaviour is covered.
 */
void test_ws_peer_endpoint_send_iov_overflow_drops() {
    std::printf(
        "ws peer_endpoint send — directed span allocates nothing, gather drops (A2/A3/B1):\n");
    tr::net::ws_server_transport_t server(0, {.peer_named = true});
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "peer-named server bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    tr::net::transport_t* peer = nullptr;
    for (int i = 0; i < 200 && peer == nullptr; ++i) {
        peer = server.peer_link(tr::testing::session_in_slot(server, 0));
        if (peer == nullptr) std::this_thread::sleep_for(10ms);
    }
    check(peer != nullptr, "the peer resolved by name");
    if (peer == nullptr) {
        ::close(cfd);
        return;
    }
    check(settle(cfd, [&](std::span<const std::byte> b) { peer->send(b); }),
          "the peer's egress is idle");

    // A2/A3 — the DIRECTED single-span send, first: it rides the same gathered path as the
    // broadcast override, so the frame header is stack-built and the caller's payload goes
    // to the wire by reference. `span_allocs` starts at a sentinel, not 0, so a throw that
    // skips the assignment cannot leave the count assertion vacuously true.
    std::array<std::byte, 8> payload{};
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i + 1);
    std::size_t span_allocs = static_cast<std::size_t>(-1);
    const bool span_escaped = escapes_at(1, [&] {
        peer->send(std::span<const std::byte>(payload));
        span_allocs = t_allocs;
    });
    check(!span_escaped, "directed send(span) with the FIRST allocation refused does not throw");
    check(span_allocs == 0, "directed send(span) performs ZERO heap allocations");
    auto one = read_until(cfd, [](const std::vector<std::byte>& b) { return b.size() >= 10; }, 2s);
    const auto one_dec = ws::decode_frame(one);
    check(one_dec.has_value() && one_dec->first.payload.size() == payload.size() &&
              std::memcmp(one_dec->first.payload.data(), payload.data(), payload.size()) == 0,
          "the peer received the directed single-span frame intact");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0xCD});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { peer->send(std::span<const std::span<const std::byte>>(iov)); };

    const std::size_t n_allocs = count_allocs(send_wide);
    check(n_allocs >= 1, "the wide gather really does reach the overflow store");
    const auto baseline = read_until(
        cfd, [](const std::vector<std::byte>& b) { return b.size() >= kWideFrameBytes; }, 2s);
    check(baseline.size() == kWideFrameBytes, "the unrefused baseline frame arrived whole");

    const std::uint64_t shed = peer->drop_stats().dropped_tx;
    std::size_t refused = 0;
    const std::size_t escaped = escape_sweep(n_allocs, send_wide, &refused);
    check(escaped == 0, "no allocation failure escapes the directed send(iov)");
    check(refused >= 1, "the sweep refused at least one directed send");
    check(peer->drop_stats().dropped_tx == shed + refused,
          "every refused directed frame was DROPPED, and counted");

    // Sent since the baseline: the sweep's n_allocs and this one.
    send_wide();
    check(whole_wide_frames(cfd, n_allocs + 1 - refused),
          "the node is LIVE: the next directed gather arrives whole, nothing torn before it");
    ::close(cfd);
}

// ---------------------------------------------------------------------------
// WS client (A5 — the one surviving nothrow twin)
// ---------------------------------------------------------------------------

/**
 * @brief A5: the masked client frame is the ONE WS egress buffer that survives (a client
 *        frame's wire bytes are not the caller's bytes), so it is the nothrow twin over a
 *        reused buffer — exhaustion DROPS the frame, and the link keeps working after.
 */
void test_ws_client_send_drops_then_recovers() {
    std::printf("ws client send(span) — nothrow twin drops, link recovers (A5):\n");
    sink_t at_server;
    auto srv_rx = [&](std::span<const std::byte> f) { at_server.push(f); };
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "server bound");
    server.set_receiver(srv_rx);

    const std::vector<std::byte> payload(64, std::byte{0x5A});

    // How many allocations a COLD send makes bounds the sweep below. Measured on a client of
    // its own: `tx_buf_` keeps its block between sends, so a count taken from an already-warm
    // client would be 0 and every injection point would be vacuous.
    std::size_t n_allocs = 0;
    {
        tr::net::ws_client_transport_t probe("127.0.0.1", server.local_port(), kRawWs);
        probe.start_receiving();
        check(probe.ok() && tr::testing::wait_until_up(probe), "ws probe client handshaken");
        n_allocs = count_allocs([&] { probe.send(payload); });
        check(at_server.wait_for(1, 2s), "the unrefused baseline frame arrived");
    }
    // The whole point of moving this path off `tr::detail::try_reserve`: that helper probed
    // with a nothrow allocation and then ran a THROWING `std::vector::reserve` behind it, so a
    // cold encode had TWO allocation points and only the first was refusable — refusing the
    // second crossed `try_reserve`'s own `noexcept` and called std::terminate (an abort no
    // test can catch, and a bare abort() under -fno-exceptions). One allocation here means
    // there is no unguardable second step left to refuse.
    check(n_allocs == 1,
          "a cold send makes exactly ONE refusable allocation (no unguardable second step)");

    // EVERY injection point, each on a client whose tx_buf_ is still COLD. The drop is the
    // client's own count, taken on the sending thread, so no window waits for an arrival.
    for (std::size_t k = 1; k <= n_allocs; ++k) {
        tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(), kRawWs);
        client.start_receiving();
        check(client.ok() && tr::testing::wait_until_up(client), "ws client handshaken");
        const std::uint64_t shed = client.drop_stats().dropped_tx;
        const bool escaped = escapes_at(k, [&] { client.send(payload); });
        check(!escaped, "send with the frame-buffer growth refused does not throw");
        check(client.drop_stats().dropped_tx == shed + 1, "the refused frame was DROPPED, counted");
    }

    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port(), kRawWs);
    client.start_receiving();
    check(client.ok() && tr::testing::wait_until_up(client), "ws client handshaken");
    client.send(payload);
    check(at_server.wait_for(2, 2s), "the node is LIVE: the next send arrives");
    check(at_server.n() == 2, "and it is the only one after the baseline");
    check(at_server.bytes() == payload, "and its bytes are intact");
}

// ---------------------------------------------------------------------------
// TCP — the two sites the issue's inventory missed: `prefixed_iov_t`'s record table
// (transport_tcp.cpp:68, acquired at :78) and the broadcast's per-peer scratch, which #871
// moved into the shared fan-out (posix_endpoint.cpp:366, acquired at :367 — one store for
// both servers now, so this vector exercises the ws one too).
// Both were a THROWING `resize` before #848 (base 3479051: :78 and :358).
// ---------------------------------------------------------------------------

/** @brief The identical overflow gather over TCP: a wide iov drops, then the link recovers. */
void test_tcp_send_iov_overflow_drops() {
    std::printf("tcp send(iov) — overflow gather drops, node lives:\n");
    sink_t at_listener;
    auto listener_rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    tr::net::tcp_transport_t listener(std::uint16_t{0});
    listener.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(listener.ok(), "listener bound");
    listener.set_receiver(listener_rx);
    tr::net::tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(dialer.ok(), "dialer started");
    dialer.start_receiving();
    check(tr::testing::wait_until_up(dialer), "dialer connected (#2857)");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x11});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { dialer.send(std::span<const std::span<const std::byte>>(iov)); };

    const std::size_t n_allocs = count_allocs(send_wide);
    check(n_allocs >= 1, "the wide gather really does reach the overflow store");
    check(at_listener.wait_for(1, 2s), "the unrefused baseline record arrived");

    const std::uint64_t shed = dialer.drop_stats().dropped_tx;
    std::size_t refused = 0;
    const std::size_t escaped = escape_sweep(n_allocs, send_wide, &refused);
    check(escaped == 0, "no allocation failure escapes tcp send(iov)");
    check(refused >= 1, "the sweep refused at least one send");
    check(dialer.drop_stats().dropped_tx == shed + refused,
          "every refused record was DROPPED, and counted");

    // The stream keeps the order: a torn record ahead of this one would misframe it.
    const std::size_t want = 1 + (n_allocs - refused) + 1;
    send_wide();
    check(at_listener.wait_for(want, 2s), "the node is LIVE: the next record arrives");
    check(at_listener.n() == want && at_listener.bytes().size() == kWideSpans,
          "and it is the whole gather, with nothing torn before it");
}

/**
 * @brief The multi-peer broadcast's record table takes the same treatment.
 *
 * The per-peer scratch copy this case was written for is GONE (#932): `write_all_iov`
 * no longer consumes its gather, so the fan-out writes the one record table to every
 * peer. The remaining store — the record table itself — must still soft-fail.
 */
void test_tcp_server_broadcast_scratch_drops() {
    std::printf("tcp server broadcast — record gather drops, node lives:\n");
    sink_t at_peer;
    auto peer_rx = [&](std::span<const std::byte> f) { at_peer.push(f); };
    tr::net::tcp_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "tcp server bound");
    tr::net::tcp_transport_t peer("127.0.0.1", server.local_port());
    peer.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(peer.ok(), "peer connected");
    peer.set_receiver(peer_rx);
    peer.start_receiving();
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x22});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { server.send(std::span<const std::span<const std::byte>>(iov)); };

    const std::size_t n_allocs = count_allocs(send_wide);
    check(n_allocs == 1, "ONE store allocation: the record table (no per-peer scratch, #932)");
    check(at_peer.wait_for(1, 2s), "the unrefused baseline broadcast arrived");

    const std::uint64_t shed = server.drop_stats().dropped_tx;
    std::size_t refused = 0;
    const std::size_t escaped = escape_sweep(n_allocs, send_wide, &refused);
    check(escaped == 0, "no allocation failure escapes the tcp broadcast");
    check(server.drop_stats().dropped_tx == shed + refused,
          "every refused broadcast was DROPPED, and counted");

    const std::size_t want = 1 + (n_allocs - refused) + 1;
    send_wide();
    check(at_peer.wait_for(want, 2s), "the node is LIVE: the next broadcast arrives");
    check(at_peer.n() == want && at_peer.bytes().size() == kWideSpans,
          "and it is the whole gather, with nothing torn before it");
}

// ---------------------------------------------------------------------------
// UDP (transport_udp.cpp:103)
// ---------------------------------------------------------------------------

/** @brief The datagram gather's overflow store: refuse it and the datagram drops. */
/**
 * @brief `transport_t::send(iov)`'s DEFAULT body — the gather every transport that does not
 *        override it lands on, `can_transport_t` and any embedder's included.
 *
 * `compact_cache_test` already drives this path's drop leg through `probe_fail_hook_t::hook`, but a
 * hook the code consults by hand cannot see an allocation the code makes without asking:
 * this body used `tr::detail::try_reserve`, whose second step is a THROWING
 * `std::vector::reserve` behind a `noexcept`, so refusing that allocation terminated instead
 * of dropping. Only the k-th-allocation injector reaches it, so the sweep lives here.
 */
void test_default_send_iov_gather_drops() {
    std::printf("transport_t::send(iov) default gather — drops, never aborts:\n");
    struct counting_link_t : tr::net::transport_t {
        // The base send(iov) is deliberately NOT overridden — it is the case under test.
        using tr::net::transport_t::send;
        std::size_t sends = 0;
        std::size_t bytes = 0;
        void send(std::span<const std::byte> f) override {
            ++sends;
            bytes = f.size();
        }
    };
    counting_link_t link;
    link.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    const std::vector<std::byte> storage(kWideSpans, std::byte{0x5C});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { link.send(std::span<const std::span<const std::byte>>(iov)); };

    const std::size_t n_allocs = count_allocs(send_wide);
    check(n_allocs == 1, "the gather makes exactly ONE refusable allocation");
    check(link.sends == 1 && link.bytes == kWideSpans, "the baseline gather was sent whole");

    const std::size_t escaped = escape_sweep(n_allocs, send_wide);
    check(escaped == 0, "no allocation failure escapes the default send(iov)");
    check(link.sends == 1, "every refused gather was DROPPED, not truncated");

    send_wide();
    check(link.sends == 2 && link.bytes == kWideSpans,
          "the link is LIVE: the next gather is whole");
}

void test_udp_send_iov_overflow_drops() {
    std::printf("udp send(iov) — overflow gather drops, node lives:\n");
    sink_t at_b;
    auto b_rx = [&](std::span<const std::byte> f) { at_b.push(f); };
    // EPHEMERAL ports, like every other case here. Hardcoded ones (this test used 47140/47141)
    // make the binary non-reentrant: two concurrent copies — which is exactly what
    // `ctest -j` runs — bind the same pair and cross-deliver each other's datagrams, so the
    // "every refused datagram was DROPPED" count picks up the other process's traffic.
    // `b` binds first with peer_port 0 (it only ever receives, and would learn its peer from
    // the inbound source address anyway); `a` then targets the port `b` actually got.
    tr::net::udp_transport_t b(0, "127.0.0.1", 0);
    b.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(b.ok(), "udp receiver bound");
    tr::net::udp_transport_t a(0, "127.0.0.1", b.local_port());
    a.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(a.ok(), "udp sender bound");
    b.set_receiver(b_rx);

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x33});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { a.send(std::span<const std::span<const std::byte>>(iov)); };

    const std::size_t n_allocs = count_allocs(send_wide);
    check(n_allocs >= 1, "the wide gather really does reach the overflow store");
    check(at_b.wait_for(1, 2s), "the unrefused baseline datagram arrived");

    const std::uint64_t shed = a.drop_stats().dropped_tx;
    std::size_t refused = 0;
    const std::size_t escaped = escape_sweep(n_allocs, send_wide, &refused);
    check(escaped == 0, "no allocation failure escapes udp send(iov)");
    check(refused >= 1, "the sweep refused at least one send");
    check(a.drop_stats().dropped_tx == shed + refused,
          "every refused datagram was DROPPED, and counted");

    const std::size_t want = 1 + (n_allocs - refused) + 1;
    send_wide();
    check(at_b.wait_for(want, 2s), "the node is LIVE: the next datagram arrives");
    check(at_b.n() == want && at_b.bytes().size() == kWideSpans, "and it is the whole gather");
}

// ---------------------------------------------------------------------------
// #873 family 1 — WHICH store the egress gather draws from
//
// Everything above proves the egress path SOFT-FAILS. It says nothing about where the
// bytes came from, and until #1287 the answer at all six sites was the process-wide
// `mem::heap_source()` — so a deployer who wired a bounded source at every seam the API
// offered still had these allocations escaping to the process heap, which is exactly the
// gap ADR-0079 exists to close. The cases below pin the answer to
// `transport_t::egress_source`, one per site: the base `send(iov)` gather
// (`%transport.hpp`), tcp's `prefixed_iov_t` on all three of its senders, udp's datagram
// gather, and ws's broadcast and directed-facade gathers.
//
// ABLATION-VERIFIED: put `mem::heap_source()` back at any one site and that site's case
// FAILS on both of its assertions — the wired allocation count does not drop, and the
// injected store stays at `used() == 0`. A guard that cannot redden on the known-bad
// wiring is not a guard, so this was run rather than reasoned about.
// ---------------------------------------------------------------------------

/**
 * @brief A caller-owned, HARD-BOUNDED egress store: a bump over a fixed slab whose upstream
 *        serves NOTHING, so the slab's size IS the cap on this link's egress allocation.
 *
 * This is ADR-0079's "bounded node is a property the deployer injects" in one object: a
 * `heap_source_t` upstream would spill past the slab and bound nothing.
 * @tparam N The slab size in bytes — `kRoomySlab` serves a wide gather, `1` cannot.
 */
template <std::size_t N>
struct bounded_egress_t {
    std::array<std::byte, N> slab{}; /**< @brief The whole budget. */
    tr::mem::bump_source_t store{std::span<std::byte>(slab),
                                 tr::mem::null_source()}; /**< @brief The injected seam. */
};

/** @brief Room for several `kWideSpans`-entry `::iovec` tables (~400 B each). */
constexpr std::size_t kRoomySlab = 4096;

using roomy_egress_t = bounded_egress_t<kRoomySlab>; /**< @brief Serves the wide gather. */
using tight_egress_t = bounded_egress_t<1>;          /**< @brief Serves nothing at all. */

/**
 * @brief The non-vacuous half of the guard: @p send_wide's gather block must move OFF the
 *        process heap the moment @p wire installs an injected store, and INTO that store.
 *
 * Two assertions, because either alone is weak. "One fewer process-heap allocation" alone
 * would also hold if the site had simply stopped allocating; "the store was used" alone
 * would also hold if the site drew from BOTH. Together they say the block came from there
 * and only from there — and both of them redden on the un-injected wiring.
 *
 * @param egress    The store to install (its bump cursor is reset first, so a case may run
 *                  this more than once).
 * @param wire      Installs the store on whichever object owns the send — the link itself,
 *                  or, for a directed peer facade, its OWNER (`owner_->egress_source()`).
 * @param send_wide Sends a gather wide enough to overflow the inline entry array.
 */
template <class Wire, class Send>
void check_gather_moves_to_injected_store(roomy_egress_t& egress, Wire&& wire, Send&& send_wide) {
    const std::size_t on_heap = count_allocs(send_wide);
    check(on_heap >= 1, "unwired, the wide gather does allocate from the process heap");
    wire(egress.store);
    egress.store.reset();
    const std::size_t wired = count_allocs(send_wide);
    check(wired + 1 == on_heap, "wired, ONE fewer process-heap allocation — the gather block");
    check(egress.store.used() > 0, "and the INJECTED store is where that block came from");
}

/** @brief The base `transport_t::send(iov)` gather — every non-overriding transport's. */
void test_default_send_iov_uses_injected_egress_source() {
    std::printf("transport_t::send(iov) default gather — draws from the injected store:\n");
    struct counting_link_t : tr::net::transport_t {
        // The base send(iov) is deliberately NOT overridden — it is the case under test.
        using tr::net::transport_t::send;
        std::size_t sends = 0;
        std::size_t bytes = 0;
        void send(std::span<const std::byte> f) override {
            ++sends;
            bytes = f.size();
        }
    };
    counting_link_t link;
    link.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    const std::vector<std::byte> storage(kWideSpans, std::byte{0x71});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { link.send(std::span<const std::span<const std::byte>>(iov)); };

    roomy_egress_t roomy;
    check_gather_moves_to_injected_store(
        roomy, [&](tr::mem::block_source_t& s) { link.set_egress_source(s); }, send_wide);
    const std::size_t sent = link.sends;
    check(sent >= 2 && link.bytes == kWideSpans, "the wired gathers still reached the wire whole");

    // The store's SIZE is the cap: one too small to serve the gather bounds this link, and
    // the answer is the drop the soft-fail cases above already pinned.
    tight_egress_t tight;
    link.set_egress_source(tight.store);
    check(count_allocs(send_wide) == 0, "a refused injected store draws NOTHING from the heap");
    check(link.sends == sent, "and the frame is DROPPED, never truncated onto the wire");
}

/** @brief tcp's one-peer `prefixed_iov_t` record (`transport_tcp.cpp`'s dial/listen link). */
void test_tcp_send_iov_uses_injected_egress_source() {
    std::printf("tcp send(iov) record — draws from the injected store:\n");
    sink_t at_listener;
    auto listener_rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    tr::net::tcp_transport_t listener(std::uint16_t{0});
    listener.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(listener.ok(), "listener bound");
    listener.set_receiver(listener_rx);
    tr::net::tcp_transport_t dialer("127.0.0.1", listener.local_port());
    dialer.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(dialer.ok(), "dialer started");
    dialer.start_receiving();
    check(tr::testing::wait_until_up(dialer), "dialer connected (#2857)");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x72});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { dialer.send(std::span<const std::span<const std::byte>>(iov)); };

    roomy_egress_t roomy;
    check_gather_moves_to_injected_store(
        roomy, [&](tr::mem::block_source_t& s) { dialer.set_egress_source(s); }, send_wide);
    check(at_listener.wait_for(2, 2s), "the wired records still arrived");

    tight_egress_t tight;
    dialer.set_egress_source(tight.store);
    const std::uint64_t shed = dialer.drop_stats().dropped_tx;
    check(count_allocs(send_wide) == 0, "a refused injected store draws NOTHING from the heap");
    check(dialer.drop_stats().dropped_tx == shed + 1, "and the record was DROPPED, and counted");

    // The stream keeps the order: a torn record ahead of the next one would misframe it.
    dialer.set_egress_source(tr::mem::heap_source());
    send_wide();
    check(at_listener.wait_for(3, 2s) && at_listener.n() == 3 &&
              at_listener.bytes().size() == kWideSpans,
          "the next record arrives whole: nothing was truncated onto the stream");
}

/** @brief tcp's multi-peer broadcast record, and its directed facade's `owner_->` spelling. */
void test_tcp_server_iov_uses_injected_egress_source() {
    std::printf("tcp server broadcast + directed facade — draw from the injected store:\n");
    sink_t at_peer;
    auto peer_rx = [&](std::span<const std::byte> f) { at_peer.push(f); };
    tr::net::tcp_server_transport_t server(0, {.peer_named = true});
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "peer-named tcp server bound");
    tr::net::tcp_transport_t peer("127.0.0.1", server.local_port());
    peer.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(peer.ok(), "peer connected");
    peer.set_receiver(peer_rx);
    peer.start_receiving();
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x73});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto wire = [&](tr::mem::block_source_t& s) { server.set_egress_source(s); };

    // The BROADCAST override.
    roomy_egress_t roomy;
    const auto send_wide = [&] { server.send(std::span<const std::span<const std::byte>>(iov)); };
    check_gather_moves_to_injected_store(roomy, wire, send_wide);
    check(at_peer.wait_for(2, 2s), "the wired broadcasts still arrived");

    // The DIRECTED facade: it has no store of its own by design — it draws from its OWNER's,
    // so the one injection above bounds both senders on this link.
    check(server.bus() != nullptr, "peer-named server exposes the bus facet");
    std::string name;
    server.bus()->enumerate_peers([&](std::string_view n) { name = std::string(n); });
    check(!name.empty(), "the open peer enumerated");
    tr::net::transport_t* const link = server.bus()->peer_link(name);
    check(link != nullptr, "peer_link resolved it");
    if (link == nullptr) return;
    const auto send_directed = [&] {
        link->send(std::span<const std::span<const std::byte>>(iov));
    };
    roomy.store.reset();
    const std::size_t directed = count_allocs(send_directed);
    check(directed == 0, "the directed record came from the OWNER's injected store");
    check(roomy.store.used() > 0, "which is where its bytes are");
    check(at_peer.wait_for(3, 2s), "and the directed record arrived");
}

/** @brief udp's datagram gather (`transport_udp.cpp`). */
void test_udp_send_iov_uses_injected_egress_source() {
    std::printf("udp send(iov) gather — draws from the injected store:\n");
    sink_t at_b;
    auto b_rx = [&](std::span<const std::byte> f) { at_b.push(f); };
    tr::net::udp_transport_t b(0, "127.0.0.1", 0);
    b.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(b.ok(), "udp receiver bound");
    tr::net::udp_transport_t a(0, "127.0.0.1", b.local_port());
    a.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(a.ok(), "udp sender bound");
    b.set_receiver(b_rx);

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x74});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto send_wide = [&] { a.send(std::span<const std::span<const std::byte>>(iov)); };

    roomy_egress_t roomy;
    check_gather_moves_to_injected_store(
        roomy, [&](tr::mem::block_source_t& s) { a.set_egress_source(s); }, send_wide);
    check(at_b.wait_for(2, 2s), "the wired datagrams still arrived");

    tight_egress_t tight;
    a.set_egress_source(tight.store);
    const std::uint64_t shed = a.drop_stats().dropped_tx;
    check(count_allocs(send_wide) == 0, "a refused injected store draws NOTHING from the heap");
    check(a.drop_stats().dropped_tx == shed + 1, "and the datagram was DROPPED, and counted");
}

/** @brief ws's broadcast gather, and its directed facade's `owner_->` spelling. */
void test_ws_server_iov_uses_injected_egress_source() {
    std::printf("ws server broadcast + directed facade — draw from the injected store:\n");
    tr::net::ws_server_transport_t server(0, {.peer_named = true});
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "peer-named ws server bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");
    check(settle(cfd, [&](std::span<const std::byte> b) { server.send(b); }),
          "the peer's egress is idle");

    const std::vector<std::byte> storage(kWideSpans, std::byte{0x75});
    const auto iov = wide_gather(storage, kWideSpans);
    const auto drain = [&] {
        return read_until(
            cfd, [](const std::vector<std::byte>& v) { return v.size() >= kWideFrameBytes; }, 2s);
    };

    roomy_egress_t roomy;
    const auto send_wide = [&] { server.send(std::span<const std::span<const std::byte>>(iov)); };
    check_gather_moves_to_injected_store(
        roomy, [&](tr::mem::block_source_t& s) { server.set_egress_source(s); }, send_wide);
    check(drain().size() >= kWideFrameBytes, "the wired broadcast still arrived");

    // The directed facade draws from its OWNER's store — the same one injection.
    tr::net::transport_t* peer = nullptr;
    for (int i = 0; i < 200 && peer == nullptr; ++i) {
        peer = server.peer_link(tr::testing::session_in_slot(server, 0));
        if (peer == nullptr) std::this_thread::sleep_for(10ms);
    }
    check(peer != nullptr, "the peer resolved by name");
    if (peer == nullptr) {
        ::close(cfd);
        return;
    }
    (void)drain();  // clear the second wired broadcast off the socket
    roomy.store.reset();
    const auto send_directed = [&] {
        peer->send(std::span<const std::span<const std::byte>>(iov));
    };
    check(count_allocs(send_directed) == 0, "the directed gather came from the OWNER's store");
    check(roomy.store.used() > 0, "which is where its bytes are");
    check(drain().size() >= kWideFrameBytes, "and the directed frame arrived");

    // A store too small to serve it bounds BOTH senders on this link.
    tight_egress_t tight;
    server.set_egress_source(tight.store);
    const std::uint64_t shed = server.drop_stats().dropped_tx;
    check(count_allocs(send_wide) == 0, "a refused injected store draws NOTHING from the heap");
    send_directed();
    check(server.drop_stats().dropped_tx == shed + 2, "and both refused frames were DROPPED");

    // The next frame, from a store that serves it, is the first whole one on the wire: a
    // refused frame truncated onto it would sit ahead and misframe it.
    server.set_egress_source(tr::mem::heap_source());
    send_directed();
    check(whole_wide_frames(cfd, 1), "and neither was truncated onto the wire");
    ::close(cfd);
}

/** @brief Room for a server's frames, rings and several wide gathers, never reused (a bump). */
using server_io_t = bounded_egress_t<65536>;

/**
 * @brief #3359: a stream server built DIRECTLY draws its send's gather temporary from the
 *        `memory.io` it was given, with no `set_egress_source` call: the base is wired in the
 *        server's constructor, as its frames and rings are.
 *
 * Two assertions, as in @ref check_gather_moves_to_injected_store but in the other order,
 * because the constructor's wiring is what is under test and a setter would replace it: the
 * base's store IS @p io, and re-pointing the base at the process heap afterwards adds exactly
 * one heap allocation per wide send, the gather block that @p io served before.
 */
template <class Server, class Send>
void check_ctor_wires_gather(Server& server, server_io_t& io, Send&& send_wide) {
    check(&server.egress_source() == &io.store, "the base's egress store is memory.io");
    const std::size_t before = io.store.used();
    const std::size_t direct = count_allocs(send_wide);
    check(io.store.used() > before, "and a wide send drew from it");
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777), the control
    const std::size_t on_heap = count_allocs(send_wide);
    check(direct + 1 == on_heap, "the gather block was memory.io's, not the process heap's");
}

/** @brief #3359, the TCP server built directly. */
void test_tcp_server_ctor_wires_egress_to_io() {
    std::printf("tcp server built directly — its gather draws from memory.io (#3359):\n");
    sink_t at_peer;
    auto peer_rx = [&](std::span<const std::byte> f) { at_peer.push(f); };
    server_io_t io;
    tr::net::tcp_server_transport_t server(0, {.memory = {.io = &io.store}});
    check(server.ok(), "tcp server bound");
    tr::net::tcp_transport_t peer("127.0.0.1", server.local_port());
    check(peer.ok(), "peer connected");
    peer.set_receiver(peer_rx);
    peer.start_receiving();
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");
    const std::vector<std::byte> storage(kWideSpans, std::byte{0x76});
    const auto iov = wide_gather(storage, kWideSpans);
    check_ctor_wires_gather(server, io,
                            [&] { server.send(std::span<const std::span<const std::byte>>(iov)); });
    check(at_peer.wait_for(2, 2s), "both wide frames arrived");
}

/** @brief #3359, the WS server built directly. */
void test_ws_server_ctor_wires_egress_to_io() {
    std::printf("ws server built directly — its gather draws from memory.io (#3359):\n");
    server_io_t io;
    tr::net::ws_server_transport_t server(0, {.memory = {.io = &io.store}});
    check(server.ok(), "ws server bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");
    check(wait_for_peers(server, 1, 2s), "the server registered the peer as open");
    check(settle(cfd, [&](std::span<const std::byte> b) { server.send(b); }),
          "the peer's egress is idle");
    const std::vector<std::byte> storage(kWideSpans, std::byte{0x77});
    const auto iov = wide_gather(storage, kWideSpans);
    check_ctor_wires_gather(server, io,
                            [&] { server.send(std::span<const std::span<const std::byte>>(iov)); });
    check(whole_wide_frames(cfd, 2), "both wide frames arrived whole");
    ::close(cfd);
}

/**
 * @brief #873: the WS CLIENT's masked-frame buffer draws from the store handed to its
 *        CONSTRUCTOR — the one egress buffer `set_egress_source` provably cannot reach.
 *
 * The client's masked frame is drawn from the egress store per send (#2267; before it, a
 * `tx_buf_` member bound its source at construction, #873). The store is a constructor
 * argument, applied before anything can send, and this case says the frame comes from it.
 *
 * Placed with the injected-store family rather than beside
 * `test_ws_client_send_drops_then_recovers` because it needs `bounded_egress_t`, declared above.
 */
void test_ws_client_frame_uses_injected_egress_source() {
    std::printf("ws client masked frame — drawn from the CONSTRUCTOR's store (#873, #2267):\n");
    sink_t at_server;
    auto srv_rx = [&](std::span<const std::byte> f) { at_server.push(f); };
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    check(server.ok(), "server bound");
    server.set_receiver(srv_rx);

    const std::vector<std::byte> payload(64, std::byte{0x5A});

    // The BASELINE, and the non-vacuous half: a client on the raw heap draws exactly one block
    // for its cold send. If this ever reads 0 the arm below proves nothing.
    {
        tr::net::ws_client_transport_t bare("127.0.0.1", server.local_port(), kRawWs);
        bare.start_receiving();
        check(bare.ok() && tr::testing::wait_until_up(bare), "raw-heap ws client handshaken");
        check(count_allocs([&] { bare.send(payload); }) == 1,
              "on the raw heap, a cold send draws ONE block from the process heap");
        check(at_server.wait_for(1, 2s), "and that baseline frame arrived");
    }

    // The wired arm: same cold send, but the store came in through the constructor.
    roomy_egress_t roomy;
    {
        tr::net::ws_client_transport_t wired("127.0.0.1", server.local_port(),
                                             {.memory = {.io = &roomy.store}});
        wired.start_receiving();
        check(wired.ok() && tr::testing::wait_until_up(wired),
              "store-injected ws client handshaken");
        check(count_allocs([&] { wired.send(payload); }) == 0,
              "wired, the cold send draws NOTHING from the process heap");
        check(roomy.store.used() > 0, "and the INJECTED store is where the frame came from");
        check(at_server.wait_for(2, 2s), "the wired frame still reaches the peer");
        check(at_server.bytes() == payload, "with its bytes intact");
    }

    // A store that serves nothing bounds this link: the Upgrade request is its first frame, so
    // the dial is refused, and a send is DROPPED and counted, never truncated and never
    // escalated to the process heap.
    {
        tight_egress_t tight;
        tr::net::ws_client_transport_t bounded("127.0.0.1", server.local_port(),
                                               {.memory = {.io = &tight.store}});
        check(!bounded.ok(), "a store that cannot hold the Upgrade request refuses the dial");
        bounded.start_receiving();
        const std::uint64_t shed = bounded.drop_stats().dropped_tx;
        check(count_allocs([&] { bounded.send(payload); }) == 0,
              "a refused injected store draws NOTHING from the heap");
        check(bounded.drop_stats().dropped_tx == shed + 1, "and the refused frame was DROPPED");
    }
}

// ---------------------------------------------------------------------------
// CAN (A1 — the allocation is DELETED, not made failable)
// ---------------------------------------------------------------------------

/**
 * @brief A `can_link_t` that records into FIXED storage — it never allocates, so an
 *        allocation count taken around a send reflects the transport and nothing else.
 */
class fixed_link_t final : public tr::net::can_link_t {
   public:
    void write_raw(const tr::net::can_frame_data_t& f) override {
        const std::lock_guard lock(m_);
        if (n_ < frames_.size()) frames_[n_++] = f;
    }
    void on_receive(rx_fn_t rx) override { rx_ = std::move(rx); }
    /** @brief No receive machinery to spawn — this link is written to, never read (#1186). */
    void start() override {}

    /** @brief Forget every recorded frame (drops the join hello before a measurement). */
    void reset() {
        const std::lock_guard lock(m_);
        n_ = 0;
    }
    [[nodiscard]] std::size_t count() const {
        const std::lock_guard lock(m_);
        return n_;
    }
    /** @brief The concatenated data bytes of every recorded frame, in order. */
    [[nodiscard]] std::vector<std::byte> stream() const {
        const std::lock_guard lock(m_);
        std::vector<std::byte> out;
        for (std::size_t f = 0; f < n_; ++f)
            for (std::size_t i = 0; i < frames_[f].len; ++i) out.push_back(frames_[f].data[i]);
        return out;
    }

   private:
    mutable std::mutex m_;
    std::array<tr::net::can_frame_data_t, 64> frames_{};
    std::size_t n_ = 0;
    rx_fn_t rx_;
};

/** @brief A `can_link_t` that just records what was written. */
class recording_link_t final : public tr::net::can_link_t {
   public:
    void write_raw(const tr::net::can_frame_data_t& f) override {
        const std::lock_guard lock(m_);
        frames_.push_back(f);
    }
    void on_receive(rx_fn_t rx) override { rx_ = std::move(rx); }
    /** @brief No receive machinery to spawn — this link is written to, never read (#1186). */
    void start() override {}

    [[nodiscard]] std::size_t count() const {
        const std::lock_guard lock(m_);
        return frames_.size();
    }
    /** @brief A copy of every recorded frame, in order (to replay into a receiver). */
    [[nodiscard]] std::vector<tr::net::can_frame_data_t> frames() const {
        const std::lock_guard lock(m_);
        return frames_;
    }
    /** @brief The concatenated data bytes of every recorded frame, in order. */
    [[nodiscard]] std::vector<std::byte> stream() const {
        const std::lock_guard lock(m_);
        std::vector<std::byte> out;
        for (const tr::net::can_frame_data_t& f : frames_)
            for (std::size_t i = 0; i < f.len; ++i) out.push_back(f.data[i]);
        return out;
    }

   private:
    mutable std::mutex m_;
    std::vector<tr::net::can_frame_data_t> frames_;
    rx_fn_t rx_;
};

/**
 * @brief A1: the advertise header encoder is on the STACK — under a refusing allocator it
 *        neither throws nor allocates, and it still produces the exact same 18 bytes.
 *
 * `emit_advertise` is unconditional in `send_impl`, so this used to be a `std::vector` on
 * EVERY CAN send. It is deleted, not guarded: there is no drop leg left to test.
 */
void test_can_advertise_header_is_allocation_free() {
    std::printf("can encode_advertise_header — allocation-free, byte-identical (A1):\n");
    can::advertise_t adv;
    adv.can_id = 0x1234;
    adv.group = true;
    adv.group_total_len = 4096;
    adv.slice_count = 7;
    adv.target = 42;
    adv.path = "node/sensor/temperature";

    const std::vector<std::byte> whole = advertise_vec(adv);  // unarmed reference
    check(whole.size() == can::kAdvertiseHeaderSize + adv.path.size(), "reference frame encoded");

    std::array<std::byte, can::kAdvertiseHeaderSize> header{};
    bool ok = false;
    std::size_t allocs = 0;
    const bool escaped = escapes_at(1, [&] {
        ok = can::encode_advertise_header(header, adv, adv.path);
        allocs = t_allocs;
    });
    check(!escaped, "encode_advertise_header with the first allocation refused does not throw");
    check(allocs == 0, "encode_advertise_header performs ZERO heap allocations");
    check(ok && std::memcmp(header.data(), whole.data(), header.size()) == 0,
          "and the 18 header bytes are identical to the contiguous encoder's");
}

/** @brief The documented `kAdvertiseMaxPathLen` bound is now ENFORCED, not just written down:
 *         an over-long path encodes nothing and emits nothing (it used to truncate silently). */
void test_can_over_long_path_refused() {
    std::printf("can advertise — an over-long path is refused, not silently truncated:\n");
    can::advertise_t adv;
    adv.can_id = 0x7;
    const std::string long_path(can::kAdvertiseMaxPathLen + 1, 'x');  // adv.path views it
    adv.path = long_path;
    std::array<std::byte, can::kAdvertiseHeaderSize> header{};
    check(!can::encode_advertise_header(header, adv, adv.path),
          "encode_advertise_header refuses it");

    auto link = tr::mem::make_poly<recording_link_t>(tr::mem::net_source());
    recording_link_t* raw = link.get();
    tr::net::transport_can_config_t cfg;
    cfg.node = 3;
    cfg.path = adv.path;  // the hello at join carries it
    const tr::net::can_transport_t can_tx(std::move(link), cfg);
    check(raw->count() == 0, "the join hello emits NOTHING rather than an undecodable frame");
}

/** @brief The advertise a real CAN send emits is the stack header followed by the path,
 *         proving the two-source stack walk did not change the wire. */
void test_can_emit_advertise_wire_identical() {
    std::printf("can emit_advertise — the sliced stack walk matches header + path:\n");
    auto link = tr::mem::make_poly<recording_link_t>(tr::mem::net_source());
    recording_link_t* raw = link.get();
    tr::net::transport_can_config_t cfg;
    cfg.node = 5;
    cfg.path = "node5/telemetry";
    const tr::net::can_transport_t can_tx(std::move(link), cfg);

    can::advertise_t hello;
    hello.can_id = can::encode_can_id({cfg.version, cfg.node, 0});
    hello.group = false;
    hello.group_total_len = 0;
    hello.slice_count = 0;
    hello.path = cfg.path;
    const std::vector<std::byte> expect = advertise_vec(hello);
    check(raw->stream() == expect, "the emitted hello byte stream equals header + path");
}

/**
 * @brief A1 and #2661, at the TRANSPORT: a real `can_transport_t::send` costs ZERO allocations,
 *        and still lands on the wire whole.
 *
 * Only this drives the site `send_impl` actually reaches. The budget is zero: the advertise is
 * walked from the stack and `cfg_.path` in place (#848), and the data slices are carved straight
 * out of the caller's span (#2661). Before #2661 a send copied its payload with
 * `view::over_bytes`, a draw from the process value pool, not from any store the deployer
 * injects (ADR-0079 §Decision 4). On a slab-pool build the census trims the host pools first, so
 * such a draw takes a fresh slab and shows up as an `operator new` and as a value-pool balance that
 * moved. The path is past the SSO bound on purpose, so an `adv.path = cfg_.path` copy would show
 * too.
 */
void test_can_send_allocates_nothing() {
    std::printf("can send — no allocation, no process-pool draw (A1, #2661):\n");
    tr::net::transport_can_config_t cfg;
    cfg.node = 9;
    cfg.path = "node9/sensor/temperature";  // 24 chars: past SSO, so a copy WOULD allocate
    auto link = tr::mem::make_poly<fixed_link_t>(tr::mem::net_source());
    fixed_link_t* raw = link.get();
    tr::net::can_transport_t can_tx(std::move(link), cfg);

    const std::vector<std::byte> payload(24, std::byte{0xA5});  // 3 CLASSIC windows

    // #1110/#932 — the framing itself allocates NOTHING, asserted directly. The payload here is
    // deliberately large, because the growth this replaced scaled with the payload — 4096 bytes
    // is 512 CLASSIC windows. Walking ALL 512 (not just counting them) is what proves the
    // derivation kept no hidden table.
    const std::vector<std::byte> wide_payload(4096, std::byte{0x5A});
    const auto wide_owned = tr::view::over_bytes(wide_payload);
    check(wide_owned.has_value(), "the wide payload block was taken (outside the count)");
    std::size_t wide_count = 0;
    std::size_t wide_bytes = 0;
    const std::size_t split_allocs = count_allocs([&] {
        wide_count = tr::net::can::can_frame_count(*wide_owned, cfg.mode);
        for (std::size_t i = 0; i < wide_count; ++i)
            wide_bytes += tr::net::can::can_frame_at(*wide_owned, cfg.mode, i).length;
    });
    check(split_allocs == 0, "the CAN framing allocates NOTHING, at any frame count");
    check(wide_count == 512, "  ...and still derives all 512 CLASSIC windows");
    check(wide_bytes == wide_payload.size(), "  ...which tile the payload exactly, no gaps");
    check(tr::net::can::can_frame_at(*wide_owned, cfg.mode, 511).length == 8 &&
              tr::net::can::can_frame_at(*wide_owned, cfg.mode, 0).length == 8,
          "  ...whose first and last windows are the right size");

    raw->reset();  // forget the join hello — measure one send
    // Only a slab-pool build has host pools to trim (host_root() aborts on a heap-rooted one,
    // the NARROW preset); there every block is an operator new, counted without a trim.
    if constexpr (tr::mem::kSlabPool) tr::mem::host_root().trim();
    const std::size_t values_before = tr::mem::value_source().stats().in_use;
    const std::size_t actual = count_allocs([&] { can_tx.send(payload); });
    check(actual == 0, "a CAN send allocates NOTHING — payload, framing and advertise alike");
    check(tr::mem::value_source().stats().in_use == values_before,
          "  ...and draws nothing from the process value pool (#2661)");

    // ...and the advertise is still whole on the wire, walked out of two sources.
    const std::vector<std::byte> stream = raw->stream();
    const auto decoded = can::decode_advertise(stream);
    check(decoded.has_value(), "the emitted advertise decodes off the sliced control stream");
    if (decoded) {
        check(decoded->second == can::kAdvertiseHeaderSize + cfg.path.size(),
              "it is exactly header + path bytes long");
        check(decoded->first.path == cfg.path, "it carries this node's path, walked in place");
        check(decoded->first.slice_count == 3 && decoded->first.group_total_len == payload.size(),
              "and the group manifest the peer trims by");
    }
}

/**
 * @brief #2661: a CAN send on a link whose every store refuses still sends the whole group, and
 *        counts nothing.
 *
 * The send path has no draw left to refuse. The link's injected egress store serves nothing,
 * and the allocator refuses the first allocation the send makes: before #2661 that was the
 * payload copy, so the send was shed and `dropped_tx` moved. Now every frame reaches the wire,
 * byte for byte, and no drop is counted.
 */
void test_can_send_under_refusing_stores() {
    std::printf("can send — refusing stores shed nothing, there is no draw (#2661):\n");
    tr::net::transport_can_config_t cfg;
    cfg.node = 10;
    cfg.path = "node10/x";
    auto link = tr::mem::make_poly<fixed_link_t>(tr::mem::net_source());
    fixed_link_t* raw = link.get();
    tr::net::can_transport_t can_tx(std::move(link), cfg);
    tight_egress_t tight;
    can_tx.set_egress_source(tight.store);

    std::vector<std::byte> payload(20);  // 3 CLASSIC windows, the last one 4 bytes
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = std::byte(i + 1);

    raw->reset();
    // Only a slab-pool build has host pools to trim (host_root() aborts on a heap-rooted one,
    // the NARROW preset); there every block is an operator new, counted without a trim.
    if constexpr (tr::mem::kSlabPool) tr::mem::host_root().trim();
    const std::uint64_t dropped_before = can_tx.drop_stats().dropped_tx;
    const bool escaped = escapes_at(1, [&] { can_tx.send(payload); });
    check(!escaped, "a refused first allocation never escapes the send");
    check(can_tx.drop_stats().dropped_tx == dropped_before, "  ...and no drop is counted");
    check(tight.store.used() == 0, "  ...and the injected egress store is never drawn");

    // Advertise (header + "node10/x" = 26 bytes, 4 classic windows) then the 3 data slices.
    const std::vector<std::byte> stream = raw->stream();
    const std::size_t advertise = can::kAdvertiseHeaderSize + cfg.path.size();
    check(raw->count() == 4 + 3, "the advertise and all three data slices reached the wire");
    check(stream.size() == advertise + payload.size() &&
              std::equal(payload.begin(), payload.end(), stream.begin() + advertise),
          "  ...and the slices carry the payload byte for byte");
}

/** @brief The bytes `0x01, 0x02, ...` (wrapping), so a misplaced window shows. */
std::vector<std::byte> numbered(std::size_t n) {
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = std::byte(static_cast<std::uint8_t>(i + 1));
    return out;
}

/** @brief @p payload cut into consecutive spans of the given @p widths (the last takes the rest).
 */
std::vector<std::span<const std::byte>> cut_at(std::span<const std::byte> payload,
                                               std::span<const std::size_t> widths) {
    std::vector<std::span<const std::byte>> out;
    std::size_t off = 0;
    for (const std::size_t w : widths) {
        out.push_back(payload.subspan(off, w));
        off += w;
    }
    out.push_back(payload.subspan(off));
    return out;
}

/**
 * @brief #2679: a CAN gather send emits, window for window, the contiguous cut that
 *        `can_frame_at` defines, whatever the span joins are.
 *
 * `can_frame_at` is the oracle (ADR-0089 Q3): the transport no longer calls it, so the tests
 * hold the cursor to it. Each cut puts the joins somewhere else: none, on every slice edge,
 * mid-slice (with an empty span among them), and one byte per span, so a slice draws from up to
 * a whole window's worth of spans. Both modes run; in FD a window is DLC-padded with zeros.
 */
void test_can_gather_send_matches_the_oracle() {
    std::printf("can send(iov) — the wire is the can_frame_at cut at any span joins (#2679):\n");
    for (const can::can_frame_mode_t mode :
         {can::can_frame_mode_t::CLASSIC, can::can_frame_mode_t::FD}) {
        const std::size_t step = can::can_max_data(mode);
        const std::vector<std::byte> payload = numbered(5 * step + 3);  // 6 windows, short tail
        const auto owned = tr::view::over_bytes(payload);
        check(owned.has_value(), "the oracle's view was taken");
        if (!owned) return;
        const std::size_t windows = can::can_frame_count(*owned, mode);

        const std::size_t edges[] = {step, 2 * step, step};
        const std::size_t mid[] = {3, step - 1, 0, step + 5, 1};
        const std::vector<std::size_t> bytewise(payload.size() - 1, 1);
        const std::span<const std::size_t> cuts[] = {{},
                                                     std::span<const std::size_t>(edges),
                                                     std::span<const std::size_t>(mid),
                                                     std::span<const std::size_t>(bytewise)};
        const char* const names[] = {"one span", "joins on slice edges", "joins mid-slice",
                                     "one byte per span"};
        for (std::size_t c = 0; c < std::size(cuts); ++c) {
            auto link = tr::mem::make_poly<recording_link_t>(tr::mem::net_source());
            recording_link_t* raw = link.get();
            tr::net::transport_can_config_t cfg;
            cfg.node = 11;
            cfg.path = "node11";
            cfg.mode = mode;
            tr::net::can_transport_t can_tx(std::move(link), cfg);
            const std::size_t hello = raw->count();
            const auto iov = cut_at(payload, cuts[c]);
            static_cast<tr::net::transport_t&>(can_tx).send(
                std::span<const std::span<const std::byte>>(iov));  // as the router calls it

            const std::vector<tr::net::can_frame_data_t> wire = raw->frames();
            std::vector<std::byte> control;
            std::vector<tr::net::can_frame_data_t> data;
            for (std::size_t f = hello; f < wire.size(); ++f) {
                const auto fields = can::decode_can_id(wire[f].id);
                if (fields && fields->endpoint == tr::net::kCanControlEndpoint) {
                    control.insert(control.end(), wire[f].data.begin(),
                                   wire[f].data.begin() + wire[f].len);
                } else {
                    data.push_back(wire[f]);
                }
            }
            bool same = data.size() == windows;
            for (std::size_t i = 0; same && i < windows; ++i) {
                const tr::view::view_t w = can::can_frame_at(*owned, mode, i);
                const std::size_t on_wire = mode == can::can_frame_mode_t::FD
                                                ? can::can_fd_dlc_round_up(w.length)
                                                : w.length;
                same = data[i].len == on_wire &&
                       std::memcmp(data[i].data.data(), w.bytes().data(), w.length) == 0 &&
                       std::all_of(data[i].data.begin() + w.length, data[i].data.begin() + on_wire,
                                   [](std::byte b) { return b == std::byte{0}; });
            }
            const auto adv = can::decode_advertise(control);
            const bool manifest = adv && adv->first.group_total_len == payload.size() &&
                                  adv->first.slice_count == windows;
            char label[128];
            std::snprintf(label, sizeof(label), "  %s, %s: every window equals the oracle's",
                          mode == can::can_frame_mode_t::FD ? "FD" : "CLASSIC", names[c]);
            check(same && manifest, label);
            check(can_tx.drop_stats().dropped_tx == 0, "    ...and nothing is dropped");
        }
    }
}

/**
 * @brief #2679: the CAN gather and retained sends draw NOTHING, like the span send.
 *
 * Before #2679 CAN overrode only the span send, so a routed frame (the router's `send(iov)`, or
 * a remote delivery's retained send, which lowers to it) took the base gather: one block from
 * the link's egress store and one whole-payload copy, and #2661's span send behind it. Here the
 * egress store refuses everything, so that gather would DROP the frame; the native gather never
 * asks it. The retained form's stack iov table holds this frame (three head spans, one link), so
 * it draws nothing either.
 */
void test_can_gather_send_allocates_nothing() {
    std::printf("can send(iov) / retained — no allocation, no egress draw (#2679):\n");
    tr::net::transport_can_config_t cfg;
    cfg.node = 12;
    cfg.path = "node12/sensor/temperature";  // past SSO, so a path copy WOULD allocate
    auto link = tr::mem::make_poly<fixed_link_t>(tr::mem::net_source());
    fixed_link_t* raw = link.get();
    tr::net::can_transport_t can_tx(std::move(link), cfg);
    tight_egress_t tight;
    can_tx.set_egress_source(tight.store);
    tr::net::transport_t& as_link = can_tx;  // the router's view: every form reachable

    const std::vector<std::byte> payload = numbered(24);  // 3 CLASSIC windows
    const std::size_t widths[] = {5, 0, 11};              // joins mid-slice, one empty span
    const auto iov = cut_at(payload, widths);

    tr::view::rope_t r;
    r.append(tr::view::view_t::over(tr::view::heap_alloc(payload.size() - 7)));
    std::memcpy(const_cast<std::byte*>(r.links()[0].bytes().data()), payload.data() + 7,
                payload.size() - 7);
    const tr::graph::value_ref_t value = tr::graph::value_ref_t::composed(std::move(r));
    const std::span<const std::byte> head[3] = {std::span<const std::byte>(payload).first(4),
                                                std::span<const std::byte>{},
                                                std::span<const std::byte>(payload).subspan(4, 3)};

    const std::size_t advertise_frames =
        (can::kAdvertiseHeaderSize + cfg.path.size() + 7) / 8;  // classic control windows
    const auto census = [&](const char* form, auto&& send) {
        raw->reset();
        if constexpr (tr::mem::kSlabPool) tr::mem::host_root().trim();
        const std::size_t values_before = tr::mem::value_source().stats().in_use;
        const std::size_t allocs = count_allocs(send);
        char label[128];
        std::snprintf(label, sizeof(label), "a CAN %s send allocates NOTHING", form);
        check(allocs == 0, label);
        check(tr::mem::value_source().stats().in_use == values_before,
              "  ...draws nothing from the process value pool");
        check(tight.store.used() == 0, "  ...never asks the (refusing) egress store");
        check(can_tx.drop_stats().dropped_tx == 0, "  ...and drops nothing");
        const std::vector<std::byte> stream = raw->stream();
        const std::size_t adv_bytes = can::kAdvertiseHeaderSize + cfg.path.size();
        check(raw->count() == advertise_frames + 3 && stream.size() == adv_bytes + payload.size() &&
                  std::equal(payload.begin(), payload.end(), stream.begin() + adv_bytes),
              "  ...and the three slices carry the payload byte for byte");
    };
    census("send(iov)", [&] { as_link.send(std::span<const std::span<const std::byte>>(iov)); });
    census("retained", [&] {
        as_link.send(std::span<const std::span<const std::byte>>(head), *value,
                     tr::graph::delivery_lane_t{});
    });
}

/** @brief A block source over the raw heap that counts what it serves (a loopback's source). */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : block_source_t("counting") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        served_.fetch_add(1, std::memory_order_relaxed);
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }
    /** @brief How many blocks this source has served. */
    [[nodiscard]] std::size_t served() const noexcept {
        return served_.load(std::memory_order_relaxed);
    }

   private:
    std::atomic<std::size_t> served_{0};
};

/**
 * @brief #2679: a loopback `send(iov)` gathers ONCE, into the receiver's block.
 *
 * Before #2679 loopback overrode only the span send, so a gathered frame took the base gather
 * (a block from the sender's egress store, one copy) and was then copied again into a block from
 * the receiver's source. The egress store here refuses everything, so that path would drop the
 * frame. Now the frame costs one block from the receiver's source and nothing else.
 */
void test_loopback_gather_send_takes_one_block() {
    std::printf("loopback send(iov) — one block, the receiver's (#2679):\n");
    counting_source_t src;
    tr::net::loopback_channel_t ch(src);
    tight_egress_t tight;
    ch.a().set_egress_source(tight.store);
    sink_t at_b;
    auto push = [&](std::span<const std::byte> f) { at_b.push(f); };
    ch.b().set_receiver(push);

    const std::vector<std::byte> payload = numbered(300);
    const std::size_t widths[] = {1, 0, 64, 100};
    const auto iov = cut_at(payload, widths);
    const std::size_t before = src.served();
    const std::size_t allocs = count_allocs([&] {
        static_cast<tr::net::transport_t&>(ch.a()).send(
            std::span<const std::span<const std::byte>>(iov));
    });
    check(at_b.wait_for(1, 2000ms), "the gathered frame was delivered");
    check(src.served() - before == 1, "it took exactly ONE block, from the receiver's source");
    // That block is the raw heap's, so it is the ONE operator new the send makes.
    check(tight.store.used() == 0 && allocs == 1,
          "  ...and nothing else: no egress-store gather, one operator new in all");
    check(at_b.bytes() == payload, "  ...and it arrived whole, byte for byte");
    check(ch.a().drop_stats().dropped_tx == 0, "  ...with no drop counted");
    ch.shutdown();
}

// ---------------------------------------------------------------------------
// #1951 — the answer to a retired type, on the same injector
//
// An outer frame of a retired type code — an older peer's ADVERTISE / COMPACT / HANDLE_NACK
// (0x11-0x13) — is counted in `retired_rx` and answered with one bare
// `ERROR{tr::schema::type_mismatch}` (RFC-0032 §6.1). Any other non-FWD outer frame is dropped,
// as before. The answer is peer-provoked and runs on the transport receive threads, so the answer
// is built on the stack; this case drives the ROUTER's own door (`on_frame`) and holds it to zero
// allocations.
// ---------------------------------------------------------------------------

/**
 * @brief A link that records into a FIXED buffer, so the RECORDING never allocates.
 *
 * A `std::vector`-backed recorder would add its own growth to every count below and make the
 * budgets unreadable. It overrides BOTH send forms: the base `transport_t::send(iov)` gather
 * allocates a concatenation buffer, which would likewise show up as the router's allocation.
 */
class silent_link_t final : public tr::net::transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        if (refuse_) return;  // the link's source refused the frame: nothing goes out
        n_ = 0;
        append(frame);
        ++spans_;
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        if (refuse_) return;  // as the contiguous form
        n_ = 0;
        for (const std::span<const std::byte> s : iov) append(s);
        ++gathers_;
    }
    /** @brief The bytes of the last send (truncated at the buffer bound). */
    [[nodiscard]] std::span<const std::byte> last() const { return {buf_.data(), n_}; }
    /** @brief Sends taken through the contiguous overload. */
    [[nodiscard]] std::size_t spans() const noexcept { return spans_; }
    /** @brief Sends taken through the scatter-gather overload. */
    [[nodiscard]] std::size_t gathers() const noexcept { return gathers_; }
    /** @brief Sends taken through either overload. */
    [[nodiscard]] std::size_t sends() const noexcept { return spans_ + gathers_; }
    /** @brief Forget everything recorded so far. */
    void reset() noexcept {
        n_ = 0;
        spans_ = 0;
        gathers_ = 0;
    }
    /** @brief Refuse every send from now on, as an exhausted link source would. */
    void refuse(bool on) noexcept { refuse_ = on; }

   private:
    /** @brief Copy @p s into the fixed buffer, clamped — never grows, never allocates. */
    void append(std::span<const std::byte> s) {
        const std::size_t k = s.size() < buf_.size() - n_ ? s.size() : buf_.size() - n_;
        std::memcpy(buf_.data() + n_, s.data(), k);
        n_ += k;
    }
    std::array<std::byte, 4096> buf_{}; /**< @brief Fixed capacity: no growth, no allocation. */
    std::size_t n_ = 0;                 /**< @brief Bytes of the last send. */
    std::size_t spans_ = 0;             /**< @brief Contiguous-send count. */
    std::size_t gathers_ = 0;           /**< @brief Gather-send count. */
    bool refuse_ = false;               /**< @brief Drop every contiguous send. */
};

/**
 * @brief The retired-type answer costs the router ZERO allocations (#1951, RFC-0032 §6.1).
 *
 * The cheapest arm a hostile peer can reach after the length check: one retired type byte. It
 * is counted, the inbound link is found, and a constant 10-byte bare `ERROR` goes out.
 * Nothing on it is variable-length, so the budget is not derived — it is ZERO.
 */
void test_retired_type_answer_allocates_nothing() {
    std::printf("retired type — the type_mismatch answer costs ZERO allocations (#1951):\n");
    tr::graph::graph_t g;
    tr::net::fwd_router_t router(g, tr::net::boot_epoch_t{1});
    silent_link_t up;
    (void)router.attach_link("up", up);

    // A retired COMPACT `{VALUE label(u16), VALUE payload}`, built OUTSIDE the armed window:
    // the peer's allocation is not the node's.
    std::vector<std::byte> body;
    tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::array<std::byte, 2>{std::byte{0x42}, std::byte{0x42}});
    tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::array<std::byte, 1>{std::byte{0x2A}});
    std::vector<std::byte> retired;
    tr::wire::emit_tlv(retired, static_cast<tr::wire::type_t>(0x12), tr::wire::opt_t{.pl = true},
                       body);
    router.on_frame("up", retired);  // warm-up: any lazy table creation happens here, unarmed
    check(up.sends() == 1 && !up.last().empty(), "the retired COMPACT drew an answer at all");

    up.reset();
    const std::size_t allocs = count_allocs([&] { router.on_frame("up", retired); });
    check(allocs == 0, "a retired type is answered without a single allocation");
    check(up.sends() == 1, "and it was answered — a silent drop would make the count vacuous");
    check(up.last().size() == 10, "the answer is the fixed 10-byte bare type_mismatch ERROR");
    check(router.drop_stats().retired_rx == 2, "and both frames were counted in retired_rx");

    // An answer the link refuses is not retried, and the frame still counts (RFC-0032 §6.1).
    up.reset();
    up.refuse(true);
    router.on_frame("up", retired);
    check(up.sends() == 0, "a refused answer goes nowhere");
    check(router.drop_stats().retired_rx == 3, "and the retired frame is still counted");
}

// ---------------------------------------------------------------------------
// RFC 6455 §5.5 — the PONG is unfailable because the control frame is bounded
//
// These three drive the SERVER. Their CLIENT mirror — a raw socket acting as a hostile
// server with our `ws_client_transport_t` dialing it — lives in `ws_transport_test.cpp`
// (#1010): the two halves share `decode_frame_checked` but not the reply buffer they build
// into or the teardown path they fail through, so neither set covers the other.
// ---------------------------------------------------------------------------

/** @brief A legal (<= 125 B) PING is answered with a PONG carrying exactly those bytes —
 *         built on the stack, so there is no allocation to fail. */
void test_ws_ping_at_the_bound_is_answered() {
    std::printf("ws server — a 125-byte PING is answered with an identical PONG:\n");
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    std::vector<std::byte> payload(ws::kMaxControlPayload);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i);
    write_bytes(cfd, masked_client_frame(ws::opcode_t::PING, payload));

    auto got = read_until(
        cfd, [](const std::vector<std::byte>& b) { return b.size() >= ws::kMaxControlPayload + 2; },
        2s);
    const auto dec = ws::decode_frame(got);
    check(dec.has_value() && dec->first.op == ws::opcode_t::PONG &&
              std::ranges::equal(dec->first.payload, payload),
          "the PONG echoes the 125-byte payload exactly");
    ::close(cfd);
}

/** @brief All a server writes to a peer that broke the protocol: a CLOSE with 1002 (#3534). */
const std::vector<std::byte> kProtocolErrorClose{std::byte{0x88}, std::byte{2}, std::byte{0x03},
                                                 std::byte{0xEA}};

/** @brief An OVERSIZED control frame fails the connection (RFC 6455 §5.5/§7.1.7) instead of
 *         being echoed — which is what removed both the abort and the amplification. */
void test_ws_oversized_ping_fails_the_connection() {
    std::printf("ws server — an oversized PING fails the connection, it is NOT echoed:\n");
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> payload(4096, std::byte{0x77});
    write_bytes(cfd, masked_client_frame(ws::opcode_t::PING, payload));

    bool closed = false;
    const auto got =
        read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 2s, &closed);
    check(got == kProtocolErrorClose, "a CLOSE with 1002 alone: no PONG, no 4 KiB reflection");
    check(closed, "the server failed the connection");
    ::close(cfd);
}

/** @brief A FRAGMENTED control frame is equally illegal (RFC 6455 §5.5). */
void test_ws_fragmented_control_fails_the_connection() {
    std::printf("ws server — a non-final control frame fails the connection:\n");
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> payload(8, std::byte{0x01});
    write_bytes(cfd, masked_client_frame(ws::opcode_t::PING, payload, /*fin=*/false));

    bool closed = false;
    const auto got =
        read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 2s, &closed);
    check(got == kProtocolErrorClose && closed,
          "a CLOSE with 1002 alone, no PONG, and the connection was failed");
    ::close(cfd);
}

/**
 * @brief #1060 — a RESERVED opcode fails the connection too (RFC 6455 §5.2), at the SERVER.
 *
 * @param op    The raw opcode nibble to send. A `std::uint8_t` on purpose: these are exactly
 *              the values `ws::opcode_t` does not name.
 * @param label How the case prints.
 *
 * The frame is otherwise IMPECCABLE — FIN set, masked as a client frame must be, an 8-byte
 * payload well inside both §5.5's bound and the receive cap — so neither of the two rules the
 * decoder already had can be what rejects it. Both halves of the reserved space are driven,
 * because they reach the rule from opposite sides: `0x3`-`0x7` are sorted as DATA by
 * `is_control_opcode` and so met no opcode-shape rule, while `0xB`-`0xF` are control frames
 * a peer can shape perfectly legally and slide straight past §5.5.
 */
void drive_ws_reserved_opcode(std::uint8_t op, const char* label) {
    std::printf("ws server — a reserved opcode %s fails the connection (#1060):\n", label);
    tr::net::ws_server_transport_t server(0);
    server.set_egress_source(tr::mem::heap_source());  // raw heap (#1777)
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client handshaken");

    const std::vector<std::byte> payload(8, std::byte{0x5A});
    write_bytes(cfd, masked_client_frame(static_cast<ws::opcode_t>(op), payload));

    bool closed = false;
    const auto got =
        read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 2s, &closed);
    check(got == kProtocolErrorClose, "the server wrote back a CLOSE with 1002 alone");
    check(closed, "the server FAILED the connection");
    check(server.drop_stats().malformed_rx == 1, "and COUNTED it as malformed, exactly once");
    ::close(cfd);
}

/** @brief #1060 — the reserved NON-CONTROL half (`0x3`), at the server. */
void test_ws_reserved_data_opcode_fails_the_connection() {
    drive_ws_reserved_opcode(0x3, "0x3 (reserved non-control)");
}

/** @brief #1060 — the reserved CONTROL half (`0xB`), legal-shaped, at the server. */
void test_ws_reserved_control_opcode_fails_the_connection() {
    drive_ws_reserved_opcode(0xB, "0xB, legal-shaped (reserved control)");
}

/** @brief A whole server frame in a `std::vector` — the test-side reference form of
 *         `ws::try_encode_frame` (#1780 removed the library's vector-returning encoder). */
[[maybe_unused]] std::vector<std::byte> server_frame_ref(tr::net::ws::opcode_t op,
                                                         std::span<const std::byte> payload) {
    std::array<std::byte, tr::net::ws::kMaxServerFrameHeader> header{};
    const std::size_t hlen = tr::net::ws::encode_frame_header(header, op, payload.size());
    std::vector<std::byte> out(header.begin(), header.begin() + static_cast<std::ptrdiff_t>(hlen));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

/** @brief A whole masked client frame in a `std::vector` — the test-side reference form of
 *         `ws::try_encode_client_frame`. */
[[maybe_unused]] std::vector<std::byte> client_frame_ref(tr::net::ws::opcode_t op,
                                                         std::span<const std::byte> payload,
                                                         std::uint32_t mask_key) {
    std::vector<std::byte> out(tr::net::ws::detail::client_frame_bytes(payload.size()));
    tr::net::ws::detail::put_client_frame(out, op, payload, mask_key, /*fin=*/true);
    return out;
}

/** @brief The stack control encoders emit exactly what the contiguous encoders do — the split
 *         changed where the bytes are built, never what they are. */
void test_control_encoders_are_byte_identical() {
    std::printf("ws control encoders — stack form == contiguous form:\n");
    std::vector<std::byte> payload(ws::kMaxControlPayload);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::byte>(i * 3);

    std::array<std::byte, ws::kMaxServerControlFrame> srv{};
    const std::size_t slen = ws::encode_server_control(srv, ws::opcode_t::PONG, payload);
    const std::vector<std::byte> srv_ref = server_frame_ref(ws::opcode_t::PONG, payload);
    check(slen == srv_ref.size() && std::memcmp(srv.data(), srv_ref.data(), slen) == 0,
          "encode_server_control == the contiguous server frame");
    tr::mem::bytes_t whole(tr::mem::heap_source());
    check(ws::try_encode_frame(whole, ws::opcode_t::PONG, payload) && whole.size() == slen &&
              std::memcmp(whole.data(), srv_ref.data(), slen) == 0,
          "try_encode_frame == the contiguous server frame");

    std::array<std::byte, ws::kMaxClientControlFrame> cli{};
    const std::size_t clen =
        ws::encode_client_control(cli, ws::opcode_t::PONG, payload, 0xDEADBEEFu);
    const std::vector<std::byte> cli_ref =
        client_frame_ref(ws::opcode_t::PONG, payload, 0xDEADBEEFu);
    check(clen == cli_ref.size() && std::memcmp(cli.data(), cli_ref.data(), clen) == 0,
          "encode_client_control == the contiguous client frame");

    // Over the bound both refuse rather than write past the buffer.
    const std::vector<std::byte> too_big(ws::kMaxControlPayload + 1, std::byte{0});
    check(ws::encode_server_control(srv, ws::opcode_t::PONG, too_big) == 0 &&
              ws::encode_client_control(cli, ws::opcode_t::PONG, too_big, 1) == 0,
          "both refuse a payload over the §5.5 bound");
}

/** @brief The nothrow client-frame twin: identical bytes to the throwing form, and it
 *         soft-fails (rather than throwing) when the buffer cannot grow. */
void test_try_encode_client_frame() {
    std::printf("ws try_encode_client_frame — same bytes, soft-fails on exhaustion:\n");
    const std::vector<std::byte> payload(300, std::byte{0x9C});  // the 16-bit length encoding
    const std::vector<std::byte> ref = client_frame_ref(ws::opcode_t::BINARY, payload, 0x01020304u);

    tr::mem::block_array_t<std::byte> out(tr::mem::heap_source());
    const std::size_t n =
        ws::try_encode_client_frame(out, ws::opcode_t::BINARY, payload, 0x01020304u);
    check(n == ref.size(), "the nothrow twin succeeds on a healthy heap");
    check(n == ref.size() && std::memcmp(out.data(), ref.data(), n) == 0,
          "and produces exactly the contiguous reference's bytes");

    // A cold encode must have exactly ONE refusable allocation. The previous
    // `std::vector` + `tr::detail::try_reserve` form had two — a nothrow probe and the
    // throwing `reserve` behind it — and refusing the second escaped `try_reserve`'s
    // `noexcept` into std::terminate. A k=1-only test could never see that; the sweep can.
    tr::mem::block_array_t<std::byte> probe(tr::mem::heap_source());
    const std::size_t n_allocs = count_allocs([&] {
        (void)ws::try_encode_client_frame(probe, ws::opcode_t::BINARY, payload, 0x01020304u);
    });
    check(n_allocs == 1, "a cold encode makes exactly ONE refusable allocation");

    std::size_t escaped = 0;
    std::size_t wrote_despite_refusal = 0;
    for (std::size_t k = 1; k <= n_allocs; ++k) {
        tr::mem::block_array_t<std::byte> fresh(tr::mem::heap_source());
        std::size_t got = 1;
        if (escapes_at(k, [&] {
                got =
                    ws::try_encode_client_frame(fresh, ws::opcode_t::BINARY, payload, 0x01020304u);
            }))
            ++escaped;
        if (got != 0) ++wrote_despite_refusal;
    }
    check(escaped == 0, "no injection point escapes — every refusal is a soft failure");
    check(wrote_despite_refusal == 0, "and a refused encode reports 0 bytes: drop the frame");
}

}  // namespace

// ---------------------------------------------------------------------------
// #1780 — the transports' OWN growth sites, now on the allocation seam
//
// Everything above injects at the process heap. Since #1780 the transports draw their
// sessions, handshake buffers, peer tables and reassembly structure from a `block_source_t`
// (the link's `memory.state`, or the CAN config's `reasm_src`), so the refusal is injected
// THERE: a source that serves its first `allow` blocks and refuses every later one. Each
// case asserts the same three things the heap cases do — the refusal is COUNTED, the node
// stays LIVE, and nothing half-built is left behind.
// ---------------------------------------------------------------------------

/**
 * @brief A thread-safe source over the process heap that serves its first @ref allow blocks
 *        and refuses every later one, counting the refusals.
 *
 * Thread-safe because the sites under test run on the transports' own poll and receive
 * threads, which the `thread_local` heap injector above cannot reach.
 */
class budget_source_t final : public tr::mem::block_source_t {
   public:
    /** @brief Serve @p allow blocks, then refuse. */
    explicit budget_source_t(std::size_t allow) noexcept : block_source_t("budget"), left_(allow) {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        std::size_t n = left_.load(std::memory_order_relaxed);
        while (n != 0 && !left_.compare_exchange_weak(n, n - 1, std::memory_order_relaxed)) {
        }
        if (n == 0) {
            refused_.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }
    /** @brief Serve every later request (the refusal is over). */
    void lift() noexcept { left_.store(SIZE_MAX, std::memory_order_relaxed); }
    /** @brief How many requests were refused. */
    [[nodiscard]] std::size_t refused() const noexcept {
        return refused_.load(std::memory_order_relaxed);
    }

   private:
    std::atomic<std::size_t> left_;
    std::atomic<std::size_t> refused_{0};
};

/**
 * @brief The ws server's per-peer SESSION and its handshake buffer are drawn from the link's
 *        `memory.state`, and a refusal of either closes that one peer and never the server.
 *
 * Swept over every budget from 0 upward, because which block the k-th one is (session,
 * slot table, handshake buffer, rx buffer) is the implementation's business: at every k the
 * peer is either served or cleanly closed, and once the budget is lifted the SAME server
 * completes a handshake. The sweep stops at the first k that serves the handshake whole.
 */
void test_ws_server_session_store_refusal_closes_the_peer() {
    std::printf("ws server session + handshake store — a refusal sheds the peer (#1780):\n");
    std::size_t refused_total = 0;
    std::size_t k = 0;
    for (; k < 16; ++k) {
        budget_source_t budget(k);
        tr::net::ws_server_config_t cfg;
        cfg.memory.state = &budget;
        tr::net::ws_server_transport_t server(0, cfg);
        if (!server.ok()) {
            check(false, "the ws server bound");
            return;
        }
        const int cfd = tcp_connect(server.local_port());
        const bool served = cfd >= 0 && raw_handshake(cfd);
        if (cfd >= 0) ::close(cfd);
        refused_total += budget.refused();
        if (served) break;
        budget.lift();  // the refusal is over: the SAME server serves the next peer
        const int again = tcp_connect(server.local_port());
        const bool recovered = again >= 0 && raw_handshake(again);
        if (again >= 0) ::close(again);
        if (!recovered) {
            check(false, "after a refused peer the server serves the next one");
            return;
        }
    }
    check(k > 0 && k < 16, "a budget of zero refuses the peer, and a finite one serves it");
    check(refused_total >= k, "every refused budget was a COUNTED refusal at the seam");
    check(true, "no budget aborted the node, and each refused server served the next peer");
}

/**
 * @brief A factory whose source refuses the link object answers BACKPRESSURE and dials
 *        nothing — the object is the first thing it draws (#1780).
 */
void test_factory_refusal_is_backpressure() {
    std::printf("make_checked — a refused link object is BACKPRESSURE (#1780):\n");
    budget_source_t none(0);
    const auto t =
        tr::net::make_checked<tr::net::tcp_transport_t>(none, "127.0.0.1", std::uint16_t{9});
    check(!t.has_value() && t.error() == tr::graph::status_t::BACKPRESSURE,
          "a refused tcp link object => BACKPRESSURE, never a throw or an abort");
    check(none.refused() == 1, "and the refusal was the object's one block");
}

/**
 * @brief The CAN reassembler's group table is failable: a refused entry is
 *        `false` with nothing half-recorded, and the same reassembler serves once the store
 *        has room again (#1780).
 */
void test_can_reassembly_refusal_is_reported() {
    std::printf("can reassembly — a refused group is reported and counted, not thrown (#1780):\n");
    budget_source_t budget(0);
    tr::net::can_reassembly_t reasm(budget);
    const tr::net::reassembly_key_t key{{}, 7};
    const std::array<std::byte, 8> bytes{};
    check(!reasm.open_group(key, 1, 8, 8, kRun, tr::mem::heap_backend()),
          "a refused group entry => open_group reports false");
    check(!reasm.add_slice(key, 0, bytes), "and a slice for it finds no group");
    check(!reasm.contains(key), "and nothing half-recorded was left behind");
    check(reasm.dropped_groups() == 1, "the refused admission is counted");
    check(budget.refused() >= 1, "the refusal was at the injected seam");
    budget.lift();
    check(reasm.open_group(key, 1, 8, 8, kRun, tr::mem::heap_backend()) &&
              reasm.add_slice(key, 0, bytes),
          "once the store has room the SAME reassembler takes the group and its slice");
    check(reasm.contains(key), "and tracks the group");
}

/** @brief A `can_link_t` whose receive callback the test drives synchronously. */
class inject_link_t final : public tr::net::can_link_t {
   public:
    void write_raw(const tr::net::can_frame_data_t&) override {}
    void on_receive(rx_fn_t rx) override { rx_ = std::move(rx); }
    /** @brief Nothing to spawn — @ref inject delivers on the caller's thread. */
    void start() override {}
    /** @brief Deliver @p f as if it had arrived on the bus. */
    void inject(const tr::net::can_frame_data_t& f) { rx_(f); }

   private:
    rx_fn_t rx_;
};

/**
 * @brief The CAN transport's receive tables (per-node state, learned bindings, peer entries,
 *        reassembly) draw from `reasm_src`; a refusal drops the inbound frame COUNTED and the
 *        node keeps sending (#1780).
 */
void test_can_receive_tables_refusal_is_counted() {
    std::printf("can receive tables — a refused entry is a counted drop (#1780):\n");
    tr::net::transport_can_config_t tx_cfg;
    tx_cfg.node = 3;
    tx_cfg.path = "node3/out";
    auto rec = tr::mem::make_poly<recording_link_t>(tr::mem::net_source());
    recording_link_t* const rec_raw = rec.get();
    tr::net::can_transport_t sender(std::move(rec), tx_cfg);
    const std::vector<std::byte> payload(24, std::byte{0x3C});  // 3 CLASSIC windows
    sender.send(payload);
    const std::vector<tr::net::can_frame_data_t> wire = rec_raw->frames();
    check(!wire.empty(), "the sender put its hello and the payload on the bus");

    budget_source_t budget(0);
    tr::net::transport_can_config_t rx_cfg;
    rx_cfg.node = 4;
    rx_cfg.path = "node4/in";
    rx_cfg.reasm_src = &budget;
    auto inj = tr::mem::make_poly<inject_link_t>(tr::mem::net_source());
    inject_link_t* const inj_raw = inj.get();
    tr::net::can_transport_t receiver(std::move(inj), rx_cfg);
    std::size_t delivered = 0;
    auto sink = [&delivered](std::span<const std::byte>) { ++delivered; };
    receiver.set_receiver(sink);

    for (const auto& f : wire) inj_raw->inject(f);
    check(delivered == 0, "with every table entry refused, nothing was delivered");
    check(receiver.drop_stats().dropped_rx > 0,
          "and the refused frames were COUNTED in dropped_rx");
    check(budget.refused() > 0, "the refusals were at the injected reasm_src seam");

    budget.lift();
    sender.send(payload);
    for (const auto& f : rec_raw->frames()) inj_raw->inject(f);
    check(delivered >= 1, "once the store has room the SAME receiver delivers the payload");
}

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::printf("#848 — transport egress framing soft-fail\n");
    test_ws_server_send_span_is_allocation_free();
    test_ws_server_send_iov_overflow_drops();
    test_ws_peer_endpoint_send_iov_overflow_drops();
    test_ws_client_send_drops_then_recovers();
    test_tcp_send_iov_overflow_drops();
    test_tcp_server_broadcast_scratch_drops();
    test_default_send_iov_gather_drops();
    test_udp_send_iov_overflow_drops();
    test_default_send_iov_uses_injected_egress_source();
    test_tcp_send_iov_uses_injected_egress_source();
    test_tcp_server_iov_uses_injected_egress_source();
    test_udp_send_iov_uses_injected_egress_source();
    test_ws_server_iov_uses_injected_egress_source();
    test_tcp_server_ctor_wires_egress_to_io();
    test_ws_server_ctor_wires_egress_to_io();
    test_ws_client_frame_uses_injected_egress_source();
    test_can_advertise_header_is_allocation_free();
    test_can_over_long_path_refused();
    test_can_emit_advertise_wire_identical();
    test_can_send_allocates_nothing();
    test_can_send_under_refusing_stores();
    test_can_gather_send_matches_the_oracle();
    test_can_gather_send_allocates_nothing();
    test_loopback_gather_send_takes_one_block();
    test_retired_type_answer_allocates_nothing();
    test_ws_ping_at_the_bound_is_answered();
    test_ws_oversized_ping_fails_the_connection();
    test_ws_fragmented_control_fails_the_connection();
    test_ws_reserved_data_opcode_fails_the_connection();
    test_ws_reserved_control_opcode_fails_the_connection();
    test_control_encoders_are_byte_identical();
    test_try_encode_client_frame();
    test_ws_server_session_store_refusal_closes_the_peer();
    test_factory_refusal_is_backpressure();
    test_can_reassembly_refusal_is_reported();
    test_can_receive_tables_refusal_is_counted();
    return tr::testing::summary("transport_alloc_softfail");
}
