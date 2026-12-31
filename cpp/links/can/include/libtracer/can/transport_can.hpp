/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * can_transport_t (increment 2 of #55) — the SocketCAN binding that drives the
 * pure framing layer (can.hpp / can_framing.hpp / can_reassembly.hpp) over a
 * real Linux CAN bus. It is a `tr::net::transport_t`: a bridge hands it a complete
 * libtracer frame via send(), the transport address-shift-fragments that frame
 * across CAN data fields (header-elided — the 29-bit CAN ID is the path, ADR-0022),
 * writes them to the wire, and on the way back reassembles the slices and delivers
 * the byte-exact frame to the registered receiver. The identity↔path map lives
 * INSIDE the transport and self-establishes from in-band `advertise` frames
 * (ADR-0030) — pure-decentralized, no gateway.
 *
 * The raw frame I/O sits behind the `can_link_t` seam so the transport is testable
 * with no kernel CAN: `socketcan_link_t` is the production `PF_CAN`/`SOCK_RAW`
 * impl, while tests pair two transports over an in-memory fake link (see
 * cpp/links/can/tests/transport_can_test.cpp). The transport itself never touches a socket.
 *
 * Concurrency mirrors transport_ws: the link's receive loop runs on the node's wait
 * module, driven by the application's thread, or on a thread of the link's own where
 * the build allows one (`%tr::net::kLinkThreads`), and feeds the bridge through the
 * registered receiver. A send holds the TX
 * lock only to reserve its slot run and emit its advertise; its data slices go out
 * unlocked on that run, which no other group in flight shares (#2262).
 */
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "libtracer/can/can.hpp"
#include "libtracer/can/can_framing.hpp"
#include "libtracer/can/can_reassembly.hpp"
#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/inline_fn.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/core/mem_sorted_map.hpp"
#include "libtracer/core/mem_string.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/platform/wait.hpp"

/**
 * @file
 * @brief The SocketCAN binding `tr::net::can_transport_t`, its raw-frame seam
 *        `can_link_t`, and the production `socketcan_link_t`.
 */

namespace tr::net {

/**
 * @brief The `endpoint` slot reserved for the in-band `advertise` control stream.
 *
 * Advertise frames ride a single CAN ID per node (`[version|node|0]`). It is the
 * numerically lowest endpoint, so on a contended bus the control stream wins
 * arbitration over the data slots and a binding's manifest reaches peers ahead of
 * the lean data frames it governs.
 */
inline constexpr std::uint16_t kCanControlEndpoint = 0;

/** @brief The first `endpoint` slot usable for header-elided data groups (control is 0). */
inline constexpr std::uint16_t kCanFirstDataEndpoint = 1;

/**
 * @brief The largest address-shift group this node can place: every data endpoint slot.
 *
 * Address-shift slicing spreads a group across CONSECUTIVE endpoint slots of one node
 * (`endpoint[base .. base+count-1]`), so a group of more slices than the data-endpoint
 * window holds can never be placed at any base — no wrap helps. DERIVED from the CAN-ID
 * field widths (`can::kEndpointMax`) minus the reserved control slot, never a chosen
 * number: the bound is the wire's, so widening `kEndpointBits` widens this with it.
 *
 * A group over this bound is refused WHOLE, before its manifest is emitted (#910) —
 * advertising `slice_count` slices and then running out of slots mid-loop leaves every
 * receiver holding a reassembly group that can never complete.
 */
inline constexpr std::size_t kCanMaxGroupSlices =
    static_cast<std::size_t>(can::kEndpointMax) - kCanFirstDataEndpoint + 1u;

/** @brief Default liveness window: a peer silent this long leaves the enumeration. */
inline constexpr std::chrono::milliseconds kCanDefaultPeerTtl{3000};

/**
 * @brief Sentinel for `transport_can_config_t::rx_ttl`: track `peer_ttl` instead.
 *
 * The RX staleness window is not an independent quantity to invent a number for
 * (the no-synthetic-limits rule): a peer that has been silent longer than
 * `peer_ttl` is already considered gone, so RX state it would have completed is
 * definitively dead by then. Left at zero, `rx_ttl` resolves to `peer_ttl`.
 */
inline constexpr std::chrono::milliseconds kCanRxTtlFromPeerTtl{0};

/**
 * @brief One raw CAN frame at the `can_link_t` seam — id + data field, no semantics.
 *
 * A mode-agnostic carrier for both a classic CAN 2.0B frame (`fd == false`,
 * `len <= 8`) and a CAN-FD frame (`fd == true`, `len` a valid DLC size up to 64).
 * The transport plane fills this in; the link lowers it to the kernel `struct
 * can_frame` / `struct canfd_frame` (or, in tests, an in-memory queue).
 */
struct can_frame_data_t {
    std::uint32_t id = 0; /**< @brief The 29-bit extended CAN identifier. */
    bool fd = false;      /**< @brief True ⇒ a CAN-FD frame; false ⇒ classic CAN 2.0. */
    std::uint8_t len = 0; /**< @brief Data-field length on the wire (post-DLC-pad for FD). */
    std::array<std::byte, tr::net::can::kCanFdMaxData>
        data{}; /**< @brief The data field; only the first @ref len bytes are live. */

    /** @brief The live data-field bytes as a read-only span. */
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
        return std::span<const std::byte>(data.data(), len);
    }
};

/**
 * @brief The largest data field a frame of this mode may declare, as a @ref
 *        can_frame_data_t::len.
 *
 * The widths themselves are the framing layer's (@ref tr::net::can::can_max_data —
 * 8 classic, 64 FD, facts of the wire rather than chosen bounds). This is only the
 * seam's adapter to them: the carrier spells its mode as a `bool` and its length as
 * a `std::uint8_t`, so the bound arrives in the same width as the field it bounds and
 * no second copy of the numbers lives here.
 */
[[nodiscard]] constexpr std::uint8_t can_max_len(bool fd) noexcept {
    return static_cast<std::uint8_t>(tr::net::can::can_max_data(
        fd ? tr::net::can::can_frame_mode_t::FD : tr::net::can::can_frame_mode_t::CLASSIC));
}

/**
 * @brief Is an inbound raw frame admissible at the @ref can_link_t seam?
 *
 * The ONE ingress admission rule, so the platform links cannot drift on which
 * frames they let through (#931). Each link decodes the three flags from its own
 * driver's representation — `socketcan_link_t` from the `CAN_EFF_FLAG` /
 * `CAN_RTR_FLAG` / `CAN_ERR_FLAG` bits of `can_id`, the ESP-IDF component's
 * `twai_link_t` from `twai_frame_t::header.ide` / `.rtr` — and the verdict is
 * decided here, once.
 *
 * The binding is header-elided: the 29-bit **extended** identifier IS the path
 * (ADR-0022), so a standard 11-bit frame carries no decodable identity. A
 * remote-transmission request carries a DLC but **no** data bytes, and an error
 * frame is a controller status report rather than bus payload — admitting either
 * hands the reassembler a slice whose length is a lie, and the flags that told it
 * apart are stripped by the time the id reaches @ref can_frame_data_t::id.
 *
 * @param extended The frame uses a 29-bit extended identifier, not 11-bit standard.
 * @param remote   The frame is a remote-transmission request (RTR).
 * @param error    The frame is a controller error/status frame, not bus traffic.
 */
[[nodiscard]] constexpr bool can_rx_admissible(bool extended, bool remote, bool error) noexcept {
    return extended && !remote && !error;
}

/**
 * @brief Is @p frame emittable at the @ref can_link_t seam?
 *
 * The egress half of the same shared rule: a declared length must fit the data
 * field the frame's mode actually has. A link that skipped it would `memcpy`
 * @ref can_frame_data_t::len bytes out of a 64-byte carrier into an 8-byte kernel
 * `struct can_frame::data` — a stack smash the seam precondition alone was
 * holding back (#931).
 */
[[nodiscard]] constexpr bool can_tx_admissible(const can_frame_data_t& frame) noexcept {
    return frame.len <= can_max_len(frame.fd);
}

/**
 * @brief The raw-frame seam between @ref can_transport_t and a physical CAN bus.
 *
 * Abstracting the socket here is what makes @ref can_transport_t testable without
 * the kernel `vcan` module: production uses @ref socketcan_link_t, tests use an
 * in-memory paired link. A link is single-owner (held by one transport) and
 * delivers inbound frames through the registered @ref rx_fn_t, which may fire on
 * an internal receive thread.
 *
 * **Two-phase lifecycle (#1186).** Construction only OPENS the link — it must not
 * begin reading. Inbound frames start flowing at @ref start, which the owner calls
 * after @ref on_receive has been registered, so there is no window in which the
 * link reads a frame with no sink to hand it to. Before this the receive thread was
 * spawned by the constructor and the ordering requirement lived only in prose, which
 * no well-behaved caller could satisfy; the two-phase shape makes it compile-checked
 * for the implementer and explicit for the owner. Egress does NOT wait on @ref start —
 * @ref write_raw is live as soon as the link is open.
 *
 * **Which frames cross the seam is the seam's own rule, not each link's.** Every
 * port of a *physical* bus gates ingress on @ref can_rx_admissible and egress on
 * @ref can_tx_admissible, so a bus-visible divergence between two ports is a
 * compile-unit-local bug rather than a design choice (#931). In-memory test links
 * are exempt by construction — their carrier cannot express RTR, an 11-bit
 * identifier, or an error flag, so the ingress rule has no input to judge, and one
 * of them injects raw fragments deliberately.
 */
class can_link_t {
   public:
    /**
     * @brief Callback invoked once per inbound raw CAN frame (may run off-thread).
     *
     * A heap-free `%tr::inline_fn_t` with two pointers of inline storage
     * (ADR-0083 §9, #1671): it holds a lambda capturing `this` or a couple of
     * references, or a plain function pointer. A larger or resource-owning
     * callable fails to compile; capture a pointer to its owner instead.
     */
    using rx_fn_t = tr::inline_fn_t<void(const can_frame_data_t&)>;

    /**
     * @brief Emit one raw CAN frame onto the bus.
     *
     * @p frame is only BORROWED for the duration of the call. An
     * implementation whose driver transmits asynchronously (queues the frame
     * pointer and formats the buffer later, possibly from a tx-done ISR —
     * e.g. ESP-IDF's `esp_driver_twai` behind the component's `twai_link_t`)
     * must copy the frame into storage the LINK owns until the driver signals
     * completion (#383; `%can_tx_pool.hpp` is that storage). A synchronous
     * link (`socketcan_link_t`: the kernel copies inside the write(2) call)
     * may use @p frame directly.
     *
     * **Called concurrently (#2262).** @ref can_transport_t calls this from every
     * thread that sends on it, at the same time, with no lock of its own held; one
     * thread's calls for one group arrive in order. An implementation must therefore
     * be safe under concurrent calls (`socketcan_link_t` and `twai_link_t` serialize
     * their submission internally) and may block on driver back-pressure.
     */
    virtual void write_raw(const can_frame_data_t& frame) = 0;

    /** @brief Register the sink for inbound raw frames; set before @ref start. */
    virtual void on_receive(rx_fn_t rx) = 0;

    /**
     * @brief Begin reading from the bus — the second phase of the lifecycle (#1186).
     *
     * Spawns whatever machinery delivers inbound frames (a receive thread, a
     * dispatch task) and is the FIRST point at which @ref rx_fn_t can fire. Call
     * it once, after @ref on_receive; a second call is a no-op, and a link that
     * failed to open stays silent rather than reporting an error — this seam has
     * no error channel, and the open-time predicate (`ok()` on the ports that have
     * one) already answers whether the link came up. Frames that arrived between
     * open and this call are not lost: the kernel socket buffer / driver queue
     * holds them until the first read.
     */
    virtual void start() = 0;

   protected:
    /** @brief Destroyed only as the class it is; `%tr::mem::poly_ptr_t` records the concrete
     *         destructor (#2022, as for `%tr::net::transport_t`). */
    ~can_link_t() = default;
};

/**
 * @brief The production `can_link_t` — a real Linux SocketCAN `PF_CAN` socket.
 *
 * Opens a `socket(PF_CAN, SOCK_RAW, CAN_RAW)`, enables CAN-FD frames
 * (`CAN_RAW_FD_FRAMES`, best-effort — a classic-only controller still works),
 * binds to the named interface (e.g. `"vcan0"`/`"can0"`); @ref start then puts the
 * socket on the node's wait module, or spawns the receive thread of the link's own
 * when it was given none, and each kernel frame becomes a
 * @ref can_frame_data_t for the registered callback. The implementation is selected by the BUILD
 * SYSTEM, not by macros: a Linux platform compiles the socketcan block's `socketcan_link.cpp`
 * (`<linux/can.h>`) as its `bus` seam; an ESP-IDF chip compiles the esp-idf platform's stub,
 * whose @ref ok is always false, and implements @ref can_link_t in its own TU (`twai_link_t`). The
 * send path is `MSG_NOSIGNAL`-equivalent (a raw CAN write cannot SIGPIPE) and serialized; the fd
 * is reset under the write lock before close on shutdown.
 *
 * **On the node's wait module** (#3384) the link owns no thread: every frame is read and
 * delivered by the application's thread inside `wait_module_t::run_once`, one frame per
 * readiness turn, as a datagram link reads. A build without link threads
 * (`%tr::net::kLinkThreads`: one bound to `reclaim_strict_t`) reads only there: that policy
 * rules out a second thread inside a dispatch frame, and a receive thread delivering while a
 * plane is torn down is one, which frees the receiver under it. There a link given no module
 * is refused at construction (@ref ok false, no socket, no thread).
 */
class socketcan_link_t final : public can_link_t {
   public:
    /**
     * @brief Open + bind a `CAN_RAW` socket on interface @p ifname — no reading yet.
     *
     * The socket is live for TX on return; reading begins at @ref start, not here (#1186).
     * @param ifname The CAN network interface name (e.g. `"vcan0"`).
     * @param recv_stack Receive-thread stack size in bytes, 0 = platform default.
     *        Non-zero right-sizes the receive thread (applied by `tr::static_thread_t` at
     *        @ref start; mirrors `net::posix_endpoint_t::start`). Ignored on the node's
     *        module, whose driver is the application's.
     * @param wait The node's wait module: the link puts its socket on it and owns no
     *        thread, and the application drives it (`wait_module_t::run_once`). Null: a
     *        thread of the link's own reads, on a build with link threads; a build without
     *        them (`%tr::net::kLinkThreads`, any build bound to `reclaim_strict_t`) refuses
     *        the link instead (@ref ok false). Must outlive the link.
     */
    explicit socketcan_link_t(std::string_view ifname, std::size_t recv_stack = 0,
                              wait_module_t* wait = nullptr);

    /** @brief Stop reading (detach from the module, or join the receive thread) and close
     *         the socket. Runs off every link callback thread. */
    ~socketcan_link_t();

    socketcan_link_t(const socketcan_link_t&) = delete;
    socketcan_link_t& operator=(const socketcan_link_t&) = delete;

    /** @brief Write one frame to the bus (classic or FD per @ref can_frame_data_t::fd). Never
     *         waits: a frame the socket has no room for is dropped, counted (@ref tx_refused). */
    void write_raw(const can_frame_data_t& frame) override;

    /** @brief How many frames the socket refused, a full send buffer included (#2252). */
    [[nodiscard]] std::uint32_t tx_refused() const noexcept {
        return tx_refused_.load(std::memory_order_relaxed);
    }

    /** @brief Register the inbound-frame sink (invoked on the module's driving thread or the
     *         receive thread). */
    void on_receive(rx_fn_t rx) override;

    /**
     * @brief Begin reading — call after @ref on_receive (#1186): attach the socket to the
     *        node's module, or spawn the receive thread.
     *
     * A no-op when the socket never opened or reading already began. Frames the kernel
     * buffered since the bind are read first, so the two-phase split loses nothing. A module
     * that refuses the socket brings the link down: it is closed, and @ref ok answers false.
     */
    void start() override;

    /** @brief True if the socket opened and bound (false on non-Linux, on any error, for a
     *         link given no wait module on a build without link threads, or once the module
     *         refused the socket at @ref start). */
    [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }

   private:
    /** @brief The receive thread's loop: `read_one` until the destructor stops it. */
    void run();
    /** @brief The static_thread_t trampoline: `run()` on the @ref socketcan_link_t @p self. */
    static void thread_entry(void* self);
    /** @brief The wait module's callback: one frame per readiness turn (@p ctx is the link). */
    static void on_ready(void* ctx, wait_source_t& self, std::uint8_t ready);
    /** @brief Read one frame with recv(2) @p flags and hand it to the sink, if it is an
     *         admissible one. Returns at once when nothing is waiting or the read timed out. */
    void read_one(int flags);
    /** @brief Count a write whose result @p n is not a whole frame. A raw CAN write takes all of
     *         a frame or none of it. */
    void count_refused(std::ptrdiff_t n) noexcept {
        if (n <= 0) tx_refused_.fetch_add(1, std::memory_order_relaxed);
    }

    int fd_ = -1;
    std::size_t recv_stack_ = 0;  // receive-thread stack hint, applied at start()
    wait_module_t* wait_;         // the node's module, or null for the receive thread
    wait_source_t src_{};         // the socket's registration on wait_
    bool attached_ = false;       // src_ is on wait_
    rx_fn_t rx_;                  // guarded by m_
    tr::mutex_t m_;               // guards rx_
    tr::mutex_t write_m_;         // serializes writes / fd teardown
    std::atomic<bool> stop_{false};
    std::atomic<std::uint32_t> tx_refused_{0};  // writes the socket did not take
    // The sync seam's thread (not std::thread): its ctor throws on failure → std::abort
    // under -fno-exceptions; static_thread_t::start returns false instead (#3256).
    static_thread_t thread_;
};

/**
 * @brief Static identity of a @ref can_transport_t node on the bus.
 *
 * Fixes the CAN-ID `version`/`node` band this transport transmits in and the
 * framing mode it slices into. @ref path is the libtracer path this node binds in
 * its outbound `advertise` manifests (the `id ↔ path` the map establishes).
 */
struct transport_can_config_t {
    std::uint8_t version = 0; /**< @brief Protocol-version prefix (discovery-layer versioning). */
    std::uint16_t node = 0;   /**< @brief This node's id (the CAN-ID `node` band). */
    tr::net::can::can_frame_mode_t mode =
        tr::net::can::can_frame_mode_t::CLASSIC; /**< @brief Classic (≤8B) or CAN-FD (≤64B) framing.
                                                  */
    std::string_view path; /**< @brief The path advertised for this node's groups —
                                borrowed for the constructor, which keeps its own copy
                                (#1780). */
    std::chrono::milliseconds peer_ttl =
        kCanDefaultPeerTtl; /**< @brief Peer liveness window (ADR-0044): a peer silent
                                 longer than this expires from the enumeration. */

    // --- ingress bounding (#912): the injected-resource / config seam ----------

    mem::block_source_t* reasm_src = nullptr; /**< @brief Where the RX tables (reassembly
                                                   groups/slices, the pending-slice queue, the
                                                   learned bindings, per-node control streams and
                                                   the peer table) and the path copy draw their
                                                   structure (#1780; was the `reasm_mr` pmr
                                                   resource). A constrained node injects a
                                                   bounded source; `nullptr` = the process net
                                                   sub-pool. Must outlive the transport. */
    std::size_t max_groups = 0; /**< @brief Live reassembly-group ceiling; `0` = unbounded
                                     (host-bounded per RFC-0006). Overflow evicts the
                                     oldest group and ticks @ref
                                     can_transport_t::dropped_groups. */
    std::size_t max_message =
        graph::config_t::kCanMaxMessageBytes; /**< @brief The longest message this link
                                                   reassembles; a longer advertised total is
                                                   refused at admission and ticks @ref
                                                   can_transport_t::dropped_groups (#2258). */
    std::size_t rx_inflight_bytes =
        graph::config_t::kCanRxInflightBytes; /**< @brief The most reassembly segment bytes
                                                   this link's open groups hold together; an
                                                   admission past it is refused (never
                                                   evicting) and ticks @ref
                                                   can_transport_t::dropped_groups (#2258). */
    std::size_t max_pending = 0; /**< @brief Ceiling on data slices parked awaiting their
                                      advertise; `0` = unbounded (host-bounded per
                                      RFC-0006). Overflow evicts the oldest parked slice
                                      and ticks `drop_stats().dropped_rx`. */
    std::chrono::milliseconds rx_ttl =
        kCanRxTtlFromPeerTtl; /**< @brief RX staleness window: a parked slice or an
                                   incomplete reassembly group untouched this long is
                                   reclaimed, because a lost advertise/data slice would
                                   otherwise pin it forever. `0` = track `peer_ttl`
                                   (@ref kCanRxTtlFromPeerTtl); if `peer_ttl` is itself
                                   `0` the window stays `0`, which retains only what
                                   arrived this instant — the same reading the peer
                                   enumeration gives that value, never "disabled".
                                   Unlike the count caps this is ALWAYS live — the
                                   age-out is the bound that holds under the shipped
                                   default config. */
    mem::mem_backend_t* rx_backend =
        nullptr; /**< @brief The byte seam each reassembled message is drawn from: ONE
                    segment of the advertised total per group, drawn when the group is
                    admitted, that every slice is copied into (#2258). The segment is the
                    message plus one presence bit per slice, `total + ceil(count / 8)` bytes:
                    size a class pool one class above the largest message. `nullptr` = the process
                    net sub-pool
                      (`mem::net_backend()`; the static arena on an MCU build, not the
                    heap). A constrained node injects a bounded backend (`mem::pool_t`)
                    so ingress exhaustion is a by-value refusal on the RX thread
                    instead of a reach into the global heap; a refusal drops the whole
                    group and ticks @ref can_transport_t::dropped_groups. Must outlive the
                    transport — the segments it hands out are released by it. Companion
                    to @ref reasm_src — that one bounds the reassembly STRUCTURE, this
                    one the slice BYTES. */
};

/**
 * @brief The test-only door @ref can_transport_t befriends (#2262): it reads how often a
 *        send parked at the lap fence.
 *
 * Declared here and never defined by the library: only `cpp/links/can/tests/transport_can_test.cpp`
 * defines it. It is not part of the API; code outside the test suite must not define it.
 */
struct can_transport_test_door_t;

/**
 * @brief A `transport_t` over Linux SocketCAN — header-elided, self-establishing.
 *
 * Wires the increment-1 framing to a live bus. **Egress** (@ref send): the frame
 * is address-shift-fragmented into the CAN data fields @ref tr::net::can::can_frame_at
 * defines, cut straight from the caller's span or spans (no payload copy, #2679), an in-band @ref
 * tr::net::can::advertise_t manifest (carrying the slice count and exact total length) is emitted
 * on the control ID, then the lean id-matched data frames follow — CAN-FD windows DLC-padded up to
 * a legal size.
 * **Ingress** (the link's receive thread): advertise frames populate the dynamic
 * identity↔path map; data frames are reassembled by @ref
 * can_reassembly_t keyed by `(node, base-endpoint) + slice-index`,
 * trimmed back to the advertised total (undoing FD padding), and delivered
 * byte-exact to the receiver. The map is rebuilt purely from advertise frames, so
 * a rejoining node self-heals with no coordinator (ADR-0030). The base endpoint
 * RECURS — the 12-bit space wraps — so that key is only unambiguous because a
 * fresh advertise retires every binding whose endpoint run it overlaps, and the
 * group each was feeding with it (#909, `invalidate_overlapping`).
 *
 * **Bus capability (ADR-0044).** The bus reaches many peers over one wire, so the
 * transport also implements @ref bus_link_t — statelessly, from live traffic:
 *  - a last-heard table (one entry per DISTINCT node id ever heard — like the
 *    identity↔path map, it grows with the bus population, structurally bounded
 *    by the 13-bit node-id space, never per-request/per-frame; memory policy is
 *    the host's) is refreshed by every valid same-version frame another node
 *    emits, seeded by the **hello** advertise (`slice_count == 0`) a node sends
 *    at join; a peer silent longer than `peer_ttl` expires from view;
 *  - @ref enumerate_peers synthesizes the currently-audible peer names —
 *    `n<node-id>` (decimal, no leading zeros): deterministic and collision-safe
 *    within the bus, since the structured CAN ID makes node ids unique per bus;
 *  - @ref peer_link resolves such a name to a per-peer DIRECTED endpoint whose
 *    `send` stamps the group's advertise with `target_node`, so on the broadcast
 *    medium only the addressed peer reassembles and delivers it;
 *  - @ref set_peer_receiver tags each delivered frame with the SENDER's peer
 *    name (derived from the CAN ID), which the FWD router uses as the hop's
 *    inbound NAME — replies route back per-peer with no per-request state.
 * No peer ever creates a vertex or any other graph state (ADR-0044 §1).
 */
class can_transport_t final : public transport_t, public bus_link_t {
   public:
    /**
     * @brief Bind this transport to raw link @p link with node identity @p config.
     *
     * Drives the link's two-phase lifecycle (#1186) on the owner's behalf:
     * registers the receiver, THEN calls @ref can_link_t::start. A caller that
     * hands its link here must not have started it.
     * Exhaustion of the RX source while copying the path is a sizing bug and aborts
     * (`%tr::mem::exhausted_at_init`, ADR-0083): this is a setup call.
     *
     * @param link   The owned raw-frame link (a @ref socketcan_link_t in production),
     *               open but not yet started — made with `%tr::mem::make_poly` (#1780).
     * @param config This node's version/node/mode/path identity on the bus.
     */
    can_transport_t(mem::poly_ptr_t<can_link_t> link, const transport_can_config_t& config);

    /**
     * @brief Detach the receiver and release the link (stopping its receive thread).
     *
     * Does not wait for a sender: the owner quiesces them first.
     *
     * @pre No send of the owner's into this transport remains: the owner has shut it down and
     *      destroys it only where no send can still be on its way in, per the
     *      @ref transport_t::shut_down contract. The receive thread may still run until the
     *      destructor releases the link, and a delivery on it may still be sending (a router
     *      answering the frame it got); the destructor detaches the receivers, releases the
     *      link, which waits that delivery out, and only then checks, in a build with asserts
     *      on, that no group is still being sent (#2403, #2783).
     */
    ~can_transport_t();

    /** @brief See @ref transport_t::shut_down. */
    void shut_down() override;

    can_transport_t(const can_transport_t&) = delete;
    can_transport_t& operator=(const can_transport_t&) = delete;

    /**
     * @brief Fragment @p frame across CAN frames and emit it (advertise + data).
     *
     * Empty frames are dropped. Thread-safe, with a per-group guarantee rather than a
     * per-transport one (#2262): the group's advertise is emitted whole, and its data
     * slices follow in index order on a run of slice ids no other group in flight
     * shares. Slices of concurrent sends may interleave on the bus, each on its own run,
     * so the receiver never mixes them; a send never waits out another's driver
     * back-pressure, except at a wrap of the endpoint allocator, which waits until no group is in
     * flight.
     * @param frame A complete libtracer frame (a ROUTER-wrapped TLV's bytes).
     */
    void send(std::span<const std::byte> frame) override;

    /**
     * @brief Scatter-gather send (#2679): fragment the concatenation of @p iov exactly as the
     *        span @ref send fragments one span, cutting each slice straight from the caller's
     *        spans with no gather.
     *
     * A slice may draw its bytes from several spans; the wire is byte for byte the span
     * send's. Nothing is allocated and no payload is copied beyond the CAN frame record's own
     * fill, because every slice is written inside this call. Same thread-safety and drop
     * contract as the span form.
     * @param iov The spans to emit, in order, as a single libtracer frame.
     */
    void send(std::span<const std::span<const std::byte>> iov) override;

    /**
     * @brief Look up a learned `id ↔ path` binding by its base CAN ID (test/introspection hook).
     * @param base_can_id The advertised group's base 29-bit CAN ID.
     * @param path_out    Where the binding's path is copied (truncated to fit; #1780: no
     *                    owning string crosses the API). Empty = the path is not read.
     * @return The learned @ref tr::net::can::advertise_t — its `path` views @p path_out —
     *         or `std::nullopt` if unknown.
     */
    [[nodiscard]] std::optional<can::advertise_t> learned_binding(
        std::uint32_t base_can_id, std::span<char> path_out = {}) const;

    // --- drop counters (#912) — the sibling-transport convention -----------------

    /**
     * @brief Reassembled groups dropped because they completed inside the
     *        sink-install window — the transport existed (link receiving, RX
     *        callback registered) but no receiver sink was installed yet
     *        (#1103, ADR-0081 §4).
     *
     * `transport_vertex_t::make_connection` constructs the link, then registers
     * the connection vertex, and only then wires the receiver via
     * `fwd_router_t::add_child`. A bus needs no provocation to fill that span:
     * any bystander traffic already on the wire lands in it. CAN is ADR-0081's
     * drop arm because neither escape exists — the bus has no per-peer flow
     * control to hold bytes in, and withholding the RX callback would starve the
     * liveness bookkeeping it drives (`last_heard`, the pending/reassembly
     * sweeps); parking the group inside the library is banned outright. So a
     * group that completes while both receiver slots are empty is dropped at the
     * delivery seam and counted HERE — a distinctly named cause, never folded
     * into `drop_stats().dropped_rx` or @ref dropped_groups and never silent. Counts
     * GROUPS. A deployment that sees it moving is watching the sink-install
     * window, not guessing.
     */
    [[nodiscard]] std::uint64_t dropped_presink() const noexcept {
        return dropped_presink_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Inbound data slices refused because the binding they resolved to
     *        predates the producer's current endpoint-allocator lap — the WELD,
     *        counted (#1011).
     *
     * The retire-on-re-issue rule (#909) fires only on OVERLAP, so a binding whose
     * endpoint run a later advertise merely skipped over survives. Data slices whose
     * own advertise was lost on the bus then resolve first-match to that survivor,
     * fill the indices its lost slices left empty, and complete its stale group: two
     * unrelated payloads welded into one frame, trimmed to the length the STALE
     * manifest promised, and delivered upstream as valid. Silent, and the size the
     * receiver expected.
     *
     * The lap is what makes it decidable without spending endpoint bits (ADR-0077's
     * option 1, still declined): `alloc_base` issues strictly ascending bases and
     * wraps to @ref kCanFirstDataEndpoint, so an advertise whose base does not exceed
     * the last one seen from that node is proof the producer's allocator came round.
     * Every binding of that node then belongs to a PRIOR lap, and a slice resolving to
     * one is refused rather than welded: the group is discarded (ticking @ref
     * dropped_groups, as every other pre-delivery reclamation does) and the slice is
     * counted HERE.
     *
     * Counts SLICES, like `drop_stats().dropped_rx` — one per refused slice, not one per group.
     * A distinctly named cause, never folded into `drop_stats().dropped_rx` (which is
     * backpressure and age-out) and never silent: a deployment that sees this moving
     * is watching lost advertises on a lapping bus, not guessing.
     */
    [[nodiscard]] std::uint64_t dropped_stale_binding() const noexcept {
        return dropped_stale_binding_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Advertises that bound nothing because the link's learned-binding table was at
     *        `%graph::config_t::kCanLearnedBindings` (#2203).
     *
     * The table is bounded per link and never evicts: an advertise that would add a binding
     * past the cap is refused here, its data slices then park and age out like any slice
     * whose advertise was lost. A re-issue that retires overlapping bindings first, or
     * rewrites its own slot, never reaches the cap. Counts ADVERTISES, one per refusal. A
     * distinctly named cause, never folded into `drop_stats().dropped_rx`, and a moving count means
     * the build's cap is smaller than the bus this link hears.
     */
    [[nodiscard]] std::uint64_t dropped_binding_cap() const noexcept {
        return dropped_binding_cap_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Reassembly groups lost before delivery — a refused admission, a `max_groups`
     *        eviction, an `rx_ttl` age-out, or a base-endpoint run being re-bound (#909).
     *
     * A refused admission is an advertise whose total length its slice count cannot carry,
     * or whose one segment @ref transport_can_config_t::rx_backend refused (#2258): the
     * receiver pays for what its peer announces, out of its own store, and says so here.
     *
     * The third form is the wraparound one: the 12-bit endpoint space recurs, so a
     * fresh advertise over a run that a stale binding still claims retires that
     * binding and the group it was feeding. That group can never complete (nothing
     * resolves to it again) and its slices must not merge into the fresh group, so
     * it is reclaimed here rather than aged out — one counter for "a group's
     * buffered slices were reclaimed before delivery", whatever forced it.
     *
     * The accessor the reassembly buffer's own counter never had: it is private
     * state on the RX thread, so this reads it under the ingress lock.
     */
    [[nodiscard]] std::uint64_t dropped_groups() const;

    /** @brief Data slices currently parked awaiting their advertise (introspection). */
    [[nodiscard]] std::size_t pending_slices() const;

    /**
     * @brief This link's shed-frame counters (#932, #2482).
     *
     * `dropped_rx` ticks once per parked data slice reclaimed because
     * @ref transport_can_config_t::max_pending was reached or it aged past `rx_ttl`, and once
     * per inbound slice its group could not take: no group admitted (its advertise was refused
     * or lost), or a data field shorter than its place (#911, #2258). It counts SLICES; a group
     * reclaimed as a unit is @ref dropped_groups, which the refusal also ticks.
     *
     * `dropped_tx` ticks when a `send` cannot own its bytes (backpressure), when the payload
     * splits into no window at all, when the group needs more consecutive endpoint slots than
     * @ref kCanMaxGroupSlices (refused WHOLE, before any manifest goes out, #910), and when the
     * group's advertise manifest cannot be encoded.
     *
     * `malformed_rx` is always zero, and the tally has no word for it: this bus has no
     * framing-desync class. An ingress slice is either owned and reassembled or shed into
     * `dropped_rx`.
     */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        return drops_.snapshot();
    }

    // --- the bus capability (ADR-0044) ------------------------------------------

    /** @brief This link IS a bus — expose the @ref bus_link_t facet. */
    [[nodiscard]] bus_link_t* bus() override { return this; }

    /**
     * @brief Visit the peers currently audible on the bus, as `n<node-id>` names.
     *
     * Synthesized on the fly from the last-heard table — a snapshot of live
     * traffic, never stored graph structure (ADR-0044 §1). Entries older than the
     * configured `peer_ttl` are skipped.
     * @note @p visit runs under the table lock; it must not re-enter this link.
     */
    void enumerate_peers(const peer_visitor_t& visit) const override;

    /**
     * @brief Resolve `n<node-id>` to this bus's directed endpoint for that peer.
     * @retval nullptr @p peer is not a canonical peer name, or the peer expired.
     */
    [[nodiscard]] transport_t* peer_link(std::string_view peer) override;

    /**
     * @brief Resolve a peer HANDLE to its directed endpoint by the node id it holds (#2237).
     *
     * The table lookup @ref peer_link runs once it has parsed the name, so a remote
     * subscriber's delivery renders and compares no name. Answers what @ref peer_link answers
     * for `peer_name(peer)`, liveness included.
     * @retval nullptr @p peer is invalid, carries a generation other than
     *         @ref kAnnouncedPeerGeneration, lies past `%can::kNodeMax`, or its node expired.
     */
    [[nodiscard]] transport_t* peer_link_of(peer_handle_t peer) override;

    /**
     * @brief Resolve an inbound handle back to its `n<node-id>` peer name (#1294).
     *
     * The handle's index IS the bus node id and the name is a pure function of it, so this
     * is `format_peer_name` and nothing else — no table lookup, no lock, no liveness check
     * (an announce-census peer has no session whose liveness could be asked about, which is
     * exactly why the generation is the constant `kAnnouncedPeerGeneration`). A handle at any
     * other generation, or past `%can::kNodeMax`, is not one this bus mints and names nothing.
     */
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer,
                                             std::span<char> scratch) const override;

    /**
     * @brief The generation every CAN peer handle carries (#1294).
     *
     * An announce-census bus learns of a peer from another node's traffic and has no
     * accept/depart closure at all (RFC-0009 §D.5), so there is no tenancy for a generation
     * to count: the node id alone IS the identity, and it is immune to the slot-reuse
     * confusion a positional kind's generation exists to catch. It stays a non-zero
     * constant so the handle is always @ref peer_handle_t::valid, per the seam's
     * no-null-arm rule.
     */
    static constexpr std::uint32_t kAnnouncedPeerGeneration = 1;

    /** @brief True — the CAN bus reassembles into ropes and delivers them as-is. */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

   private:
    // A directed per-peer sending endpoint (what peer_link returns): send() emits a
    // group whose advertise carries `target_node`, so only that peer delivers it.
    // Owned by its peer-table entry, whose map node never moves (insert-only table),
    // so a pointer handed out by peer_link stays valid for the transport's life.
    class peer_endpoint_t final : public transport_t {
       public:
        void send(std::span<const std::byte> frame) override;
        void send(std::span<const std::span<const std::byte>> iov) override;
        // Ingress is the owning transport's (its peer-named slot); the inherited
        // receiver slot of this directed facade is never delivered to.

        /** @brief The owning bus's snapshot (#932): a directed facade counts into the
         *         link's own counters, so it reports them rather than a fabricated zero. */
        [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
            return owner_ == nullptr ? transport_drop_stats_t{} : owner_->drop_stats();
        }

       private:
        friend class can_transport_t;
        can_transport_t* owner_ = nullptr;
        std::atomic<std::uint16_t> node_{0};
    };

    // One entry of the last-heard peer table (ADR-0044), keyed by node id. Entries
    // are INSERT-ONLY (unlike learned_, which retires overlapping runs — #909; this
    // table is keyed by node, and a node id never aliases): expiry hides an
    // entry from enumeration/resolution but never frees it, so the endpoint
    // facades peer_link hands out stay pointer-stable for the transport's life
    // (each entry is its own block, which never moves). Growth is one entry per DISTINCT node id
    // ever heard — structurally bounded by the 13-bit id space, never per-frame.
    struct peer_entry_t {
        std::chrono::steady_clock::time_point last_heard{};
        peer_endpoint_t endpoint;
    };

    // --- ingress (runs on the link's receive thread) ---
    void on_rx(const can_frame_data_t& frame);
    // `carrier_id` is the CAN ID of the control frame the advertise rode in on.
    void learn_advertise(const can::advertise_t& adv,
                         std::uint32_t carrier_id);  // requires rx_m_ held
    struct node_rx_t;
    node_rx_t* node_rx(std::uint16_t node) noexcept;  // requires rx_m_ held; null = refused
    // Retire every same-node binding whose endpoint run overlaps the one a fresh
    // advertise claims, and discard the reassembly group each was feeding (#909).
    // The 12-bit endpoint space wraps, so a base RECURS; without this a stale run
    // shadows the live binding in the process_data lookup and a recurring key merges
    // stale slices into the fresh group. Holds the invariant "one binding per slot,
    // and a group lives exactly as long as the binding that feeds it". Returns whether a
    // binding under the fresh run's own id was kept, to be rewritten in place.
    bool invalidate_overlapping(const can::can_id_fields_t& base,
                                std::uint16_t slice_count);  // requires rx_m_ held
    // Mark every binding of `node` as belonging to a prior lap — the producer's
    // endpoint allocator has come round (#1011). Runs only on a detected lap; it is the
    // one walk of the whole binding table, where invalidate_overlapping and process_data
    // touch only the entries around one run (#2049).
    void mark_prior_lap(std::uint16_t node);           // requires rx_m_ held
    void process_data(const can_frame_data_t& frame);  // requires rx_m_ held
    void park_pending(const can_frame_data_t& frame);  // requires rx_m_ held
    void expire_pending();                             // requires rx_m_ held
    void deliver(std::uint16_t src_node, tr::view::rope_t frame);
    // Refresh/insert into the last-heard table, using the frame's arrival stamp.
    void touch_peer(std::uint16_t node, std::chrono::steady_clock::time_point now);

    // --- egress helpers ---
    // RESERVE the group's run of consecutive endpoint slots (#910). Fallible on
    // purpose: a group over kCanMaxGroupSlices fits at no base, and the caller must
    // learn that BEFORE it advertises a slice_count it cannot deliver.
    // At a wrap it waits on `lock` (tx_m_, held) until no group of the lap is in flight (#2262).
    std::optional<std::uint16_t> alloc_base(std::size_t slice_count,
                                            std::unique_lock<tr::mutex_t>& lock);
    // Slices adv's 18-byte header and cfg_.path (in place, never copied — this node only
    // ever advertises its OWN path, so adv.path is left empty) into CLASSIC windows.
    void emit_advertise(const can::advertise_t& adv);  // requires tx_m_ held
    // Cuts `parts`, in order, into windows of at most `step` bytes, a window free to straddle
    // a join, and writes window i on endpoint `fields.endpoint + i * stride` (#2679). The
    // one cursor both the advertise (stride 0, the control id) and the data slices use.
    void emit_windows(std::span<const std::span<const std::byte>> parts,
                      const can::can_id_fields_t& fields, std::size_t stride, std::size_t step,
                      bool fd);
    void send_impl(std::span<const std::span<const std::byte>> iov, std::uint16_t target);
    void emit_hello();  // the join-time presence advertise (slice_count == 0)

    /** @brief The store every RX table below is drawn from (`cfg.reasm_src`, resolved). */
    [[nodiscard]] static mem::block_source_t& rx_source(const transport_can_config_t& c) noexcept {
        return c.reasm_src != nullptr ? *c.reasm_src : mem::net_source();
    }

    mem::poly_ptr_t<can_link_t> link_;
    transport_can_config_t cfg_;  // cfg_.path views path_
    mem::string_t path_;          // this node's advertised path, owned

    // egress
    // Serializes the reservation and the advertise, never the data slices (#2262).
    tr::mutex_t tx_m_;
    std::uint16_t next_base_ = kCanFirstDataEndpoint;
    // Groups advertised whose last slice is not out yet; guarded by tx_m_. A wrap of
    // next_base_ waits on tx_drained_ for this to reach zero, so no slice id is re-issued
    // while its group is still being sent.
    std::size_t tx_in_flight_ = 0;
    tr::condvar_t tx_drained_;

    // ingress. A learned binding remembers whether its group is for THIS node —
    // a directed group addressed elsewhere is consumed but never reassembled.
    struct binding_t {
        can::advertise_t adv;  // adv.path views `path`
        mem::string_t path;    // the advertised path, owned (#1780)
        bool deliver = true;
        // True once the producer's endpoint allocator has come round past this
        // binding: it was learned in a PRIOR lap, so no advertise of the current lap
        // stands behind it and a slice resolving to it would be welded (#1011).
        // Set by mark_prior_lap; cleared only on the fresh binding, right after the lap
        // sweep that may have marked it, so the only exit from a prior lap is being replaced.
        // Costs ZERO bytes: it lands in the tail padding `bool deliver` already had.
        bool prior_lap = false;
    };
    /**
     * @brief Per-remote-node receive state: its advertise byte stream, and the base
     *        endpoint of the last advertise it was seen to place.
     *
     * One map instead of two. The lap test needs a single `std::uint16_t` per node and
     * the control-stream buffer is already keyed by exactly that — a second map would
     * have cost a whole entry to carry two bytes on a target where the RX buffers are
     * injected precisely because the heap is scarce.
     */
    struct node_rx_t {
        /** @brief Draw the control stream from @p src (the transport's RX store). */
        explicit node_rx_t(mem::block_source_t& src) noexcept : control(src) {}
        mem::bytes_t control; /**< @brief Accumulated advertise byte stream. */
        // The base endpoint of the most recent advertise learned from this node.
        // `alloc_base` issues strictly ascending bases and wraps to
        // kCanFirstDataEndpoint, so a fresh base that does not EXCEED this one is proof
        // the producer's allocator lapped. Starts at the control slot (0), which no
        // conforming data advertise can claim, so a node's first advertise never reads
        // as a lap.
        std::uint16_t last_base = kCanControlEndpoint;
    };
    /**
     * @brief One data slice parked until its advertise lands, with the stamp that
     *        lets it age out.
     *
     * A parked slice whose advertise never lands must not live forever, and the raw
     * frame alone carries no arrival time to decide that on.
     */
    struct pending_slice_t {
        can_frame_data_t frame{};                        /**< @brief The parked raw frame. */
        std::chrono::steady_clock::time_point arrived{}; /**< @brief When it was parked. */
    };

    tr::mutex_t rx_m_;        // guards the map + buffers
    can_reassembly_t reasm_;  // data-slice reassembly
    // base CAN ID -> binding. NOT insert-only: a fresh advertise retires every
    // same-node entry whose endpoint run it overlaps (#909), which is what keeps a
    // recurring base from claiming two bindings at once. Growth is otherwise one
    // entry per distinct base a node advertises, structurally bounded by the 12-bit
    // endpoint space per node.
    mem::sorted_map_t<std::uint32_t, binding_t> learned_;
    // node id -> its advertise byte stream + last advertised base (the lap witness).
    // Growth is one entry per distinct node heard, bounded by the 13-bit node space.
    mem::sorted_map_t<std::uint16_t, node_rx_t> nodes_;
    // Data slices awaiting their advertise. Drawn from the injected resource (the
    // RX thread must not reach the global heap), bounded in COUNT by max_pending
    // and in AGE by rx_ttl; append-ordered, so both the stale prefix and the
    // evict-oldest end are the front.
    mem::block_array_t<pending_slice_t> pending_;
    std::chrono::steady_clock::time_point rx_now_{};  // current frame's arrival stamp
    // Where each admitted group's one segment is drawn (cfg_.rx_backend, resolved to the
    // process net sub-pool once in the constructor).
    mem::mem_backend_t* rx_backend_ = nullptr;

    /** @brief Shed-frame counters (#912, #1103, #1011, #2482), written on the RX/TX threads,
     *         read by anyone. No `malformed_rx` word: this bus has no such class. */
    drop_tally_t<drop_classes_t{.malformed_rx = false}> drops_;
    // Parks at the lap fence; read only by the test door below (#2262), never a metric.
    std::atomic<std::size_t> tx_fence_waits_{0};
    friend struct can_transport_test_door_t;  // test-only: reads tx_fence_waits_.
    std::atomic<std::size_t> dropped_presink_{0};
    std::atomic<std::size_t> dropped_stale_binding_{0};
    std::atomic<std::size_t> dropped_binding_cap_{0};

    // the last-heard peer table (ADR-0044) — node id -> entry, insert-only. Each entry
    // is its own block (drawn from the RX store, freed with the transport) because
    // `peer_link` hands out a pointer to its endpoint that must never move.
    mutable tr::mutex_t peers_m_;
    mem::sorted_map_t<std::uint16_t, peer_entry_t*> peers_;

    // Inbound delivery goes through the inherited peer-named slot (bus_link_t::
    // peer_rx_) — the ONE tier-select mechanism; no transport-local receivers.
};

/**
 * @brief The ready-to-register `can` transport factory — how the CAN module plugs
 *        into the ADR-0027 connection-vertex catalog.
 *
 * Register at setup: `net.register_transport_type("can", can_transport_factory())`
 * plus `net.register_module("can", "can", conn_role_t::DIAL)`, which mints the module's
 * creator endpoint. A subsequent `write /net/can/conn <- SPEC{name, config{kind = "can", …}}`
 * then constructs a @ref can_transport_t over a production @ref socketcan_link_t and
 * the connection vertex owns it. Per the ADR-0043 §5 leanness ruling, every
 * CAN-private key is parsed HERE from the raw config SETTINGS TLV — nothing lands
 * in the shared `conn_settings_t`:
 *  - `ifname` (NAME, required) — the SocketCAN interface (e.g. `"can0"`, `"vcan0"`);
 *  - `node` (VALUE u16, required) — this node's id in the structured 29-bit ID;
 *  - `version` (VALUE u8) — the protocol-version prefix (default 0);
 *  - `fd` (VALUE u8) — non-zero selects CAN-FD framing (default classic);
 *  - `path` (NAME) — the identity path advertised for this node's groups;
 *  - `peer_ttl_ms` (VALUE u32) — the ADR-0044 peer liveness window;
 *  - `max_groups` (VALUE u32) — the live reassembly-group ceiling (0 = unbounded,
 *    host-bounded per RFC-0006); this is what makes the reassembly buffer's
 *    evict-oldest seam reachable in production at all (#912);
 *  - `max_pending` (VALUE u32) — the ceiling on data slices parked awaiting their
 *    advertise (0 = unbounded, host-bounded per RFC-0006);
 *  - `rx_ttl_ms` (VALUE u32) — the RX staleness window (0 = track `peer_ttl_ms`).
 * A missing/invalid `ifname` or `node` fails with `TYPE_MISMATCH`; a socket that
 * cannot bind (no kernel CAN / non-Linux stub) fails with `TRANSPORT_DOWN` — the
 * TRANSIENT status, because the address resolved and it was the link that did not
 * come up (#929). The role the module declares is ignored — a bus has no dial/listen
 * asymmetry, which is why one `can` module serves it.
 *
 * @note **Register it with the TRAITS-LESS overload — never `self_heal_dial`** (RFC-0014
 *       §4 S5, #1548). The built-in point-to-point kinds `udp`/`tcp`/`ws` were flipped onto
 *       the liveness engine; `can` and every other BUS kind deliberately stay on the eager
 *       default, and not because nobody got to them. The engine constructs no socket at
 *       creation, so the router's bus-facet wiring — `bus_of(*link)` at
 *       `fwd_router_t::add_child`, the one moment the facet is looked for — would see the
 *       engine (whose `bus()` is null by construction) instead of the CAN link, and the
 *       connection's ADR-0044 peer listing and per-peer return routes would be dead for the
 *       vertex's whole life. The dial/listen asymmetry the engine's state machine is built
 *       on does not exist here either: there is nothing to re-dial on a bus.
 *
 * @param reasm_src Where every constructed transport's RX tables draw their
 *                 structure (@ref transport_can_config_t::reasm_src) — the injection
 *                 point the config TLV cannot carry (a source is a pointer, not a wire
 *                 value). `nullptr` = the process net sub-pool. Must outlive every
 *                 transport built here. The link objects themselves are drawn from the
 *                 receiving vertex's store (the factory's third argument).
 * @param rx_backend Where every constructed transport COPIES an inbound data slice's
 *                 bytes (@ref transport_can_config_t::rx_backend). Injected here for
 *                 the same reason as @p reasm_src — a backend is a pointer, not a wire
 *                 value — so the seam is reachable from production registration and
 *                 not only from a unit test. `nullptr` = the process net sub-pool (the static arena
 * on an MCU build, not the heap). Must outlive every transport built here.
 * @param wait The node's wait module, handed to every link built here (@ref socketcan_link_t):
 *                 the application's thread reads the bus. `nullptr` = each link reads on a
 *                 thread of its own; on a build without link threads (`%tr::net::kLinkThreads`)
 *                 the connection is refused `TRANSPORT_DOWN` instead. Must outlive every
 *                 transport built here.
 * @return The factory functor for @ref transport_vertex_t::register_transport_type.
 */
[[nodiscard]] transport_factory_t can_transport_factory(mem::block_source_t* reasm_src = nullptr,
                                                        mem::mem_backend_t* rx_backend = nullptr,
                                                        wait_module_t* wait = nullptr);

}  // namespace tr::net
