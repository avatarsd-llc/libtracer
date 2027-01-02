/**
 * @file
 * @brief The RFC-0002 protocol error registry: the frozen `tr::<concept>::<error>` codes with
 *        severity and disposition.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The RFC-0002 protocol error registry — the frozen `tr::<concept>::<error>`
 * namespace keyed by stable protocol concept (ADR-0009). Each built-in error
 * carries a registered u16 wire code (the ERROR TLV's first-child VALUE payload,
 * LE), plus registry-side severity and disposition that never travel on the
 * wire. Protocol-only, closed set — applications never emit protocol errors
 * (ADR-0010). Header-only.
 */
#pragma once

#include <cstdint>
#include <string_view>

namespace tr::wire {

/**
 * @brief Registered protocol error codes (RFC-0002 §D) — the u16 wire identity
 *        of each built-in `tr::…` error path, carried LE in the ERROR TLV's
 *        first-child VALUE.
 */
enum class err_t : std::uint16_t {
    FRAME_TRUNCATED = 0x0001, /**< `tr::frame::truncated` */
    FRAME_INVALID = 0x0002,   /**< `tr::frame::invalid` */
    FRAME_CRC_FAIL = 0x0003,  /**< `tr::frame::crc_fail` */
    /** @brief `tr::tlv::nesting_too_deep` — exceeds this RECEIVER's decode
     *  resources (RFC-0006; depth is resource-bounded, never a constant). */
    TLV_NESTING_TOO_DEEP = 0x0010,
    PATH_NOT_FOUND = 0x0020,         /**< `tr::path::not_found` */
    PATH_INVALID = 0x0021,           /**< `tr::path::invalid` */
    PATH_IN_USE = 0x0022,            /**< `tr::path::in_use` */
    SCHEMA_TYPE_MISMATCH = 0x0030,   /**< `tr::schema::type_mismatch` */
    SCHEMA_NOT_FOUND = 0x0031,       /**< `tr::schema::not_found` */
    FLOW_BACKPRESSURE = 0x0040,      /**< `tr::flow::backpressure` */
    FLOW_TIMEOUT = 0x0041,           /**< `tr::flow::timeout` */
    FLOW_ADDRESS_SHIFT_GAP = 0x0042, /**< `tr::flow::address_shift_gap` */
    /** @brief `tr::flow::not_supported` — this build cannot carry the operation out at all, in
     *  this form (RFC-0030 Amendment 3, #3713). Never a generic failure. */
    FLOW_NOT_SUPPORTED = 0x0043,
    ACCESS_DENIED = 0x0050,    /**< `tr::access::denied` */
    TRANSPORT_DOWN = 0x0060,   /**< `tr::transport::down` */
    VERSION_MISMATCH = 0x0070, /**< `tr::version::mismatch` */
};

/**
 * @brief Registry-side severity of a protocol error (RFC-0002 §D) — advisory
 *        metadata that never travels on the wire.
 */
enum class err_severity_t : std::uint8_t {
    WARN,     /**< Expected-in-operation outcome (e.g. a missing path). */
    ERROR,    /**< A genuine protocol-level failure. */
    CRITICAL, /**< The peer relationship itself is unsound. */
};

/**
 * @brief Registry-side disposition of a protocol error (RFC-0002 §D) — what a
 *        caller should do next; never travels on the wire.
 */
enum class err_disposition_t : std::uint8_t {
    TRANSIENT, /**< Retry may succeed (congestion, timing, lossy link). */
    PERMANENT, /**< Don't retry this request as-is. */
    FATAL,     /**< Tear down the peer relationship. */
};

/** @brief One row of the registry (RFC-0002 §D): a code and what the registry says of it. */
struct err_row_t {
    err_t code;                    /**< @brief The u16 wire code. */
    std::string_view path;         /**< @brief Its frozen `tr::<concept>::<error>` path. */
    err_severity_t severity;       /**< @brief Registry severity. */
    err_disposition_t disposition; /**< @brief Registry disposition. */
};

/**
 * @brief The registry, one row per registered code, as reference/05 §Error codes tables it.
 *
 * A table rather than three switches (#3713): a code is added as one row, and its path,
 * severity and disposition cannot be added apart. `error_registry_test` checks every row.
 */
inline constexpr err_row_t kErrRegistry[] = {
    {err_t::FRAME_TRUNCATED, "tr::frame::truncated", err_severity_t::ERROR,
     err_disposition_t::TRANSIENT},
    {err_t::FRAME_INVALID, "tr::frame::invalid", err_severity_t::ERROR,
     err_disposition_t::PERMANENT},
    {err_t::FRAME_CRC_FAIL, "tr::frame::crc_fail", err_severity_t::ERROR,
     err_disposition_t::TRANSIENT},
    {err_t::TLV_NESTING_TOO_DEEP, "tr::tlv::nesting_too_deep", err_severity_t::ERROR,
     err_disposition_t::PERMANENT},
    {err_t::PATH_NOT_FOUND, "tr::path::not_found", err_severity_t::WARN,
     err_disposition_t::PERMANENT},
    {err_t::PATH_INVALID, "tr::path::invalid", err_severity_t::WARN, err_disposition_t::PERMANENT},
    {err_t::PATH_IN_USE, "tr::path::in_use", err_severity_t::WARN, err_disposition_t::PERMANENT},
    {err_t::SCHEMA_TYPE_MISMATCH, "tr::schema::type_mismatch", err_severity_t::ERROR,
     err_disposition_t::PERMANENT},
    {err_t::SCHEMA_NOT_FOUND, "tr::schema::not_found", err_severity_t::WARN,
     err_disposition_t::PERMANENT},
    {err_t::FLOW_BACKPRESSURE, "tr::flow::backpressure", err_severity_t::WARN,
     err_disposition_t::TRANSIENT},
    {err_t::FLOW_TIMEOUT, "tr::flow::timeout", err_severity_t::WARN, err_disposition_t::TRANSIENT},
    {err_t::FLOW_ADDRESS_SHIFT_GAP, "tr::flow::address_shift_gap", err_severity_t::ERROR,
     err_disposition_t::PERMANENT},
    {err_t::FLOW_NOT_SUPPORTED, "tr::flow::not_supported", err_severity_t::WARN,
     err_disposition_t::PERMANENT},
    {err_t::ACCESS_DENIED, "tr::access::denied", err_severity_t::ERROR,
     err_disposition_t::PERMANENT},
    {err_t::TRANSPORT_DOWN, "tr::transport::down", err_severity_t::ERROR,
     err_disposition_t::TRANSIENT},
    {err_t::VERSION_MISMATCH, "tr::version::mismatch", err_severity_t::CRITICAL,
     err_disposition_t::FATAL},
};

/** @brief The registry row of @p e, or null for an unregistered value. */
[[nodiscard]] constexpr const err_row_t* err_row(err_t e) noexcept {
    for (const err_row_t& r : kErrRegistry)
        if (r.code == e) return &r;
    return nullptr;
}

/**
 * @brief The canonical `tr::…` namespace path of a registered error code
 *        (RFC-0002 §A/§D) — the string identity a NAME-form ERROR would carry.
 * @return the frozen `tr::<concept>::<error>` path (empty for an unregistered value)
 */
[[nodiscard]] constexpr std::string_view err_path(err_t e) noexcept {
    const err_row_t* const r = err_row(e);
    return r != nullptr ? r->path : std::string_view{};
}

/** @brief The registry severity of a registered error code (RFC-0002 §D); `ERROR` for an
 *         unregistered value. */
[[nodiscard]] constexpr err_severity_t err_severity(err_t e) noexcept {
    const err_row_t* const r = err_row(e);
    return r != nullptr ? r->severity : err_severity_t::ERROR;
}

/** @brief The registry disposition of a registered error code (RFC-0002 §D); `PERMANENT` for
 *         an unregistered value. */
[[nodiscard]] constexpr err_disposition_t err_disposition(err_t e) noexcept {
    const err_row_t* const r = err_row(e);
    return r != nullptr ? r->disposition : err_disposition_t::PERMANENT;
}

}  // namespace tr::wire
