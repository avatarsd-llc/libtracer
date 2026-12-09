/**
 * @file
 * @brief #3091 — a push made on the server task is staged, then flushed in the call: no
 *        control-queue post, the same staging and lane rules as a push from any other task.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Same construction as the #2095 per-peer TX suite: the REAL chip translation unit
 * (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) compiled against the host fake of
 * `esp_http_server` (fake_httpd.hpp). The fake makes a thread the server task only inside its
 * own server entry points (a delivered frame, a run work item, a session open), so the same
 * test thread is a producer outside them. What is pinned:
 *   1. a push from inside a frame handler to ANOTHER session is on its wire when the handler
 *      returns, and nothing was posted to the control queue;
 *   2. parity: the same pushes from another task (each flush run before the next) give the
 *      same wire bytes, link counters and per-peer counters, tx_conflated included, with room
 *      and without;
 *   3. lane order: a frame already staged on a lane goes out before the in-frame push behind
 *      it (STREAM), and a SAMPLE still replaces the one waiting on its path;
 *   4. a gathered frame of eight parts, of nine and of twelve from inside a frame goes out
 *      whole;
 *   5. a socket that takes nothing: the push holds, nothing waits, nothing is posted, and the
 *      link's next event (the session's next frame) sends it;
 *   6. one event with room writes a full queue (one frame on the wire, eight waiting) in a
 *      single flush, two frames a round up to the 5-round bound; a frame staged during the
 *      last round stays held until flush_held. A flush writes while the socket takes whole
 *      frames and stops at the first refused or partial write; the rest of a partly written
 *      frame goes out on the link's next event, and on a quiet link the application's sweep
 *      alone finishes it;
 *   7. a push made while a flush is inside a write is staged and goes out in that flush;
 *   8. close_peer on the server task closes in the call, and answers false inside a flush; a
 *      reply to the closed session from the same handler is counted as sent to a dead peer;
 *   9. no server-task path posts: frames, work items, sweep and flush_held;
 *  10. a destructor on another task joins a work item's in-place flush (the TSan lane).
 */

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fake_httpd.hpp"
#include "libtracer/egress.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer/value.hpp"
#include "libtracer_esp/httpd_ws_link.hpp"

namespace {

using fake_httpd::send_result_t;
using tr::net::httpd_ws_link_t;

int g_failures = 0;

/** @brief Record one assertion's verdict. */
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief The fake server's handle, as the adopting constructor takes it. */
httpd_handle_t handle() { return static_cast<httpd_handle_t>(&fake_httpd::instance()); }

/** @brief A minimal frame body: the link only has to accept and route it. */
const std::byte kBody[] = {std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};

constexpr int kFrom = 720; /**< @brief The session whose frame the handler is serving. */
constexpr int kTo = 721;   /**< @brief The session the handler pushes to. */

/** @brief Drain the control queue to quiescence, as the httpd task does. */
void drain() {
    while (fake_httpd::instance().run_pending() != 0) {
    }
}

/** @brief A link that adopts the fake server, peer-named so each peer has a name. */
tr::mem::poly_ptr_t<httpd_ws_link_t> make_link() {
    return tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                               tr::net::httpd_ws_config_t{.peer_named = true});
}

/** @brief Admit @p fd and claim it as a peer (the lazy first-data-frame claim). */
void claim(int fd) {
    fake_httpd::instance().open_session(fd);
    (void)fake_httpd::instance().deliver_frame(fd, kBody);
}

/** @brief The slot a session of the rig sits in: claimed in order, so @ref kFrom is 0. */
std::size_t slot_of(int fd) { return fd == kFrom ? 0 : 1; }

/** @brief The name the link lists for the rig's session on @p fd. */
std::string name_of(httpd_ws_link_t& link, int fd) {
    return fake_httpd::session_in_slot(link, slot_of(fd));
}

/** @brief The directed endpoint of the rig's session on @p fd. */
tr::net::transport_t* peer_of(httpd_ws_link_t& link, int fd) {
    return link.peer_link(name_of(link, fd));
}

/** @brief The binary frames fully written to @p fd since the last clear, in send order. */
std::vector<std::vector<std::byte>> frames_to(int fd) {
    std::vector<std::vector<std::byte>> out;
    for (const auto& f : fake_httpd::instance().sent_frames())
        if (f.fd == fd && f.type == HTTPD_WS_TYPE_BINARY) out.push_back(f.payload);
    return out;
}

/** @brief A one-byte frame carrying @p tag. */
std::array<std::byte, 1> tagged(std::size_t tag) { return {static_cast<std::byte>(tag & 0xFF)}; }

/** @brief Push @p bytes to @p to as a subscription delivery does: the retained directed send,
 *         staged by its lane. (A plain span send from a handler is a REPLY, written in-call
 *         by send_in_call, and not what this suite is about.) */
void push(tr::net::transport_t& to, std::span<const std::byte> bytes,
          const tr::graph::delivery_lane_t& lane = {},
          std::span<const std::span<const std::byte>> head = {}) {
    const tr::graph::value_ref_t v =
        tr::graph::value_ref_t::adopt(tr::graph::value_t::make_copy(bytes, tr::mem::heap_source()));
    to.send(head, *v, lane);
}

const int kPaths[2] = {}; /**< @brief Lane keys: compared, never dereferenced. */

/** @brief Deliver the one-byte value @p tag to every peer on @p lane (the retained send). */
void vertex_value(httpd_ws_link_t& link, std::size_t tag, const tr::graph::delivery_lane_t& lane) {
    const auto b = tagged(tag);
    const tr::graph::value_ref_t v =
        tr::graph::value_ref_t::adopt(tr::graph::value_t::make_copy(b, tr::mem::heap_source()));
    link.send(std::span<const std::span<const std::byte>>(), *v, lane);
}

/** @brief The handler: on each frame from @ref kFrom, run what the case armed. */
class app_t {
   public:
    std::function<void()> on_frame; /**< @brief The case's push, on the server task. */

    /** @brief The peer-named receiver, on the httpd task. */
    void operator()(tr::net::peer_handle_t, std::span<const std::byte>) {
        if (on_frame) on_frame();
    }
};

/** @brief Retire the link and the fake's sessions between cases. */
void reset(tr::mem::poly_ptr_t<httpd_ws_link_t>& link) {
    link.reset();
    fake_httpd::instance().set_write_hook({});
    fake_httpd::instance().set_queue_capacity(0);
    fake_httpd::instance().close_all();
    fake_httpd::instance().clear_sent_frames();
    drain();
}

/** @brief Two claimed sessions, @ref kFrom and @ref kTo, and the handler wired. */
struct rig_t {
    tr::mem::poly_ptr_t<httpd_ws_link_t> link = make_link();
    app_t app;
    tr::net::transport_t* to = nullptr;

    rig_t() {
        claim(kFrom);
        claim(kTo);
        drain();
        link->set_peer_receiver(app);
        to = peer_of(*link, kTo);
        fake_httpd::instance().clear_sent_frames();
    }
    ~rig_t() { reset(link); }
    rig_t(const rig_t&) = delete;
    rig_t& operator=(const rig_t&) = delete;

    /** @brief One frame from @ref kFrom: the handler runs on the server task. */
    void frame() { (void)fake_httpd::instance().deliver_frame(kFrom, kBody); }
};

// ---------------------------------------------------------------------------
// 1, 9 — in-frame push to another session: on the wire, nothing posted.
// ---------------------------------------------------------------------------
void test_in_frame_push_to_another_session() {
    std::printf("in-frame push to another session:\n");
    rig_t r;
    check(r.to != nullptr, "the second session resolves to a directed endpoint");
    const auto v = tagged(0x31);
    r.app.on_frame = [&] { push(*r.to, v); };
    const std::size_t posts = fake_httpd::instance().server_thread_posts();
    const std::size_t posted = fake_httpd::instance().work_posted();
    r.frame();
    const auto got = frames_to(kTo);
    check(got.size() == 1 && got[0].size() == 1 && got[0][0] == v[0],
          "the frame is on the second session's wire when the handler returns");
    check(
        fake_httpd::instance().work_posted() == posted && fake_httpd::instance().queue_depth() == 0,
        "nothing was posted to the control queue");
    check(fake_httpd::instance().server_thread_posts() == posts,
          "and the server task posted nothing at all");

    // The fan-out from inside a frame takes the same path.
    fake_httpd::instance().clear_sent_frames();
    const auto all = tagged(0x32);
    r.app.on_frame = [&] { vertex_value(*r.link, std::to_integer<std::size_t>(all[0]), {}); };
    r.frame();
    check(frames_to(kTo).size() == 1 && frames_to(kFrom).size() == 1,
          "an in-frame fan-out reaches both sessions in the call");
    check(fake_httpd::instance().work_posted() == posted, "still nothing posted");
}

// ---------------------------------------------------------------------------
// 2 — parity with a push from another task.
// ---------------------------------------------------------------------------
/** @brief What one parity run left behind: the wire, the link's counters and the peer's. */
struct parity_t {
    std::vector<std::byte> wire;      /**< @brief Every byte written to kTo. */
    httpd_ws_link_t::stats_t stats{}; /**< @brief The link-wide counters. */
    tr::net::link_counters_t peer{};  /**< @brief kTo's per-peer counters. */
    std::size_t frames = 0;           /**< @brief Whole frames on kTo's wire. */
};

/** @brief One frame from kFrom, and three SAMPLE pushes of one path to kTo (two conflate
 *         when the socket holds them): inside the handler, or from this thread after it,
 *         each flushed before the next. */
parity_t parity_run(bool in_frame, bool room) {
    rig_t r;
    if (!room) fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT});
    const tr::graph::delivery_lane_t lane{.key = &kPaths[1], .depth = 1};
    // Off the task each push's posted flush runs before the next push, the interleaving the
    // in-place flush gives a handler's pushes.
    const auto pushes = [&] {
        for (std::size_t i = 0; i < 3; ++i) {
            push(*r.to, tagged(0x41 + i), lane);
            if (!in_frame) drain();
        }
    };
    if (in_frame) r.app.on_frame = pushes;
    r.frame();
    r.app.on_frame = nullptr;
    if (!in_frame) pushes();
    drain();
    parity_t out;
    out.wire = fake_httpd::instance().wire(kTo);
    out.stats = r.link->stats();
    r.link->enumerate_peer_stats([&](const httpd_ws_link_t::peer_stats_t& p) {
        if (p.slot == slot_of(kTo)) out.peer = p.c;
    });
    out.frames = frames_to(kTo).size();
    return out;
}

/** @brief The per-peer counters this build keeps, timestamps aside (the traffic half is off
 *         in the host build). */
bool same_peer_counters(const tr::net::link_counters_t& a, const tr::net::link_counters_t& b) {
    return a.tx_conflated == b.tx_conflated && a.tx_queue_peak == b.tx_queue_peak;
}

void test_parity_with_another_task() {
    std::printf("parity, in-frame vs another task:\n");
    {
        rig_t r;
        const std::size_t posted = fake_httpd::instance().work_posted();
        push(*r.to, tagged(0x40));  // the test thread, outside any server entry
        check(fake_httpd::instance().work_posted() == posted + 1,
              "from another task the push posts one flush");
    }
    for (const bool room : {true, false}) {
        const parity_t off = parity_run(false, room);
        const parity_t in = parity_run(true, room);
        std::printf("    %s: %zu frames, conflated %u\n", room ? "room" : "no room", in.frames,
                    static_cast<unsigned>(in.peer.tx_conflated));
        check(in.wire == off.wire && in.frames == off.frames,
              room ? "with room: the same bytes on the wire" : "without room: the same (none)");
        check(std::memcmp(&in.stats, &off.stats, sizeof(in.stats)) == 0,
              "  and the same link counters, every one");
        check(same_peer_counters(in.peer, off.peer), "  and the same per-peer counters");
        if (!room) check(in.peer.tx_conflated == 2, "  the held SAMPLEs conflated, counted alike");
    }
}

// ---------------------------------------------------------------------------
// 3 — lane order behind a frame already staged.
// ---------------------------------------------------------------------------
void test_lane_order() {
    std::printf("lane order behind a staged frame:\n");
    for (const bool sample : {false, true}) {
        rig_t r;
        const tr::graph::delivery_lane_t lane{.key = &kPaths[0],
                                              .depth = static_cast<std::uint16_t>(sample ? 1 : 3)};
        fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT});
        vertex_value(*r.link, 0x51, lane);  // another task: staged, its flush finds no room
        drain();
        fake_httpd::instance().clear_sent_frames();
        // The frame's own entry still finds no room (its resume of held frames writes
        // nothing); the in-frame push is staged on the same lane, and the in-place flush
        // behind it finds room.
        fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT, send_result_t::FULL});
        r.app.on_frame = [&] { vertex_value(*r.link, 0x52, lane); };
        r.frame();
        const auto got = frames_to(kTo);
        if (sample) {
            check(got.size() == 1 && got[0][0] == std::byte{0x52} &&
                      r.link->stats().tx_conflated >= 1,
                  "SAMPLE: the in-frame value replaced the one waiting on its path, in the call");
        } else {
            check(got.size() == 2 && got[0][0] == std::byte{0x51} && got[1][0] == std::byte{0x52},
                  "STREAM: the staged frame went first, the in-frame one behind it, in the call");
        }
    }
}

// ---------------------------------------------------------------------------
// 4 — gathered frames at, and past, eight parts from inside a frame.
// ---------------------------------------------------------------------------
/** @brief Push a frame of @p n three-byte parts from a handler (head of n-1, the value last)
 *         and report whether it arrived as one whole frame. */
bool gathered_arrives_whole(std::size_t n) {
    rig_t r;
    std::vector<std::array<std::byte, 3>> parts(n);
    std::vector<std::span<const std::byte>> iov(n);
    std::vector<std::byte> want;
    for (std::size_t i = 0; i < n; ++i) {
        parts[i] = {std::byte(i), std::byte(i + 0x40), std::byte(i + 0x80)};
        iov[i] = parts[i];
        want.insert(want.end(), parts[i].begin(), parts[i].end());
    }
    r.app.on_frame = [&] {
        push(*r.to, iov[n - 1], {}, std::span<const std::span<const std::byte>>(iov.data(), n - 1));
    };
    r.frame();
    const auto got = frames_to(kTo);
    return got.size() == 1 && got[0] == want;
}

/** @brief Eight parts: the most an in-frame gathered send ever held in a fixed array. */
void test_eight_parts() {
    std::printf("a gathered frame of eight parts, in-frame:\n");
    check(gathered_arrives_whole(8), "the eight parts arrive as one whole frame");
    check(gathered_arrives_whole(9), "and nine, one past it");
}

/** @brief Well past eight: the frame is staged as a block, with no array of parts. */
void test_many_parts() {
    std::printf("a gathered frame of twelve parts, in-frame:\n");
    check(gathered_arrives_whole(12), "the twelve parts arrive as one whole frame");
}

// ---------------------------------------------------------------------------
// 5 — a socket that takes nothing.
// ---------------------------------------------------------------------------
void test_socket_takes_nothing() {
    std::printf("a socket that takes nothing:\n");
    rig_t r;
    fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT});
    const auto v = tagged(0x61);
    r.app.on_frame = [&] { push(*r.to, v); };
    const std::size_t posts = fake_httpd::instance().server_thread_posts();
    const std::size_t waited = fake_httpd::instance().waited_writes(kTo);
    r.frame();
    check(frames_to(kTo).empty(), "the frame holds");
    check(fake_httpd::instance().waited_writes(kTo) == waited, "no write waited on the socket");
    check(fake_httpd::instance().server_thread_posts() == posts &&
              fake_httpd::instance().queue_depth() == 0,
          "and nothing was posted");
    fake_httpd::instance().set_send_script(kTo, {send_result_t::FULL});
    r.app.on_frame = nullptr;
    (void)fake_httpd::instance().deliver_frame(kTo, kBody);  // the link's next event
    check(frames_to(kTo).size() == 1, "the session's next frame sends what it held");
    check(fake_httpd::instance().server_thread_posts() == posts, "still without a post");
}

// ---------------------------------------------------------------------------
// 6 — nine frames in one flush; a partial write resumes on events.
// ---------------------------------------------------------------------------
void test_nine_frames_and_partial_resume() {
    std::printf("one flush writes a full queue, up to its round bound; then a partial write:\n");
    rig_t r;
    // Nine frames behind a socket with no room: one on the wire, kTxWaitDepth (8) waiting.
    fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT});
    r.app.on_frame = [&] {
        for (std::size_t i = 0; i < 9; ++i) push(*r.to, tagged(0x70 + i));
    };
    r.frame();
    r.app.on_frame = nullptr;
    check(frames_to(kTo).empty(), "nine frames staged behind a full socket");
    // One event with room. A session writes two frames a round, so the flush's five rounds
    // write ten: a frame staged while round 1 writes (0x79) goes out in round 5, and one
    // staged while round 5 writes its second frame (0x7A) is left held for the next event.
    fake_httpd::instance().set_send_script(kTo, {send_result_t::FULL});
    std::size_t to_writes = 0;
    std::function<void(int)> hook = [&](int fd) {
        if (fd == kTo) ++to_writes;
        if (to_writes == 2) push(*r.to, tagged(0x79));
        if (to_writes == 10) push(*r.to, tagged(0x7A));
        if (to_writes < 10) fake_httpd::instance().set_write_hook(hook);
    };
    fake_httpd::instance().set_write_hook(hook);
    const std::size_t w0 = fake_httpd::instance().writes(kTo);
    (void)fake_httpd::instance().deliver_frame(kTo, kBody);  // the one event
    auto got = frames_to(kTo);
    bool ordered = got.size() == 10;
    for (std::size_t i = 0; ordered && i < 10; ++i) ordered = got[i][0] == std::byte(0x70 + i);
    check(ordered && fake_httpd::instance().writes(kTo) - w0 == 10,
          "the one flush wrote ten frames in order, five rounds of two");
    check(fake_httpd::instance().queue_depth() == 0, "with nothing posted");
    r.link->flush_held();  // from this thread: posts one flush
    drain();
    got = frames_to(kTo);
    check(got.size() == 11 && got[10][0] == std::byte{0x7A},
          "the frame staged in the last round was held, and flush_held sent it");

    // A socket that takes half of each write: the frame finishes over the link's events.
    fake_httpd::instance().clear_sent_frames();
    fake_httpd::instance().set_send_script(kTo, {send_result_t::SHORT, send_result_t::SHORT,
                                                 send_result_t::SHORT, send_result_t::FULL});
    const std::vector<std::byte> big(1024, std::byte{0x5A});
    r.app.on_frame = [&] { push(*r.to, big); };
    const std::size_t w1 = fake_httpd::instance().writes(kTo);
    r.frame();
    const std::size_t first = fake_httpd::instance().writes(kTo) - w1;
    check(first == 1 && frames_to(kTo).empty(),
          "a write that took part of the frame ends the call's flush; the rest is held");
    r.app.on_frame = nullptr;
    std::size_t events = 0;
    while (frames_to(kTo).empty() && events < 64) {
        fake_httpd::instance().post([&] { r.link->flush_held(); });
        drain();
        ++events;
    }
    check(frames_to(kTo).size() == 1 && frames_to(kTo)[0] == big && events == 3,
          "flush_held on the server task resumes it, one write per event, byte-exact");
    check(fake_httpd::instance().queue_depth() == 0, "and leaves nothing queued behind it");
}

// ---------------------------------------------------------------------------
// 6b — the flush writes until the socket refuses; only sweep finishes a quiet link's frame.
// ---------------------------------------------------------------------------
void test_flush_writes_until_refused() {
    std::printf("the flush writes until the socket refuses:\n");
    rig_t r;
    fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT});
    r.app.on_frame = [&] {
        for (std::size_t i = 0; i < 4; ++i) {
            const auto v = tagged(0xB0 + i);
            push(*r.to, v);
        }
    };
    r.frame();  // four frames held: the first write found no room
    check(frames_to(kTo).empty(), "four frames are held behind a refused write");
    // Room for two whole frames, then part of the third.
    fake_httpd::instance().set_send_script(
        kTo, {send_result_t::FULL, send_result_t::FULL, send_result_t::SHORT, send_result_t::FULL});
    const std::size_t w0 = fake_httpd::instance().writes(kTo);
    r.app.on_frame = nullptr;
    (void)fake_httpd::instance().deliver_frame(kTo, kBody);  // one link event
    check(fake_httpd::instance().writes(kTo) - w0 == 3 && frames_to(kTo).size() == 2,
          "one event writes both whole frames and stops at the partial third");
    (void)fake_httpd::instance().deliver_frame(kTo, kBody);  // the next event
    const auto got = frames_to(kTo);
    bool ordered = got.size() == 4;
    for (std::size_t i = 0; ordered && i < 4; ++i) ordered = got[i][0] == std::byte(0xB0 + i);
    check(ordered, "the next event finishes the third and writes the fourth, in order");
}

void test_sweep_finishes_a_quiet_link() {
    std::printf("only sweep finishes a partly written frame on a quiet link:\n");
    rig_t r;
    fake_httpd::instance().set_send_script(kTo, {send_result_t::SHORT, send_result_t::FULL});
    const std::vector<std::byte> big(2048, std::byte{0x6E});
    r.app.on_frame = [&] { push(*r.to, big); };
    r.frame();
    r.app.on_frame = nullptr;
    check(frames_to(kTo).empty(), "the frame is partly written and held");
    drain();
    check(frames_to(kTo).empty() && fake_httpd::instance().queue_depth() == 0,
          "nothing inside the link finishes it: no post, no wait");
    (void)r.link->sweep(1, 0);  // the application's tick, from its own task
    drain();
    check(frames_to(kTo).size() == 1 && frames_to(kTo)[0] == big,
          "the application's sweep finishes it, byte-exact");
    check(r.link->stats().sessions_condemned == 0, "and the session is not condemned");
}

// ---------------------------------------------------------------------------
// 7 — a push while a flush is inside a write.
// ---------------------------------------------------------------------------
void test_push_inside_a_flush() {
    std::printf("a push while a flush is writing:\n");
    rig_t r;
    const auto a = tagged(0x81);
    const auto b = tagged(0x82);
    fake_httpd::instance().set_write_hook(
        [&](int) { push(*r.to, b); });  // inside the flush's write
    r.app.on_frame = [&] { push(*r.to, a); };
    const std::size_t posts = fake_httpd::instance().server_thread_posts();
    r.frame();
    const auto got = frames_to(kTo);
    check(got.size() == 2 && got[0][0] == a[0] && got[1][0] == b[0],
          "the nested push went out in the same flush, behind the first");
    check(fake_httpd::instance().server_thread_posts() == posts, "with nothing posted");
}

void test_close_peer_inside_a_flush() {
    std::printf("close_peer inside a flush:\n");
    // Inside a flush (an application sink called from a write), close_peer answers false and
    // closes nothing; the caller may retry once the flush is done.
    rig_t q;
    const std::string name = name_of(*q.link, kTo);
    bool inside = true;
    fake_httpd::instance().set_write_hook([&](int) { inside = q.link->bus()->close_peer(name); });
    q.app.on_frame = [&] { push(*q.to, tagged(0x92)); };
    q.frame();
    check(
        !inside && fake_httpd::instance().has_session(kTo) && !fake_httpd::instance().is_shut(kTo),
        "inside a flush close_peer answers false and the session stays open");
}

// ---------------------------------------------------------------------------
// 8 — close_peer on the server task.
// ---------------------------------------------------------------------------
void test_close_peer_in_call() {
    std::printf("close_peer on the server task:\n");
    rig_t r;
    const std::string to_name = name_of(*r.link, kTo);
    bool closed = false;
    r.app.on_frame = [&] { closed = r.link->bus()->close_peer(to_name); };
    const std::size_t posts = fake_httpd::instance().server_thread_posts();
    r.frame();
    check(closed, "close_peer answered true");
    check(!fake_httpd::instance().has_session(kTo) || fake_httpd::instance().is_shut(kTo),
          "the session is closed when the handler returns");
    check(fake_httpd::instance().server_thread_posts() == posts, "nothing was posted");

    // The session being served, closed from its own handler, then answered: the reply is a
    // send to a dead peer, counted, never a write.
    tr::net::transport_t* const self = peer_of(*r.link, kFrom);
    const std::string self_name = name_of(*r.link, kFrom);
    const auto v = tagged(0x91);
    const std::uint32_t dead = r.link->stats().tx_to_dead_peer;
    fake_httpd::instance().clear_sent_frames();
    r.app.on_frame = [&] {
        closed = r.link->bus()->close_peer(self_name);
        if (self != nullptr) self->send(std::span<const std::byte>(v));
    };
    r.frame();
    check(closed && frames_to(kFrom).empty(), "the self-close went first, the reply was not sent");
    check(r.link->stats().tx_to_dead_peer == dead + 1, "and is counted in tx_to_dead_peer");
}

// ---------------------------------------------------------------------------
// 9 — no server-task path posts.
// ---------------------------------------------------------------------------
void test_no_server_task_posts() {
    std::printf("no server-task path posts:\n");
    rig_t r;
    const auto v = tagged(0xA1);
    const std::size_t posts = fake_httpd::instance().server_thread_posts();
    fake_httpd::instance().set_send_script(kTo, {send_result_t::TIMEOUT});
    r.app.on_frame = [&] { push(*r.to, v); };
    r.frame();  // a held frame: tx_held_ is set
    fake_httpd::instance().post([&] {
        push(*r.to, v);
        r.link->flush_held();
        (void)r.link->sweep(1, 0);
    });
    drain();
    check(fake_httpd::instance().server_thread_posts() == posts,
          "a frame, a work item, flush_held and sweep on the server task posted nothing");
}

// ---------------------------------------------------------------------------
// 10 — a push from a work item against a destructor on another task.
// ---------------------------------------------------------------------------
/**
 * @brief A push made from an httpd work item flushes in the call, registered on the handler
 *        gate; a destructor started on another task while that flush is inside its write
 *        joins it and returns only after it. The link lives in storage the test owns, so the
 *        push's own return path after the flush reads no freed memory (the contract every
 *        caller already has: no call into a link racing its destruction past the gate). Run
 *        under TSan in CI.
 */
void test_work_item_push_against_destructor() {
    std::printf("a work-item push against a destructor on another task:\n");
    alignas(httpd_ws_link_t) static std::byte storage[sizeof(httpd_ws_link_t)];
    auto* const link = new (storage)
        httpd_ws_link_t(handle(), "/ws", tr::net::httpd_ws_config_t{.peer_named = true});
    claim(kFrom);
    claim(kTo);
    drain();
    fake_httpd::instance().clear_sent_frames();
    std::atomic<bool> started{false};
    std::atomic<bool> done{false};
    std::atomic<bool> done_during_write{true};
    std::thread destroyer;
    fake_httpd::instance().set_write_hook([&](int) {
        // Inside the in-place flush's first write: start the destructor elsewhere, give it
        // time to reach the gate, and see that it has not finished.
        destroyer = std::thread([&] {
            started.store(true);
            std::destroy_at(link);
            done.store(true);
        });
        while (!started.load()) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        done_during_write.store(done.load());
    });
    const std::size_t posts = fake_httpd::instance().server_thread_posts();
    fake_httpd::instance().post([link] { vertex_value(*link, 0xC1, {}); });
    drain();  // the work item runs here, on the server task
    destroyer.join();
    check(!done_during_write.load(), "the destructor waited while the in-place flush wrote");
    check(done.load(), "and returned once the flush left the gate");
    std::size_t written = 0;
    for (const auto& f : fake_httpd::instance().sent_frames())
        written += f.type == HTTPD_WS_TYPE_BINARY && f.payload.size() == 1 &&
                   f.payload[0] == std::byte{0xC1};
    check(written >= 1, "the frame the flush was writing reached the wire");
    check(fake_httpd::instance().server_thread_posts() == posts,
          "the work item's push posted nothing");
    fake_httpd::instance().set_write_hook({});
    fake_httpd::instance().close_all();
    fake_httpd::instance().clear_sent_frames();
    drain();
}

}  // namespace

int main() {
    test_in_frame_push_to_another_session();
    test_parity_with_another_task();
    test_lane_order();
    test_eight_parts();
    test_many_parts();
    test_socket_takes_nothing();
    test_nine_frames_and_partial_resume();
    test_flush_writes_until_refused();
    test_sweep_finishes_a_quiet_link();
    test_push_inside_a_flush();
    test_close_peer_in_call();
    test_close_peer_inside_a_flush();
    test_no_server_task_posts();
    test_work_item_push_against_destructor();
    std::printf("%s (%d failure%s)\n", g_failures == 0 ? "OK" : "FAILED", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
