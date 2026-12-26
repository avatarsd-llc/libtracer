/**
 * @file
 * @brief socketcan_link_t stub — the esp-idf platform's answer for the SocketCAN link: every
 *        operation is a no-op and ok() stays false.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The CAN module's config-string factory (`can_transport_factory`, transport_can.cpp) builds a
 * socketcan_link_t from a SPEC's `ifname`, so an image that registers the factory references it.
 * A chip has no SocketCAN, so a `kind=can` SPEC answers TRANSPORT_DOWN here; the chip's bus is
 * the twai module's twai_link_t, which the application constructs. Selected by the build system
 * (cpp/platform/esp-idf/platform.cmake, a chip's `bus` sources), never by an in-source #ifdef.
 */

#include <utility>

#include "libtracer/can/transport_can.hpp"

namespace tr::net {

socketcan_link_t::socketcan_link_t(std::string_view, std::size_t) {}

socketcan_link_t::~socketcan_link_t() = default;

void socketcan_link_t::on_receive(rx_fn_t rx) {
    const std::lock_guard lock(m_);
    rx_ = std::move(rx);
}

void socketcan_link_t::start() {}

void socketcan_link_t::write_raw(const can_frame_data_t&) {}

void socketcan_link_t::run() {}

}  // namespace tr::net
