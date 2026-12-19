/**
 * @file
 * @brief @ref tr::net::http_conn_t : the HTTP/1.1 responder on the raw-HTTP seam (#3194).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Reads never go past the current request: a head is peeked and taken through its blank
 * line only, and a request that declares a body is refused and closed unread. So the buffer
 * holds nothing of the next request while a response is written, and that response's head is
 * formatted into it.
 */
#include "libtracer/http_responder.hpp"

#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <initializer_list>

#include "socket_send.hpp"

namespace tr::net {

namespace {

constexpr std::size_t npos = std::string_view::npos;

/** @brief @p bytes as text. */
std::string_view as_text(std::span<const std::byte> bytes) noexcept {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

/** @brief @p text as bytes. */
std::span<const std::byte> as_bytes(std::string_view text) noexcept {
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

/** @brief Send @p text whole on @p fd , or report it did not go. */
bool send_text(int fd, std::string_view text) noexcept {
    iovec iov{const_cast<char*>(text.data()), text.size()};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    return detail::socket_send(fd, msg) == static_cast<ssize_t>(text.size());
}

/** @brief The last chunk of a chunked body, after the CRLF that ends the chunk before it. */
constexpr std::string_view kLastChunk = "\r\n0\r\n\r\n";

}  // namespace

http_conn_t::~http_conn_t() {
    if (phase_ == phase_t::CLOSED) return;
    wait_->detach(src_);
    ::close(src_.fd.exchange(-1));
}

void http_conn_t::refuse_busy(int fd) noexcept {
    (void)send_text(fd, "HTTP/1.1 503 \r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    ::close(fd);
}

void http_conn_t::adopt(wait_module_t& wait, const http_handler_t& handler, int fd,
                        std::span<const std::byte> request) noexcept {
    wait_ = &wait;
    h_ = &handler;
    src_.fire = &fire;
    src_.ctx = this;
    src_.fd.store(fd);
    src_.interest.store(0);
    phase_ = phase_t::HEAD;
    flags_ = 0;
    // Answered before the attach, so nothing else runs this record meanwhile; any interest
    // it sets is kept, and the attach registers it.
    fill_ = static_cast<std::uint16_t>(std::min(request.size(), buf_.size()));
    std::memcpy(buf_.data(), request.data(), fill_);
    if (request.size() > buf_.size()) {
        fail(431);
    } else {
        take_head(as_text(buf_.first(fill_)).find("\r\n\r\n"));
    }
    if (phase_ != phase_t::CLOSED && !wait.attach(src_)) close();
}

void http_conn_t::close() noexcept {
    if (phase_ == phase_t::CLOSED) return;
    wait_->detach(src_);
    ::close(src_.fd.exchange(-1));
    phase_ = phase_t::CLOSED;
    if (h_->closed != nullptr) h_->closed(h_->ctx, *this);
}

void http_conn_t::fire(void* ctx, wait_source_t& /*self*/, std::uint8_t /*ready*/) noexcept {
    auto& c = *static_cast<http_conn_t*>(ctx);
    // Reads are paused while a response is awaited or written: a write readiness, or a
    // hang-up, is all that comes then. A hang-up mid-write fails the write, which closes.
    if (c.phase_ == phase_t::WRITE) return c.flush();
    if (c.phase_ == phase_t::AWAIT) return c.close();
    if (c.read_head(c.src_.fd.load(std::memory_order_relaxed)) < read_end_t::DRAINED) c.close();
}

bool http_conn_t::start(std::uint16_t status, std::string_view headers,
                        std::span<const std::byte> body, std::size_t length) noexcept {
    const bool awaited = phase_ == phase_t::AWAIT;
    if ((phase_ != phase_t::ASKED && !awaited) || (flags_ & kResponded) != 0) return false;
    status_ = status;
    out_ = {as_bytes(headers), body};
    out_left_ = length == kChunked ? kChunked : length - body.size();
    flags_ |= kResponded;
    if (awaited) begin_write();
    return true;
}

read_end_t http_conn_t::read_head(int fd) noexcept {
    // Looked at first, then taken through the blank line only: whatever follows stays on the
    // socket until this request is answered.
    const ssize_t n = ::recv(fd, buf_.data() + fill_, buf_.size() - fill_, MSG_PEEK | MSG_DONTWAIT);
    if (n <= 0) return read_end_of(n);
    const std::size_t end =
        as_text(buf_.first(fill_ + static_cast<std::size_t>(n))).find("\r\n\r\n");
    const std::size_t take = end == npos ? static_cast<std::size_t>(n) : end + 4 - fill_;
    if (::recv(fd, buf_.data() + fill_, take, MSG_DONTWAIT) != static_cast<ssize_t>(take))
        return read_end_t::FAILED;
    fill_ = static_cast<std::uint16_t>(fill_ + take);
    take_head(end);
    return read_end_t::DRAINED;
}

void http_conn_t::take_head(std::size_t end) noexcept {
    if (end != npos) return parse_head(end + 4);
    if (fill_ == buf_.size()) fail(431);
}

void http_conn_t::parse_head(std::size_t size) noexcept {
    const std::string_view head = as_text(buf_.first(size));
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
        // early is always safe). Lower case is the ASCII letter with bit 5 set.
        flags_ |= ws::equals_lower(name, "connection") &&
                          !std::ranges::search(value, std::string_view{"close"}, {},
                                               [](char c) { return static_cast<char>(c | 0x20); })
                               .empty()
                      ? kClose
                      : 0;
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
    fill_ = 0;
    // Reads pause until the response is out, so a request pipelined behind this one waits
    // on the socket. Asked in ASKED, a response made in the callback is only recorded: it
    // is written once the callback returns, and a close it causes never runs inside it.
    wait_->pause_reads(src_, true);
    phase_ = phase_t::ASKED;
    h_->head(h_->ctx, *this, req);
    phase_ = phase_t::AWAIT;
    if ((flags_ & kResponded) != 0) begin_write();
}

void http_conn_t::fail(std::uint16_t status) noexcept {
    status_ = status;
    out_ = {};
    out_left_ = 0;
    flags_ |= kResponded | kClose;
    wait_->pause_reads(src_, true);
    phase_ = phase_t::AWAIT;
    begin_write();
}

void http_conn_t::begin_write() noexcept {
    const std::string_view app = as_text(out_[0]);
    const bool app_close = ws::equals_lower(ws::header_value(app, "connection"), "close");
    const bool chunked = out_left_ == kChunked;
    std::array<char, 40> framing{{"Content-Length: "}};
    const std::to_chars_result len = std::to_chars(
        framing.data() + 16, framing.data() + framing.size() - 2, out_[1].size() + out_left_);
    std::memcpy(len.ptr, "\r\n", 2);
    // A 204 or 304 carries no body, so no framing header (RFC 9110 §8.6, §15.4.5); a HEAD's
    // response keeps the framing its GET's would have. Neither sends a body the application
    // passed, nor pulls one: with nothing left owed, `refill` never asks.
    const bool bodiless = status_ == 204 || status_ == 304;
    if (bodiless || (flags_ & kNoBody) != 0) {
        out_[1] = {};
        out_left_ = 0;
    }
    std::array<char, 8> code{};
    const char* code_end = std::to_chars(code.data(), code.data() + code.size(), status_).ptr;
    char* const at = reinterpret_cast<char*>(buf_.data());
    std::size_t used = 0;
    for (const std::string_view part :
         {std::string_view{"HTTP/1.1 "}, std::string_view{code.data(), code_end},
          std::string_view{" \r\n"}, app,
          bodiless  ? std::string_view{}
          : chunked ? std::string_view{"Transfer-Encoding: chunked\r\n"}
                    : std::string_view{framing.data(), len.ptr + 2},
          (flags_ & kClose) != 0 && !app_close ? std::string_view{"Connection: close\r\n"}
                                               : std::string_view{},
          std::string_view{"\r\n"}}) {
        if (used + part.size() > buf_.size()) return close();  // the headers outgrow the buffer
        std::memcpy(at + used, part.data(), part.size());
        used += part.size();
    }
    flags_ |= app_close ? kClose : 0;
    out_[0] = buf_.first(used);
    phase_ = phase_t::WRITE;
    flush();
}

void http_conn_t::flush() noexcept {
    const int fd = src_.fd.load(std::memory_order_relaxed);
    while (!out_[0].empty() || !out_[1].empty() || refill()) {
        std::array<iovec, 2> iov{};
        msghdr msg{};
        msg.msg_iov = iov.data();
        for (const std::span<const std::byte> o : out_) {
            if (!o.empty()) iov[msg.msg_iovlen++] = {const_cast<std::byte*>(o.data()), o.size()};
        }
        const ssize_t n = detail::socket_send(fd, msg);
        if (n < 0) {
            // Full: the rest goes on the socket's writability. Anything else: it is gone.
            if (read_end_of(n) != read_end_t::DRAINED) return close();
            return wait_->want_write(src_, true);
        }
        for (std::size_t left = static_cast<std::size_t>(n);
             std::span<const std::byte> & o : out_) {
            const std::size_t k = std::min(left, o.size());
            o = o.subspan(k);
            left -= k;
        }
    }
    finish();
}

bool http_conn_t::refill() noexcept {
    if (out_left_ == 0) return false;
    const std::span<const std::byte> piece =
        h_->more != nullptr ? h_->more(h_->ctx, *this) : std::span<const std::byte>{};
    if (out_left_ != kChunked) {
        // A Content-Length body takes what it still owes; a piece that never comes cuts it,
        // and a cut response closes the connection.
        out_[1] = piece.first(std::min(piece.size(), out_left_));
        out_left_ = piece.empty() ? 0 : out_left_ - out_[1].size();
        flags_ |= piece.empty() ? kClose : 0;
        return !piece.empty();
    }
    // Each chunk after the first leads with the CRLF that ends the one before it.
    const std::size_t skip = (flags_ & kChunkSent) != 0 ? 0 : 2;
    flags_ |= kChunkSent;
    out_left_ = piece.empty() ? 0 : kChunked;
    char* const line = reinterpret_cast<char*>(buf_.data());
    std::memcpy(line, "\r\n", 2);
    char* const end = std::to_chars(line + 2, line + 2 + 16, piece.size(), 16).ptr;
    std::memcpy(end, "\r\n", 2);
    out_[0] = piece.empty() ? as_bytes(kLastChunk.substr(skip))
                            : buf_.subspan(skip, static_cast<std::size_t>(end + 2 - line) - skip);
    out_[1] = piece;
    return true;
}

void http_conn_t::finish() noexcept {
    if ((flags_ & kClose) != 0) return close();
    wait_->want_write(src_, false);
    phase_ = phase_t::HEAD;
    fill_ = 0;
    flags_ = 0;
    wait_->pause_reads(src_, false);
}

}  // namespace tr::net
