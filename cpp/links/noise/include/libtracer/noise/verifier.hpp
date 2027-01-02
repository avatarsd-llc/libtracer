/**
 * @file
 * @brief The verifier-policy seam of a Noise link (RFC-0038 §6.9, §6.10, #1994): a proven
 *        remote static key and an opaque credential become a subject token, or a refusal, and
 *        the policy can end every session bound to a key.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The library surface is three things, and this header declares all of it:
 *
 *  - the **credential**, an opaque byte string borrowed for one call. Nothing in the library
 *    reads it; it is handed to the policy as the handshake delivered it;
 *  - **`verify(static_key, credential)`**, the policy's answer: a @ref tr::net::noise::subject_t
 *    or a refusal (`std::nullopt`). A Noise link's hand-off point asks it with the remote static
 *    key a handshake has proven, before the handshake's next public-key step. The identity
 *    patterns (#3336) call that point once per handshake on each side; until they land, no
 *    handshake in the library proves a static key, so nothing asks it;
 *  - **`revoke(static_key)`**, @ref tr::net::noise::link_list_t::revoke, the policy's call into
 *    the binding: every session bound to the key, on every Noise link on the list, ends at once.
 *
 * @section verifier_host Where the policy plugs in
 *
 * The policy is a compile-time choice (ADR-0086 Decision 3): the link's `Host`
 * (@ref tr::net::noise::link_host) answers `verify` itself, usually by forwarding to the
 * application's own policy (the library ships the seam and no policy), and names the one
 * @ref tr::net::noise::link_list_t through `link_list()`. Such a host is an
 * @ref tr::net::noise::identity_host; the link pays no indirect call for `verify`. Everything a
 * policy decides with (anchor sets, peer lists, grants, pins, revocation records) is the policy's
 * own state, drawn from its own source. The library holds none of it.
 *
 * The subject the policy returns is the link's per-peer subject: the link captures it with each
 * frame it decrypts and answers that copy through `transport_t::peer_subject` while it delivers
 * the frame, the terminus hands it to
 * `graph_hooks_t::subject_lookup`, and the ACL judges it (ADR-0018). It is never sent and is
 * not an address (ADR-0082).
 *
 * @section verifier_none No policy is not trust on first use
 *
 * A node that installs no `subject_lookup` hook is open: `graph_t::acl_enforced()` is false and
 * no subject is judged, whatever the links prove. That is not trust on first use. It is no
 * access control at all. Trust on first use is a policy like any other: the application writes
 * it behind this seam, and installs it beside a `subject_lookup` hook and an ACL that grant its
 * subjects their rights.
 *
 * @section verifier_threads Threads and locks
 *
 * `verify` runs under the asking link's lock, on whatever thread drives that link (its
 * carrier's receive thread, a sender, `sweep`), and several links may ask at once: a policy
 * serialises itself. `revoke` takes the list's lock and then each link's lock in turn. So a
 * policy never calls `revoke` from inside `verify`, and never holds its own lock while it calls
 * `revoke`. The order RFC-0038 §6.10 requires is: change the policy's state so that `verify`
 * refuses the key (under the policy's lock), release that lock, then call `revoke`. A link-down
 * notifier that runs from `revoke` must not construct or destroy a Noise link of the same list.
 */
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "libtracer/core/peer_handle.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/noise/security_noise_crypto.hpp"

namespace tr::net::noise {

/** @brief A remote static key a handshake proved: 32 bytes, in X25519 form (RFC-0038 §6.2). */
using static_key_t = key32_t;

/** @brief The largest subject token, in bytes: the host's peer-name size (RFC-0038 §10.2). */
inline constexpr std::size_t kSubjectChars = kPeerNameChars;

/**
 * @brief A subject token: 1 to @ref tr::net::noise::kSubjectChars bytes, held by value.
 *
 * What a verifier policy answers for an accepted key and credential, and what the link then
 * answers as its per-peer subject. An empty token names nobody, so @ref of refuses it: a link
 * with no subject falls back to its own name, and a policy cannot ask for that by accident.
 */
class subject_t {
   public:
    /** @brief The token @p s, or nothing when @p s is empty or longer than @ref
     * tr::net::noise::kSubjectChars. */
    [[nodiscard]] static constexpr std::optional<subject_t> of(std::string_view s) noexcept {
        if (s.empty() || s.size() > kSubjectChars) return std::nullopt;
        subject_t t;
        for (std::size_t i = 0; i < s.size(); ++i) t.chars_[i] = s[i];
        t.size_ = static_cast<std::uint8_t>(s.size());
        return t;
    }

    /** @brief The token's bytes; empty only for a default-constructed value. */
    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return {chars_.data(), size_};
    }

    /** @brief Whether this holds no token (a default-constructed value). */
    [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0; }

    /** @brief Two tokens are equal when their bytes are. */
    [[nodiscard]] friend constexpr bool operator==(const subject_t& a,
                                                   const subject_t& b) noexcept {
        return a.view() == b.view();
    }

   private:
    std::array<char, kSubjectChars> chars_{}; /**< @brief The token's bytes. */
    std::uint8_t size_ = 0;                   /**< @brief How many of them are used. */
};

/**
 * @brief A verifier policy (RFC-0038 §6.9): `verify(static_key, credential)` answers a subject
 *        token, or `std::nullopt` for a refusal.
 *
 * `static_key` is the remote static key the handshake proved. `credential` is the peer's opaque
 * credential, 0 to `C` bytes, borrowed for the call; empty when the peer presented none. Nothing
 * else crosses the seam. A policy that reads a key out of the credential checks that it names
 * `static_key` (an ed25519 key mapped by RFC-0038 §6.2 first).
 */
template <class V>
concept verifier_policy =
    requires(V& v, const static_key_t& static_key, std::span<const std::byte> credential) {
        { v.verify(static_key, credential) } -> std::same_as<std::optional<subject_t>>;
    };

class link_list_t;

/**
 * @brief The hook every Noise link of an @ref tr::net::noise::identity_host carries: its place on
 * the module's one @ref tr::net::noise::link_list_t, and the per-link half of `revoke`.
 *
 * Two words per link: the next link, and the link's revoke step. The step is needed because one
 * list holds links of different template types (one host, several carriers), and a link has no
 * other way to name its own: the alternative is a new virtual on `transport_t`, in core, for a
 * key type core does not know. `revoke` is a control-plane walk and never touches a data path.
 * The link joins its host's list when it is built and leaves it first thing when it is
 * destroyed, before any of its state goes.
 */
class revocable_link_t {
   public:
    /**
     * @brief The per-link half of `revoke`: end every session @p self holds for @p key
     *        (RFC-0038 §6.10 steps 1 to 4) under the link's own lock, and fire its link-down
     *        notifier with that lock released. A link that holds another key, or none, changes
     *        nothing.
     * @return How many handshake steps in flight it ended, whatever their key: a step runs its
     *         crypto with the link's lock released, so a revoke ends it rather than read the key
     *         it is proving (#3600). 0 or 1 for a Noise link over a datagram carrier.
     */
    using revoke_fn_t = std::size_t (*)(revocable_link_t& self, const static_key_t& key);

    revocable_link_t(const revocable_link_t&) = delete;
    revocable_link_t& operator=(const revocable_link_t&) = delete;

   protected:
    revocable_link_t() = default;
    ~revocable_link_t() = default;

    /** @brief Put this link on @p list, with its revoke step @p fn. Called once, by the link's
     *         constructor. */
    void join(link_list_t& list, revoke_fn_t fn) noexcept;
    /** @brief Take this link off @p list, the one it joined. Called first thing by the link's
     *         destructor, so no `revoke` reaches a link being destroyed. */
    void leave(link_list_t& list) noexcept;

   private:
    friend class link_list_t;

    revoke_fn_t revoke_ = nullptr;     /**< @brief This link's revoke step. */
    revocable_link_t* next_ = nullptr; /**< @brief The next link on the list. */
};

/**
 * @brief The Noise links of one module instance (RFC-0038 §6.10): one head, walked by
 *        @ref revoke. Not an index: the walk compares the key each link already holds.
 *
 * The application keeps one, names it through its host's `link_list()`, and the policy (or the
 * application on its behalf) calls @ref revoke on it. It must outlive every link on it.
 */
class link_list_t {
   public:
    link_list_t() = default;
    link_list_t(const link_list_t&) = delete;
    link_list_t& operator=(const link_list_t&) = delete;

    /**
     * @brief `revoke(static_key)`: end, at once, every session bound to @p key on every link on
     *        this list (RFC-0038 §6.10).
     *
     * On each link whose held remote static key equals @p key: every session and the handshake
     * slot are discarded and their keys wiped; a DIAL link goes `dormant` and is held refused
     * (it starts no attempt until `release_refused()`); a LISTEN link keeps listening; the
     * link-down notifier fires, so the peer's subscriptions are evicted. Nothing is sent to the
     * peer. A key no link holds changes nothing and costs one walk. A handshake step running on
     * a link when the walk reaches it ends too, whatever its key, publishes nothing, and is
     * counted in @ref steps_cancelled (#3600).
     *
     * The next handshake is refused by `verify`, not here: this keeps no deny list. Call it only
     * after the policy refuses @p key, never from inside `verify` and never while holding the
     * policy's own lock (see "Threads and locks" above). It holds this list's lock while each
     * link's link-down notifier runs, so a notifier that runs from it must not construct or destroy
     * a Noise link of this list. No timer: it runs synchronously on the caller's thread.
     */
    void revoke(const static_key_t& key) {
        const std::lock_guard lock(mu_);
        for (revocable_link_t* l = head_; l != nullptr; l = l->next_)
            cancelled_ += l->revoke_(*l, key);
    }

    /** @brief How many handshake steps in flight a `revoke` on this list has ended, whatever
     *         their key, since the list was built: one count for the module, not per link
     *         (#3600). A rising count is revokes racing handshakes; each one costs its peer a
     *         new attempt. */
    [[nodiscard]] std::size_t steps_cancelled() const {
        const std::lock_guard lock(mu_);
        return cancelled_;
    }

    /** @brief How many links are on the list: one walk. */
    [[nodiscard]] std::size_t size() const {
        const std::lock_guard lock(mu_);
        std::size_t n = 0;
        for (const revocable_link_t* l = head_; l != nullptr; l = l->next_) ++n;
        return n;
    }

   private:
    friend class revocable_link_t;

    mutable tr::mutex_t mu_;           /**< @brief Guards the chain and serialises walks. */
    revocable_link_t* head_ = nullptr; /**< @brief The first link; null when none. */
    std::size_t cancelled_ = 0;        /**< @brief See @ref steps_cancelled; under `mu_`. */
};

inline void revocable_link_t::join(link_list_t& list, revoke_fn_t fn) noexcept {
    const std::lock_guard lock(list.mu_);
    revoke_ = fn;
    next_ = list.head_;
    list.head_ = this;
}

inline void revocable_link_t::leave(link_list_t& list) noexcept {
    const std::lock_guard lock(list.mu_);
    revocable_link_t** at = &list.head_;
    while (*at != nullptr && *at != this) at = &(*at)->next_;
    if (*at == this) *at = next_;
    next_ = nullptr;
}

/**
 * @brief A link host that carries identity: it answers `verify` (@ref
 * tr::net::noise::verifier_policy) and names the @ref tr::net::noise::link_list_t its links join
 * (`link_list()`).
 *
 * A Noise link whose host is one has the hand-off point that asks `verify`, delivers a frame only
 * under the subject captured with it, can be held refused, and is reachable by `revoke`. A host
 * that is not one builds a link that does none of this, exactly as before the seam.
 */
template <class H>
concept identity_host = verifier_policy<H> && requires(H& h) {
    { h.link_list() } -> std::same_as<link_list_t&>;
};

}  // namespace tr::net::noise
