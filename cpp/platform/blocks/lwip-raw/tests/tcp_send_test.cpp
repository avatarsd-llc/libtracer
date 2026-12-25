/**
 * @file
 * @brief The lwip-raw block's TCP write against a fake raw TCP API (#3353): release in ACK
 *        order, one block shared by N sessions, the per-session cap's skip and count, a part
 *        write resumed, and both teardowns with data in flight.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built with `LIBTRACER_SEND_BY_REF_MIN` set and lwIP's `LWIP_NETIF_TX_SINGLE_PBUF` at 0, the
 * configuration the policy needs; send_by_ref_refusal.cpp proves the other one refused.
 */
#include "tcp_send.hpp"

#include <sys/uio.h>

#include <array>
#include <cstddef>
#include <span>

#include "test_support.hpp"

namespace {

using tr::net::detail::send_pin_t;
using tr::net::detail::tcp_write_end_t;
using tr::testing::check;

/** @brief A small cap so that a few ~1 KiB frames reach it: 2048 B, 4 frames. */
using session_t = tr::net::detail::tcp_send_t<2048, 4>;

/** @brief A shared egress frame: a whole wire frame and its reference count. */
struct block_t {
    std::array<std::byte, 1004> bytes{}; /**< @brief Header and payload, built once. */
    int refs = 1;                        /**< @brief The sender's own, then one per run. */

    /** @brief The pin a write of this block carries. */
    [[nodiscard]] send_pin_t pin(bool first = true) {
        return {.owner = this,
                .retain = [](void* o) noexcept { ++static_cast<block_t*>(o)->refs; },
                .release = [](void* o) noexcept { --static_cast<block_t*>(o)->refs; },
                .first = first};
    }
    /** @brief The block as one gather entry, from byte @p off . */
    [[nodiscard]] ::iovec iov(std::size_t off = 0) {
        return {bytes.data() + off, bytes.size() - off};
    }
};

/** @brief Write @p b from @p off through @p s , by reference. */
tr::net::detail::tcp_write_result_t send(session_t& s, block_t& b, std::size_t off = 0) {
    const ::iovec v = b.iov(off);
    const send_pin_t pin = b.pin(off == 0);
    return s.write(std::span<const ::iovec>(&v, 1), &pin, false);
}

/** @brief The peer acknowledges @p n bytes: lwIP frees the room, then calls `tcp_sent`. */
void ack(tcp_pcb& pcb, session_t& s, u16_t n) {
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
    session_t s(&pcb);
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
    session_t s(&pcb);
    block_t a;
    block_t b;
    check(
        send(s, a).end == tcp_write_end_t::COMPLETE && send(s, b).end == tcp_write_end_t::COMPLETE,
        "two frames queued");
    check(!any_copy(pcb) && pcb.writes.size() == 2 && pcb.writes[0].data == a.bytes.data() &&
              pcb.writes[0].len == a.bytes.size(),
          "each frame is one contiguous write, by reference: no header or payload copy");
    check(a.refs == 2 && b.refs == 2 && s.pins().in_use() == 2008, "each frame pinned once");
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
    std::array<session_t, 4> sessions{session_t(&pcbs[0]), session_t(&pcbs[1]), session_t(&pcbs[2]),
                                      session_t(&pcbs[3])};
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

void test_over_cap_skips_and_counts() {
    tcp_pcb slow;
    tcp_pcb quick;
    slow.snd_buf = quick.snd_buf = 8192;
    session_t s(&slow);
    session_t q(&quick);
    block_t f1;
    block_t f2;
    block_t f3;
    (void)send(s, f1);
    (void)send(s, f2);
    const auto r = send(s, f3);
    check(r.end == tcp_write_end_t::SKIPPED && r.moved == f3.bytes.size(),
          "a frame over the session's cap is skipped whole, reported taken");
    check(slow.writes.size() == 2 && f3.refs == 1 && s.pins().refused() == 1,
          "the skipped frame queued nothing and is counted");
    check(send(q, f3).end == tcp_write_end_t::COMPLETE && f3.refs == 2,
          "another session still delivers the frame");
    ack(slow, s, 2008);
    check(send(s, f3).end == tcp_write_end_t::COMPLETE,
          "once acknowledged, the session takes frames again");
}

void test_part_write_resumes_without_skip() {
    tcp_pcb pcb;
    pcb.snd_buf = 600;
    session_t s(&pcb);
    block_t f;
    const auto r = send(s, f);
    check(r.end == tcp_write_end_t::FULL && r.moved == 600 && f.refs == 2,
          "a full send buffer cuts the frame; its first part is pinned");
    check(pcb.outputs == 1, "the part queued is output");
    block_t other;
    check(send(s, other).moved == 0 && s.pins().in_use() == 1004,
          "a frame the full buffer refused whole keeps no reservation");
    ack(pcb, s, 600);
    check(f.refs == 1, "the acknowledged part is released");
    const auto rest = send(s, f, 600);
    check(rest.end == tcp_write_end_t::COMPLETE && rest.moved == 404 && f.refs == 2,
          "the rest of a started frame is never skipped, and pins again");
    ack(pcb, s, 404);
    check(f.refs == 1 && s.pins().refused() == 0 && s.pins().in_use() == 0,
          "the whole frame released, nothing skipped, nothing reserved");
}

void test_graceful_close_holds_pins_until_ack() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    session_t s(&pcb);
    block_t f;
    (void)send(s, f);
    s.close();
    check(pcb.shut_tx && !pcb.closed && !pcb.aborted && s.closing() && !s.done(),
          "a graceful close with pins shuts the send side and keeps the pcb");
    check(f.refs == 2 && s.pins().pinned_at_close() == 1004,
          "the pins stay, and the bytes pinned at the close are counted");
    check(send(s, f).end == tcp_write_end_t::GONE, "a closing session takes no more writes");
    ack(pcb, s, 1004);
    check(f.refs == 1 && pcb.closed && pcb.detached && s.done(),
          "the last acknowledgement releases the pins and hands the pcb to lwIP");
}

void test_graceful_close_freed_by_err() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    session_t s(&pcb);
    block_t f;
    (void)send(s, f);
    s.close();
    s.on_err();
    check(f.refs == 1 && s.done() && !pcb.aborted,
          "lwIP's error callback frees a closing session's segments and its pins");
}

void test_close_with_nothing_pinned() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    session_t s(&pcb);
    s.close();
    check(pcb.closed && pcb.detached && !pcb.shut_tx && s.done() && s.pins().pinned_at_close() == 0,
          "a close with nothing pinned hands the pcb to lwIP at once");
}

void test_failure_teardown_aborts() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    session_t s(&pcb);
    block_t f;
    block_t g;
    (void)send(s, f);
    (void)send(s, g);
    s.abort();
    check(pcb.aborted && pcb.detached && s.done() && f.refs == 1 && g.refs == 1 &&
              s.pins().in_use() == 0,
          "a failure teardown aborts the pcb and releases every pin at once");
}

void test_failed_connection() {
    tcp_pcb pcb;
    pcb.snd_buf = 4096;
    pcb.fail = ERR_CONN;
    session_t s(&pcb);
    block_t f;
    const auto r = send(s, f);
    check(r.end == tcp_write_end_t::GONE && r.moved == 0 && f.refs == 1,
          "a failed connection queues and pins nothing");
}

}  // namespace

int main() {
    test_copy_without_pin();
    test_by_reference_released_in_ack_order();
    test_one_block_shared_by_four_sessions();
    test_over_cap_skips_and_counts();
    test_part_write_resumes_without_skip();
    test_graceful_close_holds_pins_until_ack();
    test_graceful_close_freed_by_err();
    test_close_with_nothing_pinned();
    test_failure_teardown_aborts();
    test_failed_connection();
    return tr::testing::summary("lwip_raw_tcp_send");
}
