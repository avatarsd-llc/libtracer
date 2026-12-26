/**
 * @file
 * @brief The lwip-raw block's TCP write on lwIP itself (#3353): lwIP's Unix port built
 *        `NO_SYS` 1, one main loop, two connections over the loopback interface sharing one
 *        4 KiB and then one 16 KiB frame, each written by reference in pieces from the sent
 *        callback as the window frees.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built only where the build has lwIP's Unix port (`lwip_unix_nosys`, #3258). Each row prints
 * the frame's size, the pieces each session wrote it in, the most references the frame held
 * at once, and what each receiver read. Pass: both read every byte, the frame is released
 * whole once both are acknowledged, and nothing is dropped.
 */
#include <sys/uio.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "lwip/init.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "tcp_send.hpp"
#include "test_support.hpp"

namespace {

using tr::net::detail::send_pin_t;
using tr::net::detail::tcp_send_t;
using tr::net::detail::tcp_write_end_t;
using tr::testing::check;

/** @brief The shared frame: its bytes and its references, with their peak. */
struct frame_t {
    std::vector<std::byte> bytes; /**< @brief The wire frame. */
    int refs = 1;                 /**< @brief The sender's own, then one per run. */
    int peak = 1;                 /**< @brief The most references held at once. */
};

/** @brief One dialled connection: its send side and its place in the frame. */
struct session_t {
    std::optional<tcp_send_t<>> send; /**< @brief The send side, made at connect. */
    frame_t* frame = nullptr;         /**< @brief The frame being written, or null. */
    std::size_t off = 0;              /**< @brief Bytes of it queued. */
    std::size_t pieces = 0;           /**< @brief Writes that queued bytes. */
    std::size_t received = 0;         /**< @brief Bytes the accepted end read. */
    bool same = true;                 /**< @brief Every byte read matched. */
};

std::array<session_t, 2> g_sessions;
std::size_t g_accepted = 0;

/** @brief Queue what the window takes of the session's frame, by reference. */
void resume(session_t& s) {
    while (s.frame != nullptr && s.off < s.frame->bytes.size()) {
        const ::iovec v{s.frame->bytes.data() + s.off, s.frame->bytes.size() - s.off};
        const send_pin_t pin{.owner = s.frame,
                             .retain =
                                 [](void* o) noexcept {
                                     auto* f = static_cast<frame_t*>(o);
                                     f->peak = std::max(f->peak, ++f->refs);
                                 },
                             .release = [](void* o) noexcept { --static_cast<frame_t*>(o)->refs; }};
        const auto r = s.send->write(std::span<const ::iovec>(&v, 1), &pin, false);
        s.off += r.moved;
        s.pieces += r.moved != 0 ? 1 : 0;
        if (r.end != tcp_write_end_t::COMPLETE) return;  // the sent callback resumes it
    }
}

err_t on_sent(void* arg, tcp_pcb* /*pcb*/, u16_t len) {
    auto& s = *static_cast<session_t*>(arg);
    s.send->on_sent(len);
    resume(s);
    return ERR_OK;
}

void on_err(void* arg, err_t /*err*/) { static_cast<session_t*>(arg)->send->on_err(); }

err_t on_recv(void* arg, tcp_pcb* pcb, pbuf* p, err_t err) {
    if (p == nullptr || err != ERR_OK) return ERR_OK;
    auto& s = *static_cast<session_t*>(arg);
    std::vector<std::byte> got(p->tot_len);
    (void)pbuf_copy_partial(p, got.data(), p->tot_len, 0);
    for (std::size_t i = 0; i < got.size(); ++i)
        s.same = s.same && got[i] == static_cast<std::byte>((s.received + i) * 7);
    s.received += got.size();
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

err_t on_accept(void* /*arg*/, tcp_pcb* pcb, err_t err) {
    if (err != ERR_OK || pcb == nullptr || g_accepted == g_sessions.size()) return ERR_VAL;
    tcp_arg(pcb, &g_sessions[g_accepted++]);
    tcp_recv(pcb, &on_recv);
    return ERR_OK;
}

err_t on_connected(void* arg, tcp_pcb* pcb, err_t err) {
    if (err != ERR_OK) return err;
    auto& s = *static_cast<session_t*>(arg);
    s.send.emplace(pcb);  // before any byte: every byte the pcb sends goes through it
    tcp_sent(pcb, &on_sent);
    tcp_err(pcb, &on_err);
    return ERR_OK;
}

/** @brief The application's main loop: feed lwIP until @p done holds, for up to 5 s. */
template <class Pred>
bool pump(Pred done) {
    for (int i = 0; i < 5000 && !done(); ++i) {
        netif_poll_all();
        sys_check_timeouts();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

/** @brief One row: a frame of @p size to both sessions. */
void row(std::size_t size) {
    frame_t f;
    f.bytes.resize(size);
    const std::size_t base0 = g_sessions[0].received;
    const std::size_t base1 = g_sessions[1].received;
    for (std::size_t i = 0; i < size; ++i) f.bytes[i] = static_cast<std::byte>((base0 + i) * 7);
    check(base0 == base1, "both receivers start the row at the same offset");
    for (auto& s : g_sessions) {
        s.frame = &f;
        s.off = 0;
        s.pieces = 0;
        resume(s);
    }
    const bool whole = pump([&] {
        return g_sessions[0].received == base0 + size && g_sessions[1].received == base1 + size &&
               f.refs == 1;
    });
    std::printf("row: size=%zu pieces=%zu/%zu peak_refs=%d received=%zu/%zu dropped=%u/%u\n", size,
                g_sessions[0].pieces, g_sessions[1].pieces, f.peak, g_sessions[0].received - base0,
                g_sessions[1].received - base1,
                static_cast<unsigned>(g_sessions[0].send->pins().dropped()),
                static_cast<unsigned>(g_sessions[1].send->pins().dropped()));
    check(whole && g_sessions[0].same && g_sessions[1].same,
          "both sessions read the frame whole, byte for byte, and it is released once both "
          "are acknowledged");
    const bool pieces =
        size <= TCP_SND_BUF || (g_sessions[0].pieces > 1 && g_sessions[1].pieces > 1);
    check(pieces && f.peak <= 3,
          "past the send buffer, written by reference in pieces, one run per session at a time");
    check(g_sessions[0].send->pins().dropped() == 0 && g_sessions[1].send->pins().dropped() == 0,
          "a frame is never refused for its size");
    for (auto& s : g_sessions) s.frame = nullptr;
}

}  // namespace

int main() {
    std::printf("== #3353: the lwip-raw TCP write on lwIP's Unix port, NO_SYS 1 ==\n");
    lwip_init();
    ip_addr_t lo;
    IP_ADDR4(&lo, 127, 0, 0, 1);
    tcp_pcb* listener = tcp_new();
    check(listener != nullptr && tcp_bind(listener, &lo, 0) == ERR_OK, "a listener is bound");
    const u16_t port = listener->local_port;
    listener = tcp_listen(listener);
    tcp_accept(listener, &on_accept);
    for (auto& s : g_sessions) {
        tcp_pcb* d = tcp_new();
        tcp_arg(d, &s);
        check(d != nullptr && tcp_connect(d, &lo, port, &on_connected) == ERR_OK,
              "a connect is under way");
    }
    check(pump([] {
              return g_accepted == 2 && g_sessions[0].send.has_value() &&
                     g_sessions[1].send.has_value();
          }),
          "the main loop completes both connections");
    row(4096);
    row(16384);
    for (auto& s : g_sessions) s.send->close();
    check(pump([] { return g_sessions[0].send->done() && g_sessions[1].send->done(); }),
          "a graceful close with nothing pinned hands both pcbs to lwIP");
    (void)tcp_close(listener);
    for (int i = 0; i < 10; ++i) netif_poll_all();
    return tr::testing::summary("lwip_raw_tcp_send_unix");
}
