/**
 * @file
 * @brief The lwip-raw block's TCP write against a fake raw TCP API (#3353): release in ACK
 *        order, one block shared by N sessions, 4 KiB and 16 KiB frames written by reference
 *        in pieces through a small send buffer, the per-session pin count's skip and count,
 *        both teardowns and their failures, and the counters' wraparound.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built with `LIBTRACER_SEND_BY_REF_MIN` set and lwIP's `LWIP_NETIF_TX_SINGLE_PBUF` at 0, the
 * configuration the policy needs; send_by_ref_refusal.cpp proves the other one refused.
 */
#include "tcp_send.hpp"

#include <sys/uio.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "test_support.hpp"

namespace {

using tr::net::detail::send_pin_t;
using tr::net::detail::tcp_send_t;
using tr::net::detail::tcp_write_end_t;
using tr::net::detail::tcp_write_result_t;
using tr::testing::check;

/** @brief A shared egress frame: a whole wire frame and its reference count. */
struct block_t {
    std::vector<std::byte> bytes; /**< @brief Header and payload, built once. */
    int refs = 1;                 /**< @brief The sender's own, then one per run. */

    explicit block_t(std::size_t n = 1004) : bytes(n) {}

    /** @brief The pin a write of this block carries. */
    [[nodiscard]] send_pin_t pin() {
        return {.owner = this,
                .retain = [](void* o) noexcept { ++static_cast<block_t*>(o)->refs; },
                .release = [](void* o) noexcept { --static_cast<block_t*>(o)->refs; }};
    }
};

/** @brief Write @p b from @p off through @p s , by reference. */
template <std::size_t Pins>
tcp_write_result_t send(tcp_send_t<Pins>& s, block_t& b, std::size_t off = 0) {
    const ::iovec v{b.bytes.data() + off, b.bytes.size() - off};
    const send_pin_t pin = b.pin();
    return s.write(std::span<const ::iovec>(&v, 1), &pin, false);
}

/** @brief The peer acknowledges @p n bytes: lwIP frees the room, then calls `tcp_sent`. */
template <std::size_t Pins>
void ack(tcp_pcb& pcb, tcp_send_t<Pins>& s, u16_t n) {
    pcb.snd_buf = static_cast<u16_t>(pcb.snd_buf + n);
    s.on_sent(n);
}

/** @brief Whether any write @p pcb saw carried the copy flag. */
bool any_copy(const tcp_pcb& pcb) {
    for (const fake_write_t& w : pcb.writes)
        if ((w.flags & TCP_WRITE_FLAG_COPY) != 0) return true;
    return false;
}

void test_copy_without_pin() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    tcp_send_t<4> s(&pcb);
    std::array<std::byte, 10> head{};
    std::array<std::byte, 100> body{};
    const std::array<::iovec, 2> v{::iovec{head.data(), head.size()},
                                   ::iovec{body.data(), body.size()}};
    const auto r = s.write(std::span<const ::iovec>(v), nullptr, false);
    check(r.end == tcp_write_end_t::COMPLETE && r.moved == 110, "no pin: every byte queued");
    check(pcb.writes.size() == 2 && (pcb.writes[0].flags & TCP_WRITE_FLAG_COPY) != 0 &&
              (pcb.writes[1].flags & TCP_WRITE_FLAG_COPY) != 0,
          "no pin: every write copies");
    check((pcb.writes[0].flags & TCP_WRITE_FLAG_MORE) != 0 &&
              (pcb.writes[1].flags & TCP_WRITE_FLAG_MORE) == 0 && pcb.outputs == 1,
          "the record's last write pushes, and the record is output once");
    check(s.pins().empty() && s.pins().in_use() == 0, "a copied write pins nothing");
    ack(pcb, s, 110);
    check(s.pins().empty(), "acknowledging copied bytes releases nothing");
}

void test_by_reference_released_in_ack_order() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    tcp_send_t<4> s(&pcb);
    block_t a;
    block_t b;
    check(
        send(s, a).end == tcp_write_end_t::COMPLETE && send(s, b).end == tcp_write_end_t::COMPLETE,
        "two frames queued");
    check(!any_copy(pcb) && pcb.writes.size() == 2 && pcb.writes[0].data == a.bytes.data() &&
              pcb.writes[0].len == a.bytes.size(),
          "each frame is one contiguous write, by reference: no header or payload copy");
    check(a.refs == 2 && b.refs == 2 && s.pins().pins() == 2 && s.pins().in_use() == 2008,
          "each frame pinned once");
    ack(pcb, s, 1003);
    check(a.refs == 2, "a frame is not released before its last byte is acknowledged");
    ack(pcb, s, 1);
    check(a.refs == 1 && b.refs == 2, "the first frame is released, the second still pinned");
    ack(pcb, s, 1004);
    check(b.refs == 1 && s.pins().empty() && s.pins().in_use() == 0,
          "the second frame is released once its bytes are acknowledged");
}

void test_one_block_shared_by_four_sessions() {
    std::array<tcp_pcb, 4> pcbs;
    block_t f;
    std::array<tcp_send_t<4>, 4> sessions{tcp_send_t<4>(&pcbs[0]), tcp_send_t<4>(&pcbs[1]),
                                          tcp_send_t<4>(&pcbs[2]), tcp_send_t<4>(&pcbs[3])};
    for (std::size_t i = 0; i < 4; ++i) {
        pcbs[i].snd_buf = 4096;
        (void)send(sessions[i], f);
    }
    bool copies = false;
    for (const tcp_pcb& p : pcbs) copies = copies || any_copy(p);
    check(f.refs == 5 && !copies, "four sessions hold four references to one block, no copy");
    for (std::size_t i = 0; i < 4; ++i) ack(pcbs[i], sessions[i], 1004);
    check(f.refs == 1, "the block lives until the last session's acknowledgement");
}

/**
 * @brief A frame of @p size through a send buffer of @p window with one pin: written by
 *        reference in pieces as the window frees, each piece acknowledged half then whole.
 */
void piecewise(std::size_t size, u16_t window) {
    tcp_pcb pcb;
    pcb.snd_buf = window;
    tcp_send_t<1> s(&pcb);
    block_t f(size);
    std::size_t off = 0;
    std::size_t pieces = 0;
    bool held_once = true;
    while (off < size) {
        const auto r = send(s, f, off);
        held_once = held_once && f.refs == 2;
        off += r.moved;
        ++pieces;
        if (r.end == tcp_write_end_t::COMPLETE) break;
        check(r.end == tcp_write_end_t::FULL && r.moved == window, "a piece fills the window");
        // Half acknowledged: the run is still held, and the rest still goes, by reference.
        ack(pcb, s, static_cast<u16_t>(window / 2));
        ack(pcb, s, static_cast<u16_t>(window - window / 2));
    }
    std::size_t written = 0;
    for (const fake_write_t& w : pcb.writes) written += w.len;
    check(off == size && written == size && !any_copy(pcb) && held_once,
          "the whole frame goes by reference, one pin held per piece");
    check(pieces == (size + window - 1) / window && s.pins().dropped() == 0,
          "never refused for its size, and a started frame is never skipped");
    ack(pcb, s, static_cast<u16_t>(size - (pieces - 1) * window));
    check(f.refs == 1 && s.pins().empty(), "the last acknowledgement releases the frame");
}

void test_piecewise_4k_and_16k() {
    piecewise(4096, 1000);
    piecewise(16384, 2920);
}

void test_resume_while_the_run_is_held() {
    tcp_pcb pcb;
    pcb.snd_buf = 1000;
    block_t f(4096);  // before the session, which still pins it when the test ends
    tcp_send_t<1> s(&pcb);
    (void)send(s, f);
    ack(pcb, s, 400);  // part of the run acknowledged: it stays held, the window frees 400
    const auto r = send(s, f, 1000);
    check(r.moved == 400 && f.refs == 2 && s.pins().pins() == 1 && s.pins().dropped() == 0,
          "the started frame's next piece extends its own run, with every pin held");
}

void test_pins_full_skips_and_counts() {
    tcp_pcb slow;
    tcp_pcb quick;
    slow.snd_buf = quick.snd_buf = 8192;
    block_t f1;  // the blocks before the sessions, which still pin them when the test ends
    block_t f2;
    block_t f3(16384);
    tcp_send_t<2> s(&slow);
    tcp_send_t<2> q(&quick);
    (void)send(s, f1);
    (void)send(s, f2);
    const auto r = send(s, f3);
    check(r.end == tcp_write_end_t::SKIPPED && r.moved == f3.bytes.size(),
          "with every pin held, a frame is skipped whole, reported taken");
    check(slow.writes.size() == 2 && f3.refs == 1 && s.pins().dropped() == 1,
          "the skipped frame queued nothing and is counted as dropped");
    check(send(q, f3).end == tcp_write_end_t::FULL && f3.refs == 2,
          "another session still takes the frame");
    ack(slow, s, 1004);
    check(send(s, f3).moved == 8192 - 1004 && s.pins().pins() == 2,
          "once a pin is released, the session takes frames again");
}

void test_graceful_close_holds_pins_until_ack() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    tcp_send_t<4> s(&pcb);
    block_t f;
    (void)send(s, f);
    s.close();
    check(pcb.shut_tx && !pcb.closed && !pcb.aborted && s.closing() && !s.done(),
          "a graceful close with pins shuts the send side and keeps the pcb");
    check(f.refs == 2 && s.pins().pinned_at_close() == 1004,
          "the pins stay, and the bytes of the runs held at the close are counted");
    check(send(s, f).end == tcp_write_end_t::GONE, "a closing session takes no more writes");
    ack(pcb, s, 1004);
    check(f.refs == 1 && pcb.closed && pcb.detached && s.done(),
          "the last acknowledgement releases the pins and hands the pcb to lwIP");
}

void test_graceful_close_freed_by_err() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    tcp_send_t<4> s(&pcb);
    block_t f;
    (void)send(s, f);
    s.close();
    s.on_err();
    check(f.refs == 1 && s.done() && !pcb.aborted,
          "lwIP's error callback frees a closing session's segments and its pins");
    s.abort();
    check(f.refs == 1 && !pcb.aborted, "an abort after the error callback releases nothing twice");
}

void test_close_with_nothing_pinned() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    tcp_send_t<4> s(&pcb);
    s.close();
    check(pcb.closed && pcb.detached && !pcb.shut_tx && s.done() && s.pins().pinned_at_close() == 0,
          "a close with nothing pinned hands the pcb to lwIP at once");
}

void test_failed_close_aborts() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    pcb.close_answer = ERR_MEM;
    tcp_send_t<4> s(&pcb);
    s.close();
    check(!pcb.closed && pcb.aborted && s.done(), "a tcp_close lwIP refuses ends in an abort");
}

void test_failed_shutdown_aborts() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    pcb.shutdown_answer = ERR_MEM;
    tcp_send_t<4> s(&pcb);
    block_t f;
    (void)send(s, f);
    s.close();
    check(pcb.aborted && !s.closing() && s.done() && f.refs == 1,
          "a tcp_shutdown lwIP refuses ends in an abort that releases every pin");
}

void test_failure_teardown_aborts() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    tcp_send_t<4> s(&pcb);
    block_t f;
    block_t g;
    (void)send(s, f);
    (void)send(s, g);
    s.abort();
    check(pcb.aborted && pcb.detached && s.done() && f.refs == 1 && g.refs == 1 &&
              s.pins().in_use() == 0,
          "a failure teardown aborts the pcb and releases every pin at once");
}

void test_destroyed_record_aborts() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    block_t f;
    {
        tcp_send_t<4> s(&pcb);
        (void)send(s, f);
        s.close();
    }
    check(pcb.aborted && f.refs == 1,
          "a record destroyed while closing aborts it, so no pin outlives it");
}

void test_failed_connection() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    pcb.fail = ERR_CONN;
    tcp_send_t<4> s(&pcb);
    block_t f;
    const auto r = send(s, f);
    check(r.end == tcp_write_end_t::GONE && r.moved == 0 && f.refs == 1,
          "a failed connection queues and pins nothing");
}

void test_counters_wrap() {
    tcp_pcb pcb;
    tcp_send_t<4> s(&pcb);
    static std::array<std::byte, 0xFFFF> filler{};
    // Copied bytes up to 500 short of 2^32, each batch acknowledged.
    std::uint64_t left = (std::uint64_t{1} << 32) - 500;
    while (left != 0) {
        const auto n = static_cast<u16_t>(std::min<std::uint64_t>(left, filler.size()));
        pcb.snd_buf = n;
        const ::iovec v{filler.data(), n};
        (void)s.write(std::span<const ::iovec>(&v, 1), nullptr, false);
        ack(pcb, s, n);
        pcb.writes.clear();
        left -= n;
    }
    pcb.snd_buf = 4096;
    block_t f;
    (void)send(s, f);  // its run ends 504 bytes past the wrap
    ack(pcb, s, 1003);
    check(f.refs == 2, "across the 2^32 wrap, a run is held until its last byte");
    ack(pcb, s, 1);
    check(f.refs == 1 && s.pins().empty(), "and released at it");
}

}  // namespace

int main() {
    test_copy_without_pin();
    test_by_reference_released_in_ack_order();
    test_one_block_shared_by_four_sessions();
    test_piecewise_4k_and_16k();
    test_resume_while_the_run_is_held();
    test_pins_full_skips_and_counts();
    test_graceful_close_holds_pins_until_ack();
    test_graceful_close_freed_by_err();
    test_close_with_nothing_pinned();
    test_failed_close_aborts();
    test_failed_shutdown_aborts();
    test_failure_teardown_aborts();
    test_destroyed_record_aborts();
    test_failed_connection();
    test_counters_wrap();
    return tr::testing::summary("lwip_raw_tcp_send");
}
