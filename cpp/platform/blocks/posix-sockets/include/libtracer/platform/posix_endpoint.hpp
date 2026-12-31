/**
 * @file
 * @brief The wait and endpoint scaffold every POSIX socket transport shares.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * posix_endpoint — the wait/endpoint scaffold every POSIX socket
 * transport shares (udp / tcp / ws server / ws client). One home for putting a
 * link's sockets on a wait module with no timeout (`%wait.hpp`, #2147), on the
 * node's module or a thread-per-link fallback; the transports keep what
 * is genuinely theirs (fds, receivers, counters, framing). The STREAM
 * transports additionally share the one-peer fd/teardown discipline —
 * stream_endpoint_t below owns that layer (the peer-fd atomic, the write
 * mutex, the teardown-under-write-lock ordering, the one-peer accept loop);
 * udp keeps its datagram shape (one connectionless fd, no peer teardown).
 * The MULTI-peer stream servers (tcp / ws) layer one more tier on top —
 * slot_server_t, the slot vector + accept/poll/teardown machinery and the
 * peer query trio (#871); only their framing and handshake differ, and
 * those are its two variance points. The ADR-0044 BUS FACET is a tier below
 * that again (bus_slot_server_t / flat_slot_server_t, selected by
 * stream_server_base_t), so a build with no bus module carries a listener
 * whose layout does not contain it (#1438).
 */
#pragma once

#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "libtracer/common/egress.hpp"
#include "libtracer/common/frame_ingress.hpp"
#include "libtracer/core/function_ref.hpp"
#include "libtracer/core/inline_fn.hpp"
#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_poly_ptr.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/platform/wait.hpp"

/** @brief The POSIX scatter-gather descriptor (`<sys/uio.h>`), forward-declared
 *         so this header need not pull the system socket headers in. */
struct iovec;
/** @brief The POSIX IPv4 address (`<netinet/in.h>`), forward-declared for the same reason. */
struct in_addr;

namespace tr::detail {

/**
 * @brief TEST SEAM: consulted immediately before each `send(2)`/`sendmsg(2)` the full-write
 *        helpers issue; a non-zero return makes that ONE attempt fail with that errno
 *        instead of reaching the kernel (#948).
 *
 * The write-fault classification exists for errnos a healthy host kernel never produces here
 * — a call this library got WRONG (`EOPNOTSUPP` from an lwIP `sendmsg` handed a flag it does
 * not implement, `EINVAL`, …). glibc produces none of them, so the classification's arms are
 * unreachable without injection and any host test of them would be vacuous by construction.
 * This is their failure-injection tool: return the errno to fake, or 0 to let the real
 * syscall run.
 *
 * Same shape as its neighbour @ref probe_fail_hook_t::hook (and it lives in the same namespace
 * deliberately: `tr::net::detail` would SHADOW this one for every unqualified `detail::`
 * lookup inside `tr::net`, of which `transport.hpp` and `transport_tcp.cpp` already have
 * several). Install it before any endpoint thread starts, and never write it while one runs:
 * a driving thread reads it unlocked. A test that wants it to stop firing makes the installed
 * hook inert (return 0) rather than clearing it. Consulted only when the build binds
 * `%tr::graph::default_config_t::kFaultInjection` (#1719); a default build carries no branch
 * for it and emits no definition of it.
 */
struct write_fault_inject_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline int (*hook)() noexcept = nullptr;
    /** @brief What `%tr::detail::fire_fault_hook` answers unarmed: the real syscall runs. */
    static constexpr int kUnarmed = 0;
};

}  // namespace tr::detail

namespace tr::net::detail {

#ifdef LIBTRACER_SEND_BY_REF_MIN
/** @brief The smallest record a stream write hands the socket layer by reference (#3353): the
 *         platform's compile-time policy, set by a socket layer that sends by reference. */
inline constexpr std::size_t kSendByRefMin = LIBTRACER_SEND_BY_REF_MIN;
#else
/** @brief No socket layer sends by reference in this build (#3353): every write copies, and
 *         every branch that reads this compiles out. */
inline constexpr std::size_t kSendByRefMin = SIZE_MAX;
#endif

}  // namespace tr::net::detail

namespace tr::net {

namespace detail {
/**
 * @brief Test seam: called by a stream server's accept on its driving thread right after it
 *        has taken a session slot (growing the table for a new one), with no lock held and
 *        before the session goes on the wait. A test parks the accept here to order another
 *        thread's teardown after the growth.
 *
 * Install it before the peer that should trip it connects, and clear it before the test
 * returns; consulted only when the build binds
 * `%tr::graph::default_config_t::kFaultInjection` (#1719).
 */
struct slot_taken_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() = nullptr;
};

/**
 * @brief Test seam: called by a stream server's slot teardown once it has cleared the
 *        session's `open` flag and before it closes the session's egress, with no lock held. A
 *        test parks one teardown here to run another on the same session meanwhile.
 *
 * Same rules as @ref slot_taken_hook_t::hook .
 */
struct slot_teardown_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() = nullptr;
};

/**
 * @brief Test seam: called by a stream server's send to ONE session once the session is
 *        resolved and before its frame is offered to the session's egress, with no lock held. A
 *        test parks the send here to let the session leave and another take its slot.
 *
 * Same rules as @ref slot_taken_hook_t::hook .
 */
struct directed_send_hook_t {
    /** @brief The armed hook, or null when no test has armed it. */
    static inline void (*hook)() = nullptr;
};
}  // namespace detail

/**
 * @brief The malformed-call write-fault tally of the POSIX stream transports (#948).
 *
 * Process-wide, because the fault it counts is a defect in libtracer's OWN syscall
 * arguments rather than a property of any one connection — the full-write helpers are
 * static and shared by every stream transport, and a non-zero count means the same bug on
 * all of them.
 */
struct write_fault_stats_t {
    /**
     * @brief How many `send`/`sendmsg` attempts failed with an errno that means "this call
     *        was malformed", not "this socket is dead".
     *
     * Non-zero is ALWAYS a libtracer defect (or an unsupported platform syscall surface):
     * the frame was abandoned on a socket that was still alive. Zero on every supported
     * target.
     */
    std::uint64_t malformed_calls = 0;
    int last_errno = 0; /**< @brief The errno of the most recent such fault (0 = none yet) —
                                    what the defect actually was, e.g. `EOPNOTSUPP`. */
};

/**
 * @brief Read the `write_fault_stats`_t tally (relaxed; a diagnostic read, not a
 *        synchronizer).
 */
[[nodiscard]] write_fault_stats_t write_fault_stats() noexcept;

/**
 * @brief Parse the dotted-quad IPv4 @p host into @p out — `inet_pton` over a view.
 *
 * The socket transports take their peer address as a `std::string_view` (ADR-0083 Q15,
 * #1780); `inet_pton` wants a terminated string, so the text is copied into a stack buffer
 * of `INET_ADDRSTRLEN` bytes first. Nothing is allocated.
 * @retval false @p host is not a dotted quad (too long for one included); @p out is unchanged.
 */
[[nodiscard]] bool parse_ipv4(std::string_view host, ::in_addr& out) noexcept;

/**
 * @brief The concurrent-peer admission cap of a stream server that was given none (RFC-0006).
 *
 * A deployment injects its own `max_peers`, and that number alone is the cap: a newcomer past
 * it is refused, and no admitted peer is ever evicted for it. The cap is a RAM decision alone:
 * no write waits (#2144, #2252), so the peers it admits never add up to blocking. `0` asks for
 * this default instead.
 */
inline constexpr std::size_t kDefaultMaxPeers = 100;

/**
 * @brief How a full-record write to one peer ended (#838).
 *
 * The stream transports need more than "it returned": a record that only PARTLY reached
 * the socket has desynced that stream's framing permanently (every later byte parses under
 * the wrong length), which is a different fault class from a record that never started —
 * and both are different from the peer simply being gone.
 */
enum class write_outcome_t : std::uint8_t {
    COMPLETE, /**< @brief Every byte of the record reached the socket. */
    STALLED,  /**< @brief The socket filled with the record unfinished — the peer is not
                          taking bytes right now. */
    FAILED,   /**< @brief Abandoned: the call itself was rejected (counted in
                          `write_fault_stats`); the socket is fine. */
    GONE,     /**< @brief Abandoned: the socket is dead (#66 lifecycle). */
};

/**
 * @brief The result of one full-record write — its outcome plus whether the stream
 *        survived it (#838).
 */
struct write_result_t {
    write_outcome_t outcome = write_outcome_t::COMPLETE; /**< @brief How the write ended. */
    /**
     * @brief Bytes of the record that reached the socket.
     *
     * Short of the record's length on a STALLED write, this is where the rest resumes: the
     * egress keeps the frame and its offset (#2144), so a part write is never a desync on a
     * live connection. On a FAILED one, non-zero means the peer holds a header whose payload
     * will never arrive.
     */
    std::size_t moved = 0;
};

/**
 * @brief The shared wait scaffold of the POSIX socket transports (#2147).
 *
 * A protected base (inherited privately by the concrete transports) that puts the link's
 * sockets on a @ref wait_module_t : the node's, when the link's config names one, and the link
 * then owns no thread; otherwise a private module driven by one thread of the link's own (the
 * thread-per-link fallback adapter). Either way the wait has no timeout and every callback
 * runs on the module's driving thread.
 *
 * **Teardown invariant (derived destructors):** call @ref stop_and_join FIRST, before
 * releasing ANY resource a callback touches (sockets, receivers, buffers). It detaches the
 * link's sources, which waits out a callback in flight, so none runs once it returns.
 *
 * **Lifetime rules:** a `shut_down` only shuts down, on every thread: it waits for nothing and
 * closes nothing (#2813). A link's descriptors stay owned and open until its destructor runs,
 * and the destructor is the one join.
 *
 * Stream transports (tcp / ws) layer the shared one-peer fd/teardown discipline on top via
 * @ref stream_endpoint_t — the write-serialization and teardown-under-role invariants live
 * there, with the code.
 */
class posix_endpoint_t {
   protected:
    /** @brief Constructs not yet waiting.
     *  @param node The node's wait module, or null for the thread-per-link fallback (a build
     *              without `%tr::net::kLinkThreads` refuses null at @ref start). It must
     *              outlive the link. */
    explicit posix_endpoint_t(wait_module_t* node = nullptr) noexcept : node_(node) {}

    /** @brief Stops a fallback thread as a last resort; derived destructors have already
     *         called @ref stop_and_join (see the teardown invariant above). */
    ~posix_endpoint_t();

    posix_endpoint_t(const posix_endpoint_t&) = delete;
    posix_endpoint_t& operator=(const posix_endpoint_t&) = delete;

    /**
     * @brief Begin waiting: on the node's module, or on a private one driven by a thread of
     *        the link's own. Call at most once, before the first @ref attach.
     *
     * The fallback's thread spawns through @ref static_thread_t (#2288), never `std::thread`,
     * whose constructor throws on failure (an `abort` under `-fno-exceptions`). Its private
     * module and, on ESP-IDF, its task block and stack are drawn from @p src.
     *
     * @param stack_size The fallback thread's stack in bytes, 0 for the platform default
     *                   (ignored on the node's module, whose driver is the application's).
     * @param src        The link's `link_memory_t::stack`. It MUST outlive @ref stop_and_join.
     * @retval false The private module or its thread was refused, or the link was given no
     *         module on a build without link threads (`%tr::net::kLinkThreads`: the lwIP
     *         adapter's, #2148, a single-executor build's, #2596, or any build bound to
     *         `reclaim_strict_t`, #3383): nothing waits and no thread starts. The caller MUST
     *         report it, by leaving the link inert (`ok()` false) or bringing it down.
     */
    [[nodiscard]] bool start(std::size_t stack_size, mem::block_source_t& src);

    /**
     * @brief Put @p s (socket @p fd , callback @p fire with this link as context) on the wait.
     *
     * @p write arms write interest for the first turn. A write interest armed on @p s since
     * @ref start (a send held between the two) is kept, never cleared here.
     *
     * A shut link stays off the wait (#2813): a callback that was already running when the
     * link was shut down (an accept, or a listener put back after its peer left) attaches
     * after the shut-down's disarm, so it takes @p s off again. The mark is read after the
     * attach. A first attach may also meet a shut-down that finds no module to disarm on, since
     * @ref start had not stored it. The store of the module and the read of the mark here, and
     * @ref stop_waiting's store of the mark and load of the module, are all seq_cst, so either
     * this call sees the link shut and undoes its own attach, or the shut-down sees the module
     * and its disarm, ordered by the module's lock, follows the attach (the cases are beside
     * the code).
     * @retval false The module refused it, or the link is shut: the caller treats the socket
     *         as gone.
     */
    [[nodiscard]] bool attach(wait_source_t& s, int fd, wait_source_t::fire_t fire,
                              bool write = false) noexcept;

    /** @brief The module this link waits on, or null before @ref start. */
    [[nodiscard]] wait_module_t* waiting() const noexcept {
        return wait_.load(std::memory_order_acquire);
    }

    /** @brief The module this link waits on (valid after @ref start). */
    [[nodiscard]] wait_module_t& waiter() noexcept {
        return *wait_.load(std::memory_order_acquire);
    }

    /**
     * @brief Arm write interest on @p s, from inside the egress writer role, once a write
     *        left a frame held and the peer reports it (`egress_t::send`'s `arm`). Before
     *        @ref start it does nothing: the first attach arms it.
     */
    void arm_write(wait_source_t& s) noexcept {
        if (wait_module_t* const w = wait_.load(std::memory_order_acquire)) w->want_write(s, true);
    }

    /**
     * @brief Pause reading @p s while @p egress is busy (#3154), so a level-triggered wait
     *        does not report bytes nobody reads yet. Driving thread.
     * @return True when it stays paused; false when the egress went idle meanwhile, the
     *         pause is lifted again and the caller reads on.
     */
    bool pause_reads_while_busy(wait_source_t& s, const egress_peer_t& egress) noexcept;

    /**
     * @brief Stop waiting and wait it out (idempotent): @ref stop_waiting , then join the
     *        fallback thread and detach @ref src_ , which waits out its callback in flight on
     *        the node's module. MUST be the FIRST act of every derived destructor, which runs
     *        off every callback thread (asserted): the link's one join.
     */
    void stop_and_join();

    /**
     * @brief Stop waiting for a `shut_down`, waiting for nothing (idempotent): mark the link
     *        shut, stop the fallback's driver and take @ref src_ off the wait
     *        (`%wait_module_t::disarm`). A callback in flight may still run; a shut link's
     *        descriptors are shut down and stay open, and its destructor closes them after
     *        its join.
     * @note Out of line (`noinline`): every destructor and `shut_down` calls this one body.
     */
    [[gnu::noinline]] void stop_waiting();

    /** @brief Give a socket @p fd back that @p slot held: closed, unless the link is shut,
     *         when it stays open in @p slot for the destructor to close. */
    void release_fd(std::atomic<int>& slot, int fd) noexcept;

    /** @brief Shut a listening socket @p fd down for a `shut_down` (none when negative): the
     *         destructor closes it. */
    static void release_listen(int fd) noexcept;

    /** @brief True once a teardown shut the link: its buffers and descriptors are left for
     *         the destructor. */
    [[nodiscard]] bool shut() const noexcept { return shut_.load(std::memory_order_relaxed); }
    /** @brief @ref shut, read seq_cst: for a check that must be ordered against the mark a
     *         teardown stores before it walks the link. */
    [[nodiscard]] bool shut_seq() const noexcept { return shut_.load(std::memory_order_seq_cst); }

    /**
     * @brief The link's own socket's registration: a datagram socket, a dialled connection,
     *        or a listening socket. Its context is the link. Potentially overlapping, so the
     *        shut flag declared after it sits in its tail padding (#2827).
     */
    [[no_unique_address]] wait_source_t src_;

   private:
    /** @brief The fallback thread's body: drive the private module. */
    static void thread_entry(void* fallback);

    /** @brief Set by @ref stop_waiting : from then on no descriptor of the link is closed
     *         before its destructor. Declared right after @ref src_ , in the registration's
     *         tail padding, so the flag costs the link no bytes (the `static_assert` below the
     *         class). */
    std::atomic<bool> shut_{false};
    wait_module_t* node_; /**< @brief The node's module, or null. */
    /** @brief The module waited on, published by @ref start. */
    std::atomic<wait_module_t*> wait_{nullptr};
    /** @brief The fallback's private module and its thread, defined in the source file. */
    struct fallback_t;
    /** @brief The fallback's state, drawn from the link's `link_memory_t::stack` in
     *         @ref start; null on the node's module, which needs none of it. One pointer, so
     *         a link on the node's module pays nothing for the fallback it does not use, and
     *         an empty member on a build without link threads (`%tr::net::kLinkThreads`). */
    [[no_unique_address]] listed_member_t<kLinkThreads, fallback_t*> fallback_{};
    /** @brief The fallback state (`fallback_`), or null on a build without link threads. */
    [[nodiscard]] fallback_t* fallback() const noexcept {
        return [](const auto& f) -> fallback_t* {
            if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(f)>>)
                return f;
            else
                return nullptr;
        }(fallback_);
    }
};

// A link pays its registration and three pointers, nothing more: the shut flag lives in the
// registration's tail padding, on every target and with or without the listed adapter. A
// member that does not fit there grows every POSIX link (#2827). A build without link threads
// pays two: it holds no fallback (#2148).
static_assert(sizeof(posix_endpoint_t) ==
                  sizeof(wait_source_t) + (kLinkThreads ? 3 : 2) * sizeof(void*),
              "posix_endpoint_t is its registration plus three pointers (56 B on an x86-64 "
              "Linux host), or two without link threads (28 B on esp32c6 with the lwIP "
              "adapter): a member here grows every POSIX link and its ledger rows (#2827)");

/**
 * @brief The one-peer fd/teardown discipline every POSIX STREAM transport
 *        shares (tcp dial+listen, ws server, ws client).
 *
 * Owns the live peer fd (@ref conn_fd_) and the link's egress (@ref egress_, ADR-0087 §2),
 * and is the ONE home of the invariants that keep a concurrent `send()` and the driving thread's
 * connection teardown safe against each other:
 *
 * **Write-serialization invariant:** every write to a peer fd is made by the sender holding
 * that peer's egress WRITER ROLE (@ref egress_send), elected by try-lock: a sender that finds
 * the peer idle writes its own record, one that finds a write in flight queues a reference
 * and returns. So two senders never interleave records on the stream and no publisher waits
 * on another publisher's write. A record the socket cuts short keeps its frame and offset,
 * and the rest goes on the peer's next turn, so a part write never desyncs the framing.
 *
 * **One open per peer session:** a dialer's peer opens once, in its constructor (a ws
 * client's with its Upgrade request as the first frame); a listener's stays closed until an
 * accept publishes the fd, and opens once there. A dialer's connect does not block (#2857):
 * @ref start_dial starts it, and a readiness turn finishes it (@ref finish_dial) when the
 * dial is up — the connect, or the kind's own opening handshake after it. Until then a send
 * is a counted drop. Each open
 * is closed once, at the peer's teardown or in the destructor. A send with no peer sheds,
 * counted.
 *
 * **Teardown-under-role invariant:** a driving thread that closes the peer fd first
 * `shutdown(2)`s it (an in-flight write returns), then closes the peer's egress — which waits
 * for the writer role to be let go — and only then resets @ref conn_fd_ to -1 and
 * `close(2)`s it (@ref teardown_peer). So a sender never writes to (or reads) a closed or
 * reused fd, and the shared write mutex is gone.
 *
 * The one-peer listener shape (accept → per-peer setup → serve → teardown →
 * listen again), on the wait module, lives here too (@ref accept_one,
 * @ref relisten). A protected base, inherited
 * privately by the concrete stream transports; udp stays on plain
 * posix_endpoint_t — a datagram socket has no per-peer fd to tear down and
 * its single-syscall sends need no serialization.
 */
class stream_endpoint_t : protected posix_endpoint_t {
   protected:
    /** @brief Constructs a dialer with no peer connected (@ref conn_fd_ = -1); the egress
     *         draws from the process net sub-pool. */
    stream_endpoint_t() : stream_endpoint_t(mem::net_source()) {}

    /**
     * @brief Constructs with no peer connected, the egress drawing from @p tx_src.
     *
     * @param tx_src The link's egress store: every shared frame, each (peer, vertex) ring,
     *               and a frame's gather overflow (@ref write_frame).
     * @param dials  This endpoint dials its one peer: the peer opens here, its one open, and
     *               a send before the dial is up, or after it failed, sheds, counted. A
     *               listener passes false and its peer stays closed until there is a
     *               connection: a one-peer listener's opens at each accept
     *               (@ref accept_one), and a multi-peer server keeps one peer per session. A
     *               dialer whose connection opens with a frame of its own (the ws client's
     *               Upgrade request) passes false too, and opens the peer with it.
     * @param node   The node's wait module, or null for a thread of the link's own
     *               (@ref posix_endpoint_t).
     */
    explicit stream_endpoint_t(mem::block_source_t& tx_src, bool dials = true,
                               wait_module_t* node = nullptr)
        : posix_endpoint_t(node), egress_(tx_src) {
        if (dials) egress_.open(peer_);
    }

    /**
     * @brief Closes a leftover peer fd (one the driving thread never tore down).
     *
     * Runs AFTER the derived destructor, whose first act was stop_and_join
     * (the posix_endpoint_t teardown invariant) — so no thread can race this.
     * A normally-torn-down connection already reset @ref conn_fd_ to -1 and
     * this is a no-op; it only catches a never-spawned thread (a failed dial /
     * handshake left the fd parked) so nothing double-closes.
     */
    ~stream_endpoint_t();

    stream_endpoint_t(const stream_endpoint_t&) = delete;
    stream_endpoint_t& operator=(const stream_endpoint_t&) = delete;

    /**
     * @brief Write what the socket takes now of @p bytes to @p fd, never waiting (#2252).
     *
     * One nonblocking write per call, with the flags of the build's socket layer (#3127:
     * `MSG_DONTWAIT`, plus `MSG_NOSIGNAL` where the C library's sockets can raise SIGPIPE),
     * looped while the socket keeps taking bytes. A full socket ends the write as
     * `STALLED` with the bytes it took, so no caller waits on a peer that stopped reading,
     * and no write reads a clock. A socket-dead errno drops the rest silently (link-down is
     * #66 lifecycle); every OTHER errno means the call itself was malformed: it abandons the
     * rest too, and is counted in `write_fault_stats()` rather than mistaken for a
     * disconnect (#948).
     *
     * @param fd    The destination fd; a negative fd is a no-op.
     * @param bytes The bytes to write.
     * @return How the write ended, and how many bytes reached the socket.
     */
    static write_result_t write_all(int fd, std::span<const std::byte> bytes);

    /**
     * @brief Write the gathered @p vec entries to @p fd as ONE record, never waiting — the
     *        zero-copy scatter-gather twin of @ref write_all.
     *
     * `sendmsg(2)` emits every iovec in one syscall; a stream write may stop anywhere, so the
     * loop resumes from the first unwritten byte while the socket takes more. @p vec is
     * READ-ONLY (#932): the gather is NOT consumed, so the same array may be fanned to many
     * fds with no per-fd copy. The same ONE write-fault policy as @ref write_all (#948). Each
     * call carries the calling thread's @ref more_follows_t hint (#3225).
     *
     * @param fd  The destination fd; a negative fd is a no-op.
     * @param vec The entries to gather, in order, as ONE record.
     * @return How the write ended, and how many bytes reached the socket.
     */
    static write_result_t write_all_iov(int fd, std::span<const ::iovec> vec);

    /**
     * @brief One egress write turn: @p f from its byte @p off, gathered as one write — the
     *        copied head, then a kept value's links straight from the published block.
     *
     * The gather table is inline; its overflow comes from the egress store (`egress_t::source`) and
     * is refused rather than thrown, which writes nothing and reports a failed turn (a shed frame,
     * never a desync). On a build with a link I/O pool (`%mem::kLinkIoBytes`) nothing is drawn: a
     * frame of more spans than the table holds, or a staged one, goes out in several writes, each
     * but the last held for the next (@ref more_follows_t), so a full pool cannot refuse a frame
     * that is part-written (#3505).
     *
     * @param fd  The destination fd.
     * @param f   The frame.
     * @param off Bytes of @p f already on the wire.
     */
    egress_step_t write_frame(int fd, const egress_frame_t& f, std::size_t off);

    /**
     * @brief One egress write turn of the caller's own gathered record (the direct write).
     * @see write_all_iov for the parameters.
     */
    static egress_step_t write_gather(int fd, std::span<const ::iovec> vec);

    /**
     * @brief @ref write_gather , given the builder of the send's shared frame.
     *
     * When the build sends by reference (`%detail::kSendByRefMin`, #3353) and @p vec holds
     * at least that many bytes, the turn writes the shared frame @p frame builds instead, so
     * that the socket layer may keep it until the peer acknowledges it and a fan-out's
     * sessions share one block; a frame refused falls back to @p vec . Otherwise @p frame is
     * not called, and the turn is @ref write_gather itself.
     *
     * @tparam Frame Callable `egress_frame_t*()`: an `%egress_once_t`, or a
     *               `function_ref_t` to one.
     */
    template <class Frame>
    egress_step_t write_gather(int fd, std::span<const ::iovec> vec, Frame& frame) {
        if constexpr (detail::kSendByRefMin != SIZE_MAX) {
            std::size_t bytes = 0;
            for (const ::iovec& v : vec) bytes += v.iov_len;
            if (bytes >= detail::kSendByRefMin)
                if (const egress_frame_t* const f = frame()) return write_frame(fd, *f, 0);
        }
        (void)frame;
        return write_gather(fd, vec);
    }

    /**
     * @brief A shared frame of the gathered record @p rec: what comes before @p value's links
     *        is copied, and @p value (whose non-empty links end @p rec) is kept by reference.
     * @return The frame, or null when the egress store refused it.
     */
    [[nodiscard]] egress_frame_t* frame_of(std::span<const ::iovec> rec,
                                           const graph::value_t* value = nullptr) const;

    /**
     * @brief Lay a retained send's record out as spans: @p head, then @p value's links.
     * @return The span count, or `parts.size() + 1` when it does not fit (the caller takes
     *         the base's copy path, `transport_t::send(head, value, lane)`).
     */
    [[nodiscard]] static std::size_t retained_parts(
        std::span<std::span<const std::byte>> parts,
        std::span<const std::span<const std::byte>> head, const graph::value_t& value) noexcept;

    /**
     * @brief Account one egress call (#838, #2144): every shed frame is a counted `dropped_tx`,
     * every turn that found the socket full and moved nothing a `stalled_tx_`.
     */
    void note_egress(const egress_result_t& r) noexcept;

    /**
     * @brief Condemn a peer that earned it: `shutdown(SHUT_RDWR)` its socket — the egress's
     *        `condemn` hook, run inside the writer role (#838, #2144).
     *
     * Shutdown, never close: it takes effect on this line, needs no cooperation from the
     * stalled socket, makes every later write fail at once and raises the readable-at-EOF the
     * driving thread turns into the ordinary remote-departure teardown (the same path
     * @ref slot_server_t::close_peer uses). A negative fd is a no-op.
     */
    static void condemn_fd(int fd) noexcept;

    /**
     * @brief The one-peer @ref transport_t::sweep (#2198, #2481): a dialer's, or a one-peer
     *        listener's, under the slot server's rule. The peer owes TX while a frame of ours
     *        is held on the wire, and RX while a frame of its own is begun and not finished
     *        (@ref rx_owed_, #2812); one that owed a direction and moved no byte in it since
     *        the last check is frozen. A frozen peer is shut down inside its writer role, so
     *        the driving thread runs the ordinary teardown, and counted in
     *        @ref frozen_closed_.
     * A connect still in flight owes the connection, and one that moved nothing for a window
     * is abandoned (#2857): its socket is shut down where the platform allows, and the link
     * goes down at once whether it does or not (lwIP cannot shut a connect in flight down;
     * that socket ends when lwIP's own connect gives up, and is closed then).
     * @param abandoned Set when this call abandoned a connect: the caller reports the link
     *                  down, with no lock held.
     * @return When the peer is next due, 0 when it owes nothing or was closed.
     */
    std::uint64_t sweep_one(std::uint64_t now, std::uint64_t deadline, bool* abandoned = nullptr);

    /** @brief Record @p s 's bytes in @p moved, a peer's TX progress flag (#2198); returns
     *         @p s. */
    static egress_step_t note_moved(std::atomic<bool>& moved, egress_step_t s) noexcept {
        if (s.moved != 0) moved.store(true, std::memory_order_relaxed);
        return s;
    }

    /**
     * @brief Put one record on the wire toward the ONE peer through its egress (ADR-0087 §2).
     *
     * The single-peer senders' one door. A publisher that finds the peer idle takes the
     * writer role and writes its record straight from its own memory through @p direct, with
     * the fd read inside the role; one that finds a write in flight puts a reference to the
     * shared frame @p frame builds in the peer's ring and returns at once. So no publisher
     * waits on another publisher's write to a stalled peer (#1619), and the writer itself
     * never waits (#2252): what the socket did not take stays held, and the driving thread
     * resumes it on writability.
     *
     * @tparam Direct Callable `egress_step_t(int fd, function_ref_t<egress_frame_t*()> frame)`:
     *                write the caller's own record; @p frame is the send's frame builder,
     *                which a write by reference uses (@ref write_gather , #3353).
     * @param frame  Builds the shared frame (the record copied, a kept value by reference)
     *               when the record has to wait.
     * @param epoch  The connection the record is for (`link_epoch_t::of`, read at the send's
     *               entry): a record whose connection has departed is shed, counted. Asked
     *               inside the egress, where the peer cannot close and reopen: the departure
     *               moves the word before it closes the egress, and each open releases to the
     *               claim or lane lock held here, so one load decides it.
     * @param lane   The ring it waits in: its vertex's, or the control lane (a default).
     */
    template <class Direct>
    void egress_send(function_ref_t<egress_frame_t*()> frame, Direct&& direct, std::uint32_t epoch,
                     const graph::delivery_lane_t& lane = {}) {
        // A dial not yet up (#2857) => a counted drop: the link is down until it is, and no
        // record waits for it. A dial leaves kDialing once, so one that reads none here stays
        // none for this connection.
        if (dial_pending()) {
            drops_.count_dropped_tx();
            return;
        }
        int fd = -1;
        const egress_result_t r = egress_.send(
            peer_, lane, frame,
            [&](function_ref_t<egress_frame_t*()> built) {
                // No peer (the dial failed, or torn down) => a counted drop.
                fd = conn_fd_.load(std::memory_order_acquire);
                if (fd < 0) return egress_step_t{0, false, true};
                return note_moved(tx_moved_, std::forward<Direct>(direct)(fd, built));
            },
            [&](const egress_frame_t& f, std::size_t off) {
                fd = conn_fd_.load(std::memory_order_acquire);
                if (fd < 0) return egress_step_t{0, false, true};
                return note_moved(tx_moved_, write_frame(fd, f, off));
            },
            [&] { condemn_fd(fd); }, [this] { arm_write(src_); },
            [&] { return epoch_.word().load(std::memory_order_acquire) == epoch; });
        note_egress(r);
    }

    /**
     * @brief One readiness turn of the ONE peer's connection (@ref src_), on the driving
     *        thread: writability resumes a held frame, nonblocking (`egress_t::flush`), so a
     *        record the socket cut short finishes without waiting for a later send (#2144);
     *        readability (or a hangup) runs @p read on the socket.
     *
     * Every turn records what the liveness check reads of the read side (#2812): a readable
     * turn is RX progress (@ref rx_moved_), and @p owed after the turn is whether the peer
     * still owes the rest of a frame (@ref rx_owed_).
     *
     * @tparam Read Callable `bool(int fd)`: read what the socket has; false when the
     *              connection must close.
     * @tparam Owed Callable `bool()`: the link's ingress is mid-frame.
     * @param room The link's `transport_t::notify_room` (@ref flush_one).
     * @return False when the peer is gone: the caller runs @ref depart.
     */
    template <class Read, class Owed>
    [[nodiscard]] bool peer_turn(std::uint8_t ready, Read&& read, Owed&& owed,
                                 function_ref_t<bool()> room) {
        const int fd = src_.fd.load(std::memory_order_relaxed);
        if (writable(ready)) flush_one(fd, room);
        const bool in = readable(ready);
        if (in) rx_moved_.store(true, std::memory_order_relaxed);
        const bool alive = !in || std::forward<Read>(read)(fd);
        // Release: published after rx_moved_, so a check that sees the debt sees the progress.
        rx_owed_.store(std::forward<Owed>(owed)(), std::memory_order_release);
        return alive;
    }

    /**
     * @brief Resume the ONE peer's held frame on @p fd without waiting, then disarm write
     *        interest once nothing is held (driving thread). @p room reports that the peer
     *        takes frames again after one was shed for want of a block (#2252), and answers
     *        whether to report it again.
     */
    void flush_one(int fd, function_ref_t<bool()> room);

    /** @brief After a flush, set write interest on @p s to whether a frame of @p peer still
     *         waits, held or in a lane; while another thread holds its writer role, leave the
     *         request to that holder (`egress_t::waiter_arms`, #3396). Driving thread. */
    void disarm_flushed(wait_source_t& s, egress_peer_t& peer);

    /**
     * @brief Start a dialer's connect of @p fd to @p to , never waiting (#2857): the socket is
     *        made nonblocking, the connect begun, and @p fd published as the connection while
     *        it is in flight (@ref dial_).
     *
     * The link finishes it (@ref finish_dial) on the turn its connect ends, or, for a kind
     * with an opening handshake of its own, on the turn that handshake completes; until then
     * the link's @ref tr::net::transport_t::link_up is false and a send is a counted drop
     * (@ref egress_send). Nothing reads a
     * clock: a connect the network never answers resolves on the application's @ref sweep_one,
     * which abandons it (the link goes down at once, and every send after is shed), on a
     * teardown, or when the platform's own connect gives up.
     * @return False when the connect was refused at once: @p fd is closed, and the dial did not
     *         start.
     */
    [[nodiscard]] bool start_dial(int fd, const ::sockaddr* to, ::socklen_t len);

    /** @brief How a dial's readiness turn ended (@ref finish_dial). */
    enum class dial_turn_t : std::uint8_t {
        UP,        /**< @brief The connect completed: the link is up. */
        FAILED,    /**< @brief It failed: the caller departs and reports the link down. */
        ABANDONED, /**< @brief The liveness check gave it up and reported the down already:
                        the caller departs and reports nothing. */
    };

    /**
     * @brief End the dial (driving thread): up when @p fd 's connect completed (no socket
     *        error, and a peer), failed when it did not or @p fd is negative. Of this and the
     *        liveness check's abandon, the first to move the dial reports it.
     */
    [[nodiscard]] dial_turn_t finish_dial(int fd);

    /** @brief The ONE peer is connected and its dial, if any, is up: read from the connection
     *         fd, the dial state and the peer's egress. A dial sets its state before its fd,
     *         so neither a dial in flight nor one that failed reads as up. A teardown closes
     *         the egress before it resets the state, and only a new connection opens it again,
     *         so a torn-down connection reads down even while its fd waits for the destructor
     *         on a shut link (#3137). */
    [[nodiscard]] bool peer_up() const noexcept {
        return conn_fd_.load(std::memory_order_acquire) >= 0 &&
               dial_.load(std::memory_order_acquire) == kDialNone && !peer_.closed();
    }

    /** @brief True from a dialer's construction until its connect has ended (#2857). */
    [[nodiscard]] bool dial_pending() const noexcept {
        return dial_.load(std::memory_order_acquire) != kDialNone;
    }

    /**
     * @brief The ONE peer departed (driving thread): stop waiting on its connection, move the
     *        link's epoch, then @ref teardown_peer it. The epoch's one mover here: an accept
     *        that is refused, and a local shut-down, which no peer follows, leave it.
     */
    void depart();

    /**
     * @brief One accept on the one-peer listener, whose listening socket is @ref src_
     *        (driving thread).
     *
     * Runs @p on_accept (per-peer setup; false rejects: the socket is closed and the listener
     * keeps waiting), publishes the fd to @ref conn_fd_, moves @ref src_ from the listening
     * socket to the connection, served by @p fire, and only then opens the peer's egress:
     * its one open for this connection, closed since construction or the last teardown.
     * A refused registration closes the connection and puts @ref src_ back on the listening
     * socket.
     * A listener accepts nobody else while a peer is connected: the kernel's backlog holds
     * them.
     * @ref relisten puts @ref src_ back on the listening socket after the peer departs.
     * @return True when a peer was accepted and is now the link's connection: the caller's
     *         link went up (#2835).
     */
    [[nodiscard]] bool accept_one(int listen_fd, function_ref_t<bool(int)> on_accept,
                                  wait_source_t::fire_t fire);

    /** @brief After a one-peer listener's @ref depart, wait on @p listen_fd again, served by
     *         @p fire. */
    void relisten(int listen_fd, wait_source_t::fire_t fire);

    /**
     * @brief Tear the peer connection down (driving thread).
     *
     * The teardown-under-role invariant as code: `shutdown(2)` the fd so a write in flight
     * returns, close the peer's egress (waiting out its writer, releasing its frames), THEN
     * reset @ref conn_fd_ to -1 and `close(2)` the fd — a concurrent `send()` either finished
     * against the still-open fd or finds the peer closed and sheds. On a shut link the fd
     * stays open in @ref conn_fd_ for the destructor.
     *
     * @param fd The peer fd the recv loop was serving.
     */
    void teardown_peer(int fd);

    /**
     * @brief The @ref transport_t::shut_down of a one-peer stream link: stop waiting
     *        (@ref posix_endpoint_t::stop_waiting), then tear the live peer down
     *        (@ref teardown_peer), so a later send finds the peer shut and sheds. Idempotent.
     *        Joins nothing and closes nothing: the fd is only shut down.
     */
    void shut_down_stream();

    std::atomic<int> conn_fd_{-1}; /**< @brief The live peer connection (-1 = none). */
    /** @brief A byte of ours went out to the ONE peer since the last liveness check (#2198), in
     *         the hole after @ref conn_fd_. Set by the writer, taken by @ref sweep_one; a new
     * session sets it. */
    std::atomic<bool> tx_moved_{true};
    /** @brief The ONE peer's socket was readable since the last liveness check (#2812), in the
     *         same hole. Set by @ref peer_turn, taken by @ref sweep_one; a new session sets it. */
    std::atomic<bool> rx_moved_{true};
    /** @brief The ONE peer has begun a frame and not finished it, as of the driving thread's
     *         last turn (#2812), in the same hole. Set by @ref peer_turn, cleared by
     *         @ref teardown_peer. */
    std::atomic<bool> rx_owed_{false};
    /** @brief @ref dial_ : no connect in flight (connected, or none dialled). */
    static constexpr std::uint8_t kDialNone = 0;
    /** @brief @ref dial_ : a connect is in flight. */
    static constexpr std::uint8_t kDialing = 1;
    /** @brief @ref dial_ : the connect ended without a connection and its down is reported. */
    static constexpr std::uint8_t kDialAbandoned = 2;
    /** @brief A dialer's connect (#2857), in the same hole: @ref kDialing from @ref start_dial
     *         until @ref finish_dial; @ref kDialAbandoned once the liveness check gave it up
     *         or the connect failed; @ref kDialNone again at @ref teardown_peer. Whoever moves
     *         it off @ref kDialing reports the outcome, so a down is reported once. */
    std::atomic<std::uint8_t> dial_{kDialNone};
    /** @brief The link's epoch. Moved by @ref depart, on the driving thread; on a multi-peer
     *         server by the departure of its last open session, under its `peers_m_`. */
    link_epoch_t epoch_;
    /** @brief Write turns that found the peer's socket full and moved nothing (#838, #2144)
     *         — the "how often did a stalled peer refuse us" counter, never a verdict (#2899).
     *         Relaxed: a diagnostic tally, not a synchronizer. Word-wide, not 64-bit
     *         (cpp/core/STYLE.md §Introspection clause 5, #1697): a 64-bit atomic is a
     *         libatomic call on every rv32; a 32-bit target wraps after 2^32. */
    std::atomic<std::size_t> stalled_tx_{0};
    /** @brief This link's shed-frame counters (#2482). `dropped_tx` is every outbound frame
     *         it never put on the wire: a refused build, a closed peer, a session not open yet, a
     *         full ring, a failed write. `dropped_rx` and `malformed_rx` are the derived kind's
     * framing refusals. */
    drop_tally_t<> drops_;
    /** @brief Peers the application's liveness check closed as frozen (#2198) — every one
     *         counted. Relaxed: a diagnostic tally. */
    std::atomic<std::size_t> frozen_closed_{0};
    /** @brief The application's `now` at the last liveness check that found the ONE peer
     *         moving or owing nothing (#2198). Written only by @ref sweep_one. */
    std::uint64_t live_since_ = 0;
    /** @brief The room notifier the router installed (`transport_t::room_fn_t`, #2252): one per
     *         link, never per session. */
    std::atomic<transport_t::room_fn_t> room_fn_{nullptr};
    /** @brief The egress module (ADR-0087 §2): the rings, and the source every frame
     *         and gather overflow of the link comes from (`egress_t::source`). */
    egress_t egress_;
    /** @brief The ONE peer's egress — a dialer's or a one-peer listener's. A multi-peer
     *         server keeps one per session instead and leaves this one closed. */
    egress_peer_t peer_;
};

/**
 * @brief The MULTI-peer slot/poll machinery every stream SERVER shares
 *        (tcp_server_transport_t, ws_server_transport_t) — one listener, N
 *        recycled peer slots, all on one wait module (#871, #2147).
 *
 * The tier above @ref stream_endpoint_t — that one owns a single peer fd, this
 * one owns a VECTOR of them. Everything the two servers used to restate
 * line-for-line lives here exactly once — the slot struct and its threading
 * rule, the bind/listen/getsockname bring-up, the free-slot-or-grow accept
 * with its @p max_peers refusal and `p<slot>~<gen>` naming, the poll loop, the
 * two-phase teardown, the peer query trio, and the broadcast's
 * pristine-iovec-copy-per-peer fan-out. Only the FRAMING and the HANDSHAKE
 * differ between the two servers, and those are the variance points below
 * (the `msquic_endpoint_t` shape: runtime virtuals, appropriate per ADR-0047
 * §4 because peer arrival/departure is wiring-frequency, not hot path).
 *
 * **It is NOT a @ref bus_link_t** (#1438, the provider half of #375
 * deliverable 3). The queries a bus facet needs are all here — they are
 * questions about the slot table, which exists either way — but the FACET
 * itself (the base subobject, its `peer_rx_` slot, its two peer-lifecycle
 * notifier pairs and their vtable entries) lives one tier down in
 * @ref bus_slot_server_t, so a build that closed the ADR-0044 bus module out
 * carries a listener whose LAYOUT does not contain it. Concrete servers
 * derive from `%tr::net::stream_server_base_t`, which is that arm or
 * @ref flat_slot_server_t according to @ref tr::net::kBusLinks.
 *
 * **Slot threading rule, ONE rule for both halves of a slot's lifecycle:**
 * `session_base_t::fd` / @ref session_base_t::open are MUTATED only on the poll
 * thread — accept publishes the fd, then opens the session's egress, then `open`
 * (#891: "open ⇒ fd valid"); teardown clears `open`, shuts the fd down, closes the
 * session's egress (which waits out its writer), and only then resets and closes the fd.
 * A sender reads the fd only INSIDE the session's egress writer role (ADR-0087 §2), which
 * the egress hands over with acquire/release, so it never sees a half-published slot or a
 * closed one. @ref session_base_t::handle and the slot table's growth are guarded by
 * @ref peers_m_, which no write is ever made under (#2263): a broadcast walks the slots by
 * @ref session_base_t::next with no lock, and the driving thread, the table's only mutator,
 * reads it with none. Every protocol buffer a slot carries is the driving thread's alone. The
 * destructor's closing sweep runs after the driving thread is joined. There is no shared write
 * lock: a stalled peer holds only its own role.
 *
 * @warning A derived destructor MUST call `stop_and_join()` as its FIRST act:
 *          the driving thread dispatches the variance points below into the
 *          derived object, which must still be alive when it does.
 */
class slot_server_t : public transport_t, protected stream_endpoint_t {
   public:
    /** @brief The peer-visitor shape the query trio speaks — @ref bus_link_t's, so the
     *         facet arm's overrides are the same signature and no consumer sees two. */
    using peer_visitor_t = bus_link_t::peer_visitor_t;

    /** @brief The server's shed-frame counters, summed over every peer (#932, #2482). */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        return drops_.snapshot();
    }

    /**
     * @brief True if the listen socket is bound and listening — and, on a target that closed
     *        the bus module out, only if this server did not ask to be peer-named (#375).
     *
     * The came-up predicate `make_checked` asks (#1059), so the second limb is what turns a
     * `kBusLinks = false` build's refusal into an ordinary "this link did not come up" for
     * every door — the SPEC factory and a direct constructor alike. It is a REFUSAL rather
     * than a quiet demotion to FLAT because a demotion is not observable and this is: a
     * deployment that configured peer-named addressing on a build that carries none has a
     * configuration error, and a listener that answers `ok()` would hide it.
     *
     * At the default binding the `if constexpr` is discarded and this is `listen_fd_ >= 0`,
     * the predicate it always was — same instructions, verified by object-file `cmp`.
     */
    [[nodiscard]] bool ok() const noexcept {
        if constexpr (!kBusLinks)
            if (peer_named_) return false;
        return listen_fd_ >= 0;
    }

    /** @brief The actual bound TCP port (resolves an ephemeral 0 request). */
    [[nodiscard]] std::uint16_t local_port() const noexcept { return bound_port_; }

    /** @brief Write turns that found a peer's socket full and moved nothing, summed over
     *         every peer this server has carried (#838, #2144). Counted only: a session
     *         that stopped reading is closed by @ref sweep (#2899). */
    [[nodiscard]] std::uint64_t stalled_tx() const noexcept {
        return stalled_tx_.load(std::memory_order_relaxed);
    }

    /** @brief The concurrent-peer admission cap ENFORCED on the accept path: the injected
     *         cap, or `%kDefaultMaxPeers` for `0`, so never 0. */
    [[nodiscard]] std::size_t max_peers() const noexcept { return max_peers_; }

    /**
     * @brief The mode authority (#889): the `peer_named` this server was constructed with.
     *
     * The ONE answer to "which mode is this link in" — `bus()`, the two servers' per-frame
     * tier select, and the departure branch in @ref teardown_slot all key off this flag (not
     * off whether a peer sink happens to be installed), and `bus_link_t` refuses every
     * peer-named wiring call while it is false.
     *
     * It reads @ref bus_mode, not the constructor argument, so the one answer stays one
     * answer on a target that closed the bus module out: there the server is FLAT in every
     * respect, and @ref ok is what reports that the configuration was refused (#375).
     *
     * Not `override` here since #1438: this tier is not a @ref bus_link_t, so there is no
     * virtual to override until @ref bus_slot_server_t re-declares it. The ANSWER is
     * unchanged, and so is every caller's spelling.
     */
    [[nodiscard]] bool peer_named() const noexcept { return bus_mode(); }

    /** @brief A FLAT listener's sessions share the link's name (RFC-0021 Amendment 2). */
    [[nodiscard]] bool unnamed_peers() const noexcept final { return !bus_mode(); }

    /** @brief Visit the currently-OPEN peers' names, `p<slot>~<gen>` (#426). A session the
     *         application's liveness check has closed is not listed, even before its
     *         teardown runs (#2970). */
    void enumerate_peers(const peer_visitor_t& visit) const;

    /**
     * @brief Liveness (the @ref transport_t::link_up contract): a peer-named server is up
     *        while it stands; a FLAT one while at least one session is open (#2835).
     *
     * A flat server has one routing identity for every session it carries, so its link is
     * down between its last session's departure and the next session's open, which is the
     * interval its link-state notifier brackets: an up when the first session opens, a down
     * when the last one departs.
     *
     * Flat mode takes @ref peers_m_, which @ref enumerate_peers and @ref enumerate_peer_stats
     * hold across their visitor: a visitor must not call this on the same server, or it
     * deadlocks.
     */
    [[nodiscard]] bool link_up() const noexcept override;
    /** @brief A session's room after a SAMPLE was shed for want of a block (#2252). */
    void set_room_notifier(room_fn_t fn) noexcept override {
        room_fn_.store(fn, std::memory_order_release);
    }

    /**
     * @brief One open session's statistics, as @ref enumerate_peer_stats hands them out
     *        (#2997, #2152).
     *
     * They carry no time: the library reads no clock, and the only per-session time it holds,
     * the liveness check's record, says when a check last found the session moving or owing
     * nothing, which is neither its age nor its last receive. An application that wants a
     * session's age keeps its own session clock (#3207): it stamps a session from its own
     * clock the first time it sees its tenancy, the pair @ref slot and @ref gen, and drops the
     * stamp once that pair is no longer listed. A new generation in the same slot is a new
     * session.
     */
    struct peer_stats_t {
        std::string_view name; /**< @brief `p<slot>~<gen>`, valid during the visit only. */
        std::size_t slot = 0;  /**< @brief Slot index, stable while the session is open. */
        std::uint32_t gen = 0; /**< @brief This tenancy's generation: a new one at every accept. */
        /** @brief The peer's address, `<ipv4>:<port>`, valid during the visit only. */
        std::string_view endpoint_str;
        /** @brief The session's @ref peer_subject, valid during the visit only: the identity
         *         its credential bound, or its name when none was bound. */
        std::string_view subject;
        /**
         * @brief READs this session was refused over the node's READ budget since it was
         *        accepted (#2890); always 0 when `config_t::kReadBudget` is 0.
         *
         * Each refusal is counted here, in the session that sent the READ, and not in the
         * link's `:stats.link.<child>` `read_budget_refused`, which counts only refusals the
         * link could not attribute to a session (RFC-0010 Amendment 7).
         */
        std::uint32_t read_budget_refused = 0;
        std::uint32_t rx_frames = 0; /**< @brief Messages from this peer handed up. */
        std::uint32_t rx_bytes = 0;  /**< @brief Their payload bytes. */
        std::uint32_t rx_drops = 0;  /**< @brief Messages from this peer shed or refused. */
        std::uint32_t tx_frames = 0; /**< @brief Frames toward this peer its egress took. */
        std::uint32_t tx_bytes = 0;  /**< @brief Their bytes, framing included. */
        std::uint32_t tx_drops = 0;  /**< @brief Frames toward this peer its egress shed. */
    };
    /** @brief The visitor @ref enumerate_peer_stats takes, a non-owning reference to the
     *         caller's callable, called only during the visit. */
    using peer_stats_visitor_t = function_ref_t<void(const peer_stats_t&)>;

    /**
     * @brief Visit every session @ref enumerate_peers lists, with its statistics (#2997).
     *
     * Read under @ref peers_m_, the lock a new tenancy resets the slot's count under, and the
     * visitor runs with it held: it must not re-enter this link or block. No allocation.
     */
    void enumerate_peer_stats(const peer_stats_visitor_t& visit) const;

    /**
     * @brief Resolve an inbound handle back to its peer name, `p<slot>~<gen>` (#1294).
     *
     * A pure function of the handle — its index and its tenancy generation — exactly as
     * the accept-side stamp is (ADR-0073 §2), formatted into @p scratch with no lock and no
     * slot lookup, so the router pays nothing for asking on the delivery callback that a
     * name string used to arrive on.
     */
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer, std::span<char> scratch) const;

    /**
     * @brief The in-flight frame's peer — the WHO seam, answered at either setting of
     *        @ref peer_named (#375 Part 2, ADR-0082).
     *
     * A peer-named server tags every frame through the bus seam and never needs this. A FLAT
     * one cannot: it has exactly one routing identity for every peer it carries, and the
     * `p<slot>~<gen>` tag it computes is thrown away at the delivery fork. This is where that tag
     * survives — stamped on the driving thread immediately before the flat delivery, read
     * back, on that same thread, by the router's terminus, and cleared once the frame has
     * been handed up. Outside a delivery it answers the default (invalid) handle (#1915).
     *
     * @warning Poll-thread state, meaningful ONLY inside a receive callback. It is a plain
     *          member and not an atomic on purpose: one server owns one driving thread
     *          (ADR-0071's shared-nothing epoll), the store and every legitimate load happen
     *          on it, and paying for an atomic on the per-frame delivery path to make an
     *          off-thread read merely *defined* rather than *correct* buys nothing.
     */
    [[nodiscard]] peer_handle_t inbound_peer() const noexcept override { return delivering_; }
    /** @brief The delivering session's READ tally (#2774): its slot, found by
     *         @ref inbound_peer's handle; null outside a delivery. */
    [[nodiscard]] read_tally_t* inbound_tally() noexcept override;

    /** @brief The epoch of the link as a whole: it moves when the last open session departs,
     *         not with each one. */
    [[nodiscard]] peer_handle_t link_epoch() const noexcept override { return epoch_.handle(); }

    /**
     * @brief The SUBJECT token of @p peer — `p<slot>~<gen>`, this kind's session identity.
     *
     * The same string @ref peer_name answers with, reachable without the `bus_link_t` facet;
     * see the implementation's note on why the two coincide in value and not in availability.
     */
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char> scratch) const override;

    /**
     * @brief Resolve an open peer's name to its directed sending endpoint.
     *
     * Owned by the peer's slot and pointer-valid for this server's lifetime (slots are
     * never freed, only recycled). After the peer departs its sends no-op until the slot
     * is reused.
     * @retval nullptr @p peer names no currently-open connection.
     */
    [[nodiscard]] transport_t* peer_link(std::string_view peer) { return peer_route(peer).link; }

    /** @brief @ref peer_link with the session's handle, both read under one lock. */
    [[nodiscard]] peer_route_t peer_route(std::string_view peer);

    /**
     * @brief The endpoint @ref peer_link resolves `p<slot>~<gen>` to, found by the handle's
     *        slot index instead of by comparing names (#1941). Session-scoped like
     *        @ref peer_link, so a departed session's handle names nobody.
     * @retval nullptr @p peer is not valid, or no open session holds it.
     */
    [[nodiscard]] transport_t* peer_link_of(peer_handle_t peer);

    /**
     * @brief A reply to the session whose handle @p reply_to carries, and to no other (#2911).
     *
     * The token is @ref inbound_reply_to's: the delivering session's handle. A session that
     * has gone, or a token that names none, drops the frame and counts it in `dropped_tx`.
     * The link's epoch (@ref link_epoch) names no session, so it is one of those: a frame for
     * the epoch goes through `send_on` or the retained `send_to`.
     */
    void send_to(std::uint64_t reply_to, std::span<const std::span<const std::byte>> iov) override;
    /// @cond
    // The retained send to one session keeps the base's (#2923); hidden from the
    // API docs, which would list the iovec override twice.
    using transport_t::send_to;
    /// @endcond

    /**
     * @brief Close the open peer named @p peer, freeing its slot for reuse.
     *
     * The kind's last word first (@ref on_closing; a WS peer reads close code 4403), then
     * shuts the socket down (`SHUT_RDWR`) once that word is written (@ref close_after_flush)
     * under @ref peers_m_ (teardown un-names a slot
     * under the same lock before it closes the fd); the driving thread's next pass observes the
     * close and runs the IDENTICAL remote-FIN teardown, so the recycle is asynchronous (the
     * shut-down socket reports a hangup at once) and no buffer the driving thread alone
     * owns is ever touched off-thread.
     * @retval true  @p peer named an open connection and its socket was shut down.
     * @retval false @p peer names no currently-open connection.
     */
    [[nodiscard]] bool close_peer(std::string_view peer);

    /**
     * @brief The application's liveness check over every open peer (#2198,
     *        @ref transport_t::sweep).
     *
     * A peer owes TX while a frame waits on its wire, and RX while it has begun a frame or
     * a handshake and not finished it (@ref mid_frame). One that owed a direction and moved
     * no byte in it since its record fell below @p deadline is shut down exactly as
     * @ref close_peer does it, under @ref peers_m_, and counted in @ref frozen_closed. An
     * idle peer — owing nothing — is never closed.
     *
     * A session not yet served (@ref session_base_t::pending; it owes its opening request or
     * its credential) is judged stuck at every check, so its own traffic never extends it: the
     * first check that sees it stamps it, and the first whose deadline is past that stamp
     * closes it, after the kind's last word (@ref on_closing). That deadline is
     * `now - kWsRequestWindow` while it owes its opening request and `now - kWsAuthWindow`
     * past it (@p deadline when the window is 0), apart from @p deadline.
     *
     * Callable from any thread: it reads and writes the sessions only under @ref peers_m_,
     * and what it sends goes through the session's egress, which takes any sender.
     * @return When the earliest owing peer is next due, 0 when none owes.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override;

    /** @brief See @ref transport_t::shut_down : every session torn down in one walk and the
     *         listen socket released (@ref shut_down_slots). One override for both stream
     *         servers. */
    void shut_down() override;

    /** @brief Peers the application's liveness check closed as frozen, summed over every
     *         peer this server has carried (#2198). */
    [[nodiscard]] std::size_t frozen_closed() const noexcept {
        return frozen_closed_.load(std::memory_order_relaxed);
    }

    /** @brief Connections this server refused, summed over its life (#3207): a socket closed
     *         at accept because no slot was free (the `max_peers` cap reached, or the slot
     *         store refused a new slot), and, on the WebSocket server, a handshake its
     *         admission hook refused; one answered busy past `max_sockets` is counted in
     *         `busy_refused`, never here. No admitted peer is ever evicted for a newcomer.
     *         Any thread. */
    [[nodiscard]] std::uint32_t peers_refused() const noexcept {
        return refused_.load(std::memory_order_relaxed);
    }

    /** @brief Sessions whose egress holds a frame the socket has not taken yet: the busy
     *         part of @ref tx_slot_capacity. Core keeps no shared transmit pool; each
     *         session's frames wait in its own egress, and its reads pause meanwhile
     *         (#3154). Any thread. */
    [[nodiscard]] std::size_t tx_slots_busy() const;
    /** @brief The session cap, @ref max_peers; at most one egress per session can be busy. */
    [[nodiscard]] std::size_t tx_slot_capacity() const noexcept { return max_peers_; }

   protected:
    /** @brief Bytes a session's `p<slot>~<gen>` name takes, terminator included: `p`, the
     *         widest slot index, `~` and the widest generation. The name is spelled from
     *         the session's handle on the stack wherever it is needed; no session keeps it. */
    static constexpr std::size_t kPeerNameChars = 24;

    /**
     * @brief The protocol-agnostic half of ONE peer slot.
     *
     * Slots are never destroyed while the server lives — recycled in place on departure
     * — so the endpoint facade @ref peer_link hands out stays pointer-valid for the
     * server's lifetime. A derived server extends this with its own framing state
     * (a length-prefix framer, a WS reassembler + byte buffers) and owns the concrete
     * endpoint facade object (@ref endpoint_of). Its inherited @ref wait_source_t::ctx is
     * this server, set once when the slot is made, so a facade finds its server through its
     * slot (@ref server_of). See the class-level threading rule for who may
     * touch what.
     */
    struct session_base_t : wait_source_t {
        /** @brief Constructs a free slot (no fd, not open, unnamed). Its inherited
         *         @ref wait_source_t is the session's registration with the wait module, and
         *         its `fd` is the peer socket: -1 ⇒ free slot. Its reads pause while its
         *         egress holds a frame (@ref wait_source_t::pauses_read , #3154). */
        session_base_t() noexcept { pauses_read = true; }
        session_base_t(const session_base_t&) = delete;
        session_base_t& operator=(const session_base_t&) = delete;

        std::atomic<bool> open{false}; /**< @brief True while the session may carry frames. */
        /** @brief A byte of ours went out since the last liveness check (#2198). Set by the
         *         writer, taken by @ref sweep; an accept sets it. */
        std::atomic<bool> tx_moved{false};
        /** @brief The peer's socket was readable since the last liveness check (#2198). Set
         *         by the driving thread, taken by @ref sweep; an accept sets it. */
        std::atomic<bool> rx_moved{false};
        /** @brief The peer has begun a frame or a handshake and not finished it (#2198):
         *         @ref mid_frame as of the driving thread's last pass over it. */
        std::atomic<bool> rx_owed{false};
        /** @brief The session was closed by the application, through its liveness check
         *         (@ref sweep) or @ref close_peer (#2970): its fd is shut down and its
         *         teardown is still to run, and @ref enumerate_peers no longer lists it.
         *         Written only while holding @ref peers_m_. It is set beside that close and
         *         cleared by @ref teardown_slot beside the name, so a slot's next tenancy
         *         starts clear.
         *         A link's own closes (a refused first frame, a write error) are not marked:
         *         the driving thread's next pass tears those sessions down. */
        std::atomic<bool> condemned{false};
        /** @brief The session is not yet served: it owes its opening request, or past it
         *         its credential (#2152). Not `open`, so it is not listed, broadcast to,
         *         resolved by name or announced; the liveness check closes it once the first
         *         check that saw it falls below its deadline, however much it sends
         *         (@ref sweep). Set at accept for a slot that does not open there, and set or
         *         cleared by @ref open_session on the driving thread. */
        std::atomic<bool> pending{false};
        /** @brief This session's identity HANDLE, `(slot index, generation)` — what the
         *         peer-receiver seam tags every inbound frame with (#1294).
         *
         * Minted at accept and RETIRED at teardown (`generation = 0`, i.e. not
         * @ref peer_handle_t::valid), so a handle minted against the session that used to
         * hold this slot never matches its successor — the same validate-on-use stamp the
         * ESP link's session ref carries. Written on the driving thread under @ref peers_m_,
         * and read on that thread by the delivery path. Retired early, before teardown, for
         * a session that is never to be announced (a link shut before it opened, a WebSocket
         * request handed to the raw-HTTP seam).
         *
         * It is also the peer's routable NAME, `p<slot>~<gen>`, spelled from it on demand
         * (ADR-0073 §2, #426): a reused slot gets a FRESH name, so a route held for the
         * previous session names nobody. A legal path segment. It identifies a SESSION, not
         * a device — a reconnecting peer may land in a different slot; device-stable
         * identity is a named link (RFC-0014).
         */
        peer_handle_t handle;
        /** @brief The generation @ref handle was last minted at, or 0 before the slot's first
         *         accept. Drawn at each accept (`draw_generation`); it survives the retire that
         *         clears @ref handle. Stored before the egress opens, so a sender inside the egress
         * reads the generation of the session it writes to (#2911): atomic for that reader. */
        std::atomic<std::uint32_t> gen_seq{0};
        /** @brief This session's READs in the current run (#2774): written by the driving
         *         thread, and handed to the router through @ref inbound_tally while it delivers
         *         the session's frame; reset at accept. No byte when the budget is off. */
        [[no_unique_address]] session_read_tally_t read_tally{};
        /** @brief This session's egress (ADR-0087 §2, #2144): its frames waiting per vertex,
         *         and its writer role. Closed while the slot is free; reset as the slot is
         *         recycled, so a stalled peer's frames are never inherited by its successor in
         *         the slot. */
        egress_peer_t egress;
        /** @brief The application's `now` at the last liveness check that found this peer
         *         moving, or owing nothing (#2198); for a @ref pending session, at the first
         *         check that saw it. The maximum before any check has: set as the session is
         *         accepted and served, otherwise written only by @ref sweep, under
         *         @ref peers_m_. */
        std::uint64_t live_since = 0;
        /** @brief The slot admitted before this one, or null: the chain @ref broadcast walks
         *         without @ref peers_m_ (#2263). Stored once, before this slot is published
         *         at the chain's head, and never again: slots are recycled in place, never
         *         freed, so a walker that loaded a slot can always follow it. */
        std::atomic<session_base_t*> next{nullptr};

       protected:
        /** @brief Destroyed only as the derived slot it is: the server's
         *         @ref session_kind_t runs that slot's destructor (#2022), so the base
         *         carries no vtable and no deleting destructor. */
        ~session_base_t() = default;
    };

    /**
     * @brief How the derived server's sessions are made and unmade: every slot of one server
     *        is the same class, so its shape is recorded once per server (@ref kind_of), not
     *        once per slot.
     */
    struct session_kind_t {
        /** @brief Construct the derived session in @p block (of @ref bytes and @ref align)
         *         for @p server, its endpoint facade wired to it. */
        session_base_t* (*make)(void* block, slot_server_t& server) noexcept;
        /** @brief Run the derived session's destructor and answer the block it was made in. */
        void* (*destroy)(session_base_t* s) noexcept;
        std::uint32_t bytes; /**< @brief The derived session's size. */
        std::uint32_t align; /**< @brief The derived session's alignment. */
    };

    /** @brief The @ref session_kind_t of session class @p S, constructed as `S(server)`. */
    template <class S>
    [[nodiscard]] static const session_kind_t& kind_of() noexcept {
        static constexpr session_kind_t kKind{
            [](void* block, slot_server_t& server) noexcept -> session_base_t* {
                return ::new (block) S(server);
            },
            [](session_base_t* s) noexcept -> void* {
                S* const d = static_cast<S*>(s);
                d->~S();
                return d;
            },
            static_cast<std::uint32_t>(sizeof(S)), static_cast<std::uint32_t>(alignof(S))};
        return kKind;
    }

    /**
     * @brief Constructs inert: no listen socket, no slots, no thread.
     *
     * @param max_peers  Requested concurrent-peer admission cap; a deployment-injected
     *                   bound (RFC-0006) — a connection beyond it is accepted and
     *                   immediately closed (a clean refusal, not a hung SYN). `0` takes
     *                   `%kDefaultMaxPeers`; any other value is enforced as given. Read
     *                   the enforced value back from @ref max_peers.
     * @param peer_named Expose the @ref bus_link_t facet (see @ref bus).
     * @param src        The store every session's egress rings, the shared frames and the
     *                   egress gathers are drawn from (the link's `memory.io`). Must outlive
     *                   the server.
     * @param state_src  The store the slot table, every session and each poll pass's tables
     *                   are drawn from (the link's `memory.state`, #1780). Must outlive the
     *                   server.
     * @param node       The node's wait module, or null for a thread of the server's own
     *                   (@ref posix_endpoint_t).
     * @param kind       The derived server's session class (@ref kind_of); static.
     */
    slot_server_t(std::size_t max_peers, bool peer_named, mem::block_source_t& src,
                  mem::block_source_t& state_src, wait_module_t* node, const session_kind_t& kind)
        : stream_endpoint_t(src, false, node),
          slots_(state_src),
          kind_(&kind),
          max_peers_(static_cast<std::uint32_t>(
              std::min<std::size_t>(max_peers != 0 ? max_peers : kDefaultMaxPeers, UINT32_MAX))),
          peer_named_(peer_named) {
        // The base's egress store is @p src too (#3359): a send's gather temporary draws from
        // the store the frames and rings do, on a server built directly as on one a factory
        // built. First, before anything can send.
        set_egress_source(src);
    }

    /**
     * @brief Closes the listen socket and sweeps every slot's fd.
     *
     * Runs AFTER the derived destructor, whose first act was `stop_and_join` — the poll
     * thread is gone, so nothing races this sweep and no virtual is dispatched from it.
     * The server outlives its senders: its owner stops every thread that sends through it
     * (a router's forward, a facade's send) before destroying it, since a send touches the
     * server's egress, its counters and the session until it returns.
     */
    ~slot_server_t();

    /**
     * @brief The shared bring-up: socket + SO_REUSEADDR + bind + listen(SOMAXCONN) +
     *        getsockname, publishing @ref listen_fd_ and @ref bound_port_.
     *
     * SOMAXCONN is the OS's own accept-queue bound — admission is per-connection in the
     * accept path (the @p max_peers deployment cap), never a synthetic backlog.
     *
     * @param bind_port TCP port to listen on (host byte order; 0 → ephemeral, resolved
     *                  into @ref local_port).
     * @retval false The socket could not be bound/listened; the caller must NOT spawn the
     *               driving thread (`ok()` stays false).
     */
    bool bind_listen(std::uint16_t bind_port);

    /** @brief Close the listen socket, leaving `ok()` false: a bind that failed, or a poll
     *         thread whose spawn was refused (#2288). */
    void close_listen() noexcept;

    /**
     * @brief Begin serving: wait on the listening socket (#2147). Call it from the DERIVED
     *        constructor, last, once every member the variance points touch is initialized.
     *
     * The listener and every session are sources of one wait module, so no per-peer thread
     * exists (#362) and the wait has no timeout.
     *
     * @param stack_size The fallback thread's stack (see @ref posix_endpoint_t::start).
     * @param stack_src  The link's `memory.stack`.
     * @retval false The wait could not begin: the caller leaves the listener inert.
     */
    [[nodiscard]] bool serve(std::size_t stack_size, mem::block_source_t& stack_src);

    /** @brief Stop waiting on the listener and on every session and wait it out
     *         (idempotent; @ref posix_endpoint_t::stop_and_join, then @ref shut_down_slots
     *         without the teardown): the FIRST act of a derived destructor, which hides
     *         @ref posix_endpoint_t::stop_and_join. The link's one join, off every callback
     *         thread (asserted). */
    void stop_and_join();

    /** @brief Session @p i of the table, or null past its end. Read under @ref peers_m_ ,
     *         which the accept grows the table under, so a walk by index is safe against a
     *         concurrent accept on the link's driving thread. */
    [[nodiscard]] session_base_t* slot_at(std::size_t i);

    /** @brief The open session @p peer names, or null when no open session holds that
     *         handle (a departed tenancy, an unused slot). Caller holds @ref peers_m_. */
    [[nodiscard]] session_base_t* open_slot_locked(peer_handle_t peer) const;

    /**
     * @brief Tear one slot down and free it for reuse (driving thread only).
     *
     * Off the wait first, waiting for nothing, so no new callback of the slot starts after (one
     * in flight may tear the same session down beside this one). Then, under @ref peers_m_ ,
     * stop name resolution (so no new sender targets the dying slot), clear `open` and ask
     * whether any other session is still open, in one critical section so that of
     * concurrent teardowns exactly one closes the last open session. Then shut the fd down and
     * close the session's egress — which waits out a writer in flight — BEFORE resetting the fd and
     * `close(2)`ing it.
     * @ref on_slot_reset clears the protocol buffers, except on a shut link, whose session
     * buffers live until its destructor. The egress close and the departure seam run once
     * per session, whichever of concurrent teardowns gets there first. The departure seam
     * (RFC-0009 §D.5) fires LAST with no transport lock held — the notifier re-enters the
     * routing plane. Every open session's departure is announced (by name when peer-named,
     * through the session-departure notifier when flat, #2910); a flat link also reports
     * the whole link down, once no open session is left (#889).
     *
     * @param s     The slot to recycle.
     * @param error A socket error on its read closed it (@ref on_closed).
     */
    void teardown_slot(session_base_t& s, bool error = false);

    /** @brief A session's traffic, as @ref peer_stats_t reports it (#2152): relaxed counters
     *         a kind keeps in its own session record. RX is counted on the driving thread,
     *         TX by whichever thread sends. No clock is read for them. */
    struct session_counters_t {
        std::atomic<std::uint32_t> rx_frames{0}; /**< @brief Messages handed up. */
        std::atomic<std::uint32_t> rx_bytes{0};  /**< @brief Their payload bytes. */
        std::atomic<std::uint32_t> rx_drops{0};  /**< @brief Messages shed or refused. */
        std::atomic<std::uint32_t> tx_frames{0}; /**< @brief Frames the egress took. */
        std::atomic<std::uint32_t> tx_bytes{0};  /**< @brief Their bytes. */
        std::atomic<std::uint32_t> tx_drops{0};  /**< @brief Frames the egress shed. */
    };

    /** @brief The traffic counters @p s carries, or null for a kind that keeps none (a TCP
     *         session pays no bytes for them). Asked by the stats walk and the driving
     *         thread's flush, never on the send path: a kind counts what it sends through the
     *         `sent` argument of @ref broadcast and the result of @ref send_session. */
    [[nodiscard]] virtual session_counters_t* counters_of(session_base_t& s) const noexcept {
        (void)s;
        return nullptr;
    }

    /** @brief The `counters` of a kind whose sessions keep none: no session's. */
    struct no_counters_t {
        /** @brief None. */
        session_counters_t* operator()(session_base_t&) const noexcept { return nullptr; }
    };

    /** @brief A session closed holding the frames @p lost counts, by a socket error on its
     *         read when @p error (#3154). Called once per session from @ref teardown_slot;
     *         a kind that reports closes counts them here. */
    virtual void on_closed(const egress_closed_t& lost, bool error) noexcept {
        (void)lost, (void)error;
    }

    /**
     * @brief The @ref transport_t::shut_down of a stream server: stop waiting, tear every
     *        session down exactly as a remote close does (@ref teardown_slot), and shut the
     *        listen socket down. Idempotent. Joins nothing and closes nothing: the sockets are
     *        shut down, and the destructor closes them.
     *
     * ONE walk of the table: each slot comes off the wait and, with @p tear_down, is torn
     * down at once (@ref teardown_slot disarms it first), so a session still waiting may
     * depart on its own callback while an earlier one is torn down.
     *
     * @param tear_down False for @ref stop_and_join : every slot is only detached, which
     *                  waits out its callback in flight.
     */
    void shut_down_slots(bool tear_down);

    /**
     * @brief Fan one already-encoded gathered record to EVERY open peer through its egress
     *        (ADR-0087 §2, #2144).
     *
     * An idle peer takes @p rec straight from the caller's gather (read-only, #932); a peer
     * with a write in flight, or whose socket takes only part of it, gets a reference to ONE
     * shared frame built at most once for the whole fan-out (the framing copied, @p value kept
     * by reference). Every write is nonblocking, so a stalled peer costs the round one refused
     * syscall and never delays the peers behind it; its frames wait in its own ring for
     * @p lane. Shed frames and stalls are counted.
     *
     * A session that is not open yet (accepted and not yet opened, or a WS peer before its
     * 101) does not take the record, and is counted as one shed frame in `dropped_tx`
     * (#2970).
     *
     * The walk takes no lock (#2263): it follows @ref session_base_t::next, so accept,
     * teardown, the receive loop and every other sender run beside it. A session that departs
     * mid-walk has its egress closed, which refuses the claim (a counted shed) or waits out a
     * write already inside it; a session admitted mid-walk may take the record, as it would
     * from a broadcast that began a moment later.
     *
     * @param rec   The whole record (framing first, payload after), for the direct writes.
     * @param value The value whose links end @p rec, kept by reference in a shared frame
     *              (@ref frame_of), or null: the frame copies all of @p rec.
     * @param lane  The vertex the record comes from, or the control lane.
     * @param epoch The link's epoch the record is for (`link_epoch_t::of`, read at the send's
     *              entry): asked per session inside its egress; once the epoch has moved, the
     *              record is shed, counted.
     * @param counters Each open session's traffic counters, or null: a kind whose sessions
     *              keep them names them here, where its session type is known, so the send
     *              path dispatches nothing.
     */
    template <class Counters>
    void broadcast(std::span<const ::iovec> rec, const graph::value_t* value,
                   const graph::delivery_lane_t& lane, std::uint32_t epoch, Counters counters) {
        // ONE shared frame for the whole fan-out, built only if some peer has to wait for it
        // (ADR-0087 §2). No lock (#2263): the chain only ever grows and its slots are never
        // freed, so a loaded slot stays walkable, and the egress role, not peers_m_, is what
        // keeps a departing session's fd its own while a write is in it.
        egress_once_t once([&] { return frame_of(rec, value); });
        // A session accepted and not yet open takes nothing, a counted shed (#2970).
        std::size_t unopened = 0;
        for (session_base_t* s = first_.load(std::memory_order_acquire); s != nullptr;
             s = s->next.load(std::memory_order_acquire)) {
            if (s->open.load(std::memory_order_acquire))
                send_one(*s, once, rec, lane, epoch_.word(), epoch, counters(*s));
            else
                unopened += s->fd.load(std::memory_order_relaxed) >= 0;
        }
        if (unopened != 0) count_unopened(unopened);
    }

    /** @brief @ref broadcast for a kind whose sessions keep no counters. */
    void broadcast(std::span<const ::iovec> rec, const graph::value_t* value,
                   const graph::delivery_lane_t& lane, std::uint32_t epoch);

    /**
     * @brief One record of @p bytes to @p s through its egress, every write nonblocking:
     *        @p direct when @p s is idle, else the frame @p frame builds, in @p lane. Shed
     *        unless @p word, the session's generation or the link's epoch, still holds @p want.
     *        What it did is counted into @p counters when there are any.
     * @tparam Direct Callable `egress_step_t(int fd, function_ref_t<egress_frame_t*()> frame)`, as
     *                @ref egress_send takes it.
     */
    template <class Direct>
    void send_with(session_base_t& s, function_ref_t<egress_frame_t*()> frame, Direct&& direct,
                   std::size_t bytes, const graph::delivery_lane_t& lane,
                   const std::atomic<std::uint32_t>& word, std::uint32_t want,
                   session_counters_t* counters) {
        // The fd is read INSIDE the writer role: accept opens the egress only after publishing
        // it, and teardown closes the egress (waiting the role out) before resetting it.
        const auto fd = [&s] { return s.fd.load(std::memory_order_relaxed); };
        // The arm runs inside the session's writer role, so its fd cannot be closed under it.
        const egress_result_t r = egress_.send(
            s.egress, lane, frame,
            [&](function_ref_t<egress_frame_t*()> built) {
                return note_moved(s.tx_moved, direct(fd(), built));
            },
            [&](const egress_frame_t& f, std::size_t off) {
                return note_moved(s.tx_moved, write_frame(fd(), f, off));
            },
            [&] { condemn_fd(fd()); }, [&] { arm_write(s); },
            // Asked inside the egress, where the session cannot close and reopen (#2911). A
            // departure moves the epoch before it closes the egress, and an accept stores the
            // generation before it opens one, whose release the role or lane lock held here pairs
            // with.
            [&] { return word.load(std::memory_order_acquire) == want; });
        note_egress(r);
        if (counters != nullptr) {
            const bool took = r.shed == r.displaced + r.abandoned;  // this call's own frame
            counters->tx_frames.fetch_add(took ? 1U : 0U, std::memory_order_relaxed);
            counters->tx_bytes.fetch_add(took ? static_cast<std::uint32_t>(bytes) : 0U,
                                         std::memory_order_relaxed);
            counters->tx_drops.fetch_add(r.shed, std::memory_order_relaxed);
        }
        settle(s);
    }

    /**
     * @brief Send one record to ONE session through its egress — the directed facades'
     *        door. Parameters as @ref broadcast; a departed session sheds, counted.
     * @param tenancy The generation of the session the record is for (#2911). Once the
     *                slot holds another generation the record is shed, counted.
     * @param counters @p s 's traffic counters, or null (see @ref broadcast).
     */
    void send_session(session_base_t& s, std::span<const ::iovec> rec, const graph::value_t* value,
                      const graph::delivery_lane_t& lane, std::uint32_t tenancy,
                      session_counters_t* counters = nullptr);

    /**
     * @brief A retained send's record laid out on the stack for @p server's `send_record`; a
     *        value too wide for that takes the base's copy path.
     */
    template <class Server>
    static void send_delivery(Server& server, session_base_t* to,
                              std::span<const std::span<const std::byte>> head,
                              const graph::value_t& value, const graph::delivery_lane_t& lane,
                              std::uint32_t tenancy) {
        std::array<std::span<const std::byte>, kMaxInlineIov> parts;
        const std::size_t n = retained_parts(parts, head, value);
        if (n > parts.size()) {  // too wide for the stack table: the base's copy path
            lower_retained(server.egress_source(), head, value,
                           [&](std::span<const std::span<const std::byte>> iov) {
                               server.send_record(to, iov, nullptr, {}, tenancy);
                           });
            return;
        }
        server.send_record(to, std::span<const std::span<const std::byte>>(parts.data(), n), &value,
                           lane, tenancy);
    }

    /**
     * @name Variance points (runtime virtuals — ADR-0047 §4 wiring-frequency).
     * @{
     */

    /** @brief The directed facade @ref peer_link returns for @p s : the derived slot's own
     *         member. A virtual rather than a pointer in every slot, so a peer pays no bytes
     *         for it. */
    [[nodiscard]] virtual transport_t& endpoint_of(session_base_t& s) noexcept = 0;

    /** @brief The server @p s belongs to: its wait context, set when the slot is made. */
    [[nodiscard]] static slot_server_t& server_of(const session_base_t& s) noexcept {
        return *static_cast<slot_server_t*>(static_cast<posix_endpoint_t*>(s.ctx));
    }

    /**
     * @brief Per-accept setup: socket options and the slot's protocol buffers, run after
     *        the slot is named and before its fd is published.
     *
     * @param s  The slot being admitted (named, not yet published).
     * @param fd The accepted socket.
     * @return The slot's INITIAL `open` value — true where the protocol has no handshake
     *         (a raw stream peer is open the moment it is accepted), false where the
     *         session only carries frames past a handshake the framing hook completes
     *         (WS holds `open` until its 101 is on the wire).
     */
    virtual bool on_accept(session_base_t& s, int fd) = 0;

    /**
     * @brief @p s 's socket is readable: read it and frame what arrives — the derived
     *        server's frame reader, or its handshake parser.
     *
     * The read is the derived server's, so each kind receives straight into the buffer
     * its framing draws (ADR-0087 §1) rather than through a chunk of this tier's. Runs on
     * the driving thread with no transport lock held. It reads only while the session's
     * egress holds no frame (#3154): a frame held for the socket pauses its reads, so the
     * peer's requests wait in TCP, never as replies shed here. Each server's reads go through
     * @ref read_pass , which also waits out an egress busy on another thread.
     *
     * @param s  The slot whose socket polled readable.
     * @param fd Its socket.
     * @return How the read ended: below @ref read_end_t::DRAINED the session must close, and
     *         the caller tears it down, counting @ref read_end_t::FAILED as a socket error.
     */
    [[nodiscard]] virtual read_end_t on_readable(session_base_t& s, int fd) = 0;

    /** @brief The most reads one pass of the driver makes of a session, so one busy peer
     *         cannot hold the driver (#3154). Fairness only: each read starts on an idle
     *         egress. */
    static constexpr int kReadsPerPass = 2;

    /**
     * @brief One pass of @p s 's reads, the shape every stream server's @ref on_readable takes
     *        (#3154, #3197): at most @ref kReadsPerPass calls of @p read , each only while the
     *        session's egress is idle (no writer, no frame waiting).
     *
     * A session's own replies wait in its control lane while the socket is full or another
     * sender holds its writer role, so a read that starts only on an idle egress leaves at most
     * one read's replies waiting. An egress busy on another thread pauses the session's reads on
     * the wait until that writer lets it go idle; the peer's requests wait in TCP meanwhile.
     *
     * @param read One read of the session's socket, framed: its frame ingress's `read`.
     * @return How the last read ended, or @ref read_end_t::DRAINED for reads paused.
     */
    template <class Read>
    [[nodiscard]] read_end_t read_pass(session_base_t& s, Read&& read) {
        read_end_t got = read_end_t::MORE;
        for (int reads = 0; got == read_end_t::MORE && reads < kReadsPerPass; ++reads) {
            if (s.egress.busy() && pause_reads_while_busy(s, s.egress)) return read_end_t::DRAINED;
            got = read();
        }
        return got;
    }

    /**
     * @brief Reset the slot's protocol buffers as it is recycled (teardown side).
     *
     * @param s The slot being freed; its fd is already closed.
     */
    virtual void on_slot_reset(session_base_t& s) = 0;

    /**
     * @brief @p s 's peer has begun a frame or a handshake it has not finished — the RX half
     *        of what a liveness check finds owed (#2198). Poll thread, after
     *        @ref on_readable. Default: never.
     */
    [[nodiscard]] virtual bool mid_frame(const session_base_t& s) const {
        (void)s;
        return false;
    }

    /**
     * @brief TEST SEAM dispatch: run on the accept path with the fd published and the slot
     *        not yet open (its egress still closed).
     *
     * Default: nothing. A derived server overrides it to fire its own hook pointer — the
     * instant a test holds open to prove the two stores are atomic to senders (#891).
     */
    virtual void on_slot_publishing() {}
    /** @} */

    /**
     * @brief Announce @p s as a live, named session — the arrival half of the seam whose
     *        departure half is `teardown_slot`'s `notify_peer_down` (#1223 step 2).
     *
     * Called from the POLL THREAD at the moment the slot becomes usable to senders, which is
     * kind-specific and therefore not a single site: a raw stream peer is live the instant it
     * is accepted, a WS peer only once its `101` is on the wire — the same two transitions
     * `open` itself is stored at, so arrival and departure bracket exactly the same interval.
     * A FLAT (not @ref peer_named) server announces no session: it has one routing identity
     * for every peer it carries. It reports its whole link up instead when @p first_open, the
     * session that ended a run with none open (#2835).
     *
     * Fired with NO transport lock held, per the bus facet's arrival-notifier contract — the
     * notifier re-enters the routing plane and takes graph locks.
     */
    void publish_peer_up(const session_base_t& s, bool first_open);

    /** @brief Open @p s to senders: its egress, then @p first as its first frame (a WS
     *         server's 101; empty: none), then, when @p serve, `open` (driving thread; the
     *         fd is already published).
     *
     * A session opened without @p serve stays @ref session_base_t::pending; its egress
     * carries the kind's own frames (a credential exchange), and nothing else reaches it. A
     * later call with @p serve and no @p first serves it, its egress already open.
     *  @return True when no other session was open: the server's first open session, decided
     *          under the lock that also decides its last departure (#2835). */
    bool open_session(session_base_t& s, std::span<const std::byte> first = {}, bool serve = true);

    /** @brief The kind's last word to a session the application closes: a
     *         @ref session_base_t::pending one at its deadline (@p expired, from @ref sweep)
     *         or one @ref close_peer revokes. Said under @ref peers_m_ before its socket is
     *         shut down (the WS server's close code). None by default. */
    virtual void on_closing(session_base_t& s, bool expired) { (void)s, (void)expired; }

    /**
     * @brief Close @p s once what it holds is written: mark it @ref session_base_t::condemned
     *        and shut its socket down now, unless its egress is busy (its socket is full,
     *        or another thread is writing it, @ref egress_peer_t::busy). Then the thread
     *        that leaves the egress idle shuts it, once the rest is written (the kind's last
     *        word included), and a session still closing at a second call, or with
     *        @p force, is shut down at once.
     *
     * Under @ref peers_m_, or on the driving thread: the fd is still the session's own.
     */
    void close_after_flush(session_base_t& s, bool force);

    /** @brief Whether any slot's session is open; the caller holds @ref peers_m_. */
    [[nodiscard]] bool any_open_locked() const;

    /** @brief The name door of a listener without a facet, which keeps no names: none is refused.
     *         Hidden by @ref bus_slot_server_t::name_session, and called by the concrete server
     *         on itself, so it needs no virtual. */
    [[nodiscard]] static constexpr bool name_session(peer_handle_t, std::string_view) noexcept {
        return true;
    }

    /**
     * @name The peer-LIFECYCLE seam (#1438) — the only two places this tier needs the facet.
     *
     * `publish_peer_up` and `teardown_slot` run HERE, in the tier that owns the slot table,
     * but the notifiers they end in are `bus_link_t`'s protected members and this tier is
     * no longer a `bus_link_t`. These two hooks are the join: inert in the base, overridden
     * by @ref bus_slot_server_t to fire `notify_peer_up` / `notify_peer_down`.
     *
     * Virtual rather than the static seam the per-frame tier select uses, because these are
     * the base tier's own call sites and a base cannot resolve a derived name statically.
     * The cost is two vtable slots per concrete server and one indirect call per peer
     * ARRIVAL and DEPARTURE — wiring frequency, explicitly the tier ADR-0047 §4 admits a
     * runtime virtual at — and zero bytes per listener, since the vptr is already there.
     * @{
     */
    /** @brief Announce an arrival to the facet (no-op without one). */
    virtual void announce_peer_up(peer_handle_t handle, std::string_view peer) {
        (void)handle;
        (void)peer;
    }
    /** @brief Announce a departure to the facet (no-op without one), with the frames the
     *         session lost as it closed (@p lost ). */
    virtual void announce_peer_down(peer_handle_t handle, std::string_view peer,
                                    std::uint32_t lost) {
        (void)handle;
        (void)peer;
        (void)lost;
    }
    /** @} */

    /**
     * @brief Guards the slot vector's growth and every slot's HANDLE — the cross-thread reads
     *        (@ref enumerate_peers / @ref peer_link) against the driving thread's
     *        accept/teardown. See the class-level threading rule. Never held across a write
     *        (#2263): a broadcast walks @ref first_ instead.
     */
    mutable tr::mutex_t peers_m_;
    /** @brief The peer slots: insert-only, recycled in place, freed by the destructor as
     *         @ref kind_ says. */
    mem::block_array_t<session_base_t*> slots_;
    /** @brief The derived server's session class: how each slot is made and unmade. */
    const session_kind_t* kind_;
    /** @brief The slot admitted last, or null: the head of the @ref session_base_t::next
     *         chain, newest first (#2263). Stored only by the driving thread, release. */
    std::atomic<session_base_t*> first_{nullptr};
    /** @brief The ENFORCED admission cap (RFC-0006), resolved once at construction — never
     *         0. 32 bits: a slot is named by a 32-bit index, so no larger cap is reachable. */
    std::uint32_t max_peers_ = 1;
    /** @brief @ref peers_refused. Relaxed: a diagnostic tally. Beside the cap, in the word
     *         the cap leaves free. */
    std::atomic<std::uint32_t> refused_{0};

    /**
     * @brief The constructed mode AS THIS BUILD CAN HONOUR IT — the one predicate every
     *        peer-named branch in this class and its two derived servers reads (#375).
     *
     * `peer_named_` is the REQUEST; this is the request conjoined with whether the target
     * carries a bus module at all (`tr::graph::default_config_t::kBusLinks`). The two differ
     * in exactly one build, the one that closed the module out, and there this is constant
     * `false` — so the per-frame tier select, the departure seam, the arrival seam and
     * `bus()` all collapse to their FLAT arms at compile time and the peer-named halves are
     * never emitted. That build cannot reach those arms at run time either, because @ref ok
     * refuses such a server outright; the folding is what makes the refusal FREE rather than
     * merely safe.
     *
     * Non-virtual and inline on purpose: it is read once per inbound frame on the driving thread,
     * where `peer_named()`'s virtual would be a per-frame dispatch. At the default binding it
     * IS `peer_named_` — one member load, the instruction sequence that was there before.
     */
    [[nodiscard]] bool bus_mode() const noexcept { return kBusLinks && peer_named_; }
    /** @brief The peer whose frame is being delivered RIGHT NOW — @ref inbound_peer's
     *         storage. Stamped by the derived server's receive loop immediately before it
     *         hands a frame up the FLAT tier, on the driving thread, and never read off it;
     *         reset to the default handle after each frame, delivered or not (#1915). */
    peer_handle_t delivering_{};
    int listen_fd_ = -1;           /**< @brief The bound+listening socket (-1 = not bound). */
    std::uint16_t bound_port_ = 0; /**< @brief The resolved bound port (see local_port()). */
    /** @brief Expose the bus facet — a wiring-time deployment choice. Stored HERE rather
     *         than in the facet arm because @ref ok reads it to refuse a peer-named server
     *         on a build that carries no facet at all (#375), and that refusal has to work
     *         in the arm where the facet does not exist. */
    const bool peer_named_ = false;

   private:
    /** @brief Admit one inbound connection into a free (or newly grown) slot, refused when
     *         the cap, the slot table or the wait module refuses it. */
    void accept_peer();

    /** @brief The listening socket's wait callback: one accept. */
    static void on_listen(void* ctx, wait_source_t& self, std::uint8_t ready);

    /** @brief A session's wait callback: writability resumes its held frame, readability
     *         serves it. */
    static void on_session(void* ctx, wait_source_t& self, std::uint8_t ready);

    /** @brief One readable pass on @p s: `recv` a chunk, or tear the slot down. */
    void service_peer(session_base_t& s);

    /** @brief @p s reported writability: resume its held frame and drain its lanes
     *         (@ref egress_t::flush). */
    void flush_peer(session_base_t& s);
    /** @brief The handle of the session in @p s now, copied out under the table lock. */
    [[nodiscard]] peer_handle_t handle_of(const session_base_t& s) const;

    /** @brief Once @p s 's egress is idle: lift a reader's pause, and shut a session the
     *         application closed (@ref close_after_flush). Any thread, after a send or a
     *         flush let the writer role go; the work runs inside the role, where the fd is
     *         still the session's. */
    void settle(session_base_t& s);

    /** @brief One record to @p s through its egress, every write nonblocking: @p rec direct
     *         when @p s is idle, else the shared frame @p frame builds, in @p lane. Shed
     *         unless @p word, the session's generation or the link's epoch, still holds
     *         @p want. What it did is counted into @p counters when there are any. */
    void send_one(session_base_t& s, function_ref_t<egress_frame_t*()> frame,
                  std::span<const ::iovec> rec, const graph::delivery_lane_t& lane,
                  const std::atomic<std::uint32_t>& word, std::uint32_t want,
                  session_counters_t* counters);

    /** @brief Count @p n sessions a broadcast found not yet open as shed (#2970). */
    void count_unopened(std::size_t n) noexcept;
};

/**
 * @brief The stream-server arm WITHOUT the ADR-0044 bus facet — the layout a target that
 *        closed the bus module out actually gets (#1438).
 *
 * Adds nothing to @ref slot_server_t but the INERT half of the per-frame peer-delivery
 * seam. Those members exist so the two servers' tier select is ONE piece of source under
 * both bindings; they are unreachable here, because the select is guarded by
 * `slot_server_t::bus_mode()`, which this arm only ever compiles as the constant `false`.
 *
 * The seam is deliberately NOT virtual, unlike the two peer-lifecycle hooks: it is read
 * once per inbound FRAME, and the concrete servers derive from `%tr::net::stream_server_base_t`,
 * so which arm's members they see is a compile-time fact. Nothing is dispatched.
 */
class flat_slot_server_t : public slot_server_t {
   public:
    /** @brief Install the session-departure notifier (#2910): every listener of this arm is
     *         flat, so it is always the one this link fires. */
    void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept override {
        session_down_ctx_.store(ctx, std::memory_order_relaxed);  // ctx before fn
        session_down_fn_.store(fn, std::memory_order_release);
    }

   protected:
    using slot_server_t::slot_server_t;
    /** @brief Destroyed only as the concrete server it is, never through this base (#2022):
     *         the derived destructor's `stop_and_join` must run first. */
    ~flat_slot_server_t() = default;

    /** @brief Departure: fire the session-departure notifier (#2910). */
    void announce_peer_down(peer_handle_t handle, std::string_view peer,
                            std::uint32_t lost) override {
        const session_down_fn_t fn = session_down_fn_.load(std::memory_order_acquire);
        if (fn != nullptr)
            fn(session_down_ctx_.load(std::memory_order_relaxed), handle, peer, lost);
    }

    /**
     * @name The per-frame peer-delivery seam, inert (see @ref bus_slot_server_t for the live
     *       half). Every one of these is dead code under this arm's own `bus_mode()`.
     * @{
     */
    /** @brief No peer tier to deliver an owning view to. */
    static void deliver_to_peer(peer_handle_t peer, view::view_t frame) {
        (void)peer;
        (void)frame;
    }
    /** @brief No peer tier to deliver an owning rope to: never delivered. */
    [[nodiscard]] static bool deliver_to_peer_rope(peer_handle_t peer, view::rope_t frame,
                                                   mem::mem_backend_t& backend) {
        (void)peer;
        (void)frame;
        (void)backend;
        return false;
    }
    /** @} */

   private:
    /** @brief The session-departure sink. Atomic, as the bus facet's departure sink is:
     *         the driving thread may fire it while `add_child` is still installing it. */
    std::atomic<session_down_fn_t> session_down_fn_{nullptr};
    std::atomic<void*> session_down_ctx_{nullptr}; /**< @brief Its caller-owned context. */
};

/**
 * @brief The stream-server arm WITH the ADR-0044 bus facet — @ref slot_server_t plus the
 *        `bus_link_t` base subobject, its `peer_rx_` slot and its two peer-lifecycle
 *        notifier pairs (#1438).
 *
 * Everything a bus facet needs to ANSWER already lives one tier up, because every one of
 * those questions is a question about the slot table: `p<slot>~<gen>` is a pure function of
 * the slot's handle either way. What lives HERE is the facet itself — the identity
 * `transport_t::bus()` hands out, the peer-named receiver slot, and the arrival/departure
 * notifiers — so the four `bus_link_t` pure virtuals below are one-line forwards to the
 * implementations they always had, not a second copy of them.
 *
 * Re-declaring them here is also what keeps the names UNAMBIGUOUS: with the same signature
 * reachable through @ref slot_server_t and through `bus_link_t`, an unqualified
 * `server.enumerate_peers(...)` would otherwise be an ambiguous lookup; the override in the
 * most-derived tier hides both.
 */
class bus_slot_server_t : public slot_server_t, public session_bus_link_t {
   public:
    /** @brief The one visitor shape — declared here so the name reaching this tier through
     *         two bases (identical types, ambiguous LOOKUP) resolves to one declaration. */
    using peer_visitor_t = bus_link_t::peer_visitor_t;

    /**
     * @brief The @ref bus_link_t facet (ADR-0044) when constructed `peer_named`, else
     *        `nullptr`. With the facet the router tags inbound frames per peer (each
     *        peer gets its own return-route identity and a `dst` segment routes back to
     *        that one session); without it the link keeps point-to-point hop naming —
     *        inbound frames carry the registered child NAME and `send()` fans out to
     *        every open peer.
     * @note Departure eviction (RFC-0009 §D.5) follows the same split: peer-named mode
     *       evicts just the departed peer's edges (`notify_peer_down(name)`), while FLAT
     *       mode reports the whole link down (`notify_down()`) — but only when the LAST
     *       open session departs (#889). A flat link has ONE routing identity for all its
     *       peers (the registered child NAME), so firing that on a mid-life close would
     *       evict the surviving peers' edges too. Each flat session's own departure still
     *       fires, through the same departure slot installed by
     *       @ref set_session_down_notifier (#2910).
     */
    [[nodiscard]] bus_link_t* bus() override { return bus_mode() ? this : nullptr; }

    /** @brief The mode authority as the facet's own virtual — @ref slot_server_t::peer_named,
     *         so "which mode is this link in" still has exactly one answer (#889). */
    [[nodiscard]] bool peer_named() const noexcept override { return slot_server_t::peer_named(); }

    /** @brief The facet's spelling of @ref slot_server_t::enumerate_peers, each session by its
     *         name in effect: its lasting one when it has one (RFC-0031 Amendment 1). */
    void enumerate_peers(const peer_visitor_t& visit) const override {
        const peer_names_t* const names = peer_names();
        if (names == nullptr) return slot_server_t::enumerate_peers(visit);
        slot_server_t::enumerate_peer_stats([&](const peer_stats_t& p) {
            std::array<char, net::kPeerNameChars> scratch;
            const std::string_view lasting = names->name_of(
                {{.index = static_cast<std::uint32_t>(p.slot), .generation = p.gen}}, scratch);
            visit(lasting.empty() ? p.name : lasting);
        });
    }

    /** @brief The facet's spelling of @ref slot_server_t::peer_name. */
    [[nodiscard]] std::string_view peer_name(peer_handle_t peer,
                                             std::span<char> scratch) const override {
        return slot_server_t::peer_name(peer, scratch);
    }

    /** @brief The facet's spelling of @ref slot_server_t::peer_link. */
    [[nodiscard]] transport_t* peer_link(std::string_view peer) override {
        return peer_route(peer).link;
    }

    /** @brief The facet's spelling of @ref slot_server_t::peer_route. */
    [[nodiscard]] peer_route_t peer_route(std::string_view peer) override {
        const peer_route_t by_session = slot_server_t::peer_route(peer);
        const peer_names_t* const names = peer_names();
        if (by_session.link != nullptr || names == nullptr) return by_session;
        const peer_handle_t holder = names->holder(peer);
        return {.link = slot_server_t::peer_link_of(holder), .session = holder};
    }

    /** @brief The facet's spelling of @ref slot_server_t::peer_link_of. */
    [[nodiscard]] transport_t* peer_link_of(peer_handle_t peer) override {
        return slot_server_t::peer_link_of(peer);
    }

    /** @brief The facet's spelling of @ref slot_server_t::close_peer. */
    [[nodiscard]] bool close_peer(std::string_view peer) override {
        const peer_names_t* const names = peer_names();
        std::array<char, net::kPeerNameChars> scratch;
        const std::string_view session =
            names == nullptr ? std::string_view{}
                             : slot_server_t::peer_name(names->holder(peer), scratch);
        return slot_server_t::close_peer(session.empty() ? peer : session);
    }

    /** @brief A FLAT listener's session-departure notifier (#2910), in the facet's departure
     *         slot: a flat listener never installs a peer-down notifier, so the slot is free. */
    void set_session_down_notifier(session_down_fn_t fn, void* ctx) noexcept override {
        if (!peer_named()) store_peer_down(fn, ctx);
    }

   protected:
    using slot_server_t::slot_server_t;
    /** @brief Destroyed only as the concrete server it is, never through this base (#2022):
     *         the derived destructor's `stop_and_join` must run first. */
    ~bus_slot_server_t() = default;

    /**
     * @brief Give the session of @p handle the lasting name its admission supplied, before it is
     *        served; an empty @p name takes it back from a session that never opened.
     * @return False when the session must be refused: another one has the name, it is no legal
     *         name, or there is no room for it. True where no name is kept (none installed).
     */
    [[nodiscard]] bool name_session(peer_handle_t handle, std::string_view name) {
        peer_names_t* const names = peer_names();
        if (names == nullptr) return true;
        if (!name.empty()) return names->give(handle, name) == name_verdict_t::TAKEN;
        names->depart(handle);
        return true;
    }

    /** @brief Arrival: fire the facet's peer-up notifier (#1223 step 2). */
    void announce_peer_up(peer_handle_t handle, std::string_view peer) override {
        notify_peer_up(handle, peer);
    }

    /** @brief Departure: fire the facet's departure slot (RFC-0009 §D.5): the peer-down
     *         notifier, or a flat listener's session-departure notifier (#2910). */
    void announce_peer_down(peer_handle_t handle, std::string_view peer,
                            std::uint32_t lost) override {
        notify_peer_down(handle, peer, lost);
    }

    /**
     * @name The per-frame peer-delivery seam, live — the tier select in both servers'
     *       receive loops reaches `peer_rx_` through exactly these.
     * @{
     */
    /** @brief Deliver an owning view up the peer-named tier. */
    void deliver_to_peer(peer_handle_t peer, view::view_t frame) {
        peer_rx_.deliver(peer, std::move(frame));
    }
    /** @brief Deliver an owning rope up the peer-named tier; a span-only sink materializes a
     *         multi-link one from @p backend, the receiving link's rx source.
     *  @return Whether a sink received it (`receiver_slot_t::deliver_rope`, #2504). */
    [[nodiscard]] bool deliver_to_peer_rope(peer_handle_t peer, view::rope_t frame,
                                            mem::mem_backend_t& backend) {
        return peer_rx_.deliver_rope(peer, std::move(frame), backend);
    }
    /** @} */
};

/**
 * @brief What a concrete stream server derives from: the arm this BUILD binds (#1438).
 *
 * The provider half of the #375 deliverable-3 fold. `tr::net::bus_of` stopped the routing
 * plane from ASKING for a bus on a target that has none; this stops a listener on that
 * target from CARRYING the facet it could never hand out. One `std::conditional_t`, chosen
 * by @ref tr::net::kBusLinks, and the flat listener's layout simply does not contain
 * `bus_link_t` — no base subobject, no second vptr, no `peer_rx_`, no notifier pairs, and
 * none of the vtable entries that hang off them.
 *
 * At the default binding this IS @ref bus_slot_server_t and nothing about a listener moves.
 */
using stream_server_base_t = std::conditional_t<kBusLinks, bus_slot_server_t, flat_slot_server_t>;

}  // namespace tr::net
