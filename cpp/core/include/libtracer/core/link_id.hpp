/**
 * @file
 * @brief The node-scoped interned link identity that keys the subscriber index, and the
 *        pair a remote edge delivers over.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The NODE-SCOPED interned LINK IDENTITY the subscriber index is keyed by, in a header
 * of its own so the transport plane can name it without depending on `graph.hpp`, and
 * so `graph.hpp` can name it without growing a second include.
 *
 * WHY IT IS ITS OWN TYPE (#1266 / #1417). It is NOT `tr::net::peer_handle_t`. A handle is
 * meaningful only to the link that minted it, so two links each minting
 * `tr::net::kSolePeerHandle` name different peers with equal handles — which is precisely
 * why #1366 refused to key the index on one. A `link_id_t` is minted by `graph_t` from a
 * node-scoped dense slot space against the link's ADMITTED-OVER NAME, so two links always
 * get two ids and the identity means the same thing everywhere in the node.
 */
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

#include "libtracer/core/config.hpp"
#include "libtracer/core/pair.hpp"
#include "libtracer/core/peer_handle.hpp"

namespace tr::graph {

/**
 * @brief A link's interned identity — the token `graph_t::subscribe_wire` carries so the
 *        subscriber index never hashes a name (#1266).
 *
 * `(slot, generation)`, the same node-local-index-plus-validate-on-use-stamp primitive the
 * in-tree edge binding (#830), the RFC-0024 vref and `tr::net::peer_handle_t` already mint.
 * The slot addresses the index's dense entry directly; the stamp is what makes a token that
 * outlived its link SAFE rather than merely unlucky — a released slot's stamp moves, so a
 * stale token fails to validate and the index falls back to interning the name it was handed.
 *
 * That fallback is the whole safety argument. A carried token is an OPTIMISATION: every door
 * that takes one also takes the name, and a token that is absent, stale, or simply wrong for
 * the name in hand costs a lookup and never a wrong entry. #1071 and #943 exist to keep a
 * departing link's edges reachable, and nothing here may put one out of reach.
 *
 * A default-constructed token is the "no token, intern by name" value, which is what every
 * caller that does not carry one passes and what the index sees today.
 */
struct link_id_t {
    /** @brief The index's dense slot; meaningless without @ref generation. */
    std::uint32_t slot = 0;
    /** @brief The validate-on-use stamp; `0` is reserved to mean "no token". */
    std::uint32_t generation = 0;

    /** @brief True iff this token could name a live index entry (a zero stamp never does). */
    [[nodiscard]] constexpr bool valid() const noexcept { return generation != 0; }

    /** @brief The token's whole identity as one integer — the word a lock-free per-link
     *         cache publishes with a single store, so a reader can never pair one link's
     *         slot with another's stamp (the field-tearing shape #882 fixed one seam out). */
    [[nodiscard]] constexpr std::uint64_t bits() const noexcept {
        return (static_cast<std::uint64_t>(generation) << 32) | slot;
    }

    /** @brief The inverse of @ref bits. */
    [[nodiscard]] static constexpr link_id_t from_bits(std::uint64_t bits) noexcept {
        return link_id_t{static_cast<std::uint32_t>(bits), static_cast<std::uint32_t>(bits >> 32)};
    }

    /** @brief Tokens compare by identity — same slot AND same stamp. */
    [[nodiscard]] friend constexpr bool operator==(link_id_t, link_id_t) noexcept = default;
};

static_assert(sizeof(link_id_t) == 8, "the carried link token stays an 8-byte POD");
static_assert(std::is_trivially_copyable_v<link_id_t>);

/**
 * @brief The link a remote subscriber edge delivers over, named by pairs (#1941, #1622 L6):
 *        the slot of the link's connection vertex, and the bus peer's handle under it.
 *
 * What a remote edge stores in place of the link NAME it used to store, and so the
 * identity a delivery resolves. Resolving it is a pair deref, not a name scan: the
 * connection vertex's slot selects the registry slot bound to it, and on a bus door the
 * peer's handle selects the peer (`tr::net::bus_link_t::peer_link_of`). L4 never
 * interprets either; the transport plane fills them at admission and reads them back at
 * delivery. The link's NAME, which the session seam and the departure index still key by,
 * is asked of the link object off the delivery path (`graph_hooks_t::link_name`).
 *
 * **Why the connection vertex's slot and not its whole PAIR.** A connection vertex is keyed
 * by its mount and keeps its slot for the graph's life: retiring it (a deleted connection)
 * moves the slot's generation, and the same mount revives it in place. So the slot alone
 * stands for the mount's name.
 *
 * **Which link an edge belongs to** is `belongs_to`: the slot, and the peer's whole
 * handle, generation included. A flat link's edge carries the link's epoch there, which names
 * one of its successive connections, and the link as a whole is all of them. A bus peer's NAME
 * carries its tenancy (`p<slot>~<gen>`), so a reused slot is a different session, and the handle
 * compare is the name compare with the name taken out: a departure evicts exactly the edges its
 * session admitted.
 *
 * A default-constructed value names no link (@ref valid is false).
 */
struct link_pair_t {
    /** @brief The @ref conn value that names no connection vertex. */
    static constexpr std::uint32_t kNoConn = 0xFFFFFFFFu;

    /** @brief The slot of the link's connection vertex; @ref kNoConn ⇒ no link. */
    std::uint32_t conn = kNoConn;
    /** @brief The bus peer under it, or on a flat link the epoch the edge was made in
     *         (`tr::net::link_epoch_t`); not valid ⇒ the link itself. */
    net::peer_handle_t peer{};

    /** @brief True iff this names a link. */
    [[nodiscard]] constexpr bool valid() const noexcept { return conn != kNoConn; }

    /** @brief Exact equality, generation included; an invalid pair equals another one,
     *         which is why eviction asks @ref belongs_to. */
    [[nodiscard]] friend constexpr bool operator==(link_pair_t, link_pair_t) noexcept = default;
    /** @brief True iff this names the link itself, one of its epochs or none, and no bus peer. */
    [[nodiscard]] constexpr bool whole_link() const noexcept {
        return no_peer(peer) || peer.index == net::link_epoch_t::kIndex;
    }
    /** @brief True iff this names a LASTING name of a session below the link, whoever has it now
     *         (`tr::net::peer_names_t`, RFC-0031 Amendment 1): @ref peer is that name's id. */
    [[nodiscard]] constexpr bool named() const noexcept {
        return kLastingNames != 0 && peer.generation == 0 && peer.index != 0;
    }
    /** @brief True iff @p p names nobody: neither a session nor a lasting name. */
    [[nodiscard]] static constexpr bool no_peer(net::peer_handle_t p) noexcept {
        return !p.valid() && (kLastingNames == 0 || p.index == 0);
    }
    /** @brief This link in no one of its connections: a flat link's epoch dropped, a bus peer's
     *         handle kept. */
    [[nodiscard]] constexpr link_pair_t without_epoch() const noexcept {
        return whole_link() ? link_pair_t{.conn = conn} : *this;
    }
    /** @brief True iff this and @p o name one address: the same slot, and the same bus peer or
     *         the link itself, whichever epoch each was made in. */
    [[nodiscard]] constexpr bool same_address(link_pair_t o) const noexcept {
        return conn == o.conn && (peer == o.peer || (whole_link() && o.whole_link()));
    }
    /** @brief True iff this, an edge's link, belongs to @p link: the same slot, and the same
     *         peer (see above). An edge of any epoch, or through a lasting name, belongs to the
     *         link itself, an @p link that names no peer, and an edge made on the link itself,
     *         in no epoch, belongs to whichever connection departs; a bus peer's edge only to
     *         its peer. */
    [[nodiscard]] constexpr bool belongs_to(link_pair_t link) const noexcept {
        return valid() && conn == link.conn &&
               (peer == link.peer || (no_peer(link.peer) && (whole_link() || named())) ||
                (no_peer(peer) && link.whole_link()));
    }
};

static_assert(sizeof(link_pair_t) == 12, "a remote edge's link is a slot and a peer handle");
static_assert(std::is_trivially_copyable_v<link_pair_t>);

/**
 * @brief What the transport plane hands a remote SUBSCRIBE about the link it arrived on: the
 *        index token and the delivery pair.
 *
 * The two answer different questions. @ref token is the subscriber index's subscript, an
 * optimisation the index validates against the name (see @ref link_id_t). @ref link is where
 * the edge delivers, and it is the edge's only record of that: an edge admitted without one
 * has nowhere to deliver and is refused.
 */
struct carried_link_t {
    link_id_t token{};  /**< @brief The index token; default ⇒ the index interns the name. */
    link_pair_t link{}; /**< @brief The pair the edge delivers over; default ⇒ none. */
    /** @brief The link's mount path, as packed segment records: the head of the path this node
     *         spells the arrival with (RFC-0021 Amendment 2 rule 2). Borrowed for the call. */
    std::span<const std::byte> mount{};
    /** @brief The segment below @ref mount, for a peer of a peer-named link; else empty. */
    std::string_view peer{};
    /** @brief The peer's lasting name (RFC-0031 Amendment 1), which is then its segment instead
     *         of @ref peer; @ref lasting_n characters. No bytes in a build without them. */
    std::array<char, kLastingNames != 0 ? net::kPeerNameChars : 0> lasting{};
    /** @brief How many characters of @ref lasting are the name; 0: it has none. */
    std::uint8_t lasting_n = 0;
    /** @brief The link is a listener whose peers have no names. */
    bool unnamed_peers = false;

    /** @brief The peer's segment: its name in effect. */
    [[nodiscard]] std::string_view peer_segment() const noexcept {
        if constexpr (kLastingNames != 0)
            if (lasting_n != 0) return {lasting.data(), lasting_n};
        return peer;
    }
};

/** @brief A lasting name in a build that keeps none: takes what a hook gives and stores nothing. */
struct no_lasting_name_t {
    constexpr no_lasting_name_t() = default;
    /** @brief Drop @p name. */
    template <class T>
        requires std::convertible_to<const T&, std::string_view>
    explicit(false) constexpr no_lasting_name_t(const T&) noexcept {}
    /** @brief No name. */
    explicit(false) constexpr operator std::string_view() const noexcept { return {}; }
};
/** @brief A lasting name that a result carries (RFC-0031 Amendment 1). It reads and is set as a
 *         `std::string_view`; in a build whose `config_t::kLastingNames` is 0 it has no size. */
using lasting_name_t = std::conditional_t<kLastingNames != 0, std::string_view, no_lasting_name_t>;

/**
 * @brief The LASTING-NAMES seam (RFC-0031 Amendment 1, #3513): what the net plane answers about
 *        the names its sessions have, for the edges that deliver to a name.
 *
 * Installed by `tr::net::fwd_router_t`. A link's pair names a session, a name
 * (`%link_pair_t::named`) or the link itself.
 */
struct peer_names_seam_t {
    /** @brief The pair of the lasting name @p link stands for: the one its session has, or the
     *         one a rename moved it to. @p link's own mount and no peer when there is none.
     *         Lock-free: asked under graph locks. */
    link_pair_t (*entry)(void* ctx, link_pair_t link);
    /** @brief The pair a permanent edge delivers to, kept across departures: the name the
     *         session @p link has, or for a @p link that names no peer the name @p name, which
     *         waits for its first session. No `%link_pair_t::named` answer: there is no such
     *         name, or no room for it. May ask the graph: called with no graph lock held.
     *         @ref settle follows a named answer, once the edge is in the graph or refused. */
    link_pair_t (*keep)(void* ctx, link_pair_t link, std::string_view name);
    /** @brief The edge that @ref keep answered @p kept for is in the graph, or never will be. */
    void (*settle)(void* ctx, link_pair_t kept);
    /** @brief The name @p link shows in a path: its lasting name, or its session's own; for a
     *         @p link that names no peer, the mount's qualified name. Empty when unknown. */
    std::string_view (*spell)(void* ctx, link_pair_t link, std::span<char> scratch);
};
/** @brief The seam as a hook: its table of functions (@ref peer_names_seam_t). */
using peer_names_fn_t = const peer_names_seam_t*;

}  // namespace tr::graph
