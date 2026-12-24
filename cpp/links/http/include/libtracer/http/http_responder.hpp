/**
 * @file
 * @brief An HTTP/1.1 responder for the WebSocket server's raw-HTTP seam (#3194): a node's
 *        pages and GET calls on the WebSocket port, on the node's wait module.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The WebSocket server hands a request that is not an upgrade to the application
 * (`ws_http_seam_t`): its socket, and its request line and headers. @ref tr::net::http_conn_t
 * takes the socket from there and serves it on the same @ref tr::net::wait_module_t, with no
 * thread of its own: it parses each request head, hands it to the application, writes the
 * application's response and, on a kept-alive connection, reads the next request.
 *
 * **Requests carry no body.** A request that declares one (any Transfer-Encoding line, or any
 * Content-Length but a single `0`) is answered 413 with `Connection: close`, and the connection
 * closes once that is out: its body is never read, so no byte of it is ever taken for a request.
 * Data reaches a node over its WebSocket sessions, as graph writes.
 *
 * **Who pays.** A connection is one @ref tr::net::http_conn_t record the application owns,
 * statically or in its own pool (@ref tr::net::http_server_t). Its one buffer, sized at
 * compile time (@ref tr::net::http_conn_storage_t), holds the request head, then the response
 * head, then each pulled piece of the body. The application writes its header lines and its
 * pulled pieces straight into that buffer, through a window the connection lends it
 * (@ref tr::net::http_conn_t::head_window, @ref tr::net::http_handler_t::more_fn_t): the
 * responder draws no memory and the application stages nothing. A whole body is written from
 * the application's own memory, uncopied.
 *
 * **Bounds.** A request head is taken while it leaves room behind it for the application's
 * header lines (`http_server_t`'s `HeaderRoom`) and the rest of the response head, 74 bytes
 * (@ref tr::net::http_conn_t::kResponseRoom); a longer one is answered 431. A
 * malformed one (no target, a line with no header name or with space before its colon, a CR or
 * LF that is not part of a CRLF) is answered 400; each closes the connection. It speaks
 * HTTP/1.1 only: another version is a malformed request line. The WebSocket server's own
 * handshake budget (`ws_server_config_t::max_handshake`) bounds the first head before it reaches
 * the seam: one past it is closed there, unanswered.
 *
 * **Responses.** The application sets its own header lines: a pre-compressed page is sent with
 * its `Content-Encoding: gzip` byte for byte (the responder compresses nothing), and an
 * `ETag`, a `Location` or a `Cache-Control` go out as written. The application answers a
 * conditional request (`If-None-Match`) with 304, or a moved page with 302, itself. A 204 or
 * 304 is sent with no framing header and no body. The method is the application's to judge
 * (a 405 is its own); a HEAD is answered with the same call as its GET, and the responder
 * sends that response's head only, its framing unchanged, without pulling its body.
 *
 * **Keep-alive and deadlines.** A connection is kept open between requests unless either side
 * says `Connection: close` (a request, anywhere in its Connection list), a refusal or a cut
 * response closes it, or the application closes it (@ref tr::net::http_conn_t::close , from
 * one of its callbacks too). It reads no pipelined request before the previous response is out.
 * It reads no clock and runs no timer: the application's own clock reaches it through
 * @ref tr::net::http_server_t::sweep , which closes a connection that waits too long for a
 * request head (the idle deadline before its first byte, the stall deadline once it has
 * begun), whose response the peer stops taking (the stall deadline), or that is closing and
 * whose peer has not ended its side. Without it, an idle kept-alive connection holds its record
 * until the peer closes it, the application closes it, or @ref tr::net::http_server_t takes it for
 * a newcomer. A connection awaiting the application's response is closed by a hang-up from its
 * peer, a half-close included: a client that shuts its sending side after its request loses a
 * response the application defers to its loop.
 *
 * **Closing.** A connection that closes once its response is out (a refusal, either side's
 * `Connection: close`) ends its sending side, then reads off and drops what the peer still
 * sends until the peer's own end, so its close is never a reset that could cost the peer the
 * response. Every response such a connection sends says `Connection: close`, except a
 * Content-Length response cut short, whose head went out before the cut. Any other close ends
 * the sending side and drops what was already received first, the same way, without waiting.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "libtracer/common/frame_ingress.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/http/ws_http.hpp"
#include "libtracer/platform/wait.hpp"

namespace tr::net {

class http_conn_t;
template <std::size_t Bytes, std::size_t Conns, std::size_t HeaderRoom>
class http_server_t;

/** @brief Why a connection closed, as the handler's `closed` callback hears it (#3235). */
enum class http_close_t : std::uint8_t {
    IDLE,    /**< @brief @ref http_server_t::sweep : no request head before its idle deadline. */
    STALL,   /**< @brief @ref http_server_t::sweep : the peer took no byte of a response
                  before its stall deadline. */
    EVICTED, /**< @brief Idle, and taken by @ref http_server_t for a newcomer. */
    BUSY,    /**< @brief The wait module refused the socket. */
    PEER,    /**< @brief The peer ended or broke the connection, or a write to it failed. */
    APP,     /**< @brief The application closed it (@ref http_conn_t::close). */
    RESPONSE_CLOSE, /**< @brief Closed once its response was out (a refusal, or either side's
                         `Connection: close`), at the peer's end of the connection or at
                         @ref http_server_t::sweep 's idle deadline. */
};

/** @brief One request head, as the head callback sees it: views into the connection's
 *         buffer, valid for that call only. */
struct http_request_t {
    std::string_view method; /**< @brief The method, as sent (`GET`, `HEAD`, ...). */
    std::string_view target; /**< @brief The request target, as sent (`/index.html?x=1`). */
    std::string_view head;   /**< @brief The request line and headers, through the blank line. */
    /** @brief The value of header @p name (given in lower case), trimmed: empty for a header
     *         sent with no value, `std::nullopt` for one not sent. */
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept {
        return ws::header_value(head, name);
    }
};

/**
 * @brief The application's side of an HTTP connection: three callbacks and their context, the
 *        wait module its connections are served on, and the room each request leaves for its
 *        response's header lines; shared by every connection it serves.
 *
 * Every callback runs on the wait module's driving thread, in-call, and must not block. A
 * callback may close the connection it was called for (@ref http_conn_t::close): the close
 * runs once the callback returns.
 */
struct http_handler_t {
    /**
     * @brief A request arrived: answer it here (@ref http_conn_t::respond ), or later from
     *        the application's own loop on the driving thread, or drop it with
     *        @ref http_conn_t::close . The connection reads nothing more until it has answered.
     */
    using head_fn_t = void (*)(void* ctx, http_conn_t& c, const http_request_t& req);
    /**
     * @brief Write the next piece of a pulled response body (@ref http_conn_t::respond_pulled )
     *        into @p window , a span of the connection's own buffer, and answer how many bytes
     *        were written (more than the window holds count as the window). 0: a chunked body
     *        has ended, and a Content-Length body is cut, so the connection closes.
     */
    using more_fn_t = std::size_t (*)(void* ctx, http_conn_t& c, std::span<std::byte> window);
    /** @brief The connection closed, for reason @p why : its record is free once this
     *         returns, and every view the application lent it (a whole response body) is
     *         released. @ref http_conn_t::fd still names the socket, which closes after this
     *         call, so an application that wants the error behind a @ref http_close_t::PEER
     *         reads `SO_ERROR` on it here. */
    using closed_fn_t = void (*)(void* ctx, http_conn_t& c, http_close_t why);
    head_fn_t head = nullptr;     /**< @brief Required. */
    more_fn_t more = nullptr;     /**< @brief Needed only for a pulled response body. */
    closed_fn_t closed = nullptr; /**< @brief Optional. */
    void* ctx = nullptr;          /**< @brief Passed back to each callback. */
    /** @brief The module the connections are served on; required. @ref http_server_t sets it. */
    wait_module_t* wait = nullptr;
    /** @brief The bytes of header lines every awaited request leaves room for in
     *         @ref http_conn_t::head_window : a request head that would leave less is answered
     *         431. @ref http_server_t sets it from its `HeaderRoom`. */
    std::uint16_t header_room = 0;
};

/**
 * @brief One HTTP connection the responder serves: the application's record, with a buffer of
 *        its own (see the file comment).
 *
 * Built over the buffer @ref http_conn_storage_t holds; idle until @ref adopt hands it a
 * socket, and idle again once the connection closes. Used on the wait module's driving thread
 * only, and from the WebSocket server's seam call, which runs there too when the server shares
 * the module (`ws_server_config_t::wait`).
 */
class http_conn_t {
   public:
    /** @brief @ref respond_pulled 's length for a chunked body. */
    static constexpr std::size_t kChunked = SIZE_MAX;
    /** @brief The status line every response head starts with, `HTTP/1.1 NNN ` and its CRLF. */
    static constexpr std::size_t kStatusLine = 15;
    /** @brief The longest lines the responder adds behind the application's: its framing header,
     *         `Connection: close` and the blank line. */
    static constexpr std::size_t kFramingRoom = 59;
    /** @brief What a request head leaves free in the buffer: the shortest response head. */
    static constexpr std::size_t kResponseRoom = kStatusLine + kFramingRoom;
    /** @brief Where in the buffer a pulled piece goes: behind the room of its chunk-size line. */
    static constexpr std::size_t kChunkLine = 8;

    /** @brief A closed connection over @p buf : its request heads, response heads and pulled
     *         pieces. 128 to 65535 bytes. */
    explicit http_conn_t(std::span<std::byte> buf) noexcept
        : buf_(buf.data()), cap_(static_cast<std::uint16_t>(buf.size())) {}
    /** @brief Closes an open connection, without its @ref http_handler_t::closed_fn_t , off the
     *         driving thread's callbacks (a detach waits for one in flight). */
    ~http_conn_t();
    http_conn_t(const http_conn_t&) = delete;
    http_conn_t& operator=(const http_conn_t&) = delete;

    /**
     * @brief Serve socket @p fd , whose first @p request head was read already (the raw-HTTP
     *        seam's call): it is answered now, if it is whole, then the socket goes on the
     *        handler's wait module.
     *
     * The socket is the connection's from here on (@ref fd), and it closes it. The record must
     * be closed (`!open()`); @p handler must outlive the connection. A handler with no `wait`,
     * or whose `header_room` plus @ref kResponseRoom leaves no room for a request head in the
     * buffer, has @p fd answered 503 and closed, and the record stays closed. Bytes the client
     * sent behind the first head, inside the seam's read, are dropped: a client that pipelines
     * its second request that early waits for the idle deadline.
     */
    void adopt(const http_handler_t& handler, int fd, std::span<const std::byte> request) noexcept;

    /**
     * @brief Where the application writes the header lines of the response it is about to
     *        make (each ending in CRLF; no framing header): a span of the connection's buffer,
     *        behind the request head, empty when no response is awaited.
     *
     * On an awaited request it holds at least the handler's `header_room` bytes, since a head
     * that would leave less is refused 431 before the application sees it. Valid until the
     * response is made or the connection closes. In the head callback the request's views stay
     * valid beside it, so a line can be derived from them. An application that writes more
     * than the guaranteed room checks `size()` first; one whose @ref respond is refused still
     * owes an answer or a @ref close , since a connection awaiting its response is never
     * closed by @ref sweep .
     */
    [[nodiscard]] std::span<char> head_window() noexcept {
        const bool awaited = phase_ == phase_t::AWAIT && (flags_ & kResponded) == 0;
        return {reinterpret_cast<char*>(buf_) + fill_ + kStatusLine,
                awaited ? cap_ - kResponseRoom - fill_ : 0};
    }
    /**
     * @brief Answer the current request with @p status (100 to 999), the first
     *        @p header_bytes of @ref head_window , and the whole @p body , sent with its
     *        Content-Length (none for a 204 or 304, which carry no body).
     *
     * Allowed once per request, from its head callback on, on the driving thread. The body is
     * not copied: it must stay valid until the next head callback on this connection or its
     * close. Made from the head callback, it is written once the callback returns; made later,
     * from the application's own loop, it is written at once, and a response that closes the
     * connection runs the `closed` callback before this returns.
     * @retval false No request awaits a response here, the status is out of range, or
     *               @p header_bytes is past the window; nothing was sent.
     */
    bool respond(std::uint16_t status, std::size_t header_bytes,
                 std::span<const std::byte> body = {}) noexcept {
        return start(status, header_bytes, body, body.size());
    }
    /**
     * @brief @ref respond with a body pulled through @ref http_handler_t::more_fn_t while the
     *        socket takes it: @p length bytes under a Content-Length, or chunked when
     *        @p length is @ref kChunked .
     */
    bool respond_pulled(std::uint16_t status, std::size_t header_bytes,
                        std::size_t length) noexcept {
        return start(status, header_bytes, {}, length);
    }
    /**
     * @brief Close the connection; the handler's `closed` callback runs.
     *
     * From the application's own loop it closes now. From one of this connection's callbacks it
     * closes once that callback returns: a request dropped from the head callback is never
     * answered, and a pulled body stopped from @ref http_handler_t::more_fn_t ends where it is.
     * Either way the reason heard is @ref http_close_t::APP.
     */
    void close() noexcept { close(http_close_t::APP); }
    /**
     * @brief The application's clock reached @p now : close the connection if it has waited,
     *        idle, for the first byte of a request head since before @p idle_deadline , or if
     *        it is in flight (a head begun, or a response its peer took no byte of) since
     *        before @p stall_deadline , and answer when it is due next.
     *
     * The rule of the WebSocket server's liveness check (@ref sweep_t::frozen). The first call
     * that sees the connection reading a head, or writing a response, stamps it with its
     * @p now ; a write that moves a byte between two calls stamps it again. A head is judged
     * from its stamp whatever bytes of it come; a connection awaiting the application's
     * response, or closed, is not judged. On the driving thread; from one of this connection's
     * callbacks the close waits for it to return. @ref http_server_t::sweep calls it on each.
     *
     * @param now            The application's clock, now, in whatever unit it picks.
     * @param idle_deadline  The oldest stamp an idle connection keeps (at most @p now).
     * @param stall_deadline The oldest stamp a begun head or a stalled response keeps (at most
     *                       @p now).
     * @return The earliest @p now at which a call has work here; 0 when none.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t idle_deadline,
                        std::uint64_t stall_deadline) noexcept;

    /** @brief True from @ref adopt until the connection closes. */
    [[nodiscard]] bool open() const noexcept { return phase_ != phase_t::CLOSED; }
    /** @brief True on a kept-alive connection waiting for its next request, of which no
     *         byte has come, or on one closing once its response is out: closing it loses
     *         nothing (RFC 9112 §9.8). */
    [[nodiscard]] bool idle() const noexcept {
        return (phase_ == phase_t::HEAD && fill_ == 0) || phase_ == phase_t::DRAIN;
    }
    /** @brief The connection's socket, from @ref adopt through its `closed` callback; -1 on a
     *         record that never served one. */
    [[nodiscard]] int fd() const noexcept { return src_.fd.load(std::memory_order_relaxed); }
    /** @brief Answer @p fd 503 and close it: a connection no record can take. */
    static void refuse_busy(int fd) noexcept;

    /** @brief The application's, for its own per-connection state; the responder never
     *         touches it. */
    void* user = nullptr;

   private:
    template <std::size_t, std::size_t, std::size_t>
    friend class http_server_t;

    /** @brief Close for @p why ; from one of this connection's callbacks, once it returns,
     *         heard as @ref http_close_t::APP. */
    void close(http_close_t why) noexcept;

    /** @brief Where the connection is in its request. */
    enum class phase_t : std::uint8_t {
        CLOSED, /**< @brief No socket. */
        HEAD,   /**< @brief Reading a request head. */
        AWAIT,  /**< @brief Waiting for the response (reads paused). */
        WRITE,  /**< @brief Writing the response (reads paused). */
        DRAIN,  /**< @brief Closing: sent all, reading off the peer's rest until its end. */
    };
    /** @brief `flags_` : a response was made for the current request. */
    static constexpr std::uint8_t kResponded = 1;
    /** @brief `flags_` : close once the response is out. */
    static constexpr std::uint8_t kClose = 2;
    /** @brief `flags_` : a chunk of the response was written (later ones lead with CRLF). */
    static constexpr std::uint8_t kChunkSent = 4;
    /** @brief `flags_` : the request is a HEAD: the response's head is sent, its body is not
     *         (and never pulled). */
    static constexpr std::uint8_t kNoBody = 8;
    /** @brief `flags_` : the response is a 204 or 304: no framing header and no body. */
    static constexpr std::uint8_t kBodiless = 16;
    /** @brief `flags_` : one of this connection's callbacks is running. */
    static constexpr std::uint8_t kInCall = 32;
    /** @brief `flags_` : a callback closed the connection; it closes once the callback returns. */
    static constexpr std::uint8_t kDrop = 64;
    /** @brief `flags_` : the response moved a byte since the last @ref sweep . */
    static constexpr std::uint8_t kMoved = 128;
    /** @brief `since_` : no @ref sweep has seen the connection in its current phase. */
    static constexpr std::uint64_t kUnseen = UINT64_MAX;

    /** @brief The wait module's callback for @p ctx , a connection. */
    static void fire(void* ctx, wait_source_t& self, std::uint8_t ready) noexcept;
    /** @brief Record the response; write it unless one of the callbacks is running. */
    bool start(std::uint16_t status, std::size_t header_bytes, std::span<const std::byte> body,
               std::size_t length) noexcept;
    /** @brief The longest request head the buffer takes: what leaves the response its room. */
    [[nodiscard]] std::size_t head_max() const noexcept {
        return cap_ - kResponseRoom - h_->header_room;
    }
    /** @brief Read more of the request head into the buffer, never past its blank line. */
    read_end_t read_head(int fd) noexcept;
    /** @brief The head is in the buffer through @p end (npos: not yet): parse it, or refuse
     *         431 when the buffer has no more room for it. */
    void take_head(std::size_t end) noexcept;
    /** @brief Parse the request head of @p size bytes, refuse it or hand it to the
     *         application, and write the response if it made one. */
    void parse_head(std::size_t size) noexcept;
    /** @brief Answer @p status with no body and close. */
    void fail(std::uint16_t status) noexcept;
    /** @brief Complete the response head at the front of the buffer and start writing. */
    void begin_write() noexcept;
    /** @brief Write what is pending until done or the socket is full. */
    void flush() noexcept;
    /** @brief Pull the next piece of the body; false when the response is complete. */
    bool refill() noexcept;
    /** @brief The response is out: close, or read the next request. */
    void finish() noexcept;

    wait_source_t src_{};               /**< @brief The socket's registration. */
    std::byte* buf_;                    /**< @brief The connection's one buffer, of `cap_` bytes. */
    const http_handler_t* h_ = nullptr; /**< @brief The application's callbacks and module. */
    std::span<const std::byte> body_{}; /**< @brief The body bytes left to write. */
    std::size_t out_left_ = 0;          /**< @brief Body bytes still to pull, or kChunked. */
    std::uint64_t since_ = kUnseen;     /**< @brief The @ref sweep stamp of the current phase. */
    std::uint16_t cap_;                 /**< @brief The buffer's size. */
    /** @brief The request head's bytes in the buffer; while writing, the next byte of the
     *         response head or chunk-size line to send. */
    std::uint16_t fill_ = 0;
    /** @brief The end of the status line and header lines; while writing, of the response head
     *         or chunk-size line. */
    std::uint16_t head_end_ = 0;
    phase_t phase_ = phase_t::CLOSED; /**< @brief Where the connection is. */
    std::uint8_t flags_ = 0;          /**< @brief `kResponded` and its siblings. */
};

namespace detail {
/** @brief The buffer of an @ref http_conn_storage_t , a base so it is built before the
 *         connection that views it. */
template <std::size_t Bytes>
struct http_buffer_t {
    std::array<std::byte, Bytes> bytes{}; /**< @brief The storage. */
};
}  // namespace detail

/**
 * @brief An @ref http_conn_t with its buffer: @p Bytes , which holds the longest request head
 *        (@p Bytes less @ref http_conn_t::kResponseRoom) and the response head behind it.
 */
template <std::size_t Bytes>
class http_conn_storage_t : private detail::http_buffer_t<Bytes>, public http_conn_t {
    static_assert(Bytes >= 128 && Bytes <= 0xFFFF, "an HTTP connection buffer is 128..65535 B");

   public:
    /** @brief A closed connection over its own buffer. */
    http_conn_storage_t() noexcept : http_conn_t(detail::http_buffer_t<Bytes>::bytes) {}
};

/**
 * @brief @p Conns connections of @p Bytes each, and the raw-HTTP seam that hands them out:
 *        the application's HTTP server, in its own memory.
 *
 * Every request leaves @p HeaderRoom bytes of its connection's buffer for its response's header
 * lines (@ref http_conn_t::head_window): the application states its longest header block once,
 * and a request head longer than @p Bytes less @p HeaderRoom and
 * @ref http_conn_t::kResponseRoom is answered 431.
 *
 * A request the WebSocket server passes on takes a closed connection. With none closed it
 * takes the idle one (kept alive with no byte of a next request, or closing once its response
 * is out) idle longest as of the last @ref sweep , by the stamp it keeps, which it closes first in
 * order, its sending side ended so the peer reads an end of stream and no reset (no request of it
 * is lost, and a browser reopens it on its next request), so a browser that holds its connections
 * open does not starve the next client. A busy connection is never taken: one with a response in
 * flight, awaited, or a request head begun. With none idle the newcomer is answered 503 and closed.
 * So a flood of connections that send heads slowly holds records only until the stall deadline, and
 * meanwhile meets 503s; it never takes the record of a client being served. A response is done, and
 * its connection idle, once the socket has taken its last byte: bytes the stack still holds
 * for a client that stopped reading keep nothing busy, since neither socket layer reports them
 * portably (lwIP answers no unsent-bytes query).
 *
 * **Sizing.** Give @p Conns at least the parallel connections a client opens (a browser opens
 * about six to one host); with fewer, its idle connections are taken for each other's
 * requests and closed between them.
 */
template <std::size_t Bytes, std::size_t Conns, std::size_t HeaderRoom>
class http_server_t {
    static_assert(Bytes >= http_conn_t::kResponseRoom + HeaderRoom + 64,
                  "the buffer leaves a request head at least 64 B beside its response's room");

   public:
    /** @brief Serve through @p handler 's callbacks on @p wait , which must outlive the
     *         server; the server keeps its own copy of @p handler , with `wait` and
     *         `header_room` set. */
    http_server_t(wait_module_t& wait, const http_handler_t& handler) noexcept : handler_(handler) {
        handler_.wait = &wait;
        handler_.header_room = HeaderRoom;
    }
    /** @brief The seam to set as `ws_server_config_t::http`. */
    [[nodiscard]] ws_http_seam_t seam() noexcept { return {.fn = &serve, .ctx = this}; }
    /** @brief The connections, for the application's per-connection setup (`user`). */
    [[nodiscard]] std::span<http_conn_storage_t<Bytes>, Conns> conns() noexcept { return conns_; }
    /**
     * @brief The application's clock reached @p now : @ref http_conn_t::sweep on every
     *        connection, on the driving thread (between two `wait_module_t::run_once` passes).
     * @return The earliest @p now at which a call has work; 0 when none.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t idle_deadline,
                        std::uint64_t stall_deadline) noexcept {
        sweep_t pass{.now = now};
        for (http_conn_t& c : conns_) pass.due(c.sweep(now, idle_deadline, stall_deadline));
        return pass.next;
    }

   private:
    /** @brief The seam: hand @p fd and its @p request to a connection. */
    static void serve(void* ctx, int fd, std::span<const std::byte> request) noexcept {
        auto& self = *static_cast<http_server_t*>(ctx);
        http_conn_t* idle = nullptr;
        for (http_conn_t& c : self.conns_) {
            if (!c.open()) return c.adopt(self.handler_, fd, request);
            // The idle one idle longest: the oldest stamp sweep keeps (an unstamped one has
            // been idle since sweep last looked, so it goes last).
            if (c.idle() && (idle == nullptr || c.since_ < idle->since_)) idle = &c;
        }
        if (idle == nullptr) return http_conn_t::refuse_busy(fd);
        idle->close(http_close_t::EVICTED);
        idle->adopt(self.handler_, fd, request);
    }

    http_handler_t handler_; /**< @brief The application's, with the module and the room. */
    std::array<http_conn_storage_t<Bytes>, Conns> conns_{}; /**< @brief The connections. */
};

}  // namespace tr::net
