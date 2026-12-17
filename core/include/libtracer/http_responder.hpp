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
 * head and each chunk-size line in turn. The responder draws no memory and copies no body: a
 * response body is written from the application's own memory.
 *
 * **Bounds.** A request head longer than the buffer is answered 431; a malformed one (no target,
 * a line with no header name or with space before its colon, a CR or LF that is not part of a
 * CRLF) 400; each closes the connection. It speaks HTTP/1.1 only:
 * another version is a malformed request line. The WebSocket server's own handshake budget
 * (`ws_server_config_t::max_handshake`) bounds the first head before it reaches the seam: one
 * past it is closed there, unanswered.
 *
 * **Responses.** The application sets its own header lines: a pre-compressed page is sent with
 * its `Content-Encoding: gzip` byte for byte (the responder compresses nothing), and an
 * `ETag`, a `Location` or a `Cache-Control` go out as given. The application answers a
 * conditional request (`If-None-Match`) with 304, or a moved page with 302, itself. A 204 or
 * 304 is sent with no framing header and no body. The method is the application's to judge
 * (a 405 is its own); a HEAD is answered with the same call as its GET, and the responder
 * sends that response's head only, its framing unchanged, without pulling its body.
 *
 * **Keep-alive.** A connection is kept open between requests unless either side says
 * `Connection: close` (a request, anywhere in its Connection list), or a refusal or a cut response
 * closes it. It reads no pipelined request before the previous response is out. It reads no clock
 * and keeps no deadline: an idle kept-alive connection holds its record until the peer closes it,
 * the application closes it, or @ref tr::net::http_server_t takes it for a newcomer.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "libtracer/frame_ingress.hpp"
#include "libtracer/transport_ws.hpp"
#include "libtracer/wait.hpp"
#include "libtracer/ws.hpp"

namespace tr::net {

class http_conn_t;

/** @brief One request head, as the head callback sees it: views into the connection's
 *         buffer, valid for that call only. */
struct http_request_t {
    std::string_view method; /**< @brief The method, as sent (`GET`, `HEAD`, ...). */
    std::string_view target; /**< @brief The request target, as sent (`/index.html?x=1`). */
    std::string_view head;   /**< @brief The request line and headers, through the blank line. */
    /** @brief The value of header @p name (given in lower case), trimmed; empty when absent. */
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept {
        return ws::header_value(head, name);
    }
};

/**
 * @brief The application's side of an HTTP connection: three callbacks and their context,
 *        shared by every connection it serves.
 *
 * Every callback runs on the wait module's driving thread, in-call, and must not block. None
 * may call @ref http_conn_t::close on the connection it was called for: a callback that wants
 * the connection closed responds with a `Connection: close` header.
 */
struct http_handler_t {
    /**
     * @brief A request arrived: answer it here (@ref http_conn_t::respond ), or later from
     *        the application's own loop on the driving thread. The connection reads nothing
     *        more until it has answered.
     */
    using head_fn = void (*)(void* ctx, http_conn_t& c, const http_request_t& req);
    /**
     * @brief The next piece of a pulled response body (@ref http_conn_t::respond_pulled ),
     *        valid until the next call or @ref closed_fn . Empty: a chunked body has ended,
     *        and a Content-Length body is cut, so the connection closes.
     */
    using more_fn = std::span<const std::byte> (*)(void* ctx, http_conn_t& c);
    /** @brief The connection closed: its record is free, and every view the application lent
     *         it (a response's headers and body) is released. */
    using closed_fn = void (*)(void* ctx, http_conn_t& c);
    head_fn head = nullptr;     /**< @brief Required. */
    more_fn more = nullptr;     /**< @brief Needed only for a pulled response body. */
    closed_fn closed = nullptr; /**< @brief Optional. */
    void* ctx = nullptr;        /**< @brief Passed back to each callback. */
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

    /** @brief A closed connection over @p buf : its request heads and response heads. At least
     *         64 bytes. */
    explicit http_conn_t(std::span<std::byte> buf) noexcept : buf_(buf) {}
    /** @brief Closes an open connection, without its @ref http_handler_t::closed_fn , off the
     *         driving thread's callbacks (a detach waits for one in flight). */
    ~http_conn_t();
    http_conn_t(const http_conn_t&) = delete;
    http_conn_t& operator=(const http_conn_t&) = delete;

    /**
     * @brief Serve socket @p fd , whose first @p request head was read already (the raw-HTTP
     *        seam's call): it is answered now, if it is whole, then the socket goes on @p wait .
     *
     * The socket is the connection's from here on, and it closes it. The record must be
     * closed (`!open()`); @p handler and @p wait must outlive the connection.
     */
    void adopt(wait_module_t& wait, const http_handler_t& handler, int fd,
               std::span<const std::byte> request) noexcept;

    /**
     * @brief Answer the current request with @p status , the application's header lines
     *        @p headers (each ending in CRLF; no framing header), and the whole @p body ,
     *        sent with its Content-Length (none for a 204 or 304, which carry no body).
     *
     * Allowed once per request, from its head callback on, on the driving thread. Neither
     * view is copied: both must stay valid until the next head callback on this connection
     * or its close. Made from the head callback, it is written once the callback returns;
     * made later, from the application's own loop, it is written at once, and a response that
     * closes the connection runs the `closed` callback before this returns. The response head
     * is formatted into the connection's buffer: one that does not fit closes the connection,
     * and @p headers must not view that buffer (the request's own bytes are gone by then).
     * @retval false No request awaits a response here; nothing was sent.
     */
    bool respond(std::uint16_t status, std::string_view headers,
                 std::span<const std::byte> body = {}) noexcept {
        return start(status, headers, body, body.size());
    }
    /**
     * @brief @ref respond with a body pulled from @ref http_handler_t::more_fn while the
     *        socket takes it: @p length bytes under a Content-Length, or chunked when
     *        @p length is @ref kChunked .
     */
    bool respond_pulled(std::uint16_t status, std::string_view headers,
                        std::size_t length) noexcept {
        return start(status, headers, {}, length);
    }
    /** @brief Close the connection now; the handler's `closed` callback runs. Not from one of
     *         this connection's own callbacks. */
    void close() noexcept;

    /** @brief True from @ref adopt until the connection closes. */
    [[nodiscard]] bool open() const noexcept { return phase_ != phase_t::CLOSED; }
    /** @brief True on a kept-alive connection waiting for its next request, of which no
     *         byte has come: closing it loses nothing (RFC 9112 §9.8). */
    [[nodiscard]] bool idle() const noexcept { return phase_ == phase_t::HEAD && fill_ == 0; }
    /** @brief Answer @p fd 503 and close it: a connection no record can take. */
    static void refuse_busy(int fd) noexcept;

    /** @brief The application's, for its own per-connection state; the responder never
     *         touches it. */
    void* user = nullptr;

   private:
    /** @brief Where the connection is in its request. */
    enum class phase_t : std::uint8_t {
        CLOSED, /**< @brief No socket. */
        HEAD,   /**< @brief Reading a request head. */
        ASKED,  /**< @brief In the head callback: a response is recorded, not yet written. */
        AWAIT,  /**< @brief Waiting for the response (reads paused). */
        WRITE,  /**< @brief Writing the response (reads paused). */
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

    /** @brief The wait module's callback for @p ctx , a connection. */
    static void fire(void* ctx, wait_source_t& self, std::uint8_t ready) noexcept;
    /** @brief Record the response; write it unless the head callback is still running. */
    bool start(std::uint16_t status, std::string_view headers, std::span<const std::byte> body,
               std::size_t length) noexcept;
    /** @brief Read more of the request head into the buffer, never past its blank line. */
    read_end_t read_head(int fd) noexcept;
    /** @brief The head is in the buffer through @p end (npos: not yet): parse it, or refuse
     *         431 when the buffer is full without it. */
    void take_head(std::size_t end) noexcept;
    /** @brief Parse the request head of @p size bytes, refuse it or hand it to the
     *         application, and write the response if it made one. */
    void parse_head(std::size_t size) noexcept;
    /** @brief Answer @p status with no body and close. */
    void fail(std::uint16_t status) noexcept;
    /** @brief Format the response head into the buffer and start writing. */
    void begin_write() noexcept;
    /** @brief Write what is pending until done or the socket is full. */
    void flush() noexcept;
    /** @brief Queue the next piece of a pulled body; false when the response is complete. */
    bool refill() noexcept;
    /** @brief The response is out: close, or read the next request. */
    void finish() noexcept;

    wait_source_t src_{};               /**< @brief The socket's registration. */
    std::span<std::byte> buf_;          /**< @brief The connection's one buffer. */
    wait_module_t* wait_ = nullptr;     /**< @brief The module it is served on. */
    const http_handler_t* h_ = nullptr; /**< @brief The application's callbacks. */
    /** @brief What is left to write: the response head or a chunk-size line, then a body
     *         piece. Before the write starts, the application's headers, then its body. */
    std::array<std::span<const std::byte>, 2> out_{};
    std::size_t out_left_ = 0;        /**< @brief Response body bytes still to pull, or kChunked. */
    std::uint16_t fill_ = 0;          /**< @brief Request head bytes in the buffer. */
    std::uint16_t status_ = 0;        /**< @brief The response's status. */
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
 * @brief An @ref http_conn_t with its buffer: @p Bytes , the longest request head it takes and
 *        the room for its response head.
 */
template <std::size_t Bytes>
class http_conn_storage_t : private detail::http_buffer_t<Bytes>, public http_conn_t {
    static_assert(Bytes >= 64 && Bytes <= 0xFFFF, "an HTTP connection buffer is 64..65535 B");

   public:
    /** @brief A closed connection over its own buffer. */
    http_conn_storage_t() noexcept : http_conn_t(detail::http_buffer_t<Bytes>::bytes) {}
};

/**
 * @brief @p Conns connections of @p Bytes each, and the raw-HTTP seam that hands them out:
 *        the application's HTTP server, in its own memory.
 *
 * A request the WebSocket server passes on takes a closed connection. With none closed it
 * takes an idle kept-alive one, which it closes first (no request of it is lost, and a
 * browser reopens it on its next request), so a browser that holds its connections open does
 * not starve the next client. With none idle it is answered 503 and closed.
 */
template <std::size_t Bytes, std::size_t Conns>
class http_server_t {
   public:
    /** @brief Serve through @p handler on @p wait ; both must outlive the server. */
    http_server_t(wait_module_t& wait, const http_handler_t& handler) noexcept
        : wait_(wait), handler_(handler) {}
    /** @brief The seam to set as `ws_server_config_t::http`. */
    [[nodiscard]] ws_http_seam_t seam() noexcept { return {.fn = &serve, .ctx = this}; }
    /** @brief The connections, for the application's per-connection setup (`user`). */
    [[nodiscard]] std::span<http_conn_storage_t<Bytes>, Conns> conns() noexcept { return conns_; }

   private:
    /** @brief The seam: hand @p fd and its @p request to a connection. */
    static void serve(void* ctx, int fd, std::span<const std::byte> request) noexcept {
        auto& self = *static_cast<http_server_t*>(ctx);
        http_conn_t* idle = nullptr;
        for (http_conn_t& c : self.conns_) {
            if (!c.open()) return c.adopt(self.wait_, self.handler_, fd, request);
            if (c.idle()) idle = &c;
        }
        if (idle == nullptr) return http_conn_t::refuse_busy(fd);
        idle->close();
        idle->adopt(self.wait_, self.handler_, fd, request);
    }

    wait_module_t& wait_;                                   /**< @brief Where they are served. */
    const http_handler_t& handler_;                         /**< @brief The application. */
    std::array<http_conn_storage_t<Bytes>, Conns> conns_{}; /**< @brief The connections. */
};

}  // namespace tr::net
