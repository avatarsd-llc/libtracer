/**
 * @file
 * @brief full_node — the libtracer FULL-NODE profile on ESP-IDF, in the
 *        origin-firmware shape.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * full_node — the libtracer FULL-NODE profile on ESP-IDF, in the shape of the
 * originating production firmware, an ESP32-C6 smart-agriculture node (its
 * libtracer-migration plan Phase 2 / issue #183):
 *
 *   DEVICE node (what an origin-firmware board runs)
 *     - ONE static slab feeding two seams (ADR-0039 §one-slab):
 *       a synchronised-`pool_t` region for RX segments (ADR-0042 owning
 *       delivery — every inbound datagram lands in a pool slot, exhaustion is
 *       backpressure) and a recycling `pool_source_t` region for the router's
 *       long-lived link state;
 *     - a sensor vertex `/sensor/temp` (a subscriber that requests durability
 *       latches the current value — RFC-0022 §3.A);
 *     - `transport_vertex_t` with the built-in udp/tcp/ws transport catalog;
 *       the UDP listener connection is created IN-BAND via a
 *       `write /net/udp-server/conn <- SPEC{name, config{kind=udp, port}}` to the
 *       module's creator endpoint — config-created, exactly how a deployed node is
 *       wired, and since RFC-0014 S7 the only door there is;
 *     - a WebSocket server and the node's own HTTP on ONE port (#2152, own
 *       WebSocket server on lwIP): `ws_server_transport_t` on a `wait_module_t`
 *       that an application task runs, so no libtracer or HTTP-server task is on
 *       the path; a request that is not an upgrade reaches the HTTP responder
 *       (#3194) on the same task, which serves the application's routes: a
 *       pre-compressed page with its ETag and 304, a redirect, a REST call,
 *       HEAD for each, and 405 for other methods;
 *     - a publish loop writing the sensor (each write fans out a real
 *       FWD{WRITE} to every remote subscriber), which also runs the WebSocket
 *       server's liveness check from the application's own clock.
 *
 *   HOST-PEER node (the self-proof; what CI runs on the `linux` target)
 *     - a second graph/router/transport_vertex in the same process that DIALS
 *       the device node over REAL datagrams (127.0.0.1 — the kernel/lwIP
 *       loopback, not an in-process shortcut), then drives the consumer
 *       surface end to end: FWD{READ} → reply; `:subscribers[]` subscribe →
 *       latch delivery; device writes → remote fan-out observed via
 *       `graph.await` on the host side; then fetches the node's pages and
 *       makes its REST call on the WebSocket port.
 *
 * On the `linux` target the app exits 0/1 with the self-proof (the CI gate);
 * on a chip it parks in the publish loop, so a real host on the LAN (the board
 * joins with the Wi-Fi config its NVS already holds) can dial the same listener —
 * the on-silicon e2e.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_pool.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_source_sync.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/http/http_responder.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "link_tally.hpp"
#include "platform.hpp"
#include "sdkconfig.h"

namespace {

using namespace std::chrono_literals;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::conn_role_t;
using tr::net::conn_spec;
using tr::net::fwd_router_t;
using tr::net::transport_vertex_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::type_t;

/** @brief The device's UDP listener port (the host peer dials it over loopback). */
constexpr std::uint16_t kNodePort = 47301;

// The WebSocket server is its own option (LIBTRACER_WS_SERVER): a build that trims it out, as the
// CI trim overlay does with the WebSocket plane, has no server, so no page and no probe of it.
#if defined(CONFIG_LIBTRACER_WS_SERVER)
/** @brief The device's WebSocket and HTTP port: one port, one origin for both. */
constexpr std::uint16_t kWebPort = 47380;

/**
 * @name the node's HTTP, on the WebSocket port (#3194)
 *
 * `tr::net::http_server_t` takes every request the WebSocket server's raw-HTTP seam passes on and
 * serves it on the application's wait module. Its routes show what a node serves: a
 * pre-compressed page with its ETag and 304, a redirect, a REST call, HEAD for each, and 405
 * for other methods.
 */

/** @brief The node's page, stored gzip-compressed: it is sent as it is, with
 *         `Content-Encoding: gzip`, and the browser inflates it. */
constexpr unsigned char kIndexGz[] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03, 0x4d, 0xc8, 0x41, 0x0a, 0x80, 0x30,
    0x0c, 0x05, 0xd1, 0xbd, 0xa7, 0xa8, 0x27, 0x08, 0xee, 0xbf, 0xb9, 0x4b, 0xb0, 0x29, 0x2d, 0xa4,
    0x36, 0x48, 0x5c, 0x78, 0x7b, 0x05, 0x41, 0xdc, 0xcd, 0x3c, 0xcc, 0x79, 0x6c, 0x71, 0xb9, 0xa6,
    0x1a, 0xdd, 0x18, 0xd1, 0xc2, 0x94, 0xcb, 0x69, 0x96, 0xf6, 0x91, 0x15, 0xf4, 0x02, 0xea, 0xf2,
    0xc7, 0xe7, 0xe0, 0x0c, 0x49, 0xf5, 0xd0, 0xb2, 0x92, 0x78, 0xa3, 0xd0, 0xee, 0xfc, 0x15, 0x48,
    0x18, 0xe4, 0x3c, 0xdd, 0xc8, 0x2a, 0xad, 0xa8, 0x60, 0x00, 0x00, 0x00};

/** @brief The plain-text page `GET /text` answers. */
constexpr std::string_view kPlainPage = "full node\n";

/** @brief The newest sensor value, for the REST call; the publish loop writes it. */
std::atomic<std::uint32_t> g_last_temp{0};

/** @brief The node's HTTP connections: each request head is read into a 1536-byte buffer,
 *         which holds each response head and pulled piece too. */
constexpr std::size_t kHttpBuffer = 1536;
/** @brief The header lines every request leaves room for: the longest block below (the page's,
 *         95 B) with margin. A request head is then at most 1536 - 128 - 74 = 1334 B. */
constexpr std::size_t kHttpHeaderRoom = 128;
/** @brief Concurrent HTTP connections; a browser's idle ones are reused for newcomers. */
constexpr std::size_t kHttpConns = 4;
/** @brief The page's entity tag: a browser that holds this copy asks with If-None-Match and
 *         gets 304. A real node derives it from the image it serves. */
constexpr std::string_view kIndexEtag = "\"full-node-1\"";

/** @brief How long a kept-alive HTTP connection may wait for its next request head, and a
 *         response its peer stopped taking may wait for it, in the web task's milliseconds. */
constexpr std::uint64_t kHttpIdle = 10'000;

/**
 * @brief The application's HTTP: its routes, and per connection what its REST answer has sent.
 *        Every callback runs on the web task, which drives the wait module.
 *
 * Requests carry no body here (the responder refuses one 413): data reaches the node over its
 * WebSocket sessions, as graph writes. Header lines and the REST answer are written straight
 * into the connection's own buffer, so the application stages nothing.
 */
struct web_app_t {
    /** @brief One connection's state, reached through its `user` pointer. */
    struct conn_t {
        bool sent = false; /**< @brief The REST answer's one chunk went out. */
    };
    std::array<conn_t, kHttpConns> conns{};

    static std::span<const std::byte> text(std::string_view s) {
        return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
    }
    /** @brief Write @p lines into @p c 's head window; their length, or SIZE_MAX when they do
     *         not fit, which every respond refuses. kHttpHeaderRoom covers every block below,
     *         so that does not happen; the check keeps a longer block from writing past it. */
    static std::size_t lines(tr::net::http_conn_t& c, std::string_view lines) {
        const std::span<char> window = c.head_window();
        if (lines.size() > window.size()) return SIZE_MAX;
        std::memcpy(window.data(), lines.data(), lines.size());
        return lines.size();
    }

    static void head(void*, tr::net::http_conn_t& c, const tr::net::http_request_t& req) {
        // The method is the application's to judge. A HEAD takes the same call as its GET: the
        // responder sends the head only, with the GET's framing, and pulls no body.
        const std::string_view t = req.target;
        bool answered = false;
        if (req.method != "GET" && req.method != "HEAD") {
            answered = c.respond(405, lines(c, "Allow: GET, HEAD\r\n"));
        } else if (t == "/") {
            answered = c.respond(302, lines(c, "Location: /index.html\r\n"));
        } else if (t == "/index.html" && req.header("if-none-match") == kIndexEtag) {
            answered = c.respond(304, lines(c, "ETag: \"full-node-1\"\r\n"));
        } else if (t == "/index.html") {
            answered = c.respond(200,
                                 lines(c,
                                       "Content-Type: text/html\r\nContent-Encoding: gzip\r\n"
                                       "ETag: \"full-node-1\"\r\nCache-Control: no-cache\r\n"),
                                 std::as_bytes(std::span(kIndexGz)));
        } else if (t == "/text") {
            answered = c.respond(200, lines(c, "Content-Type: text/plain\r\n"), text(kPlainPage));
        } else if (t == "/api/temp") {
            static_cast<conn_t*>(c.user)->sent = false;
            answered = c.respond_pulled(200, lines(c, "Content-Type: application/json\r\n"),
                                        tr::net::http_conn_t::kChunked);
        } else {
            answered =
                c.respond(404, lines(c, "Content-Type: text/plain\r\n"), text("no such page\n"));
        }
        // A refused response still owes the connection an end: it closes once this returns.
        if (!answered) c.close();
    }
    /** @brief The REST answer, one chunk of JSON written into the connection's buffer. */
    static std::size_t more(void*, tr::net::http_conn_t& c, std::span<std::byte> window) {
        bool& sent = static_cast<conn_t*>(c.user)->sent;
        if (sent) return 0;
        sent = true;
        const int n =
            std::snprintf(reinterpret_cast<char*>(window.data()), window.size(),
                          "{\"temp\":%" PRIu32 "}\n", g_last_temp.load(std::memory_order_relaxed));
        return static_cast<std::size_t>(n);
    }
};

/** @brief Send @p request on the WebSocket port, with `Connection: close` among its headers,
 *         and read what the node's HTTP answered until it closes.
 *
 * On the `linux` target this runs on a FreeRTOS task, and the port's tick is a SIGALRM
 * installed without `SA_RESTART`: any blocking call here may return `EINTR`, which is resumed,
 * never taken for the end of the reply. A connect it cuts goes on in the kernel, and the
 * first send waits for it to finish. */
std::string http_exchange(std::string_view request) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return {};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kWebPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::string out;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 || errno == EINTR) {
        for (std::size_t at = 0; at < request.size();) {
            const ssize_t n = ::send(fd, request.data() + at, request.size() - at, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            at += static_cast<std::size_t>(n);
        }
        char buf[512];
        for (ssize_t n; (n = ::recv(fd, buf, sizeof(buf), 0)) != 0;) {
            if (n > 0) out.append(buf, static_cast<std::size_t>(n));
            if (n < 0 && errno != EINTR) break;
        }
    }
    ::close(fd);
    return out;
}
#endif

// The project CMakeLists.txt binds the router's frame observer through the component (#2595).
static_assert(std::is_same_v<tr::graph::config_t::frame_observer_t, full_node::link_tally_t>,
              "LIBTRACER_FRAME_OBSERVER_TYPE did not reach the generated config");

int g_failures = 0;

void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @name wire builders (canonical bytes via the production emit helpers) */

view_t owned(std::span<const std::byte> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    if (!bytes.empty()) std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    return view_t::over(std::move(seg));
}

// The builders write into core byte arrays (`tr::mem::bytes_t`, #1781) drawn from the heap
// source. Each emit folds into one flag; a refused one hands back an EMPTY frame, which the
// router refuses and the `check` that follows reports.
using bytes_t = tr::mem::bytes_t;

bytes_t finish(bytes_t out, bool ok) {
    if (!ok) out.clear();
    return out;
}

bytes_t b_value_u32(std::uint32_t v) {
    bytes_t out(tr::mem::heap_source());
    const bool ok = tr::wire::emit_value_le(out, v);
    return finish(std::move(out), ok);
}

bytes_t b_value_u8(std::uint8_t v) {
    bytes_t out(tr::mem::heap_source());
    const bool ok = tr::wire::emit_value_le(out, v);
    return finish(std::move(out), ok);
}

bytes_t b_path(std::initializer_list<std::string_view> segs) {
    bytes_t body(tr::mem::heap_source());
    bool ok = true;
    for (std::string_view s : segs) ok &= tr::wire::emit_path_segment(body, s);
    bytes_t out(tr::mem::heap_source());
    ok &= tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, tr::mem::as_span(body));
    return finish(std::move(out), ok);
}

[[nodiscard]] bool append(bytes_t& dst, std::span<const std::byte> src) {
    return dst.append(src.data(), src.size());
}

/** @brief FIELD{ NAME "subscribers", VALUE u8 index_mode=ELEMENT } — ":subscribers[]" append. */
bytes_t b_field_subscribers_append() {
    bytes_t body(tr::mem::heap_source());
    bool ok = tr::wire::emit_name(body, "subscribers");
    ok &= append(body, tr::mem::as_span(b_value_u8(1)));  // index_mode = ELEMENT (append)
    bytes_t out(tr::mem::heap_source());
    ok &= tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, tr::mem::as_span(body));
    return finish(std::move(out), ok);
}

/**
 * @brief SUBSCRIBER{ SETTINGS{ NAME "delivery_policy" VALUE u16 }? } — the record a subscribe
 *        appends. It names no target, so its target is the writer.
 *
 * The optional SETTINGS child carries `delivery_policy` (u16, RFC-0022 §3.A): bits 0–1
 * reliability, 2–4 priority, 5 `durability_request`, 10 permanent. Zero emits no child at
 * all — absent ⇒ all-zero ⇒ the default behaviour, byte-identically to what a sender that
 * predates the key produces.
 */
bytes_t b_subscriber(std::uint16_t delivery_policy = 0) {
    bytes_t body(tr::mem::heap_source());
    bool ok = true;
    if (delivery_policy != 0) {
        bytes_t members(tr::mem::heap_source());
        ok &= tr::wire::emit_name(members, "delivery_policy");
        const std::array<std::byte, 2> bits{
            std::byte{static_cast<std::uint8_t>(delivery_policy & 0xFF)},
            std::byte{static_cast<std::uint8_t>(delivery_policy >> 8)}};
        ok &= tr::wire::emit_tlv(members, type_t::VALUE, opt_t{}, std::span<const std::byte>(bits));
        ok &= tr::wire::emit_tlv(body, type_t::SETTINGS, opt_t{.pl = true},
                                 tr::mem::as_span(members));
    }
    bytes_t out(tr::mem::heap_source());
    ok &= tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, tr::mem::as_span(body));
    return finish(std::move(out), ok);
}

bytes_t b_fwd(tr::graph::fwd_op_t op, std::span<const std::byte> dst,
              std::span<const std::byte> src, std::span<const std::byte> field = {},
              std::span<const std::byte> payload = {}) {
    bytes_t body(tr::mem::heap_source());
    bool ok = append(body, tr::mem::as_span(b_value_u8(static_cast<std::uint8_t>(op))));
    ok &= append(body, dst);
    ok &= append(body, field);  // an empty field or payload appends nothing
    ok &= append(body, src);
    ok &= append(body, payload);
    bytes_t out(tr::mem::heap_source());
    ok &= tr::wire::emit_tlv(out, type_t::FWD, opt_t{.pl = true}, tr::mem::as_span(body));
    return finish(std::move(out), ok);
}

/** @brief Read the u32 out of a stored VALUE TLV (a vertex's last-known value), in place. */
std::uint32_t value_u32_of(const view_t& lkv) {
    const auto p = tr::wire::plain_value_payload(lkv.bytes());
    if (!p || p->size() != 4) return 0;
    return tr::detail::load_le<std::uint32_t>(*p);
}

/** @brief The trailing 4-byte VALUE of a FWD reply (the read's result), read in place. */
std::uint32_t reply_value_u32(const tr::wire::tlv_node_t& f) {
    std::uint32_t last = 0;
    for (const tr::wire::tlv_node_t c : f.children())
        if (c.type() == type_t::VALUE && c.payload().size() == 4)
            last = tr::detail::load_le<std::uint32_t>(c.payload());
    return last;
}

/** @name the device node (the origin-firmware shape) */

/**
 * @brief ADR-0039 one-slab recipe, concretely: ONE static slab, partitioned
 *        once at bring-up.
 *
 * TWO regions, each behind the seam that owns it:
 *
 * | region | seam | what it bounds |
 * | --- | --- | --- |
 * | front, 12 KiB | a synchronised `pool_t` (`rx_backend`) | RX datagram segments — fixed slots,
 * exhaustion = backpressure (ADR-0042) | | middle, 2 KiB | a `tr::mem::pool_source_t` | the
 * router's long-lived LINK STATE (#603 defect 1) |
 *
 * The middle region exists to KEEP a bound this example already states rather than to add
 * one. The router's long-lived link state (receive contexts, bus token caches) draws from
 * an injected `tr::mem::block_source_t`, `link_src`, because a `std::pmr::memory_resource`
 * cannot report exhaustion by value and a peer reaches this store on a receive thread,
 * pre-ACL — on `-fno-exceptions` that was a peer-triggerable reboot (#603 defect 1).
 * Leaving `link_src` at its default would have quietly moved that state OUT of the slab,
 * which is the opposite of what this example is for.
 *
 * It is a `pool_source_t` and not a `bump_source_t` for the reason ADR-0067 §1 gives:
 * link state is LONG-LIVED and churns (a link's state is freed on every reconnect), and a bump
 * source never reclaims, so it would serve a few link flaps and then refuse every one after. Both
 * of its bounds are injected — the slab span AND the `size_class_t` span — and both are REPORTED at
 * bring-up
 * (`used`/`classes_used`/`overflowed`), so the sizing below is a measurement to check
 * rather than a constant to trust.
 *
 * STILL not slab-bound (#588): the terminus decode ARENA draws from the router's `rx`
 * block source, which this example leaves at its default (the net sub-pool, the static arena on
 * this target), as are the graph's own three seams (the example default-constructs the graph).
 * Bounding those is a separate follow-on — ADR-0067 §3 wants a PER-CHILD source there rather than
 * one shared across receive threads, which is a different topology from the single shared source
 * the router's link state wants. See docs/reference/09 §the second L0 seam and
 * docs/interop/esp32-production-node.md.
 */
constexpr std::size_t kRxRegion = 12 * 1024; /**< @brief Synchronised pool: RX datagram segments. */
constexpr std::size_t kRxSlotPayload = 1536; /**< @brief One UDP/MTU-sized datagram per slot. */
constexpr std::size_t kLinkRegion =
    2 * 1024; /**< @brief Recycling source: the router's link state. */
/**
 * @brief Free-list slots for the link source — one per distinct `(bytes, align)` shape.
 *
 * `pool_source_t` segregates by EXACT size, so the count to size this against is the
 * number of shapes the link plane draws, not the number of blocks. Running out is safe
 * but lossy (a freed block stops being recycled), which is why `overflowed()` is
 * printed at bring-up: a non-zero reading there is the signal to raise this number.
 */
constexpr std::size_t kLinkClasses = 12;
/** @brief The whole slab: the RX region followed by the link region, nothing else. */
constexpr std::size_t kSlabBytes = kRxRegion + kLinkRegion;
alignas(std::max_align_t) std::byte g_slab[kSlabBytes];

/** @brief The device node: the one-slab substrate, graph, router, and transport vertex. */
struct device_node_t {
    /**
     * @brief Segment seam: RX datagrams land in pool slots — a SYNCHRONISED pool.
     *
     * udp_transport_t sizes its RX segments to the pool's slot payload (min
     * with kMaxDatagram), so MCU-sized slots work as-is.
     *
     * It is NOT a bare `tr::mem::pool_t` (#770): this backend is handed to every
     * endpoint, each allocates on its own receive thread, and a delivered segment
     * reclaims on whichever thread drops the last reference — a plain free list is
     * two-threads-one-slot there. Which critical section guards it is a per-target
     * compile-time policy behind `rx_backend()` (platform.hpp): the interrupt-disable
     * one on a chip, a spinlock on the host. Same slab, same bound (ADR-0060 §2).
     */
    tr::mem::mem_backend_t& rx_pool =
        rx_backend(std::span<std::byte>(g_slab, kRxRegion), kRxSlotPayload);
    /**
     * @brief Failable seam: the router's LONG-LIVED link state, bounded by the slab's middle
     *        region.
     *
     * A `tr::mem::pool_source_t` — bounded, RECYCLING, and nothrow: exhaustion is a
     * `nullptr` the router answers by value, never a reboot (#603 defect 1).
     *
     * `sync_mutex_t`, not the interrupt-disable policy the RX pool uses, and the
     * difference is the frequency and the context. The RX pool is touched from an ISR and
     * on every datagram, so it needs `tr::critical_guard_t` (`critical_pool_t`) on a chip.
     * This source is touched only when a LINK IS SET UP; the per-delivery path reaches no
     * allocator here at all. That is exactly
     * the "wiring frequency" case `sync_mutex_t` documents itself for, and it is portable
     * across both of this example's targets, so it needs no platform seam of its own.
     */
    std::array<tr::mem::size_class_t, kLinkClasses> link_classes{};
    tr::mem::pool_source_t<tr::mem::sync_mutex_t> link_src{
        std::span<std::byte>(g_slab + kRxRegion, kLinkRegion), link_classes};

    graph_t graph;
    fwd_router_t router{graph, {.link_src = &link_src}};
    /** @brief The node's wait module (#2148): the application's task below runs it, and every
     *         socket link the node has, the config-created UDP links and every WebSocket
     *         session, is read, answered and written on that task. On a chip no link has a
     *         task of its own. */
    tr::net::wait_module_t wait;
    /**
     * @brief Owns the config-created sockets, every one of them on @ref wait ; declared after
     *        the router/graph they feed. No egress source is named, so every link it builds
     *        draws its in-flight frames from `tr::mem::io_source()` (#3093): the link I/O pool
     *        where CONFIG_LIBTRACER_LINK_IO_BYTES sets one, else the net sub-pool. Its own
     *        tables come from the net sub-pool.
     */
    transport_vertex_t net{graph, router, "/net", &rx_pool, nullptr, nullptr, &wait};

#if defined(CONFIG_LIBTRACER_WS_SERVER)
    /** @brief The node's HTTP routes and their per-connection state. */
    web_app_t web_app;
    /** @brief Its callbacks, which every HTTP connection shares. */
    tr::net::http_handler_t web_handler{
        .head = &web_app_t::head, .more = &web_app_t::more, .ctx = &web_app};
    /** @brief The HTTP connections, in this node's own memory, served on @ref wait . */
    tr::net::http_server_t<kHttpBuffer, kHttpConns, kHttpHeaderRoom> http{wait, web_handler};
    /** @brief Each connection's `user` names its state, before the server below listens. */
    bool http_bound = [this] {
        for (std::size_t i = 0; i < kHttpConns; ++i) http.conns()[i].user = &web_app.conns[i];
        return true;
    }();
    /** @brief The WebSocket server, its HTTP on the same port. */
    tr::net::ws_server_transport_t web{
        kWebPort, tr::net::ws_server_config_t{.wait = &wait, .http = http.seam()}};
    /** @brief The application's task that drives @ref wait , and between its passes runs the
     *         HTTP connections' deadlines from its own clock: an idle kept-alive connection, or
     *         a response its peer stopped taking, is closed after @ref kHttpIdle . */
    std::thread web_task{[this] {
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t next = 0;
        do {
            const auto now =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::steady_clock::now() - start)
                                               .count());
            const std::uint64_t deadline = now > kHttpIdle ? now - kHttpIdle : 0;
            if (now >= next) next = http.sweep(now, deadline, deadline);
        } while (wait.run_once(1000));
    }};
#else
    /** @brief The application's task that drives @ref wait . */
    std::thread wait_task{[this] { wait.run(); }};
#endif

    std::optional<tr::graph::vertex_handle_t> sensor;

    bool bring_up() {
        // ADR-0073 §4 (declared-only): the APPLICATION mints the module its udp
        // listener mounts under — the library registers no module names. This
        // node adopts the built-in's suggested name.
        if (!net.register_module(std::string(tr::net::kUdpServerSuggestedModule), "udp",
                                 conn_role_t::LISTEN))
            return false;
        // The sensor vertex: a plain producer. Since RFC-0022 §3.A a fresh remote
        // subscriber LATCHES the current value by ASKING for it (the SUBSCRIBER's
        // `delivery_policy` bit 5), so the producer carries no durability flag.
        sensor = graph.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
        if (!write_sensor(21)) return false;

        // The UDP listener, created IN-BAND from config — the production path.
        // NAME "host" is the segment this node prepends to inbound src (the way
        // back) and the segment a dst routes onward through this link.
        //
        // The write goes to the MODULE's creator endpoint, which the declaration
        // above minted. The SPEC carries neither a `type` nor a `role`: the module
        // in the path is `udp-server`, which says both (RFC-0014 §1/§3).
        const auto w =
            graph.write(path_t("/net/udp-server/conn"), conn_spec("host", kNodePort, "udp"));
        return w.has_value();
    }

    bool write_sensor(std::uint32_t v) {
#if defined(CONFIG_LIBTRACER_WS_SERVER)
        g_last_temp.store(v, std::memory_order_relaxed);
#endif
        return graph.write(*sensor, owned(b_value_u32(v))).has_value();
    }
};

/** @name the host-peer probe (the self-proof CI runs) */

int run_host_probe(device_node_t& dev) {
    std::printf("host peer: dialing the device node over real datagrams (127.0.0.1:%u)\n",
                static_cast<unsigned>(kNodePort));

    // A plain heap-backed peer — this side plays the workstation/UI host. Its dial link waits on
    // the device's module, the one this image's application task drives.
    graph_t graph;
    fwd_router_t router(graph);
    transport_vertex_t net(graph, router, "/net", &tr::mem::net_backend(), &tr::mem::net_source(),
                           nullptr, &dev.wait);
    // ADR-0073 §4 (declared-only): this host-peer application mints the module its
    // udp dial link mounts under (the built-in's suggested name).
    (void)net.register_module(std::string(tr::net::kUdpClientSuggestedModule), "udp",
                              conn_role_t::DIAL);

    // Fan-out deliveries land here: the device's return route for our subscribe
    // is `src` as the device saw it ({host, self, probe}); the device forwards
    // through its "host" link, we receive {self, probe} and resolve it locally.
    const auto probe_path = path_t("/self/probe");
    (void)graph.register_vertex(probe_path, role_t::STORED_VALUE);  // infallible (ADR-0056)

    // The reply sink is installed BEFORE the socket exists (frames may flow the
    // moment the SPEC write returns). No <future>: the example runs under the
    // ESP-IDF default -fno-exceptions, so the capture is a mutex + flag.
    struct reply_box_t {
        std::mutex m;
        std::vector<std::byte> bytes;
        std::atomic<bool> ready{false};
    } reply_box;
    router.on_reply(
        [](void* ctx, const tr::view::rope_t& r) {
            auto* box = static_cast<reply_box_t*>(ctx);
            const std::lock_guard lock(box->m);
            if (!box->ready.load(std::memory_order_relaxed)) {
                const tr::view::view_t mat = r.materialize();
                const auto b = mat.bytes();
                box->bytes.assign(b.begin(), b.end());
                box->ready.store(true, std::memory_order_release);
            }
        },
        &reply_box);

    // Dial the device: a config-created udp client connection at /net/udp-client/dev.
    // Since the RFC-0014 §4 S5 flip (#1548) the built-in DIAL kinds are engine-managed on a
    // build that carries the engine — opt-in since v0.17.0 (#1670), and this example opts in
    // (sdkconfig.defaults) — so this write creates the connection DORMANT. On a lean build it
    // dials eagerly instead.
    const auto wa = graph.write(path_t("/net/udp-client/conn"),
                                conn_spec("dev", kNodePort, "udp", "127.0.0.1"));
    check(wa.has_value(),
          "SPEC{name=dev, kind=udp, 127.0.0.1} at /net/udp-client/conn creates the dialing "
          "connection");

    // 1) FWD{READ /dev/sensor/temp} — crosses the wire, resolves at the device
    //    terminus, and the REPLY source-routes back to our reply sink.
    //
    //    A send on a link that is not `up` is a counted drop that kicks the dial and never
    //    waits (RFC-0014 Amendment 5), so the first READ into the DORMANT link only starts
    //    it. The READ is re-sent every 250 ms until a reply lands; the box keeps the first.
    bool read_ok = false;
    for (int i = 0; i < 60 && !read_ok; ++i) {
        if (i % 5 == 0)
            router.on_frame("self", b_fwd(tr::graph::fwd_op_t::READ,
                                          b_path({"net", "udp-client", "dev", "sensor", "temp"}),
                                          b_path({"probe"})));
        read_ok = reply_box.ready.load(std::memory_order_acquire);
        if (!read_ok) std::this_thread::sleep_for(50ms);
    }
    std::uint32_t got = 0;
    if (read_ok) {
        const std::lock_guard lock(reply_box.m);
        const auto dec = tr::wire::tlv_node_t::over(reply_box.bytes);
        got = dec ? reply_value_u32(*dec) : 0;
    }
    check(read_ok && got == 21, "FWD{READ} round-trip: /dev/sensor/temp == 21");

    // 2) Subscribe: a `:subscribers[]` append WRITE binds a REMOTE subscriber at the
    //    device. This subscription REQUESTS durability (RFC-0022 §3.A bit 5), so the
    //    producer latches its current value to it immediately — the producer carries no
    //    durability flag of its own, and a sibling subscriber that does not ask gets no
    //    replay.
    //
    //    Every delivery is a full-route `FWD{WRITE}`; the router's long-lived link state
    //    (receive contexts and the like) is drawn from the bounded `link_src` region of
    //    the one slab, which the census printed at the end reports.
    router.on_frame("self", b_fwd(tr::graph::fwd_op_t::WRITE,
                                  b_path({"net", "udp-client", "dev", "sensor", "temp"}),
                                  b_path({"probe"}), b_field_subscribers_append(),
                                  b_subscriber(tr::graph::delivery_policy_t::kDurabilityRequest)));

    // The latch delivery races our next call, so poll-read until it lands.
    bool latched = false;
    for (int i = 0; i < 60 && !latched; ++i) {
        const auto lkv = graph.read(probe_path);
        latched = lkv.has_value() && value_u32_of((*lkv)->only()) == 21;
        if (!latched) std::this_thread::sleep_for(50ms);
    }
    check(latched, "a durability_request subscribe latched the current value");

    // 3) Producer fan-out: a plain device-side graph.write fans a FWD{WRITE}
    //    out to us; observed with graph.await on the host side (await is the
    //    consumer's poll — armed BEFORE the write, so no race).
    // libtracer reads no clock: this app gives the wait 3 s on its own clock, then ends it
    // through the graph's clock door.
    std::optional<std::uint32_t> delivered;
    std::atomic<bool> answered{false};
    std::thread awaiter([&graph, &probe_path, &delivered, &answered] {
        const auto d = graph.await(probe_path, 0, tr::graph::kNoDeadline);
        if (d.has_value()) delivered = value_u32_of((*d)->only());
        answered.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(100ms);  // let await arm
    check(dev.write_sensor(22), "device: write /sensor/temp = 22");
    for (int i = 0; i < 60 && !answered.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(50ms);
    while (!answered.load(std::memory_order_acquire))
        (void)graph.expire_awaits(tr::graph::kNoDeadline);
    awaiter.join();
    check(delivered.has_value() && *delivered == 22,
          "remote fan-out delivered 22 to the host peer (await fired)");

    // 4) The bound frame observer (#2595): both routers in this image called it for the frames
    //    above, so a binding that never reached the component's router reads zero here.
    check(full_node::link_tally_t::frames.load(std::memory_order_relaxed) != 0,
          "the bound config_t::frame_observer_t observed inbound frames");

#if defined(CONFIG_LIBTRACER_WS_SERVER)
    // 5) The node's HTTP on its WebSocket port (#2152, #3194): each request reaches the
    //    application's routes on the web task, through the HTTP responder.
    check(dev.web.ok(), "the WebSocket server listens");
    check(http_exchange("GET /text HTTP/1.1\r\nConnection: close\r\n\r\n").ends_with("full node\n"),
          "a GET on the WebSocket port is answered by the application's page");
    check(http_exchange("GET / HTTP/1.1\r\nConnection: close\r\n\r\n")
                  .find("Location: /index.html\r\n") != std::string::npos,
          "the root redirects to the page, 302");
    const std::string page = http_exchange("GET /index.html HTTP/1.1\r\nConnection: close\r\n\r\n");
    check(page.find("Content-Encoding: gzip\r\n") != std::string::npos &&
              page.ends_with(
                  std::string_view(reinterpret_cast<const char*>(kIndexGz), sizeof(kIndexGz))),
          "the pre-compressed page is sent as stored, with Content-Encoding: gzip");
    check(http_exchange("GET /index.html HTTP/1.1\r\nIf-None-Match: \"full-node-1\"\r\n"
                        "Connection: close\r\n\r\n")
              .starts_with("HTTP/1.1 304 "),
          "a browser holding the page's tag gets 304");
    check(http_exchange("GET /api/temp HTTP/1.1\r\nConnection: close\r\n\r\n").find("{\"temp\":") !=
              std::string::npos,
          "the REST call answers the sensor's value as JSON");
    check(http_exchange("POST /api/temp HTTP/1.1\r\nContent-Length: 2\r\n\r\n")
              .starts_with("HTTP/1.1 413 "),
          "a request with a body is refused 413");
    const std::string head =
        http_exchange("HEAD /index.html HTTP/1.1\r\nConnection: close\r\n\r\n");
    check(head.find("Content-Length: " + std::to_string(sizeof(kIndexGz)) + "\r\n") !=
                  std::string::npos &&
              head.ends_with("\r\n\r\n"),
          "HEAD answers the page's head, with its length and no body");
    // The longest head a connection takes still leaves the page's header lines their room; one
    // byte more is refused 431.
    const auto padded = [](std::size_t head) {
        const std::string start = "GET /index.html HTTP/1.1\r\nConnection: close\r\nX-Pad: ";
        return start + std::string(head - start.size() - 4, 'p') + "\r\n\r\n";
    };
    constexpr std::size_t kHeadMax =
        kHttpBuffer - tr::net::http_conn_t::kResponseRoom - kHttpHeaderRoom;
    check(http_exchange(padded(kHeadMax)).find("Content-Encoding: gzip\r\n") != std::string::npos,
          "the longest head a connection takes gets the page, its header lines whole");
    check(http_exchange(padded(kHeadMax + 1)).starts_with("HTTP/1.1 431 "),
          "a head one byte longer is refused 431");
    check(http_exchange("DELETE /api/temp HTTP/1.1\r\nConnection: close\r\n\r\n")
                  .find("Allow: GET, HEAD\r\n") != std::string::npos,
          "a method the node does not serve is refused 405, naming the ones it does");
#endif

    return g_failures;
}

}  // namespace

extern "C" void app_main(void) {
    std::printf("libtracer full node (ESP-IDF) starting\n");

    if (!platform_bring_up()) {
        std::printf("[FAIL] platform bring-up\n");
        std::printf("full_node self-proof: FAILED (1 failure)\n");
        std::exit(1);
    }

    // The node is intentionally LEAKED, never destroyed: on a device it parks
    // in the publish loop forever, and on the linux target std::exit must not
    // run destructors underneath live recv threads (a static here would).
    device_node_t& dev = *new device_node_t;
    if (!dev.bring_up()) {
        std::printf("FAIL: device node bring-up\n");
        std::exit(1);
    }
    std::printf(
        "device node up: /sensor/temp + udp listener /net/udp-server/host (port %u), one-slab "
        "recipe (pool %u slots x %u B + link source %u B)\n",
        static_cast<unsigned>(kNodePort), static_cast<unsigned>(rx_backend_slots()),
        static_cast<unsigned>(kRxSlotPayload), static_cast<unsigned>(kLinkRegion));

    int failures = run_host_probe(dev);
    // The link source's own census, AFTER the self-proof has driven real deliveries through
    // the router. Both of its bounds are injected, so both are reported:
    // a `used` near the region size means raise `kLinkRegion`, a non-zero `overflowed`
    // means raise `kLinkClasses`. Printing them is what makes the sizing above a
    // measurement rather than a guess, and it is the same discipline `rx_backend_slots()`
    // already applies to the RX region.
    std::printf("link source: %u/%u B used, %u/%u size classes, %u block(s) overflowed\n",
                static_cast<unsigned>(dev.link_src.used()), static_cast<unsigned>(kLinkRegion),
                static_cast<unsigned>(dev.link_src.classes_used()),
                static_cast<unsigned>(kLinkClasses),
                static_cast<unsigned>(dev.link_src.overflowed()));
    // The thread-stack region's census (#2288): every library thread the node brought up drew
    // its stack from `tr::mem::stack_source()`; on a chip no socket link has one (#2148), and this
    // node makes no TWAI link, so it sets the region to 0 (#3309). On an image with a region
    // (CONFIG_LIBTRACER_THREAD_STACKS above 0) a refusal there is a thread that never ran, so it
    // fails the self-proof. Elsewhere the source is the default root, whose census also counts
    // value refusals, so it is only printed.
    const tr::mem::source_stats_t stacks = tr::mem::stack_source().stats();
    std::printf("thread stacks: %u/%u B peak, %u refused\n", static_cast<unsigned>(stacks.peak),
                static_cast<unsigned>(stacks.capacity), static_cast<unsigned>(stacks.refused));
    // The default root's census (#2454): the static arena the graph's tables, the net plane's
    // records and the transport vertex's endpoint contexts are drawn from. Every object there
    // that holds a `tr::mutex_t` carries its FreeRTOS semaphore inline on a chip, so a peak
    // near the capacity means raise CONFIG_LIBTRACER_ARENA_BYTES.
    const tr::mem::source_stats_t root = tr::mem::default_root().stats();
    std::printf("default root: %u/%u B peak, %u refused\n", static_cast<unsigned>(root.peak),
                static_cast<unsigned>(root.capacity), static_cast<unsigned>(root.refused));
    const int stack_failures = tr::mem::kThreadStackArenaBytes != 0 && stacks.refused != 0 ? 1 : 0;
    if (stack_failures != 0) std::printf("FAIL: a library thread's stack was refused\n");
    failures += stack_failures;
    // The link I/O pool's census (#3093): every in-flight frame of the device's links drew from
    // `tr::mem::io_source()`. On an image with the pool (CONFIG_LIBTRACER_LINK_IO_BYTES above 0)
    // a refusal there is a frame the self-proof's traffic lost, so it fails the self-proof. At 0
    // (the default) the source is the net sub-pool, whose refusals are not link I/O's alone, so
    // it is only printed. The pool reports no capacity of its own: its bytes are the setting.
    const tr::mem::source_stats_t io = tr::mem::io_source().stats();
    std::printf("link io: %u/%u B peak, %u refused\n", static_cast<unsigned>(io.peak),
                static_cast<unsigned>(tr::mem::kLinkIoBytes), static_cast<unsigned>(io.refused));
    const int io_failures = tr::mem::kLinkIoBytes != 0 && io.refused != 0 ? 1 : 0;
    if (io_failures != 0) std::printf("FAIL: the link I/O pool refused a frame\n");
    failures += io_failures;
    std::printf("full_node self-proof: %s (%d failure%s)\n", failures == 0 ? "OK" : "FAILED",
                failures, failures == 1 ? "" : "s");

    if (!platform_is_device()) std::exit(failures == 0 ? 0 : 1);

    // Real device: park in the publish loop — every write fans out to whatever
    // remote subscribers are bound (a LAN host can dial the same listener).
    //
    // The same loop is this node's `collect()` point. A peer can create and remove connections
    // through `/net/<module>/conn`, and each removal shuts the link down and parks it (with its
    // socket, on lwIP) until a `collect()` runs: a node that never collects keeps every removed
    // link, and lwIP's few sockets run out. The wait task keeps running meanwhile, and that
    // is fine: the router brackets every frame it hands it, and `collect()` frees a parked
    // link only once no frame that could reach it is still inside. This loop's own graph
    // operations have returned by each call, which settles the in-process readers.
    //
    // It is also the WebSocket server's liveness check, timed by the application's own clock:
    // a session that has not finished its handshake or credential within the window is closed,
    // as is a served one that owes bytes and moved none. Once a second is well inside the half
    // window the check needs.
    std::uint32_t v = 23;
#if defined(CONFIG_LIBTRACER_WS_SERVER)
    const auto start = std::chrono::steady_clock::now();
#endif
    while (true) {
        (void)dev.write_sensor(v++);
        std::this_thread::sleep_for(1s);
        dev.graph.collect();
#if defined(CONFIG_LIBTRACER_WS_SERVER)
        const auto now =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - start)
                                           .count());
        constexpr std::uint64_t kWindow = tr::net::kWsAuthWindow;
        (void)dev.web.sweep(now, now > kWindow ? now - kWindow : 0);
#endif
    }
}
