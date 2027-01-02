/**
 * @file
 * @brief The Noise link over a WebSocket (reference/23 §13, RFC-0033 Amendment 2 as RFC-0038
 *        amends it): a dialer that initiates and a server that answers, each of them the
 *        WebSocket link itself with every message sealed (#2296).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * @section noise_ws_shape The shape
 *
 * One class template, @ref tr::net::noise_ws_link_t, derives from the WebSocket client or server
 * it is given and answers that link's seal seam (@ref tr::net::ws_seal_t), so a sealed link has
 * one socket layer, one send path and one receive path with the plain one. The application
 * includes the ws module's header beside this one and names the link it wants. It needs a build
 * that binds `config_t::kWsSeal`. The application's seams are the ones of the UDP Noise link,
 * @ref tr::net::noise::link_host : the same host serves both.
 *
 * @section noise_ws_copies Copies
 *
 * A received message is unmasked, decrypted and handed on in the segment it was read into. A sent
 * frame is one block per receiver, the one its socket is written from, sealed as it is written:
 * a frame of one piece whose socket is idle is encrypted straight out of the caller's bytes; one
 * of several pieces, or one that has to wait, is gathered into its final place and encrypted
 * there. So a frame that a newer one replaces while it waits costs no encryption, and the nonces
 * and the switch to a rekey's session follow the order on the wire: a rekey loses no frame
 * (§13.7). A handshake message is written into its block too, and none is kept.
 *
 * @section noise_ws_memory Memory
 *
 * A link without a connection holds no key and no session. A connection draws from its link's
 * `memory.state` one block for its session, on the server only after a first message passed the MAC
 * and the counter (§13.8), and a second one, the handshake slot, for as long as a handshake runs.
 *
 * @section noise_ws_challenge The challenge
 *
 * A server speaks first on every connection: a 17-byte challenge whose nonce is an HMAC, under a
 * secret seed the server drew from the host's random source, of the connection's slot index and
 * generation (§13.8). It goes into the prologue of every handshake on the connection and into the
 * first-message MAC, so a first message is good on its own connection only, and the server keeps
 * no mark. It keeps two seeds and no byte per connection but one bit of the connection's
 * `tr::net::ws_seal_slot_t`, which names the seed; it derives a challenge again whenever a first
 * message arrives. The counter is the connection's own. A dialer keeps the challenge it received.
 *
 * @section noise_ws_life A connection's life
 *
 * A session never outlives its connection, and a connection never outlives its last session
 * (§13.6). So a dialer is one connection and one attempt: to dial again, build another link, which
 * the self-heal engine does. `link_up` holds from the moment a sending session exists; the
 * link-up notifier fires on the acknowledgement (§4). A server's peer arrives, under the
 * verifier's subject, on the confirmation of its session.
 *
 * Every deadline runs on the `now` of `sweep` (§7): `attempt` closes a dialer's first handshake,
 * `pending_expiry` a server's, `config_t::kWsAuthWindow` is §13.8's `first_message`. Nothing is
 * retransmitted, so `retry` and `retry_cap` are not read.
 *
 * Not built here: IK, the client family's pattern without a PSK (§13.11), whose first message is
 * refused as malformed; and the dial-out responder (§13.4). A peer gets no lasting name
 * (`config_t::kLastingNames`): the verifier answers its subject and nothing answers a name.
 */
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "libtracer/common/ws_seal.hpp"
#include "libtracer/noise/transport_noise.hpp"

namespace tr::net {

namespace noise {
/** @brief The WebSocket subprotocol of a Noise link (reference/23 §13.3). */
inline constexpr std::string_view kWsSubprotocol = "tracer-noise-v2";
}  // namespace noise

/**
 * @brief A Noise link over a WebSocket: over the ws module's client it dials and initiates, over
 *        its server it answers every connection. See the file comment.
 *
 * @tparam B    The crypto backend.
 * @tparam Host The application's seams (@ref tr::net::noise::link_host).
 * @tparam Ws   The WebSocket link: `ws_client_transport_t` or `ws_server_transport_t`. Its
 *              connection role is the Noise role (reference/23 §13.4).
 *
 * @note Thread-safety: the driving thread, senders, `sweep` and `revoke` may run concurrently.
 *       One lock guards the endpoint's sessions and its counters. It is taken inside
 *       the host's link list, the server's peer lock and a connection's writer role, never around
 *       them: no message is sent or delivered, no peer announced and no connection closed with it
 *       held. A server's seeds and its id span are the driving thread's alone.
 */
template <noise::crypto_backend B, class Host, class Ws>
    requires noise::link_host<Host, B>
class noise_ws_link_t final : public Ws, private ws_seal_t, private noise::revocable_link_t {
    static constexpr bool kDial = Ws::kDials;
    static_assert(kWsSeal, "a Noise link over a WebSocket needs config_t::kWsSeal");
    static_assert(kDial || kWsAuthWindow != 0,
                  "an accepted connection's first_message may not be 0 (reference/23 §13.8)");
    static_assert(kSealBytes == noise::kTransportOverhead);

    using config_t = typename Ws::config_t;

   public:
    /**
     * @brief Dial @p address : @p port and, once upgraded, start the handshake: IKpsk2 when the
     *        host holds the peer's key, else an XXpsk3 first contact (RFC-0038 §7.6).
     *
     * As with every WebSocket client the receivers are installed first, then
     * `start_receiving()` puts the dial on the wait. @ref ok is false when the dial did not start,
     * the PSK or the node key is missing, or `max_frame` is above 65519 (§13.2).
     * @param host    Must outlive the link.
     * @param psk_ref The PSK's name in the key store.
     * @param config  The WebSocket client's; its `seal` and `subprotocol` are this link's, and its
     *                `max_frame` bounds the frame inside the binding.
     */
    noise_ws_link_t(Host& host, std::string_view psk_ref, std::string_view address,
                    std::uint16_t port, config_t config = {})
        requires(kDial)
        : Ws(address, port, sealed(config, this)), host_(host) {
        address_ = this->packed_address(address, port);
        begin(psk_ref, config);
    }

    /**
     * @brief Listen on @p port and answer every connection that offers the subprotocol.
     *
     * @ref ok is false when the listener did not come up, the PSK or the node key is missing,
     * `max_frame` is above 65519, or the host's `pending_expiry` is 0 (§13.8).
     * @param host    Must outlive the link.
     * @param psk_ref The PSK's name in the key store.
     * @param config  The WebSocket server's; as for the dialer, and its `auth` is never asked.
     */
    noise_ws_link_t(Host& host, std::string_view psk_ref, std::uint16_t port, config_t config = {})
        requires(!kDial)
        : Ws(port, sealed(config, this)), host_(host) {
        begin(psk_ref, config);
    }

    noise_ws_link_t(const noise_ws_link_t&) = delete;
    noise_ws_link_t& operator=(const noise_ws_link_t&) = delete;

    /** @brief Leave the host's list, stop the socket layer, then release every session. */
    ~noise_ws_link_t() {
        if (listed_) this->leave(host_.link_list());
        this->stop_and_join();  // no callback of the seal runs after this
        each([this](ws_seal_slot_t& slot) {
            gone(slot);
            return false;
        });
        if constexpr (!kDial) noise::wipe(std::as_writable_bytes(std::span(side_.seed)));
    }

    /** @brief The bytes a connection holds from `memory.state` from its first handshake
     *         message to its end, for a build that pins its RAM. */
    [[nodiscard]] static constexpr std::size_t state_bytes() noexcept { return sizeof(conn_t); }
    /** @brief The bytes it holds beside them while a handshake runs. */
    [[nodiscard]] static constexpr std::size_t handshake_bytes() noexcept {
        return sizeof(hs_block_t);
    }

    /** @brief True when the link came up. */
    [[nodiscard]] bool ok() const noexcept { return listed_ && Ws::ok(); }

    /** @brief The largest frame a send accepts; a larger one is refused (`noise_oversize`). */
    [[nodiscard]] std::size_t max_frame() const noexcept { return max_frame_; }

    /** @brief One `noise_*` counter's value. */
    [[nodiscard]] std::uint64_t count(noise::counter_t c) const {
        const std::lock_guard lock(mu_);
        return counts_[std::size_t(c)];
    }

    /** @brief The `noise_*` nouns of reference/23 §11, after the WebSocket link's own. */
    void kind_stats(graph::stats_block_t& out) const noexcept override {
        Ws::kind_stats(out);
        const std::lock_guard lock(mu_);
        for (std::size_t i = 0; i < noise::kCounterNouns.size(); ++i)
            out.add(noise::kCounterNouns[i], counts_[i]);
        if constexpr (!kDial) {
            out.add("noise_challenge_reseeds", side_.counts[0]);
            out.add("noise_challenge_epoch_closed", side_.counts[1]);
        }
    }

    /**
     * @brief The WebSocket link's own check, then every session deadline @p now has passed
     *        (reference/23 §7, §13.8): close a handshake that ran out, start a rekey, and
     *        discard a session, and close its connection, at `reject_after`.
     *
     * One @p now drives both the host's `timing()` and the WebSocket link's windows
     * (`config_t::kWsRequestWindow`, `config_t::kWsAuthWindow`), so all of them are in its unit.
     * The windows default to milliseconds.
     * @return The next armed deadline, 0 when none is.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override {
        sweep_t sw;
        sw.due(Ws::sweep(now, deadline));
        {
            const std::lock_guard lock(mu_);
            now_ = now;
            swept_ = true;
        }
        egress_frame_t* out = nullptr;
        each([&](ws_seal_slot_t& slot) {
            const std::lock_guard lock(mu_);
            conn_t* const c = conn_of(slot);
            return c != nullptr && run_deadlines(*c, sw, out);
        });
        this->send_message(0, out);  // a dialer's rekey
        return sw.next;
    }

    /** @brief Dialer: true while a sending session exists, so a send is admitted (§4). */
    [[nodiscard]] bool link_up() const noexcept override {
        if constexpr (!kDial) {
            return Ws::link_up();
        } else {
            const std::lock_guard lock(mu_);
            conn_t* const c = conn_of(this->sealed_slot());
            return c != nullptr && sending(*c) != nullptr;
        }
    }

    /** @brief Dialer: whether the verifier refused the peer, or the peer was revoked. The
     *         connection is closed, and nothing dials again until the application does (RFC-0038
     *         §6.6). */
    [[nodiscard]] bool held_refused() const
        requires(kDial)
    {
        const std::lock_guard lock(mu_);
        return held_refused_;
    }

    /** @brief Dialer: ask for a rekey now (§6); nothing without a session, or during one. */
    void rekey()
        requires(kDial)
    {
        egress_frame_t* out = nullptr;
        each([&](ws_seal_slot_t& slot) {
            const std::lock_guard lock(mu_);
            conn_t* const c = conn_of(slot);
            if (c != nullptr && c->current.live && c->hs == nullptr) start_attempt(*c, out);
            return c != nullptr && c->doomed;
        });
        this->send_message(0, out);
    }

    /** @brief The dialer's one far side; a server's sessions are its own peers. */
    [[nodiscard]] peer_handle_t inbound_peer() const noexcept override {
        if constexpr (kDial)
            return kSolePeerHandle;
        else
            return Ws::inbound_peer();
    }

    /** @brief The verified subject of @p peer (RFC-0038 §6.9): the verifier's token. */
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char> scratch) const override {
        if constexpr (!kDial) {
            return Ws::peer_subject(peer, scratch);
        } else {
            // Written once, on the driving thread, before the connection's first frame.
            const std::string_view v = subject_.view();
            if (!peer.valid() || scratch.size() < v.size()) return {};
            std::copy(v.begin(), v.end(), scratch.begin());
            return {scratch.data(), v.size()};
        }
    }

    /**
     * @brief Server: draw a new challenge seed at the next connection (reference/23 §13.8). The
     *        previous seed is dropped, and the connections whose challenge it made are closed
     *        first; those of the current seed keep theirs. The server also does this itself when
     *        a connection's id would not lie past every id the current seed has served.
     */
    void reseed()
        requires(!kDial)
    {
        side_.asked.store(true, std::memory_order_relaxed);
    }

    /** @brief Server: the seeds drawn since the first, and the connections closed because their
     *         seed was dropped (`noise_challenge_reseeds`, `noise_challenge_epoch_closed`). */
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> challenge_counts() const
        requires(!kDial)
    {
        const std::lock_guard lock(mu_);
        return {side_.counts[0], side_.counts[1]};
    }

    /**
     * @brief Replace the endpoint's PSK with the key named @p ref . A session keeps the keys it
     *        began with; a handshake in flight ends, and the connection with it when it has no
     *        session. No challenge changes (§13.8).
     *
     * No connection borrows the old key once this returns.
     * @return False with nothing changed when the key store has no such key.
     */
    [[nodiscard]] bool replace_psk(std::string_view ref) {
        {
            const std::lock_guard lock(mu_);
            const noise::psk_t* const psk = host_.psk(ref);
            if (psk == nullptr) return false;
            psk_ = psk;
        }
        each([this](ws_seal_slot_t& slot) {
            const std::lock_guard lock(mu_);
            conn_t* const c = conn_of(slot);
            if (c != nullptr && c->hs != nullptr) abandon(*c);
            return c != nullptr && c->doomed;
        });
        return true;
    }

   private:
    /** @brief Where a connection's handshake stands; `IDLE` exactly while it has no slot. */
    enum class stage_t : std::uint8_t {
        IDLE,         /**< @brief No handshake. */
        AWAIT_SECOND, /**< @brief Initiator: the first message is out. */
        AWAIT_THIRD,  /**< @brief Responder: an XXpsk3 second message is out. */
        CONFIRMING,   /**< @brief Initiator: the confirmation waits to be written. */
        UNACKED,      /**< @brief Initiator: the slot's session awaits its acknowledgement. */
        PENDING,      /**< @brief Responder: the slot's session awaits its confirmation. */
    };

    /** @brief The handshake slot: drawn per handshake, returned at promotion or its end. */
    struct hs_block_t {
        noise::handshake_t<B> hs;   /**< @brief The handshake state. */
        noise::session_t<B> next{}; /**< @brief The session it made, until promoted. */
        noise::subject_t subject{}; /**< @brief The verified subject, until promoted. */
        std::uint8_t phase = 0;     /**< @brief Responder: the phase its second message chose. */
    };

    /** @brief One connection's Noise state. */
    struct conn_t {
        noise::session_t<B> current{}; /**< @brief The session frames travel on. */
        noise::key32_t remote{};       /**< @brief Its remote static key. */
        hs_block_t* hs = nullptr;      /**< @brief The handshake slot; null: none in flight. */
        std::uint64_t born = 0;        /**< @brief The first `now` that saw the session. */
        /** @brief The handshake's end: `attempt` or `pending_expiry`; 0: none. A server's stays
         *         armed past a handshake that failed, and closes the silent connection. */
        std::uint64_t ends_at = 0;
        std::uint64_t counter = 0;     /**< @brief Responder: the last first message's counter. */
        stage_t stage = stage_t::IDLE; /**< @brief Where the handshake stands. */
        bool dated = false;            /**< @brief `born` is set. */
        bool early = false;  /**< @brief `ends_at` was armed before any `now` was given. */
        bool doomed = false; /**< @brief Nothing live is left: the connection is to close. */
    };

    /** @brief What one received message leaves to do once the lock is released. */
    struct todo_t {
        bool prove = false;            /**< @brief Server: a first message reached its proof. */
        bool up = false;               /**< @brief The connection's first session is current. */
        bool close = false;            /**< @brief Close the connection. */
        bool empty = false;            /**< @brief Send an empty message, after `out`. */
        egress_frame_t* out = nullptr; /**< @brief The handshake message to send, or null. */
        noise::subject_t subject{};    /**< @brief The peer's subject, with `up`. */
    };

    /** @brief A server's challenge state (reference/23 §13.8), the driving thread's alone. */
    struct server_side_t {
        std::array<noise::key32_t, 2> seed{}; /**< @brief The seeds, indexed by epoch. */
        /** @brief Where the current seed's distances count from: 0 for the first seed, whose first
         *         generation (never 0) lies past it; then the first generation served under it. */
        std::uint32_t base = 0;
        std::uint32_t span = 0; /**< @brief The largest distance from `base` served under it. */
        std::uint8_t epoch = 0; /**< @brief The current seed's index. */
        /** @brief The last seed draw failed: no connection is challenged until one succeeds. */
        bool dry = false;
        std::atomic<bool> asked{false}; /**< @brief A reseed was asked for (`reseed()`). */
        /** @brief `noise_challenge_reseeds` and `noise_challenge_epoch_closed`, under `mu_`. */
        std::array<std::size_t, 2> counts{};
    };
    /** @brief A dialer's: the challenge its connection received; type byte 0 until one has. */
    struct dialer_side_t {
        noise::challenge_t challenge{}; /**< @brief As received. */
    };
    // Two seeds and the id span; the flags share a word; then the two counters.
    static_assert(sizeof(server_side_t) == (sizeof(void*) == 4 ? 84 : 96));
    static_assert(sizeof(dialer_side_t) == noise::kChallengeBytes);
    /** @brief Where a first message came in: its connection's slot index and generation. */
    struct who_t {
        std::uint32_t at = 0;  /**< @brief The slot index. */
        std::uint32_t gen = 0; /**< @brief The generation. */
    };

    /** @brief @p config with @p link as its seal. Static: the link is not built yet. */
    [[nodiscard]] static const config_t& sealed(config_t& config, ws_seal_t* link) noexcept {
        config.seal = link;
        config.subprotocol = noise::kWsSubprotocol;
        return config;
    }

    /** @brief The rest of the construction, once the WebSocket link is built: resolve the PSK,
     *         join the host's list and, on a server, start serving. */
    void begin(std::string_view psk_ref, const config_t& config) {
        state_src_ = &config.memory.state_or_default();
        // The whole datagram must fit one receive segment, which it is decrypted in.
        const std::size_t segment = config.memory.rx->max_segment_size();
        max_frame_ = std::min({config.max_frame == 0 ? noise::kMaxFrameBytes : config.max_frame,
                               noise::kMaxFrameBytes, segment - std::min(segment, kSealBytes)});
        if (!Ws::ok() || config.max_frame > noise::kMaxFrameBytes || !B::init() ||
            !host_.node_key().installed() || (!kDial && host_.timing().pending_expiry == 0))
            return;
        psk_ = host_.psk(psk_ref);
        // A server draws its first seed now; without one it serves nothing (§13.8).
        if constexpr (!kDial)
            if (!host_.ephemeral(side_.seed[0])) return;
        if (psk_ == nullptr) return;
        this->join(host_.link_list(), &revoke_step);
        listed_ = true;
        if constexpr (!kDial) (void)this->serve_sealed(config);
    }

    /** @brief The Noise state a slot holds, or null. */
    [[nodiscard]] static conn_t* conn_of(const ws_seal_slot_t& slot) noexcept {
        return static_cast<conn_t*>(slot.state);
    }

    /** @brief Run @p fn on the slot of every connection, and close each one it answers true
     *         for; `mu_` is not held. */
    template <class F>
    void each(F&& fn) {
        if constexpr (kDial) {
            if (fn(this->sealed_slot())) (void)this->close_sealed();
        } else {
            this->each_sealed(fn);
        }
    }

    // ---- ws_seal_t: the driving thread, and seal() from any -------------------------------

    /** @brief Server: the connection's id is taken here, in the order generations are drawn, so
     *         the order its upgrade completes in does not matter (§13.8). A bound of 0 until the
     *         upgrade marks a connection no seed could be drawn for. */
    void accepted(std::uint32_t /*at*/, std::uint32_t gen, ws_seal_slot_t& slot) override {
        (void)gen;
        (void)slot;
        if constexpr (!kDial) {
            slot.bound = take_id(slot, gen) ? kFirstMessageBound : 0;
            slot.epoch = side_.epoch;
        }
    }

    void opened(std::uint32_t at, std::uint32_t gen, ws_seal_slot_t& slot) override {
        todo_t todo;
        if constexpr (!kDial) {
            // The server speaks first: the connection's challenge, derived from its seed. One
            // that has none is closed unanswered (§13.8).
            if (slot.bound != 0)
                todo.out = this->make_message(noise::kChallengeBytes, [&](std::span<std::byte> m) {
                    return challenge_for({at, gen}, slot, m.first<noise::kChallengeBytes>());
                });
            todo.close = todo.out == nullptr;
        } else {
            // A dialer waits for the challenge; its attempt deadline covers the wait.
            slot.bound = static_cast<std::uint32_t>(max_frame_ + kSealBytes);
            const std::lock_guard lock(mu_);
            conn_t* const c = draw_conn(slot);
            if (c != nullptr) c->ends_at = deadline(*c, host_.timing().attempt);
            todo.close = c == nullptr;
        }
        (void)run(at, todo);
    }

    [[nodiscard]] view::view_t open(std::uint32_t at, std::uint32_t gen, ws_seal_slot_t& slot,
                                    view::view_t message) override {
        // The segment is this message's alone (ws_seal_t::open), so it is opened in place.
        const std::span<const std::byte> in = message.bytes();
        const std::span<std::byte> datagram(const_cast<std::byte*>(in.data()), in.size());
        todo_t todo;
        std::span<std::byte> frame;
        {
            const std::lock_guard lock(mu_);
            frame = dispatch(slot, {at, gen}, datagram, todo);
            if (const conn_t* const c = conn_of(slot)) todo.close = todo.close || c->doomed;
        }
        if (!run(at, todo)) return {};
        message.offset += frame.empty() ? 0 : std::size_t(frame.data() - datagram.data());
        message.length = frame.size();
        return message;
    }

    [[nodiscard]] bool admits(std::size_t bytes) override {
        if (bytes != 0 && bytes <= max_frame_) return true;
        // An empty plaintext is the protocol's own message (§3), so an empty frame is dropped.
        if (bytes == 0) {
            this->drops_.count_dropped_tx();
        } else {
            const std::lock_guard lock(mu_);
            bump(noise::counter_t::OVERSIZE);
        }
        return false;
    }

    [[nodiscard]] bool seal(ws_seal_slot_t& slot, std::span<const std::byte> frame,
                            std::span<std::byte> out) override {
        const std::lock_guard lock(mu_);
        conn_t* const c = conn_of(slot);
        if (c == nullptr) return false;
        // A dialer's empty message is its confirmation: every frame before it went out on the
        // old session, and every one from here on goes out on the new one (§13.7).
        if (frame.empty() && c->stage == stage_t::CONFIRMING) c->stage = stage_t::UNACKED;
        noise::session_t<B>* const s = sending(*c);
        return s != nullptr && seal_on(*c, *s, frame, out);
    }

    void gone(ws_seal_slot_t& slot) noexcept override {
        const std::lock_guard lock(mu_);
        slot.bound = 0;
        conn_t* const c = conn_of(slot);
        if (c == nullptr) return;
        slot.state = nullptr;
        release_hs(*c);
        c->current.discard();
        c->~conn_t();
        state_src_->release(c, sizeof(conn_t), alignof(conn_t));
    }

    // ---- after the lock --------------------------------------------------------------------

    /** @brief Do what a message left to do. False when the connection is closing, and its frame,
     *         if it carried one, is not delivered. */
    bool run(std::uint32_t at, const todo_t& todo) {
        bool close = todo.close;
        this->send_message(at, todo.out);
        if (todo.empty) this->send_empty(at);
        if constexpr (kDial) {
            if (todo.up) subject_ = todo.subject;
            if (close) (void)this->close_sealed();
            if (todo.up && !close) this->notify_up();
        } else {
            if (todo.prove) this->prove(at, static_cast<std::uint32_t>(max_frame_ + kSealBytes));
            // Before the frame that came with the confirmation, if one did.
            close = close || (todo.up && !this->serve_as(at, todo.subject.view()));
            if (close) this->close_sealed(at);
        }
        return !close;
    }

    // ---- under mu_ -------------------------------------------------------------------------

    /** @brief Draw the connection's block; null when the store is exhausted. */
    [[nodiscard]] conn_t* draw_conn(ws_seal_slot_t& slot) {
        void* const p = state_src_->try_alloc(sizeof(conn_t), alignof(conn_t));
        if (p == nullptr) return nullptr;
        conn_t* const c = new (p) conn_t{};
        slot.state = c;
        return c;
    }

    /** @brief Draw @p c 's handshake slot and start @p pattern in it; a handshake in flight
     *         gives way (§4). */
    [[nodiscard]] bool draw_hs(conn_t& c, noise::pattern_t pattern, const noise::key32_t& rs,
                               std::span<const std::byte> challenge) {
        counts_[std::size_t(noise::counter_t::PENDING_SUPERSEDED)] += c.hs != nullptr;
        release_hs(c);
        void* const p = state_src_->try_alloc(sizeof(hs_block_t), alignof(hs_block_t));
        if (p == nullptr) return false;
        c.hs = new (p)
            hs_block_t{.hs = {pattern, kDial ? noise::role_t::INITIATOR : noise::role_t::RESPONDER,
                              host_.node_key(), psk_->key, rs, challenge}};
        return true;
    }

    /** @brief Return @p c 's handshake slot, if one is drawn; its keys are wiped with it. */
    void release_hs(conn_t& c) noexcept {
        if (c.hs == nullptr) return;
        c.hs->next.discard();
        c.hs->~hs_block_t();
        state_src_->release(c.hs, sizeof(hs_block_t), alignof(hs_block_t));
        c.hs = nullptr;
        c.stage = stage_t::IDLE;
    }

    /** @brief Nothing of @p c is live any more: drop its keys and mark its connection to be
     *         closed (§13.6). */
    void doom(conn_t& c) {
        release_hs(c);
        c.current.discard();
        noise::wipe(c.remote);
        c.ends_at = 0;
        c.early = false;
        c.doomed = true;
    }

    /** @brief End the handshake in flight. The connection goes on only with the session it had
     *         before, which an unacknowledged rekey has already replaced on the far side (§13.7).
     */
    void abandon(conn_t& c) {
        if (!c.current.live || c.stage == stage_t::UNACKED) return doom(c);
        release_hs(c);
        c.ends_at = 0;
        c.early = false;
    }

    /** @brief A handshake step failed, counted in @p why. An initiator ends the attempt; a
     *         responder keeps its session, or stays silent until its deadline (§9, §13.8). */
    void fail(conn_t& c, noise::counter_t why) {
        bump(why);
        if constexpr (kDial)
            abandon(c);
        else
            release_hs(c);
    }

    /** @brief Count a refused handshake message: malformed, or a failed handshake. */
    void refuse(noise::refusal_t r) noexcept {
        if (r == noise::refusal_t::MALFORMED) return this->drops_.count_malformed_rx();
        bump(noise::counter_t::HANDSHAKE_FAILED);
    }

    /** @brief Route a datagram by its type byte (§3), after the size and type checks. */
    std::span<std::byte> dispatch(ws_seal_slot_t& slot, who_t who, std::span<std::byte> datagram,
                                  todo_t& todo) {
        conn_t* const c = conn_of(slot);
        const std::uint8_t type = datagram.empty() ? 0 : std::to_integer<std::uint8_t>(datagram[0]);
        if (type == std::uint8_t(noise::msg_type_t::TRANSPORT_PHASE_0) ||
            type == std::uint8_t(noise::msg_type_t::TRANSPORT_PHASE_1))
            return on_transport(c, datagram, todo);
        if (type == std::to_integer<std::uint8_t>(noise::kChallengeType))
            return on_challenge(c, datagram, todo);
        const auto [pattern, index] = noise::classify(type);
        const std::size_t fixed = noise::describe(pattern).fixed[index < 3 ? index : 0];
        if (index > 2 || pattern == noise::pattern_t::IK || datagram.size() < fixed ||
            datagram.size() > fixed + noise::kCredentialCap)
            return malformed();
        // The first and third messages are the responder's to read, the second the initiator's.
        if ((index == 1) != kDial || (c == nullptr && index != 0))
            return bump_none(noise::counter_t::STALE);
        if constexpr (kDial)
            on_second(*c, datagram, todo);
        else if (index == 0)
            on_first(c, slot, who, datagram, pattern, todo);
        else
            on_third(*c, datagram);
        return {};
    }

    /**
     * @brief Responder: whether a first message is admitted, in §13.8's order: the MAC, the
     *        duplicate, the counter, then the connection's blocks.
     *
     * A duplicate is told by its counter: this connection's last first message is the only one
     * that carries it, since an initiator never reuses one (§4), and the MAC has just shown that
     * the counter is the initiator's. So no message is kept to compare (§13.5).
     * @return The connection, its handshake slot drawn; null when refused, and counted.
     */
    [[nodiscard]] conn_t* admit(conn_t* c, ws_seal_slot_t& slot, who_t who,
                                std::span<const std::byte> datagram, noise::pattern_t pattern,
                                todo_t& todo) {
        noise::challenge_t chal{};
        if (!challenge_for(who, slot, chal))
            return bump(noise::counter_t::HANDSHAKE_FAILED), nullptr;
        const auto counter = noise::check_first_mac<B>(psk_->k_mac, datagram, chal);
        if (!counter) return refuse(counter.error()), nullptr;
        // The counter is the connection's own: 0 before its first handshake (§13.8).
        const std::uint64_t last = c != nullptr ? c->counter : 0;
        if (*counter == last) return bump(noise::counter_t::RETRANSMITS), nullptr;
        if (*counter <= last) return bump(noise::counter_t::HANDSHAKE_REPLAYED), nullptr;
        todo.prove = c == nullptr;
        if (c == nullptr) c = draw_conn(slot);
        // The connection's last counter becomes this one before its slot draw (§13.8 step 3).
        if (c != nullptr) c->counter = *counter;
        // A rekey is IKpsk2 only (RFC-0038 §6.7). An exhausted store refuses the newcomer and
        // evicts no session (§13.8).
        if (c == nullptr || (c->current.live && pattern == noise::pattern_t::XXPSK3) ||
            !draw_hs(*c, pattern, {}, chal)) {
            bump(noise::counter_t::HANDSHAKE_FAILED);
            todo.close = c == nullptr || !c->current.live;
            return nullptr;
        }
        c->ends_at = deadline(*c, host_.timing().pending_expiry);
        return c;
    }

    /** @brief Responder: a first message: once admitted, the Noise processing and, on IKpsk2, the
     *         verifier; then the second message (RFC-0038 §6.6). */
    void on_first(conn_t* c, ws_seal_slot_t& slot, who_t who, std::span<std::byte> datagram,
                  noise::pattern_t pattern, todo_t& todo) {
        c = admit(c, slot, who, datagram, pattern, todo);
        if (c == nullptr) return;
        const auto payload = c->hs->hs.read(datagram.first(datagram.size() - noise::kTrailerBytes));
        if (!payload) {
            release_hs(*c);
            return refuse(payload.error());
        }
        // A first contact's carries nothing. On one connection both sides hold a session or
        // neither does, so a link-up's `fresh` says what this side already knows (§13.6).
        const bool xx = pattern == noise::pattern_t::XXPSK3;
        const bool fresh = !c->current.live;
        if (xx ? !payload->empty() : !flags_are(*payload, fresh * noise::kFlagFresh))
            return fail(*c, noise::counter_t::HANDSHAKE_FAILED);
        if (!xx && !accept_peer(*c, payload->subspan(1))) return;
        c->hs->phase = next_phase(*c);
        const unsigned flags = c->hs->phase | fresh * noise::kFlagSecondFresh;
        const auto cred = xx ? host_.node_key().credential() : std::span<const std::byte>{};
        if (!write_handshake(*c, flags, cred, true, todo.out) || (!xx && !split(*c, c->hs->phase)))
            return fail(*c, noise::counter_t::HANDSHAKE_FAILED);
        c->stage = xx ? stage_t::AWAIT_THIRD : stage_t::PENDING;
    }

    /** @brief Responder: an XXpsk3 third message: verify, then hold the session until its
     *         confirmation (RFC-0038 §6.6 step 4). */
    void on_third(conn_t& c, std::span<std::byte> datagram) {
        if (c.stage != stage_t::AWAIT_THIRD) return bump(noise::counter_t::STALE);
        const auto payload = c.hs->hs.read(datagram);
        if (!payload) return refuse(payload.error());
        if (!flags_are(*payload, noise::kFlagFresh))
            return fail(c, noise::counter_t::HANDSHAKE_FAILED);
        if (!accept_peer(c, payload->subspan(1))) return;
        if (!split(c, c.hs->phase)) return fail(c, noise::counter_t::HANDSHAKE_FAILED);
        c.stage = stage_t::PENDING;
    }

    /** @brief Initiator: a second message: verify the responder, write a first contact's third
     *         message, split, and confirm at once (RFC-0038 §6.6). */
    void on_second(conn_t& c, std::span<std::byte> datagram, todo_t& todo) {
        if (c.stage != stage_t::AWAIT_SECOND ||
            datagram[0] != static_cast<std::byte>(c.hs->hs.pattern().types[1]))
            return bump(noise::counter_t::STALE);
        const auto payload = c.hs->hs.read(datagram);
        if (!payload) return refuse(payload.error());
        const std::uint8_t phase = next_phase(c);
        if (!flags_are(*payload, phase | !c.current.live * noise::kFlagSecondFresh))
            return fail(c, noise::counter_t::HANDSHAKE_FAILED);
        if (!accept_peer(c, payload->subspan(1))) return;
        const bool third = c.hs->hs.pattern().messages == 3;
        if ((third && !write_handshake(c, noise::kFlagFresh, host_.node_key().credential(), true,
                                       todo.out)) ||
            !split(c, phase))
            return fail(c, noise::counter_t::HANDSHAKE_FAILED);
        c.stage = stage_t::CONFIRMING;
        todo.empty = true;
    }

    /** @brief The phase the next session of @p c takes: the one its current session does not
     *         use, 0 on a first handshake (§6). */
    [[nodiscard]] static std::uint8_t next_phase(const conn_t& c) noexcept {
        return c.current.live ? c.current.phase ^ 1U : 0;
    }

    /** @brief Whether @p payload starts with the flags byte @p want. */
    [[nodiscard]] static bool flags_are(std::span<const std::byte> payload, unsigned want) {
        return !payload.empty() && std::to_integer<unsigned>(payload[0]) == want;
    }

    /**
     * @brief Ask the verifier about the key the handshake proved (RFC-0038 §6.6), or, on a
     *        rekey, check that it is the session's own and that no credential came (§6.7).
     * @return False when the handshake was refused, counted and ended.
     */
    bool accept_peer(conn_t& c, std::span<const std::byte> cred) {
        const noise::key32_t& rs = c.hs->hs.remote_static();
        if (c.current.live) {
            if (rs == c.remote && cred.empty()) return true;
            fail(c, noise::counter_t::HANDSHAKE_FAILED);
            return false;
        }
        const std::optional<noise::subject_t> subject = host_.verify(rs, cred);
        if (subject) {
            c.hs->subject = *subject;
            return true;
        }
        held_refused_ = kDial;
        fail(c, noise::counter_t::IDENTITY_REFUSED);
        return false;
    }

    /** @brief Split the finished handshake into the slot's session, in phase @p phase. */
    [[nodiscard]] bool split(conn_t& c, std::uint8_t phase) {
        if (!c.hs->hs.split(c.hs->next.cipher)) return false;
        c.hs->next.arm(phase);
        return true;
    }

    /**
     * @brief A transport message, in §5's order: size and type, the nonce's bound, the replay
     *        window, the tag, the window's update, then the plaintext rule. The first one on the
     *        slot's session promotes it.
     * @return The frame to deliver, decrypted in place; empty when there is none.
     */
    std::span<std::byte> on_transport(conn_t* c, std::span<std::byte> datagram, todo_t& todo) {
        if (datagram.size() > max_frame_ + kSealBytes) return malformed();
        const auto h = noise::parse_transport_header(datagram);
        if (!h) return malformed();
        noise::session_t<B>* s = c != nullptr ? session_for(*c, h->phase) : nullptr;
        if (s == nullptr) return bump_none(noise::counter_t::STALE);
        if (s->replay_refused(h->nonce)) return bump_none(noise::counter_t::REPLAYED);
        const auto pt = s->cipher.open(*h, datagram);
        if (!pt) return bump_none(noise::counter_t::DECRYPT_FAILED);
        s->accept(h->nonce);
        if (s != &c->current) promote(*c, todo);
        if (pt->empty()) {
            todo.empty = !kDial;  // answered (§4 step 4)
            return {};
        }
        wire::grammar::header_t frame;
        if (!wire::grammar::parse_header(wire::grammar::span_cursor_t{*pt}, frame,
                                         wire::grammar::crc_check_t::DEFER) ||
            frame.total != pt->size())
            return malformed();
        return *pt;
    }

    /** @brief The session a key phase names on @p c , if this side holds one. */
    [[nodiscard]] static noise::session_t<B>* session_for(conn_t& c, std::uint8_t phase) noexcept {
        if (c.current.live && c.current.phase == phase) return &c.current;
        return c.hs != nullptr && c.hs->next.live && c.hs->next.phase == phase ? &c.hs->next
                                                                               : nullptr;
    }

    /** @brief The session a frame goes out on: an initiator's unacknowledged one once its
     *         confirmation is out, else the current one. */
    [[nodiscard]] static noise::session_t<B>* sending(conn_t& c) noexcept {
        if (c.stage == stage_t::UNACKED) return &c.hs->next;
        return c.current.live ? &c.current : nullptr;
    }

    /** @brief The slot's session becomes the connection's current one. The keys move by
     *         exchange, so none is imported again; the ones they replace go with the slot. */
    void promote(conn_t& c, todo_t& todo) {
        if (!c.current.live) {
            todo.up = true;
            todo.subject = c.hs->subject;
            c.remote = c.hs->hs.remote_static();
        }
        noise::session_t<B>& n = c.hs->next;
        c.current.cipher.swap(n.cipher);
        c.current.send_nonce = n.send_nonce;
        c.current.highest = n.highest;
        c.current.seen = n.seen;
        c.current.any = n.any;
        c.current.phase = n.phase;
        c.current.live = true;
        c.dated = false;
        c.ends_at = 0;
        c.early = false;
        release_hs(c);
    }

    /** @brief Seal @p frame into @p out on @p s of @p c , drawing its nonce. A session at the
     *         nonce limit is spent, and its connection closes at the next event. */
    [[nodiscard]] bool seal_on(conn_t& c, noise::session_t<B>& s, std::span<const std::byte> frame,
                               std::span<std::byte> out) {
        if (s.send_nonce >= noise::kNonceLimit) {
            bump(noise::counter_t::EXPIRED);
            doom(c);
            return false;
        }
        if (!s.cipher.seal(s.phase, s.send_nonce, frame, out)) return false;
        ++s.send_nonce;
        return true;
    }

    /**
     * @brief Write this side's next handshake message straight into the frame it is sent in: the
     *        flags byte and the credential are laid where they are sealed (RFC-0038 §6.5), and an
     *        initiator's first message ends in its trailer (§2).
     * @param payload False for a first contact's first message, which carries none.
     * @param out     The frame, to be sent once the lock is released.
     */
    [[nodiscard]] bool write_handshake(conn_t& c, unsigned flags, std::span<const std::byte> cred,
                                       bool payload, egress_frame_t*& out) {
        noise::handshake_t<B>& hs = c.hs->hs;
        const std::size_t n = payload ? 1 + cred.size() : 0;
        const std::size_t msg = hs.message_bytes(n);
        const bool first = kDial && c.stage == stage_t::IDLE;
        noise::key32_t e{};
        if (!hs.next_has_e() || host_.ephemeral(e))
            out = this->make_message(
                msg + (first ? noise::kTrailerBytes : 0), [&](std::span<std::byte> m) {
                    const std::span<std::byte> pt = m.subspan(msg - n - noise::kTagLen, n);
                    if (payload) {
                        pt[0] = static_cast<std::byte>(flags);
                        if (!cred.empty()) std::memcpy(pt.data() + 1, cred.data(), cred.size());
                    }
                    return hs.write(e, pt, m.first(msg)).has_value() &&
                           (!first || noise::seal_first_mac<B>(psk_->k_mac, host_.next_counter(), m,
                                                               held_challenge()));
                });
        noise::wipe(e);
        return out != nullptr;
    }

    /** @brief Initiator: start a handshake: the rekey of a live session, else a link-up with the
     *         peer's key or a first contact without it (RFC-0038 §7.6), its first message left in
     * @p out. */
    void start_attempt(conn_t& c, egress_frame_t*& out) {
        const bool rekey = c.current.live;
        noise::key32_t rs = c.remote;
        const bool ik = rekey || host_.peer_key(address_, rs);
        const std::span<const std::byte> cred =
            rekey ? std::span<const std::byte>{} : host_.node_key().credential();
        if (!draw_hs(c, ik ? noise::pattern_t::IKPSK2 : noise::pattern_t::XXPSK3, rs,
                     held_challenge()) ||
            !write_handshake(c, rekey ? 0 : noise::kFlagFresh, cred, ik, out))
            return fail(c, noise::counter_t::HANDSHAKE_FAILED);
        c.stage = stage_t::AWAIT_SECOND;
        // A first attempt's deadline was armed when the connection opened (§13.8).
        if (rekey) c.ends_at = deadline(c, host_.timing().attempt);
    }

    /** @brief @p c 's deadlines at `now_` (§7, §13.8), the next one into @p sw and a
     *         rekey's first message into @p out .
     *  @return Whether the connection is to close. */
    bool run_deadlines(conn_t& c, sweep_t& sw, egress_frame_t*& out) {
        const noise::timing_t& t = host_.timing();
        if (c.early) c.ends_at += now_;
        c.early = false;
        if (!c.dated) c.born = now_;
        c.dated = c.current.live;
        if (due(aged(c, t.reject_after))) {
            bump(noise::counter_t::EXPIRED);
            doom(c);
        }
        if (due(c.ends_at)) {
            if (!kDial && c.hs != nullptr) bump(noise::counter_t::PENDING_EXPIRED);
            abandon(c);
        }
        if constexpr (kDial)
            if (c.current.live && c.hs == nullptr &&
                (due(aged(c, t.rekey_after)) || c.current.send_nonce >= noise::kRekeyNonce))
                start_attempt(c, out);
        if (c.doomed) return true;
        sw.due(c.ends_at);
        sw.due(aged(c, t.reject_after));
        if (kDial && c.hs == nullptr) sw.due(aged(c, t.rekey_after));
        return false;
    }

    /** @brief When @p c 's session reaches age @p span ; 0 without one, or when @p span is 0. */
    [[nodiscard]] static std::uint64_t aged(const conn_t& c, std::uint64_t span) noexcept {
        return c.dated && span != 0 ? c.born + span : 0;
    }

    /** @brief Whether the deadline @p at has passed; 0 never does. */
    [[nodiscard]] bool due(std::uint64_t at) const noexcept { return at != 0 && now_ >= at; }

    /** @brief `now + span`, 0 (never due) when @p span is 0; armed before any `now`, it counts
     *         from the first one (§13.8). */
    [[nodiscard]] std::uint64_t deadline(conn_t& c, std::uint64_t span) noexcept {
        c.early = !swept_ && span != 0;
        return span == 0 ? 0 : now_ + span;
    }

    /** @brief Dialer: the challenge its connection received; a server's is derived. */
    [[nodiscard]] std::span<const std::byte> held_challenge() const noexcept {
        if constexpr (kDial)
            return side_.challenge;
        else
            return {};
    }

    /** @brief Server: the challenge of the connection @p who in @p out , derived again from the
     *         seed its slot's epoch names (§13.8). */
    [[nodiscard]] bool challenge_for(who_t who, const ws_seal_slot_t& slot,
                                     std::span<std::byte, noise::kChallengeBytes> out) const {
        return noise::derive_challenge<B>(side_.seed[slot.epoch], who.at, who.gen, out);
    }

    /** @brief Dialer: the connection's challenge, the first and only one: start the attempt it
     *         binds. Anything else with the type is out of place (§13.8). */
    std::span<std::byte> on_challenge(conn_t* c, std::span<const std::byte> datagram,
                                      todo_t& todo) {
        if (datagram.size() != noise::kChallengeBytes) return malformed();
        if constexpr (kDial) {
            if (c != nullptr && side_.challenge[0] == std::byte{0}) {
                std::memcpy(side_.challenge.data(), datagram.data(), datagram.size());
                start_attempt(*c, todo.out);
                return {};
            }
        }
        (void)todo;
        return bump_none(noise::counter_t::STALE);
    }

    /**
     * @brief Server, on the driving thread: take generation @p gen as the next id under the
     *        current seed. An id must lie past every one the seed has served, as a serial
     *        distance from the first; when it does not, or a reseed was asked for, a new seed is
     *        drawn first (§13.8).
     * @return False when no seed could be drawn: the connection is then closed unanswered.
     */
    [[nodiscard]] bool take_id(const ws_seal_slot_t& slot, std::uint32_t gen) {
        const std::uint32_t d = gen - side_.base;
        const bool asked = side_.asked.exchange(false, std::memory_order_relaxed);
        if (d > side_.span && !asked && !side_.dry) {
            side_.span = d;
            return true;
        }
        // A failed draw challenges nobody until one succeeds, with no fallback.
        side_.dry = !draw_seed(slot);
        if (side_.dry) return false;
        side_.base = gen;
        side_.span = 0;
        return true;
    }

    /** @brief Server: drop the previous seed, closing first the connections whose challenge it
     *         made, all but @p opening ; then draw the new current one in its place. */
    [[nodiscard]] bool draw_seed(const ws_seal_slot_t& opening) {
        noise::key32_t fresh{};
        if (!host_.ephemeral(fresh)) return noise::wipe(fresh), false;
        const std::uint8_t next = side_.epoch ^ 1U;
        std::size_t closed = 0;
        each([&](ws_seal_slot_t& s) {
            const bool old = &s != &opening && s.bound != 0 && s.epoch == next;
            if (!old) return false;
            const std::lock_guard lock(mu_);
            if (conn_t* const c = conn_of(s)) doom(*c);
            ++closed;
            return true;
        });
        side_.seed[next] = fresh;
        noise::wipe(fresh);
        side_.epoch = next;
        const std::lock_guard lock(mu_);
        ++side_.counts[0];
        side_.counts[1] += closed;
        return true;
    }

    /** @brief Step counter @p c. */
    void bump(noise::counter_t c) noexcept { ++counts_[std::size_t(c)]; }

    /** @brief Step counter @p c and return no frame. */
    std::span<std::byte> bump_none(noise::counter_t c) noexcept {
        bump(c);
        return {};
    }

    /** @brief Count a malformed inbound message and return no frame. */
    std::span<std::byte> malformed() noexcept {
        this->drops_.count_malformed_rx();
        return {};
    }

    /** @brief The per-link half of `revoke` (RFC-0038 §6.10): end every connection whose session,
     *         or whose handshake in flight, is bound to @p key , and close it (§13.6). */
    static std::size_t revoke_step(noise::revocable_link_t& self, const noise::static_key_t& key) {
        noise_ws_link_t& link = static_cast<noise_ws_link_t&>(self);
        link.each([&](ws_seal_slot_t& slot) {
            const std::lock_guard lock(link.mu_);
            conn_t* const c = conn_of(slot);
            if (c == nullptr || !((c->current.live && c->remote == key) ||
                                  (c->hs != nullptr && c->hs->hs.remote_static() == key)))
                return false;
            link.held_refused_ = kDial;
            link.doom(*c);
            return true;
        });
        return 0;  // its handshakes run under its lock: no step is in flight to end
    }

    /** @brief The largest first message this responder accepts: an IKpsk2 one with a credential
     *         at the cap (§13.2). */
    static constexpr std::uint32_t kFirstMessageBound =
        noise::describe(noise::pattern_t::IKPSK2).fixed[0] + noise::kCredentialCap;

    Host& host_;                               /**< @brief The application's seams. */
    const noise::psk_t* psk_ = nullptr;        /**< @brief The key store's PSK, borrowed. */
    mem::block_source_t* state_src_ = nullptr; /**< @brief `memory.state`. */
    std::size_t max_frame_ = 0;                /**< @brief The largest frame inside the binding. */
    bool listed_ = false; /**< @brief On the host's link list: the link is up. */
    /** @brief Guards everything below, and every connection's block. Empty on a
     *         single-executor build. */
    [[no_unique_address]] mutable tr::mutex_t mu_;
    bool swept_ = false;         /**< @brief A sweep has given `now_`. */
    bool held_refused_ = false;  /**< @brief Dialer: refused by the verifier, or revoked. */
    std::uint64_t now_ = 0;      /**< @brief The last `now` @ref sweep was given. */
    std::uint64_t address_ = 0;  /**< @brief Dialer: the peer, as `peer_key` is asked. */
    noise::subject_t subject_{}; /**< @brief Dialer: the peer's subject. */
    /** @brief A server's seeds and id span, or a dialer's challenge (§13.8). */
    std::conditional_t<kDial, dialer_side_t, server_side_t> side_{};
    /** @brief The counters, indexed by @ref tr::net::noise::counter_t. */
    std::array<std::size_t, std::size_t(noise::counter_t::COUNT)> counts_{};
};

}  // namespace tr::net
