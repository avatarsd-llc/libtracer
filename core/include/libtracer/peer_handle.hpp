/**
 * @file
 * @brief The per-peer link identity's link-side constant, without the transport seam that mints it.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The per-peer LINK IDENTITY's link-side constant, in a header of its own so a consumer can
 * name it without depending on the transport seam that mints the identity. `transport.hpp`
 * includes this and re-exports every name below.
 *
 * The identity itself, `tr::net::peer_handle_t`, is defined in `pair.hpp` (#1700), as a
 * distinct type over the PAIR: it is carried THROUGH the L4 resolve seam —
 * `graph::op_resolver_t::resolve` takes one, and the operation's ACL subject is derived from
 * it at the terminus (#375 Part 2 / #1266, ADR-0082) — so a graph header names it through the
 * wire-layer PAIR header and includes nothing from the net plane. So does `kPeerNameChars`, the
 * subject scratch the terminus derives into. This header includes that one, so every
 * spelling that reached it here still does.
 */
#pragma once

#include <atomic>
#include <cstdint>

#include "libtracer/pair.hpp"

namespace tr::net {

/**
 * @brief The handle a link with no meaningful per-peer identity mints at link-up (#1294
 *        ruling 3) — one constant peer, valid for the link's whole life.
 *
 * A point-to-point kind exposing the bus facet for one peer, and a test double that carries
 * exactly one far side, hand this down rather than an invalid handle: the seam is UNIVERSAL,
 * so the "no peer identity here" case costs one constant at link-up instead of a branch in
 * every consumer.
 */
inline constexpr peer_handle_t kSolePeerHandle{0, 1};

/** @brief The generation after @p gen: one more, and never 0, which names no peer. */
[[nodiscard]] constexpr std::uint32_t next_generation(std::uint32_t gen) noexcept {
    return gen + 1 + static_cast<std::uint32_t>(gen + 1 == 0);
}

/**
 * @brief A generation no link of this process has drawn: never 0, which names no peer.
 *
 * One counter for the process, so a link made again does not start at a value the one before it
 * used. Drawn on cold paths only; a send loads the word it was drawn into. A value repeats after
 * 2^32 draws process-wide, shared by all links.
 */
[[nodiscard]] inline std::uint32_t draw_generation() noexcept {
    static constinit std::atomic<std::uint32_t> next{1};
    std::uint32_t gen = 0;
    do gen = next.fetch_add(1, std::memory_order_relaxed);
    while (gen == 0);
    return gen;
}

/**
 * @brief The generation a send is for: the one token @p to carries, or for a token that
 *        carries none @p word's now. Read at the send's entry, and compared with @p word where
 *        the frame enters the egress.
 */
[[nodiscard]] inline std::uint32_t generation_for(const std::atomic<std::uint32_t>& word,
                                                  std::uint64_t to) noexcept {
    const std::uint32_t gen = peer_handle_t::from_bits(to).generation;
    return gen != 0 ? gen : word.load(std::memory_order_acquire);
}

/**
 * @brief A link's epoch: which of its successive connections a send, a reply or an edge is for.
 *
 * One word per link. It moves when the link's connection departs (a flat server: when its
 * last open session does) and at no other time, so an arrival does not change it and what was
 * made while nobody was connected is for whoever connects next. Every value is drawn
 * from the process's one counter (@ref draw_generation), so a link made again has another one. The
 * owner moves it before the departed connection's egress closes; a sender compares it where the
 * frame enters the egress.
 */
class link_epoch_t {
   public:
    /** @brief The @ref handle index: no session slot's, so an epoch never equals a session's
     *         handle. */
    static constexpr std::uint32_t kIndex = 0xFFFFFFFFu;

    /** @brief The epoch as the handle a reply token or an edge carries. Read inside a receive
     *         callback it is the delivering connection's: its departure follows on. */
    [[nodiscard]] peer_handle_t handle() const noexcept {
        return peer_handle_t{wire::pair_t{.index = kIndex, .generation = of(0)}};
    }

    /** @brief The epoch a send is for (@ref generation_for). */
    [[nodiscard]] std::uint32_t of(std::uint64_t to) const noexcept {
        return generation_for(word_, to);
    }

    /** @brief The connection departed. One mover at a time: the owner serializes its
     *         departures. */
    void move() noexcept { word_.store(draw_generation(), std::memory_order_release); }

    /** @brief The word @ref of compares with, for a sender inside the egress. */
    [[nodiscard]] const std::atomic<std::uint32_t>& word() const noexcept { return word_; }

   private:
    std::atomic<std::uint32_t> word_{draw_generation()}; /**< @brief Never 0. */
};

}  // namespace tr::net
