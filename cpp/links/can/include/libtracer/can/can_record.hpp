/**
 * @file
 * @brief `can_record_t` — one CAN frame as an interrupt queues it, no wider than the data field
 *        its controller carries (#2261).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * `can_frame_data_t`, the seam's carrier, holds a CAN-FD data field whatever the bus, 72 B. A
 * link that queues frames between an interrupt and the thread that delivers them queues this
 * instead: 16 B on a classic controller, 72 B on one with CAN-FD. Which one is the port's
 * compile-time choice.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "libtracer/can/transport_can.hpp"

namespace tr::net {

/**
 * @brief A queued frame.
 * @tparam Fd Whether the controller carries CAN-FD frames, so 64 data bytes and not 8.
 */
template <bool Fd>
struct can_record_t {
    std::uint32_t id;                            /**< @brief `can_frame_data_t::id`. */
    std::uint8_t len;                            /**< @brief `can_frame_data_t::len`. */
    bool fd;                                     /**< @brief `can_frame_data_t::fd`. */
    std::array<std::byte, can_max_len(Fd)> data; /**< @brief The data field. */

    /** @brief This record as a frame. */
    [[nodiscard]] can_frame_data_t unpack() const noexcept {
        can_frame_data_t frame;
        frame.id = id;
        frame.fd = fd;
        frame.len = len;
        std::copy_n(data.begin(), data.size(), frame.data.begin());
        return frame;
    }
};

static_assert(sizeof(can_record_t<false>) == 16 && sizeof(can_record_t<true>) == 72);

}  // namespace tr::net
