/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief The wait-module adapter on lwIP's own callbacks (ADR-0087 §3, #2148): lwIP tells
 *        the module a socket moved, and the module rings one doorbell to the task that drives
 *        it, where every callback runs.
 *
 * **What runs in lwIP's context.** Each attached socket's netconn event callback is lwIP's
 * own (`event_callback` in sockets.c) with @ref on_event chained after it. lwIP calls it from
 * the tcpip task, or from whichever task holds the core lock (`LWIP_TCPIP_CORE_LOCKING`), each
 * time a segment, a connection, an ACK or an error reaches the socket. By then lwIP has
 * queued the packet buffer on the socket's own receive mailbox: what the receiving link
 * holds, paid by its connection, as before. @ref on_event only sets the socket's pending bit
 * and gives the driver's doorbell when the driver is waiting. It decodes, routes and delivers
 * nothing, so graph code never runs in the tcpip task.
 *
 * **One doorbell per burst.** The driver publishes its doorbell (a binary semaphore on its
 * own stack) before it looks at the pending bits, and the first event to find it claims it
 * and gives it; every later event of the burst finds none and only sets its bit. So an
 * inbound burst wakes the driver once, and the reads that follow, under the core lock, wake
 * nothing more.
 *
 * **Level-triggered, as the other adapters.** A pass fires each attached socket whose bit
 * is set, with the readiness lwIP's own `select` would report (`lwip_sock`'s receive, send
 * and error marks), and sets the bit again when the socket is still ready for the interest it
 * holds once its callback returns: a link that stops at its read budget, or a listener with a
 * second connection queued, is fired again on the next pass without any new event.
 *
 * **What the module holds.** Each source carries its own place in the module's list
 * (`wait_source_t::next`, receiver pays). The adapter's one table is the socket index's
 * owner and pending bit, sized at build time by lwIP's own socket count (`NUM_SOCKETS`, its
 * `CONFIG_LWIP_MAX_SOCKETS`), as lwIP's own socket array is: 4 B and 1 bit per socket, never
 * grown, so an attach is never refused for memory. A socket index past it is refused, which
 * an lwIP socket never is. No socket, no loopback interface and no timer serve the wake.
 *
 * **A source with no socket** (`wait_source_t::kNoSocket`, #2261) belongs to a link whose frames
 * reach it in an interrupt, TWAI's. It has no pending bit: every pass fires it, and its owner
 * looks at what its interrupt queued. The ring (`wait_module_t::wake_from_isr`) follows that
 * queueing, and one that finds no driver waiting is what the next pass answers, so no frame
 * waits for another event.
 */

#include <freertos/FreeRTOS.h>  // IWYU pragma: keep — ordering: FreeRTOS.h before semphr.h
#include <freertos/semphr.h>
#include <lwip/api.h>
#include <lwip/priv/tcpip_priv.h>
#include <lwip/sockets.h>
#include <lwip/sys.h>
// lwIP declares its socket record's accessor outside the header's C-linkage block; what that
// header includes is included above, so the block below gives its own declarations C linkage.
extern "C" {
#include <lwip/priv/sockets_priv.h>
}

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "libtracer/platform/wait.hpp"

namespace tr::net {

// The adapter gate, the shape self_heal_link.cpp states for kSelfHealLinks: this adapter links
// its sources through their own records, so a build that compiles it binds the member that
// gives them the link.
static_assert(kListedWaitSources,
              "wait_lwip.cpp (the lwIP callback adapter) is compiled on a build whose config "
              "binds kListedWaitSources = false. Bind `static constexpr bool kListedWaitSources "
              "= true;` in libtracer/config_override.hpp (the ESP-IDF component does so for "
              "every chip target).");

// std::atomic_ref on a plain member is defined only when the member meets the ref's alignment.
static_assert(alignof(wait_source_t*) >= std::atomic_ref<wait_source_t*>::required_alignment,
              "the list link must meet std::atomic_ref's required alignment");

namespace {

/** @brief lwIP's socket slots, the indices an event names. */
constexpr std::size_t kSockets = NUM_SOCKETS;
/** @brief Words of the pending bitmap. */
constexpr std::size_t kPendingWords = (kSockets + 31U) / 32U;

/** @brief Each socket index's module while it is attached, else null: what @ref on_event
 *         rings. Written under the module's lock, by attach once the source is listed and by
 *         disarm as it unlists it; read by @ref on_event , under lwIP's core, and the module's
 *         destructor waits that out. */
std::array<std::atomic<wait_module_t*>, kSockets> g_owner{};
/** @brief Each socket index's pending bit: set by @ref on_event (and by a change that wants
 *         the driver to look again), taken by the pass that fires the socket. */
std::array<std::atomic<std::uint32_t>, kPendingWords> g_pending{};
/** @brief What each socket index's source waits on, @ref kWantsRead | @ref kWantsWrite : an
 *         event the source does not wait on (an ACK freeing send room while no write is
 *         armed, the common case after every send) neither marks the socket nor rings; 0
 *         while no source is attached at the index. */
std::array<std::atomic<std::uint8_t>, kSockets> g_wants{};
/** @brief @ref g_wants : reads. */
constexpr std::uint8_t kWantsRead = 1;
/** @brief @ref g_wants : a write is armed. */
constexpr std::uint8_t kWantsWrite = 2;
/** @brief lwIP's own socket event callback, chained before ours; learnt at the first hook. */
std::atomic<netconn_callback> g_lwip_event{nullptr};

/** @brief The doorbell's value for a ring that found no driver waiting: the next pass looks
 *         without waiting, so a wake between two passes is never lost. Never a semaphore's
 *         address. */
void* const kRung = &g_lwip_event;

/** @brief The module the calling thread is driving (inside its @ref wait_module_t::run), or
 *         null: a change made there needs no doorbell. */
thread_local const wait_module_t* g_driving = nullptr;

/** @brief @p s 's list link, as the atomic both the lock holder and the driver use. */
std::atomic_ref<wait_source_t*> link_of(wait_source_t& s) noexcept {
    return std::atomic_ref<wait_source_t*>(s.next);
}

/** @brief Socket @p fd 's index into lwIP's socket array, or -1 past it. */
int index_of(int fd) noexcept {
    const int i = fd - LWIP_SOCKET_OFFSET;
    return i >= 0 && static_cast<std::size_t>(i) < kSockets ? i : -1;
}

/** @brief Set index @p i 's pending bit. seq_cst: the other half of the driver's publish
 *         of its doorbell then read of the bits. */
void set_pending(int i) noexcept {
    g_pending[static_cast<std::size_t>(i) / 32U].fetch_or(1U << (static_cast<unsigned>(i) % 32U));
}

/** @brief Take index @p i 's pending bit: true when it was set. */
bool take_pending(int i) noexcept {
    const std::uint32_t bit = 1U << (static_cast<unsigned>(i) % 32U);
    return (g_pending[static_cast<std::size_t>(i) / 32U].fetch_and(~bit) & bit) != 0;
}

/** @brief Record what @p s waits on under index @p i , from its interest as it stands. */
void note_wants(const wait_source_t& s, int i) noexcept {
    const std::uint8_t in = s.interest.load();
    g_wants[static_cast<std::size_t>(i)].store(static_cast<std::uint8_t>(
        (s.reads(in) ? kWantsRead : 0U) | ((in & wait_source_t::kWrite) != 0 ? kWantsWrite : 0U)));
}

/** @brief Whether index @p i 's pending bit is set. */
bool is_pending(int i) noexcept {
    return (g_pending[static_cast<std::size_t>(i) / 32U].load() &
            (1U << (static_cast<unsigned>(i) % 32U))) != 0;
}

/**
 * @brief The readiness @p fd holds for interest @p i of @p s , as lwIP's `select` reads it:
 *        readable while data or a connection is queued (or a read left some behind),
 *        writable while the send buffer has room, and both, with a hang-up, once the socket
 *        failed. A socket lwIP no longer knows reports a hang-up the read confirms. A source
 *        that waits on nothing (reads paused, no write armed) hears nothing, a failure
 *        included, until it waits again.
 */
std::uint8_t ready_of(const wait_source_t& s, int fd, std::uint8_t i) noexcept {
    const lwip_sock* const sock = lwip_socket_dbg_get_socket(fd);
    const bool want_read = s.reads(i);
    const bool want_write = (i & wait_source_t::kWrite) != 0;
    if (!want_read && !want_write) return 0;
    if (sock == nullptr || sock->conn == nullptr) return static_cast<std::uint8_t>(ready_t::HANGUP);
    SYS_ARCH_DECL_PROTECT(lev);
    SYS_ARCH_PROTECT(lev);
    const bool rcv = sock->lastdata.pbuf != nullptr || sock->rcvevent > 0;
    const bool snd = sock->sendevent != 0;
    const bool err = sock->errevent != 0;
    SYS_ARCH_UNPROTECT(lev);
    unsigned r = err ? static_cast<unsigned>(ready_t::HANGUP) : 0U;
    if (want_read && (rcv || err)) r |= static_cast<unsigned>(ready_t::READ);
    if (want_write && (snd || err)) r |= static_cast<unsigned>(ready_t::WRITE);
    return static_cast<std::uint8_t>(r);
}

/**
 * @brief Chained after lwIP's own event callback on every attached socket (and on the
 *        connections a hooked listener accepts, which inherit it): mark the socket pending
 *        and ring its module, if it has one and waits on what the event raised. A falling mark
 *        (a read or a send that took the last of it) makes nothing ready and rings nothing;
 *        neither does send room while no write is armed. What the source does not wait on
 *        is not marked either, so the next pass still waits; a change that makes the source
 *        wait on it marks the socket and rings for itself, and that pass reads lwIP's mark.
 */
void on_event(netconn* conn, netconn_evt evt, u16_t len) {
    g_lwip_event.load(std::memory_order_acquire)(conn, evt, len);
    if (conn == nullptr || evt == NETCONN_EVT_RCVMINUS || evt == NETCONN_EVT_SENDMINUS) return;
    // lwIP names the socket by its descriptor, LWIP_SOCKET_OFFSET past its index (ESP-IDF:
    // FD_SETSIZE - CONFIG_LWIP_MAX_SOCKETS), and by a negative count until an accept names it.
    const int fd = conn->callback_arg.socket;
    if (fd < 0) return;
    const int i = index_of(fd);
    if (i < 0) return;
    // Read after lwIP raised its mark, against interest_moved's record then mark (seq_cst):
    // either this sees the new interest, or that change's pass reads the mark.
    const std::uint8_t wants = g_wants[static_cast<std::size_t>(i)].load();
    if (evt != NETCONN_EVT_ERROR &&
        (wants & (evt == NETCONN_EVT_SENDPLUS ? kWantsWrite : kWantsRead)) == 0)
        return;
    set_pending(i);
    if (wait_module_t* const m = g_owner[static_cast<std::size_t>(i)].load()) m->wake();
}

/** @brief What @ref hook hands lwIP's core: the socket to hook. */
struct hook_call_t {
    tcpip_api_call_data base; /**< @brief lwIP's call header, first. */
    int fd;                   /**< @brief The socket. */
};

/** @brief Under lwIP's core: chain @ref on_event after the socket's own callback, once. */
err_t hook_in_core(tcpip_api_call_data* call) {
    const int fd = reinterpret_cast<hook_call_t*>(call)->fd;
    const lwip_sock* const sock = lwip_socket_dbg_get_socket(fd);
    if (sock == nullptr || sock->conn == nullptr) return ERR_ARG;
    netconn* const conn = sock->conn;
    if (conn->callback != &on_event) {
        g_lwip_event.store(conn->callback, std::memory_order_release);
        conn->callback = &on_event;
    }
    return ERR_OK;
}

/** @brief Under lwIP's core: nothing. Its return orders every event callback that ran under
 *         the core before it. */
err_t core_barrier(tcpip_api_call_data* /*call*/) { return ERR_OK; }

}  // namespace

wait_module_t::wait_module_t() noexcept {
    // No descriptor to open: the wake is a semaphore on the driver's own stack. Both read as
    // open, so ok() holds.
    fd_[0] = 0;
    fd_[1] = 0;
}

wait_module_t::~wait_module_t() {
    // Every source was detached, so no index names this module; an event callback that read
    // its owner before that ran under lwIP's core, and this waits it out. A node that never
    // hooked a socket (its only link is a bus) may never have started lwIP, and needs none here.
    if (g_lwip_event.load() == nullptr) return;
    tcpip_api_call_data call{};
    (void)tcpip_api_call(&core_barrier, &call);
}

bool wait_module_t::attach(wait_source_t& s) noexcept {
    const int fd = s.fd.load(std::memory_order_relaxed);
    const int i = index_of(fd);
    const bool socket = fd != wait_source_t::kNoSocket;
    if (socket) {
        hook_call_t call{.base = {}, .fd = fd};
        if (i < 0 || tcpip_api_call(&hook_in_core, &call.base) != ERR_OK) return false;
    }
    {
        // In at the head: a pass in flight walks from the head it took, so it never meets the
        // newcomer and needs no generation bump to stay sound.
        const std::lock_guard lock(m_);
        if (s.attached.load(std::memory_order_relaxed)) return false;
        link_of(s).store(head_, std::memory_order_relaxed);
        head_ = &s;
        s.attached.store(true, std::memory_order_relaxed);
        if (socket) {
            note_wants(s, i);
            g_owner[static_cast<std::size_t>(i)].store(this);
            set_pending(i);  // whatever lwIP queued before the hook is read on the first pass
        }
    }
    ring();
    return true;
}

void wait_module_t::disarm(wait_source_t& s) noexcept {
    const std::lock_guard lock(m_);
    if (!s.attached.load(std::memory_order_relaxed)) return;
    // Unlinked, but its own link is left as it was: a pass that already holds `s` reads it
    // only after this bump, which stops that pass first.
    wait_source_t* at = nullptr;
    for (wait_source_t* p = head_; p != &s; p = link_of(*p).load(std::memory_order_relaxed)) at = p;
    wait_source_t* const after = link_of(s).load(std::memory_order_relaxed);
    if (at == nullptr)
        head_ = after;
    else
        link_of(*at).store(after, std::memory_order_relaxed);
    s.attached.store(false, std::memory_order_relaxed);
    if (const int i = index_of(s.fd.load(std::memory_order_relaxed)); i >= 0) {
        g_owner[static_cast<std::size_t>(i)].store(nullptr);
        g_wants[static_cast<std::size_t>(i)].store(0);
    }
    gen_.fetch_add(1);  // seq_cst: the other half of fire_marked's handshake
}

void wait_module_t::detach(wait_source_t& s) noexcept {
    disarm(s);
    await_quiet(s);
}

namespace {
/** @brief Flip @p bit of @p s 's interest to @p on ; true iff it moved. seq_cst. */
bool flip_interest(wait_source_t& s, std::uint8_t bit, bool on) noexcept {
    const std::uint8_t was =
        on ? s.interest.fetch_or(bit) : s.interest.fetch_and(static_cast<std::uint8_t>(~bit));
    return ((was & bit) != 0) != on;
}

/** @brief After @p s 's interest moved: record what it now waits on, and mark it pending and
 *         ring, so a mark lwIP raised before the change (send room before an arm, bytes that
 *         waited out a pause or a held write) is looked at. */
void interest_moved(wait_module_t& m, wait_source_t& s) noexcept {
    if (const int i = index_of(s.fd.load(std::memory_order_relaxed)); i >= 0) {
        note_wants(s, i);
        set_pending(i);
    }
    m.wake();
}
}  // namespace

void wait_module_t::want_write(wait_source_t& s, bool on) noexcept {
    if (flip_interest(s, wait_source_t::kWrite, on)) interest_moved(*this, s);
}

void wait_module_t::pause_reads(wait_source_t& s, bool on) noexcept {
    if (flip_interest(s, wait_source_t::kReadsPaused, on)) interest_moved(*this, s);
}

namespace {
/** @brief @p timeout_ms in ticks, the longest wait standing for no bound at all. */
TickType_t ticks_of(std::uint32_t timeout_ms) noexcept {
    if (timeout_ms >= wait_module_t::kWaitForever) return portMAX_DELAY;
    const std::uint64_t t = std::uint64_t{timeout_ms} * configTICK_RATE_HZ / 1000U;
    return t >= portMAX_DELAY ? portMAX_DELAY - 1 : static_cast<TickType_t>(t);
}

/** @brief Whether a source of the list from @p first has its pending bit set. */
bool any_pending(wait_source_t* first) noexcept {
    for (wait_source_t* s = first; s != nullptr; s = link_of(*s).load(std::memory_order_relaxed))
        if (const int i = index_of(s->fd.load(std::memory_order_relaxed)); i >= 0 && is_pending(i))
            return true;
    return false;
}
}  // namespace

bool wait_module_t::run_once(std::uint32_t timeout_ms) noexcept {
    if (stopping_.load()) return false;
    const callback_thread_scope_t delivering;
    g_driving = this;
    // The doorbell: a binary semaphore on this stack, for this pass. Published before the bits
    // are read (both seq_cst, against an event's bit then claim): either this pass sees the
    // bit, or the event claims the doorbell and gives it.
    StaticSemaphore_t bell_buf;
    SemaphoreHandle_t const bell = xSemaphoreCreateBinaryStatic(&bell_buf);
    const bool rung = bell_.exchange(bell) == kRung;
    std::uint32_t seen = 0;
    wait_source_t* first = nullptr;
    bool given = false;
    {
        std::unique_lock lock(m_);
        seen = gen_.load();
        first = head_;
        if (!rung && !stopping_.load() && !any_pending(first)) {
            // Nothing ready: wait for the doorbell, or the caller's timeout, read from no clock.
            lock.unlock();
            given = xSemaphoreTake(bell, ticks_of(timeout_ms)) == pdTRUE;
            lock.lock();
            seen = gen_.load();
            first = head_;
        }
    }
    // Take the doorbell back. A ringer that claimed it gives it once, so a pass that did not
    // take that give yet waits for it before the semaphore leaves this stack. A ring after the
    // claim left kRung, which this pass answers.
    given |= bell_.exchange(nullptr) == bell;
    while (!given) given = xSemaphoreTake(bell, portMAX_DELAY) == pdTRUE;
    vSemaphoreDelete(bell);
    // No lock across a callback; a detach since `seen` stops the batch, and the bits it did not
    // reach stay set for the next pass. Each source is read only under its firing mark, so a
    // detach of it has either stopped this walk or waits for it; its successor is taken before
    // its callback runs, which may detach it.
    for (wait_source_t* s = first; s != nullptr;) {
        wait_source_t* next = nullptr;
        const bool live = fire_marked(*s, seen, [&] {
            next = link_of(*s).load(std::memory_order_relaxed);
            const int fd = s->fd.load(std::memory_order_relaxed);
            const int i = index_of(fd);
            if (i < 0) {
                if (fd == wait_source_t::kNoSocket)
                    s->fire(s->ctx, *s, static_cast<std::uint8_t>(ready_t::READ));
                return;
            }
            if (!take_pending(i)) return;
            const std::uint8_t ready =
                ready_of(*s, fd, s->interest.load(std::memory_order_acquire));
            if (ready == 0) return;
            s->fire(s->ctx, *s, ready);
            // Still ready for what it waits on: fired again next pass, with no new event.
            if (s->attached.load(std::memory_order_relaxed) &&
                ready_of(*s, fd, s->interest.load(std::memory_order_acquire)) != 0)
                set_pending(i);
        });
        if (!live) break;
        s = next;
    }
    g_driving = nullptr;
    return true;
}

void wait_module_t::stop() noexcept {
    stopping_.store(true);
    ring();
}

namespace {
/** @brief Ring @p bell : the semaphore to give, claimed by this ring alone, or null with
 *         @ref kRung left for the next pass when no driver is waiting. */
SemaphoreHandle_t claim(std::atomic<void*>& bell) noexcept {
    // One give per wait: the first ring to find the doorbell claims it.
    void* b = bell.load();
    while (b != kRung && !bell.compare_exchange_weak(b, b == nullptr ? kRung : nullptr)) {
    }
    return b == kRung ? nullptr : static_cast<SemaphoreHandle_t>(b);
}
}  // namespace

void wait_module_t::ring() noexcept {
    // The driver's own change, made inside a callback, is read by its next pass before that
    // pass waits, and a stop it makes is read there too: the doorbell is for other tasks.
    if (g_driving == this) return;
    if (SemaphoreHandle_t const b = claim(bell_)) (void)xSemaphoreGive(b);
}

bool wait_module_t::wake_from_isr() noexcept {
    // g_driving is not read: here it is the interrupted task's, and a frame queued while that
    // task runs a callback still needs the mark that keeps its next pass from waiting.
    BaseType_t woken = pdFALSE;
    if (SemaphoreHandle_t const b = claim(bell_)) (void)xSemaphoreGiveFromISR(b, &woken);
    return woken != pdFALSE;
}

}  // namespace tr::net
