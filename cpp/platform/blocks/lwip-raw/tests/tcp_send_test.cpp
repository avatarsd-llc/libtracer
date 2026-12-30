/**
 * @file
 * @brief The lwip-raw block's TCP write on lwIP itself (#3353): lwIP's Unix port built
 *        `NO_SYS` 1 (#3258), one main loop, connections over the loopback interface.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every case runs on lwIP's own TCP: a copied write, release in acknowledgement order, one
 * frame shared by two sessions, 4 KiB and 16 KiB frames written by reference in pieces from
 * the sent callback as lwIP's send buffer frees (one of them with a single pin, so each piece
 * after the first resumes while the frame's run is held or after it is released), every pin
 * held, both teardowns, an RST that frees a closing session's segments, and a record destroyed
 * while closing. The 2^32 wrap of the ledger's counts is driven on the ledger directly. lwIP
 * refuses neither `tcp_close` nor `tcp_shutdown` on an open pcb (tcp_send.hpp), so no case
 * forces either.
 */
#include "tcp_send.hpp"

#include <sys/uio.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "lwip/init.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "test_support.hpp"

namespace {

using tr::net::detail::send_pin_t;
using tr::net::detail::tcp_pin_ledger_t;
using tr::net::detail::tcp_send_t;
using tr::net::detail::tcp_write_end_t;
using tr::testing::check;

/** @brief A shared egress frame: its bytes, its references, and the order frames were freed. */
struct frame_t {
    std::vector<std::byte> bytes; /**< @brief The wire frame. */
    int refs = 1;                 /**< @brief The sender's own, then one per run. */
    int peak = 1;                 /**< @brief The most references held at once. */
    std::vector<int>* log;        /**< @brief Where each release writes @ref id , or null. */
    int id;                       /**< @brief This frame's name in @ref log . */

    frame_t(std::size_t n, int name, std::vector<int>* released = nullptr)
        : bytes(n, static_cast<std::byte>(name)), log(released), id(name) {}

    /** @brief The pin a write of this frame carries. */
    [[nodiscard]] send_pin_t pin() {
        return {.owner = this,
                .retain =
                    [](void* o) noexcept {
                        auto* f = static_cast<frame_t*>(o);
                        f->peak = std::max(f->peak, ++f->refs);
                    },
                .release =
                    [](void* o) noexcept {
                        auto* f = static_cast<frame_t*>(o);
                        --f->refs;
                        if (f->log != nullptr) f->log->push_back(f->id);
                    }};
    }
};

/** @brief The listener every case dials, and what its next accept binds to. */
struct listener_t {
    tcp_pcb* pcb = nullptr;                            /**< @brief The listening pcb. */
    u16_t port = 0;                                    /**< @brief Its port. */
    ip_addr_t lo{};                                    /**< @brief 127.0.0.1. */
    void* next = nullptr;                              /**< @brief The connection to bind. */
    void (*bind)(void* conn, tcp_pcb* peer) = nullptr; /**< @brief How to bind it. */
};
listener_t g_listen;

/**
 * @brief One dialled connection: the send side under test on the dialler, and the accepted
 *        peer that reads.
 *
 * Destroyed send side first (its record aborts the dialler), then the peer, so no lwIP
 * callback names a connection that is gone.
 */
template <std::size_t Pins>
struct conn_t {
    std::optional<tcp_send_t<Pins>> send; /**< @brief The send side, made at connect. */
    tcp_pcb* peer = nullptr;              /**< @brief The accepted end, until lwIP frees it. */
    std::vector<std::byte> rx;            /**< @brief What the peer read. */
    frame_t* frame = nullptr;             /**< @brief The frame being written. */
    std::size_t off = 0;                  /**< @brief Bytes of it queued or skipped. */
    std::size_t pieces = 0;               /**< @brief Writes that queued bytes. */
    bool reset = false;                   /**< @brief The dialler's error callback ran. */

    conn_t() = default;
    conn_t(const conn_t&) = delete;
    conn_t& operator=(const conn_t&) = delete;
    ~conn_t() {
        send.reset();
        drop_peer();
    }

    /** @brief Abort the peer, which sends the dialler an RST. */
    void drop_peer() {
        if (peer == nullptr) return;
        tcp_arg(peer, nullptr);
        tcp_recv(peer, nullptr);
        tcp_err(peer, nullptr);
        tcp_abort(std::exchange(peer, nullptr));
    }

    /** @brief Queue what lwIP takes of @ref frame , by reference, from @ref off . */
    void resume() {
        while (frame != nullptr && off < frame->bytes.size()) {
            const ::iovec v{frame->bytes.data() + off, frame->bytes.size() - off};
            const send_pin_t pin = frame->pin();
            const auto r = send->write(std::span<const ::iovec>(&v, 1), &pin, false);
            off += r.moved;
            pieces += r.moved != 0 && r.end != tcp_write_end_t::SKIPPED ? 1 : 0;
            if (r.end == tcp_write_end_t::FULL || r.end == tcp_write_end_t::GONE) return;
        }
    }

    /** @brief Start writing @p f ; the sent callback carries it on. */
    void offer(frame_t& f) {
        frame = &f;
        off = 0;
        pieces = 0;
        resume();
    }

    static err_t on_sent(void* arg, tcp_pcb* /*pcb*/, u16_t len) {
        auto& c = *static_cast<conn_t*>(arg);
        c.send->on_sent(len);
        c.resume();
        return ERR_OK;
    }
    static void on_err(void* arg, err_t /*err*/) {
        auto& c = *static_cast<conn_t*>(arg);
        c.send->on_err();
        c.reset = true;
    }
    static err_t on_connected(void* arg, tcp_pcb* pcb, err_t err) {
        if (err != ERR_OK) return err;
        auto& c = *static_cast<conn_t*>(arg);
        c.send.emplace(pcb);  // before any byte: every byte the pcb sends goes through it
        tcp_sent(pcb, &on_sent);
        tcp_err(pcb, &on_err);
        return ERR_OK;
    }
    static err_t on_peer_recv(void* arg, tcp_pcb* pcb, pbuf* p, err_t err) {
        if (p == nullptr || err != ERR_OK) return ERR_OK;  // the dialler's FIN: kept open
        auto& c = *static_cast<conn_t*>(arg);
        const std::size_t at = c.rx.size();
        c.rx.resize(at + p->tot_len);
        (void)pbuf_copy_partial(p, c.rx.data() + at, p->tot_len, 0);
        tcp_recved(pcb, p->tot_len);
        pbuf_free(p);
        return ERR_OK;
    }
    static void on_peer_err(void* arg, err_t /*err*/) { static_cast<conn_t*>(arg)->peer = nullptr; }
    static void bind_peer(void* arg, tcp_pcb* peer) {
        auto& c = *static_cast<conn_t*>(arg);
        c.peer = peer;
        tcp_arg(peer, &c);
        tcp_recv(peer, &on_peer_recv);
        tcp_err(peer, &on_peer_err);
    }
};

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

err_t on_accept(void* /*arg*/, tcp_pcb* pcb, err_t err) {
    if (err != ERR_OK || pcb == nullptr || g_listen.next == nullptr) return ERR_VAL;
    g_listen.bind(std::exchange(g_listen.next, nullptr), pcb);
    return ERR_OK;
}

/** @brief Dial the listener with @p c and pump until both ends are up. */
template <std::size_t Pins>
bool dial(conn_t<Pins>& c) {
    g_listen.next = &c;
    g_listen.bind = &conn_t<Pins>::bind_peer;
    tcp_pcb* const d = tcp_new();
    if (d == nullptr) return false;
    tcp_arg(d, &c);
    if (tcp_connect(d, &g_listen.lo, g_listen.port, &conn_t<Pins>::on_connected) != ERR_OK)
        return false;
    return pump([&] { return c.send.has_value() && c.peer != nullptr; });
}

/** @brief Whether @p rx holds exactly @p frames ' bytes, in order. */
bool holds(const std::vector<std::byte>& rx, std::initializer_list<const frame_t*> frames) {
    std::vector<std::byte> want;
    for (const frame_t* f : frames) want.insert(want.end(), f->bytes.begin(), f->bytes.end());
    return rx == want;
}

void test_ledger_wraps() {
    tcp_pin_ledger_t<4> ledger;
    frame_t f(1004, 1);
    const send_pin_t pin = f.pin();
    constexpr std::uint32_t kBelow = 0xFFFFFFFFU - 499;  // 500 bytes short of 2^32
    ledger.queued(kBelow, nullptr);
    ledger.on_sent(kBelow);
    ledger.queued(f.bytes.size(), &pin);  // the run ends 504 bytes past the wrap
    ledger.on_sent(1003);
    check(f.refs == 2, "across the 2^32 wrap, a run is held until its last byte");
    ledger.on_sent(1);
    check(f.refs == 1 && ledger.empty(), "and released at it");
}

void test_copy_without_pin() {
    conn_t<4> c;
    check(dial(c), "a connection is up");
    std::vector<std::byte> buf(100, std::byte{0x11});
    const ::iovec v{buf.data(), buf.size()};
    const auto r = c.send->write(std::span<const ::iovec>(&v, 1), nullptr, false);
    std::fill(buf.begin(), buf.end(), std::byte{0x22});  // lwIP holds its own copy
    check(r.end == tcp_write_end_t::COMPLETE && c.send->pins().empty(),
          "no pin: every byte queued, nothing pinned");
    check(
        pump([&] { return c.rx.size() == 100; }) &&
            std::all_of(c.rx.begin(), c.rx.end(), [](std::byte b) { return b == std::byte{0x11}; }),
        "no pin: lwIP copied the bytes, so a change after the write does not reach the peer");
}

void test_released_in_ack_order() {
    std::vector<int> released;
    frame_t f1(1004, 1, &released);
    frame_t f2(1004, 2, &released);
    conn_t<4> c;
    check(dial(c), "a connection is up");
    c.offer(f1);
    c.offer(f2);
    check(f1.refs == 2 && f2.refs == 2 && c.send->pins().pins() == 2,
          "two frames queued by reference, each pinned once");
    check(pump([&] { return f1.refs == 1 && f2.refs == 1; }) && released == std::vector<int>{1, 2},
          "both released once acknowledged, in stream order");
    check(holds(c.rx, {&f1, &f2}), "the peer read both frames whole");
}

void test_shared_and_piecewise() {
    frame_t big(16384, 3);
    frame_t a(4096, 4);
    frame_t b(4096, 5);
    conn_t<4> wide;
    conn_t<1> narrow;  // one pin: each piece after the first resumes under it
    check(dial(wide) && dial(narrow), "two connections are up");
    wide.offer(big);
    narrow.offer(big);
    check(
        pump([&] { return big.refs == 1 && wide.rx.size() == 16384 && narrow.rx.size() == 16384; }),
        "one 16 KiB frame shared by two sessions is read whole by both and released once");
    check(wide.pieces > 1 && narrow.pieces > 1 && big.peak <= 3,
          "past lwIP's send buffer it goes by reference in pieces, one run per session at a time");
    check(narrow.send->pins().dropped() == 0 && wide.send->pins().dropped() == 0,
          "never refused for its size, and a started frame is never skipped with one pin");
    wide.rx.clear();
    wide.offer(a);
    wide.offer(b);  // behind 4 KiB already queued: it fills the rest of the window, then pieces
    check(pump([&] { return a.refs == 1 && b.refs == 1 && wide.rx.size() == 8192; }) &&
              wide.pieces > 1 && holds(wide.rx, {&a, &b}),
          "two 4 KiB frames back to back: the second goes in pieces as the window frees");
}

void test_pins_full_skips_and_counts() {
    frame_t f1(1004, 6);
    frame_t f2(1004, 7);
    frame_t f3(1004, 8);
    conn_t<2> c;
    check(dial(c), "a connection is up");
    c.offer(f1);
    c.offer(f2);
    c.offer(f3);
    check(c.send->pins().dropped() == 1 && f3.refs == 1 && f3.peak == 1,
          "with every pin held, a frame is skipped whole and counted as dropped");
    check(pump([&] { return f1.refs == 1 && f2.refs == 1 && c.rx.size() == 2008; }) &&
              holds(c.rx, {&f1, &f2}),
          "the skipped frame queued nothing, and the stream keeps its framing");
    c.offer(f3);
    check(pump([&] { return f3.refs == 1 && c.rx.size() == 3012; }),
          "once its pins are released, the session takes frames again");
}

void test_graceful_close_holds_pins_until_ack() {
    frame_t f(1004, 9);
    frame_t g(1004, 10);
    conn_t<4> c;
    check(dial(c), "a connection is up");
    c.offer(f);
    c.send->close();
    check(c.send->closing() && f.refs == 2 && c.send->pins().pinned_at_close() == 1004,
          "a graceful close with a pin shuts the send side, keeps the pin and counts its bytes");
    c.offer(g);
    check(c.off == 0 && g.peak == 1, "a closing session's send side takes no more bytes");
    check(pump([&] { return c.send->done(); }) && f.refs == 1 && holds(c.rx, {&f}),
          "the acknowledgement releases the pin and hands the pcb to lwIP");
}

void test_rst_frees_a_closing_session() {
    frame_t f(1004, 11);
    conn_t<4> c;
    check(dial(c), "a connection is up");
    c.offer(f);
    c.send->close();
    c.drop_peer();  // the peer aborts: lwIP answers the dialler with an RST
    check(pump([&] { return c.send->done(); }) && c.reset && f.refs == 1,
          "lwIP's error callback frees a closing session's segments and its pin");
    c.send->abort();
    c.offer(f);
    check(f.refs == 1 && f.peak == 2 && c.off == 0,
          "an abort after it releases nothing twice, and a write after it takes nothing");
}

void test_close_with_nothing_pinned() {
    conn_t<4> c;
    check(dial(c), "a connection is up");
    c.send->close();
    check(c.send->done() && !c.send->closing() && c.send->pins().pinned_at_close() == 0,
          "a close with nothing pinned hands the pcb to lwIP at once");
}

void test_failure_teardown_aborts() {
    frame_t f1(1004, 12);
    frame_t f2(1004, 13);
    conn_t<4> c;
    check(dial(c), "a connection is up");
    c.offer(f1);
    c.offer(f2);
    c.send->abort();
    check(c.send->done() && f1.refs == 1 && f2.refs == 1 && c.send->pins().in_use() == 0,
          "a failure teardown aborts the pcb and releases every pin at once");
}

void test_destroyed_record_aborts() {
    frame_t f(1004, 14);
    {
        conn_t<4> c;
        check(dial(c), "a connection is up");
        c.offer(f);
        c.send->close();
    }
    check(f.refs == 1, "a record destroyed while closing aborts its pcb, so no pin outlives it");
}

}  // namespace

int main() {
    lwip_init();
    IP_ADDR4(&g_listen.lo, 127, 0, 0, 1);
    tcp_pcb* const l = tcp_new();
    check(l != nullptr && tcp_bind(l, &g_listen.lo, 0) == ERR_OK, "a listener is bound");
    g_listen.port = l->local_port;
    g_listen.pcb = tcp_listen(l);
    tcp_accept(g_listen.pcb, &on_accept);

    test_ledger_wraps();
    test_copy_without_pin();
    test_released_in_ack_order();
    test_shared_and_piecewise();
    test_pins_full_skips_and_counts();
    test_graceful_close_holds_pins_until_ack();
    test_rst_frees_a_closing_session();
    test_close_with_nothing_pinned();
    test_failure_teardown_aborts();
    test_destroyed_record_aborts();

    (void)tcp_close(g_listen.pcb);
    for (int i = 0; i < 10; ++i) netif_poll_all();
    return tr::testing::summary("lwip_raw_tcp_send");
}
