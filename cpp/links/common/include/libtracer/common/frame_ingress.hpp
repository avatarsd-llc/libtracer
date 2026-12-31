/**
 * @file
 * @brief Frame ingress (ADR-0087 §1): each frame into a segment of its exact length, drawn from
 *        the receiving link's own source; small frames from one read, large bodies received
 *        straight into their segment.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * One module for every stream link. A link supplies only its framing, as two calls on a
 * `Framing` object it passes in:
 *
 * - `ingress_header_t header(std::span<const std::byte> have)`: judge the header bytes read so
 *   far (a body it announces is under 4 GiB: the link's receive cap holds it there). `MORE` names
 * how many header bytes it needs in all; `CLOSE` refuses the stream (an announced length above
 * `max_frame`, a protocol breach) BEFORE anything is drawn; `BODY` says how many bytes the header
 * took and how long the body is.
 * - `bool body(view::rx_block_t& blk, std::size_t len)`: one whole body. `blk` holds it at
 *   its exact length, or is empty when the source refused the draw (`len != 0`), which the
 *   link sheds and counts. The link takes the bytes out of `blk` (`blk.take(len)`) to hand
 *   them up. False closes the link.
 *
 * What the module owns is the state between reads: the header bytes read so far (at most
 * `MaxHeader`, the framing's largest header) and the body's segment while it fills. Nothing
 * else is kept. Between frames a read offers the header slot alone, so a body is never
 * copied: a lone frame costs two reads (its header, then its body and the next header
 * together). A body in progress is read straight into its segment, with the header slot taking
 * what follows in the same `recvmsg`, so frames that arrive back to back cost one read each;
 * past that header, at most `MaxHeader - 2` bytes of the next body are copied.
 *
 * Native-window hold (ADR-0081 §2) is kept: ingress says "not yet" by not reading, so unread
 * bytes wait in the kernel's window.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "libtracer/core/config.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/platform/socket.hpp"

namespace tr::net {

/** @brief What a link's framing made of the header bytes @ref frame_ingress_t has read. */
struct ingress_header_t {
    /** @brief The verdict. */
    enum class kind_t : std::uint8_t {
        MORE,  /**< @brief Not whole yet: the header needs @ref size bytes in all. */
        BODY,  /**< @brief Whole: it took @ref size bytes and a body of @ref body bytes follows. */
        CLOSE, /**< @brief The header broke the link's rules: close, drawing nothing. */
        SKIP,  /**< @brief As `BODY`, but the body is read past and nothing is drawn for it:
                           `body` is told of it with no segment. */
    };
    kind_t kind = kind_t::MORE; /**< @brief The verdict. */
    std::size_t size = 0;       /**< @brief Header bytes (needed on `MORE`, taken on `BODY`). */
    std::size_t body = 0;       /**< @brief The body's length, on `BODY`. */
};

/**
 * @brief How one `frame_ingress_t::read` ended, ordered so that `>= DRAINED` is a stream
 *        still open.
 */
enum class read_end_t : std::int8_t {
    FAILED = -2, /**< @brief A read failed: the socket errored. The stream must close. */
    CLOSED = -1, /**< @brief The peer closed the stream, or the framing refused it. */
    DRAINED = 0, /**< @brief The socket had nothing more: the last read came up short. */
    MORE = 1,    /**< @brief The last read filled everything it offered: more may wait. */
};

/**
 * @brief How a stream read that took no byte ends, read from @p n and `errno`: the one
 *        classification every stream read on a nonblocking socket shares.
 *
 * @param n A `recv` / `recvmsg` return value that is not positive.
 * @return @ref read_end_t::CLOSED for 0 (the peer closed the stream), @ref
 *         read_end_t::DRAINED for a read that would block or was interrupted (the bytes come
 *         on the next readiness), else @ref read_end_t::FAILED.
 */
[[nodiscard]] inline read_end_t read_end_of(::ssize_t n) noexcept {
    if (n == 0) return read_end_t::CLOSED;
    const int e = errno;
    return e == EAGAIN || e == EWOULDBLOCK || e == EINTR ? read_end_t::DRAINED : read_end_t::FAILED;
}

/**
 * @brief The frame-ingress state of one stream (see the file comment): the header being read,
 *        then the exact-length segment its body is received into.
 *
 * Used by the stream's one receive context only.
 *
 * @tparam MaxHeader The framing's largest header, in bytes.
 */
template <std::size_t MaxHeader>
class frame_ingress_t {
   public:
    /**
     * @brief Read what @p fd has, straight into where each byte belongs, and hand up every
     *        frame it completes.
     *
     * Reads again only while a read filled everything it offered and completed no frame, so
     * one busy peer cannot hold the caller past its next frame.
     *
     * @param fd      The stream's socket.
     * @param rx      The receiving link's own source, which every body is drawn from.
     * @param framing The link's framing (see the file comment).
     * @param flags   The `recvmsg` flags: `MSG_DONTWAIT` (the default), for a link driven by
     *                the wait module's readiness. A read that would block ends
     *                @ref read_end_t::DRAINED with the partial frame kept.
     * @return How it ended (@ref read_end_t): the cause itself, never read back from `errno`
     *         after the framing's handlers ran.
     */
    template <class Framing>
    [[nodiscard]] read_end_t read(int fd, mem::mem_backend_t& rx, Framing& framing,
                                  int flags = MSG_DONTWAIT) {
        bool full = true;
        for (bool more = true; more;) {
            // A body in progress takes its remaining bytes (or, refused by the source, this
            // scratch as throwaway space) and the header slot whatever follows. Between
            // frames the header slot is read alone.
            std::array<std::byte, kScratchBytes> scratch;
            const bool between = !in_body_;
            const std::size_t room = body_len_ - body_have_;
            const ::iovec hdr{hdr_.data() + hdr_have_, MaxHeader - hdr_have_};
            // A refused body is read past through the scratch, and the header slot is offered
            // only once that read can reach the body's end: before it, what follows the
            // scratch is still the body.
            const ::iovec into = blk_.seg ? ::iovec{blk_.frame(body_len_).data() + body_have_, room}
                                          : ::iovec{scratch.data(), std::min(room, scratch.size())};
            const ::iovec next{hdr.iov_base, std::size_t{into.iov_len == room} * hdr.iov_len};
            std::array<::iovec, 2> iov =
                between ? std::array{hdr, ::iovec{}} : std::array{into, next};
            // Only the entries that hold room are offered: lwIP's recvmsg refuses an empty
            // one (EINVAL), and between frames, or for a refused body, one is empty.
            ::msghdr msg{};
            msg.msg_iov = iov.data() + std::size_t{iov[0].iov_len == 0};
            msg.msg_iovlen = std::size_t{iov[0].iov_len != 0} + std::size_t{iov[1].iov_len != 0};
            const ::ssize_t n = ::recvmsg(fd, &msg, flags);
            if (n <= 0) return read_end_of(n);

            const auto got = static_cast<std::size_t>(n);
            const std::size_t first = std::min(got, iov[0].iov_len);
            const std::size_t second = got - first;
            body_have_ += static_cast<std::uint32_t>(between ? 0 : first);
            hdr_have_ += static_cast<std::uint8_t>(between ? first : second);
            const int done = advance(rx, framing);
            if (done < 0) return read_end_t::CLOSED;
            full = got == iov[0].iov_len + iov[1].iov_len;
            more = full && done == 0;
        }
        return full ? read_end_t::MORE : read_end_t::DRAINED;
    }

    /**
     * @brief Frame bytes that were already read elsewhere (the bytes a handshake read past
     *        its own end, a wake-up read's scratch), exactly as if they had arrived on the
     *        socket: each frame whole in them is copied into its exact segment, a partial
     *        header kept, a partial body's segment drawn now and its bytes copied in.
     *
     * @return How many bodies it handed up, or -1 when the framing closed the stream.
     */
    template <class Framing>
    [[nodiscard]] int feed(std::span<const std::byte> in, mem::mem_backend_t& rx,
                           Framing& framing) {
        int done = 0;
        while (!in.empty()) {
            std::size_t take = 0;
            if (in_body_) {
                take = std::min<std::size_t>(body_len_ - body_have_, in.size());
                if (blk_.seg)
                    std::memcpy(blk_.frame(body_len_).data() + body_have_, in.data(), take);
                body_have_ += static_cast<std::uint32_t>(take);
            } else {
                take = std::min<std::size_t>(MaxHeader - hdr_have_, in.size());
                std::memcpy(hdr_.data() + hdr_have_, in.data(), take);
                hdr_have_ += static_cast<std::uint8_t>(take);
            }
            in = in.subspan(take);
            const int d = advance(rx, framing);
            if (d < 0) return -1;
            done += d;
        }
        return done;
    }

    /** @brief A header or a body is part-read: the stream owes the rest of it (#2198). */
    [[nodiscard]] bool mid_frame() const noexcept { return hdr_have_ != 0 || in_body_; }

    /** @brief Forget the stream: drop a half-read header and release a half-filled body. */
    void reset() noexcept {
        blk_ = {};
        hdr_have_ = 0;
        body_len_ = 0;
        body_have_ = 0;
        in_body_ = false;
    }

   private:
    /**
     * @brief Hand up a body that is whole, then judge the header store: start each body it
     *        announces, moving the bytes read past its header into it.
     *
     * @return How many bodies it handed up, or -1 when the framing closed the stream.
     */
    template <class Framing>
    [[nodiscard]] int advance(mem::mem_backend_t& rx, Framing& framing) {
        int done = 0;
        while (true) {
            if (in_body_) {
                if (body_have_ < body_len_) return done;
                in_body_ = false;
                ++done;
                const bool keep = framing.body(blk_, body_len_);
                blk_ = {};
                if (!keep) return -1;
                continue;
            }
            const ingress_header_t h =
                framing.header(std::span<const std::byte>(hdr_.data(), hdr_have_));
            const bool skip = kWsSeal && h.kind == ingress_header_t::kind_t::SKIP;
            if (h.kind != ingress_header_t::kind_t::BODY && !skip)
                return h.kind == ingress_header_t::kind_t::MORE ? done : -1;
            // Drawn at the exact length, from the receiving link's own source; a refusal
            // leaves `blk_` empty and the body is read past and shed. The framing's cap keeps
            // a body under 4 GiB, so its length fits the 32-bit count.
            in_body_ = true;
            body_len_ = static_cast<std::uint32_t>(h.body);
            if (h.body != 0 && !skip) blk_ = view::alloc_rx(rx, h.body);
            const std::size_t rest = hdr_have_ - h.size;
            body_have_ = static_cast<std::uint32_t>(std::min(rest, h.body));
            if (blk_.seg && body_have_ != 0)
                std::memcpy(blk_.frame(body_len_).data(), hdr_.data() + h.size, body_have_);
            hdr_have_ = static_cast<std::uint8_t>(rest - body_have_);
            if (hdr_have_ != 0)
                std::memmove(hdr_.data(), hdr_.data() + h.size + body_have_, hdr_have_);
        }
    }

    static_assert(MaxHeader < 256, "the header count is one byte");

    /** @brief The stack scratch: throwaway space for a refused body, so one is shed in a
     *         bounded number of reads. */
    static constexpr std::size_t kScratchBytes = 256;

    std::array<std::byte, MaxHeader> hdr_; /**< @brief Header bytes read and not yet judged. */
    std::uint8_t hdr_have_ = 0;            /**< @brief How many of `hdr_` are filled. */
    bool in_body_ = false;                 /**< @brief A body is being received. */
    view::rx_block_t blk_;                 /**< @brief The current body's segment. */
    std::uint32_t body_len_ = 0;           /**< @brief The current body's length. */
    std::uint32_t body_have_ = 0;          /**< @brief Body bytes received so far. */
};

}  // namespace tr::net
