/**
 * @file
 * @brief @ref tr::net::http_conn_t : the HTTP/1.1 responder on the raw-HTTP seam (#3194).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Reads never go past the current request: a head is peeked and taken through its blank
 * line only, and a request that declares a body is refused and closed unread. So the buffer
 * holds nothing of the next request while a response is written: the application writes its
 * header lines behind the request head, its status line before them, and the head is moved to
 * the front of the buffer and completed there; each pulled piece is then written into the
 * buffer behind the room of its chunk-size line.
 */
#include "libtracer/http_responder.hpp"

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <initializer_list>
#include <span>

#include "socket_send.hpp"

namespace tr::net {

namespace {

constexpr std::size_t npos = std::string_view::npos;

/** @brief @p bytes as text. */
std::string_view as_text(std::span<const std::byte> bytes) noexcept {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

/** @brief Send @p text whole on @p fd , or report it did not go. */
bool send_text(int fd, std::string_view text) noexcept {
    iovec iov{const_cast<char*>(text.data()), text.size()};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    return detail::socket_send(fd, msg) == static_cast<ssize_t>(text.size());
}

/** @brief Reads a closing connection takes per pass, or before its close: a peer that keeps
 *         sending holds the driving thread no longer, and sweep's idle deadline bounds the
 *         rest. */
constexpr int kDrainReads = 4;

/** @brief Close @p fd in order: its sending side ends, and what the peer sent and nothing
 *         read is dropped first into @p sink , up to @ref kDrainReads reads, since a close with
 *         bytes unread is a reset, which can cost the peer the response before it. Bytes that
 *         come later are not waited for. */
void end_socket(int fd, std::span<std::byte> sink) noexcept {
    ::shutdown(fd, SHUT_WR);
    for (int reads = 0;
         reads < kDrainReads && ::recv(fd, sink.data(), sink.size(), MSG_DONTWAIT) > 0; ++reads) {
    }
    ::close(fd);
}

}  // namespace

http_conn_t::~http_conn_t() {
    if (phase_ == phase_t::CLOSED) return;
    h_->wait->detach(src_);
    end_socket(src_.fd.exchange(-1), {buf_, cap_});
}

void http_conn_t::refuse_busy(int fd) noexcept {
    (void)send_text(fd, "HTTP/1.1 503 \r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    std::array<std::byte, 64> sink;  // no record holds this socket, so no buffer of its own
    end_socket(fd, sink);
}

void http_conn_t::adopt(const http_handler_t& handler, int fd,
                        std::span<const std::byte> request) noexcept {
    // A handler with no module, or whose header room leaves no request head in this buffer,
    // serves nothing: the socket is answered as a connection no record can take.
    if (handler.wait == nullptr || cap_ <= kResponseRoom + handler.header_room)
        return refuse_busy(fd);
    h_ = &handler;
    // No Nagle on an HTTP connection: a response goes out as its head and then each pulled
    // piece, and the last write of one must not wait on the peer's ACK of the one before it.
    detail::set_nodelay(fd);
    src_.fire = &fire;
    src_.ctx = this;
    src_.fd.store(fd);
    src_.interest.store(0);
    phase_ = phase_t::HEAD;
    flags_ = 0;
    since_ = kUnseen;
    // Answered before the attach, so nothing else runs this record meanwhile; any interest
    // it sets is kept, and the attach registers it. Bytes past the room a head may take are
    // never needed: a head that ends inside it is served, and one that does not is refused.
    fill_ = static_cast<std::uint16_t>(std::min(request.size(), head_max()));
    std::memcpy(buf_, request.data(), fill_);
    take_head(as_text({buf_, fill_}).find("\r\n\r\n"));
    if (phase_ != phase_t::CLOSED && !h_->wait->attach(src_)) close(http_close_t::BUSY);
}

void http_conn_t::close(http_close_t why) noexcept {
    // Closed already, or asked from one of this connection's callbacks: the caller of that
    // callback closes once it returns (an adopt clears the flags of a closed record).
    // Nothing more is pulled or sent for the response either way.
    if (phase_ == phase_t::CLOSED || (flags_ & kInCall) != 0) {
        flags_ |= kDrop | kClose;
        out_left_ = 0;
        return;
    }
    h_->wait->detach(src_);
    phase_ = phase_t::CLOSED;
    if (h_->closed != nullptr) h_->closed(h_->ctx, *this, why);
    end_socket(src_.fd.exchange(-1), {buf_, cap_});
}

std::uint64_t http_conn_t::sweep(std::uint64_t now, std::uint64_t idle_deadline,
                                 std::uint64_t stall_deadline) noexcept {
    // A head, or the end of a closing connection, is owed by the peer, and a response it is
    // writing is taken by the peer; a response awaited is the application's, and a closed
    // record owes nothing.
    // In flight, judged by the stall deadline: a response being written, or a head begun.
    const bool writing = phase_ == phase_t::WRITE || (phase_ == phase_t::HEAD && fill_ != 0);
    if (phase_ == phase_t::AWAIT || phase_ == phase_t::CLOSED) return 0;
    sweep_t pass{.now = now, .deadline = writing ? stall_deadline : idle_deadline};
    since_ = std::min(since_, now);
    // Only a write marks progress, so a head is stuck at every call whatever bytes of it come:
    // only its first stamp counts.
    const bool stuck = (flags_ & kMoved) == 0;
    flags_ &= static_cast<std::uint8_t>(~kMoved);
    if (pass.frozen(true, stuck, since_))
        close(phase_ == phase_t::DRAIN ? http_close_t::RESPONSE_CLOSE
              : writing                ? http_close_t::STALL
                                       : http_close_t::IDLE);
    return pass.next;
}

void http_conn_t::fire(void* ctx, wait_source_t& /*self*/, std::uint8_t /*ready*/) noexcept {
    auto& c = *static_cast<http_conn_t*>(ctx);
    // Reads are paused while a response is awaited or written: a write readiness, or a
    // hang-up, is all that comes then. A hang-up mid-write fails the write, which closes.
    // A closing connection reads off and drops what its peer still sends, and closes at its
    // end: a close with bytes unread would be a reset, which can cost the peer the response.
    const int fd = c.src_.fd.load(std::memory_order_relaxed);
    if (c.phase_ == phase_t::WRITE) return c.flush();
    if (c.phase_ == phase_t::AWAIT) return c.close(http_close_t::PEER);
    ssize_t n = 0;
    for (int reads = 0; c.phase_ == phase_t::DRAIN && reads < kDrainReads &&
                        (n = ::recv(fd, c.buf_, c.cap_, MSG_DONTWAIT)) > 0;
         ++reads) {
    }
    // A drain cut at its reads is taken up on the next pass, the socket still readable.
    const bool draining = c.phase_ == phase_t::DRAIN;
    if (draining && n > 0) return;
    if ((draining ? read_end_of(n) : c.read_head(fd)) < read_end_t::DRAINED)
        c.close(draining ? http_close_t::RESPONSE_CLOSE : http_close_t::PEER);
}

bool http_conn_t::start(std::uint16_t status, std::size_t header_bytes,
                        std::span<const std::byte> body, std::size_t length) noexcept {
    if (header_bytes > head_window().size() || phase_ != phase_t::AWAIT ||
        (flags_ & kResponded) != 0 || static_cast<unsigned>(status - 100) > 899U)
        return false;
    // The status line goes just before the application's lines, behind the request head.
    char* const line = reinterpret_cast<char*>(buf_) + fill_;
    std::memcpy(line, "HTTP/1.1 ", 9);
    (void)std::to_chars(line + 9, line + 12, status);
    std::memcpy(line + 12, " \r\n", 3);
    head_end_ = static_cast<std::uint16_t>(fill_ + kStatusLine + header_bytes);
    body_ = body;
    out_left_ = length == kChunked ? kChunked : length - body.size();
    flags_ |= kResponded | (status == 204 || status == 304 ? kBodiless : 0);
    if ((flags_ & kInCall) == 0) begin_write();
    return true;
}

read_end_t http_conn_t::read_head(int fd) noexcept {
    // Looked at first, then taken through the blank line only: whatever follows stays on the
    // socket until this request is answered.
    const ssize_t n = ::recv(fd, buf_ + fill_, head_max() - fill_, MSG_PEEK | MSG_DONTWAIT);
    if (n <= 0) return read_end_of(n);
    // A head's first bytes start its stall clock: the idle phase's stamp is not its own.
    if (fill_ == 0) since_ = kUnseen;
    const std::size_t end = as_text({buf_, fill_ + static_cast<std::size_t>(n)}).find("\r\n\r\n");
    const std::size_t take = end == npos ? static_cast<std::size_t>(n) : end + 4 - fill_;
    if (::recv(fd, buf_ + fill_, take, MSG_DONTWAIT) != static_cast<ssize_t>(take))
        return read_end_t::FAILED;
    fill_ = static_cast<std::uint16_t>(fill_ + take);
    take_head(end);
    return read_end_t::DRAINED;
}

void http_conn_t::take_head(std::size_t end) noexcept {
    if (end != npos) return parse_head(end + 4);
    if (fill_ == head_max()) fail(431);
}

void http_conn_t::parse_head(std::size_t size) noexcept {
    const std::string_view head = as_text({buf_, size});
    const std::string_view line = head.substr(0, head.find("\r\n"));
    // HTTP/1.1 only. The target runs from after the method's space to the version's: a line
    // with no version, or nothing between, leaves it empty. With the version there is a
    // space past the first character, so `sp` is found.
    const std::size_t target_end = line.ends_with(" HTTP/1.1") ? line.size() - 9 : 0;
    const std::size_t sp = line.find(' ', 1);
    const http_request_t req{
        .method = line.substr(0, sp),
        .target = line.substr(0, target_end).substr(std::min(sp + 1, target_end)),
        .head = head};
    // Every header line is read, not the first of a name: a body is declared by any
    // Transfer-Encoding line (2), or by any Content-Length line (1) that is not a lone 0 (1
    // more, or a second line). A line with no name, or space before its colon, is malformed.
    std::size_t lines = 0;
    std::size_t body = 0;
    bool bad = req.target.empty();
    // A HEAD is answered as its GET would be, with the body left out (RFC 9110 §9.3.2).
    flags_ = req.method == "HEAD" ? kNoBody : 0;
    for (std::string_view rest = head.substr(line.size() + 2, size - line.size() - 4);
         !rest.empty(); ++lines) {
        const std::size_t eol = std::min(rest.find("\r\n"), rest.size());
        const std::string_view text = rest.substr(0, eol);
        rest.remove_prefix(std::min(eol + 2, rest.size()));
        const std::size_t colon = text.find(':');
        const std::string_view name = text.substr(0, colon);
        const std::string_view value = ws::trim_ows(text.substr(colon + 1));
        const bool cl = ws::equals_lower(name, "content-length");
        body += 2 * static_cast<std::size_t>(ws::equals_lower(name, "transfer-encoding")) +
                static_cast<std::size_t>(cl) + static_cast<std::size_t>(cl && value != "0");
        // `close` anywhere in a Connection list closes once the response is out (closing
        // early is always safe).
        flags_ |=
            ws::equals_lower(name, "connection") && ws::has_token(value, "close") ? kClose : 0;
        // No colon (npos) and no name (0) are the two values `colon - 1` wraps past the line.
        bad = bad || colon - 1 >= text.size() || name.find_first_of(" \t") != npos;
    }
    // Lines end in CRLF only: a CR or an LF of its own is malformed.
    bad = bad || static_cast<std::size_t>(std::ranges::count(head, '\r') +
                                          std::ranges::count(head, '\n')) != 2 * (lines + 2);
    // A declared body is refused unread, and the connection closes behind the refusal, so
    // none of it is ever taken for a request. The method is the application's to judge.
    const std::uint16_t refuse = bad ? 400 : body > 1 ? 413 : 0;
    if (refuse != 0) return fail(refuse);
    // The head window starts behind this head; bytes the seam passed past it are dropped.
    fill_ = static_cast<std::uint16_t>(size);
    // Reads pause until the response is out, so a request pipelined behind this one waits
    // on the socket. Inside the callback a response is only recorded, and a close only
    // marked: each runs once it returns.
    h_->wait->pause_reads(src_, true);
    phase_ = phase_t::AWAIT;
    flags_ |= kInCall;
    h_->head(h_->ctx, *this, req);
    flags_ &= static_cast<std::uint8_t>(~kInCall);
    if ((flags_ & kDrop) != 0) return close(http_close_t::APP);
    if ((flags_ & kResponded) != 0) begin_write();
}

void http_conn_t::fail(std::uint16_t status) noexcept {
    // The request is spent: its head is overwritten from the front of the buffer.
    h_->wait->pause_reads(src_, true);
    phase_ = phase_t::AWAIT;
    fill_ = 0;
    flags_ = kClose;
    (void)start(status, 0, {}, 0);
}

void http_conn_t::begin_write() noexcept {
    // The status line and the application's lines move to the front; the request is spent. The
    // window left room behind them for the longest lines added here.
    char* const at = reinterpret_cast<char*>(buf_);
    std::size_t used = head_end_ - fill_;
    std::memmove(at, at + fill_, used);
    const bool app_close = ws::has_token(
        ws::header_value({at + kStatusLine, used - kStatusLine}, "connection").value_or(""),
        "close");
    const bool chunked = out_left_ == kChunked;
    std::array<char, 40> framing{{"Content-Length: "}};
    const std::to_chars_result len = std::to_chars(
        framing.data() + 16, framing.data() + framing.size() - 2, body_.size() + out_left_);
    std::memcpy(len.ptr, "\r\n", 2);
    // A 204 or 304 carries no body, so no framing header (RFC 9110 §8.6, §15.4.5); a HEAD's
    // response keeps the framing its GET's would have. Neither sends a body the application
    // passed, nor pulls one: with nothing left owed, `refill` never asks.
    const bool bodiless = (flags_ & kBodiless) != 0;
    if ((flags_ & (kBodiless | kNoBody)) != 0) {
        body_ = {};
        out_left_ = 0;
    }
    // A line left out is "", never a default view: memcpy takes no null source, even for 0.
    for (const std::string_view part :
         {bodiless  ? std::string_view{""}
          : chunked ? std::string_view{"Transfer-Encoding: chunked\r\n"}
                    : std::string_view{framing.data(), len.ptr + 2},
          (flags_ & kClose) != 0 && !app_close ? std::string_view{"Connection: close\r\n"}
                                               : std::string_view{""},
          std::string_view{"\r\n"}}) {
        std::memcpy(at + used, part.data(), part.size());
        used += part.size();
    }
    flags_ |= app_close ? kClose : 0;
    fill_ = 0;
    head_end_ = static_cast<std::uint16_t>(used);
    phase_ = phase_t::WRITE;
    since_ = kUnseen;
    flush();
}

void http_conn_t::flush() noexcept {
    const int fd = src_.fd.load(std::memory_order_relaxed);
    while (fill_ < head_end_ || !body_.empty() || refill()) {
        std::array<iovec, 2> iov{{{buf_ + fill_, static_cast<std::size_t>(head_end_ - fill_)},
                                  {const_cast<std::byte*>(body_.data()), body_.size()}}};
        // Only the entries that hold bytes, as socket_send takes them (#3235). The loop's test
        // leaves at least one.
        const bool lines = iov[0].iov_len != 0;
        msghdr msg{};
        msg.msg_iov = iov.data() + (lines ? 0 : 1);
        msg.msg_iovlen = static_cast<std::size_t>(lines) + static_cast<std::size_t>(!body_.empty());
        // Body still to pull: these bytes may wait for the next piece. The write that ends the
        // response goes out unheld.
        msg.msg_flags = out_left_ != 0 ? detail::kSendMore : 0;
        const ssize_t n = detail::socket_send(fd, msg);
        if (n < 0) {
            // Full: the rest goes on the socket's writability. Anything else: it is gone.
            if (read_end_of(n) != read_end_t::DRAINED) return close(http_close_t::PEER);
            return h_->wait->want_write(src_, true);
        }
        flags_ |= kMoved;
        const std::size_t head = std::min(static_cast<std::size_t>(n), iov[0].iov_len);
        fill_ = static_cast<std::uint16_t>(fill_ + head);
        body_ = body_.subspan(static_cast<std::size_t>(n) - head);
    }
    finish();
}

bool http_conn_t::refill() noexcept {
    if (out_left_ == 0) return false;
    const std::span<std::byte> window{buf_ + kChunkLine, cap_ - kChunkLine};
    flags_ |= kInCall;
    const std::size_t wrote = h_->more != nullptr ? h_->more(h_->ctx, *this, window) : 0;
    flags_ &= static_cast<std::uint8_t>(~kInCall);
    const std::size_t got = std::min(wrote, window.size());
    // A close from the callback left nothing owed: the body stops where it is, chunked or not.
    if (out_left_ != kChunked) {
        // A Content-Length body takes what it still owes; a piece that never comes cuts it,
        // and a cut response closes the connection.
        body_ = window.first(std::min(got, out_left_));
        out_left_ = body_.empty() ? 0 : out_left_ - body_.size();
        flags_ |= body_.empty() ? kClose : 0;
        return !body_.empty();
    }
    // Each chunk after the first leads with the CRLF that ends the one before it; the last,
    // of size 0, ends in the empty trailer's CRLF too. The window's size has 4 hex digits.
    char* const line = reinterpret_cast<char*>(buf_);
    std::memcpy(line, "\r\n", 2);
    char* const end = std::to_chars(line + 2, line + 6, got, 16).ptr;
    const std::string_view tail = got == 0 ? "\r\n\r\n" : "\r\n";
    std::memcpy(end, tail.data(), tail.size());
    fill_ = (flags_ & kChunkSent) != 0 ? 0 : 2;
    head_end_ = static_cast<std::uint16_t>(end + tail.size() - line);
    flags_ |= kChunkSent;
    out_left_ = got == 0 ? 0 : kChunked;
    body_ = window.first(got);
    return true;
}

void http_conn_t::finish() noexcept {
    // A closing response ends the sending side only: the socket stays open, reading, until
    // the peer's own end, or until sweep's idle deadline, so the close resets nothing.
    // A close the application made from a callback of this response, or a check deferred
    // there, is its own: heard as APP, as everywhere else.
    if ((flags_ & kDrop) != 0) return close(http_close_t::APP);
    const bool closing = (flags_ & kClose) != 0;
    if (closing) ::shutdown(src_.fd.load(std::memory_order_relaxed), SHUT_WR);
    h_->wait->want_write(src_, false);
    phase_ = closing ? phase_t::DRAIN : phase_t::HEAD;
    fill_ = 0;
    flags_ = 0;
    since_ = kUnseen;
    h_->wait->pause_reads(src_, false);
}

}  // namespace tr::net
