/**
 * @file
 * @brief #2971 — request/reply on one httpd WS link: replies to one session keep request
 *        order, and a sequential exchange waits for no idle pass or application tick.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The REAL chip translation unit (`integrations/esp-idf/libtracer/httpd_ws_link.cpp`) against
 * the host fake of `esp_http_server`, behind a real `graph_t` and `fwd_router_t`. The fake
 * runs in its sustained-ingress mode where a case needs it, so the core idles only when the
 * test says so. Every pass is given on an event the test can see (a parked httpd task, or a
 * loop that ended with a reply still owed), never on elapsed time.
 *
 *   1. sequential requests on one session need no pass per operation, on an idling or a busy
 *      core; a non-blocking write the socket refuses (`set_nonblock_refusals`) waits one
 *      pass at most;
 *   2. an update fanned out to two sessions reaches both in the same flush, or the refused
 *      one at the next tick;
 *   3. requests in flight on one session are answered in request order, including when an
 *      idle pass opens a new drain while replies queued past the reply bound still wait;
 *   4. a reply's destination carries the request's own `src` token;
 *   5. three lanes in flight plus a poll keep request order under several idle cadences, and
 *      the test reports how many replies one drain makes;
 *   6. a frame whose non-blocking write was refused, on an otherwise quiet link, goes out at
 *      the application's next `sweep(now)`, with no `flush_held()` call (#2979);
 *   7. one session past its reply bound on a busy core still gets each reply before the
 *      handler returns: staged past the bound, it is written by the handler's exit flush, one
 *      write per operation, the whole frame, and no control-queue round trip (#2971);
 *   8. with a second session reading in the drain, a session past its bound queues its reply
 *      (no post: the handler's exit flush writes it) and the other session's read is answered
 *      while the first one's socket takes nothing;
 *   9. a slow lone reader past its bound: the socket takes part of a reply frame and then
 *      nothing; the session stays open and the frame is resumed where it stopped.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fake_httpd.hpp"
#include "fwd_frame_builder.hpp"
#include "libtracer/byteorder.hpp"
#include "libtracer/fwd_router.hpp"
#include "libtracer/graph.hpp"
#include "libtracer/mem_heap.hpp"
#include "libtracer/mem_poly_ptr.hpp"
#include "libtracer/tlv_emit.hpp"
#include "libtracer_esp/httpd_ws_link.hpp"
#include "test_values.hpp"

namespace {

using fake_httpd::send_result_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::httpd_ws_link_t;
using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::make_value;
using tr::wire::opt_t;
using tr::wire::type_t;

int g_failures = 0;
void check(bool ok, std::string_view what) {
    std::printf("  [%s] %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

/** @brief The fake server's handle, as the adopting constructor takes it. */
httpd_handle_t handle() { return static_cast<httpd_handle_t>(&fake_httpd::instance()); }

/** @brief Run the httpd task's own loop until its control queue is empty. */
void run_server() {
    while (fake_httpd::instance().run_pending() != 0) {
    }
}

/** @brief Frames @p fd has been sent: in the handler call, or by a queued send. */
std::size_t frames_to(int fd) {
    std::size_t n = 0;
    for (const fake_httpd::server_t::sent_frame_t& f : fake_httpd::instance().sent_frames())
        if (f.fd == fd) ++n;
    return n;
}

/** @brief Socket bytes @p fd has been written by the link's own frames (one write each). */
std::size_t wire_bytes(int fd) { return fake_httpd::instance().wire(fd).size(); }

/** @brief A `VALUE` TLV of @p n bytes. */
std::vector<std::byte> b_value(std::size_t n) {
    std::vector<std::byte> raw(n, std::byte{0x5A});
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief The test's pass: an idle pass of the core, or the application's tick. */
enum class pass_t { idle, app_tick };

/** @brief How the core spends the time between one reply and the next request. */
enum class core_t {
    idles, /**< @brief The core idles between operations (the client's round trip). */
    busy,  /**< @brief Never idles on its own: every pass is the test's. */
};

/** @brief Give the link one pass of @p kind; @p now is the application's clock. */
void give_pass(httpd_ws_link_t& link, pass_t kind, std::uint64_t& now) {
    if (kind == pass_t::idle) {
        (void)fake_httpd::run_idle_hooks();
    } else {
        link.flush_held();
        (void)link.sweep(now, 0);
        now += 10;
    }
}

/**
 * @brief Run one request on the httpd task (a thread, since a drain may park it) until its
 *        reply is out, giving the link a pass whenever it parks or its loop ends with no
 *        reply; return the passes it needed. Deterministic: a pass is given only on a parked
 *        task (`semaphore_waiters`) or a finished loop, never on elapsed time.
 */
/** @brief The passes one operation needed: while parked, and after the loop with no reply. */
struct op_passes_t {
    std::size_t parked = 0; /**< @brief Passes given to a parked httpd task. */
    std::size_t after = 0;  /**< @brief Passes given after the loop ended with no reply. */
    bool in_call = false;   /**< @brief The reply was out when the handler returned. */
};

op_passes_t one_op(httpd_ws_link_t& link, int fd, std::span<const std::byte> request,
                   const std::function<bool()>& replied, pass_t park_kind, pass_t kind,
                   std::uint64_t& now) {
    std::atomic<bool> done{false};
    bool in_call = false;
    std::thread httpd([&] {
        (void)fake_httpd::instance().deliver_frame(fd, request);
        in_call = replied();  // before the server loop runs anything queued
        run_server();
        done.store(true);
    });
    std::size_t passes = 0;
    while (!done.load()) {
        if (fake_httpd::semaphore_waiters() == 0) {
            std::this_thread::yield();
            continue;
        }
        // Parked. A tick that cannot end the park (passes past 64) falls back to idle so the
        // run finishes; the count still shows it.
        ++passes;
        give_pass(link, passes > 64 ? pass_t::idle : park_kind, now);
        for (int spin = 0; spin < 200000 && !done.load() && fake_httpd::semaphore_waiters() != 0;
             ++spin)
            std::this_thread::yield();
    }
    httpd.join();
    std::size_t after = 0;
    while (!replied() && after < 64) {
        ++after;
        give_pass(link, kind, now);
        run_server();
    }
    return {passes, after, in_call};
}

/** @brief A fresh link behind a router on `/v` holding @p value_bytes. */
struct rig_t {
    graph_t g;
    fwd_router_t router{g};
    tr::mem::poly_ptr_t<httpd_ws_link_t> link;
    explicit rig_t(std::size_t value_bytes) {
        fake_httpd::instance().close_all();
        run_server();
        fake_httpd::instance().clear_sent_frames();
        const auto v = g.register_vertex(*path_t::parse("/v"), role_t::STORED_VALUE);
        (void)g.write(v, make_value(b_value(value_bytes)));
        link = tr::mem::make_poly<httpd_ws_link_t>(tr::mem::net_source(), handle(), "/ws",
                                                   tr::net::httpd_ws_config_t{.peer_named = false});
        (void)router.attach_link("cli", *link);
        run_server();
    }
    ~rig_t() {
        fake_httpd::instance().set_sustained_ingress(false);
        fake_httpd::instance().close_all();
        run_server();
        (void)router.remove_child("cli");
        link.reset();
        run_server();
    }
    rig_t(const rig_t&) = delete;
    rig_t& operator=(const rig_t&) = delete;
};

const std::vector<std::byte>& read_request() {
    static const std::vector<std::byte> r = b_fwd(fwd_op_t::READ, b_path({"v"}), b_path({"cli"}));
    return r;
}

/** @brief Open @p fd and claim it with one request, on an idle core. */
void claim(int fd) {
    (void)fake_httpd::instance().open_session(fd);
    (void)fake_httpd::instance().deliver_frame(fd, read_request());
    run_server();
    (void)fake_httpd::run_idle_hooks();
}

/** @brief A replied-test for @p fd: a frame or wire bytes beyond what it has now. */
std::function<bool()> reply_to(int fd) {
    const std::size_t frames = frames_to(fd);
    const std::size_t bytes = wire_bytes(fd);
    return [fd, frames, bytes] { return frames_to(fd) != frames || wire_bytes(fd) != bytes; };
}

/** @brief What a variant measured. */
struct result_t {
    std::size_t passes = 0;   /**< @brief Passes the link needed, over every operation. */
    std::size_t worst = 0;    /**< @brief The most passes one operation needed. */
    std::uint32_t waits = 0;  /**< @brief `rx_drain_waits` over the run. */
    std::uint32_t queued = 0; /**< @brief Frames the flush wrote (not written in the call). */
    std::size_t answered = 0; /**< @brief Operations whose reply arrived. */
    std::size_t held = 0;     /**< @brief Operations whose reply was still owed after the loop. */
    std::size_t ticks = 0;    /**< @brief Passes given after the loop (see op_passes_t::after). */
};

/**
 * @brief @p ops sequential operations on one session: each request is sent only once the
 *        previous reply has arrived. @p stalled_first leaves the session's last write timed
 *        out before the run, as a flood can.
 */
result_t run_sequential(std::size_t ops, std::size_t value_bytes, core_t core, pass_t kind,
                        bool stalled_first = false, bool refuse = false,
                        pass_t park_kind = pass_t::idle) {
    rig_t rig(value_bytes);
    constexpr int kFd = 970;
    claim(kFd);
    if (stalled_first) {
        fake_httpd::instance().set_send_script(kFd, {send_result_t::TIMEOUT, send_result_t::FULL});
        (void)fake_httpd::instance().deliver_frame(kFd, read_request());
        run_server();
        (void)fake_httpd::run_idle_hooks();
    }
    fake_httpd::instance().set_sustained_ingress(core == core_t::busy);
    const std::uint32_t waits_before = rig.link->stats().rx_drain_waits;
    const std::size_t writes_before = fake_httpd::instance().writes(kFd);
    result_t r;
    std::uint64_t now = 1000;
    for (std::size_t op = 0; op < ops; ++op) {
        const auto replied = reply_to(kFd);
        // The socket has no room for a non-blocking write at this moment; a blocking one waits.
        if (refuse) fake_httpd::instance().set_nonblock_refusals(kFd, 1);
        const op_passes_t p = one_op(*rig.link, kFd, read_request(), replied, park_kind, kind, now);
        const std::size_t passes = p.parked + p.after;
        if (replied()) ++r.answered;
        if (p.after != 0) ++r.held;
        r.ticks += p.after;
        r.passes += passes;
        if (passes > r.worst) r.worst = passes;
        if (core == core_t::idles) (void)fake_httpd::run_idle_hooks();
    }
    if (refuse) fake_httpd::instance().set_nonblock_refusals(kFd, 0);
    r.waits = rig.link->stats().rx_drain_waits - waits_before;
    r.queued = static_cast<std::uint32_t>(fake_httpd::instance().writes(kFd) - writes_before);
    return r;
}

void report(const char* name, std::size_t ops, const result_t& r) {
    std::printf(
        "  RESULT %s: ops=%zu answered=%zu passes=%zu worst=%zu held=%zu ticks=%zu "
        "rx_drain_waits=%u writes=%u\n",
        name, ops, r.answered, r.passes, r.worst, r.held, r.ticks, r.waits, r.queued);
}

void sequential_ops_take_no_extra_pass() {
    std::printf("#2971 httpd WS: sequential request/reply on one link needs no extra pass:\n");
    constexpr std::size_t kOps = 160;
    struct variant_t {
        const char* name;
        std::size_t bytes;
        core_t core;
        pass_t pass;
        bool stalled;
        bool refuse;
    };
    const variant_t variants[] = {
        {"idling core, 64 B", 64, core_t::idles, pass_t::idle, false, false},
        {"idling core, 2 KiB", 2048, core_t::idles, pass_t::idle, false, false},
        {"idling core, 64 B, stalled first", 64, core_t::idles, pass_t::idle, true, false},
        {"busy core, idle passes, 64 B", 64, core_t::busy, pass_t::idle, false, false},
        {"busy core, idle passes, 2 KiB", 2048, core_t::busy, pass_t::idle, false, false},
        {"busy core, app ticks, 64 B", 64, core_t::busy, pass_t::app_tick, false, false},
        // A non-blocking write refused once per operation (a blocking one waits and succeeds).
        // A parked task gets an idle pass; a reply still owed after the loop gets app ticks.
        {"refused once, idling core, 64 B", 64, core_t::idles, pass_t::app_tick, false, true},
        {"refused once, busy core, 64 B", 64, core_t::busy, pass_t::app_tick, false, true},
        {"refused once, busy core, 2 KiB", 2048, core_t::busy, pass_t::app_tick, false, true},
    };
    for (const variant_t& vr : variants) {
        const result_t r = run_sequential(kOps, vr.bytes, vr.core, vr.pass, vr.stalled, vr.refuse,
                                          vr.refuse ? pass_t::idle : vr.pass);
        report(vr.name, kOps, r);
        check(r.answered == kOps, "every operation was answered");
        if (vr.refuse) {
            // A refused non-blocking write waits for the link's next event, here the app's
            // tick (ADR-0085 §7): one pass at most, never more.
            check(r.worst <= 1, "a refused reply waits one pass at most");
            continue;
        }
        // A busy core spends a drain budget per kRxDrainFrames frames and may wait once per
        // budget; an idling core waits for nothing.
        const std::size_t allowed =
            vr.core == core_t::idles ? 0 : kOps / tr::net::kRxDrainFrames + 1;
        check(r.passes <= allowed, "passes needed: none per operation");
    }
}

/**
 * @brief One update fanned out to two sessions of the link reaches both in the same flush:
 *        neither waits for an idle pass or an application tick. A session whose non-blocking
 *        write is refused gets it at the app's next tick, one pass and no more.
 */
void fanout_reaches_both_sessions_at_once() {
    std::printf("#2971 httpd WS: an update fanned out to two sessions reaches both at once:\n");
    const std::vector<std::byte> update = b_value(64);
    for (int shape = 0; shape < 4; ++shape) {
        const bool busy = (shape & 1) != 0;
        const bool refuse = (shape & 2) != 0;
        rig_t rig(64);
        constexpr int kA = 971;
        constexpr int kB = 972;
        claim(kA);
        claim(kB);
        fake_httpd::instance().set_sustained_ingress(busy);
        std::size_t late = 0;
        std::size_t passes = 0;
        std::size_t worst = 0;
        std::uint64_t now = 1000;
        constexpr std::size_t kRounds = 64;
        for (std::size_t i = 0; i < kRounds; ++i) {
            // A's request is in flight on the httpd task when the update is published.
            const auto a_reply = reply_to(kA);
            const op_passes_t p =
                one_op(*rig.link, kA, read_request(), a_reply, pass_t::idle, pass_t::app_tick, now);
            passes += p.parked + p.after;
            const auto to_a = reply_to(kA);
            const auto to_b = reply_to(kB);
            if (refuse) fake_httpd::instance().set_nonblock_refusals(kB, 1);
            rig.link->send(std::span<const std::byte>(update));
            run_server();
            if (!to_a() || !to_b()) ++late;
            std::size_t extra = 0;
            while ((!to_a() || !to_b()) && extra < 64) {
                ++extra;
                give_pass(*rig.link, pass_t::app_tick, now);
                run_server();
            }
            passes += extra;
            worst = std::max(worst, extra);
            if (!busy) (void)fake_httpd::run_idle_hooks();
        }
        std::printf("  RESULT %s core%s: rounds=%zu late=%zu passes=%zu rx_drain_waits=%u\n",
                    busy ? "busy" : "idling", refuse ? ", B refused once" : "", kRounds, late,
                    passes, rig.link->stats().rx_drain_waits);
        if (refuse)
            check(worst <= 1, "the refused session had the update at the next tick");
        else
            check(late == 0, "both sessions had the update when the flush finished");
    }
}

/** @brief Which of @p n markers (8 bytes of 0xA0 + i) @p payload carries, or -1. */
int marker_of(const std::vector<std::byte>& payload, int n) {
    for (int i = 0; i < n; ++i) {
        const auto m = static_cast<std::byte>(0xA0 + i);
        int run = 0;
        for (const std::byte b : payload) {
            run = b == m ? run + 1 : 0;
            if (run == 8) return i;
        }
    }
    return -1;
}

/**
 * @brief A session's replies go out in the order its requests were read, whichever path
 *        (in the call, or through its own queue past the reply bound) each one takes.
 *
 * Twelve READs of distinct vertices arrive back to back on one session of a busy core; the
 * first replies go out in the call, the rest pass the per-drain reply bound. In the second
 * shape the core idles once after the tenth request, before the httpd task has run its
 * loop, so the eleventh request opens a new drain while earlier replies still wait.
 */
void pipelined_replies_keep_order() {
    std::printf("#2971 httpd WS: a session's replies keep its request order:\n");
    constexpr int kN = 12;
    for (int idle_mid = 0; idle_mid < 2; ++idle_mid) {
        rig_t rig(64);
        std::vector<std::vector<std::byte>> reads;
        for (int i = 0; i < kN; ++i) {
            const std::string name = "p" + std::to_string(i);
            const auto v = rig.g.register_vertex(*path_t::parse("/" + name), role_t::STORED_VALUE);
            std::vector<std::byte> raw(8, static_cast<std::byte>(0xA0 + i));
            std::vector<std::byte> val;
            tr::wire::emit_tlv(val, type_t::VALUE, opt_t{}, raw);
            (void)rig.g.write(v, make_value(val));
            reads.push_back(b_fwd(fwd_op_t::READ, b_path({name}), b_path({"cli"})));
        }
        constexpr int kFd = 973;
        claim(kFd);
        fake_httpd::instance().set_sustained_ingress(true);
        fake_httpd::instance().clear_sent_frames();
        // The httpd task reads them on a thread: a drain that parks gets an idle pass.
        std::atomic<bool> done{false};
        std::thread httpd([&] {
            for (int i = 0; i < kN; ++i) {
                (void)fake_httpd::instance().deliver_frame(kFd, reads[static_cast<std::size_t>(i)]);
                if (idle_mid != 0 && i == 9) (void)fake_httpd::run_idle_hooks();
            }
            done.store(true);
        });
        std::size_t parks = 0;
        while (!done.load()) {
            if (fake_httpd::semaphore_waiters() == 0) {
                std::this_thread::yield();
                continue;
            }
            ++parks;
            (void)fake_httpd::run_idle_hooks();
            while (!done.load() && fake_httpd::semaphore_waiters() != 0) std::this_thread::yield();
        }
        httpd.join();
        run_server();
        std::string order;
        bool sorted = true;
        int last = -1;
        int seen = 0;
        for (const auto& f : fake_httpd::instance().sent_frames()) {
            if (f.fd != kFd) continue;
            const int m = marker_of(f.payload, kN);
            order += std::to_string(m) + " ";
            sorted = sorted && m > last;
            last = m;
            ++seen;
        }
        std::printf("  RESULT %s: replies=%d parks=%zu order=%s\n",
                    idle_mid != 0 ? "idle after request 10" : "no idle", seen, parks,
                    order.c_str());
        check(seen == kN, "every request answered once");
        check(sorted, "replies in request order");
    }
}

/** @brief Register `/p0`..`/p<n-1>` on @p g, each holding marker @p i (see marker_of). */
std::vector<std::vector<std::byte>> marked_reads(graph_t& g, int n) {
    std::vector<std::vector<std::byte>> reads;
    for (int i = 0; i < n; ++i) {
        const std::string name = "p" + std::to_string(i);
        const auto v = g.register_vertex(*path_t::parse("/" + name), role_t::STORED_VALUE);
        std::vector<std::byte> raw(8, static_cast<std::byte>(0xA0 + i));
        std::vector<std::byte> val;
        tr::wire::emit_tlv(val, type_t::VALUE, opt_t{}, raw);
        (void)g.write(v, make_value(val));
        reads.push_back(b_fwd(fwd_op_t::READ, b_path({name}), b_path({"cli"})));
    }
    return reads;
}

/**
 * @brief Deliver @p frames to @p fd on a thread playing the httpd task, giving an idle pass
 *        to a parked drain and one after each index in @p idle_after; return the parks.
 */
std::size_t deliver_burst(int fd, const std::vector<const std::vector<std::byte>*>& frames,
                          const std::vector<bool>& idle_after) {
    std::atomic<bool> done{false};
    std::thread httpd([&] {
        for (std::size_t i = 0; i < frames.size(); ++i) {
            (void)fake_httpd::instance().deliver_frame(fd, *frames[i]);
            if (idle_after[i]) (void)fake_httpd::run_idle_hooks();
        }
        done.store(true);
    });
    std::size_t parks = 0;
    while (!done.load()) {
        if (fake_httpd::semaphore_waiters() == 0) {
            std::this_thread::yield();
            continue;
        }
        ++parks;
        (void)fake_httpd::run_idle_hooks();
        while (!done.load() && fake_httpd::semaphore_waiters() != 0) std::this_thread::yield();
    }
    httpd.join();
    return parks;
}

/** @brief The markers of the frames @p fd was sent since the last clear, in send order. */
std::vector<int> reply_markers(int fd, int n) {
    std::vector<int> out;
    for (const auto& f : fake_httpd::instance().sent_frames())
        if (f.fd == fd) out.push_back(marker_of(f.payload, n));
    return out;
}

/**
 * @brief A REPLY's destination carries the request's own `src` token, so a client that
 *        correlates by that token attributes every reply correctly in any order.
 */
void reply_carries_the_request_token() {
    std::printf("#2971 httpd WS: a reply's destination carries the request's src token:\n");
    rig_t rig(64);
    constexpr int kFd = 974;
    claim(kFd);
    fake_httpd::instance().clear_sent_frames();
    const std::vector<std::byte> read =
        b_fwd(fwd_op_t::READ, b_path({"v"}), b_path({"cli", "q7zz"}));
    (void)fake_httpd::instance().deliver_frame(kFd, read);
    run_server();
    bool found = false;
    std::size_t replies = 0;
    for (const auto& f : fake_httpd::instance().sent_frames()) {
        if (f.fd != kFd) continue;
        ++replies;
        const std::string_view tok = "q7zz";
        const auto* b = reinterpret_cast<const char*>(f.payload.data());
        found = found || std::string_view(b, f.payload.size()).find(tok) != std::string_view::npos;
    }
    std::printf("  RESULT replies=%zu token_in_reply=%d\n", replies, found ? 1 : 0);
    check(replies == 1 && found, "the reply carries the request's src token q7zz");
}

/**
 * @brief Three requests in flight on one session (each lane sends its next request when its
 *        reply arrives) plus a poll READ every other round, under several idle cadences: how
 *        many replies one drain makes, and whether any reply leaves out of request order.
 *
 * The idle pass lands BEFORE the httpd task runs its loop, either after the round's last
 * frame or after its first: the placements that let a new drain open while a queued reply
 * still waits.
 */
void in_flight_lanes_keep_order() {
    std::printf("#2971 httpd WS: three lanes in flight plus a poll keep request order:\n");
    constexpr int kLanes = 3;
    constexpr int kPoll = 3;  // marker 3: the polled vertex
    constexpr int kRounds = 64;
    constexpr std::array<int, 5> kCadence = {1, 2, 3, 4, 0};
    for (std::size_t shape = 0; shape < 2 * kCadence.size(); ++shape) {
        const int idle_every = kCadence[shape % kCadence.size()];
        const bool first = shape >= kCadence.size();
        rig_t rig(64);
        const auto reads = marked_reads(rig.g, kLanes + 1);
        constexpr int kFd = 975;
        claim(kFd);
        fake_httpd::instance().set_sustained_ingress(true);
        fake_httpd::instance().clear_sent_frames();
        std::vector<int> asked;
        std::size_t per_drain = 0;
        std::size_t most = 0;
        std::size_t parks = 0;
        for (int round = 0; round < kRounds; ++round) {
            std::vector<const std::vector<std::byte>*> frames;
            for (int l = 0; l < kLanes; ++l) frames.push_back(&reads[static_cast<std::size_t>(l)]);
            if (round % 2 == 0) frames.push_back(&reads[kPoll]);
            const bool idle = idle_every != 0 && (round + 1) % idle_every == 0;
            std::vector<bool> idle_after(frames.size(), false);
            (first ? idle_after.front() : idle_after.back()) = idle;
            for (const auto* f : frames) asked.push_back(static_cast<int>(f - reads.data()));
            parks += deliver_burst(kFd, frames, idle_after);
            per_drain += frames.size();
            most = std::max(most, per_drain);
            if (idle) per_drain = 0;
            run_server();
        }
        const std::vector<int> got = reply_markers(kFd, kLanes + 1);
        std::printf(
            "  RESULT idle every %d rounds after the %s frame: requests=%zu replies=%zu "
            "most_per_drain=%zu parks=%zu in_order=%d\n",
            idle_every, first ? "first" : "last", asked.size(), got.size(), most, parks,
            got == asked ? 1 : 0);
        check(got == asked, "every reply once, in request order");
    }
}

/**
 * @brief #2979: on a quiet link, the application's `sweep(now)` alone delivers a frame whose
 *        non-blocking write was refused. Nothing else happens on the link: no post, no inbound
 *        frame, no parked drain and no `flush_held()`.
 */
void sweep_delivers_a_refused_frame() {
    std::printf("#2979 httpd WS: sweep(now) delivers a refused frame on a quiet link:\n");
    rig_t rig(64);
    constexpr int kFd = 977;
    claim(kFd);
    const std::vector<std::byte> update = b_value(64);
    const auto delivered = reply_to(kFd);
    fake_httpd::instance().set_nonblock_refusals(kFd, 1);
    rig.link->send(std::span<const std::byte>(update));
    run_server();
    check(!delivered(), "the refused frame is held after the flush");
    run_server();
    (void)fake_httpd::run_idle_hooks();
    run_server();
    check(!delivered(), "a quiet link does not offer it the socket again by itself");
    (void)rig.link->sweep(1000, 0);
    run_server();
    check(delivered(), "the next sweep(now) delivered it, with no flush_held() call");
    check(rig.link->stats().peers_frozen == 0, "and condemned nobody");
}

/**
 * @brief #2971: a reply staged past the session's reply bound leaves in the same handler call.
 *        On a busy core (the drain spans every operation, and a parked drain is released by
 *        the application's tick, which keeps the reply tallies), each sequential READ's reply
 *        is on the wire when the handler returns, written by the handler's exit flush past the
 *        bound: one socket write of the whole frame, and no control-queue round trip.
 */
void lone_reader_replies_in_call() {
    std::printf("#2971 httpd WS: every reply leaves before the handler returns:\n");
    constexpr std::size_t kOps = 100;
    rig_t rig(64);
    constexpr int kFd = 978;
    claim(kFd);
    fake_httpd::instance().set_sustained_ingress(true);
    std::uint64_t now = 1000;
    std::size_t frame = 0;
    std::size_t one_write = 0;
    std::size_t whole = 0;
    std::size_t posts = 0;
    std::size_t waited = 0;
    std::size_t in_call = 0;
    std::size_t deferred = 0;
    for (std::size_t op = 0; op < kOps; ++op) {
        const std::size_t writes = fake_httpd::instance().writes(kFd);
        const std::size_t bytes = wire_bytes(kFd);
        const std::size_t posted = fake_httpd::instance().work_posted();
        const std::size_t waits = fake_httpd::instance().waited_writes(kFd);
        const auto replied = reply_to(kFd);
        const op_passes_t p = one_op(*rig.link, kFd, read_request(), replied, pass_t::app_tick,
                                     pass_t::app_tick, now);
        in_call += p.in_call;
        deferred += p.after != 0;
        const std::size_t moved = wire_bytes(kFd) - bytes;
        if (op == 0) frame = moved;
        one_write += fake_httpd::instance().writes(kFd) - writes == 1;
        whole += moved == frame;
        posts += fake_httpd::instance().work_posted() - posted;
        waited += fake_httpd::instance().waited_writes(kFd) - waits;
    }
    std::printf(
        "  RESULT lone reader: ops=%zu in_call=%zu deferred=%zu frame=%zu one_write=%zu "
        "whole=%zu posts=%zu waited=%zu\n",
        kOps, in_call, deferred, frame, one_write, whole, posts, waited);
    check(in_call == kOps, "every reply left in the call, before the handler returned");
    check(deferred == 0, "no reply was deferred to a later pass");
    check(frame != 0, "the first reply went out in the call");
    check(one_write == kOps, "one socket write per operation, past the reply bound too");
    check(whole == kOps, "each write is the whole reply frame: no partial write");
    check(posts == 0, "no control-queue round trip for any reply");
    check(waited == 0, "no write waited: the socket had room");
}

/**
 * @brief #2971 keeps #2942: with two sessions reading in one drain, a session past its reply
 *        bound queues its reply rather than wait, and the other session's read is answered in
 *        the call meanwhile. The queued reply posts nothing: the handler's exit flush writes it.
 */
void second_reader_keeps_the_queue() {
    std::printf("#2971 httpd WS: with a second reader, a session past its bound queues:\n");
    for (const bool starved : {false, true}) {
        rig_t rig(64);
        constexpr int kA = 979;
        constexpr int kB = 980;
        claim(kA);
        claim(kB);
        fake_httpd::instance().set_sustained_ingress(true);
        // B reads first, so the drain has two readers before A passes its bound.
        const auto b_first = reply_to(kB);
        (void)fake_httpd::instance().deliver_frame(kB, read_request());
        run_server();
        check(b_first(),
              starved ? "B's first READ is answered (starved A)" : "B's first READ is answered");
        constexpr std::size_t kOver = 12;  // past A's bound of 8 one-segment replies
        const std::size_t posted = fake_httpd::instance().work_posted();
        if (starved) fake_httpd::instance().set_nonblock_refusals(kA, 1000);
        const std::size_t a_frames = frames_to(kA);
        for (std::size_t i = 0; i < kOver; ++i) {
            (void)fake_httpd::instance().deliver_frame(kA, read_request());
            run_server();
        }
        const std::size_t a_got = frames_to(kA) - a_frames;
        const auto b_next = reply_to(kB);
        const std::size_t waited = fake_httpd::instance().waited_writes(kA);
        (void)fake_httpd::instance().deliver_frame(kB, read_request());
        run_server();
        check(b_next(), "B's READ is answered while A is past its bound");
        check(fake_httpd::instance().waited_writes(kA) == waited,
              "and no write to A waited for it");
        check(fake_httpd::instance().work_posted() == posted,
              "A's queued replies posted nothing to the control queue");
        if (starved) {
            check(a_got < kOver, "A's socket took nothing: its replies past the bound wait");
            fake_httpd::instance().set_nonblock_refusals(kA, 0);
            const auto a_rest = reply_to(kA);
            (void)fake_httpd::instance().deliver_frame(kB, read_request());
            run_server();
            check(a_rest(), "once A's socket has room, the next frame's flush writes them");
        } else {
            check(a_got == kOver,
                  "every reply of A's reached it, in the call or at the exit flush");
        }
    }
}

/**
 * @brief #2971: a lone reader past its reply bound meets a slow peer. Its staged reply is
 *        written by the handler's exit flush without waiting: the socket takes part of the
 *        frame and then nothing, so the rest is held, the session stays open, and the frame is
 *        resumed where it stopped once the socket takes writes again. No write waits a send
 *        bound. (A held frame that moved, or frames waiting behind it, re-post the flush as
 *        any held frame does; that is the slow path, not the per-operation one.)
 */
void lone_reader_slow_peer_resumes() {
    std::printf("#2971 httpd WS: a slow lone reader's reply past its bound is resumed:\n");
    rig_t rig(64);
    constexpr int kFd = 981;
    claim(kFd);
    fake_httpd::instance().set_sustained_ingress(true);
    const std::size_t start = wire_bytes(kFd);
    constexpr std::size_t kUnder = 10;  // past the bound of 8, every write taken
    for (std::size_t i = 0; i < kUnder; ++i) {
        (void)fake_httpd::instance().deliver_frame(kFd, read_request());
        run_server();
    }
    const std::size_t frame = (wire_bytes(kFd) - start) / kUnder;
    const std::size_t frames = frames_to(kFd);
    const std::size_t waited = fake_httpd::instance().waited_writes(kFd);
    // Part of the next frame is taken, then nothing.
    fake_httpd::instance().set_send_script(kFd, {send_result_t::SHORT, send_result_t::TIMEOUT});
    constexpr std::size_t kSlow = 3;
    for (std::size_t i = 0; i < kSlow; ++i) {
        (void)fake_httpd::instance().deliver_frame(kFd, read_request());
        run_server();
    }
    check(frames_to(kFd) == frames, "no reply completed while the peer took nothing");
    check(wire_bytes(kFd) - start > kUnder * frame, "part of the first slow reply was taken");
    check(fake_httpd::instance().has_session(kFd), "the slow session stays open");
    // The socket takes writes again: the next frame's flush resumes the held one.
    fake_httpd::instance().set_send_script(kFd, {send_result_t::FULL});
    (void)fake_httpd::instance().deliver_frame(kFd, read_request());
    run_server();
    constexpr std::size_t kAll = kUnder + kSlow + 1;
    check(frames_to(kFd) == frames + kSlow + 1, "every reply arrived once the peer read again");
    check(wire_bytes(kFd) - start == kAll * frame,
          "the partly taken frame was resumed, not rewritten: the stream is whole");
    check(fake_httpd::instance().waited_writes(kFd) == waited, "no write waited a send bound");
    check(fake_httpd::instance().has_session(kFd), "and the session is still open");
    check(rig.link->stats().peers_frozen == 0, "nobody was condemned");
}

/**
 * @brief Bench mode: @p ops sequential READs of a @p payload-byte value on one session of an
 *        idling core, every reply written in the call; prints the time per operation.
 *
 * The clock is the test's own (steady_clock); the library reads none. The fake's frame record
 * is cleared every 256 operations so it does not grow with the run.
 */
int bench(std::size_t ops, std::size_t payload, int run) {
    rig_t rig(payload);
    constexpr int kFd = 976;
    claim(kFd);
    const std::vector<std::byte>& read = read_request();
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < ops; ++i) {
        (void)fake_httpd::instance().deliver_frame(kFd, read);
        run_server();
        if ((i & 255U) == 255U) fake_httpd::instance().clear_sent_frames();
    }
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    std::printf("RESULT httpd-ws-seq ops=%zu payload=%zu run=%d ns_per_op=%lld waits=%u\n", ops,
                payload, run, static_cast<long long>(ns / static_cast<long long>(ops)),
                rig.link->stats().rx_drain_waits);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string_view(argv[1]) == "bench") {
        const std::size_t ops = argc < 4 ? 0 : std::strtoull(argv[2], nullptr, 10);
        if (ops == 0) {
            std::printf("usage: %s bench <ops >= 1> <payload> [run]\n", argv[0]);
            return 2;
        }
        return bench(ops, std::strtoull(argv[3], nullptr, 10), argc > 4 ? std::atoi(argv[4]) : 0);
    }
    sequential_ops_take_no_extra_pass();
    fanout_reaches_both_sessions_at_once();
    pipelined_replies_keep_order();
    reply_carries_the_request_token();
    in_flight_lanes_keep_order();
    sweep_delivers_a_refused_frame();
    lone_reader_replies_in_call();
    second_reader_keeps_the_queue();
    lone_reader_slow_peer_resumes();
    if (g_failures == 0) {
        std::printf("httpd_ws_sequential_ops: OK\n");
        return 0;
    }
    std::printf("httpd_ws_sequential_ops: %d FAILURES\n", g_failures);
    return 1;
}
