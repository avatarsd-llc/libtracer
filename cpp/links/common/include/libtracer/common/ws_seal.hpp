/**
 * @file
 * @brief The seam between a WebSocket link and a binding that seals its messages (#2296): what
 *        the ws module offers and the noise module implements, so that neither names the other.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "libtracer/common/egress.hpp"
#include "libtracer/core/function_ref.hpp"
#include "libtracer/core/view.hpp"

namespace tr::net {

/** @brief What a WebSocket end keeps for its seal (@ref ws_seal_t), one per connection. */
struct ws_seal_slot_t {
    void* state = nullptr; /**< @brief The seal's own state of the connection; null: none. */
    /** @brief The largest message the connection may deliver now, fragments summed. The seal
     *         moves it on the driving thread. */
    std::uint32_t bound : 31 = 0;
    /** @brief One bit the seal keeps of the connection, on the driving thread: the Noise link's
     *         challenge epoch (reference/23 §13.8). */
    std::uint32_t epoch : 1 = 0;
};
static_assert(sizeof(ws_seal_slot_t) <= 2 * sizeof(void*),
              "the epoch bit shares the bound's word: no byte more per connection");

/**
 * @brief A binding that seals every message of a WebSocket end: the Noise link's half of
 *        reference/23 §13 (`%libtracer/noise/transport_noise_ws.hpp`), in a build that binds
 *        `config_t::kWsSeal` (#2296).
 *
 * An end built with one speaks one WebSocket subprotocol, required on both sides, and nothing
 * but the seal's messages: each whole binary message is handed to @ref open, and a frame
 * the router sends is sealed by @ref seal in the one block it is written from, once per
 * receiver, when it is written. So nonces and key changes follow the order on the wire, and a
 * frame shed from its lane is never sealed. The seal keeps its state of a connection in a
 * @ref ws_seal_slot_t. An end built without one is a plain WebSocket link.
 *
 * @ref open, @ref opened and @ref gone run on the end's driving thread with no lock of the end
 * held; @ref admits runs on any thread, and @ref seal on any thread inside the connection's
 * writer role, so a lock it takes is never held around a send.
 */
class ws_seal_t : public egress_finisher_t {
   public:
    /** @brief A server accepted the connection @p at , of generation @p gen , which has sent
     *         nothing yet: called in the order the generations were drawn, before any upgrade. */
    virtual void accepted(std::uint32_t at, std::uint32_t gen, ws_seal_slot_t& slot) = 0;
    /** @brief The connection @p at , of generation @p gen , has agreed the subprotocol and its
     *         upgrade is complete: on a server its 101 is written, so the seal may send. */
    virtual void opened(std::uint32_t at, std::uint32_t gen, ws_seal_slot_t& slot) = 0;
    /**
     * @brief One whole message of the connection @p at, in the segment it was received into,
     *        which nothing else refers to: the seal opens it in place.
     * @return The frame inside it, delivered next; empty when there is none to deliver.
     */
    [[nodiscard]] virtual view::view_t open(std::uint32_t at, std::uint32_t gen,
                                            ws_seal_slot_t& slot, view::view_t message) = 0;
    /** @brief Whether a frame of @p bytes may be sent at all; false has counted it. */
    [[nodiscard]] virtual bool admits(std::size_t bytes) = 0;
    /**
     * @brief Seal @p frame into @p out, which is its size and @ref kSealBytes. @p frame lies
     *        outside @p out or at @ref kSealHead in it. An empty one is the seal's own message
     *        (`send_empty`).
     * @return False when the connection cannot send it: the end counts the drop.
     */
    [[nodiscard]] virtual bool seal(ws_seal_slot_t& slot, std::span<const std::byte> frame,
                                    std::span<std::byte> out) = 0;
    /** @brief The connection ended: release its state. */
    virtual void gone(ws_seal_slot_t& slot) noexcept = 0;

    /** @brief What sealing adds to a frame (reference/23 §3: type, nonce and tag). */
    static constexpr std::size_t kSealBytes = 25;
    /** @brief Of those, the bytes before the frame's (the type and the nonce). */
    static constexpr std::size_t kSealHead = 9;

    /** @brief Seal and mask the WebSocket frame @p frame for the @ref ws_seal_slot_t @p at , as
     *         its first write (the ws module's). */
    [[nodiscard]] bool finish(void* at, std::span<std::byte> frame) final;

   protected:
    /** @brief Destroyed only as the link it is part of. */
    ~ws_seal_t() = default;
};

/** @brief Writes a message's bytes into the span it is given; false sends nothing. */
using ws_fill_t = function_ref_t<bool(std::span<std::byte>)>;

}  // namespace tr::net
