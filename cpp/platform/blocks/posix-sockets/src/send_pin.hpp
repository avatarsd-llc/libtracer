/**
 * @file
 * @brief The by-reference send policy and its pin: what a stream write hands the socket layer
 *        so that the layer may keep the payload by reference until the peer acknowledges it
 *        (#3353).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Freestanding: the stream endpoint includes it through socket_send.hpp, and the lwip-raw
 * block's TCP write includes it on a target with no socket headers.
 *
 * **The policy is compile-time and off by default** (maintainer ruling of 2026-12-25 on
 * #3353). A platform whose socket layer sends by reference sets `LIBTRACER_SEND_BY_REF_MIN`
 * to the smallest payload it sends that way; no platform sets it today, so @ref kSendByRefMin
 * is `SIZE_MAX` and every branch that reads it compiles out. The POSIX and lwIP-socket writes
 * take a pin and ignore it: their socket layers copy whatever they are given.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace tr::net::detail {

#ifdef LIBTRACER_SEND_BY_REF_MIN
/** @brief The smallest payload a stream write hands the socket layer by reference. */
inline constexpr std::size_t kSendByRefMin = LIBTRACER_SEND_BY_REF_MIN;
#else
/** @brief No socket layer sends by reference in this build: every write copies. */
inline constexpr std::size_t kSendByRefMin = SIZE_MAX;
#endif

/**
 * @brief The reference-counted owner of the bytes a stream write gathers, which the socket
 *        layer may hold until the peer acknowledges them.
 *
 * Layer-neutral: the stream endpoint fills it from its shared egress frame, the whole wire
 * frame built once for every session (maintainer ruling of 2026-12-25 on #3353), which a
 * platform block may not name. The socket layer calls @ref retain once for each run of bytes
 * it queues by reference and @ref release once for each when the peer has acknowledged that
 * run, or when the connection's queued data is freed. Either may run in the socket layer's own
 * context, so the owner is safe to drop on any thread (ADR-0072, ADR-0080).
 */
struct send_pin_t {
    void* owner = nullptr;                           /**< @brief What the calls name. */
    void (*retain)(void* owner) noexcept = nullptr;  /**< @brief Take one more reference. */
    void (*release)(void* owner) noexcept = nullptr; /**< @brief Drop one reference. */
    /** @brief Whether this write starts the frame. Only a frame not yet started may be
     *         skipped: one part-written must finish, or the stream loses its framing. */
    bool first = false;
};

}  // namespace tr::net::detail
