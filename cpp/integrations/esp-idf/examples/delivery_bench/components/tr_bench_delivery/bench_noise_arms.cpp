/**
 * @file
 * @brief The Noise link arms (#2064): what one frame costs inside a
 *        `Noise_NNpsk0_25519_ChaChaPoly_SHA256` session, sender's seal to the receiver's
 *        delivery, what the UDP carrier over lwIP's loopback adds to it, and what one handshake
 *        costs, on the chip.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every row is a pair of links in this one image: a DIAL link, the initiator, and a LISTEN
 * link, the responder, as in the `noise_link` concept example. The crypto is the build's
 * backend, PSA over ESP-IDF's mbedTLS (`CONFIG_LIBTRACER_NOISE_CRYPTO_PSA`); the bench gives no
 * clock to the links, and every deadline is configured as 0 (never due), so nothing is
 * retransmitted while it runs. Three carriers make three row families:
 *
 *  - **`noise-frame-*`: the Noise link alone.** Two `noise_link_t` over an in-memory carrier
 *    (@ref mem_carrier_t): a send copies the datagram into the other end's one-datagram inbox
 *    and the bench delivers it from there, so the row is the link's own per-frame work (its
 *    lock, the `memory.io` draw, the seal, the open in place and the delivery) and nothing of
 *    a socket stack.
 *  - **`udp-frame-*`: the carrier alone.** Two plain `udp_transport_t` talking over 127.0.0.1
 *    through lwIP's loopback interface, with no Noise: `sendto`, the tcpip task's loopback
 *    poll, the wait module's wake and `recvmsg`.
 *  - **`noise-udp-frame-*`: both.** Two `noise_link_t` over `udp_transport_t` on the same
 *    loopback, as a node runs them. It reconciles with the other two: `noise-udp-frame` is
 *    `noise-frame` plus `udp-frame`, within the run's noise floor.
 *
 * The UDP rows put their sockets on one `wait_module_t` that this file drives from the calling
 * task with `run_once`, so no library thread runs and every callback (the responder's
 * handshake step, a receive, a delivery) runs on the caller's task.
 *
 * **Per frame.** One sample is one frame from `send` on the DIAL link through the carrier to
 * the LISTEN link's delivery into its receiver, where the second cycle-counter read is taken.
 * The frame is a VALUE TLV whose payload is the row's payload size; the wire figure is the
 * datagram, that frame plus, on a Noise row, the 25 bytes of type, nonce and tag. Each row runs
 * on a fresh pair: on a Noise row one untimed handshake; then one request echoed back as the
 * reply (so a Noise session is acknowledged and the link is `UP`, and a LISTEN UDP link has
 * learnt its peer), then untimed warm frames and the timed ones. A row is REFUSED unless the
 * handshake completed, the echo came back byte for byte, every frame was delivered exactly
 * once with the bytes sent, and neither Noise link counted a refused handshake or a failed
 * decrypt.
 *
 * **Handshake.** One sample runs from `dial` on a fresh Noise-over-UDP pair (the initiator's
 * ephemeral key and first message) until the initiator holds the session after the second
 * message, by which point the responder already holds its own transport keys. Each sample's
 * pair is then checked by one request echoed back byte for byte, untimed; a pair that fails it
 * refuses the row.
 *
 * **Per stage (the UDP rows).** On `udp-frame-*` and `noise-udp-frame-*` the bench also splits
 * each frame at four points lwIP and the frame's own path give it, with no library change: the
 * LISTEN socket's UDP pcb receive callback (the tcpip task handing the datagram to the socket,
 * after the loopback queue, the tcpip task's poll, `ip_input` and `udp_input`), entry to and
 * return from the socket's netconn event callback (lwIP's own event callback and the wait
 * module's mark and ring, chained after it), and the return of the DIAL side's `send`. The two
 * lwIP callbacks are wrapped from this file, under lwIP's core, once a row's pair is up; each
 * wrapper reads the cycle counter and calls what it replaced. Each stage's figure is the best of
 * the rounds' p50, so the stages do not add up exactly to the row's p50. A frame whose tcpip
 * work ran after `send` returned (the app then waits on the doorbell) is counted; its
 * event-to-return stage is 0 and its last stage runs from the event's return.
 *
 * Each figure is the best p50 and p99 of the rounds (contamination is one-sided); the frame
 * rows alternate within a round, and the 64 B Noise row is repeated as an A/A row whose
 * distance from the first is the run's noise floor. The cycle counter is read in this file
 * only. The links, their hosts, the in-memory wire and the wait module are in static storage,
 * off the caller's stack (tr_bench_delivery.h); the X25519 steps run on the caller's stack.
 */

#include <algorithm>
#include <cinttypes>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <span>
#include <string_view>
#include <vector>

#include "esp_cpu.h"
#include "esp_idf_version.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "tr_bench_table.hpp"

#if CONFIG_LIBTRACER_NOISE_CRYPTO_PSA
#include <atomic>

#include "esp_netif.h"
#include "lwip/api.h"
#include "lwip/priv/tcpip_priv.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"
#include "lwip/udp.h"
// lwIP declares its socket record's accessor outside the header's C-linkage block; what that
// header includes is included above, so the block below gives its own declarations C linkage.
extern "C" {
#include "lwip/priv/sockets_priv.h"
}
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "psa/crypto.h"
#endif

namespace {

/** @brief Timed frames per row per round. */
constexpr std::size_t kIters = 2000;
/** @brief Untimed frames before the timed ones. */
constexpr std::size_t kWarm = 200;
/** @brief Timed handshakes per round. */
constexpr std::size_t kHandshakes = 20;
/** @brief Rounds; each figure is the best of them (contamination is one-sided). */
constexpr int kRounds = 5;

/** @brief The cycle counter. Read in this file only. */
[[gnu::always_inline]] inline std::uint32_t cycles() { return esp_cpu_get_cycle_count(); }

/** @brief Cycles two back-to-back counter reads cost (the minimum of many). */
std::uint32_t measure_bracket() {
    std::uint32_t best = UINT32_MAX;
    for (int i = 0; i < 1000; ++i) {
        const std::uint32_t t0 = cycles();
        const std::uint32_t t1 = cycles();
        best = std::min(best, t1 - t0);
    }
    return best;
}

/** @brief What a row's pair of links runs over. */
enum class pair_kind_t : std::uint8_t {
    NOISE_MEM, /**< @brief Noise over the in-memory carrier: the link alone. */
    NOISE_UDP, /**< @brief Noise over UDP on lwIP's loopback: the link and its carrier. */
    UDP,       /**< @brief Plain UDP on lwIP's loopback: the carrier alone. */
};

/** @brief One row's shape. */
struct row_t {
    const char* name;
    std::size_t payload;
    pair_kind_t kind;
};

constexpr row_t kRows[] = {
    {"noise-frame-64", 64, pair_kind_t::NOISE_MEM},
    {"noise-frame-64-aa", 64, pair_kind_t::NOISE_MEM},
    {"noise-frame-1k", 1024, pair_kind_t::NOISE_MEM},
    {"udp-frame-64", 64, pair_kind_t::UDP},
    {"udp-frame-1k", 1024, pair_kind_t::UDP},
    {"noise-udp-frame-64", 64, pair_kind_t::NOISE_UDP},
    {"noise-udp-frame-1k", 1024, pair_kind_t::NOISE_UDP},
};
constexpr std::size_t kRowCount = sizeof(kRows) / sizeof(kRows[0]);

/** @brief The per-stage split of a UDP row's frame: send to the pcb, the pcb to the netconn
 *         event, the event callback itself, its return to `send` returning, and `send`
 *         returning to the delivery. */
constexpr std::size_t kStages = 5;

/** @brief One row's figures for one round, in cycles, and its datagram's size. */
struct cell_t {
    bool ran = false;
    std::uint32_t p50 = 0, p99 = 0;
    std::size_t wire_bytes = 0;
    bool staged = false;               /**< @brief The stage figures below are set. */
    std::uint32_t stage[kStages] = {}; /**< @brief Each stage's p50, cycles. */
    std::uint32_t late = 0; /**< @brief Frames whose tcpip work ran after `send` returned. */
};

#if CONFIG_LIBTRACER_NOISE_CRYPTO_PSA

/** @brief Sort @p lat and fold its p50 and p99 into @p c. */
void percentiles(std::vector<std::uint32_t>& lat, cell_t& c) {
    std::sort(lat.begin(), lat.end());
    c.p50 = lat[lat.size() / 2];
    c.p99 = lat[std::min(lat.size() - 1, lat.size() * 99 / 100)];
    c.ran = true;
}

/** @brief Fold one round's @p c into the best-of-rounds @p best. */
void keep_best(cell_t& best, bool& refused, const cell_t& c) {
    refused = refused || !c.ran;
    best.p50 = best.ran ? std::min(best.p50, c.p50) : c.p50;
    best.p99 = best.ran ? std::min(best.p99, c.p99) : c.p99;
    best.wire_bytes = std::max(best.wire_bytes, c.wire_bytes);
    if (c.staged) {
        for (std::size_t k = 0; k < kStages; ++k)
            best.stage[k] = best.staged ? std::min(best.stage[k], c.stage[k]) : c.stage[k];
        best.late = std::max(best.late, c.late);
        best.staged = true;
    }
    best.ran = best.ran || c.ran;
}

namespace noise = tr::net::noise;

/** @brief The bench's PSK. A node resolves its key from its own key store. */
constexpr std::uint8_t kBenchPsk[32] = {
    0x64, 0x65, 0x6c, 0x69, 0x76, 0x65, 0x72, 0x79, 0x2d, 0x62, 0x65, 0x6e, 0x63, 0x68, 0x2d, 0x6e,
    0x6f, 0x69, 0x73, 0x65, 0x2d, 0x70, 0x73, 0x6b, 0x2d, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36};

/** @brief The application's seams (`noise::link_host`): one PSK, PSA's random source. */
struct bench_host_t {
    noise::boot_counter_t counter{.boot = 1};
    bool resolve_psk(std::string_view ref, noise::key32_t& out) {
        if (ref != "bench-psk") return false;
        std::memcpy(out.data(), kBenchPsk, out.size());
        return true;
    }
    bool ephemeral(noise::key32_t& out) {
        return psa_generate_random(reinterpret_cast<std::uint8_t*>(out.data()), out.size()) ==
               PSA_SUCCESS;
    }
    std::uint64_t next_counter() { return counter.next(); }
};

/** @brief The largest frame a row sends, plus room: each carrier's datagram cap. */
constexpr std::size_t kMaxDatagram = 1024 + 64 + noise::kTransportOverhead;

/** @brief The in-memory wire: one datagram in flight towards each end, at most. */
struct mem_wire_t {
    struct inbox_t {
        alignas(std::max_align_t) std::byte bytes[kMaxDatagram];
        std::size_t len = 0;
    };
    inbox_t inbox[2]; /**< @brief Towards the DIAL end (0) and the LISTEN end (1). */
};

/** @brief The wire in static storage; one pair uses it at a time. */
mem_wire_t g_wire;

/**
 * @brief A datagram carrier with no socket stack under it, so a row over it times the Noise
 *        link's own work: a send copies the datagram into the other end's inbox (a full inbox
 *        drops it, counted), and @ref pump delivers this end's inbox in place, as the UDP
 *        carrier delivers from its own receive buffer.
 */
class mem_carrier_t final : public tr::net::transport_t {
   public:
    /** @brief End @p side of @ref g_wire: 0 the DIAL end, 1 the LISTEN end. */
    explicit mem_carrier_t(int side) : side_(side) {}
    /** @brief Unused by the Noise link, which always addresses its sends. */
    void send(std::span<const std::byte> frame) override {
        const std::span<const std::byte> one[1] = {frame};
        send_to(peer_address(), one);
    }
    /** @brief Unused by the Noise link, which always addresses its sends. */
    void send(std::span<const std::span<const std::byte>> iov) override {
        send_to(peer_address(), iov);
    }
    using tr::net::transport_t::send_to;
    /** @brief Copy one datagram into the other end's inbox. */
    void send_to(std::uint64_t /*to*/, std::span<const std::span<const std::byte>> iov) override {
        mem_wire_t::inbox_t& box = g_wire.inbox[1 - side_];
        std::size_t len = 0;
        for (const std::span<const std::byte> s : iov) len += s.size();
        if (box.len != 0 || len > kMaxDatagram) {
            ++dropped_;
            return;
        }
        for (const std::span<const std::byte> s : iov) {
            std::memcpy(box.bytes + box.len, s.data(), s.size());
            box.len += s.size();
        }
    }
    /** @brief Deliver this end's datagram, if one is waiting; true if one was. */
    bool pump() {
        mem_wire_t::inbox_t& box = g_wire.inbox[side_];
        const std::size_t len = box.len;
        if (len == 0) return false;
        rx_.deliver_borrowed(std::span<std::byte>(box.bytes, len));
        box.len = 0;
        return true;
    }
    [[nodiscard]] bool ok() const noexcept { return true; }
    [[nodiscard]] std::size_t effective_max_frame() const noexcept { return kMaxDatagram; }
    [[nodiscard]] std::uint64_t inbound_source() const noexcept { return address(1 - side_); }
    [[nodiscard]] std::uint64_t peer_address() const noexcept { return address(1 - side_); }
    /** @brief Datagrams a full inbox dropped. */
    [[nodiscard]] std::uint32_t dropped() const noexcept { return dropped_; }

   private:
    static constexpr std::uint64_t address(int side) noexcept {
        return static_cast<std::uint64_t>(side) + 1;
    }
    int side_;
    std::uint32_t dropped_ = 0;
};

template <class Carrier>
using link_t = tr::net::noise_link_t<noise::default_crypto_t, bench_host_t, Carrier>;

/**
 * @brief A link's receiver: takes the delivery's cycle reading first, then checks the frame
 *        against the one sent and, while @ref echo is set, sends it back.
 */
struct sink_t {
    std::uint32_t t1 = 0;
    std::uint32_t got = 0;
    std::uint32_t bad = 0;
    std::span<const std::byte> expect{};
    tr::net::transport_t* back = nullptr;
    bool echo = false;
    void operator()(std::span<const std::byte> f) {
        t1 = cycles();
        ++got;
        bad += f.size() == expect.size() && std::memcmp(f.data(), expect.data(), f.size()) == 0 ? 0
                                                                                                : 1;
        if (echo) back->send(f);
    }
};

/** @brief The node's wait module, in static storage; built and torn down around the arm. */
alignas(tr::net::wait_module_t) std::byte g_wait_store[sizeof(tr::net::wait_module_t)];
tr::net::wait_module_t* g_wait = nullptr;

/** @brief A UDP carrier's settings: the wait this file drives, room for the largest frame. */
tr::net::udp_config_t udp_carrier() {
    return tr::net::udp_config_t{.max_frame = kMaxDatagram, .wait = g_wait};
}

/** @brief A pair of Noise links over @p Carrier: the responder first, so the initiator can
 *         dial its port. */
template <class Carrier>
struct noise_pair_t {
    bench_host_t host_listen;
    bench_host_t host_dial;
    link_t<Carrier> listen;
    link_t<Carrier> dial;
    sink_t at_listen;
    sink_t at_dial;

    /** @brief What the carrier adds to a frame on the wire. */
    static constexpr std::size_t kOverhead = noise::kTransportOverhead;

    static tr::net::noise_config_t config() {
        return tr::net::noise_config_t{.psk_ref = "bench-psk"};
    }
    noise_pair_t()
        requires std::same_as<Carrier, tr::net::udp_transport_t>
        : listen(tr::net::conn_role_t::LISTEN, host_listen, config(), std::uint16_t{0},
                 std::string_view{}, std::uint16_t{0}, udp_carrier()),
          dial(tr::net::conn_role_t::DIAL, host_dial, config(), std::uint16_t{0},
               std::string_view{"127.0.0.1"}, listen.ok() ? listen.carrier().local_port() : 0,
               udp_carrier()) {
        receive();
    }
    noise_pair_t()
        requires std::same_as<Carrier, mem_carrier_t>
        : listen(tr::net::conn_role_t::LISTEN, host_listen, config(), 1),
          dial(tr::net::conn_role_t::DIAL, host_dial, config(), 0) {
        g_wire.inbox[0].len = g_wire.inbox[1].len = 0;
        receive();
    }
    void receive() {
        at_listen.back = &listen;
        listen.set_receiver(at_listen);
        dial.set_receiver(at_dial);
    }
    bool ok() const { return listen.ok() && dial.ok(); }
    /** @brief One step of the carrier: a pass of the wait, or each end's inbox. */
    void step() {
        if constexpr (std::same_as<Carrier, mem_carrier_t>) {
            (void)listen.carrier().pump();
            (void)dial.carrier().pump();
        } else {
            (void)g_wait->run_once(20);
        }
    }
    /** @brief Neither end refused a handshake, failed a decrypt or dropped on the wire. */
    bool clean() const {
        bool wire = true;
        if constexpr (std::same_as<Carrier, mem_carrier_t>)
            wire = listen.carrier().dropped() == 0 && dial.carrier().dropped() == 0;
        return wire && listen.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
               listen.count(noise::counter_t::DECRYPT_FAILED) == 0 &&
               dial.count(noise::counter_t::HANDSHAKE_FAILED) == 0 &&
               dial.count(noise::counter_t::DECRYPT_FAILED) == 0;
    }
};

/** @brief A pair of plain UDP links on lwIP's loopback: the carrier alone. The LISTEN end
 *         learns its peer from the first datagram, the echo request. */
struct udp_pair_t {
    tr::net::udp_transport_t listen;
    tr::net::udp_transport_t dial;
    sink_t at_listen;
    sink_t at_dial;

    static constexpr std::size_t kOverhead = 0;

    udp_pair_t()
        : listen(std::uint16_t{0}, std::string_view{}, std::uint16_t{0}, udp_carrier()),
          dial(std::uint16_t{0}, std::string_view{"127.0.0.1"},
               listen.ok() ? listen.local_port() : 0, udp_carrier()) {
        at_listen.back = &listen;
        listen.set_receiver(at_listen);
        dial.set_receiver(at_dial);
    }
    bool ok() const { return listen.ok() && dial.ok(); }
    void step() { (void)g_wait->run_once(20); }
    bool clean() const { return true; }
};

/**
 * @brief The stage probe: the LISTEN socket's UDP pcb receive callback and its netconn event
 *        callback, each wrapped by a function here that reads the cycle counter around what it
 *        replaced. Written in the tcpip task, read by the bench after the delivery, which the
 *        wait module's doorbell (or lwIP's core lock) orders after them.
 */
struct stage_probe_t {
    udp_recv_fn recv = nullptr;       /**< @brief The pcb's own receive (lwIP's recv_udp). */
    netconn_callback event = nullptr; /**< @brief The socket's own event callback. */
    std::atomic<std::uint32_t> t_pcb{0};
    std::atomic<std::uint32_t> t_evt{0};
    std::atomic<std::uint32_t> t_evt_end{0};
    std::atomic<std::uint32_t> hits{0}; /**< @brief Receive events seen. */
};
stage_probe_t g_probe;

/** @brief Each stage of each timed frame of the row running now, cycles. */
std::uint32_t g_stage[kStages][kIters];

void probe_recv(void* arg, udp_pcb* pcb, pbuf* p, const ip_addr_t* addr, u16_t port) {
    g_probe.t_pcb.store(cycles(), std::memory_order_relaxed);
    g_probe.recv(arg, pcb, p, addr, port);
}

void probe_event(netconn* conn, netconn_evt evt, u16_t len) {
    const bool rx = evt == NETCONN_EVT_RCVPLUS && len != 0;
    if (rx) g_probe.t_evt.store(cycles(), std::memory_order_relaxed);
    g_probe.event(conn, evt, len);
    if (!rx) return;
    g_probe.t_evt_end.store(cycles(), std::memory_order_relaxed);
    g_probe.hits.fetch_add(1, std::memory_order_release);
}

/** @brief What @ref probe_in_core is handed: the LISTEN socket's local port. */
struct probe_call_t {
    tcpip_api_call_data base; /**< @brief lwIP's call header, first. */
    std::uint16_t port;
};

/** @brief Under lwIP's core: wrap the UDP socket bound to the port's two callbacks. */
err_t probe_in_core(tcpip_api_call_data* call) {
    const std::uint16_t port = reinterpret_cast<probe_call_t*>(call)->port;
    for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + NUM_SOCKETS; ++fd) {
        const lwip_sock* const sock = lwip_socket_dbg_get_socket(fd);
        if (sock == nullptr || sock->conn == nullptr) continue;
        netconn* const conn = sock->conn;
        if (NETCONNTYPE_GROUP(netconn_type(conn)) != NETCONN_UDP || conn->pcb.udp == nullptr ||
            conn->pcb.udp->local_port != port)
            continue;
        if (conn->callback == &probe_event) return ERR_OK;
        g_probe.recv = conn->pcb.udp->recv;
        g_probe.event = conn->callback;
        conn->pcb.udp->recv = &probe_recv;
        conn->callback = &probe_event;
        return ERR_OK;
    }
    return ERR_ARG;
}

/** @brief Wrap the callbacks of the socket bound to @p port ; false if none is. */
bool arm_probe(std::uint16_t port) {
    probe_call_t call{.base = {}, .port = port};
    return tcpip_api_call(&probe_in_core, &call.base) == ERR_OK;
}

/** @brief Split timed frame @p i from @p t0 , `send`'s return @p ret and the delivery @p t1 ;
 *         false unless exactly one receive event came since @p hits_before . */
bool record_stages(std::size_t i, std::uint32_t t0, std::uint32_t ret, std::uint32_t t1,
                   std::uint32_t hits_before, std::uint32_t& late) {
    if (g_probe.hits.load(std::memory_order_acquire) != hits_before + 1) return false;
    const std::uint32_t pcb = g_probe.t_pcb.load(std::memory_order_relaxed);
    const std::uint32_t evt = g_probe.t_evt.load(std::memory_order_relaxed);
    const std::uint32_t end = g_probe.t_evt_end.load(std::memory_order_relaxed);
    const bool inside = end - t0 <= ret - t0;
    late += inside ? 0 : 1;
    g_stage[0][i] = pcb - t0;
    g_stage[1][i] = evt - pcb;
    g_stage[2][i] = end - evt;
    g_stage[3][i] = inside ? ret - end : 0;
    g_stage[4][i] = t1 - (inside ? ret : end);
    return true;
}

/** @brief The LISTEN socket's port on a pair over UDP; 0 on the in-memory pair. */
std::uint16_t listen_port(const udp_pair_t& p) { return p.listen.local_port(); }
std::uint16_t listen_port(const noise_pair_t<tr::net::udp_transport_t>& p) {
    return p.listen.carrier().local_port();
}
std::uint16_t listen_port(const noise_pair_t<mem_carrier_t>& /*p*/) { return 0; }

/** @brief A pair in static storage, one of each kind, one in use at a time. */
template <class Pair>
class pair_holder_t {
   public:
    pair_holder_t() noexcept : p_(*new(store_) Pair()) {}
    ~pair_holder_t() { p_.~Pair(); }
    pair_holder_t(const pair_holder_t&) = delete;
    pair_holder_t& operator=(const pair_holder_t&) = delete;
    Pair& get() noexcept { return p_; }

   private:
    alignas(Pair) static inline std::byte store_[sizeof(Pair)];
    Pair& p_;
};

/** @brief Step @p p until @p done holds; false after 50 steps find nothing (on UDP, passes of
 *         the wait of up to 20 ms each). */
template <class Pair, class Pred>
bool drive(Pair& p, Pred done) {
    for (int idle = 0; !done(); ++idle) {
        if (idle >= 50) return false;
        p.step();
    }
    return true;
}

/** @brief Handshake on @p p (untimed unless the caller times it); nothing on a plain pair. */
template <class Pair>
bool handshake(Pair& p) {
    if constexpr (std::same_as<Pair, udp_pair_t>) {
        return true;
    } else {
        p.dial.dial();
        return drive(p, [&p] { return p.dial.link_up(); });
    }
}

/** @brief One request from the initiator, echoed back by the responder, byte for byte. */
template <class Pair>
bool round_trip(Pair& p, std::span<const std::byte> frame) {
    p.at_listen.expect = frame;
    p.at_dial.expect = frame;
    p.at_listen.echo = true;
    const std::uint32_t before = p.at_dial.got;
    p.dial.send(frame);
    const bool back = drive(p, [&p, before] { return p.at_dial.got != before; });
    p.at_listen.echo = false;
    return back && p.at_dial.bad == 0 && p.at_listen.bad == 0;
}

/** @brief A VALUE TLV of @p n bytes of @p fill. */
std::vector<std::byte> value_frame(std::size_t n, std::uint8_t fill) {
    std::vector<std::byte> payload(n, std::byte{fill});
    std::vector<std::byte> frame;
    tr::wire::emit_tlv(frame, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    return frame;
}

/** @brief One frame row once: a fresh pair, @ref kWarm untimed frames, @ref kIters timed. */
template <class Pair>
cell_t run_frame_row(const row_t& row, std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    cell_t c;
    pair_holder_t<Pair> holder;
    Pair& p = holder.get();
    const std::vector<std::byte> frame = value_frame(row.payload, 0xA5);
    if (!p.ok() || !handshake(p) || !round_trip(p, frame)) return c;
    if constexpr (!std::same_as<Pair, udp_pair_t>)
        if (p.dial.state() != tr::net::link_state_t::UP) return c;

    const std::uint16_t port = listen_port(p);
    bool staged = port != 0 && arm_probe(port);
    std::uint32_t late = 0;

    sink_t& rx = p.at_listen;
    rx.got = 0;
    for (std::size_t i = 0; i < kWarm; ++i) {
        const std::uint32_t before = rx.got;
        p.dial.send(frame);
        if (!drive(p, [&rx, before] { return rx.got != before; })) return c;
    }
    lat.clear();
    for (std::size_t i = 0; i < kIters; ++i) {
        const std::uint32_t before = rx.got;
        const std::uint32_t hits = g_probe.hits.load(std::memory_order_relaxed);
        const std::uint32_t t0 = cycles();
        p.dial.send(frame);
        const std::uint32_t ret = cycles();
        if (!drive(p, [&rx, before] { return rx.got != before; })) return c;
        lat.push_back(rx.t1 - t0 - bracket);
        staged = staged && record_stages(i, t0, ret, rx.t1, hits, late);
    }
    if (rx.got != kWarm + kIters || rx.bad != 0 || !p.clean()) return c;
    percentiles(lat, c);
    c.wire_bytes = frame.size() + Pair::kOverhead;
    if (staged) {
        for (std::size_t k = 0; k < kStages; ++k) {
            std::uint32_t* const v = g_stage[k];
            std::nth_element(v, v + kIters / 2, v + kIters);
            c.stage[k] = v[kIters / 2];
        }
        c.late = late;
        c.staged = true;
    }
    return c;
}

/** @brief @p row once, on its kind of pair. */
cell_t run_row(const row_t& row, std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    switch (row.kind) {
        case pair_kind_t::NOISE_MEM:
            return run_frame_row<noise_pair_t<mem_carrier_t>>(row, lat, bracket);
        case pair_kind_t::NOISE_UDP:
            return run_frame_row<noise_pair_t<tr::net::udp_transport_t>>(row, lat, bracket);
        case pair_kind_t::UDP:
            return run_frame_row<udp_pair_t>(row, lat, bracket);
    }
    return cell_t{};
}

/** @brief The handshake row once: @ref kHandshakes fresh Noise-over-UDP pairs, each timed and
 *         then checked. */
cell_t run_handshake_row(std::vector<std::uint32_t>& lat, std::uint32_t bracket) {
    using pair_t = noise_pair_t<tr::net::udp_transport_t>;
    cell_t c;
    const std::vector<std::byte> frame = value_frame(64, 0x5A);
    lat.clear();
    for (std::size_t i = 0; i < kHandshakes; ++i) {
        pair_holder_t<pair_t> holder;
        pair_t& p = holder.get();
        if (!p.ok()) return c;
        const std::uint32_t t0 = cycles();
        const bool held = handshake(p);
        const std::uint32_t t1 = cycles();
        if (!held || !round_trip(p, frame) || !p.clean()) return c;
        lat.push_back(t1 - t0 - bracket);
    }
    percentiles(lat, c);
    return c;
}

#endif  // CONFIG_LIBTRACER_NOISE_CRYPTO_PSA

}  // namespace

void tr::bench::noise_arms(table_t& out) {
    const std::uint32_t mhz = esp_rom_get_cpu_ticks_per_us();
    const std::uint32_t bracket = measure_bracket();
    const auto ns = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc * 1000 / mhz); };
    const auto us = [mhz](std::uint64_t cyc) { return static_cast<unsigned>(cyc / mhz); };

    // Static, not on the caller's task stack; reset for every run.
    static cell_t best[kRowCount];
    static bool refused[kRowCount];
    static cell_t hs_best;
    static bool hs_refused;
    std::fill(std::begin(best), std::end(best), cell_t{});
    std::fill(std::begin(refused), std::end(refused), false);
    hs_best = cell_t{};
    hs_refused = false;
    const char* why = "";

#if CONFIG_LIBTRACER_NOISE_CRYPTO_PSA
    // lwIP (the loopback interface the links talk over) and PSA; both calls are idempotent.
    (void)esp_netif_init();
    const bool started = psa_crypto_init() == PSA_SUCCESS;
    g_wait = new (g_wait_store) tr::net::wait_module_t();
    if (started && g_wait->ok()) {
        std::vector<std::uint32_t> lat;
        lat.reserve(kIters);
        for (int r = 0; r < kRounds; ++r) {
            for (std::size_t j = 0; j < kRowCount; ++j) {
                keep_best(best[j], refused[j], run_row(kRows[j], lat, bracket));
                vTaskDelay(1);  // let the idle task run between rows
            }
            keep_best(hs_best, hs_refused, run_handshake_row(lat, bracket));
            vTaskDelay(1);
        }
        why =
            "in some round the handshake did not complete, the echo did not come back byte for "
            "byte, a frame was not delivered exactly once as sent, or a link counted a refused "
            "handshake or a failed decrypt; no figures";
    } else {
        std::fill(std::begin(refused), std::end(refused), true);
        hs_refused = true;
        why = "PSA crypto or the wait module did not start; no figures";
    }
    g_wait->~wait_module_t();
    g_wait = nullptr;
#else
    std::fill(std::begin(refused), std::end(refused), true);
    hs_refused = true;
    why = "this image is built without CONFIG_LIBTRACER_NOISE_CRYPTO_PSA; no figures";
#endif

    out.put(
        "\n## Noise NNpsk0 (#2064): per-frame cost of the link, of its UDP carrier, and of both; "
        "handshake; on ESP32-C6\n\n");
    out.put(
        "cpu %u MHz, ESP-IDF %s, crypto PSA, %d rounds x %u timed frames per row (best of "
        "rounds), cycle-counter bracket %" PRIu32 " cycles (subtracted)\n\n",
        static_cast<unsigned>(mhz), esp_get_idf_version(), kRounds, static_cast<unsigned>(kIters),
        bracket);
    out.put(
        "noise-frame: the Noise link alone, over an in-memory carrier; udp-frame: plain UDP over "
        "lwIP's loopback, no Noise; noise-udp-frame: the Noise link over that UDP carrier\n\n");
    out.put("| row | payload B | wire B | p50 cyc | p99 cyc | p50 ns | p99 ns |\n");
    out.put("|---|--:|--:|--:|--:|--:|--:|\n");
    for (std::size_t j = 0; j < kRowCount; ++j) {
        const cell_t& c = best[j];
        if (refused[j]) {
            out.put("| %s | %u | REFUSED: %s | | | | |\n", kRows[j].name,
                    static_cast<unsigned>(kRows[j].payload), why);
            continue;
        }
        out.put("| %s | %u | %u | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", kRows[j].name,
                static_cast<unsigned>(kRows[j].payload), static_cast<unsigned>(c.wire_bytes), c.p50,
                c.p99, ns(c.p50), ns(c.p99));
    }
    out.put(
        "\nPer stage, UDP rows (p50 cycles, best of rounds): send->pcb is the DIAL send through "
        "lwIP's loopback queue and the tcpip task to the LISTEN pcb's receive; pcb->event is "
        "recv_udp's netbuf and mailbox post; event is lwIP's event callback plus the wait "
        "module's mark and ring; event->ret is the tcpip task's return to the app and `send` "
        "unwinding; ret->delivery is the wait module's pass, `recvmsg` and the delivery. late: "
        "frames (of %u, worst round) whose tcpip work ran after `send` returned\n\n",
        static_cast<unsigned>(kIters));
    out.put(
        "| row | send->pcb | pcb->event | event | event->ret | ret->delivery | sum cyc | sum ns "
        "| late |\n");
    out.put("|---|--:|--:|--:|--:|--:|--:|--:|--:|\n");
    for (std::size_t j = 0; j < kRowCount; ++j) {
        const cell_t& c = best[j];
        if (kRows[j].kind == pair_kind_t::NOISE_MEM) continue;
        if (refused[j] || !c.staged) {
            out.put(
                "| %s | no stage figures: a probe did not arm or a frame did not raise exactly "
                "one receive event | | | | | | | |\n",
                kRows[j].name);
            continue;
        }
        std::uint64_t sum = 0;
        for (const std::uint32_t s : c.stage) sum += s;
        out.put("| %s | %" PRIu32 " | %" PRIu32 " | %" PRIu32 " | %" PRIu32 " | %" PRIu32
                " | %u | %u | %" PRIu32 " |\n",
                kRows[j].name, c.stage[0], c.stage[1], c.stage[2], c.stage[3], c.stage[4],
                static_cast<unsigned>(sum), ns(sum), c.late);
    }
    out.put("\n| handshake | p50 cyc | p99 cyc | p50 us | p99 us |\n");
    out.put("|---|--:|--:|--:|--:|\n");
    if (hs_refused) {
        out.put("| nnpsk0-handshake | REFUSED: %s | | | |\n", why);
        return;
    }
    out.put("| nnpsk0-handshake | %" PRIu32 " | %" PRIu32 " | %u | %u |\n", hs_best.p50,
            hs_best.p99, us(hs_best.p50), us(hs_best.p99));
}
