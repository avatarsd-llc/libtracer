/**
 * @file
 * @brief socketcan_link_t — the Linux `PF_CAN`/`SOCK_RAW` implementation of the `can_link_t` seam.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * This TU is Linux-ONLY: the linux platform compiles it as its `bus` seam (and the ESP-IDF
 * `linux` target as its own); a chip compiles the esp-idf platform's always-off stub instead.
 * No in-source #ifdefs: platform selection is a build-system concern, per the no-feature-macro
 * ruling. Other platforms implement the same can_link_t seam in their own TU (the esp-idf
 * platform's twai_link_t).
 */

#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <utility>

#include "libtracer/can/transport_can.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/platform/wait.hpp"

namespace tr::net {

void socketcan_link_t::thread_entry(void* self) { static_cast<socketcan_link_t*>(self)->run(); }

socketcan_link_t::socketcan_link_t(std::string_view ifname, std::size_t recv_stack,
                                   wait_module_t* wait)
    : recv_stack_(recv_stack), wait_(wait) {
    // A build without link threads (kLinkThreads: one bound to reclaim_strict_t) reads only on
    // the node's module (#3384): a link given none opens nothing and is refused (ok() false).
    if (wait_ == nullptr && !kLinkThreads) return;
    fd_ = ::socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd_ < 0) return;

    // Best-effort CAN-FD: a classic-only controller leaves this off and still works.
    const int enable_fd = 1;
    ::setsockopt(fd_, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &enable_fd, sizeof(enable_fd));

    ifreq ifr{};
    std::memcpy(ifr.ifr_name, ifname.data(), std::min<std::size_t>(ifname.size(), IFNAMSIZ - 1));
    if (::ioctl(fd_, SIOCGIFINDEX, &ifr) < 0) {
        ::close(fd_);
        fd_ = -1;
        return;
    }

    sockaddr_can addr{};
    addr.can_family = AF_CAN;
    addr.can_ifindex = ifr.ifr_ifindex;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd_);
        fd_ = -1;
        return;
    }

    // Nothing reads here (#1186): the socket is open and bound, so the kernel is
    // already buffering, but nothing reads until start() — by which time the owner
    // has registered its rx_fn_t.
}

void socketcan_link_t::start() {
    // Idempotent, and silent on a link that never opened: the seam has no error
    // channel, and ok() already answers whether the socket came up.
    if (fd_ < 0 || attached_ || thread_.joinable()) return;
    // On the node's module the application's thread reads, inside run_once, and the link
    // owns no thread (#3384).
    if (wait_ != nullptr) {
        src_.fire = &socketcan_link_t::on_ready;
        src_.ctx = this;
        src_.fd.store(fd_);
        attached_ = wait_->attach(src_);
        if (attached_) return;
        // A refused attach brings the link down, so ok() answers false: never a link that is
        // up and silently never reads. Under the write lock, as the destructor resets fd_.
        const std::lock_guard lock(write_m_);
        ::close(fd_);
        fd_ = -1;
        return;
    }
    // Compiled out on a build without link threads, where the constructor refused a link
    // with no module.
    if constexpr (!kLinkThreads) return;
    // A receive timeout lets the thread's loop poll stop_ for a clean shutdown.
    timeval tv{.tv_sec = 0, .tv_usec = 100000};  // 100 ms
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    // The sync seam's thread (#3256): a hint below the platform floor leaves the default stack
    // in place rather than fail the spawn, and its boot record comes from the thread-stack
    // source, released as the thread begins.
    (void)thread_.start(&socketcan_link_t::thread_entry, this, recv_stack_, "socketcan_rx",
                        mem::stack_source());
}

socketcan_link_t::~socketcan_link_t() {
    assert(!on_callback_thread() && "a link's destructor runs off every callback thread");
    stop_.store(true, std::memory_order_relaxed);
    // The one join: off the module, which waits out this link's callback in flight, or of
    // the receive thread.
    if (attached_) wait_->detach(src_);
    attached_ = false;
    thread_.join();
    // Reset the fd under the write lock before closing so an in-flight write_raw
    // never touches a closed/reused descriptor.
    int doomed;
    {
        const std::lock_guard lock(write_m_);
        doomed = fd_;
        fd_ = -1;
    }
    if (doomed >= 0) ::close(doomed);
}

void socketcan_link_t::on_receive(rx_fn_t rx) {
    const std::lock_guard lock(m_);
    rx_ = std::move(rx);
}

void socketcan_link_t::write_raw(const can_frame_data_t& frame) {
    // The seam's egress rule (#931), checked BEFORE the memcpy below: a classic
    // frame declaring more bytes than classic CAN has would overrun the on-stack
    // struct can_frame. Dropped best-effort, the same verdict twai_link_t reaches
    // at its own write_raw.
    if (!can_tx_admissible(frame)) return;

    const std::lock_guard lock(write_m_);
    if (fd_ < 0) return;
    // A CAN_RAW write is all-or-nothing per frame: on error (or a short write,
    // which CAN_RAW never splits) the frame is dropped, best-effort — mirroring
    // the RX side's skip-and-continue policy. MSG_DONTWAIT: a socket whose send buffer is full
    // drops the frame too, counted (#2252), so no producer waits for the bus.
    if (frame.fd) {
        canfd_frame f{};
        f.can_id = frame.id | CAN_EFF_FLAG;  // 29-bit extended id
        f.len = frame.len;
        std::memcpy(f.data, frame.data.data(), frame.len);
        count_refused(::send(fd_, &f, sizeof(f), MSG_DONTWAIT));
    } else {
        can_frame f{};
        f.can_id = frame.id | CAN_EFF_FLAG;
        f.can_dlc = frame.len;
        std::memcpy(f.data, frame.data.data(), frame.len);
        count_refused(::send(fd_, &f, sizeof(f), MSG_DONTWAIT));
    }
}

void socketcan_link_t::run() {
    const callback_thread_scope_t delivering;  // a removal delivered here waits for nothing
    while (!stop_.load(std::memory_order_relaxed)) read_one(0);
}

void socketcan_link_t::on_ready(void* ctx, wait_source_t&, std::uint8_t ready) {
    // One frame per readiness turn, as a datagram link reads: the wait reports the rest again.
    if (readable(ready)) static_cast<socketcan_link_t*>(ctx)->read_one(MSG_DONTWAIT);
}

void socketcan_link_t::read_one(int flags) {
    canfd_frame f{};
    const ssize_t n = ::recv(fd_, &f, sizeof(f), flags);
    if (n < 0) return;  // nothing waiting, timeout or EAGAIN: the caller comes back
    if (n != static_cast<ssize_t>(sizeof(can_frame)) &&
        n != static_cast<ssize_t>(sizeof(canfd_frame)))
        return;

    // The seam's ingress rule (#931). A CAN_RAW socket carries no filter by
    // default, so 11-bit standard, remote-request and error frames all land
    // here — and the masking below strips the very flags that told them apart,
    // so an RTR frame would reach the reassembler as a data slice whose DLC
    // promises bytes it never carried. Decode the flags, let the shared rule
    // judge; twai_link_t asks the same question of its driver's header bits.
    if (!can_rx_admissible((f.can_id & CAN_EFF_FLAG) != 0, (f.can_id & CAN_RTR_FLAG) != 0,
                           (f.can_id & CAN_ERR_FLAG) != 0))
        return;

    can_frame_data_t out;
    out.id = f.can_id & CAN_EFF_MASK;  // strip EFF/RTR/ERR flags → 29-bit id
    out.fd = (n == static_cast<ssize_t>(sizeof(canfd_frame)));
    out.len = f.len;
    // Classic and FD share this union-shaped read, so the length is capped at
    // the width the frame's OWN mode has — a classic read only filled
    // sizeof(can_frame) bytes, and its tail is not payload.
    const std::uint8_t cap = can_max_len(out.fd);
    if (out.len > cap) out.len = cap;
    std::memcpy(out.data.data(), f.data, out.len);

    rx_fn_t rx;
    {
        const std::lock_guard lock(m_);
        rx = rx_;
    }
    if (rx) rx(out);
}

}  // namespace tr::net
