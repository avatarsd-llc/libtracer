/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/platform/posix_endpoint.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <utility>

#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/platform/sync.hpp"
#include "socket_send.hpp"

namespace tr::net {

namespace {

/**
 * @brief How a failed `send(2)`/`sendmsg(2)` attempt is classified (#903 / #948).
 */
enum class write_fault_t : std::uint8_t {
    PEER_GONE,      /**< @brief This socket is dead — drop the rest silently (#66 lifecycle). */
    STALLED,        /**< @brief The socket is full: the peer is not taking bytes right now
                                (#838). Healthy call, healthy socket, slow or absent peer. */
    MALFORMED_CALL, /**< @brief The arguments were rejected — OUR defect, not a disconnect. */
};

/** @brief Process-wide malformed-call tally (#948) — see @ref write_fault_stats_t. Word-wide,
 *         as every drop counter is (#1697): a 64-bit atomic is a libatomic call on rv32. */
std::atomic<std::size_t> g_malformed_calls{0};

/** @brief The errno of the most recent malformed-call fault (#948). */
std::atomic<int> g_last_malformed_errno{0};

/**
 * @brief The ONE write-fault policy of the one full-write loop (#903 / #948 / #838).
 *
 * Three outcomes, not two — conflating the last with the first is #948, where one
 * unimplemented flag on one platform's `sendmsg` made every data frame vanish while the
 * connection stayed up, looking exactly like a peer that never asked for anything. Every
 * write is nonblocking (#2252), so no write sleeps and none is interrupted by a signal: an
 * `EINTR` has nothing to resume and is an ordinary malformed call.
 *
 * - **PEER_GONE.** An errno that says this fd is no longer a usable connection (the peer
 *   went away, the route died, the fd is not an open socket), plus the `n == 0` a stream
 *   write of a non-empty buffer must never return. Nothing is deliverable on it: drop the
 *   rest silently, link-down is #66 lifecycle. `EBADF`/`ENOTSOCK` sit here deliberately —
 *   a recycled fd is indistinguishable from a vanished peer, and a teardown race must not
 *   fabricate a defect report in the counter below.
 * - **STALLED.** `EAGAIN`/`EWOULDBLOCK`: the socket is full, because the peer's receive
 *   window is. Nothing is wrong with the call OR the socket — the PEER is not taking bytes
 *   right now. It used to land in MALFORMED_CALL below, which would both mis-file a stalled
 *   peer as a libtracer defect and abandon the record; it is its own arm so the egress keeps
 *   the frame and its offset, resumes it on writability, and attributes the stall to the
 *   peer that earned it.
 * - **MALFORMED_CALL.** Everything else: the kernel rejected the ARGUMENTS (`EOPNOTSUPP`,
 *   `EINVAL`, …) or ran short of buffers (`ENOBUFS`). The socket is fine, so this must never
 *   be read as a disconnect: it is counted and its errno recorded, so the defect is visible,
 *   and the record is abandoned, because the same call would be refused again.
 *
 * @param n The `send(2)` / `sendmsg(2)` return value (must be `<= 0`).
 */
write_fault_t classify_write_fault(ssize_t n) {
    // errno is meaningful only for a negative return.
    if (n == 0) return write_fault_t::PEER_GONE;
    switch (errno) {
        case EAGAIN:
#if EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
            return write_fault_t::STALLED;
        case EPIPE:
        case ECONNRESET:
        case ECONNABORTED:
        case ENOTCONN:
        case ESHUTDOWN:
        case ETIMEDOUT:
        case EHOSTDOWN:
        case EHOSTUNREACH:
        case ENETDOWN:
        case ENETRESET:
        case ENETUNREACH:
        case EBADF:
        case ENOTSOCK:
            return write_fault_t::PEER_GONE;
        default:
            return write_fault_t::MALFORMED_CALL;
    }
}

/** @brief Count one malformed-call fault (#948): the call is abandoned, since a call malformed
 *         in its arguments is refused again however often it is made. */
void count_malformed_call() {
    g_malformed_calls.fetch_add(1, std::memory_order_relaxed);
    g_last_malformed_errno.store(errno, std::memory_order_relaxed);
}

/** @brief The errno the #948 injection seam wants this attempt to fail with, or 0. */
int injected_write_errno() {
    // Compiled out (#1719), or unarmed: 0, and the real syscall runs.
    return tr::detail::fire_fault_hook<tr::detail::write_fault_inject_hook_t>();
}

/** @brief One nonblocking write attempt through the #948 injection seam, with the socket
 *         layer's flags (`socket_send.hpp`, #3127); with @p pin , the owner of the bytes when
 *         the build sends by reference (#3353), the pinned write. */
template <class... Pin>
ssize_t send_gather(int fd, const msghdr& msg, const Pin&... pin) {
    if (const int fake = injected_write_errno(); fake != 0) {
        errno = fake;
        return -1;
    }
    if constexpr (sizeof...(Pin) == 0)
        return detail::socket_send(fd, msg);
    else
        return detail::socket_send_pinned(fd, msg, pin...);
}

}  // namespace

bool parse_ipv4(std::string_view host, ::in_addr& out) noexcept {
    char text[INET_ADDRSTRLEN];
    if (host.size() >= sizeof(text)) return false;
    std::copy_n(host.data(), host.size(), text);  // an empty view may carry a null data()
    text[host.size()] = '\0';
    return ::inet_pton(AF_INET, text, &out) == 1;
}

write_fault_stats_t write_fault_stats() noexcept {
    return {.malformed_calls = g_malformed_calls.load(std::memory_order_relaxed),
            .last_errno = g_last_malformed_errno.load(std::memory_order_relaxed)};
}

/**
 * @brief The fallback adapter's state: the private module and the one thread that drives it,
 *        in one block drawn from the link's stack plane. It records that plane, so the link
 *        holds only the pointer.
 */
struct posix_endpoint_t::fallback_t {
    /** @brief Opens the private module; the block came from @p s . */
    explicit fallback_t(mem::block_source_t& s) noexcept : src(&s) {}
    mem::block_source_t* src; /**< @brief Where this block (and the thread's stack) came from. */
    wait_module_t module;     /**< @brief The private module. */
    static_thread_t thread;   /**< @brief Its driver. */
};

posix_endpoint_t::~posix_endpoint_t() {
    stop_and_join();
    if (fallback_t* const f = fallback()) mem::drop_in(*f->src, f);
}

void posix_endpoint_t::thread_entry(void* fallback) {
    static_cast<fallback_t*>(fallback)->module.run();
}

bool posix_endpoint_t::start(std::size_t stack_size, mem::block_source_t& src) {
    if (node_ != nullptr) {
        wait_.store(node_, std::memory_order_seq_cst);  // before attach reads the mark
        return true;
    }
    // A build without link threads (kLinkThreads: the lwIP adapter's, #2148, a single
    // executor's, #2596, or one bound to reclaim_strict_t, #3383) runs none: a link waits on the
    // node's module or not at all.
    if constexpr (!kLinkThreads) return false;
    // The fallback adapter: a private module, drawn from the stack plane with the thread's
    // stack, and one thread of the link's own to drive it.
    fallback_t* const f = mem::make_in<fallback_t>(src, src);
    [f](auto& slot) {
        if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(slot)>>) slot = f;
    }(fallback_);
    if (f == nullptr || !f->module.ok()) return false;
    wait_.store(&f->module, std::memory_order_seq_cst);  // before attach reads the mark
    if (f->thread.start(&posix_endpoint_t::thread_entry, f, stack_size, "tr_wait", src))
        return true;
    wait_.store(nullptr, std::memory_order_release);
    return false;
}

void posix_endpoint_t::stop_and_join() {
    assert(!on_callback_thread() && "a link's destructor runs off every callback thread");
    stop_waiting();
    // The one wait: a private module's driver ends once its callback in flight returns, and on
    // the node's module the detach waits out this link's own callback in flight, if any.
    if (fallback_t* const f = fallback()) f->thread.join();
    if (wait_module_t* const w = waiting()) w->detach(src_);
}

void posix_endpoint_t::stop_waiting() {
    // Before any descriptor is read: a callback's release_fd that runs after this keeps its fd.
    shut_.store(true, std::memory_order_seq_cst);
    // The stopper's half of attach's argument: the mark, then the module. None yet means no
    // attach is visible, and a starter that stores the module after this load reads the mark.
    wait_module_t* const w = wait_.load(std::memory_order_seq_cst);
    if (w == nullptr) return;
    // Nothing is waited for: the thread may be this one, or be inside a callback that waits on
    // this one. A private module's driver sees the stop once its callback returns and ends; the
    // destructor joins it.
    if (fallback_t* const f = fallback()) f->module.stop();
    w->disarm(src_);
}

bool posix_endpoint_t::attach(wait_source_t& s, int fd, wait_source_t::fire_t fire,
                              bool write) noexcept {
    s.fd.store(fd, std::memory_order_relaxed);
    s.fire = fire;
    s.ctx = this;
    if (write) s.interest.store(wait_source_t::kWrite, std::memory_order_relaxed);
    if (!waiter().attach(s)) return false;
    // A starter stored wait_ (in start) and then reads the mark here; stop_waiting stores the
    // mark and then loads wait_. All four are seq_cst, so of the two loads at least one sees the
    // other side's store:
    //  - the stopper found no module: its load came before the store of wait_, so this read
    //    comes after the mark and sees it. The stopper disarmed nothing; this takes s off.
    //  - this read missed the mark: the stopper's load comes after the store of wait_ and sees
    //    the module. Its disarm also comes after the attach above, for a disarm that held the
    //    module's lock first would have made the mark visible here. It takes s off.
    //  - both saw: the stopper's disarm came before the attach and did nothing, or after it and
    //    took s off; the disarm below does the other one's part, or nothing.
    // Off the wait does not mean never fired: the driver may fire s between the attach and this
    // read, and a later detach waits for that callback. A stopper that found no module stopped
    // none, so a private module's driver may idle with nothing registered until the destructor
    // stops it. Only this call's own attach is undone, through the source: a refused one
    // returned above, and no callback re-attaches s meanwhile (a dialler's never does, and a
    // listener's first attach is in its constructor).
    if (!shut_seq()) return true;
    waiter().disarm(s);
    return false;
}

void posix_endpoint_t::release_fd(std::atomic<int>& slot, int fd) noexcept {
    // Cleared, THEN the mark read, against stop_waiting's mark-then-read (both
    // seq_cst): a teardown that read this fd sees it kept open, and one that read -1 found
    // it gone, so no shutdown lands on a closed descriptor.
    slot.store(-1, std::memory_order_seq_cst);
    if (!shut_.load(std::memory_order_seq_cst)) {
        ::close(fd);
        return;
    }
    slot.store(fd, std::memory_order_relaxed);  // the destructor closes it
}

void posix_endpoint_t::release_listen(int fd) noexcept {
    if (fd >= 0) (void)::shutdown(fd, SHUT_RDWR);
}

stream_endpoint_t::~stream_endpoint_t() {
    // The derived destructor already ran stop_and_join (its first act, per the
    // posix_endpoint_t teardown invariant), so nothing races this exchange.
    const int leftover = conn_fd_.exchange(-1, std::memory_order_relaxed);
    if (leftover >= 0) ::close(leftover);
    egress_.close(peer_);  // every waiting frame and lane back to the link's store
}

write_result_t stream_endpoint_t::write_all(int fd, std::span<const std::byte> bytes) {
    const ::iovec v{const_cast<std::byte*>(bytes.data()), bytes.size()};
    // An empty record is a complete one, with no syscall.
    return write_all_iov(fd, std::span<const ::iovec>(&v, bytes.empty() ? 0 : 1));
}

namespace {
/**
 * @brief @ref stream_endpoint_t::write_all_iov ; with @p pin , the owner of @p vec 's bytes
 *        when the build sends by reference (#3353), every call of the record is the pinned
 *        write. A default build has only the instance without one, inlined into
 *        @ref stream_endpoint_t::write_all_iov as the loop was before, so it adds no call and no
 *        stack frame.
 */
template <class... Pin>
[[gnu::always_inline]] inline write_result_t write_iov(int fd, std::span<const ::iovec> vec,
                                                       const Pin&... pin) {
    if (fd < 0) return {write_outcome_t::GONE, 0};
    std::size_t moved = 0;  // bytes of this record on the socket
    std::size_t i = 0;      // the first entry not yet fully written
    std::size_t skip = 0;   // bytes of entry i already written
    while (i < vec.size()) {
        msghdr msg{};
        // sendmsg does not modify the iovec array; the cast is the C API's missing const,
        // not a licence to consume the caller's gather (#932). A write that stopped INSIDE
        // entry i finishes that entry alone from a local view of its rest, then re-gathers
        // from the next boundary: the gather stays read-only, so a fan-out needs no per-peer
        // copy.
        ::iovec rest{static_cast<std::byte*>(vec[i].iov_base) + skip, vec[i].iov_len - skip};
        msg.msg_iov = const_cast<::iovec*>(vec.data() + i);
        msg.msg_iovlen = vec.size() - i;
        // The producer's hold-for-more hint (#3225): the socket keeps the bytes for the next
        // write, so on Linux a burst goes out in full segments with Nagle's algorithm off.
        msg.msg_flags = more_follows_t::held() ? detail::kSendMore : 0;
        if (skip != 0) {
            msg.msg_iov = &rest;
            msg.msg_iovlen = 1;
        }
        // Nonblocking (#2252): a full socket refuses the call at once, so no caller waits on
        // a peer that stopped reading.
        const ssize_t n = send_gather(fd, msg, pin...);
        if (n <= 0) {
            const write_fault_t fault = classify_write_fault(n);
            if (fault == write_fault_t::STALLED) return {write_outcome_t::STALLED, moved};
            if (fault == write_fault_t::PEER_GONE)
                return {write_outcome_t::GONE, moved};  // dead socket → drop the rest
            // Our call, not the peer: counted. Before the record's first byte that costs the
            // record alone; after it, the egress condemns the peer, since half a record leaves
            // the peer's framing out of step (#3130).
            count_malformed_call();
            return {write_outcome_t::FAILED, moved};
        }
        moved += static_cast<std::size_t>(n);
        // Advance past every fully-written entry — the stream may stop at any byte boundary.
        skip += static_cast<std::size_t>(n);
        while (i < vec.size() && skip >= vec[i].iov_len) {
            skip -= vec[i].iov_len;
            ++i;
        }
    }
    return {write_outcome_t::COMPLETE, moved};
}
}  // namespace

write_result_t stream_endpoint_t::write_all_iov(int fd, std::span<const ::iovec> vec) {
    return write_iov(fd, vec);
}

namespace {
/** @brief A write result as one egress turn: a stalled write holds the frame, a failed one
 *         abandons it. */
egress_step_t step_of(const write_result_t& r) noexcept {
    return {.moved = r.moved,
            .held = r.outcome == write_outcome_t::STALLED,
            .failed = r.outcome >= write_outcome_t::FAILED,
            .gone = r.outcome == write_outcome_t::GONE};
}

/**
 * @brief Write the session name of @p peer, `p<slot>~<gen>`, into @p out; empty when it
 *        does not fit.
 *
 * The ONE spelling of a session's name: @ref slot_server_t::peer_name answers with it and
 * @ref parse_session_name reads only what it writes, so a name and a handle cannot disagree. The
 * tenancy generation is part of it: a reused slot gets a fresh name, so a route another node still
 * holds for the previous session names nobody, and a delivery along it is refused.
 */
std::string_view format_session_name(peer_handle_t peer, std::span<char> out) noexcept {
    if (out.size() < 2) return {};
    char* const last = out.data() + out.size();
    out[0] = 'p';
    auto r = std::to_chars(out.data() + 1, last, peer.index);
    if (r.ec != std::errc{} || r.ptr == last) return {};
    *r.ptr = kTenancySeparator;
    r = std::to_chars(r.ptr + 1, last, peer.generation);
    if (r.ec != std::errc{}) return {};
    return std::string_view(out.data(), static_cast<std::size_t>(r.ptr - out.data()));
}

/**
 * @brief The handle session name @p name spells, or a handle that is not valid: only the exact
 *        spelling @ref format_session_name writes reads back, so a name names a session exactly
 *        when it is that session's handle spelled out.
 */
peer_handle_t parse_session_name(std::string_view name) noexcept {
    // Read the two numbers wherever they are, then accept only the handle whose spelling is
    // `name` itself: a malformed name reads back to some handle whose spelling differs.
    const std::size_t sep = name.find(kTenancySeparator);
    if (sep == std::string_view::npos || sep == 0) return {};
    peer_handle_t h{};
    (void)std::from_chars(name.data() + 1, name.data() + sep, h.index);
    (void)std::from_chars(name.data() + sep + 1, name.data() + name.size(), h.generation);
    std::array<char, kPeerNameChars> spelled{};
    return format_session_name(h, spelled) == name ? h : peer_handle_t{};
}
}  // namespace

egress_step_t stream_endpoint_t::write_gather(int fd, std::span<const ::iovec> vec) {
    return step_of(write_all_iov(fd, vec));
}

egress_step_t stream_endpoint_t::write_frame(int fd, const egress_frame_t& f, std::size_t off) {
    // One gathered write from byte off: the head the frame copied, then a kept value's
    // links straight from the published block (RFC-0028 §6.9).
    std::array<::iovec, kMaxInlineIov> inline_vec;
    const std::size_t from = off;
    std::size_t room = f.span_count();
    if constexpr (mem::kLinkIoBytes != 0) {
        // A pool that is full of frames must not refuse one that is part-written, so nothing is
        // drawn here (#3505): a frame of more spans than the table holds, or past its stage's
        // window, takes several writes, each but the last held for the next (#3225).
        room = std::min(room, inline_vec.size());
        while (f.staged() || f.span_count() > room) {
            const std::size_t n = f.spans_from(off, inline_vec.data(), room);
            std::size_t bytes = 0;
            for (std::size_t i = 0; i < n; ++i) bytes += inline_vec[i].iov_len;
            if (off + bytes == f.size()) break;
            const more_follows_t more;
            write_result_t r = write_all_iov(fd, std::span<const ::iovec>(inline_vec.data(), n));
            off += r.moved;
            if (r.outcome != write_outcome_t::COMPLETE) {
                r.moved = off - from;
                return step_of(r);
            }
        }
    }
    iov_table_t<::iovec> table(inline_vec, *io_src_);
    ::iovec* const vec = table.acquire(room);
    // Refused before a byte moved: a shed frame, never a desync (off == 0), or a condemned
    // peer when the frame was already part-written.
    if (vec == nullptr) return {0, false, true};
    const std::span<const ::iovec> rec(vec, f.spans_from(off, vec, room));
    if constexpr (detail::kSendByRefMin != SIZE_MAX) {
        // A whole wire frame at the threshold (frame_of) goes by reference, pinned by the frame
        // (#3353): the socket layer holds it until the peer acknowledges it.
        if (f.value() == nullptr && f.size() >= detail::kSendByRefMin) {
            const detail::send_pin_t pin{
                .owner = const_cast<egress_frame_t*>(&f),
                .retain = [](void* o) noexcept { static_cast<egress_frame_t*>(o)->retain(); },
                .release =
                    [](void* o) noexcept {
                        egress_frame_t::release(static_cast<egress_frame_t*>(o));
                    }};
            return step_of(write_iov(fd, rec, pin));
        }
    }
    egress_step_t step = write_gather(fd, rec);
    step.moved += off - from;
    return step;
}

std::size_t stream_endpoint_t::retained_parts(std::span<std::span<const std::byte>> parts,
                                              std::span<const std::span<const std::byte>> head,
                                              const graph::value_t& value) noexcept {
    if (head.size() + value.link_count() > parts.size()) return parts.size() + 1;
    std::size_t i = 0;
    for (const std::span<const std::byte>& h : head) parts[i++] = h;
    for (const view::view_t& l : value.links()) parts[i++] = l.bytes();
    return i;
}

egress_frame_t* stream_endpoint_t::frame_of(std::span<const ::iovec> rec,
                                            const graph::value_t* value) const {
    if constexpr (detail::kSendByRefMin != SIZE_MAX) {
        // By reference (#3353): the whole wire frame, header and payload, is built once here,
        // one contiguous span every session's socket layer holds until its peer acknowledges
        // it, so no session copies a header or the payload (maintainer ruling of 2026-12-25).
        if (value != nullptr && value->total_length() >= detail::kSendByRefMin) value = nullptr;
    }
    // The value's links end the gather, one entry per non-empty link: the frame copies what
    // comes before them and keeps the value itself.
    std::size_t tail = 0;
    if (value != nullptr)
        for (const view::view_t& l : value->links()) tail += l.bytes().empty() ? 0 : 1;
    const std::span<const ::iovec> vec = rec.first(rec.size() - tail);
    std::size_t head = 0;
    for (const ::iovec& v : vec) head += v.iov_len;
    return egress_frame_t::make(
        *io_src_, head,
        [&](std::span<std::byte> out) {
            std::size_t at = 0;
            for (const ::iovec& v : vec) {
                if (v.iov_len != 0) std::memcpy(out.data() + at, v.iov_base, v.iov_len);
                at += v.iov_len;
            }
            return at;
        },
        value);
}

std::uint64_t stream_endpoint_t::sweep_one(std::uint64_t now, std::uint64_t deadline,
                                           bool* abandoned) {
    sweep_t sw{.now = now, .deadline = deadline};
    // Read before the flags and compared inside the role: a verdict the epoch moved under is void.
    const std::uint32_t epoch = epoch_.of(0);
    // The slot server's rule (#2812): each direction is owed and moved on its own. What is
    // owed is read FIRST, with acquire: each writer marks its progress before it publishes
    // what it still owes (release), so a turn that lands between the reads is seen as moved
    // whenever its debt is seen, and never closes a live peer.
    // A connect in flight owes the connection itself (#2857), and moves nothing until it
    // ends: one the network never answers is frozen like a stalled frame. A connect that
    // completes after this read and before the condemn below is closed as frozen all the same:
    // it took the whole window, and the link reports down and heals like any frozen peer.
    const bool dialing = dial_.load(std::memory_order_acquire) == kDialing;
    const bool tx_owed = peer_.wants_write() || dialing;
    const bool rx_owed = rx_owed_.load(std::memory_order_acquire);
    const bool tx = tx_moved_.exchange(false, std::memory_order_relaxed);
    const bool rx = rx_moved_.exchange(false, std::memory_order_relaxed);
    if (!sw.frozen(tx_owed || rx_owed, (!tx && tx_owed) || (!rx && rx_owed), live_since_))
        return sw.next;
    // Inside the writer role, so the fd it shuts down stays the peer's, and only in the epoch
    // the flags were read in; a role somebody holds is a write in progress, and the check one
    // window on asks again.
    if (!egress_.condemn_held(
            peer_, [this] { condemn_fd(conn_fd_.load(std::memory_order_acquire)); },
            (!rx && rx_owed) || dialing,
            [&] { return epoch_.word().load(std::memory_order_acquire) == epoch; },
            [this] { arm_write(src_); }))
        return now + (now - deadline) + 1;
    live_since_ = now;
    frozen_closed_.fetch_add(1, std::memory_order_relaxed);
    // An abandoned connect goes down HERE, not when its socket reports (#2857): the shutdown
    // above ends it on a host, but lwIP cannot shut a connect in flight down, and that socket
    // lingers until lwIP's own connect gives up. Moving the dial off kDialing makes this the
    // one report: the driving thread's turn on that socket then closes it and reports nothing.
    std::uint8_t was = kDialing;
    if (dialing && abandoned != nullptr &&
        dial_.compare_exchange_strong(was, kDialAbandoned, std::memory_order_acq_rel)) {
        // The held sends go, and every later one is shed, counted: the link is down now. The
        // teardown's own close of this peer then finds it closed.
        egress_.close(peer_);
        *abandoned = true;
    }
    return 0;
}

void stream_endpoint_t::note_egress(const egress_result_t& r) noexcept {
    if (r.shed != 0) drops_.count_dropped_tx(r.shed);
    if (r.stalled != 0) stalled_tx_.fetch_add(r.stalled, std::memory_order_relaxed);
}

bool posix_endpoint_t::pause_reads_while_busy(wait_source_t& s,
                                              const egress_peer_t& egress) noexcept {
    wait_module_t& w = waiter();
    // Pause, then look again: a writer lets the role go, then looks for the pause (both
    // seq_cst). Either it finds the pause and lifts it, or this finds the egress idle.
    w.pause_reads(s, true);
    if (egress.busy()) return true;
    w.pause_reads(s, false);
    return false;
}

void stream_endpoint_t::condemn_fd(int fd) noexcept {
    // One teardown path, with its departure notification (the close_peer discipline): the
    // fd stays owned by whoever opened it.
    if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
}

void stream_endpoint_t::flush_one(int fd) {
    // The driving thread owns the fd's lifecycle, so the turn names it directly; it never
    // waits.
    note_egress(egress_.flush(
        peer_,
        [&](const egress_frame_t& f, std::size_t off) {
            return note_moved(tx_moved_, write_frame(fd, f, off));
        },
        [fd] { condemn_fd(fd); }));
    disarm_flushed(src_, peer_);
}

void stream_endpoint_t::disarm_flushed(wait_source_t& s, egress_peer_t& peer) {
    // Interest follows what waits, armed here too: a session's first frame is flushed before
    // any writability event, and one the socket cut short would otherwise wait for the next
    // send (#2781). A frame in a lane counts: a holder that writes nothing
    // (`egress_t::with_role`) leaves it to this flush (#3270). A writer role held on another
    // thread does not: this level-triggered wait would fire on it every pass while the holder
    // keeps it, and on one core this thread would never let that holder run (#3396). The
    // request is left to the holder instead, which asks again once it lets the role go.
    // The handoff (egress_t::waiter_arms): disarm FIRST, then ask, both seq_cst. Either the
    // ask finds the role free and arms what the holder left, or it marks the held role and
    // the holder's release, after this disarm, finds the mark and arms again. A request that
    // stands while something waits and nobody holds the role is kept, with no disarm.
    if (!egress_t::waiter_arms(peer)) {
        waiter().want_write(s, false);
        if (!egress_t::waiter_arms(peer)) return;
    }
    waiter().want_write(s, true);
}

bool stream_endpoint_t::start_dial(int fd, const ::sockaddr* to, ::socklen_t len) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        (::connect(fd, to, len) < 0 && errno != EINPROGRESS)) {
        ::close(fd);
        return false;
    }
    // Published before the fd: a send from here on is a counted drop until the dial is up.
    dial_.store(kDialing, std::memory_order_relaxed);
    conn_fd_.store(fd, std::memory_order_release);
    return true;
}

stream_endpoint_t::dial_turn_t stream_endpoint_t::finish_dial(int fd) {
    // SO_ERROR names a connect that failed; a connected socket also has a peer. A connect the
    // liveness check shut down reports neither on every platform, so both are asked. A negative
    // fd is no socket, so its getsockopt fails: that is the failed dial the caller names.
    int err = 0;
    ::socklen_t err_len = sizeof(err);
    ::sockaddr_storage peer{};
    ::socklen_t peer_len = sizeof(peer);
    const bool up = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) == 0 && err == 0 &&
                    ::getpeername(fd, reinterpret_cast<::sockaddr*>(&peer), &peer_len) == 0;
    // A new connection moved: the liveness check starts its record from here.
    tx_moved_.store(true, std::memory_order_relaxed);
    rx_moved_.store(true, std::memory_order_relaxed);
    // One mover off kDialing reports the outcome: a check that abandoned the dial first has
    // reported its down, and a connect that completed after that is closed unreported.
    std::uint8_t was = kDialing;
    if (!dial_.compare_exchange_strong(was, up ? kDialNone : kDialAbandoned,
                                       std::memory_order_acq_rel))
        return dial_turn_t::ABANDONED;
    return up ? dial_turn_t::UP : dial_turn_t::FAILED;
}

void stream_endpoint_t::depart() {
    waiter().detach(src_);
    src_.interest.store(0, std::memory_order_relaxed);  // a next peer starts unarmed
    epoch_.move();  // before the egress closes: an egress opened after this is in the new epoch
    teardown_peer(src_.fd.load(std::memory_order_relaxed));
}

void stream_endpoint_t::teardown_peer(int fd) {
    // shutdown first so a write in flight returns; the egress close then waits out the
    // writer role and releases every frame, so no sender reads conn_fd_ after this: only
    // then is the fd reset and closed (never a write to a closed or reused fd).
    ::shutdown(fd, SHUT_RDWR);
    egress_.close(peer_);
    rx_owed_.store(false, std::memory_order_relaxed);  // a gone peer owes nothing (#2812)
    release_fd(conn_fd_, fd);
    // Nor a connect (#2857): reset after the fd, so link_up() never reads a failed or abandoned
    // dial as up in between.
    dial_.store(kDialNone, std::memory_order_release);
}

void stream_endpoint_t::shut_down_stream() {
    // Off the wait first, so no new callback can tear the peer down under this one. One in
    // flight may still run: the fd is read after the link is marked shut, so it stays open.
    stop_waiting();
    const int fd = conn_fd_.load(std::memory_order_seq_cst);
    if (fd >= 0) teardown_peer(fd);
}

bool stream_endpoint_t::accept_one(int listen_fd, function_ref_t<bool(int)> on_accept,
                                   wait_source_t::fire_t fire) {
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    if (fd < 0) return false;
    if (!on_accept(fd)) {  // per-peer setup / handshake failed → reject
        ::close(fd);
        return false;
    }
    conn_fd_.store(fd, std::memory_order_relaxed);
    tx_moved_.store(true, std::memory_order_relaxed);  // a new peer starts alive (#2198)
    rx_moved_.store(true, std::memory_order_relaxed);
    // The listener's source carries the connection now: nobody else is accepted until the
    // peer departs and `relisten` puts it back. The egress, closed since construction or the
    // last teardown, opens once, last, with the source on the connection: no sender can arm
    // write interest on the listening socket.
    // A refused registration refuses the peer and puts the listener back, so the link keeps
    // accepting rather than going deaf.
    const wait_source_t::fire_t on_listen = src_.fire;
    waiter().detach(src_);
    if (!attach(src_, fd, fire)) {
        teardown_peer(fd);
        relisten(listen_fd, on_listen);
        return false;
    }
    egress_.open(peer_);  // release: a sender that claims the role then sees the fd
    return true;
}

void stream_endpoint_t::relisten(int listen_fd, wait_source_t::fire_t fire) {
    (void)attach(src_, listen_fd, fire);
}

// ---------------------------------------------------------------------------
// slot_server_t — the multi-peer slot/poll machinery both stream servers share
// (#871). One home for the shape transport_tcp.cpp and transport_ws.cpp used to
// restate line-for-line; only framing and handshake stay in the derived TUs.
// ---------------------------------------------------------------------------

slot_server_t::~slot_server_t() {
    // The derived destructor's first act was stop_and_join, so the link is off the wait
    // and nothing races either close below.
    if (listen_fd_ >= 0) ::close(listen_fd_);
    for (session_base_t* const s : slots_) {
        const int fd = s->fd.exchange(-1, std::memory_order_relaxed);
        if (fd >= 0) ::close(fd);
        egress_.close(s->egress);  // its waiting frames and lanes back to the link's store
        slots_.source().release(kind_->destroy(s), kind_->bytes, kind_->align);
    }
}

bool slot_server_t::bind_listen(std::uint16_t bind_port) {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;

    const int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(bind_port);
    // SOMAXCONN: the OS's own accept-queue bound — admission is per-connection in
    // accept_peer (the max_peers deployment cap), never a synthetic backlog.
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0 ||
        ::listen(listen_fd_, SOMAXCONN) < 0) {
        close_listen();
        return false;
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &blen) == 0)
        bound_port_ = ntohs(bound.sin_port);
    return true;
}

void slot_server_t::close_listen() noexcept {
    ::close(listen_fd_);
    listen_fd_ = -1;
}

void slot_server_t::enumerate_peer_stats(const peer_stats_visitor_t& visit) const {
    // The name, address and subject are spelled on the stack for the visit: no session keeps
    // any of them.
    char name[kPeerNameChars];
    char subject[kPeerNameChars];
    std::array<char, INET_ADDRSTRLEN + 6> at{};
    const std::lock_guard lock(peers_m_);
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        session_base_t& s = *slots_[i];
        if (!s.open.load(std::memory_order_relaxed) || !s.handle.valid() ||
            s.condemned.load(std::memory_order_relaxed))
            continue;
        ::sockaddr_in peer{};
        ::socklen_t len = sizeof(peer);
        std::size_t n = 0;
        if (::getpeername(s.fd.load(std::memory_order_relaxed),
                          reinterpret_cast<::sockaddr*>(&peer), &len) == 0 &&
            ::inet_ntop(AF_INET, &peer.sin_addr, at.data(), INET_ADDRSTRLEN) != nullptr) {
            n = std::strlen(at.data());
            at[n++] = ':';
            n = static_cast<std::size_t>(
                std::to_chars(at.data() + n, at.data() + at.size(), ntohs(peer.sin_port)).ptr -
                at.data());
        }
        const auto read = [](const std::atomic<std::uint32_t>& c) {
            return c.load(std::memory_order_relaxed);
        };
        static const session_counters_t none{};
        const session_counters_t* kept = counters_of(s);
        const session_counters_t& c = kept != nullptr ? *kept : none;
        visit(peer_stats_t{peer_name(s.handle, name), i, s.handle.generation,
                           std::string_view(at.data(), n), peer_subject(s.handle, subject),
                           s.read_tally.refused_count(), read(c.rx_frames), read(c.rx_bytes),
                           read(c.rx_drops), read(c.tx_frames), read(c.tx_bytes),
                           read(c.tx_drops)});
    }
}

std::size_t slot_server_t::tx_slots_busy() const {
    const std::lock_guard lock(peers_m_);
    std::size_t busy = 0;
    for (const session_base_t* const s : slots_)
        busy += s->fd.load(std::memory_order_relaxed) >= 0 && s->egress.wants_write();
    return busy;
}

void slot_server_t::enumerate_peers(const peer_visitor_t& visit) const {
    enumerate_peer_stats([&](const peer_stats_t& p) { visit(p.name); });
}

bool slot_server_t::link_up() const noexcept {
    if (bus_mode()) return true;
    const std::lock_guard lock(peers_m_);
    return any_open_locked();
}

bool slot_server_t::any_open_locked() const {
    // The lock orders this read after every growth of the table.
    for (const session_base_t* const o : slots_)
        if (o->open.load(std::memory_order_acquire)) return true;
    return false;
}

std::string_view slot_server_t::peer_name(peer_handle_t peer, std::span<char> scratch) const {
    // A session's name IS `p<slot>~<gen>` spelled from its handle, kept by no slot, so the
    // answer is that formatting and needs neither peers_m_ nor the slot vector. That
    // is what makes this callable per frame from the delivery callback at the cost the free
    // string_view tag used to have.
    if (!peer.valid()) return {};
    return format_session_name(peer, scratch);
}

std::string_view slot_server_t::peer_subject(peer_handle_t peer, std::span<char> scratch) const {
    // The SUBJECT and the peer NAME coincide for this kind, and deliberately so: the session
    // token `p<slot>~<gen>` is the only per-writer discriminator a stream server has until an
    // authentication layer mints a real one (ADR-0045). What does NOT coincide is their
    // AVAILABILITY to the ROUTING PLANE — `peer_name` is an ADDRESSING answer the plane
    // reaches through the `bus_link_t` facet, which a FLAT server does not expose (and which
    // a `kBusLinks = false` build does not even carry, #1438), while this is on `transport_t`
    // and answers at either setting of `peer_named`. That difference IS ADR-0082's decouple,
    // expressed in one override. The formatting is shared rather than duplicated because the
    // two coincide in VALUE.
    return peer_name(peer, scratch);
}

/**
 * @brief Resolve `p<slot>~<gen>` to that slot's directed endpoint — the facade is
 *        SLOT-scoped, not session-scoped (#1153).
 *
 * The returned facade is one object per slot for the link's life. The NAME is
 * session-scoped (it carries the tenancy generation, see accept_peer), so a fresh resolve
 * never reaches the next session; but a caller holding the POINTER across the named
 * peer's departure sends into whichever session next claims the slot, and
 * `peer_endpoint_t::send`'s `open` check cannot catch it — that check is true for
 * whoever occupies the slot at send time, which is precisely the stranger. Hence the
 * resolve-per-use contract on @ref bus_link_t::peer_link.
 *
 * No production caller is exposed (all re-resolve per send), so this remains an API
 * hazard rather than a live defect. The ESP plane's equivalent hazard was closed
 * independently under #1013 via a per-resolution handle that stamps the slot and the
 * generation it resolved against, so a send compares that generation instead of
 * re-reading the slot's — "both server planes at once" was not how it played out.
 * Whether the POSIX plane adopts the same structural fix is an open maintainer call;
 * #1013's resolution is the precedent to point at, not a plan already decided.
 */
peer_route_t slot_server_t::peer_route(std::string_view peer) {
    // The name is the handle spelled out, so it reads back to the handle it names, and the
    // handle's lookup is the tenancy check: a name carrying a departed session's generation,
    // or none at all, names no open slot and is refused.
    const peer_handle_t handle = parse_session_name(peer);
    transport_t* const link = peer_link_of(handle);
    return link != nullptr ? peer_route_t{.link = link, .session = handle} : peer_route_t{};
}

slot_server_t::session_base_t* slot_server_t::open_slot_locked(peer_handle_t peer) const {
    // `p<slot>~<gen>` names slot `slot` in tenancy `gen` (see `peer_name`), so the slot IS
    // the lookup and the handle compare IS the tenancy check: a departed session's handle
    // equals no open slot's. An open slot's handle is always valid (teardown_slot retires the
    // handle and clears `open` in one section under peers_m_), so a handle that is not valid
    // equals none.
    if (peer.index >= slots_.size()) return nullptr;
    session_base_t* const s = slots_[peer.index];
    return s->open.load(std::memory_order_relaxed) && s->handle == peer ? s : nullptr;
}

transport_t* slot_server_t::peer_link_of(peer_handle_t peer) {
    const std::lock_guard lock(peers_m_);
    session_base_t* const s = open_slot_locked(peer);
    return s != nullptr ? &endpoint_of(*s) : nullptr;
}

void slot_server_t::send_to(std::uint64_t reply_to,
                            std::span<const std::span<const std::byte>> iov) {
    // The handle names the session that asked; the slot's endpoint sends to it alone, and its
    // egress sheds the frame if another session took the slot meanwhile.
    if (transport_t* const to = peer_link_of(peer_handle_t::from_bits(reply_to)))
        return to->send_to(reply_to, iov);
    drops_.count_dropped_tx();
}

read_tally_t* slot_server_t::inbound_tally() noexcept {
    // Asked inside a delivery, on the driving thread: the slot table's only mutator, so the
    // lookup takes no lock. `delivering_` names the session whose frame is in flight and is
    // cleared once it is handed up, so outside a delivery this answers null.
    if (!delivering_.valid() || delivering_.index >= slots_.size()) return nullptr;
    return tally_of(slots_[delivering_.index]->read_tally);
}

void slot_server_t::close_after_flush(session_base_t& s, bool force) {
    // Against flush_peer's half, both fenced: either the flush sees the mark, or this sees
    // the socket no longer full. A second call finds the mark and stops waiting.
    const bool again = s.condemned.exchange(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (force || again || !s.egress.busy()) condemn_fd(s.fd.load(std::memory_order_relaxed));
}

bool slot_server_t::close_peer(std::string_view peer) {
    // Shutdown-only under peers_m_; the driving thread's next pass observes the close and runs
    // the IDENTICAL remote-FIN teardown — no duplicate logic, and no off-thread touch of the
    // driving-thread-only buffers teardown_slot's on_slot_reset hook clears. The fd cannot be
    // closed under us: teardown un-names the slot under this same lock before it closes it.
    const peer_handle_t handle = parse_session_name(peer);
    const std::lock_guard plock(peers_m_);
    session_base_t* const s = open_slot_locked(handle);
    if (s == nullptr) return false;
    on_closing(*s, false);
    close_after_flush(*s, false);  // no longer listed (#2970)
    return true;
}

std::uint64_t slot_server_t::sweep(std::uint64_t now, std::uint64_t deadline) {
    // Under peers_m_, the close_peer discipline: teardown un-names a slot under this lock
    // before it closes the fd, so a named slot's fd is still its own here.
    sweep_t sw{.now = now, .deadline = deadline};
    // A pending session is judged against its kind's own window (#2152): one that has not
    // completed its opening request (its egress opens with the reply to it) against the
    // request window, one that owes its credential against the auth window (#3199). A window
    // of 0, a served session's included, is the call's own deadline.
    static constexpr std::array<std::uint64_t, 2> kPendingWindow{kWsAuthWindow, kWsRequestWindow};
    std::size_t closed = 0;
    const std::lock_guard lock(peers_m_);
    for (session_base_t* const s : slots_) {
        // Acquire pairs with accept_peer's release of the fd: a slot whose fd is seen
        // published also shows its fresh progress flags, never a reused slot's stale ones.
        const int fd = s->fd.load(std::memory_order_acquire);
        if (fd < 0 || !s->handle.valid()) continue;
        // Owed first, with acquire (the order sweep_one explains, #2812): progress marked
        // before a debt was published is then never missed.
        const bool tx_owed = s->egress.wants_write();
        const bool rx_owed = s->rx_owed.load(std::memory_order_acquire);
        const bool tx = s->tx_moved.exchange(false, std::memory_order_relaxed);
        const bool rx = s->rx_moved.exchange(false, std::memory_order_relaxed);
        // A session not yet served is stuck at every check: the first check stamps it, and
        // its own traffic never extends it (#2152).
        const bool pending = s->pending.load(std::memory_order_relaxed);
        s->live_since = std::min(s->live_since, now);
        const std::uint64_t w = pending ? kPendingWindow[s->egress.closed()] : 0;
        sweep_t by{.now = now, .deadline = w == 0 ? deadline : now - std::min(w, now)};
        const bool frozen =
            by.frozen(pending || tx_owed || rx_owed,
                      pending || (!tx && tx_owed) || (!rx && rx_owed), s->live_since);
        sw.due(by.next);
        if (!frozen) continue;
        // A frozen peer is shut at once; a pending one hears the kind's last word first. The
        // driving thread's next pass runs the remote-FIN teardown; no longer listed (#2970).
        // A session already closing is not told or counted twice: this call only shuts it.
        const bool again = s->condemned.load(std::memory_order_relaxed);
        if (pending && !again) on_closing(*s, true);
        close_after_flush(*s, !pending);
        s->live_since = now;
        closed += !again;
    }
    frozen_closed_.fetch_add(closed, std::memory_order_relaxed);
    return sw.next;
}

void slot_server_t::send_one(session_base_t& s, function_ref_t<egress_frame_t*()> frame,
                             std::span<const ::iovec> rec, const graph::delivery_lane_t& lane,
                             const std::atomic<std::uint32_t>& word, std::uint32_t want,
                             session_counters_t* counters) {
    // The fd is read INSIDE the writer role: accept opens the egress only after publishing
    // it, and teardown closes the egress (waiting the role out) before resetting it.
    const auto fd = [&s] { return s.fd.load(std::memory_order_relaxed); };
    // The arm runs inside the session's writer role, so its fd cannot be closed under it.
    const egress_result_t r = egress_.send(
        s.egress, lane, frame,
        [&](function_ref_t<egress_frame_t*()> built) {
            return note_moved(s.tx_moved, write_gather(fd(), rec, built));
        },
        [&](const egress_frame_t& f, std::size_t off) {
            return note_moved(s.tx_moved, write_frame(fd(), f, off));
        },
        [&] { condemn_fd(fd()); }, [&] { arm_write(s); },
        // Asked inside the egress, where the session cannot close and reopen (#2911). A departure
        // moves the epoch before it closes the egress, and an accept stores the generation before
        // it opens one, whose release the role or lane lock held here pairs with.
        [&] { return word.load(std::memory_order_acquire) == want; });
    note_egress(r);
    if (counters != nullptr) {
        std::uint32_t bytes = 0;
        for (const ::iovec& v : rec) bytes += static_cast<std::uint32_t>(v.iov_len);
        const bool took = r.shed == r.displaced + r.abandoned;  // this call's own frame
        counters->tx_frames.fetch_add(took ? 1U : 0U, std::memory_order_relaxed);
        counters->tx_bytes.fetch_add(took ? bytes : 0U, std::memory_order_relaxed);
        counters->tx_drops.fetch_add(r.shed, std::memory_order_relaxed);
    }
    settle(s);
}

void slot_server_t::count_unopened(std::size_t n) noexcept { drops_.count_dropped_tx(n); }

void slot_server_t::broadcast(std::span<const ::iovec> rec, const graph::value_t* value,
                              const graph::delivery_lane_t& lane, std::uint32_t epoch) {
    broadcast(rec, value, lane, epoch, no_counters_t{});
}

void slot_server_t::send_session(session_base_t& s, std::span<const ::iovec> rec,
                                 const graph::value_t* value, const graph::delivery_lane_t& lane,
                                 std::uint32_t tenancy, session_counters_t* counters) {
    ::tr::detail::fire_fault_hook<detail::directed_send_hook_t>();
    egress_once_t once([&] { return frame_of(rec, value); });
    // Shed, counted, unless the session still holds this generation.
    send_one(s, once, rec, lane, s.gen_seq, tenancy, counters);
}

void slot_server_t::flush_peer(session_base_t& s) {
    const auto fd = [&s] { return s.fd.load(std::memory_order_relaxed); };
    const auto write = [&](const egress_frame_t& f, std::size_t off) {
        return note_moved(s.tx_moved, write_frame(fd(), f, off));
    };
    const auto condemn = [&] { condemn_fd(fd()); };
    const egress_result_t r = egress_.flush(s.egress, write, condemn);
    note_egress(r);
    if (session_counters_t* c = counters_of(s))
        c->tx_drops.fetch_add(r.shed, std::memory_order_relaxed);
    disarm_flushed(s, s.egress);
    settle(s);
}

void slot_server_t::settle(session_base_t& s) {
    // Each round runs inside the writer role, where the fd is still the session's own; a
    // round that finds the role taken leaves the rest to its holder, which settles too.
    for (bool shut = false;;) {
        // Against a reader's pause and close_after_flush's mark, both fenced: either they
        // see the egress busy and its holder settles after, or this sees what they set.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const bool paused =
            (s.interest.load(std::memory_order_relaxed) & wait_source_t::kReadsPaused) != 0;
        const bool closing = !shut && s.condemned.load(std::memory_order_relaxed);
        if ((!paused && !closing) || s.egress.busy()) return;
        const bool ran = egress_.with_role(
            s.egress,
            [&](bool idle) {
                if (paused) waiter().pause_reads(s, false);
                // A closing session is shut once nothing waits: its last word is out.
                if (closing && idle) {
                    condemn_fd(s.fd.load(std::memory_order_relaxed));
                    shut = true;
                }
            },
            [&] { arm_write(s); });
        if (!ran) return;
    }
}

void slot_server_t::accept_peer() {
    sockaddr_in remote{};
    socklen_t rlen = sizeof(remote);
    const int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&remote), &rlen);
    if (fd < 0) return;

    session_base_t* slot = nullptr;
    {
        const std::lock_guard lock(peers_m_);
        // A shut link accepts nothing. Read under the lock a shut link's slot walk takes, so a
        // slot taken here is in the table that walk reads, or this finds the link shut. The
        // check after the attach below keeps a shut link's session off the wait.
        //
        if (shut()) {
            ::close(fd);
            return;
        }
        std::size_t idx = 0;
        for (std::size_t i = 0; i < slots_.size(); ++i)
            if (slots_[i]->fd.load(std::memory_order_relaxed) < 0) {
                slot = slots_[i];
                idx = i;
                break;
            }
        if (slot == nullptr) {
            // max_peers_ is the RESOLVED cap, never 0, so there is no "0 means uncapped" arm
            // left to test: a newcomer past it is refused and no admitted peer is evicted.
            // A refused session refuses the peer exactly as the cap does: a clean close and
            // nothing half-built in the table. The fd was never published, so its close never
            // waits.
            // A session the table cannot hold is unmade at once, and refused the same way.
            void* block = nullptr;
            if (slots_.size() < max_peers_ &&
                (block = slots_.source().try_alloc(kind_->bytes, kind_->align)) != nullptr &&
                !slots_.push_back(slot = kind_->make(block, *this))) {
                slots_.source().release(kind_->destroy(slot), kind_->bytes, kind_->align);
                slot = nullptr;
            }
            if (slot == nullptr) {
                ::close(fd);  // a clean refusal, not a hung SYN
                refused_.fetch_add(1, std::memory_order_relaxed);  // and counted (#3207)
                return;
            }
            idx = slots_.size() - 1;
            // Its wait callback and context, the same for every tenancy of the slot: the
            // context every callback casts back, and the server its facade reaches.
            slot->fire = &slot_server_t::on_session;
            slot->ctx = static_cast<posix_endpoint_t*>(this);
            // Link the slot at the HEAD of the broadcast's chain (#2263): this thread is its
            // only writer, and the release makes a walker that loads the slot see it
            // constructed. Its egress is still closed, so it takes nothing yet.
            slot->next.store(first_.load(std::memory_order_relaxed), std::memory_order_relaxed);
            first_.store(slot, std::memory_order_release);
        }
        // Mint this tenancy's HANDLE (#1294), under the lock and from the slot index. The
        // generation is drawn from the process's one counter and never lands on 0 (which is
        // reserved for "no peer"), so a handle equals no other session's
        // (see draw_generation for the wrap).
        const std::uint32_t gen = draw_generation();
        // Relaxed: the egress opens after, and its release publishes the generation to a sender.
        slot->gen_seq.store(gen, std::memory_order_relaxed);
        slot->handle = peer_handle_t{static_cast<std::uint32_t>(idx), gen};
        slot->read_tally = session_read_tally_t{};  // a new tenancy has read nothing (#2774)
        // The routable NAME is this handle spelled out — `p<slot>~<gen>`, legal by
        // construction (ADR-0073 §2). It carries the generation, so a reused slot gets a
        // FRESH name: a route another node still holds for the previous session names
        // nobody, its delivery is refused, and that refusal reaps the stale edge.
    }
    ::tr::detail::fire_fault_hook<detail::slot_taken_hook_t>();
    // Socket options and the slot's protocol buffers, then its handshake stance: a raw
    // stream peer is open the moment it is accepted, a WS peer only past its 101.
    const bool opens_now = on_accept(*slot, fd);
    // A new peer starts alive (#2198): the next liveness check stamps its record.
    slot->tx_moved.store(true, std::memory_order_relaxed);
    slot->rx_moved.store(true, std::memory_order_relaxed);
    // Relaxed: the fd's release below publishes all three, and the check acquires the fd.
    slot->rx_owed.store(mid_frame(*slot), std::memory_order_relaxed);
    // Publish the fd FIRST, then open the session: "open ⇒ fd valid" is the invariant (#891).
    // A sender reads the fd only inside the session's egress role, and the role cannot be
    // claimed until the egress opens — a release a claim's acquire pairs with — so no sender
    // can see the slot half-published, and none waits on the accept to finish.
    // Release: the liveness check's acquire of the fd then sees the flags stored above (#2198).
    slot->interest.store(0, std::memory_order_relaxed);
    slot->live_since = UINT64_MAX;  // the first liveness check stamps it
    // A slot that does not open here owes its opening request first: pending from accept, so
    // the request phase is judged by the same window as a credential, its reads aside.
    slot->pending.store(!opens_now, std::memory_order_relaxed);
    slot->fd.store(fd, std::memory_order_release);
    // On the wait before it opens, so a first frame the socket holds can arm writability. A
    // refused registration refuses the peer, as the cap does. A session stays on the wait only
    // on a link not marked shut: the mark is read after the attach, and on a shut link the
    // session is torn down the same way. The teardown marks the link before its walk, and the
    // module's lock orders the attach and the walk's disarm, so the disarm either finds the
    // session attached and takes it off, or did nothing and this read sees the mark. A session
    // opens only on a link not marked shut, read under peers_m_ (open_session).
    if (!waiter().attach(*slot) || shut_seq()) {
        teardown_slot(*slot);
        return;
    }
    // The seam that makes the order testable: the fd is published, the slot not yet open. A
    // broadcast that lands here must skip the slot rather than write to fd -1 (`tcp_test`,
    // the accept-publish race).
    on_slot_publishing();
    // Arrival seam (#1223), fired LAST and with no transport lock held — the mirror image of
    // teardown_slot's departure seam, in every respect including the `open` condition: only a
    // session that reached `open` can flow frames, so only one gets an identity. A WS slot is
    // NOT open here (it opens at its 101), and announces itself from that site instead.
    if (opens_now) publish_peer_up(*slot, open_session(*slot));
}

bool slot_server_t::open_session(session_base_t& s, std::span<const std::byte> first, bool serve) {
    // The first frame is on the wire before any sender can claim the role, so every send
    // goes after it; and `open` is stored before a byte of it is written, so a peer that has
    // read it finds the session open. A first frame with no block closes the session.
    const ::iovec v{const_cast<std::byte*>(first.data()), first.size()};
    egress_frame_t* const f = first.empty() ? nullptr : frame_of(std::span<const ::iovec>(&v, 1));
    if (f == nullptr && !first.empty()) {  // never put on the wire: shed, and the session closed
        drops_.count_dropped_tx();
        condemn_fd(s.fd.load(std::memory_order_relaxed));
    }
    bool first_open = false;
    {
        // Under the lock teardown_slot clears `open` and asks for the last one under, so of
        // an open and a departure racing, exactly one order is seen by both (#2835). The same
        // holds against a shut-down: its mark comes before its walk, so an open that reads
        // the mark here stays closed, egress and all, whether or not the walk has reached its
        // slot, and only an open whose section came before the mark opens and is then torn
        // down by the walk. A slot left closed announces no arrival: no name for the bus
        // seam, and no first open for the flat one.
        const std::lock_guard lock(peers_m_);
        if (shut_seq()) {
            egress_frame_t::release(f);
            s.handle = peer_handle_t{};  // never announced
            return false;
        }
        // A pending session served later has its egress open already: only `open` is new.
        if (s.egress.closed()) egress_.open(s.egress, f);
        // Pending without `serve`: the egress carries the kind's frames, nothing else.
        s.pending.store(!serve, std::memory_order_relaxed);
        if (serve) {
            s.live_since = UINT64_MAX;  // served: the next liveness check stamps it afresh
            first_open = !any_open_locked();
            s.open.store(true, std::memory_order_release);
        }
    }
    flush_peer(s);  // writes the first frame now; with none held it takes the role and leaves
    return first_open;
}

void slot_server_t::publish_peer_up(const session_base_t& s, bool first_open) {
    // `bus_mode()`, not `peer_named_`: a build with no bus module has no per-session identity
    // to anchor, so the arrival seam folds away entirely there (#375 deliverable 3). A flat
    // server's link comes up with its first open session instead (#2835).
    if (!bus_mode()) {
        if (first_open) notify_up();
        return;
    }
    peer_handle_t handle;
    {
        // The handle is peers_m_-guarded state (enumerate_peers / peer_link read it off this
        // thread), so COPY it out under the lock and notify outside: the notifier re-enters
        // the routing plane, and holding a transport lock across that inverts the documented
        // order (`transport_vertex_t::ctl_m_` → router → `graph_t::map_mutex_`).
        const std::lock_guard lock(peers_m_);
        handle = s.handle;
    }
    char name[kPeerNameChars];
    // Through the arrival HOOK, not `notify_peer_up` directly (#1438): the notifier is the
    // bus facet's, and this tier is no longer a `bus_link_t`. `bus_slot_server_t` overrides
    // the hook to fire it; the flat arm's inherited no-op is unreachable behind the
    // `bus_mode()` guard above.
    if (handle.valid()) announce_peer_up(handle, peer_name(handle, name));
}

void slot_server_t::service_peer(session_base_t& s) {
    const int fd = s.fd.load(std::memory_order_relaxed);
    if (fd < 0) return;
    // The read and the framing are the derived server's: a length-prefix framer feed, or
    // the WS handshake and then frame ingress. Either may tear this slot down in the hook.
    // A session whose egress holds a frame is not read (#3154): the wait already leaves it out
    // (its `pauses_read`), and a frame held by this very turn's flush is caught here. Its
    // requests wait in TCP, whose window closes. The WS server also waits out an egress busy
    // on another thread (egress_peer_t::busy), so the reply each request gets is never shed.
    if (s.egress.wants_write()) return;
    s.rx_moved.store(true, std::memory_order_relaxed);
    const read_end_t end = on_readable(s, fd);
    if (end < read_end_t::DRAINED) teardown_slot(s, end == read_end_t::FAILED);
    // What the peer still owes after the read, for the liveness check (#2198).
    // Release: published after rx_moved, so a check that sees the debt sees the progress.
    s.rx_owed.store(mid_frame(s), std::memory_order_release);
}

void slot_server_t::teardown_slot(session_base_t& s, bool error) {
    // Off the wait first, waiting for nothing: no new callback for this slot starts after. One
    // already in flight may tear the same session down beside this one; the exchanges below
    // make every step run once.
    if (wait_module_t* const w = waiting()) w->disarm(s);
    peer_handle_t departed_handle;
    bool was_open = false;
    bool open_left = false;
    {
        // Stop peer_link/enumerate resolution FIRST, so no new sender targets the dying
        // slot by name. Keep the handle: spelled out, it names the departed session to the
        // eviction seam below.
        const std::lock_guard lock(peers_m_);
        s.condemned.store(false, std::memory_order_relaxed);  // the next tenancy starts listed
        // RETIRE the handle, and with it the name (#1294): the seam's contract is "valid until
        // depart", so nothing this slot delivers after this point may carry the departed
        // session's identity. `gen_seq` survives, so the next accept mints a fresh one.
        departed_handle = s.handle;
        s.handle = peer_handle_t{};
        // Clear `open` and ask whether any session is still open in ONE critical section, so
        // of concurrent teardowns (a shut-down walk and a peer's own departure) exactly one
        // closes the last open session; the departing slot is already closed, so it never
        // counts itself (#889). The lock also orders the table read after every growth.
        was_open = s.open.exchange(false, std::memory_order_acq_rel);
        open_left = any_open_locked();
        // The last one: the link's epoch moves here, under the lock and before the egress
        // closes below: a broadcast belongs to the epoch it was entered in, and sheds in another.
        if (was_open && !open_left) epoch_.move();
    }
    // The stream teardown-under-role invariant, per slot: shut the fd down so a write in
    // flight returns, close the egress (which waits its writer out and releases every
    // waiting frame), and only THEN reset and close the fd — so no sender ever writes to a
    // closed or reused descriptor. A stalled peer's frames die with its session
    // and are never inherited by whoever next claims this slot (#838).
    ::tr::detail::fire_fault_hook<detail::slot_teardown_hook_t>();
    const int fd = s.fd.load(std::memory_order_seq_cst);
    if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
    // Once per open. What the session still held is lost with it, counted, with its cause: a
    // frame a failed write cut, else a socket error on the read (#3154).
    const egress_closed_t lost = egress_.close(s.egress);
    on_closed(lost, error);
    if (fd >= 0) release_fd(s.fd, fd);
    // A shut link's session buffers live until its destructor: a callback of the link may
    // still be using them.
    if (!shut()) on_slot_reset(s);
    // Departure seam (RFC-0009 §D.5): fired LAST, with no transport lock held — the
    // notifier re-enters the routing plane. Only a session that reached `open` can have
    // flowed frames (subscriptions), and only then.
    //
    // Every session's departure is announced: peer-named mode evicts exactly the departed
    // peer's edges under its own name, and a FLAT link releases the router's state for that
    // session alone (#2910). The whole link goes down only in flat mode (#889), where it has
    // ONE routing identity for every peer it carries — the registered child NAME — and
    // reporting it on a mid-life close evicts the SURVIVING peers' edges too, which is why it
    // waits for the last open session to go.
    if (was_open && departed_handle.valid()) {
        char departed[kPeerNameChars];
        announce_peer_down(departed_handle, peer_name(departed_handle, departed), lost.lost);
        if (!bus_mode() && !open_left) notify_down();
    }
}

void slot_server_t::shut_down_slots(bool tear_down) {
    // The listener first: `slots_` grows only in the listener's callback, so the table is then
    // still, except against an accept already past its shut check (see accept_peer). Then ONE
    // walk: each slot torn down for a shut_down, or detached for the destructor.
    stop_waiting();
    for (std::size_t i = 0; session_base_t* const s = slot_at(i); ++i)
        if (tear_down)
            teardown_slot(*s);  // its first act is the slot's disarm
        else if (wait_module_t* const w = waiting())
            w->detach(*s);
    release_listen(listen_fd_);
}

void slot_server_t::shut_down() { shut_down_slots(true); }

void slot_server_t::stop_and_join() {
    posix_endpoint_t::stop_and_join();  // asserts it runs off every callback thread
    shut_down_slots(false);
}

slot_server_t::session_base_t* slot_server_t::slot_at(std::size_t i) {
    // Under the lock the accept grows the table under: a growth never meets this read, and a
    // session, never removed once added, stays valid after it.
    const std::lock_guard lock(peers_m_);
    return i < slots_.size() ? slots_[i] : nullptr;
}

bool slot_server_t::serve(std::size_t stack_size, mem::block_source_t& stack_src) {
    // ONE wait multiplexes the listen socket and every live peer, with no per-peer thread
    // (#362) and no timeout (#2147).
    return start(stack_size, stack_src) && attach(src_, listen_fd_, &slot_server_t::on_listen);
}

void slot_server_t::on_listen(void* ctx, wait_source_t& self, std::uint8_t ready) {
    (void)self;
    (void)ready;
    static_cast<slot_server_t*>(static_cast<posix_endpoint_t*>(ctx))->accept_peer();
}

void slot_server_t::on_session(void* ctx, wait_source_t& self, std::uint8_t ready) {
    auto* const server = static_cast<slot_server_t*>(static_cast<posix_endpoint_t*>(ctx));
    auto& s = static_cast<session_base_t&>(self);
    // Writability resumes a held frame (#2144); then the read, which may tear the slot down.
    if (writable(ready)) server->flush_peer(s);
    if (readable(ready)) server->service_peer(s);
}

}  // namespace tr::net
