/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `tr::net::wait_module_t`, the one owner of every socket wait on a node (ADR-0087 §3,
 *        #2147), and `tr::net::wait_source_t`, one socket's registration with it.
 *
 * A link registers each socket it reads with the node's wait module and owns no thread for it.
 * Whatever drives the module calls @ref tr::net::wait_module_t::run, and every ready source's
 * callback runs there, to completion: the read, the decode, the delivery. The wait has no
 * timeout. It blocks until a socket is ready or @ref tr::net::wait_module_t::stop wakes it,
 * so a quiet node wakes 0 times a second, and the library reads no clock to wait.
 *
 * This is the `wait` seam (#3253), `libtracer/platform/wait.hpp`, as the posix-sockets block
 * declares it for every adapter over socket descriptors. The adapter is the platform's, picked
 * by which translation unit compiles (ADR-0071, never an in-source `#ifdef`):
 *
 * | Target | TU (block) | Wait | Wake |
 * | --- | --- | --- | --- |
 * | Linux host | `wait_epoll.cpp` (epoll) | one `epoll` set, level-triggered | an `eventfd` |
 * | lwIP sockets (ESP-IDF chip) | `wait_lwip.cpp` (lwip-sockets) | lwIP's own socket event
 * callback marks the socket pending (#2148) | a binary semaphore on the driver's stack, given
 * once per burst |
 * | lwIP raw pcbs, `NO_SYS` 1 (bare metal) | `wait_lwip_raw.cpp` (lwip-raw) | lwIP's raw
 * callbacks change the block's descriptor records, which each pass reads (#2149) | none: the
 * pass never waits, as nothing runs beside the application's loop |
 *
 * The two socket adapters run one conformance suite (`wait_module_test`); the lwip-raw adapter,
 * on one executor, runs its block's own suites on lwIP's Unix port built `NO_SYS` 1. On lwIP's
 * sockets the callback runs in lwIP's context and only marks the socket and rings the driver:
 * lwIP has already queued the packet buffer on the socket, and graph code runs on the driver,
 * never in the tcpip task.
 *
 * **Who drives it.** The application, from the thread or task it chooses, by calling
 * @ref tr::net::wait_module_t::run, and a link given that module through its config's `wait`
 * member spawns no thread. On the lwIP adapter that is the only way a socket link waits: a
 * link given no module is refused (`%tr::net::kLinkThreads`, #2148), so a chip spends no task
 * stack on a link; so is one on a build bound to `reclaim_strict_t` (#3383). Any other host
 * build keeps the thread-per-link fallback, a thread of the link's own driving a private
 * module that holds only its sockets, for applications that do not drive a module.
 *
 * **Who pays for the table: the receiving link.** A source's place in the lwIP adapter's list
 * is its own @ref tr::net::wait_source_t::next, in the record its link owns, so each peer is
 * paid by the link it arrived on. The module draws no memory and never grows, on either
 * adapter, so an attach is never refused for want of it (#2147). The link exists only in a
 * build that compiles that adapter (`%tr::net::kListedWaitSources`); an `epoll` build
 * carries none.
 *
 * **A detach waits for its own source only.** The driving thread holds no lock while a callback
 * runs. A @ref tr::net::wait_module_t::detach from another thread waits only for the callback
 * of the source it detaches, if one is in flight, never for the rest of the batch, so a link
 * torn down under a lock that another link's callback takes does not stop either thread. What
 * remains is the wait a link's own receive thread always had: tearing a link down while
 * holding a lock that THAT link's own callback takes still stops both threads, so a caller
 * must not do that. From inside a callback on the same module the detach waits for no callback.
 * Once the module is stopped and its driver has left @ref tr::net::wait_module_t::run no
 * callback is in flight, so it waits for none.
 *
 * **One slow sink delays every link on the module** (ADR-0087 §Consequences): delivery runs
 * inline on the driving thread. A callback that blocks is an application bug the module makes
 * visible.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "libtracer/core/config.hpp"
#include "libtracer/core/park.hpp"
#include "libtracer/core/reclaim.hpp"
#include "libtracer/core/sync.hpp"

namespace tr::net {

/**
 * @brief The empty stand-in for a @ref tr::net::wait_source_t member its build's adapter does
 *        not read (`%tr::net::kListedWaitSources`): @ref tr::net::wait_source_t::next and
 *        @ref tr::net::wait_source_t::attached on the `epoll` adapter,
 *        @ref tr::net::wait_source_t::registered on the lwIP one.
 * @tparam T The member's type on the other adapter: two stand-ins in one record are distinct
 *           types, so neither takes space. It takes and drops that member's initializer.
 */
template <typename T>
struct unlisted_t {
    /** @brief Nothing to hold. */
    constexpr unlisted_t() noexcept = default;
    /** @brief Drops the initializer the member has on the other adapter. */
    constexpr explicit unlisted_t(const T& /*unused*/) noexcept {}
};

/** @brief @p T where the lwIP adapter reads the member (@p Listed true), else its empty
 *         stand-in; @p Listed is `%tr::net::kListedWaitSources` or its negation. */
template <bool Listed, typename T>
using listed_member_t = std::conditional_t<Listed, T, unlisted_t<T>>;

/**
 * @brief Whether a socket link given no wait module waits on a thread of its own: the
 *        thread-per-link fallback, a private module that thread drives (#2147).
 *
 * True on the `epoll` adapter of a host whose reclamation policy defers to dispatch exit
 * (`reclaim_qsbr_t`, the default). False on the lwIP adapter (#2148), where every socket
 * link waits on the node's module, driven by the application's task, and a link given none is
 * refused: a chip spends no task stack on a link. False on a single-executor build too
 * (`%tr::kSingleExecutor`, #2596): a link's own thread would be a second executor beside the
 * one the build's no-op locks rely on. False too under a reclamation policy that does not
 * defer (`reclaim_strict_t`, maintainer decision 2026-12-26, #3383): that policy's
 * precondition is that no second thread runs inside a dispatch frame, and a link thread is
 * one, so a plane torn down while it delivers would free the receiver under it. There the
 * fallback is compiled out and a link given no module is refused the same way. Every input
 * is a compile-time binding, so the fallback needs no knob of its own.
 */
inline constexpr bool kLinkThreads =
    !kListedWaitSources && !::tr::kSingleExecutor && graph::reclaim_policy_t::kDefersToDispatchExit;

/** @brief The readiness bits a @ref tr::net::wait_source_t callback is handed. */
enum class ready_t : std::uint8_t {
    NONE = 0,   /**< @brief Nothing. */
    READ = 1,   /**< @brief Readable, or a listening socket has a connection to accept. */
    WRITE = 2,  /**< @brief Writable, reported only while write interest is armed. */
    HANGUP = 4, /**< @brief The peer hung up or the socket failed: a read reports which. The
                     `epoll` adapter reports it from the kernel; the lwIP adapter from the
                     socket's error mark, or for a socket closed while still attached, and
                     only to a source that waits on something. */
};

/** @brief True when @p set says a read is due: readable, or hung up (the read reports it). */
[[nodiscard]] constexpr bool readable(std::uint8_t set) noexcept {
    return (set & (static_cast<std::uint8_t>(ready_t::READ) |
                   static_cast<std::uint8_t>(ready_t::HANGUP))) != 0;
}

/** @brief True when @p set says the socket is writable. */
[[nodiscard]] constexpr bool writable(std::uint8_t set) noexcept {
    return (set & static_cast<std::uint8_t>(ready_t::WRITE)) != 0;
}

/**
 * @brief One socket registered with a @ref tr::net::wait_module_t, as the `{fire, ctx}`
 *        waiter of ADR-0084 §3 plus the descriptor.
 *
 * The link that owns the socket owns this record and pays for it: on the `epoll` adapter the
 * descriptor it registered (@ref registered), 32 B on a 64-bit host; on the lwIP adapter its
 * place in the list and its attached flag (@ref next, @ref attached), 20 B on a 32-bit chip.
 * Set @ref fire, @ref ctx and @ref fd before @ref wait_module_t::attach, and keep the record
 * alive and unmoved until @ref wait_module_t::detach returns.
 */
struct wait_source_t {
    /**
     * @brief Runs on the driving thread when the socket is ready.
     * @param ctx   The record's @ref ctx.
     * @param self  This record.
     * @param ready The @ref ready_t bits that hold.
     */
    using fire_t = void (*)(void* ctx, wait_source_t& self, std::uint8_t ready);

    fire_t fire; /**< @brief The callback: unset until its owner names it, before an attach. */
    void* ctx = nullptr; /**< @brief Its context: the owning link. */
    /** @brief The next source in the lwIP adapter's list: the receiving link pays for its own
     *         entry, so the module holds no table. Written under the module's lock; the driver
     *         reads it with none, under the source's firing mark, so both go through
     *         `std::atomic_ref`. Left unset until @ref wait_module_t::attach writes it, as
     *         nothing reads it before: a link's constructor spends no store on it. An empty
     *         member, taking no space, in a build without that adapter
     *         (`%tr::net::kListedWaitSources`). Declared ahead of the socket so the record
     *         ends in its flags with either adapter, and an owner can place a flag of its
     *         own in the tail padding (`%tr::net::posix_endpoint_t`, #2827). */
    [[no_unique_address]] listed_member_t<kListedWaitSources, wait_source_t*> next;
    /** @brief The `epoll` adapter's registration: the descriptor @ref wait_module_t::attach
     *         registered, or -1 while detached. Written only under the module's lock: set by
     *         an attach before its add (back to -1 if the add fails), reset by
     *         @ref wait_module_t::disarm once the delete is done or found nothing (any other
     *         refusal keeps it). A disarm deletes this descriptor and `want_write` modifies
     *         it. Read under the lock, except by @ref wait_module_t::want_write , whose
     *         seq_cst read pairs with the attach's seq_cst store (see wait_epoll.cpp). An
     *         empty member on the lwIP adapter.
     */
    [[no_unique_address]] listed_member_t<!kListedWaitSources, std::atomic<int>> registered{-1};
    /** @brief @ref fd of a source with no socket (#2261): a link whose frames reach it in an
     *         interrupt, which queues them and calls @ref wait_module_t::wake_from_isr . Every
     *         pass fires it with @ref ready_t::READ , so its callback first looks whether
     *         anything is queued. The lwip-sockets adapter's alone: the others refuse it. */
    static constexpr int kNoSocket = -2;
    /** @brief The socket; -1 for none yet, @ref kNoSocket for a source that has none. Set before
     * @ref wait_module_t::attach ; once attached, the `epoll` adapter's disarm and `want_write` use
     * @ref registered . Atomic because a link's senders read it too (a server session's fd is this
     * one).
     */
    std::atomic<int> fd{-1};
    /** @brief @ref interest : write interest is armed (@ref wait_module_t::want_write). */
    static constexpr std::uint8_t kWrite = 1;
    /** @brief @ref interest : reads are paused (@ref wait_module_t::pause_reads). */
    static constexpr std::uint8_t kReadsPaused = 2;
    /** @brief The interest as last set: @ref kWrite | @ref kReadsPaused . */
    std::atomic<std::uint8_t> interest{0};
    /** @brief Read interest yields to write interest: while @ref kWrite is armed the source is
     *         not waited on for reading, so a peer whose frames are held is not read until
     *         they drain, and TCP flow control slows it (receiver pays, #3154). Set by the owner
     *         before @ref wait_module_t::attach and never changed while attached. */
    bool pauses_read = false;

    /** @brief Whether interest @p i waits on reading. */
    [[nodiscard]] bool reads(std::uint8_t i) const noexcept {
        return (i & kReadsPaused) == 0 && ((i & kWrite) == 0 || !pauses_read);
    }
    /** @brief The lwIP adapter's: true while attached. Read and written only under the
     *         module's lock, which orders it: set by @ref wait_module_t::attach once the source
     *         is listed, cleared by @ref wait_module_t::disarm . An empty member on the
     *         `epoll` adapter, where @ref registered at -1 says detached. */
    [[no_unique_address]] listed_member_t<kListedWaitSources, std::atomic<bool>> attached{false};
};

/** @brief Nonzero while this thread is inside a @ref wait_module_t::run . */
inline thread_local unsigned g_callback_depth = 0;

/**
 * @brief True on a thread that runs link callbacks: one inside a wait module's `run` (a
 *        link's own thread, or the node module's driver).
 *
 * Nothing that waits for a thread's end or a callback may run here: such a wait could be for a
 * callback that is itself waiting on this one, here or on another link. A link's `shut_down`
 * waits for nothing on any thread (#2813); its destructor, the one join, asserts that it runs
 * off this thread, and the graph's `collect()`, which runs those destructors, returns at once
 * here.
 */
[[nodiscard]] inline bool on_callback_thread() noexcept { return g_callback_depth != 0; }

/**
 * @brief Marks the calling thread as one that runs link callbacks (`%tr::net::on_callback_thread`)
 *        for its lifetime. Every thread that delivers a link's callbacks holds one while it
 *        delivers: a wait module's `run`, a CAN receive thread, the self-heal engine's
 *        liveness publish.
 */
struct callback_thread_scope_t {
    callback_thread_scope_t() noexcept { ++g_callback_depth; }
    ~callback_thread_scope_t() { --g_callback_depth; }
    callback_thread_scope_t(const callback_thread_scope_t&) = delete;
    callback_thread_scope_t& operator=(const callback_thread_scope_t&) = delete;
};

/**
 * @brief The node's one wait module (ADR-0087 §3): every socket wait on the node, with no
 *        timeout.
 *
 * Thread safety: @ref attach, @ref detach, @ref disarm, @ref want_write and @ref stop may be
 * called from any thread, and from inside a callback. A @ref detach from another thread waits for
 * that source's callback if it is in flight, and for nothing else, so once it returns the source's
 * callback never runs again. It must not be called holding a lock that the detached source's
 * own callback takes (see the file's "A detach waits for its own source only"). @ref run is
 * called by one thread at a time.
 */
class wait_module_t {
   public:
    /** @brief Opens the wait and its wake; @ref ok reports whether both opened. Draws no
     *         memory: each attached source carries its own entry. */
    wait_module_t() noexcept;
    /** @brief Closes the wait and its wake. Every source must have been detached and
     *         @ref run must have returned. */
    ~wait_module_t();

    wait_module_t(const wait_module_t&) = delete;
    wait_module_t& operator=(const wait_module_t&) = delete;

    /** @brief True when the wait and its wake both opened. */
    [[nodiscard]] bool ok() const noexcept { return fd_[0] >= 0 && fd_[1] >= 0; }

    /**
     * @brief Start waiting on @p s : the interest `s.interest` holds.
     *
     * Takes the module's lock and waits for no callback. A crossing @ref disarm of @p s lands
     * whole before it (a no-op) or whole after it (the source is off the wait). On `epoll` it
     * reads `s.fd` once, under the lock, and records it in `s.registered` before registering
     * it.
     * On lwIP it chains the module's event callback after the socket's own, under lwIP's
     * core, and marks the socket pending so its first pass reads what lwIP already queued.
     * @retval false The platform refused the registration, or, on the lwIP adapter, the
     *         socket is past lwIP's socket array; nothing was attached, and nobody already
     *         attached was evicted. Neither adapter draws memory, so neither attach nor a
     *         dispatch pass fails for want of it.
     */
    [[nodiscard]] bool attach(wait_source_t& s) noexcept;

    /**
     * @brief Stop waiting on @p s . A no-op for a detached source.
     *
     * From another thread it waits for @p s 's own callback, if it is in flight, and for no
     * other; from inside a callback it waits for none, and the rest of that batch is
     * redelivered next pass.
     */
    void detach(wait_source_t& s) noexcept;

    /**
     * @brief Stop waiting on @p s , waiting for no callback: @ref detach without its wait, from
     *        any thread. A no-op for a detached source. It takes the module's lock, which nobody
     *        holds across a callback or a readiness wait, but which the epoll adapter holds across
     *        its `epoll_ctl`: a disarm may wait behind another link's add or delete, or behind
     *        the lwIP adapter's driver reading its list.
     *
     * On `epoll` it deletes the descriptor @ref attach registered (`s.registered`).
     *
     * A delete refused with EBADF or ENOENT means its owner closed the
     * socket while it was attached: a debug build asserts, and the source detaches, since the
     * kernel drops a registration with its file's last reference. Any other refusal leaves
     * @p s attached (`s.registered` kept), and a debug build asserts too.
     *
     * No new callback of @p s starts once this returns detached, but one already in flight may
     * still be running; a later @ref detach waits it out. A link's `shut_down` calls this, and
     * its destructor calls @ref detach.
     */
    void disarm(wait_source_t& s) noexcept;

    /**
     * @brief Arm or disarm write interest on @p s ; on a source that @ref
     *        wait_source_t::pauses_read , read interest goes off while write interest is armed.
     *
     * A link arms it inside its egress writer role when a write leaves a frame held, so the
     * socket cannot be closed under the call, and disarms it on the driving thread once the
     * frame is out. A no-op when the interest is already as asked. Takes no lock: on `epoll`
     * it modifies the descriptor @ref attach registered (`s.registered`, read seq_cst). On the
     * lwIP adapter arming marks the socket pending, so a send buffer that freed before the
     * arm is still seen; a change made on the module's own driving thread rings nothing, since
     * the next pass reads the marks before it waits, and from any other thread it rings once.
     */
    void want_write(wait_source_t& s, bool on) noexcept;

    /**
     * @brief Pause or resume read interest on @p s , whatever its write interest: a paused
     *        source is not waited on for reading, so a level-triggered wait does not report
     *        bytes its owner will not read yet. Any thread, the same way as @ref want_write ;
     *        the flip is seq_cst, so an owner that pauses and then looks at what it waits
     *        for pairs with a thread that changes that and then looks at the pause.
     */
    void pause_reads(wait_source_t& s, bool on) noexcept;

    /** @brief The longest wait @ref run_once takes, in milliseconds (about 24.8 days): what
     *         @ref run passes. */
    static constexpr std::uint32_t kWaitForever = 0x7FFF'FFFFU;

    /**
     * @brief Dispatch ready sources until @ref stop is called: @ref run_once, again and again,
     *        with @ref kWaitForever. The caller's thread is the node's I/O context, and every
     *        callback runs on it. Returns at once if @ref stop was already called.
     */
    void run() noexcept {
        while (run_once(kWaitForever)) {
        }
    }

    /**
     * @brief One pass: wait up to @p timeout_ms for a ready source or a wake, dispatch what is
     *        ready, and return, so an application loop of its own drives the module.
     *
     * The caller's thread is the node's I/O context for the pass, and every callback runs on
     * it; @ref run is the same pass in a loop, so one thread at a time calls either. The
     * module reads no clock: the caller derives @p timeout_ms from its own, for example from
     * the next due time a server's `sweep` answered. A wake from another thread (an attach,
     * a write interest armed, a @ref stop) ends the wait early. Returns at once with nothing
     * dispatched on a timeout, an interrupted wait or a pass whose sources were not ready.
     *
     * On the lwip-raw adapter (`NO_SYS` 1) the pass never waits and reads no @p timeout_ms :
     * nothing beside the application's loop could end a wait, so the loop sleeps on its own.
     *
     * @param timeout_ms The longest wait, in milliseconds; 0 only looks.
     * @retval false @ref stop was called: nothing was waited for or dispatched.
     */
    bool run_once(std::uint32_t timeout_ms) noexcept;

    /**
     * @brief End the wait of a blocked @ref run_once (or of @ref run 's current pass) early,
     *        so an application's own work, posted from another task, is looked at now.
     *
     * Thread-safe: any task may call it, at any time. Called on the driving thread it does
     * nothing on the lwIP adapter, since that thread looks again before it waits; on `epoll` it
     * makes the next pass return at once, which is harmless. Not ISR-safe on either adapter:
     * it is an `eventfd` write or, on lwIP, a semaphore give; an interrupt calls
     * @ref wake_from_isr . Wakes coalesce: several before a pass end one wait.
     */
    void wake() noexcept { ring(); }

    /**
     * @brief @ref wake from an interrupt handler (#2261), after it queued what a source with no
     *        socket (@ref wait_source_t::kNoSocket ) reads. Any number before a pass cost one
     *        semaphore give.
     *
     * Defined by the lwip-sockets adapter alone; a program that calls it on another does not
     * link.
     * @return Whether the wake readied a task above the interrupted one: what the handler
     *         passes to `portYIELD_FROM_ISR` or returns to its driver.
     */
    [[nodiscard]] bool wake_from_isr() noexcept;

    /** @brief Make @ref run return, and every later @ref run_once answer false: wakes a
     *         blocked pass. Idempotent. */
    void stop() noexcept;

   private:
    /**
     * @brief The driver's one fire: mark @p s firing, then run @p fire (which may read @p s
     *        and calls its callback) unless a detach was made since the batch's generation
     *        @p seen .
     * @return False when one was, and the rest of the batch is left for the next pass.
     *
     * The mark is in the module's own memory, never in the source, and it is stored before the
     * generation is re-read, as a detach bumps the generation before it reads the mark (all
     * sequentially consistent): either this sees the detach and never touches @p s , or the
     * detach sees the mark and waits for this one callback. A detach that waits is woken by a
     * notify, sent only while one is waiting.
     */
    template <class Fire>
    bool fire_marked(wait_source_t& s, std::uint32_t seen, Fire&& fire) noexcept {
        firing_.store(&s);
        const bool live = gen_.load() == seen;
        if (live) fire();
        firing_.store(nullptr);
        if (waiters_.load() != 0) park_wake(firing_);
        return live;
    }
    /** @brief After a detach of @p s : block until its callback is not running, unless the
     *         caller runs link callbacks itself (`%tr::net::on_callback_thread`), the driver
     *         included, whose own callback this may be. A blocking wait, never a spin, so a
     *         caller above the driver's priority on one core does not starve it; parked
     *         through `%tr::park_wait`, as `std::atomic::wait` costs an MCU libstdc++'s 2 KB
     *         waiter table (#2507). */
    void await_quiet(const wait_source_t& s) noexcept {
        if (on_callback_thread()) return;
        waiters_.fetch_add(1);
        for (const wait_source_t* f = firing_.load(); f == &s; f = firing_.load())
            park_wait(firing_, f, std::memory_order_seq_cst);
        waiters_.fetch_sub(1);
    }
    /** @brief Wake a blocked pass (@ref wake, the stop and, on the lwIP adapter, a change
     *         made off its driving thread: the driver reads the pending marks before it waits
     *         again, so a change it makes itself needs no wake). */
    void ring() noexcept;

    /** @brief The `epoll` adapter's two descriptors: the set and its `eventfd`. The lwIP
     *         adapter opens none and holds 0 in both, so @ref ok holds. */
    int fd_[2] = {-1, -1};
    /** @brief The lwIP adapter's doorbell: the semaphore its driver waits on during a pass,
     *         published before it reads the pending marks, and claimed by the first ring of a
     *         burst (null once claimed, or between passes; a ring that finds no driver
     *         waiting leaves a mark there, so the next pass does not wait). An empty member on
     *         `epoll`. */
    [[no_unique_address]] listed_member_t<kListedWaitSources, std::atomic<void*>> bell_{};
    /** @brief Bumped by every detach: a batch taken before a bump may name a source that is
     *         gone, so it is dropped. */
    std::atomic<std::uint32_t> gen_{0};
    /** @brief The source whose callback the driver is running, or about to: what a detach
     *         from another thread waits on, so it waits for that source alone. Kept in the
     *         module, never in the source, so the driver never writes to a source a finished
     *         detach may have freed. Null between callbacks. */
    std::atomic<const wait_source_t*> firing_{nullptr};
    /** @brief Detaches blocked waiting for a callback: the driver notifies only while one is. */
    std::atomic<std::uint32_t> waiters_{0};
    std::atomic<bool> stopping_{false}; /**< @brief Set by @ref stop. */
    /** @brief Serializes attach and disarm; the lwIP adapter's driver holds it while it reads
     *         its list head and pending marks, never across a callback or its wait. A leaf: nothing
     * under it calls out, waits for the driver, allocates through a seam or takes another lock. */
    tr::mutex_t m_;
    /** @brief The lwIP adapter's list of attached sources, linked through their own
     *         @ref wait_source_t::next (null on epoll). Under `m_`. */
    wait_source_t* head_ = nullptr;
};

}  // namespace tr::net
