/**
 * @file
 * @brief The L4 graph result and status types the read / write / await surface returns.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * L4 graph result + status. The read/write/await control surface returns
 * std::expected<T, status_t> (the same shape as the wire codec's err_t). The status_t
 * names mirror the documented protocol error codes (docs/reference/05 §error
 * codes); they reconcile with the tr:: error namespace when RFC-0002 lands
 * (gated). Protocol-only, closed set — not for user error codes (ADR-0010).
 */
#pragma once

#include <expected>
#include <utility>

namespace tr::graph {

/**
 * @brief The L4 control-surface error code — a closed, protocol-only set (ADR-0010).
 *
 * The read/write/await surface returns `std::expected<T, status_t>`. These names mirror the
 * documented protocol error codes (docs/reference/05 §error codes) and reconcile with the
 * `tr::` error namespace when RFC-0002 lands. Not for user error codes.
 */
enum class status_t {
    NOT_FOUND,         /**< @brief Path doesn't resolve / no last-known-value. */
    INVALID_PATH,      /**< @brief Malformed path or non-UTF-8 NAME segment. */
    TYPE_MISMATCH,     /**< @brief Payload type incompatible with the vertex/field. */
    BACKPRESSURE,      /**< @brief Queue full / dispatch-depth cap hit. */
    TIMEOUT,           /**< @brief Await deadline expired. */
    SCHEMA_NOT_FOUND,  /**< @brief Field read/write on a vertex that doesn't expose it. */
    PERMISSION_DENIED, /**< @brief ACL rejected (ALLOW-only ACEs + INHERIT, core subset). */
    PATH_IN_USE,       /**< @brief Registration collided with an existing vertex. */
    /**
     * @brief A link could not be brought up — a dial, bind, or handshake that failed.
     *
     * The transport-plane counterpart of `NOT_FOUND`, and deliberately NOT the same member:
     * `NOT_FOUND` says *this address does not resolve*, which the wire registry reads as
     * PERMANENT, while a refused connect or a listener that could not bind is TRANSIENT —
     * retrying it may succeed (`wire::err_t::TRANSPORT_DOWN`, `wire::err_disposition_t`).
     * Collapsing the two told a peer to stop retrying a link that would have come back (#929).
     */
    TRANSPORT_DOWN,
    /**
     * @brief This build cannot carry the operation out in the form it was asked for
     *        (`wire::err_t::FLOW_NOT_SUPPORTED`, RFC-0030 Amendment 3, #3713).
     *
     * Only where the operation is impossible here by construction, whatever the state: a
     * synchronous read through a door, which would have to wait, and libtracer waits nowhere
     * (its asynchronous form, or a platform waiter, does it). Never a generic failure, a missing
     * path, a refusal or a resource shortage: those keep their own codes.
     */
    NOT_SUPPORTED,
};

/**
 * @brief The L4 result type: `std::expected<T, status_t>`.
 *
 * Success is the value side of the expected; an empty STATUS=OK on the wire maps to a
 * `result_t` with a value (or `result_t<void>` success).
 */
template <class T>
using result_t = std::expected<T, status_t>;

/**
 * @brief The stable lower-case wire name of a `status_t` (e.g. `"not_found"`).
 *
 * Structurally exhaustive, and deliberately so (#876): the switch carries neither a `default:`
 * label nor a fall-through tail, so `-Wswitch` — an error under the `-Werror=switch` the library
 * compiles with — names this switch the moment an enumerator is added to `status_t` without a
 * name here. The retired `return "unknown";` tail turned that into a nameless status at
 * *runtime*, the reporting twin of the wire mislabel the `error_code` bridge carried.
 *
 * @warning @p s must be a `status_t` enumerator. Every status the library produces is one — a
 *          status is minted from the enumerators and is never cast in from wire bytes (the
 *          wire's own registry is `wire::err_t`) — so the end of this function is unreachable
 *          by construction, and a call that reaches it in a constant expression is a
 *          compile error.
 */
[[nodiscard]] constexpr const char* to_string(status_t s) noexcept {
    switch (s) {
        case status_t::NOT_FOUND:
            return "not_found";
        case status_t::INVALID_PATH:
            return "invalid_path";
        case status_t::TYPE_MISMATCH:
            return "type_mismatch";
        case status_t::BACKPRESSURE:
            return "backpressure";
        case status_t::TIMEOUT:
            return "timeout";
        case status_t::SCHEMA_NOT_FOUND:
            return "schema_not_found";
        case status_t::PERMISSION_DENIED:
            return "permission_denied";
        case status_t::PATH_IN_USE:
            return "path_in_use";
        case status_t::TRANSPORT_DOWN:
            return "transport_down";
        case status_t::NOT_SUPPORTED:
            return "not_supported";
    }
    std::unreachable();
}

}  // namespace tr::graph
