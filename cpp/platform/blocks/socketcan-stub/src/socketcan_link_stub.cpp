/**
 * @file
 * @brief socketcan_link_t stub — every platform without SocketCAN answers the SocketCAN link with
 *        it: every operation is a no-op and ok() stays false.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The CAN module's config-string factory (`can_transport_factory`, transport_can.cpp) builds a
 * socketcan_link_t from a SPEC's `ifname`, so an image that registers the factory references it.
 * A platform without SocketCAN compiles this block instead, so a `kind=can` SPEC answers
 * TRANSPORT_DOWN there; its real bus is its own can_link_t (an ESP-IDF chip's twai_link_t), which
 * the application constructs. Selected by the build system (a chip's `bus` sources in
 * cpp/platform/esp-idf/platform.cmake, and every PlatformIO platform), never by an in-source
 * #ifdef.
 */

#include <utility>

#include "libtracer/can/transport_can.hpp"

namespace tr::net {

socketcan_link_t::socketcan_link_t(std::string_view, std::size_t, wait_module_t* wait)
    : wait_(wait) {}

socketcan_link_t::~socketcan_link_t() = default;

void socketcan_link_t::on_receive(rx_fn_t rx) {
    const std::lock_guard lock(m_);
    rx_ = std::move(rx);
}

void socketcan_link_t::start() {}

void socketcan_link_t::write_raw(const can_frame_data_t&) {}

void socketcan_link_t::run() {}

}  // namespace tr::net
