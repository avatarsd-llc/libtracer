/**
 * @file
 * @brief The host fake of `esp_http_server`'s session table and control work queue —
 *        the driver the adopted-mode teardown test steers.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The declarations the chip TU compiles against live in `fake_idf/esp_http_server.h`;
 * this is the model behind them, plus the levers a test needs that the real API has no
 * business exposing: open a session, deliver a frame INTO the URI handler, drain (or
 * refuse to drain) the control queue, close a session, and count how often a session's
 * `free_ctx` has been run.
 *
 * The one rule the fake keeps religiously, because the bug under test lives on it: the
 * fake never holds its own lock while calling into the link (a `free_ctx` re-enters the
 * link's peer mutex), so a lock inversion in the fake cannot masquerade as a finding.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "esp_http_server.h"

namespace fake_httpd {

/**
 * @brief What the fake's socket write does with one buffer — the lwIP behaviours a
 *        bounded `SO_SNDTIMEO` selects between.
 */
enum class send_result_t {
    FULL,    /**< @brief The whole buffer went out: return `buf_len`. */
    TIMEOUT, /**< @brief The bound expired with ZERO bytes written: return -1. */
    SHORT,   /**< @brief The bound expired MID-buffer: return the partial count. */
    FAIL     /**< @brief A hard socket error (the peer reset): return -1, `ECONNRESET`. */
};

/** @brief One entry of the fake session table — httpd's `struct sock_db`, trimmed. */
struct session_t {
    void* ctx = nullptr;                    /**< @brief User context. */
    httpd_free_ctx_fn_t free_ctx = nullptr; /**< @brief Its destructor. */
    /** @brief Reported by ws_get_fd_info. False between `httpd_sess_new` and the 101 — the
     *         window @ref server_t::open_session runs its pre-handshake predicate in. */
    bool websocket = true;
    /**
     * @brief The WebSocket route LATCHED into this session at handshake.
     *
     * httpd copies `uri->handler` / `uri->user_ctx` into the session when it answers the
     * upgrade and clears them only when the session is deleted — so an unregistered URI
     * does not stop a frame on this socket from dispatching. Modelling that is what
     * makes the post-teardown dispatch reproducible on the host at all.
     */
    esp_err_t (*ws_handler)(httpd_req_t*) = nullptr;
    void* ws_user_ctx = nullptr; /**< @brief The registered `user_ctx`, latched with it. */
    /**
     * @brief The session's socket write — httpd's `sock_db::send_fn`.
     *
     * Null means `httpd_default_send`. `httpd_sess_set_send_override` replaces it, which
     * is the only seam a link has to see the RAW return of a write and therefore the
     * only place a SHORT write can be told apart from a delivered frame.
     */
    httpd_send_func_t send_fn = nullptr;
    std::vector<send_result_t> script; /**< @brief Scripted write outcomes (see set_send_script). */
    std::size_t script_pos = 0;        /**< @brief Next entry; the last one repeats forever. */
    std::size_t nonblock_refusals = 0; /**< @brief See set_nonblock_refusals. */
    /**
     * @brief `shutdown(fd, SHUT_RDWR)` has been called on this socket.
     *
     * Two consequences, both lwIP's: every later write on it fails AT ONCE (no bound to
     * wait out), and the socket becomes select-readable-at-EOF — `lwip_netconn_do_shutdown`
     * fires `NETCONN_EVT_RCVPLUS` (api_msg.c) precisely so `select()` wakes. The second is
     * what lets httpd's OWN loop reap the session without any control message, which is
     * the entire reason the link uses it (see @ref server_t::run_pending).
     */
    bool shut = false;
    /**
     * @brief This session's LRU counter — httpd's `sock_db::lru_counter`.
     *
     * Advanced by INBOUND request processing (`httpd_sess_process`) or by an explicit
     * `httpd_sess_update_lru_counter`, and by nothing else: the send path never touches
     * it. That asymmetry is the whole subject of @ref server_t::lowest_lru_fd.
     */
    std::uint64_t lru_counter = 0;
};

/** @brief The fake server: one session table, one control queue, no sockets. */
class server_t {
   public:
    /**
     * @brief Perform the opening handshake for a socket: seat the session (as `httpd_sess_new`
     *        does at ACCEPT), run the registered `ws_pre_handshake_cb`, and — only if it
     *        answered `ESP_OK` — latch the WS route into the session and mark it upgraded.
     *
     * The order is `httpd_uri.c`'s and it is the whole point: the predicate runs BEFORE
     * the 101 and before `sd->ws_handler` / `sd->ws_user_ctx` are set, so a refusal leaves
     * a socket with no session and no latched route — nothing a later frame could
     * dispatch through. The refusal itself is the server's (`return ESP_FAIL` from
     * `httpd_uri`, socket closed); the fake models it as "the session is torn down again",
     * which runs its `free_ctx` exactly as httpd closing the socket would.
     *
     * THE SESSION EXISTS WHILE THE PREDICATE RUNS. `httpd_sess_new` is called from
     * `httpd_accept_conn`, long before the request this predicate is dispatched from is even
     * parsed, so a predicate that calls `httpd_sess_set_ctx` on its own socket is arming a
     * session that is really there. The fake used to seat the session only AFTER the predicate
     * returned, which made that call a silent no-op — and #1334's pre-handshake claim arms its
     * slot-reclamation callback exactly there, so the old order would have hidden a slot leak
     * rather than modelled it. `ws_get_fd_info` still reports HTTP until the upgrade completes.
     *
     * @param ctx      Optional pre-existing session context — a CO-TENANT's, when the
     *                 test is exercising descriptor reuse on the shared server.
     * @param free_fn  Its destructor, run when that session closes or changes ctx.
     *
     * After the upgrade the registered `ws_post_handshake_cb` runs, as `httpd_uri.c` calls it
     * once the route is latched; a non-`ESP_OK` answer closes the session again.
     *
     * @return True when the handshake was answered and the session exists. Ignorable: the
     *         suites that predate the predicate register none, and a route without one
     *         admits unconditionally, exactly as an unset `ws_pre_handshake_cb` does.
     */
    bool open_session(int fd, void* ctx = nullptr, httpd_free_ctx_fn_t free_fn = nullptr);
    /** @brief The context currently stored for @p fd (nullptr if none / no session). */
    [[nodiscard]] void* session_ctx(int fd);
    /** @brief True while @p fd is in the session table. */
    [[nodiscard]] bool has_session(int fd);
    /** @brief Close @p fd: run its `free_ctx` once (if any) and drop the entry. */
    void close_session(int fd);
    /** @brief Close every remaining session — the adopting server's own teardown. */
    void close_all();
    /** @brief How many times a session context destructor has been RUN, ever. */
    [[nodiscard]] std::size_t free_ctx_calls() const;

    /** @brief Enqueue a test action onto the same control queue `httpd_queue_work` uses,
     *         so it runs on whichever thread drains it (the fake's "httpd task"). */
    void post(std::function<void()> action);
    /**
     * @brief ONE pass of the httpd task's server loop: drain the control queue, then reap
     *        every socket a `shutdown` has made readable-at-EOF.
     *
     * @return How many things happened (items run + sessions reaped) — zero means the
     *         server has gone quiescent.
     *
     * The reap is not decoration: it is `httpd_server`'s select arm, and it is the ONLY
     * arm that does not go through the control socket. Modelling it is what lets a host
     * test tell a close that depends on the jammed queue apart from one that does not.
     */
    std::size_t run_pending();
    /** @brief Run at most ONE queued item and reap nothing — the stepper a test needs to
     *         observe the instant between "the link decided to close" and "httpd noticed".
     *  @return True if an item ran. */
    bool run_one();
    /** @brief Items currently sitting in the control queue. */
    [[nodiscard]] std::size_t queue_depth() const;
    /**
     * @brief Enqueues the FULL control mbox refused, ever.
     *
     * The counter a host test needs to tell "the link refused this frame itself, before
     * the control socket was ever asked" apart from "the link offered it and the mbox had
     * no room" — two outcomes that look identical from the queue's depth.
     */
    [[nodiscard]] std::size_t queue_drops() const;
    /**
     * @brief Cap the control queue at @p cap entries (0 = unbounded, the default).
     *
     * The cap models `CONFIG_LWIP_UDP_RECVMBOX_SIZE` at the component's ESP-IDF floor
     * (`>=5.5.5`): `httpd_queue_work` reserves an mbox slot through a counting semaphore
     * of that size before its `sendto`, so an enqueue past the cap FAILS FAST and the
     * caller is told `ESP_FAIL` (httpd_main.c). It is therefore the same verdict as
     * @ref set_queue_refusing, reached by a different route — the pre-5.5.5 silent bin,
     * which reported success and lost the datagram, is not modelled any more (#949).
     */
    void set_queue_capacity(std::size_t cap);
    /**
     * @brief Model an httpd task that PREEMPTS the poster (#2146): each item
     *        `httpd_queue_work` accepts runs at once, on the posting thread, before the call
     *        returns — what a higher-priority httpd task does on silicon, where each post is
     *        a hand-off to it and back. Off (the default), items wait for @ref run_pending.
     */
    void set_preempting(bool on);
    /** @brief Items `httpd_queue_work` has accepted, ever: the link's doorbells. */
    [[nodiscard]] std::size_t work_posted() const;
    /**
     * @brief Enqueues (`httpd_queue_work` and `httpd_sess_trigger_close`, accepted or not)
     *        made, ever, by a thread while it was acting as the server task: inside
     *        @ref open_session, @ref deliver_frame, @ref run_one or @ref run_pending.
     *
     * The observable for "the link makes no control-queue post from the server task".
     */
    [[nodiscard]] std::size_t server_thread_posts() const;

    /**
     * @brief Deliver one WebSocket frame to @p fd's LATCHED handler, as the server task
     *        would — including the `httpd_req_cleanup` epilogue.
     *
     * The route comes from the session, never from a URI table, so this reproduces the
     * dispatch that survives an unregister. Around the handler it runs the real request
     * scope: the session's ctx/free_ctx are copied into the request on entry, and on
     * return a ctx that no longer matches the socket table has its STORED destructor run
     * — the deterministic post-return `free_ctx` an in-call teardown has to survive.
     *
     * @return The handler's verdict (ESP_FAIL => the server would close the socket), or
     *         ESP_ERR_NOT_FOUND when the socket has no session / no latched route.
     */
    esp_err_t deliver_frame(int fd, std::span<const std::byte> body, bool final = true,
                            httpd_ws_type_t type = HTTPD_WS_TYPE_BINARY);

    /**
     * @brief Whether each @ref deliver_frame is part of a SUSTAINED ingress (ADR-0085).
     *
     * Off (the default), every delivery is an isolated event: once the handler returns,
     * httpd would go back to `select()` with nothing readable and the core would idle, so
     * the fake runs the idle hooks (@ref run_idle_hooks) after each frame. That is what a
     * suite delivering frames one at a time models, and it keeps the link's drain budget
     * out of every suite that is not about it. On, the hooks run only when a test calls
     * @ref run_idle_hooks — a peer that never lets the socket run dry.
     */
    void set_sustained_ingress(bool sustained);

    /** @brief How many frames the link has successfully sent through the fake. */
    [[nodiscard]] std::size_t frames_sent() const;

    /**
     * @brief One frame the link put on the wire — what the PEER would see, as opposed to
     *        what @ref frames_sent counts.
     *
     * The counter answers "did a send happen"; the auth exchange needs "what did it say",
     * because a close CODE is the whole observable distinguishing a refused credential from
     * an expired deadline (#1184). Parsed from @ref wire, so a frame is recorded once every
     * byte of it is on the wire, whichever write put the last one there.
     */
    struct sent_frame_t {
        int fd = -1;                                 /**< @brief Destination socket. */
        httpd_ws_type_t type = HTTPD_WS_TYPE_BINARY; /**< @brief BINARY, CLOSE, … */
        std::vector<std::byte> payload;              /**< @brief A copy of the frame body. */
    };
    /** @brief Every frame recorded since @ref clear_sent_frames, in send order. */
    [[nodiscard]] std::vector<sent_frame_t> sent_frames() const;
    /** @brief Forget the recorded frames (not the @ref frames_sent counter). */
    void clear_sent_frames();

    /**
     * @brief Script what @p fd's socket writes do, one entry per write; the LAST entry
     *        repeats once the script is exhausted (an empty script means always FULL).
     *
     * The only lever #835 needs from the socket layer: a peer whose window is full
     * (TIMEOUT), a peer whose window drains mid-frame (SHORT), and a healthy one (FULL).
     *
     * One entry is one WRITE, and one frame of the link's is ONE write, header and payload
     * gathered (#2891). A frame ANNOUNCED on the wire and then abandoned is a `SHORT` write,
     * or a frame a non-blocking flush left part-way whose rest then fails; a `{TIMEOUT}` is
     * a frame that never started (#951).
     */
    void set_send_script(int fd, std::vector<send_result_t> script);
    /**
     * @brief Refuse @p fd's next @p n NON-BLOCKING writes (`MSG_DONTWAIT`) with EAGAIN and
     *        nothing written; a blocking write is unaffected and does not consume one.
     *
     * lwIP refuses a non-blocking write when the send buffer has no room at that moment, where
     * a bounded blocking write would wait for the room an ACK frees and succeed (#2971). A
     * refused write is still counted by @ref writes and does not advance the send script.
     */
    void set_nonblock_refusals(int fd, std::size_t n);
    /** @brief How many socket writes @p fd has taken, whatever they returned. */
    [[nodiscard]] std::size_t writes(int fd) const;
    /**
     * @brief Every byte the raw socket write on @p fd accepted, in order: the byte stream the
     *        PEER would parse.
     *
     * A short write records only its accepted prefix, which is exactly what makes a torn
     * frame visible here. Every header is recorded byte-exact.
     */
    [[nodiscard]] std::vector<std::byte> wire(int fd) const;
    /** @brief Forget @p fd's recorded byte stream. */
    void clear_wire(int fd);
    /** @brief Record @p n accepted bytes of a raw write on @p fd (called by the write paths). */
    void note_wire(int fd, const void* buf, std::size_t n);

    /**
     * @brief Run @p hook between the handler's header pass and its payload pass — the
     *        instant a frame is INSIDE the handler but has claimed nothing yet.
     *
     * The only way a host test can hold a handler frame open across a concurrent
     * teardown, which is the window the destructor's handler barrier exists for.
     */
    void set_frame_hook(std::function<void()> hook);
    /** @brief Invoked by the fake's `httpd_ws_recv_frame` (payload pass). */
    void run_frame_hook();

    // --- the surface the free functions in fake_httpd.cpp forward to ---
    void* get_ctx(int fd);
    void set_ctx(int fd, void* ctx, httpd_free_ctx_fn_t free_fn);
    esp_err_t queue_work(httpd_work_fn_t work, void* arg);
    esp_err_t trigger_close(int fd);
    [[nodiscard]] httpd_ws_client_info_t fd_info(int fd);
    esp_err_t client_list(std::size_t* fds, int* client_fds);
    /**
     * @brief Refuse further enqueues unconditionally — `cs_send_to_ctrl_sock` returning
     *        < 0, which `httpd_queue_work` maps to `ESP_FAIL`.
     *
     * The socket-level refusal, as opposed to @ref set_queue_capacity's full-mbox one:
     * same verdict to the caller, and only @ref queue_drops tells them apart.
     * `httpd_sess_trigger_close` rides the same socket, so it is refused too — the
     * pre-#835-round-2 fake exempted it on the theory that a full queue only DELAYS a
     * close, and the on-silicon run refuted that theory (the close never landed at all).
     */
    void set_queue_refusing(bool refusing);
    /** @brief Install a session's send override (`httpd_sess_set_send_override`). */
    esp_err_t set_send_override(int fd, httpd_send_func_t send_fn);
    /** @brief One socket write on @p fd through its session's send fn (or httpd's own
     *         default, which is the raw write plus IDF's error mapping). */
    int socket_send(int fd, const char* buf, std::size_t buf_len, int flags);
    /**
     * @brief The RAW write on @p fd — the `::send` the link's override calls, reached
     *        through the test binary's `--wrap=send` interposition.
     *
     * Returns @p buf_len (FULL), -1 with `errno == EAGAIN` (TIMEOUT), or half of
     * @p buf_len (SHORT), per @p fd's script — with or without `MSG_DONTWAIT` in @p flags,
     * which changes only whether the outcome cost a wait (@ref waited_writes). Sockets the fake
     * knows nothing about are not its business — see `__wrap_send`.
     */
    int raw_send(int fd, std::size_t buf_len, int flags = 0);
    /**
     * @brief Writes on @p fd that WAITED: a full or part-full socket met by a write without
     *        `MSG_DONTWAIT`, i.e. the httpd task parked for the whole `SO_SNDTIMEO` bound.
     *
     * The host has no clock to measure a stall by, so the stall is counted where lwIP would
     * spend it. A write with `MSG_DONTWAIT` that meets the same socket returns at once and
     * is not counted: that is the whole difference #2095 makes for a slow peer.
     */
    [[nodiscard]] std::size_t waited_writes(int fd) const;
    /**
     * @brief Writes on @p fd made with `MSG_DONTWAIT`, whatever they returned: a flush's
     *        writes, as against an in-call write within the send bound.
     */
    [[nodiscard]] std::size_t nonblocking_writes(int fd) const;
    /**
     * @brief Run @p hook once, on the writing thread, at the start of the next raw socket
     *        write, before it is counted or scripted: the instant a flush is inside a write.
     *        One-shot; an empty function disarms it.
     */
    void set_write_hook(std::function<void(int fd)> hook);
    /**
     * @brief The RAW `shutdown` on @p fd, reached through `--wrap=shutdown`.
     *
     * Marks the socket shut (see @ref session_t::shut). It does NOT free the descriptor:
     * `shutdown` never does, and httpd stays the sole owner of the fd's lifetime — the
     * property that makes calling it from the link safe at all.
     */
    int raw_shutdown(int fd);
    /** @brief True while @p fd is one of the fake's sockets (the `--wrap` predicate). */
    [[nodiscard]] bool owns_socket(int fd) const;
    /** @brief Advance @p fd's LRU counter — `httpd_sess_update_lru_counter`. */
    esp_err_t update_lru_counter(int fd);
    /** @brief @p fd's current LRU counter (0 when there is no such session). */
    [[nodiscard]] std::uint64_t lru_counter(int fd) const;
    /**
     * @brief Which session `httpd_accept_conn` would purge right now — the lowest LRU
     *        counter in the table, or -1 when the table is empty.
     *
     * `httpd_sess_close_lru`'s victim search, trimmed to what matters here: it skips only
     * `for_async_req` sessions, which a libtracer WS session never is, so every session
     * the fake holds is a candidate. This is the observable the #955 mitigation moves.
     */
    [[nodiscard]] int lowest_lru_fd() const;
    /** @brief True once `shutdown` has been called on @p fd. */
    [[nodiscard]] bool is_shut(int fd) const;

   private:
    /** @brief Close every socket a `shutdown` left readable-at-EOF, as httpd's select arm
     *         does; returns how many were reaped. */
    std::size_t reap_shut();
    /** @brief The one control-socket enqueue both `httpd_queue_work` and
     *         `httpd_sess_trigger_close` go through (`m_` held). */
    bool enqueue_locked(std::function<void()> item);

    mutable std::mutex m_;
    std::map<int, session_t> sessions_;
    std::deque<std::function<void()>> queue_;
    std::function<void()> frame_hook_;
    std::function<void(int)> write_hook_; /**< @brief See @ref set_write_hook. */
    std::size_t free_ctx_calls_ = 0;
    std::size_t frames_sent_ = 0;
    std::vector<sent_frame_t> sent_frames_; /**< @brief See @ref sent_frames. */
    std::map<int, std::size_t> writes_;
    std::map<int, std::size_t> waited_;          /**< @brief See @ref waited_writes. */
    std::map<int, std::size_t> nonblocking_;     /**< @brief See @ref nonblocking_writes. */
    std::map<int, std::vector<std::byte>> wire_; /**< @brief See @ref wire. */
    std::map<int, std::size_t> parsed_; /**< @brief Wire bytes already parsed into frames. */
    bool queue_refusing_ = false;
    std::atomic<bool> sustained_ingress_{false}; /**< @brief See set_sustained_ingress. */
    std::size_t queue_cap_ = 0;           /**< @brief 0 = unbounded; see set_queue_capacity. */
    std::size_t queue_drops_ = 0;         /**< @brief Enqueues a full mbox refused. */
    std::uint64_t lru_clock_ = 0;         /**< @brief httpd's `httpd_data::lru_counter`. */
    std::size_t work_posted_ = 0;         /**< @brief See @ref work_posted. */
    std::size_t server_thread_posts_ = 0; /**< @brief See @ref server_thread_posts. */
    std::atomic<bool> preempting_{false}; /**< @brief See @ref set_preempting. */
};

/**
 * @brief Run every idle hook installed on @p core once, as that core's idle task does on
 *        each pass through its loop.
 *
 * The host has no idle task, so "the core has gone idle" happens exactly when a test says
 * so. A link whose drain budget is spent stays parked until this is called (ADR-0085).
 * @return How many hooks ran.
 */
std::size_t run_idle_hooks(unsigned core = 0);

/** @brief Callers parked in the fake `xSemaphoreTake` right now — a link waiting for idle. */
[[nodiscard]] std::size_t semaphore_waiters();

/**
 * @brief Run @p hook once, on the taking thread, at the next `xSemaphoreTake`'s entry, before
 *        it blocks: the point between a waiter's last check of its condition and its block.
 *        One-shot; an empty function disarms it.
 */
void set_before_take(std::function<void()> hook);

/** @brief The one fake server; its address IS the `httpd_handle_t` the link adopts. */
server_t& instance();

/**
 * @brief The `httpd_config_t` the last `httpd_start` was given — the only way a host test
 *        can see what the PORT-BINDING ctor configured.
 *
 * The real server keeps its config private (that is precisely why the adopting ctor can
 * neither read nor check it); the fake keeps a copy so the owning side's settings are a
 * measurement rather than a code reading.
 */
const httpd_config_t& last_start_config();

/** @brief The mutable slot behind @ref last_start_config — written by the fake `httpd_start`. */
httpd_config_t& start_config_slot();

/**
 * @brief The currently-registered WS route: what a handshake would latch into a session.
 *
 * `httpd_unregister_uri_handler` clears it, exactly as the real one drops the route —
 * but sessions that latched it earlier keep dispatching, which is the whole point.
 */
struct route_t {
    esp_err_t (*handler)(httpd_req_t*) = nullptr; /**< @brief The URI handler. */
    void* user_ctx = nullptr;                     /**< @brief Its registered `user_ctx`. */
    /**
     * @brief The registration's `ws_pre_handshake_cb`, run by @ref server_t::open_session.
     *
     * Unlike @ref handler this is NOT latched into the session: `httpd_uri.c` reads it out
     * of the URI table on each handshake, so an unregister retires it immediately. That
     * asymmetry is why it lives on the route and is consulted only at open time.
     */
    esp_err_t (*pre_handshake)(httpd_req_t*) = nullptr;
    /** @brief The registration's `ws_post_handshake_cb`, run by @ref server_t::open_session
     *         right after the upgrade; read from the route the same way. */
    esp_err_t (*post_handshake)(httpd_req_t*) = nullptr;
};

/** @brief The route a handshake would latch right now (null handler => unregistered). */
route_t registered_route();

/** @brief Record (or, with a null handler, drop) the route — called by the fake C API. */
void set_registered_route(route_t route);

/**
 * @brief The name @p link lists for the session in slot @p slot, or empty when it lists none. The
 *        generation in it is not a stable identity, so a test reads the name and does not spell it.
 */
template <typename Link>
std::string session_in_slot(const Link& link, std::size_t slot) {
    const std::string prefix = "p" + std::to_string(slot) + "~";
    std::string name;
    link.enumerate_peers([&](std::string_view p) {
        if (p.starts_with(prefix)) name = std::string(p);
    });
    return name;
}

}  // namespace fake_httpd
