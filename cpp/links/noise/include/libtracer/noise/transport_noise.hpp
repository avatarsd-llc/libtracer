/**
 * @file
 * @brief The Noise link of reference/23 as RFC-0038 amends it: frames travel inside a Noise
 *        session over a datagram carrier, keyed by an `XXpsk3` first contact or an `IKpsk2`
 *        link-up between two devices, each peer verified on its own static key (#3336).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * This is the link half of the binding, built on the crypto half in `security_noise.hpp`: the
 * slots, the initiator counter and the responder's mark, the first-message MAC, the verifier
 * call, the replay window, the key phase, the `now` deadlines, `revoke` and the `:stats`
 * counters. The router sees an ordinary @ref tr::net::transport_t; the frames it sends and
 * receives are byte-identical to the frames the carrier would carry without the binding.
 *
 * @section noise_link_shape The shape
 *
 * `noise_link_t<B, Host, Carrier>` owns its carrier (a @ref tr::net::udp_transport_t on a host)
 * and takes three compile-time choices:
 *
 *  - `B`, the crypto backend (`tr::net::noise::default_crypto_t`, `LIBTRACER_NOISE_CRYPTO`);
 *  - `Host`, the application's seams (@ref tr::net::noise::link_host): the key store that
 *    resolves the PSK reference, the node's static key, the peer key for an IK link-up, the
 *    random source the ephemeral keys come from, the initiator counter, the verifier and the
 *    list `revoke` walks. The library has no key, no entropy, no clock and no peer store of its
 *    own;
 *  - `Carrier`, the datagram link underneath (@ref tr::net::noise::datagram_carrier).
 *
 * A build that names no backend compiles none of this.
 *
 * @section noise_link_patterns Which pattern
 *
 * An initiator whose host hands it the peer's static key for this peer address
 * (`Host::peer_key`) links up with IKpsk2; one without makes an XXpsk3 first contact. A rekey is
 * always IKpsk2, with the static keys of the session it replaces and no credential (RFC-0038
 * §6.7). There is no automatic downgrade: an IKpsk2 attempt that never completes is not retried
 * as a first contact (§7.6). A responder accepts both. Each side asks the verifier once per
 * handshake, where the remote static key is proven (§6.6); a rekey asks nothing, and the subject
 * carries over.
 *
 * @section noise_link_time Time
 *
 * The link reads no clock and arms no timer (reference/23 §7). Every deadline is checked when
 * the application's clock reaches the link through @ref tr::net::noise_link_t::sweep (directly,
 * or through the node's @ref tr::net::transport_vertex_t::sweep), and `sweep` answers the next
 * deadline. A deadline configured as 0 is never due; without `sweep` calls nothing expires by
 * time and nothing is retransmitted.
 *
 * @section noise_link_rtt One request and its reply
 *
 * A send on a link with no session fails at once, counted in `dropped_tx`, and on the DIAL side
 * it starts a handshake (a demand; @ref tr::net::noise_link_t::dial demands without a frame).
 * After the last handshake message the initiator confirms at once on the new session (an empty
 * transport message), and holds it unacknowledged: @ref tr::net::noise_link_t::link_up reports
 * it, and a request sent then goes on it. The responder's first message on it is the
 * acknowledgement, after which the link reports `UP`. While the session stays unacknowledged,
 * each retry deadline `sweep` passes sends the stored third message of a first contact and an
 * empty confirmation again.
 *
 * @section noise_link_memory Memory
 *
 * At rest a link holds ONE block drawn from its `memory.state` when it is built: one session,
 * the remote static key and the subject (RFC-0038 §10.2). The PSK and its MAC key are the key
 * store's (@ref tr::net::noise::psk_t), borrowed by pointer; the static key pair is the node's. A
 * handshake draws a second block, the handshake slot, sized to its own messages: the handshake
 * state over its own copy of the PSK (a step runs with the link's lock released, so it never
 * borrows the key store's), the session it makes until it is promoted, and the messages it
 * keeps for retransmission. The responder draws it only after a
 * first message's MAC and counter passed, so a first message under a wrong PSK, or a replay, costs
 * two HMACs, no public-key work and no memory (RFC-0038 §7.2). The slot is returned when the
 * session it made is promoted, or when the handshake ends otherwise (RFC-0038 §8, §10.2). A
 * transport message, and a handshake payload with its credential, is decrypted in place in the
 * carrier's receive buffer. A send draws one block of `frame + 25` bytes from `memory.io`, seals
 * into it and returns it; an exhausted store drops the frame, counted in `dropped_tx`.
 *
 * @section noise_link_refused Held refused
 *
 * A DIAL link whose verifier refuses the responder, or whose peer was revoked, ends the attempt
 * and is held refused (RFC-0038 §6.6): `DORMANT`, starting no attempt on a retry deadline, for a
 * demand or for a send, until the application calls @ref tr::net::noise_link_t::release_refused.
 *
 * @section noise_link_revoke Revoke
 *
 * Every link is on its host's @ref tr::net::noise::link_list_t from construction to
 * destruction. @ref tr::net::noise::link_list_t::revoke walks it and ends, on every link whose
 * held remote static key (or the key a handshake in flight has already proven) is the revoked
 * one, every session and the handshake slot, under that link's lock (RFC-0038 §6.10). A
 * handshake step whose Diffie-Hellman or verifier call is running, with the lock released,
 * when `revoke` reaches its link ends whatever its key and publishes nothing; it does not hold a
 * DIAL link refused, and its module counts it (@ref tr::net::noise::link_list_t::steps_cancelled).
 * `revoke` leaves the ended session's public key and subject in place until a promotion
 * replaces them: no accessor answers them without a live session. The
 * receive path decrypts under the same lock, so no frame of a revoked key is decrypted after
 * `revoke` returns; a frame decrypted before it may still be delivered, since no lock is held
 * across delivery to the router (maintainer decision 2026-12-25, recorded on #3336). The next
 * handshake from the key is refused by the verifier, which the policy changes before it calls
 * `revoke`; the binding keeps no deny list.
 *
 * @section noise_link_mark The counter and the mark across reboots
 *
 * Both survive a reboot only through the application (reference/23 §4). The initiator's
 * `next_counter()` is a wall clock or a monotonic counter that survives reboots, or else a
 * @ref tr::net::noise::boot_counter_t over a boot counter the application persists. The
 * responder's mark lives in RAM unless `Host` is a @ref tr::net::noise::mark_store, a
 * compile-time choice: the link then restores the mark when it is built and persists it at
 * each change. @ref tr::net::noise_link_t::clear_mark clears it, and
 * @ref tr::net::noise_link_t::replace_psk resets it to 0 with the new key. The counter travels
 * in clear, authenticated by the first-message MAC (RFC-0038 §9.1).
 *
 * @section noise_link_rekey Rekey and the session boundary
 *
 * A rekey is a new handshake that only the initiator starts: at `rekey_after`, at a send nonce
 * of 2^60, or on @ref tr::net::noise_link_t::rekey. The link stays `UP` throughout; the new
 * session waits in the handshake slot. Once its confirmation is out the initiator sends on the
 * new session, and the responder switches on the first message of it, so in order nothing is
 * lost. No previous session is kept once it is replaced: a message under the old keys arriving
 * after the switch is stale, which reference/23 §6 allows, and the link holds one session at
 * rest. An initiator that abandons an unacknowledged rekey also drops its current session. A
 * session boundary (reference/23 §10: a session discarded with no
 * replacement, or a session whose peer started fresh becoming current) fires the link-down
 * notifier before any frame of the new session is delivered; a routine rekey fires nothing.
 */
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/config_reader.hpp"
#include "libtracer/core/grammar.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/link_kind.hpp"
#include "libtracer/core/pair.hpp"
#include "libtracer/core/park.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/noise/security_noise.hpp"
#include "libtracer/noise/verifier.hpp"

#ifndef LIBTRACER_NOISE_CREDENTIAL_CAP
/** @brief The default receive cap `C` on a credential (RFC-0038 §6.5): 256, NARROW's. */
#define LIBTRACER_NOISE_CREDENTIAL_CAP 256
#endif

namespace tr::net {

namespace noise {

/**
 * @brief The receive cap `C`: the largest credential a handshake message may carry to this
 *        node (RFC-0038 §6.5), a compile-time choice. A NARROW build keeps 256, a MID or WIDE
 *        build sets `LIBTRACER_NOISE_CREDENTIAL_CAP` to 512.
 */
inline constexpr std::size_t kCredentialCap = LIBTRACER_NOISE_CREDENTIAL_CAP;
static_assert(kCredentialCap <= kMaxCredentialBytes, "C is at most 512 (RFC-0038 §6.5)");

/**
 * @brief The deadlines of reference/23 §7: one immutable set that every link of a host shares
 *        (the host's `timing()` seam), so no link keeps a copy. Each is in the units of the
 *        `now` the application passes to @ref tr::net::noise_link_t::sweep; 0 is never due.
 *
 * Compile-time by default: a host that returns a `static constexpr` set lets the build fold
 * every span into the code that reads it. A host that returns a member of its own sets it
 * before it builds its first link and leaves it unchanged while any link lives.
 */
struct timing_t {
    /** @brief Initiator: the first retry interval; it doubles on each retry up to
     *         @ref retry_cap. */
    std::uint64_t retry = 0;
    /** @brief Initiator: the largest retry interval; one below @ref retry (0 included) keeps
     *         every interval at @ref retry. */
    std::uint64_t retry_cap = 0;
    /** @brief Initiator: the attempt deadline, from the attempt's start (§7). */
    std::uint64_t attempt = 0;
    /** @brief Responder: how long a handshake waits for its third message and its pending
     *         session for its confirmation, from the first message. */
    std::uint64_t pending_expiry = 0;
    /** @brief Initiator: the current session's age at which a rekey starts (§6, §7). */
    std::uint64_t rekey_after = 0;
    /** @brief Both: the current session's age at which it is discarded and the link goes down. */
    std::uint64_t reject_after = 0;
};

/**
 * @brief The application's seams a Noise link calls (reference/23 §2, §4; RFC-0038 §6.6,
 *        §6.9, §7.6): a compile-time policy, so the link pays no indirect call for any of them.
 *
 *  - `psk(ref)` resolves the PSK reference to the key store's @ref tr::net::noise::psk_t (the
 *    PSK and its `K_mac`), null when the store has no such key. Called when the link is built and
 *    on @ref tr::net::noise_link_t::replace_psk. The link borrows it: the key store keeps it at
 *    a stable address while a link names it, so no link holds a PSK or a MAC key of its own. The
 *    key bytes never come from the wire.
 *  - `node_key()` is the node's static key and the credential it presents
 *    (@ref tr::net::noise::node_key_t): one per node, outliving every link.
 *  - `peer_key(peer_address, out)` writes the responder's static key, in X25519 form, for the
 *    carrier's configured peer address, when the application holds one; false when it does not.
 *    Called by an initiator as it starts an attempt that is not a rekey: true makes it IKpsk2,
 *    false an XXpsk3 first contact (RFC-0038 §7.6). Where the key came from is the
 *    application's business; the library keeps none beyond its session's.
 *  - `verify(static_key, credential)` and `link_list()` are the verifier seam
 *    (@ref tr::net::noise::identity_host, #1994): the policy's subject or refusal, and the list
 *    `revoke` walks. `credential` is borrowed for the call: it is the decrypted payload in the
 *    carrier's receive buffer. Every Noise link carries identity, so a host without them does
 *    not compile: there is no default policy and no open fallback (RFC-0038 §6.9, "a link
 *    configured for this binding MUST have a policy").
 *  - `ephemeral(out)` writes 32 bytes from a cryptographic random source: one fresh ephemeral
 *    private key per call, never reused. False when the source fails, and the handshake step is
 *    then not taken.
 *  - `next_counter()` is the initiator counter: strictly increasing across every attempt an
 *    initiator makes under one PSK, rekeys included, the first at least 1 (reference/23 §4).
 *  - `timing()` is the deadlines every link of this host runs on (@ref tr::net::noise::timing_t):
 *    one set for the module, read where a deadline is armed, never copied into a link.
 *
 * `verify`, `ephemeral` and `next_counter` are called with the link's lock released, from the
 * handshake step that needs them, on an application thread or on the carrier's receive thread:
 * per link serial, across links concurrent. A link runs at most one step at a time (a step is
 * claimed under the lock, and no other is claimed until it is published, #3600), so one link
 * never makes two of these calls at once; two links of one host may. The other seams are called
 * under the link's lock, and may overlap a step's call on the same link. A host shared by
 * several links serialises itself.
 */
template <class H, class B>
concept link_host =
    identity_host<H> && requires(H& h, std::string_view ref, key32_t& key, std::uint64_t addr) {
        { h.psk(ref) } -> std::same_as<const psk_t*>;
        { h.node_key() } -> std::convertible_to<const node_key_t<B>&>;
        { h.peer_key(addr, key) } -> std::same_as<bool>;
        { h.ephemeral(key) } -> std::same_as<bool>;
        { h.next_counter() } -> std::same_as<std::uint64_t>;
        { std::as_const(h).timing() } -> std::convertible_to<const timing_t&>;
    };

/**
 * @brief A host that keeps a responder's mark across reboots (reference/23 §4): two more
 *        seams, detected at compile time. A host without them keeps the mark in RAM only.
 *
 *  - `restore_mark(ref)` answers the mark last persisted for the PSK named `ref`, 0 when none.
 *    Called once, when a LISTEN link is built.
 *  - `persist_mark(ref, mark)` stores it and answers whether the write succeeded. Called each
 *    time the mark changes: once per accepted first message (after its PSK tag verified, before
 *    the answer is sent, so a peer without the PSK causes no write), and with 0 on
 *    @ref tr::net::noise_link_t::clear_mark and @ref tr::net::noise_link_t::replace_psk.
 *    A write that fails refuses the message: it is counted in `noise_handshake_failed` and
 *    answered by nothing (reference/23 §9). The mark in RAM still rises, so the message is not
 *    admitted later either; the initiator's next attempt, with a higher counter, writes again.
 *
 * Both are called under the link's lock. A link of such a host keeps its `psk_ref` view, so
 * the string must outlive the link. A key store that replaces a key while no link holds it
 * clears that key's persisted mark too: the mark is only meaningful under the PSK it was
 * accepted with.
 */
template <class H>
concept mark_store = requires(H& h, std::string_view ref, std::uint64_t mark) {
    { h.restore_mark(ref) } -> std::same_as<std::uint64_t>;
    { h.persist_mark(ref, mark) } -> std::same_as<bool>;
};

/**
 * @brief An initiator counter for a node with no clock that survives its reboots
 *        (reference/23 §4): a persisted boot counter as the high half and an attempt counter
 *        in RAM as the low half.
 *
 * The application raises @ref boot and persists it once per boot, before the first attempt
 * (one write per boot), and returns @ref next from its `next_counter()`. Counters then rise
 * across reboots under one PSK without a write per attempt. If that write fails, the
 * application makes no handshake attempt this boot: a boot number that was not persisted can
 * be handed out again after the next reboot, and its counters would repeat.
 */
struct boot_counter_t {
    std::uint32_t boot = 0;    /**< @brief This boot's number, persisted by the application. */
    std::uint32_t attempt = 0; /**< @brief The attempts made this boot. */

    /** @brief The next counter, `boot << 32 | attempt`; 0, which every mark refuses, once this
     *         boot's 2^32 - 1 attempts are spent. */
    [[nodiscard]] constexpr std::uint64_t next() noexcept {
        if (attempt == UINT32_MAX) return 0;
        return (std::uint64_t{boot} << 32) | ++attempt;
    }
};

/**
 * @brief The datagram link a Noise link runs over (reference/23 §Terms, the carrier).
 *
 * One datagram is delivered OWNING to the rope receiver, as one host window of a segment the
 * carrier drew from its own receive memory and holds no other reference to; the Noise link
 * decrypts it in place (§8) and hands its frame up as a window of the same segment (#3563):
 * @ref tr::net::udp_transport_t states that contract. Addresses are opaque packed values, 0
 * meaning none: `inbound_source()` is the in-flight datagram's source (valid in the
 * callback), `peer_address()` the configured peer a DIAL link sends to, and `send_to` sends
 * one datagram to a given address, so the Noise link, not the carrier, decides where a
 * session's traffic goes (§4 "Peer address"). `effective_max_frame()` is the largest datagram
 * the carrier accepts. The carrier delivers on one receive thread, one datagram at a time; a
 * delivery re-entered on that thread from inside the callback is the only nesting, and the link
 * restores the outer frame's subject when it returns.
 */
template <class C>
concept datagram_carrier =
    std::derived_from<C, transport_t> &&
    requires(C& c, const C& cc, std::uint64_t a, std::span<const std::span<const std::byte>> iov) {
        { cc.ok() } -> std::convertible_to<bool>;
        { cc.effective_max_frame() } -> std::convertible_to<std::size_t>;
        { cc.inbound_source() } -> std::same_as<std::uint64_t>;
        { cc.peer_address() } -> std::same_as<std::uint64_t>;
        c.send_to(a, iov);
    };

/**
 * @brief A Noise link's counters: reference/23 §11's nouns, in that order, then RFC-0038
 *        §11.2's `noise_identity_refused`. The two universal ones it adds to its carrier's
 *        (`malformed_rx`, `dropped_tx`) are kept in its @ref tr::net::drop_tally_t instead (#2482).
 */
enum class counter_t : std::uint8_t {
    HANDSHAKE_FAILED,   /**< @brief `noise_handshake_failed`: a MAC, tag, flags or all-zero DH. */
    HANDSHAKE_REPLAYED, /**< @brief `noise_handshake_replayed`: a counter not above the mark. */
    PENDING_SUPERSEDED, /**< @brief `noise_pending_superseded`: a newer first message won. */
    PENDING_EXPIRED,    /**< @brief `noise_pending_expired`: a pending session timed out. */
    RETRANSMITS,        /**< @brief `noise_retransmits`: a handshake message resent or repeated. */
    DECRYPT_FAILED,     /**< @brief `noise_decrypt_failed`: a transport tag failed. */
    REPLAYED,           /**< @brief `noise_replayed`: refused by the replay window. */
    STALE,              /**< @brief `noise_stale`: well formed, for state this side lacks. */
    EXPIRED,            /**< @brief `noise_expired`: a session discarded by age or nonce limit. */
    OVERSIZE,           /**< @brief `noise_oversize`: a frame above `max_frame`, refused at send. */
    IDENTITY_REFUSED,   /**< @brief `noise_identity_refused`: the verifier refused the peer. */
    COUNT,              /**< @brief The number of counters. */
};

/** @brief The `:stats.link.<child>` noun of each @ref counter_t value. */
inline constexpr std::array<std::string_view, std::size_t(counter_t::COUNT)> kCounterNouns = {
    "noise_handshake_failed",
    "noise_handshake_replayed",
    "noise_pending_superseded",
    "noise_pending_expired",
    "noise_retransmits",
    "noise_decrypt_failed",
    "noise_replayed",
    "noise_stale",
    "noise_expired",
    "noise_oversize",
    "noise_identity_refused",
};

/**
 * @brief The deadline SPEC keys #3412 removed: the deadlines are the host's
 *        (@ref tr::net::noise::timing_t). @ref tr::net::noise_transport_factory refuses a SPEC
 *        that carries one, under any value type, rather than build it on deadlines it did not
 *        ask for.
 */
inline constexpr std::array<std::string_view, 6> kRemovedDeadlineKeys = {  // config-keys: refused
    "retry", "retry_cap", "attempt", "pending_expiry", "rekey_after", "reject_after"};

/** @brief The replay window's width `W`: one word (reference/23 §5 requires at least 64). */
inline constexpr std::uint64_t kReplayWindow = 64;

/** @brief The send nonce at which an initiator starts a rekey (reference/23 §5). */
inline constexpr std::uint64_t kRekeyNonce = std::uint64_t{1} << 60;

/**
 * @brief One session: its two transport keys, the send nonce, the replay window and the
 *        address its traffic goes to (reference/23 §Terms, §5).
 */
template <crypto_backend B>
struct session_t {
    transport_cipher_t<B> cipher{}; /**< @brief The two directions' keys. */
    std::uint64_t send_nonce = 0;   /**< @brief The next nonce to seal under. */
    std::uint64_t highest = 0;      /**< @brief The highest nonce accepted, once @ref any holds. */
    std::uint64_t seen = 0;         /**< @brief Bit `i` marks nonce `highest - i` accepted. */
    std::uint8_t phase = 0;         /**< @brief The key phase, 0 or 1. */
    bool live = false;              /**< @brief The slot holds a session. */
    bool any = false;               /**< @brief A transport message has been accepted. */

    /** @brief Whether nonce @p n is refused before any decryption (§5 step 3). */
    [[nodiscard]] bool replay_refused(std::uint64_t n) const noexcept {
        if (!any || n > highest) return false;
        const std::uint64_t d = highest - n;
        return d >= kReplayWindow || ((seen >> d) & 1U) != 0;
    }

    /** @brief Record nonce @p n as accepted, once its tag has verified (§5 step 5). */
    void accept(std::uint64_t n) noexcept {
        if (any && n <= highest) {
            seen |= std::uint64_t{1} << (highest - n);
            return;
        }
        const std::uint64_t shift = any ? n - highest : kReplayWindow;
        seen = shift >= kReplayWindow ? 1U : (seen << shift) | 1U;
        highest = n;
        any = true;
    }

    /** @brief Start a fresh session in phase @p p; the keys are set apart. */
    void arm(std::uint8_t p) noexcept {
        send_nonce = highest = seen = 0;
        any = false;
        phase = p;
        live = true;
    }

    /** @brief Discard the session: its keys are dropped and the slot is empty. */
    void discard() {
        cipher.clear();
        live = false;
    }
};

}  // namespace noise

/**
 * @brief A Noise link's kind-private config (the lean rule: none of it is in the shared
 *        connection settings), read while the link is built. The deadlines are not here: they
 *        are the host's, one set for every link of it (@ref tr::net::noise::timing_t).
 */
struct noise_config_t {
    /** @brief The PSK's key-store name, resolved through `Host::psk` while the link is built;
     *         borrowed for the constructor only, unless `Host` is a
     *         @ref tr::net::noise::mark_store. The key itself is never config. */
    std::string_view psk_ref{};
    /** @brief The largest Tracer frame (the universal `max_frame` key): 0 means the carrier's
     *         datagram bound less 25. The link's datagram bound is `max_frame + 25`; over IPv4 a
     *         frame is at most 65482 bytes (reference/23 §3). */
    std::size_t max_frame = 0;
    /** @brief `state`: the block at rest, drawn once at build, and each handshake slot.
     *         `io`: one seal block per send. */
    link_memory_t memory{};
};

/** @brief The test-only door @ref noise_link_t befriends: a nonce limit is unreachable by
 *         sending, and a session's subject is fixed. Declared here, defined only by a test. */
struct noise_link_test_door_t;

/**
 * @brief A Noise link (reference/23, RFC-0038) over a datagram carrier it owns.
 *
 * DIAL is the initiator and LISTEN the responder; they never swap. See the file comment for the
 * patterns, the request/reply flow, the memory, held refused and `revoke`.
 *
 * @tparam B       The crypto backend.
 * @tparam Host    The application's seams (@ref tr::net::noise::link_host).
 * @tparam Carrier The datagram link underneath (@ref tr::net::noise::datagram_carrier).
 *
 * @note Thread-safety: the carrier's receive thread, senders, `sweep` and `revoke` may run
 *       concurrently. One lock guards the session state; a datagram is decrypted under it. A
 *       frame is delivered with the lock released, so a receiver may send (an echo, a reply)
 *       from inside its callback. The lock is one 4-byte word (`%tr::park_lock_t`): a contended
 *       locker sleeps on the park table, and the link holds no RTOS semaphore of its own. On a
 *       single-executor build (`%tr::kSingleExecutor`, `%tr::inline_sync_t`) it is an empty type
 *       and the link holds no byte of it.
 *
 * @note The lock has no priority inheritance, so it is held for bounded steps only (#3600). No
 *       Diffie-Hellman, no ephemeral draw and no verifier call runs under it: a handshake step
 *       claims the slot under the lock, runs its X25519, its credential check and its split
 *       with the lock released, and publishes the result under it in one place. The longest
 *       hold is one AEAD over the largest frame (`%tr::net::noise::kMaxFrameBytes`, 65,519 B), a
 * send's seal or a receive's open; a handshake message costs the lock only its MAC or hash and the
 * slot's bookkeeping. These also run under it, at their own cost: the host's `psk`, `peer_key`,
 * `timing` and mark store (`persist_mark`), the state source's `try_alloc` and `release`, and the
 *       carrier's `send_to`. A sender that arrives while a handshake step runs does not
 *       wait for it: with no session its frame is dropped (`dropped_tx`) and counts as a
 *       demand, and during a rekey it goes out on the current session.
 */
template <noise::crypto_backend B, class Host, noise::datagram_carrier Carrier>
    requires noise::link_host<Host, B>
class noise_link_t final : public transport_t, private noise::revocable_link_t {
    static_assert(
        noise::mark_store<Host> ||
            !(
                requires(Host& h, std::string_view r) { h.restore_mark(r); } ||
                requires(Host& h, std::string_view r, std::uint64_t m) { h.persist_mark(r, m); }),
        "a host that restores or persists the mark needs both seams: restore_mark returning "
        "std::uint64_t and persist_mark returning bool (noise::mark_store)");

   public:
    /**
     * @brief Build the link: draw its state from `config.memory.state`, resolve its PSK and
     *        compute its MAC key, build the carrier from @p carrier_args, and join the host's
     *        link list.
     *
     * Any failure leaves the link inert (@ref ok false): a carrier that did not come up or whose
     * datagram bound is below the largest handshake message this side accepts (§3), an exhausted
     * state store, an unknown PSK reference, a node static key not installed, or a backend that
     * cannot start.
     *
     * @param role DIAL initiates, LISTEN answers.
     * @param host Must outlive the link.
     */
    template <class... A>
    noise_link_t(conn_role_t role, Host& host, const noise_config_t& config, A&&... carrier_args)
        : role_(role),
          host_(host),
          state_src_(&config.memory.state_or_default()),
          io_src_(&config.memory.io_or_default()) {
        set_egress_source(*io_src_);  // the base's own draws too (#3602)
        if (!B::init() || !host_.node_key().installed()) return;
        void* const p = state_src_->try_alloc(sizeof(state_t), alignof(state_t));
        if (p == nullptr) return;
        st_ = new (p) state_t{};
        psk_ = host_.psk(config.psk_ref);
        const bool keyed = psk_ != nullptr;
        carrier_.emplace(std::forward<A>(carrier_args)...);
        const std::size_t bound = carrier_->effective_max_frame();
        max_frame_ = std::min({config.max_frame == 0 ? noise::kMaxFrameBytes : config.max_frame,
                               noise::kMaxFrameBytes, bound - std::min(bound, kOverhead)});
        if (!keyed || !carrier_->ok() || bound < kLargestHandshake) {
            release_state();
            return;
        }
        if constexpr (noise::mark_store<Host>) {
            ref_ = config.psk_ref;
            if (role_ == conn_role_t::LISTEN) mark_ = host_.restore_mark(ref_);
        }
        this->join(host_.link_list(), &revoke_step);
        carrier_->set_rope_receiver(&on_carrier, this);
    }

    noise_link_t(const noise_link_t&) = delete;
    noise_link_t& operator=(const noise_link_t&) = delete;

    /** @brief Leave the link list, stop the carrier (joining its receive thread), then free the
     *         state. */
    ~noise_link_t() {
        this->leave(host_.link_list());  // nothing to do for one that never joined
        carrier_.reset();
        const std::lock_guard lock(mu_);
        release_hs();
        release_state();
    }

    /** @brief The bytes a link holds at rest from `memory.state`, for a build that pins its
     *         per-link RAM (RFC-0038 §10.2). */
    [[nodiscard]] static constexpr std::size_t state_bytes() noexcept { return sizeof(state_t); }

    /** @brief True when the link came up: its state, its PSK, its static key and its carrier. */
    [[nodiscard]] bool ok() const noexcept { return st_ != nullptr; }
    /** @brief The carrier, for its own accessors (a UDP carrier's `local_port`). */
    [[nodiscard]] Carrier& carrier() noexcept { return *carrier_; }
    /** @brief The carrier, read-only. */
    [[nodiscard]] const Carrier& carrier() const noexcept { return *carrier_; }
    /** @brief The largest frame a send accepts; a larger one is refused (`noise_oversize`). */
    [[nodiscard]] std::size_t max_frame() const noexcept { return max_frame_; }

    /** @brief Seal and send one frame, as one transport message (§3). */
    void send(std::span<const std::byte> frame) override {
        const std::span<const std::byte> one[1] = {frame};
        send(std::span<const std::span<const std::byte>>(one));
    }

    /**
     * @brief Seal and send the gathered spans as one frame, as one transport message.
     *
     * Best effort, like every link: a frame above @ref max_frame is refused (`noise_oversize`);
     * an empty one (an empty plaintext is the protocol's own message, reference/23 §3), one
     * sent with no session, or one with an exhausted `memory.io`, is dropped (`dropped_tx`).
     * With no session on the DIAL side the send is also a demand: it starts a handshake.
     */
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::size_t len = 0;
        for (const std::span<const std::byte> s : iov) len += s.size();
        if (len > max_frame_) return bump_locked(noise::counter_t::OVERSIZE);
        if (len == 0) return drops_.count_dropped_tx();
        const std::size_t bytes = len + kOverhead;
        auto* const buf = static_cast<std::byte*>(io_src_->try_alloc(bytes, alignof(std::byte)));
        if (buf == nullptr) return drops_.count_dropped_tx();
        // One span seals straight from the caller's bytes; a gather is copied in first and
        // sealed in place, so either way the frame is read once.
        const std::span<const std::byte> frame = iov.size() == 1 ? iov[0] : gather(iov, buf, len);
        std::uint64_t to = 0;
        edges_t edges;
        {
            const std::lock_guard lock(mu_);
            to = seal(frame, std::span<std::byte>(buf, bytes));
            edges = take_edges();
        }
        if (to != 0) send_datagram(to, std::span<const std::byte>(buf, bytes));
        io_src_->release(buf, bytes, alignof(std::byte));
        fire(edges);
    }

    /**
     * @brief Demand the link without a frame: on the DIAL side, start a handshake if there is
     *        no session, none is in flight and the link is not held refused. A no-op on LISTEN.
     */
    void dial() {
        edges_t edges;
        {
            const std::lock_guard lock(mu_);
            demand();
            edges = take_edges();
        }
        fire(edges);  // runs the attempt's first step, with the lock released
    }

    /**
     * @brief Ask for a rekey now (reference/23 §6): a no-op on LISTEN, with no session to
     *        replace, or while a handshake is in flight.
     */
    void rekey() {
        edges_t edges;
        {
            const std::lock_guard lock(mu_);
            if (rekey_startable()) start_attempt();
            edges = take_edges();
        }
        fire(edges);
    }

    /**
     * @brief Release a DIAL link held refused (RFC-0038 §6.6), typically after the application
     *        supplied a different peer key or decided to make a first contact. It starts no
     *        attempt itself: the next demand does.
     */
    void release_refused() {
        const std::lock_guard lock(mu_);
        held_refused_ = false;
    }

    /** @brief Whether the link is held refused (RFC-0038 §6.6). */
    [[nodiscard]] bool held_refused() const {
        const std::lock_guard lock(mu_);
        return held_refused_;
    }

    /** @brief The current session's remote static key, if the link has a session. */
    [[nodiscard]] std::optional<noise::key32_t> remote_static() const {
        const std::lock_guard lock(mu_);
        if (st_ == nullptr || !st_->current.live) return std::nullopt;
        return st_->remote;
    }

    /**
     * @brief Responder: clear the mark to 0 (reference/23 §4), persisting it through a
     *        @ref tr::net::noise::mark_store host. A no-op on DIAL.
     *
     * This admits an initiator that restarted its counter, such as a replacement for one that
     * lost it. It also lets every first message recorded under this PSK through the counter
     * check again, each at most once and in increasing counter order. An initiator whose
     * counter is below one used earlier under this PSK is recovered by @ref replace_psk.
     * @return False when a mark store's write fails; the mark in RAM is 0 regardless.
     */
    [[nodiscard]] bool clear_mark() {
        const std::lock_guard lock(mu_);
        return set_mark(0);
    }

    /**
     * @brief Replace the link's PSK with the key named @p ref, and on LISTEN reset the mark
     *        to 0 (reference/23 §4: a counter is only meaningful under its PSK).
     *
     * The next first message is written or checked under the new key, and a session's next
     * rekey needs it on both sides (RFC-0038 §7.3). A session keeps the keys it began with; a
     * handshake in flight is abandoned, so no link borrows the old key after this returns. False,
     * with nothing changed, when the link is inert or the key store has no such key. Also false
     * when a mark store's write of the reset mark fails: the new key is then in place and the mark
     * in RAM is 0, and
     * @ref clear_mark retries the write. A handshake step running when this is called publishes
     * nothing; it used its own copy of the old key, wiped with its slot.
     * @param ref Borrowed for the call only, unless `Host` is a @ref tr::net::noise::mark_store.
     */
    [[nodiscard]] bool replace_psk(std::string_view ref) {
        edges_t edges;
        bool written = false;
        {
            const std::lock_guard lock(mu_);
            const noise::psk_t* const psk = st_ != nullptr ? host_.psk(ref) : nullptr;
            if (psk == nullptr) return false;
            // A handshake in flight borrows the old key: it ends here, and the next attempt
            // runs under the new one, so the key store may release the old key once this
            // returns.
            abandon();
            psk_ = psk;
            if constexpr (noise::mark_store<Host>) ref_ = ref;
            written = set_mark(0);
            edges = take_edges();
        }
        fire(edges);
        return written;
    }

    /**
     * @brief Run every deadline that @p now has passed, and answer the next (reference/23 §7).
     *
     * Retransmits a first message, resends a first contact's third message and an empty
     * confirmation on a session still unacknowledged at its retry deadline, ends an attempt at
     * its deadline, or expires a responder's handshake or pending session; starts a rekey at
     * `rekey_after`, and discards a session at `reject_after`.
     * A session's own deadlines count from the first sweep that sees it current, and a handshake
     * started before the first sweep counts its deadlines from that sweep's @p now.
     * @param now      The application's monotonic clock, in the config's units.
     * @param deadline Unused: every Noise window is its own configured span (§7).
     * @return The next armed deadline, 0 when none is: call again by then.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline) override {
        (void)deadline;
        edges_t edges;
        {
            const std::lock_guard lock(mu_);
            // A deadline armed before the first sweep counted from 0, the `now` no sweep had
            // given yet: it counts from this first one instead (#2736).
            const bool first_sweep = !swept_;
            swept_ = true;
            if (first_sweep)
                for (std::uint64_t* const t : {&retry_at_, &ends_at_}) *t += *t != 0 ? now : 0;
            now_ = now;
            if (st_ != nullptr) run_deadlines();
            edges = take_edges();
        }
        fire(edges);  // a rekey this sweep started runs its first step here, unlocked
        // The next deadline is read after that step, so it includes the attempt it armed.
        sweep_t sw;
        const std::lock_guard lock(mu_);
        // A due rekey with a handshake in flight waits for that handshake's own deadlines.
        const std::uint64_t rekey = rekey_startable() ? aged(host_.timing().rekey_after) : 0;
        for (const std::uint64_t t :
             {retry_at_, ends_at_, rekey, aged(host_.timing().reject_after)})
            sw.due(t);
        return sw.next;
    }

    /** @brief The connection's RFC-0014 liveness (reference/23 §10). A link that did not come
     *         up (@ref ok false) answers `BIND_FAILED` in either role: for a DIAL link that is
     *         this accessor's own diagnostic, outside §10, since an inert link never becomes a
     *         connection vertex and publishes no state. */
    [[nodiscard]] link_state_t state() const {
        const std::lock_guard lock(mu_);
        return state_locked();
    }

    /** @brief True while a send is admitted: the link holds a session. */
    [[nodiscard]] bool link_up() const noexcept override {
        const std::lock_guard lock(mu_);
        return sending_session() != nullptr;
    }

    /** @brief The one far side: every frame this link delivers is its verified peer's. */
    [[nodiscard]] peer_handle_t inbound_peer() const noexcept override { return kSolePeerHandle; }

    /** @brief The verified subject of @p peer (RFC-0038 §6.9): the verifier's token, held from
     *         acceptance until the link's last session ends; empty for an earlier peer. */
    [[nodiscard]] std::string_view peer_subject(peer_handle_t peer,
                                                std::span<char> scratch) const override {
        // The subject captured with the delivering frame, under the lock it was decrypted
        // under, so the frame is judged under the subject it arrived with whatever the link's
        // state is by the time the terminus asks. Valid on the terms of inbound_peer: inside the
        // receive callback, on its thread.
        if (!peer.valid() || delivering_ == nullptr) return {};
        const std::string_view v = delivering_->view();
        if (scratch.size() < v.size()) return {};
        std::copy(v.begin(), v.end(), scratch.begin());
        return {scratch.data(), v.size()};
    }

    /** @brief The carrier's three counters, plus what this link drops itself (its tally). */
    [[nodiscard]] transport_drop_stats_t drop_stats() const noexcept override {
        transport_drop_stats_t d = carrier_ ? carrier_->drop_stats() : transport_drop_stats_t{};
        const transport_drop_stats_t own = drops_.snapshot();
        d.malformed_rx += own.malformed_rx;
        d.dropped_tx += own.dropped_tx;
        return d;
    }

    /** @brief The `noise_*` nouns of reference/23 §11 and RFC-0038 §11.2. */
    void kind_stats(graph::stats_block_t& out) const noexcept override {
        const std::lock_guard lock(mu_);
        for (std::size_t i = 0; i < noise::kCounterNouns.size(); ++i)
            out.add(noise::kCounterNouns[i], counts_[i]);
    }

    /** @brief One `:stats` noun's value; this link's own drops are in @ref drop_stats. */
    [[nodiscard]] std::uint64_t count(noise::counter_t c) const {
        const std::lock_guard lock(mu_);
        return counts_[std::size_t(c)];
    }

    /** @brief The carrier receives from its constructor; a later start is passed on. */
    bool start_receiving() override { return carrier_ ? carrier_->start_receiving() : true; }

    /** @brief Every frame is handed up OWNING (#3563): decrypted in place in the carrier's own
     *         receive segment, so a stored value can share it rather than copy it. */
    [[nodiscard]] bool delivers_ropes() const override { return true; }

   private:
    /** @brief What a transport datagram adds to its frame: type, nonce and tag. */
    static constexpr std::size_t kOverhead = noise::kTransportOverhead;
    /** @brief The largest handshake datagram either side sends or accepts: an IKpsk2 first
     *         message with a credential at the cap, or an XXpsk3 second one at 512. */
    static constexpr std::size_t kLargestHandshake =
        std::max<std::size_t>(122 + noise::kCredentialCap, 98 + noise::kMaxCredentialBytes);

    /** @brief The PSK name member's type when `Host` keeps no mark: nothing. */
    struct no_ref_t {};

    /** @brief Where the handshake stands. */
    enum class stage_t : std::uint8_t {
        IDLE,         /**< @brief No handshake. */
        AWAIT_SECOND, /**< @brief Initiator: the first message is out. */
        AWAIT_THIRD,  /**< @brief Responder: an XXpsk3 second message is out. */
        UNACKED,      /**< @brief Initiator: the slot's session awaits its acknowledgement. */
        PENDING,      /**< @brief Responder: the slot's session awaits its confirmation. */
    };

    /** @brief What one link holds at rest: its one block from `memory.state` (RFC-0038 §10.2).
     *         No PSK, no MAC key (the key store's @ref noise::psk_t), no static key pair (the
     *         node's), no handshake state and no second session (the handshake slot's). */
    struct state_t {
        /** @brief The session frames travel on. Its tail padding holds the start of
         *         `remote`, so the block is 104 B on rv32 psa, not 112 (#3412). */
        [[no_unique_address]] noise::session_t<B> current{};
        noise::key32_t remote{};    /**< @brief Its remote static key. */
        noise::subject_t subject{}; /**< @brief The verified subject, carried into it. */
    };

    /**
     * @brief The handshake slot: drawn per handshake, after the responder's MAC and counter
     *        checks, and returned when its session is promoted or the handshake ends. It keeps
     *        the verified identity until promotion carries it into the session, and the
     *        messages this side resends, in the bytes that follow it.
     *
     * While a step runs with the lock released (`busy_`), the slot is that step's alone: no
     * other path reads or returns it, and one that would end the handshake sets `cancel`
     * instead (#3600).
     */
    struct hs_block_t {
        /** @brief Start the handshake under a copy of @p psk_key; @p caps size each message's
         *         bytes after the block. */
        hs_block_t(noise::pattern_t p, noise::role_t r, const noise::node_key_t<B>& s,
                   const noise::key32_t& psk_key, const noise::key32_t& rs,
                   std::array<std::uint16_t, 3> caps)
            : psk(psk_key), hs(p, r, s, psk, rs), cap(caps) {}

        /** @brief The link's PSK, copied: a step with the lock released never borrows the key
         *         store's, which `replace_psk` may let go of (#3600). */
        noise::key32_t psk;
        noise::handshake_t<B> hs;      /**< @brief The handshake state, over `psk`. */
        noise::session_t<B> next{};    /**< @brief The session it made, until promoted. */
        noise::key32_t third_digest{}; /**< @brief Responder: SHA-256 of the third message it
                                            processed, for the repeat check (§7.4). */
        noise::key32_t remote{};       /**< @brief The verified remote static key. */
        noise::subject_t subject{};    /**< @brief The verified subject. */
        std::uint64_t source = 0;      /**< @brief Responder: the first message's source. */
        /** @brief Each message's exact size, first to third; 0 for one this side neither keeps
         *         nor sends. A message is kept whole once written or, the first, once read. */
        std::array<std::uint16_t, 3> cap;
        /** @brief How much of this node's credential the messages this side writes carry: all
         *         of it, or none. */
        std::uint16_t own_cred = 0;
        /** @brief The second message's flags byte: the phase it chose, and `fresh` when the
         *         responder held no session. The responder's is fixed when the slot is drawn. */
        std::uint8_t flags = 0;
        /** @brief The flags byte of the messages this side writes: the initiator's `fresh` bit
         *         (none on a rekey), or the responder's `flags`. */
        std::uint8_t own_flags = 0;
        bool rekey = false;  /**< @brief The handshake replaces the session the link holds. */
        bool fresh = false;  /**< @brief The peer started with no session. */
        bool cancel = false; /**< @brief Ended while its step ran: it publishes nothing. */

        /** @brief Message @p i's bytes: the first, second or third. */
        [[nodiscard]] std::span<std::byte> msg(std::size_t i) noexcept {
            return {reinterpret_cast<std::byte*>(this + 1) +
                        std::accumulate(cap.begin(), cap.begin() + i, std::size_t{0}),
                    cap[i]};
        }
        /** @brief Every byte drawn for this slot. */
        [[nodiscard]] std::size_t bytes() const noexcept {
            return std::accumulate(cap.begin(), cap.end(), sizeof(hs_block_t));
        }
    };

    /** @brief The flag bits each message's payload may carry, first to third (RFC-0038 §6.5). */
    static constexpr std::array<std::uint8_t, 3> kKnownFlags = {
        noise::kFlagFresh, noise::kFlagPhase | noise::kFlagSecondFresh, noise::kFlagFresh};
    /** @brief Which of them says its sender holds no session. */
    static constexpr std::array<std::uint8_t, 3> kFreshFlag = {
        noise::kFlagFresh, noise::kFlagSecondFresh, noise::kFlagFresh};

    /** @brief How a handshake step's crypto ended (#3600), counted and acted on when the step
     *         is published under the lock. */
    enum class verdict_t : std::uint8_t {
        PASSED,  /**< @brief Publish the step. */
        UNREAD,  /**< @brief Refused unread (`noise_handshake_failed`); the handshake stands. */
        FAILED,  /**< @brief `noise_handshake_failed`: the handshake ends. */
        REFUSED, /**< @brief `noise_identity_refused`: it ends; a DIAL link is held refused. */
    };

    /** @brief The link-state edges one locked step owes its notifier (#2835). */
    struct edges_t {
        bool down = false; /**< @brief The link went down, or a session boundary ended it. */
        bool up = false;   /**< @brief A sending session is in place after it. */
        bool step = false; /**< @brief It claimed a handshake step, to run unlocked (#3600). */
    };

    /**
     * @brief The edges since the last report, so the notifier's downs and ups
     *        follow @ref link_up (#2835). The caller holds `mu_`.
     *
     * A session boundary (§10: the peer started fresh, the session expired or was revoked) is a
     * down for a link that had reported up, and an up after it when a new session is already
     * sending: the earlier life's subscriptions go, and the new life starts with none. A link
     * that never reported up reports no down: nothing of it was up to end.
     */
    edges_t take_edges() {
        const bool boundary = boundary_;
        boundary_ = false;
        const bool was = reported_up_;
        reported_up_ = sending_session() != nullptr;
        const bool step = owed_;
        owed_ = false;
        return {.down = was && (boundary || !reported_up_),
                .up = reported_up_ && (boundary || !was),
                .step = step};
    }

    /** @brief Report @p e with the lock released: the notifier re-enters the routing plane.
     *         Then run the handshake step the locked section claimed, on @p in, the datagram
     *         it answers, and report what its publication owes. */
    void fire(edges_t e, std::span<std::byte> in = {}) {
        if (e.down) notify_down();
        if (e.up) notify_up();
        if (e.step) fire(step(in));
    }

    /** @brief Copy @p iov (@p len bytes) into @p buf after the transport header. */
    [[nodiscard]] static std::span<const std::byte> gather(
        std::span<const std::span<const std::byte>> iov, std::byte* buf, std::size_t len) {
        std::size_t off = noise::kTransportHeaderBytes;
        for (const std::span<const std::byte> s : iov) {
            if (!s.empty()) std::memcpy(buf + off, s.data(), s.size());
            off += s.size();
        }
        return {buf + noise::kTransportHeaderBytes, len};
    }

    /** @brief The carrier's receive callback: one OWNING datagram, on the carrier's thread. */
    static void on_carrier(void* ctx, view::rope_t datagram) {
        static_cast<noise_link_t*>(ctx)->on_datagram(std::move(datagram));
    }

    /** @brief The @ref tr::net::noise::revocable_link_t::revoke_fn_t this link joins its list with.
     */
    static std::size_t revoke_step(noise::revocable_link_t& self, const noise::static_key_t& key) {
        return static_cast<noise_link_t&>(self).revoke_key(key);
    }

    /**
     * @brief End every session and the handshake bound to @p key (RFC-0038 §6.10): under the
     *        lock, so no frame of it is decrypted or sealed once this returns.
     * @return The handshake steps in flight it ended, whatever their key: 0 or 1, counted by the
     *         list (@ref tr::net::noise::link_list_t::steps_cancelled).
     */
    std::size_t revoke_key(const noise::key32_t& key) {
        edges_t edges;
        std::size_t cancelled = 0;
        {
            const std::lock_guard lock(mu_);
            if (st_ == nullptr) return 0;
            // Counted once: a second revoke that reaches a step already cancelled adds none.
            cancelled = busy_ && !hs_->cancel;
            const bool session = st_->current.live && st_->remote == key;
            // Only what is bound to the key ends: another key's handshake in flight, or another
            // key's live session, is untouched (identity is bound at promotion). A step running
            // unlocked is writing the key its message proves, so that key is not read: the step
            // ends whatever its key, and publishes nothing (#3600).
            const bool handshake =
                !busy_ && hs_ != nullptr && (hs_->hs.remote_static() == key || hs_->remote == key);
            const bool bound = session || handshake;
            if (handshake || busy_) release_hs();
            // The session's public key and subject stay until a promotion replaces them: a
            // step running unlocked may be reading them, and nothing reads them without a
            // live session.
            if (session) {
                lose_current();
                boundary_ = true;
            }
            held_refused_ = held_refused_ || (bound && role_ == conn_role_t::DIAL);
            edges = take_edges();
        }
        fire(edges);
        return cancelled;
    }

    /** @brief Handle one datagram under the lock, then deliver its frame without it. */
    void on_datagram(view::rope_t in) {
        // The carrier's own receive segment, drawn from its `memory.rx` and handed up whole
        // (noise::datagram_carrier): a transport message, or a handshake payload, is decrypted
        // in place in it (§8), and the frame goes up as a window of that same segment — owning,
        // with no copy and no draw of its own (#3563). A datagram a carrier could not hand up
        // as one host window is not one this link can read.
        if (in.link_count() != 1 || !in.all_host()) {
            drops_.count_malformed_rx();
            return;
        }
        view::view_t whole = std::move(in.links()[0]);
        const std::span<std::byte> datagram(whole.owner->bytes.data() + whole.offset, whole.length);
        std::span<std::byte> frame;
        edges_t edges;
        noise::subject_t arrived{};
        {
            const std::lock_guard lock(mu_);
            frame = dispatch(datagram);
            // The subject is captured with the frame; no frame is delivered without one.
            arrived = st_ != nullptr ? st_->subject : noise::subject_t{};
            if (!frame.empty() && arrived.empty()) frame = bump_none(noise::counter_t::STALE);
            edges = take_edges();
        }
        fire(edges, datagram);  // before any frame of the session it starts
        if (frame.empty()) return;
        // Saved and restored, so a delivery re-entered on this thread from inside the callback
        // leaves the outer frame's subject in place when it returns.
        const noise::subject_t* const outer = std::exchange(delivering_, &arrived);
        const auto off = static_cast<std::size_t>(frame.data() - whole.owner->bytes.data());
        rx_.deliver(view::view_t{std::move(whole.owner), off, frame.size()});
        delivering_ = outer;
    }

    /** @brief Route a datagram by its type byte (§3, RFC-0038 §6.5); a reserved type, or a
     *         pattern no device link accepts, is malformed. */
    std::span<std::byte> dispatch(std::span<std::byte> datagram) {
        const std::uint8_t type = datagram.empty() ? 0 : std::to_integer<std::uint8_t>(datagram[0]);
        if (type == std::uint8_t(noise::msg_type_t::TRANSPORT_PHASE_0) ||
            type == std::uint8_t(noise::msg_type_t::TRANSPORT_PHASE_1))
            return on_transport(datagram);
        const auto [pattern, index] = noise::classify(type);
        const std::size_t fixed = noise::describe(pattern).fixed[index < 3 ? index : 0];
        if (index > 2 || pattern == noise::pattern_t::IK || datagram.size() < fixed ||
            datagram.size() > fixed + noise::kCredentialCap)
            return malformed();
        // The first and third messages are the responder's to read, the second the initiator's.
        // While a step runs, the link's handshake is that step's: a message for it is stale, so
        // one link never runs two steps, or two host calls of them, at once (#3600).
        if ((index == 1) != (role_ == conn_role_t::DIAL) || busy_)
            return bump_none(noise::counter_t::STALE);
        if (index == 0) on_first(datagram, pattern);
        if (index == 1) on_second(datagram);
        if (index == 2) on_third(datagram);
        return {};
    }

    /**
     * @brief Draw a handshake slot from `memory.state` and start @p pattern in it, its
     *        messages sized @p caps.
     * @return Null when the store is exhausted or the start failed.
     */
    hs_block_t* draw_hs(noise::pattern_t pattern, const noise::key32_t& rs,
                        std::array<std::uint16_t, 3> caps) {
        const std::size_t bytes = std::accumulate(caps.begin(), caps.end(), sizeof(hs_block_t));
        void* const p = state_src_->try_alloc(bytes, alignof(hs_block_t));
        if (p == nullptr) return nullptr;
        const noise::role_t r =
            role_ == conn_role_t::DIAL ? noise::role_t::INITIATOR : noise::role_t::RESPONDER;
        hs_ = new (p) hs_block_t(pattern, r, host_.node_key(), psk_->key, rs, caps);
        return hs_;
    }

    /** @brief Return the handshake slot, if one is drawn: its keys are wiped by its state's
     *         destructors, its PSK and stored messages here. The handshake ends with it: no
     *         stage and no handshake deadline outlives the slot. A slot whose step is running
     *         unlocked is only marked cancelled; that step returns it (#3600). */
    void release_hs() noexcept {
        retry_at_ = ends_at_ = 0;
        if (hs_ == nullptr) return;
        hs_->cancel = busy_;
        if (busy_) return;
        const std::size_t bytes = hs_->bytes();
        noise::wipe(std::span<std::byte>(reinterpret_cast<std::byte*>(hs_ + 1),
                                         bytes - sizeof(hs_block_t)));
        noise::wipe(hs_->psk);
        noise::wipe(hs_->remote);
        hs_->next.discard();
        hs_->~hs_block_t();
        state_src_->release(hs_, bytes, alignof(hs_block_t));
        hs_ = nullptr;
        stage_ = stage_t::IDLE;
    }

    /**
     * @brief Responder: a first message, in RFC-0038 §7.2's normative order: size and type,
     *        the byte-identical retransmit, the MAC, the counter, the slot, and only then the
     *        Noise processing and the verifier, which run as the step this claims (`step`).
     */
    void on_first(std::span<std::byte> datagram, noise::pattern_t pattern) {
        const std::uint64_t source = carrier_->inbound_source();
        const std::span<const std::byte> stored =
            hs_ != nullptr ? hs_->msg(0) : std::span<const std::byte>{};
        if (std::ranges::equal(datagram, stored)) {
            if (source != hs_->source) return bump(noise::counter_t::STALE);
            bump(noise::counter_t::RETRANSMITS);
            return send_datagram(source, hs_->msg(1));
        }
        const auto counter = noise::check_first_mac<B>(psk_->k_mac, datagram);
        // Only a wrong MAC or the backend refuses here: dispatch has checked the size.
        if (!counter) return bump(noise::counter_t::HANDSHAKE_FAILED);
        if (*counter <= mark_) return bump(noise::counter_t::HANDSHAKE_REPLAYED);
        // The mark rises whether or not this handshake completes (§7.2 step 4). A failed write
        // refuses the message: silent, counted, no Diffie-Hellman.
        if (!set_mark(*counter)) return bump(noise::counter_t::HANDSHAKE_FAILED);
        if (hs_ != nullptr) {  // a responder's slot is drawn only while AWAIT_THIRD or PENDING
            bump(noise::counter_t::PENDING_SUPERSEDED);
            release_hs();
        }
        // The second message carries this node's credential on a first contact only.
        const bool xx = pattern == noise::pattern_t::XXPSK3;
        const std::size_t own = xx ? host_.node_key().credential().size() : 0;
        if (draw_hs(pattern, noise::key32_t{},
                    {std::uint16_t(datagram.size()),
                     std::uint16_t(noise::describe(pattern).fixed[1] + own), 0}) == nullptr)
            return bump(noise::counter_t::HANDSHAKE_FAILED);
        hs_->source = source;
        std::memcpy(hs_->msg(0).data(), datagram.data(), datagram.size());
        // A first contact's first message is only an ephemeral key, with no payload: it is read
        // here, under the lock, since it takes no Diffie-Hellman.
        if (xx) {
            const auto payload =
                hs_->hs.read(datagram.first(datagram.size() - noise::kTrailerBytes));
            if (!payload || !payload->empty()) {
                release_hs();
                return bump(noise::counter_t::HANDSHAKE_FAILED);
            }
        }
        // What the second message answers is fixed here, from the session held now.
        const bool held = st_->current.live;
        hs_->flags = hs_->own_flags = static_cast<std::uint8_t>(
            (held ? (st_->current.phase ^ 1U) : 0U) | (held ? 0U : noise::kFlagSecondFresh));
        hs_->own_cred = std::uint16_t(own);
        busy_ = owed_ = true;
    }

    /** @brief Write this side's next handshake message into @p out with @p flags and
     *         @p cred as its payload, drawing an ephemeral key when the message needs one.
     *  @return The bytes written, 0 on any failure. */
    std::size_t write_message(hs_block_t& h, std::uint8_t flags, std::span<const std::byte> cred,
                              std::span<std::byte> out, bool payload) {
        // The payload is the flags byte then the credential (RFC-0038 §6.5), assembled after
        // the message so it is sealed from there into place. An @p out too small for the
        // message is refused by the write itself.
        const std::size_t n = payload ? 1 + cred.size() : 0;
        std::array<std::byte, 1 + noise::kMaxCredentialBytes> pt{};
        pt[0] = static_cast<std::byte>(flags);
        std::ranges::copy(cred, pt.begin() + 1);
        noise::key32_t e{};
        const bool drawn = !h.hs.next_has_e() || host_.ephemeral(e);
        const auto w = drawn ? h.hs.write(e, std::span<const std::byte>(pt.data(), n), out)
                             : std::expected<std::size_t, noise::refusal_t>(
                                   std::unexpected(noise::refusal_t::BACKEND));
        noise::wipe(e);
        noise::wipe(std::span<std::byte>(pt.data(), n));
        return w ? *w : 0;
    }

    /**
     * @brief Read the flags byte of a message that proved the peer, then ask the verifier about
     *        the remote static key it proved (RFC-0038 §6.6), or, on a rekey, check that it is
     *        the session's own key and that no credential came with it (§6.7).
     *
     * The second message carries the responder's phase and `fresh` bit, a first or third the
     * initiator's `fresh` bit; any other bit is refused (`kKnownFlags`). A responder's
     * handshake is a rekey when an IKpsk2 first message from a peer that is not fresh meets a
     * session held here.
     */
    verdict_t accept_peer(hs_block_t& h, std::span<const std::byte> payload) {
        const std::size_t i = h.hs.index() - 1U;  // the message just read
        const std::uint8_t flags =
            payload.empty() ? 0xFF : std::to_integer<std::uint8_t>(payload[0]);
        if ((flags & ~kKnownFlags[i]) != 0) return verdict_t::FAILED;
        h.fresh = (flags & kFreshFlag[i]) != 0;
        h.flags = i == 1 ? flags : h.flags;
        h.rekey = h.rekey || (i == 0 && !h.fresh && (h.flags & noise::kFlagSecondFresh) == 0);
        const std::span<const std::byte> cred = payload.subspan(1);
        if (h.rekey) {
            // Read unlocked: only a promotion, on the receive thread this step runs on, writes
            // them.
            h.remote = st_->remote;
            h.subject = st_->subject;
            return cred.empty() && h.hs.remote_static() == h.remote ? verdict_t::PASSED
                                                                    : verdict_t::FAILED;
        }
        const std::optional<noise::subject_t> subject = host_.verify(h.hs.remote_static(), cred);
        if (!subject) return verdict_t::REFUSED;
        h.subject = *subject;
        h.remote = h.hs.remote_static();
        return verdict_t::PASSED;
    }

    /**
     * @brief The crypto of a claimed step, with the lock released and only the slot touched
     *        (#3600): read the peer's message and judge it, write this side's next one, and
     *        split once the pattern is done.
     *
     * The initiator's first step only writes, and a first contact's first message is read when
     * it is claimed (it takes no Diffie-Hellman). Every message read here carries the flags
     * byte and a credential (`accept_peer`). The message written next carries the flags and
     * the credential bytes fixed at the claim, and a payload only when its slot bytes leave room
     * for one (a first contact's first message has none). A first message ends in the trailer:
     * the responder reads without it, the initiator seals it.
     */
    verdict_t work(hs_block_t& h, std::span<std::byte> in) {
        // A handshake that did not start (its backend failed, or the node key is gone) is past
        // its end: the step fails, and its slot goes back (#3600).
        if (h.hs.done()) return verdict_t::FAILED;
        const bool opening = h.hs.index() == 0;
        if (!h.hs.writes_next()) {
            const auto payload =
                h.hs.read(opening ? in.first(in.size() - noise::kTrailerBytes) : in);
            // A refused read leaves the handshake where it was, but a first message's slot
            // holds nothing to keep.
            if (!payload) return opening ? verdict_t::FAILED : verdict_t::UNREAD;
            const verdict_t v = accept_peer(h, *payload);
            if (v != verdict_t::PASSED) return v;
        }
        // Messages alternate, so once this step's message is read, the next is this side's.
        if (!h.hs.done()) {
            // Written into its kept bytes, exactly: a first message's trailer follows it, sealed
            // here. A credential the host changed since the claim fails the step, and no byte
            // the write did not fill is ever sent.
            const std::size_t i = h.hs.index();
            const std::span<const std::byte> own = host_.node_key().credential();
            const std::span<std::byte> out =
                h.msg(i).first(h.cap[i] - (i == 0 ? noise::kTrailerBytes : 0));
            const std::size_t n = write_message(
                h, h.own_flags, own.first(std::min<std::size_t>(h.own_cred, own.size())), out,
                out.size() > h.hs.message_bytes(0));
            noise::key32_t k_mac{};
            const bool sealed =
                n == out.size() &&
                (i != 0 || (noise::first_mac_key<B>(h.psk, k_mac) &&
                            noise::seal_first_mac<B>(k_mac, host_.next_counter(), h.msg(0))));
            noise::wipe(k_mac);
            if (!sealed) return verdict_t::FAILED;
        }
        if (!h.hs.done()) return verdict_t::PASSED;
        if (!h.hs.split(h.next.cipher)) return verdict_t::FAILED;
        h.next.arm(h.flags & noise::kFlagPhase);
        return verdict_t::PASSED;
    }

    /**
     * @brief Run the handshake step this thread claimed (#3600): its crypto with the lock
     *        released (`work`), then its publication under the lock, in one place. A step
     *        the link ended meanwhile (a revoke, a new PSK, a deadline) publishes nothing and
     *        returns its slot; a refused message leaves a handshake in flight where it was.
     * @param in The datagram the step answers, writable; empty for the initiator's first.
     * @return The edges the publication owes.
     */
    edges_t step(std::span<std::byte> in) {
        hs_block_t& h = *hs_;
        const verdict_t v = work(h, in);
        const std::lock_guard lock(mu_);
        busy_ = false;
        const bool dial = role_ == conn_role_t::DIAL;
        if (v != verdict_t::PASSED)
            bump(v == verdict_t::REFUSED ? noise::counter_t::IDENTITY_REFUSED
                                         : noise::counter_t::HANDSHAKE_FAILED);
        // A refusal holds a DIAL link refused (RFC-0038 §6.6); a LISTEN link is never held.
        if (v == verdict_t::REFUSED) held_refused_ = dial;
        if (h.cancel || v != verdict_t::PASSED) {
            if (h.cancel || v != verdict_t::UNREAD) release_hs();
            return take_edges();
        }
        peer_fresh_ = h.fresh;
        if (!dial) {
            if (stage_ == stage_t::IDLE) {
                ends_at_ = deadline(host_.timing().pending_expiry);
                send_datagram(h.source, h.msg(1));
            }
            stage_ = h.next.live ? stage_t::PENDING : stage_t::AWAIT_THIRD;
            return take_edges();
        }
        if (stage_ == stage_t::AWAIT_SECOND) {
            // The responder answered in the current session's phase: it no longer holds that one.
            if (session_for(h.next.phase) == &st_->current) lose_current();
            stage_ = stage_t::UNACKED;
            if (h.cap[2] != 0) send_datagram(addr_, h.msg(2));
            send_empty(h.next);  // the confirmation, at once (§6.6)
        } else {
            stage_ = stage_t::AWAIT_SECOND;
            addr_ = carrier_->peer_address();
            ends_at_ = deadline(host_.timing().attempt);
            send_datagram(addr_, h.msg(0));
        }
        retries_ = 0;
        retry_at_ = deadline(retry_step());
        return take_edges();
    }

    /** @brief Responder: an XXpsk3 third message (RFC-0038 §6.6 step 4). A repeat of the one
     *         processed is counted; a new one is claimed as the step that verifies the
     *         initiator and holds the pending session until its confirmation. */
    void on_third(std::span<std::byte> datagram) {
        // A third message identical to the one processed is a repeat: the confirmation that
        // follows it does the work (§7.4). The slot keeps its digest, not its bytes.
        noise::key32_t digest{};
        if (!B::hash(datagram, {}, digest)) return bump(noise::counter_t::HANDSHAKE_FAILED);
        if (stage_ == stage_t::PENDING && hs_->third_digest == digest)
            return bump(noise::counter_t::RETRANSMITS);
        if (stage_ != stage_t::AWAIT_THIRD) return bump(noise::counter_t::STALE);
        hs_->third_digest = digest;
        busy_ = owed_ = true;
    }

    /** @brief Initiator: a second message, claimed as the step that verifies the responder (or,
     *         on a rekey, checks its key and that no credential came), writes a first contact's
     *         third message, splits, and confirms at once (RFC-0038 §6.6). */
    void on_second(std::span<std::byte> datagram) {
        if (stage_ != stage_t::AWAIT_SECOND ||
            datagram[0] != static_cast<std::byte>(hs_->hs.pattern().types[1]))
            return bump(noise::counter_t::STALE);
        busy_ = owed_ = true;
    }

    /**
     * @brief A transport message, in §5's order: size and type, nonce bound, replay pre-check,
     *        tag, window update, then the plaintext rule. The first one on the next session
     *        promotes it (a confirmation on LISTEN, an acknowledgement on DIAL).
     * @return The frame to deliver, decrypted in place; empty when there is none.
     */
    std::span<std::byte> on_transport(std::span<std::byte> datagram) {
        if (datagram.size() > max_frame_ + kOverhead) return malformed();
        const auto h = noise::parse_transport_header(datagram);
        if (!h) return malformed();
        noise::session_t<B>* s = session_for(h->phase);
        if (s == nullptr) return bump_none(noise::counter_t::STALE);
        if (s->replay_refused(h->nonce)) return bump_none(noise::counter_t::REPLAYED);
        const auto pt = s->cipher.open(*h, datagram);
        if (!pt) return bump_none(noise::counter_t::DECRYPT_FAILED);
        s->accept(h->nonce);
        // The slot's session is live only once split, UNACKED or PENDING: its first message
        // promotes it.
        if (hs_ != nullptr && s == &hs_->next) {
            promote();
            s = &st_->current;
        }
        // Only an authenticated message moves where the responder sends (§4 "Peer address").
        const bool answers = role_ == conn_role_t::LISTEN && s == &st_->current;
        if (answers) addr_ = carrier_->inbound_source();
        if (pt->empty()) {
            if (answers) send_empty(*s);  // the answer to an empty message
            return {};
        }
        if (!one_frame(*pt)) return malformed();
        return *pt;
    }

    /** @brief Whether @p pt is exactly one complete Tracer frame, nothing left over (§3). */
    [[nodiscard]] static bool one_frame(std::span<const std::byte> pt) {
        wire::grammar::header_t h;
        return wire::grammar::parse_header(wire::grammar::span_cursor_t{pt}, h,
                                           wire::grammar::crc_check_t::DEFER) &&
               h.total == pt.size();
    }

    /** @brief The session a key phase names, if this side holds one (§6: never two). */
    [[nodiscard]] noise::session_t<B>* session_for(std::uint8_t phase) const noexcept {
        noise::session_t<B>& c = st_->current;
        if (c.live && c.phase == phase) return &c;
        if (hs_ != nullptr && hs_->next.live && hs_->next.phase == phase) return &hs_->next;
        return nullptr;
    }

    /**
     * @brief The slot's session becomes the link's current one: its keys and counters move into
     *        the session at rest, the handshake slot's verified identity is carried with them,
     *        and the slot is returned (RFC-0038 §8, §10.2). The session it replaces is discarded,
     *        not kept to receive: a frame still in flight under the old keys is lost at the
     *        switch, which reference/23 §6 allows (keeping a previous session is optional). A
     *        session whose peer started fresh is a session boundary (§10).
     *
     * The keys move by exchange, not by a new import: the slot's session takes the old keys and
     * releases them with the slot. On a PSA backend no key slot is freed and then taken again,
     * so another link's handshake cannot take a slot in between, and the promotion cannot fail.
     */
    void promote() {
        noise::session_t<B>& n = hs_->next;
        noise::session_t<B>& c = st_->current;
        c.cipher.swap(n.cipher);
        c.send_nonce = n.send_nonce;
        c.highest = n.highest;
        c.seen = n.seen;
        c.any = n.any;
        c.phase = n.phase;
        c.live = true;
        if (role_ == conn_role_t::LISTEN) addr_ = hs_->source;
        st_->remote = hs_->remote;
        st_->subject = hs_->subject;
        release_hs();
        dated_ = false;
        lost_ = false;
        // A fresh peer ends the life a session before it began; the link's first session
        // began the first one, and is its up alone (#2835).
        boundary_ = boundary_ || (peer_fresh_ && promoted_);
        promoted_ = true;
    }

    /** @brief Whether a rekey can start: an initiator's live session, no handshake in flight
     *         (no slot, so none whose first step is still running either). */
    [[nodiscard]] bool rekey_startable() const noexcept {
        return role_ == conn_role_t::DIAL && st_ != nullptr && hs_ == nullptr && st_->current.live;
    }

    /** @brief The current session is gone; its deadlines go with it (§10 `RECONNECTING`). */
    void lose_current() {
        st_->current.discard();
        dated_ = false;
        lost_ = true;
    }

    /** @brief Discard the current session by age or nonce limit: the link goes down (§10). */
    void expire_current() {
        lose_current();
        bump(noise::counter_t::EXPIRED);
        boundary_ = true;
    }

    /**
     * @brief Seal @p frame into @p out on @p s, drawing its nonce. A session at the nonce limit
     *        is spent and discarded (§5): a current one going down with the link, an
     *        unacknowledged one with its attempt.
     * @return False when the frame was dropped (and counted).
     */
    bool seal_on(noise::session_t<B>& s, std::span<const std::byte> frame,
                 std::span<std::byte> out) {
        if (s.send_nonce >= noise::kNonceLimit) {
            drops_.count_dropped_tx();
            if (&s == &st_->current) {
                expire_current();
            } else {
                bump(noise::counter_t::EXPIRED);
                abandon();
            }
            return false;
        }
        if (!s.cipher.seal(s.phase, s.send_nonce, frame, out)) {
            drops_.count_dropped_tx();
            return false;
        }
        ++s.send_nonce;
        return true;
    }

    /** @brief The session a send goes out on: the initiator's unacknowledged one once its
     *         confirmation is out (the responder switches on its first message, so with no
     *         previous session kept nothing in order is lost), else the current one; a responder
     *         never sends on pending. */
    [[nodiscard]] noise::session_t<B>* sending_session() const noexcept {
        if (st_ == nullptr) return nullptr;
        if (stage_ == stage_t::UNACKED) return &hs_->next;
        return st_->current.live ? &st_->current : nullptr;
    }

    /**
     * @brief Seal @p frame into @p out on the sending session, drawing its nonce.
     * @return The address to send to; 0 when the frame was dropped (and counted).
     */
    std::uint64_t seal(std::span<const std::byte> frame, std::span<std::byte> out) {
        noise::session_t<B>* const s = sending_session();
        if (s == nullptr) {
            drops_.count_dropped_tx();
            demand();  // a send on a link with no session is a demand (§1)
            return 0;
        }
        if (!seal_on(*s, frame, out)) return 0;
        const std::uint64_t to = addr_;
        if (s->send_nonce >= noise::kRekeyNonce && rekey_startable()) start_attempt();  // §5
        return to;
    }

    /** @brief Send one empty transport message on @p s: a confirmation or an answer. */
    void send_empty(noise::session_t<B>& s) {
        std::array<std::byte, kOverhead> buf{};
        const std::uint64_t to = addr_;
        if (seal_on(s, {}, buf)) send_datagram(to, buf);
    }

    /** @brief Hand one datagram to the carrier, addressed. */
    void send_datagram(std::uint64_t to, std::span<const std::byte> datagram) {
        const std::span<const std::byte> one[1] = {datagram};
        carrier_->send_to(to, std::span<const std::span<const std::byte>>(one));
    }

    /** @brief DIAL with no session, no attempt in flight and not held refused: start one. */
    void demand() {
        if (role_ == conn_role_t::DIAL && st_ != nullptr && hs_ == nullptr && !st_->current.live &&
            !held_refused_)
            start_attempt();
    }

    /**
     * @brief Initiator: pick the pattern (RFC-0038 §7.6) and draw the handshake slot, then
     *        claim the step that writes the first message with its trailer (`step`), which
     *        sends it and keeps it, byte for byte, for its retransmissions (§7.4).
     *
     * A rekey is IKpsk2 with the session's own remote key and no credential; otherwise IKpsk2
     * when the host holds the peer's key, else an XXpsk3 first contact.
     */
    void start_attempt() {
        const bool rekey = st_->current.live;
        noise::key32_t rs = st_->remote;
        const bool ik = rekey || host_.peer_key(carrier_->peer_address(), rs);
        const auto pattern = ik ? noise::pattern_t::IKPSK2 : noise::pattern_t::XXPSK3;
        const std::size_t own = host_.node_key().credential().size();
        const std::size_t cred = rekey ? 0 : own;  // a rekey presents no credential (§6.7)
        const auto& fixed = noise::describe(pattern).fixed;
        // An attempt that cannot draw its slot or take its keys (a full PSA key-slot table) is
        // refused here and counted, as the responder's is; a rekey's link keeps its session.
        if (draw_hs(pattern, rs,
                    {std::uint16_t(fixed[0] + (ik ? cred : 0)), 0,
                     std::uint16_t(ik ? 0 : fixed[2] + own)}) == nullptr)
            return bump(noise::counter_t::HANDSHAKE_FAILED);
        hs_->rekey = rekey;
        hs_->own_flags = rekey ? 0 : noise::kFlagFresh;
        hs_->own_cred = std::uint16_t(cred);
        busy_ = owed_ = true;
    }

    /**
     * @brief The deadlines of the stage the handshake is in (§7's table). Both are armed only
     *        while a handshake is in flight: the end (the attempt on DIAL, the pending expiry on
     *        LISTEN) and, on DIAL, the retry, in AWAIT_SECOND or UNACKED.
     */
    void run_deadlines() {
        run_session_deadlines();
        if (due(ends_at_)) {
            if (role_ == conn_role_t::LISTEN) bump(noise::counter_t::PENDING_EXPIRED);
            return abandon();
        }
        if (!due(retry_at_)) return;
        retries_ = static_cast<std::uint8_t>(std::min<unsigned>(retries_ + 1U, kMaxDoublings));
        retry_at_ = deadline(retry_step());
        if (stage_ == stage_t::AWAIT_SECOND) {
            bump(noise::counter_t::RETRANSMITS);
            return send_datagram(addr_, hs_->msg(0));
        }
        if (hs_->cap[2] != 0) {
            bump(noise::counter_t::RETRANSMITS);
            send_datagram(addr_, hs_->msg(2));
        }
        send_empty(hs_->next);  // §4 step 7
    }

    /** @brief The retry interval after `retries_` doublings: `retry · 2^n`, at most the
     *         cap, the larger of `retry_cap` and `retry` (§7). */
    [[nodiscard]] std::uint64_t retry_step() const noexcept {
        const noise::timing_t& t = host_.timing();
        const std::uint64_t cap = std::max(t.retry, t.retry_cap);
        return t.retry > (cap >> retries_) ? cap : t.retry << retries_;
    }

    /**
     * @brief The session deadlines of §7. Each is armed by the first sweep that sees its
     *        session, so an age is never measured against a `now` older than the session's.
     */
    void run_session_deadlines() {
        if (st_->current.live && !dated_) {
            born_ = now_;
            dated_ = true;
        }
        if (due(aged(host_.timing().reject_after))) expire_current();
        if (rekey_startable() && due(aged(host_.timing().rekey_after))) start_attempt();
    }

    /**
     * @brief End the handshake in flight, in either role, and the session it made. An
     *        initiator that abandons an unacknowledged rekey also loses its current session: the
     *        confirmation is out, so the responder may already have switched, and no previous
     *        session is kept on either side to fall back to.
     */
    void abandon() {
        if (stage_ == stage_t::UNACKED && st_->current.live) {
            lose_current();
            boundary_ = true;
        }
        release_hs();
    }

    /** @brief The liveness byte (§10), a DIAL link being `UP` once its session is acknowledged.
     *         An inert link answers `BIND_FAILED` in either role, a local diagnostic outside
     *         §10 for a DIAL (#3533, @ref state). */
    [[nodiscard]] link_state_t state_locked() const noexcept {
        if (st_ == nullptr) return link_state_t::BIND_FAILED;
        if (role_ == conn_role_t::LISTEN) return link_state_t::LISTENING;
        if (st_->current.live) return link_state_t::UP;
        if (hs_ == nullptr) return link_state_t::DORMANT;
        return lost_ ? link_state_t::RECONNECTING : link_state_t::DIALING;
    }

    /** @brief `now + d`, or 0 (never due) when @p d is 0. */
    [[nodiscard]] std::uint64_t deadline(std::uint64_t d) const noexcept {
        return d == 0 ? 0 : now_ + d;
    }

    /** @brief When the current session reaches age @p span; 0 when undated or @p span is 0. */
    [[nodiscard]] std::uint64_t aged(std::uint64_t span) const noexcept {
        return dated_ && span != 0 ? born_ + span : 0;
    }

    /** @brief Whether the armed deadline @p t has passed. */
    [[nodiscard]] bool due(std::uint64_t t) const noexcept { return t != 0 && now_ >= t; }

    /** @brief Responder: set the mark and persist it through a mark store; the lock is held.
     *  @return False when the mark store's write failed. */
    bool set_mark(std::uint64_t m) {
        if (role_ != conn_role_t::LISTEN) return true;
        mark_ = m;
        if constexpr (noise::mark_store<Host>) return host_.persist_mark(ref_, m);
        return true;
    }

    /** @brief Step counter @p c; the lock is held. */
    void bump(noise::counter_t c) noexcept { ++counts_[std::size_t(c)]; }

    /** @brief Step counter @p c and return no frame. */
    std::span<std::byte> bump_none(noise::counter_t c) noexcept {
        bump(c);
        return {};
    }

    /** @brief Step counter @p c, taking the lock. */
    void bump_locked(noise::counter_t c) {
        const std::lock_guard lock(mu_);
        bump(c);
    }

    /** @brief Count a malformed inbound message and return no frame. */
    std::span<std::byte> malformed() noexcept {
        drops_.count_malformed_rx();
        return {};
    }

    /** @brief Destroy the state block, wiping its keys, and return it to its store. */
    void release_state() noexcept {
        if (st_ == nullptr) return;
        st_->current.discard();
        st_->~state_t();
        state_src_->release(st_, sizeof(state_t), alignof(state_t));
        st_ = nullptr;
    }

    friend struct noise_link_test_door_t;  // test-only: a send nonce at its limits, a subject

    /** @brief The most doublings `retry_step()` counts: `retries_`'s six bits. */
    static constexpr unsigned kMaxDoublings = 63;

    // The layout is the per-link RAM budget's (NARROW: 256 B per link at rest on rv32, #3412):
    // the one-byte state first, so it shares a word with the role, then the 4-byte words, then
    // the 8-byte ones. On rv32 psa the 4-byte run ends 8-aligned with the 4-byte lock word, and
    // leaves 4 bytes of padding before the 8-byte run on a single-executor build, whose lock is
    // empty (`tr::inline_sync_t`): the link is the same size either way. The deadlines' spans
    // are the host's (noise::timing_t); the current session and the slot's are reached through
    // `st_` and `hs_`, never by pointers of their own.
    conn_role_t role_;              /**< @brief DIAL initiates, LISTEN answers. */
    stage_t stage_ = stage_t::IDLE; /**< @brief The handshake's stage (under `mu_`). */
    bool peer_fresh_ : 1 = false;   /**< @brief The handshake's peer started with no session. */
    bool lost_ : 1 = false;         /**< @brief DIAL: a session was lost, none replaced it yet. */
    bool boundary_ : 1 = false;     /**< @brief A session boundary awaits its notifier. */
    bool reported_up_ : 1 = false;  /**< @brief The link's state as last reported (#2835). */
    bool promoted_ : 1 = false;     /**< @brief A session has been current on this link. */
    bool dated_ : 1 = false;        /**< @brief `born_` holds the current session's first sweep. */
    bool swept_ : 1 = false;        /**< @brief A sweep has given `now_` a value. */
    bool held_refused_ : 1 =
        false; /**< @brief DIAL: refused or revoked; no attempt until released. */
    /** @brief A handshake step has claimed the slot and runs, or is owed, with the lock
     *         released; no other path touches the slot until it publishes (#3600). */
    bool busy_ : 1 = false;
    bool owed_ : 1 = false; /**< @brief A step claimed in this locked section, for its caller. */
    /** @brief DIAL: the retries this handshake stage has run, which give the next interval
     *         (`retry_step()`); saturates at `kMaxDoublings`. */
    std::uint8_t retries_ : 6 = 0;
    Host& host_;                     /**< @brief The application's seams. */
    mem::block_source_t* state_src_; /**< @brief `memory.state`: the slot blocks' store. */
    mem::block_source_t* io_src_;    /**< @brief `memory.io`: the per-send seal block's store. */
    std::size_t max_frame_ = 0;      /**< @brief The largest frame a send accepts. */

    /** @brief Guards the stage and the flags above and everything below. One word that sleeps
     *         on the park table when contended (`%tr::park_lock_t`, #3550), not a semaphore of
     *         the link's own. Empty, and no byte of the link, on a single-executor build
     *         (`tr::inline_sync_t`, #2596). */
    [[no_unique_address]] mutable std::conditional_t<tr::kSingleExecutor, tr::mutex_t,
                                                     tr::park_lock_t> mu_;
    state_t* st_ = nullptr;    /**< @brief The block at rest; null when the link is inert. */
    hs_block_t* hs_ = nullptr; /**< @brief The handshake slot; null when none is drawn. */
    const noise::psk_t* psk_ = nullptr; /**< @brief The key store's PSK, borrowed. */
    /** @brief The subject of the frame being delivered, captured with it: set for the receive
     *         callback only, on its thread (@ref peer_subject). */
    const noise::subject_t* delivering_ = nullptr;
    /** @brief The PSK's key-store name, kept only for a mark store's seams. */
    [[no_unique_address]] std::conditional_t<noise::mark_store<Host>, std::string_view, no_ref_t>
        ref_{};
    /** @brief The counters, indexed by @ref tr::net::noise::counter_t. Plain words under `mu_`
     *         (cpp/core/STYLE.md §Introspection, counting doctrine rule 5). */
    std::array<std::size_t, std::size_t(noise::counter_t::COUNT)> counts_{};
    /** @brief This link's own drops (#2482), added to the carrier's by @ref drop_stats. It
     *         sheds nothing inbound for backpressure, so it has no `dropped_rx` word. */
    drop_tally_t<drop_classes_t{.dropped_rx = false}> drops_;
    std::uint64_t mark_ = 0;     /**< @brief Responder: the highest counter accepted (§4). */
    std::uint64_t addr_ = 0;     /**< @brief Where this link's traffic goes: the configured peer on
                                      DIAL, the authenticated source on LISTEN. */
    std::uint64_t now_ = 0;      /**< @brief The last `now` @ref sweep was given. */
    std::uint64_t retry_at_ = 0; /**< @brief DIAL: the retry deadline; 0 none. */
    /** @brief The handshake's end, by role: the attempt deadline on DIAL, the pending expiry on
     *         LISTEN; 0 none, and 0 whenever no handshake is in flight. */
    std::uint64_t ends_at_ = 0;
    std::uint64_t born_ = 0; /**< @brief The `now` the current session is aged from. */

    /** @brief The carrier, built last and destroyed first, so its receive thread is joined
     *         before anything it calls into goes. */
    std::optional<Carrier> carrier_;
};

/**
 * @brief The transport factory of the Noise link over a datagram carrier (#2064, #3336): one
 *        `noise_link_t<B, Host, Carrier>` per connection, built from a connection SPEC whose
 *        kind-private keys only this factory reads (reference/19, the lean rule; reference/23
 *        leaves their spellings to the kind).
 *
 * Register it under a kind name the application picks, and declare a module per role:
 *
 *     static const tr::net::udp_config_t carrier{.wait = net.wait_module()};
 *     net.register_transport_type(
 *         "noise", tr::net::noise_transport_factory<tr::net::udp_transport_t>(host, carrier));
 *     (void)net.register_module("noise-server", "noise", tr::net::conn_role_t::LISTEN);
 *
 * | key | type | @ref tr::net::noise_config_t field |
 * | --- | --- | --- |
 * | `psk` | NAME, required | `psk_ref`: the key-store name the host resolves; never the key |
 *
 * The deadlines are not SPEC keys. A SPEC that still carries one of the removed deadline keys
 * (`retry`, `retry_cap`, `attempt`, `pending_expiry`, `rekey_after`, `reject_after`), under any
 * value type, is refused with `SCHEMA_NOT_FOUND` (the key is not in this kind's schema), as a
 * retired `quic` or `webtransport` key is, and the refusal names it: building it on deadlines it
 * did not ask for would hide the change. The deadlines are the host's one set
 * (@ref tr::net::noise::timing_t), shared by every link built here, in the units of the `now`
 * the application passes to the node's `transport_vertex_t::sweep` (milliseconds on a node
 * with self-heal links). The universal `max_frame` is the largest Tracer frame, so the carrier
 * admits `max_frame + 25` bytes (reference/23 §3); 0 leaves the carrier's own cap.
 *
 * DIAL needs `addr` and a nonzero `port`, LISTEN the `port` key, and both `psk`: a missing one
 * answers `TYPE_MISMATCH`. The static key, the peer key for an IKpsk2 link-up, the verifier and
 * the link list are the host's (@ref tr::net::noise::link_host), never config. A link that does
 * not come up (a name the key store does not hold, a static key not installed, an exhausted
 * state store, a carrier that does not bind) answers `TRANSPORT_DOWN`, and a refused
 * draw from the receiving vertex's store `BACKPRESSURE`. The link runs its own attempts on
 * `now`, so a DIAL connection is built when its SPEC is written and is not engine-managed
 * (register it without `self_heal_dial`). Re-runnable: each run builds a fresh link.
 *
 * @tparam Carrier The datagram carrier, built as `Carrier(bind_port, addr, peer_port, config)`
 *                 with `config` a copy of @p carrier whose `max_frame` the SPEC sets: a
 *                 `udp_transport_t` and its `udp_config_t`.
 * @tparam B       The crypto backend; the build's by default.
 * @tparam Host    The application's seams (@ref tr::net::noise::link_host<Host, B>). A
 *                 @ref tr::net::noise::mark_store host keeps the PSK name for the link's life,
 *                 longer than the raw config lives, so it is refused at compile time: build
 *                 such a link directly.
 * @tparam Config  The carrier's config type.
 * @param host    Shared by every link built here; must outlive them. A link calls `verify`,
 *                `ephemeral` and `next_counter` with its own lock released, per link serial and
 *                across links concurrent, and its other seams under its lock
 *                (@ref tr::net::noise::link_host), so a host shared by several links serialises
 *                itself.
 * @param carrier The carrier config every link starts from: its `memory` is also the Noise
 *                link's (the session block from `state`, a send block from `io`: the receiving
 *                link pays), and its wait module, if any, carries every link built here. Must
 *                outlive every link built here.
 * @return The factory for `transport_vertex_t::register_transport_type`.
 */
template <class Carrier, noise::crypto_backend B = noise::default_crypto_t, class Host,
          class Config>
    requires noise::datagram_carrier<Carrier> && noise::link_host<Host, B>
[[nodiscard]] transport_factory_t noise_transport_factory(Host& host, const Config& carrier) {
    static_assert(!noise::mark_store<Host>,
                  "a mark-store host keeps the PSK name for the link's life, beyond the raw "
                  "config's; build such a link directly");
    using link_t = noise_link_t<B, Host, Carrier>;
    return [host = &host, base = &carrier](const conn_settings_t& s,
                                           const wire::tlv_node_t* raw_config,
                                           mem::block_source_t& src) -> transport_result_t {
        const wire::config_reader_t reader(raw_config);
        const std::optional<std::string_view> psk = reader.name("psk");
        const bool dial = s.role == conn_role_t::DIAL;
        if (const std::string_view key = psk ? missing_endpoint_key(s) : "psk"; !key.empty())
            return refuse_key(graph::status_t::TYPE_MISMATCH, key);
        // The deadline keys removed by #3412 are refused, never skipped (the host's
        // timing() holds the deadlines now).
        for (const std::string_view key : noise::kRemovedDeadlineKeys)
            if (reader.has(key)) return refuse_key(graph::status_t::SCHEMA_NOT_FOUND, key);
        Config config = *base;
        if (s.max_frame != 0) config.max_frame = s.max_frame + noise::kTransportOverhead;
        const noise_config_t nc{.psk_ref = *psk, .max_frame = s.max_frame, .memory = base->memory};
        mem::poly_ptr_t<link_t> link =
            mem::make_poly<link_t>(src, s.role, *host, nc, dial ? std::uint16_t{0} : s.port, s.addr,
                                   dial ? s.port : std::uint16_t{0}, config);
        if (!link) return std::unexpected(graph::status_t::BACKPRESSURE);
        if (!link->ok()) return std::unexpected(graph::status_t::TRANSPORT_DOWN);
        return transport_ptr_t(std::move(link));
    };
}

}  // namespace tr::net
