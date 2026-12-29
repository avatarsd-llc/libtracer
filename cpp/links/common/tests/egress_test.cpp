/**
 * @file
 * @brief #2144 — the shared-frame egress module (ADR-0087 §2): one refcounted frame per send,
 *        one ring of frame references per (peer, vertex) at the vertex's depth, a writer
 *        elected by try-lock, a stall counted on events and never judged (#2899).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Driven through scripted write callbacks (a socket that takes so many bytes now, or blocks
 * until released) and through the socket-free fake link of #2139 as the peers' wire, so every
 * case is deterministic and none needs a socket:
 *
 *  1. SAMPLE (depth 1) is latest-wins: a newer frame overwrites the waiting one.
 *  2. STREAM (depth N) keeps order up to the declared depth; a full ring takes the vertex's
 *     pressure arm — best-effort sheds the oldest, reliable refuses the newest.
 *  3. One ring per vertex: a vertex that floods its ring sheds none of another vertex's
 *     frames, and the lanes leave round-robin, FIFO inside each. A frame from no vertex rides
 *     the control lane (depth `kEgressControlDepth`, best-effort).
 *  4. A frame the socket took only part of resumes from its offset; a failed write that cut
 *     a frame mid-way condemns the peer.
 *  5. Offers past a full STREAM lane that move nothing are stalls, counted and never a
 *     verdict (#2899): however many come, the peer stays open. An offer the lane still had
 *     room for is none, a turn that moves a byte is none, and no offer means no stall. A
 *     SAMPLE lane never stalls: a fast publisher to a briefly stalled peer costs one slot, and
 *     the peer gets the latest value when it drains.
 *  6. Close waits the writer out and releases every frame and lane; a refused lane sheds the
 *     frame, counted, and leaves the peer open. A close that races senders strands nothing.
 *  7. A peer whose writer is stuck inside a write does not delay a send to another peer of the
 *     same link, and a second sender to the stuck peer returns at once.
 *  8. Many senders, each its own vertex, and a flusher on one peer: every frame arrives whole,
 *     each sender's in its own order, and nothing leaks (the TSan leg of the slot handoff).
 */

#include "libtracer/common/egress.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "fake_link.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "test_support.hpp"

namespace {

using namespace std::chrono_literals;
using tr::graph::delivery_lane_t;
using tr::net::egress_frame_t;
using tr::net::egress_peer_t;
using tr::net::egress_result_t;
using tr::net::egress_step_t;
using tr::net::egress_t;
using tr::testing::check;
using bytes_t = std::vector<std::byte>;

/** @brief A heap-backed source that counts live blocks and can be told to refuse. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : block_source_t("egress_test") {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (refuse.load(std::memory_order_relaxed)) return nullptr;
        void* const p = tr::mem::heap_source().try_alloc(bytes, align);
        if (p != nullptr) live.fetch_add(1, std::memory_order_relaxed);
        return p;
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        live.fetch_sub(1, std::memory_order_relaxed);
        tr::mem::heap_source().release(p, bytes, align);
    }
    std::atomic<int> live{0};        /**< @brief Blocks out. */
    std::atomic<bool> refuse{false}; /**< @brief Refuse every allocation. */
};

/** @brief Two vertices' identities: a lane key is compared, never dereferenced. */
int vertex_a = 0;
int vertex_b = 0;

/** @brief The lane of @p key at @p depth and arm. */
[[nodiscard]] delivery_lane_t lane_of(const void* key, std::uint16_t depth, bool reliable = false) {
    return delivery_lane_t{.key = key, .depth = depth, .reliable = reliable};
}

/** @brief A frame of @p n bytes, every byte @p mark. */
[[nodiscard]] egress_frame_t* frame(counting_source_t& src, std::uint8_t mark, std::size_t n = 8) {
    const bytes_t b(n, std::byte{mark});
    const std::span<const std::byte> one[1] = {b};
    return egress_frame_t::make(src, one);
}

/**
 * @brief A scripted peer socket: takes at most `room` bytes now (moving the rest to the next
 *        turn), records what it took, and fails when told to. Only the writer-role holder
 *        calls it, so its state is unsynchronized on purpose: TSan reports a second writer.
 */
struct fake_sock_t {
    std::size_t room = SIZE_MAX; /**< @brief Bytes it still takes. */
    bool fail = false;           /**< @brief Every write fails (a refused call). */
    bool dead = false;           /**< @brief Every write finds the socket dead. */
    bytes_t got;                 /**< @brief Everything it took, in order. */
    int condemned = 0;           /**< @brief Times the egress condemned it. */

    egress_step_t write(std::span<const std::byte> bytes) {
        if (dead) return {0, false, true, true};
        if (fail) return {0, false, true};
        const std::size_t n = bytes.size() < room ? bytes.size() : room;
        got.insert(got.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(n));
        room -= n;
        return {n, n < bytes.size(), false};
    }
    egress_step_t write(const egress_frame_t& f, std::size_t off) {
        std::array<std::span<const std::byte>, 4> spans;
        const std::size_t k = f.spans_from(off, spans.data());
        egress_step_t total;
        for (std::size_t i = 0; i < k; ++i) {
            const egress_step_t s = write(spans[i]);
            total.moved += s.moved;
            if (s.held || s.failed) {
                total.held = s.held;
                total.failed = s.failed;
                total.gone = s.gone;
                return total;
            }
        }
        return total;
    }
};

/** @brief One send of a @p mark frame to @p p over @p sock in @p lane. */
egress_result_t send(egress_t& eg, egress_peer_t& p, fake_sock_t& sock, counting_source_t& src,
                     std::uint8_t mark, const delivery_lane_t& lane) {
    const bytes_t own(8, std::byte{mark});
    tr::net::egress_once_t once([&] { return frame(src, mark); });
    return eg.send(
        p, lane, once, [&](auto) { return sock.write(own); },
        [&](const egress_frame_t& f, std::size_t off) { return sock.write(f, off); },
        [&] { ++sock.condemned; });
}

egress_result_t flush(egress_t& eg, egress_peer_t& p, fake_sock_t& sock) {
    return eg.flush(
        p, [&](const egress_frame_t& f, std::size_t off) { return sock.write(f, off); },
        [&] { ++sock.condemned; });
}

/**
 * @brief #3563 — a queued frame keeps a right-sized copy, never the receive block: a relayed
 *        64 B value whose bytes sit in a 1 473 B UDP receive block (`max_frame` + 1), held in the
 *        relay's stack storage, is queued on a stalled subscriber's egress frame. The frame's
 *        `value_ref_t::keep` takes the class test, so it holds one inline copy of the 68 B TLV
 *        and the receive block is free when the storage dies.
 */
void test_queued_relay_value_is_right_sized() {
    std::printf("a queued relay value: one right-sized copy, not the receive block\n");
    counting_source_t src;
    tr::view::segment_ptr_t block = tr::view::heap_alloc(1473);
    std::memset(block->bytes.data(), 0x5A, 68);
    egress_frame_t* f = nullptr;
    {
        const tr::view::view_t window{tr::view::segment_ptr_t::retain(block.get()), 0, 68};
        const tr::graph::value_storage_t<1> relay{window, &src};
        f = egress_frame_t::make(
            src, 4,
            [](std::span<std::byte> head) {
                std::memset(head.data(), 0, head.size());
                return head.size();
            },
            &relay.get());
    }
    check(f != nullptr && f->value() != nullptr && f->value()->is_inline() &&
              f->value()->total_length() == 68 &&
              f->value()->block_bytes() == tr::graph::value_t::inline_bytes_for(68),
          "the queued frame holds one inline copy of the value");
    check(block.use_count() == 1, "the receive block is not held by the queued frame");
    if (f != nullptr) egress_frame_t::release(f);
    check(src.live.load() == 0, "releasing the frame returns every block");
}

/**
 * @brief #3563 — one keep rule: a relayed rope keeps right-sized copies unless the delivering
 *        vertex is `SHARE`, in the relay's stack storage (2 links) and past the stack bound
 *        (9 links, the block `make_delivered` mints) alike. Each link is a window of its own
 *        1 473 B receive block, written through a `retention_t::NONE` vertex to a callback that
 *        keeps the value and queues it on an egress frame. On the default hint both keeps take
 *        the class test: one inline copy each, and every receive block is free when the write
 *        returns. On a `SHARE` vertex both keep the links themselves.
 */
void test_relayed_rope_keep_follows_the_vertex_hint() {
    std::printf("a relayed rope: right-sized copies unless the vertex declares SHARE\n");
    constexpr std::size_t kTotal = 72;
    // A VALUE TLV of exactly kTotal bytes: the header widens with the length.
    bytes_t tlv;
    for (std::size_t payload = kTotal; tlv.size() != kTotal; --payload) {
        tlv.clear();
        tr::wire::emit_tlv(tlv, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                           bytes_t(payload, std::byte{0x3C}));
    }
    for (const std::size_t links : {std::size_t{2}, std::size_t{9}})
        for (const bool share : {false, true}) {
            const std::size_t piece = kTotal / links;
            counting_source_t src;
            std::vector<tr::view::segment_ptr_t> blocks;
            {
                tr::graph::graph_t g(src);
                tr::graph::vertex_policy_t policy;
                policy.retention = tr::graph::retention_t::NONE;
                if (share) policy.share_hint = tr::graph::share_hint_t::SHARE;
                const tr::graph::vertex_handle_t relay =
                    g.register_vertex(tr::graph::path_t("/k/relay"),
                                      tr::graph::role_t::STORED_VALUE, {}, std::move(policy));
                tr::graph::value_ref_t kept;
                egress_frame_t* queued = nullptr;
                auto keeper = [&](const tr::graph::value_t& val) {
                    kept = tr::graph::value_ref_t::keep(val, src);
                    queued = egress_frame_t::make(
                        src, 4,
                        [](std::span<std::byte> head) {
                            std::memset(head.data(), 0, head.size());
                            return head.size();
                        },
                        &val);
                };
                check(g.subscribe(tr::graph::path_t("/k/relay"), keeper).has_value(),
                      "the keeper subscribes");
                {
                    tr::view::rope_t rope;
                    for (std::size_t k = 0; k < links; ++k) {
                        blocks.push_back(tr::view::heap_alloc(1473));
                        std::memcpy(blocks.back()->bytes.data(), tlv.data() + k * piece, piece);
                        rope.append(tr::view::view_t{
                            tr::view::segment_ptr_t::retain(blocks.back().get()), 0, piece});
                    }
                    check(g.write(relay, std::move(rope)).has_value(), "the write lands");
                }
                const auto held = [&] {
                    std::size_t n = 0;
                    for (const tr::view::segment_ptr_t& b : blocks) n += b.use_count() > 1 ? 1 : 0;
                    return n;
                };
                check(kept && queued != nullptr && queued->value() != nullptr, "both keeps landed");
                if (kept && queued != nullptr && queued->value() != nullptr) {
                    if (share) {
                        check(kept->link_count() == links && queued->value()->link_count() == links,
                              "SHARE: both keep the links themselves");
                        check(held() == links, "SHARE: every receive block is still held");
                    } else {
                        for (const tr::graph::value_t* v : {kept.get(), queued->value()})
                            check(v->is_inline() && v->total_length() == tlv.size() &&
                                      v->block_bytes() ==
                                          tr::graph::value_t::inline_bytes_for(tlv.size()),
                                  "default: one right-sized inline copy");
                        check(held() == 0, "default: every receive block is free on return");
                    }
                }
                kept = {};
                if (queued != nullptr) egress_frame_t::release(queued);
                check(held() == 0, "releasing the keeps frees every receive block");
            }
            check(src.live.load() == 0, "every block drawn is returned");
        }
}

/** @brief The marks of the 8-byte frames in @p got, in order (0 for a torn frame). */
[[nodiscard]] std::vector<std::uint8_t> marks(const bytes_t& got) {
    std::vector<std::uint8_t> out;
    for (std::size_t at = 0; at + 8 <= got.size(); at += 8) {
        bool same = true;
        for (std::size_t i = 1; i < 8; ++i) same = same && got[at + i] == got[at];
        out.push_back(same ? std::to_integer<std::uint8_t>(got[at]) : 0);
    }
    return out;
}

void test_sample_is_latest_wins() {
    std::printf("SAMPLE (depth 1): a newer frame overwrites the waiting one:\n");
    counting_source_t src;
    {
        egress_t eg(src);
        egress_peer_t p;
        check(p.closed(), "a fresh peer starts closed");
        eg.open(p);
        const delivery_lane_t a = lane_of(&vertex_a, 1);
        fake_sock_t sock;
        sock.room = 0;  // the peer is not reading
        egress_result_t r = send(eg, p, sock, src, 1, a);
        check(r.shed == 0 && r.stalled == 0 && p.wants_write(),
              "the first frame stays on the wire, no stall, and the peer wants writability");
        r = send(eg, p, sock, src, 2, a);
        check(r.shed == 0, "the second waits in the vertex's one slot");
        r = send(eg, p, sock, src, 3, a);
        check(r.shed == 1 && r.displaced == 1, "the third overwrites it: one displaced, counted");
        sock.room = SIZE_MAX;
        r = flush(eg, p, sock);
        check(marks(sock.got) == std::vector<std::uint8_t>{1, 3},
              "the peer gets the frame on the wire, then only the LATEST");
        check(!p.wants_write(), "and is idle again");
        check(src.live.load() == 0, "a drained lane goes back to the link's store");
        eg.close(p);
    }
    check(src.live.load() == 0, "every frame went back to the link's store");
}

void stream_case(bool reliable) {
    counting_source_t src;
    {
        egress_t eg(src);
        egress_peer_t p;
        eg.open(p);
        fake_sock_t sock;
        sock.room = 0;
        std::uint32_t shed = 0;
        for (std::uint8_t m = 1; m <= 6; ++m)
            shed += send(eg, p, sock, src, m, lane_of(&vertex_a, 4, reliable)).shed;
        check(shed == 1, "one record past the depth is lost, and counted");
        sock.room = SIZE_MAX;
        (void)flush(eg, p, sock);
        const std::vector<std::uint8_t> want = reliable ? std::vector<std::uint8_t>{1, 2, 3, 4, 5}
                                                        : std::vector<std::uint8_t>{1, 3, 4, 5, 6};
        check(marks(sock.got) == want, reliable ? "reliable: order kept, the newest refused"
                                                : "best-effort: order kept, the oldest shed");
        eg.close(p);
    }
    check(src.live.load() == 0, "and nothing leaked");
}

void test_stream_order_and_arms() {
    std::printf("STREAM (depth 4), best-effort:\n");
    stream_case(false);
    std::printf("STREAM (depth 4), reliable:\n");
    stream_case(true);
}

void test_one_ring_per_vertex() {
    std::printf("one ring per (peer, vertex): isolation, round-robin, the control lane:\n");
    counting_source_t src;
    {
        egress_t eg(src);
        egress_peer_t p;
        eg.open(p);
        fake_sock_t sock;
        sock.room = 0;
        const delivery_lane_t a = lane_of(&vertex_a, 4);
        const delivery_lane_t b = lane_of(&vertex_b, 4);
        (void)send(eg, p, sock, src, 1, a);  // on the wire, held
        (void)send(eg, p, sock, src, 2, a);
        (void)send(eg, p, sock, src, 3, a);
        (void)send(eg, p, sock, src, 11, b);
        (void)send(eg, p, sock, src, 12, b);
        (void)send(eg, p, sock, src, 4, a);
        sock.room = SIZE_MAX;
        (void)flush(eg, p, sock);
        check(marks(sock.got) == std::vector<std::uint8_t>{1, 2, 11, 3, 12, 4},
              "the lanes leave round-robin, each in its own order");
        sock.got.clear();

        // A SAMPLE vertex that floods its one slot sheds only its own frames.
        sock.room = 0;
        const delivery_lane_t fast = lane_of(&vertex_a, 1);
        (void)send(eg, p, sock, src, 21, b);  // on the wire, held
        (void)send(eg, p, sock, src, 22, b);
        std::uint32_t shed = 0;
        for (std::uint8_t m = 31; m <= 40; ++m) shed += send(eg, p, sock, src, m, fast).shed;
        check(shed == 9, "the flooding vertex overwrote only its own slot, nine times");
        sock.room = SIZE_MAX;
        (void)flush(eg, p, sock);
        check(marks(sock.got) == std::vector<std::uint8_t>{21, 22, 40},
              "the other vertex's frame survived; the flooder's latest went after it");
        sock.got.clear();

        // A frame from no vertex rides the control lane: kEgressControlDepth, best-effort.
        sock.room = 0;
        std::uint32_t displaced = 0;
        constexpr std::uint8_t kLast = 51 + tr::net::kEgressControlDepth + 1;
        for (std::uint8_t m = 51; m <= kLast; ++m)
            displaced += send(eg, p, sock, src, m, {}).displaced;
        check(displaced == 1,
              "the control lane holds kEgressControlDepth behind the wire, then "
              "sheds its oldest");
        sock.room = SIZE_MAX;
        (void)flush(eg, p, sock);
        std::vector<std::uint8_t> kept{51};
        for (std::uint8_t m = 53; m <= kLast; ++m) kept.push_back(m);
        check(marks(sock.got) == kept, "and keeps the order of what it holds");
        static_assert(tr::net::kEgressControlDepth == 11);
        eg.close(p);
    }
    check(src.live.load() == 0, "every frame and lane went back to the store");
}

void test_part_write_resumes() {
    std::printf("a frame the socket took part of resumes from its offset:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    const delivery_lane_t a = lane_of(&vertex_a, 4);
    fake_sock_t sock;
    sock.room = 5;  // three bytes short of the first frame
    egress_result_t r = send(eg, p, sock, src, 7, a);
    check(r.stalled == 0 && r.shed == 0, "a turn that moved bytes is no stall, and sheds nothing");
    check(p.wants_write(), "the rest waits for writability");
    sock.room = SIZE_MAX;
    r = flush(eg, p, sock);
    check(marks(sock.got) == std::vector<std::uint8_t>{7},
          "writability alone finished it from byte 5: no second send needed");
    r = send(eg, p, sock, src, 8, a);
    check(marks(sock.got) == std::vector<std::uint8_t>{7, 8}, "the framing never desynced");
    // A dead socket that cuts a frame mid-way condemns the peer.
    sock.room = 3;
    r = send(eg, p, sock, src, 9, a);
    sock.fail = true;
    r = flush(eg, p, sock);
    check(r.condemn && r.shed == 1 && sock.condemned == 1,
          "a failed write mid-frame is shed and condemns the peer, inside the role");
    const tr::net::egress_closed_t closed = eg.close(p);
    check(closed.cut && !closed.gone && closed.lost == 0,
          "its close reports the cut frame as its cause, with nothing left to lose");
    check(src.live.load() == 0, "nothing leaked");
}

void test_stalls_are_counted_never_judged() {
    std::printf("offers past a full STREAM lane that move nothing are counted, never judged:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    const delivery_lane_t a = lane_of(&vertex_a, 2);
    fake_sock_t sock;
    sock.room = 0;
    std::uint32_t stalled = 0;
    for (std::uint8_t m = 1; m <= 3; ++m) stalled += send(eg, p, sock, src, m, a).stalled;
    check(stalled == 0, "one held and the lane's depth waiting: the lane absorbs it, no stall");
    egress_result_t r = send(eg, p, sock, src, 4, a);
    check(r.stalled == 1 && r.displaced == 1,
          "an offer past the full lane that moved nothing: one stall, its oldest frame shed");
    sock.room = 1;  // one byte moves
    r = send(eg, p, sock, src, 5, a);
    check(r.stalled == 0, "a turn that moved a byte is no stall");
    sock.room = 0;
    egress_result_t sum;
    for (int i = 0; i < 4096; ++i) {
        r = send(eg, p, sock, src, static_cast<std::uint8_t>(6 + i % 200), a);
        sum.stalled += r.stalled;
        sum.condemn |= r.condemn;
    }
    check(sum.stalled == 4096 && !sum.condemn && sock.condemned == 0 && !p.closed(),
          "four thousand stalls in a row: every one counted, and the peer is still open");
    eg.close(p);
    r = flush(eg, p, sock);
    check(r.stalled == 0, "a closed peer is no stall");
    check(src.live.load() == 0, "closing released every waiting frame and lane");
}

/**
 * @brief A SAMPLE lane never stalls (maintainer ruling on #2144): its overwrite is its
 *        contract, bounded at one slot, so a fast publisher to a peer whose socket stalls
 *        for a while costs one slot, and the peer reads the latest value once it drains.
 */
void test_sample_never_stalls() {
    std::printf("a fast SAMPLE publisher never condemns a briefly stalled peer:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    const delivery_lane_t telemetry = lane_of(&vertex_a, 1);
    fake_sock_t sock;
    sock.room = 0;  // the stall
    egress_result_t sum;
    for (int i = 1; i <= 1000; ++i) {
        const egress_result_t r =
            send(eg, p, sock, src, static_cast<std::uint8_t>(1 + i % 250), telemetry);
        sum.stalled += r.stalled;
        sum.displaced += r.displaced;
        sum.condemn |= r.condemn;
    }
    check(sum.stalled == 0 && !sum.condemn && sock.condemned == 0 && !p.closed(),
          "a thousand overwrites: no stall, still open");
    check(sum.displaced == 998, "each newer value overwrote the one waiting, counted");
    check(src.live.load() == 3, "the cost stayed bounded: the held frame, one slot, its lane");
    sock.room = SIZE_MAX;  // the socket drains
    (void)flush(eg, p, sock);
    check(
        marks(sock.got) == std::vector<std::uint8_t>{2, static_cast<std::uint8_t>(1 + 1000 % 250)},
        "it drains the held frame, then the latest value");
    eg.close(p);
    check(src.live.load() == 0, "nothing leaked");
}

void test_close_and_refusal() {
    std::printf("close sheds later sends; a refused lane sheds its frame, counted:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    const delivery_lane_t a = lane_of(&vertex_a, 4);
    fake_sock_t sock;
    sock.room = 0;
    (void)send(eg, p, sock, src, 1, a);
    (void)send(eg, p, sock, src, 2, a);
    eg.close(p);
    check(p.closed() && !p.wants_write(), "closed, nothing held");
    check(src.live.load() == 0, "the frames and the lane went back");
    sock.room = SIZE_MAX;
    check(send(eg, p, sock, src, 3, a).shed == 1 && sock.got.empty(), "a send to it is shed");
    eg.open(p);
    (void)send(eg, p, sock, src, 4, a);
    check(marks(sock.got) == std::vector<std::uint8_t>{4}, "reopened, it writes again");

    // The source refuses the lane (and the frame): the record is shed, the peer stays open.
    sock.room = 0;
    (void)send(eg, p, sock, src, 5, a);  // held on the wire
    src.refuse.store(true);
    const egress_result_t refused = send(eg, p, sock, src, 6, lane_of(&vertex_b, 4));
    check(refused.shed == 1 && refused.stalled == 0,
          "a refused lane: shed, and the source's verdict is no stall");
    src.refuse.store(false);
    check(!p.closed(), "and the peer is still open");
    sock.room = SIZE_MAX;
    (void)flush(eg, p, sock);
    check(marks(sock.got) == std::vector<std::uint8_t>{4, 5}, "the held frame still finishes");
    eg.close(p);
    check(src.live.load() == 0, "nothing leaked");
}

/**
 * @brief Acceptance 1: a stalled peer does not delay other peers' sends, through the fake
 *        link of #2139 as each peer's wire.
 *
 * Peer A's writer is stuck INSIDE its write (a blocking socket that does not return until
 * released). While it is, a send to peer B of the same link — the same egress, the same queue
 * mutex — completes and B's fake link carries the frame, and a second send to A returns at
 * once with its frame queued. Before #2144 every server write held one shared write mutex, so
 * both waited for A.
 */
void test_stalled_peer_does_not_delay_others() {
    std::printf("a peer stuck in a write delays no other peer (fake link wires):\n");
    counting_source_t src;
    tr::testing::link_seam::counting_backend_t rx;
    tr::testing::link_seam::fake_link_t wire_a(rx, 4096, 1 << 20);
    tr::testing::link_seam::fake_link_t wire_b(rx, 4096, 1 << 20);
    egress_t eg(src);
    egress_peer_t a;
    egress_peer_t b;
    eg.open(a);
    eg.open(b);
    const delivery_lane_t lane = lane_of(&vertex_a, 4);

    std::mutex m;
    std::condition_variable cv;
    bool stuck = false;
    bool released = false;
    const auto onto = [](tr::testing::link_seam::fake_link_t& w, std::span<const std::byte> s) {
        w.send(s);
        return egress_step_t{s.size(), false, false};
    };
    const auto write_a = [&](const egress_frame_t& f, std::size_t off) {
        std::array<std::span<const std::byte>, 4> spans;
        (void)f.spans_from(off, spans.data());
        return onto(wire_a, spans[0]);
    };
    const auto blocking_a = [&](std::span<const std::byte> s) {
        std::unique_lock lock(m);
        stuck = true;
        cv.notify_all();
        cv.wait(lock, [&] { return released; });
        return onto(wire_a, s);
    };

    const bytes_t one(8, std::byte{0xA1});
    std::thread first([&] {
        tr::net::egress_once_t once([&] { return frame(src, 0xA1); });
        (void)eg.send(a, lane, once, [&](auto) { return blocking_a(one); }, write_a, [] {});
    });
    {
        std::unique_lock lock(m);
        check(cv.wait_for(lock, 2s, [&] { return stuck; }), "A's writer is stuck in its write");
    }

    const auto t0 = std::chrono::steady_clock::now();
    {
        const bytes_t to_b(8, std::byte{0xB1});
        tr::net::egress_once_t once_b([&] { return frame(src, 0xB1); });
        (void)eg.send(
            b, lane, once_b, [&](auto) { return onto(wire_b, to_b); },
            [&](const egress_frame_t& f, std::size_t off) {
                std::array<std::span<const std::byte>, 4> spans;
                (void)f.spans_from(off, spans.data());
                return onto(wire_b, spans[0]);
            },
            [] {});
        const bytes_t two(8, std::byte{0xA2});
        tr::net::egress_once_t once_a2([&] { return frame(src, 0xA2); });
        (void)eg.send(a, lane, once_a2, [&](auto) { return onto(wire_a, two); }, write_a, [] {});
    }  // the sends' own references go here, as a link's send returns
    const auto took = std::chrono::steady_clock::now() - t0;
    check(took < 50ms, "both sends returned at once while A's write was still stuck");
    check(wire_b.wire_out().size() == 4 + 8, "B's frame is on B's wire");
    check(wire_a.wire_out().empty(), "A's second frame waits behind its stuck write");

    {
        const std::lock_guard lock(m);
        released = true;
    }
    cv.notify_all();
    first.join();
    const bytes_t got_a = wire_a.wire_out();
    check(
        got_a.size() == 2 * (4 + 8) && got_a[4] == std::byte{0xA1} && got_a[16] == std::byte{0xA2},
        "released, A's writer drained the frame queued behind it, in order");
    eg.close(a);
    eg.close(b);
    check(src.live.load() == 0, "nothing leaked");
}

/**
 * @brief The slot handoff under contention (the TSan leg; the GenMC leg is #2120): four
 *        senders, each its own vertex's lane, and a flusher on one peer whose socket takes a
 *        few bytes per turn.
 */
/**
 * @brief A close that races senders strands nothing (#2145): the "nothing waits" read is
 *        lock-free, so close takes the peer's lane lock once before it drains, and a frame pushed
 *        while the close ran is either drained by it or refused as closed.
 */
void test_close_races_senders() {
    std::printf("a close racing senders whose socket holds every write strands nothing:\n");
    counting_source_t src;
    bool leaked = false;
    for (int round = 0; round < 200 && !leaked; ++round) {
        egress_t eg(src);
        egress_peer_t p;
        eg.open(p);
        const auto none = [](const egress_frame_t&, std::size_t) {
            return egress_step_t{0, true, false};
        };
        std::atomic<bool> go{false};
        std::vector<std::thread> ts;
        for (int t = 0; t < 3; ++t)
            ts.emplace_back([&, t] {
                const delivery_lane_t lane = lane_of(t == 0 ? &vertex_a : &vertex_b, 4);
                const bytes_t own(8, std::byte{0x33});
                const std::span<const std::byte> one[1] = {own};
                while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
                for (int i = 0; i < 50; ++i) {
                    tr::net::egress_once_t once([&] { return egress_frame_t::make(src, one); });
                    (void)eg.send(
                        p, lane, once, [](auto) { return egress_step_t{0, true, false}; }, none,
                        [] {});
                }
            });
        go.store(true, std::memory_order_release);
        std::this_thread::yield();
        eg.close(p);
        for (std::thread& t : ts) t.join();
        leaked = src.live.load() != 0;  // a push the close missed would still be held here
    }
    check(!leaked, "every frame and lane went back to the store, every round");
}

void test_concurrent_handoff() {
    std::printf("many senders and a flusher on one peer (TSan):\n");
    counting_source_t src;
    constexpr int kSenders = 4;
    constexpr int kPer = 2000;
    std::array<int, kSenders> vertices{};
    std::atomic<std::uint32_t> shed{0};
    std::atomic<int> condemned{0};
    bytes_t got;             // writer-role only
    std::size_t budget = 0;  // writer-role only: bytes the "socket" takes this turn
    {
        egress_t eg(src);
        egress_peer_t p;
        eg.open(p);
        const auto take = [&](std::span<const std::byte> s) {
            budget = (budget * 7 + 5) % 13;  // a socket that takes 0..12 bytes per turn
            const std::size_t n = s.size() < budget ? s.size() : budget;
            got.insert(got.end(), s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n));
            return egress_step_t{n, n < s.size(), false};
        };
        const auto write = [&](const egress_frame_t& f, std::size_t off) {
            std::array<std::span<const std::byte>, 4> spans;
            (void)f.spans_from(off, spans.data());
            return take(spans[0]);
        };
        std::atomic<bool> done{false};
        std::vector<std::thread> ts;
        for (int t = 0; t < kSenders; ++t)
            ts.emplace_back([&, t] {
                const delivery_lane_t lane = lane_of(&vertices[t], 8);
                for (int i = 0; i < kPer; ++i) {
                    // Each frame: [sender][seq hi][seq lo] then filler — 8 bytes.
                    bytes_t own(8, std::byte{0x5A});
                    own[0] = std::byte(static_cast<std::uint8_t>(t + 1));
                    own[1] = std::byte(static_cast<std::uint8_t>(i >> 8));
                    own[2] = std::byte(static_cast<std::uint8_t>(i & 0xFF));
                    const std::span<const std::byte> one[1] = {own};
                    tr::net::egress_once_t once([&] { return egress_frame_t::make(src, one); });
                    const egress_result_t r = eg.send(
                        p, lane, once, [&](auto) { return take(own); }, write,
                        [&] { ++condemned; });
                    shed.fetch_add(r.shed, std::memory_order_relaxed);
                }
            });
        std::thread flusher([&] {
            while (!done.load(std::memory_order_acquire))
                (void)eg.flush(p, write, [&] { ++condemned; });
        });
        for (std::thread& t : ts) t.join();
        done.store(true, std::memory_order_release);
        flusher.join();
        for (int i = 0; i < 10000 && (p.wants_write() || got.size() % 8 != 0); ++i)
            (void)eg.flush(p, write, [] {});
        // Drain whatever still waits in the lanes with a socket that takes everything.
        budget = 0;
        const auto all = [&](const egress_frame_t& f, std::size_t off) {
            std::array<std::span<const std::byte>, 4> spans;
            (void)f.spans_from(off, spans.data());
            got.insert(got.end(), spans[0].begin(), spans[0].end());
            return egress_step_t{spans[0].size(), false, false};
        };
        (void)eg.flush(p, all, [] {});
        eg.close(p);
    }
    check(got.size() % 8 == 0, "every frame arrived whole — no two writers interleaved");
    std::array<int, kSenders + 1> last{};
    last.fill(-1);
    bool ordered = true;
    std::size_t frames = 0;
    for (std::size_t at = 0; at + 8 <= got.size(); at += 8, ++frames) {
        const int t = std::to_integer<int>(got[at]);
        const int seq =
            (std::to_integer<int>(got[at + 1]) << 8) | std::to_integer<int>(got[at + 2]);
        if (t < 1 || t > kSenders || seq <= last[t]) ordered = false;
        if (t >= 1 && t <= kSenders) last[t] = seq;
    }
    check(ordered, "each sender's frames arrived in its own order");
    check(frames + shed.load() == static_cast<std::size_t>(kSenders * kPer),
          "delivered + shed = sent: no frame lost uncounted, none duplicated");
    check(condemned.load() == 0, "a slow socket that keeps moving bytes is never condemned");
    check(src.live.load() == 0, "and every frame and lane went back to the store");
    std::printf("  delivered=%zu shed=%u\n", frames, shed.load());
}

thread_local bool t_gated = false; /**< @brief This thread's draws go through the gate. */
thread_local int t_draws = 0;      /**< @brief Draws this thread made through the gate. */

/**
 * @brief #2310: the lane lock is the peer's own. A push into peer A that is held inside its
 *        lane step (its lane draw parked in the source) does not block a push into peer B.
 *
 * Before #2310 one mutex per link guarded every peer's lanes, so B's push waited for A's
 * draw to return.
 */
void test_lane_lock_is_per_peer() {
    std::printf("a push held in one peer's lane step does not block another peer's push:\n");
    // A source that parks the gated thread's SECOND draw (its first is the frame, built
    // before the lane lock; the second is the lane, drawn under it) until released.
    struct gated_source_t final : tr::mem::block_source_t {
        gated_source_t() noexcept : block_source_t("egress_test_gated") {}
        void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
            if (t_gated && ++t_draws == 2) {
                parked.store(true, std::memory_order_release);
                while (!open.load(std::memory_order_acquire)) std::this_thread::yield();
            }
            void* const p = tr::mem::heap_source().try_alloc(bytes, align);
            if (p != nullptr) live.fetch_add(1, std::memory_order_relaxed);
            return p;
        }
        void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
            live.fetch_sub(1, std::memory_order_relaxed);
            tr::mem::heap_source().release(p, bytes, align);
        }
        std::atomic<bool> parked{false};
        std::atomic<bool> open{false};
        std::atomic<int> live{0};
    };
    gated_source_t src;
    egress_t eg(src);
    egress_peer_t a;
    egress_peer_t b;
    eg.open(a);
    eg.open(b);
    const delivery_lane_t lane = lane_of(&vertex_a, 4);
    const bytes_t own(8, std::byte{0x5A});
    const std::span<const std::byte> one[1] = {own};
    const auto none = [](const egress_frame_t&, std::size_t) {
        return egress_step_t{0, true, false};
    };
    const auto push = [&](egress_peer_t& p) {
        tr::net::egress_once_t once([&] { return egress_frame_t::make(src, one); });
        (void)eg.send(
            p, lane, once, [](auto) { return egress_step_t{0, true, false}; }, none, [] {});
    };
    push(a);  // each peer's socket holds its first frame on the wire, so the next send queues
    push(b);

    std::thread held([&] {
        t_gated = true;
        push(a);  // parks inside A's lane draw, A's lane lock held
    });
    while (!src.parked.load(std::memory_order_acquire)) std::this_thread::yield();
    std::atomic<bool> b_done{false};
    std::thread other([&] {
        push(b);
        b_done.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!b_done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    check(b_done.load(), "B's push returned while A's lane step was held");
    // The positive control: a second push into A DOES wait for A's held step, so the leg
    // above shows the lock is per peer, not that pushes take no lock at all.
    std::atomic<bool> a2_done{false};
    std::thread second([&] {
        push(a);
        a2_done.store(true, std::memory_order_release);
    });
    const auto settle = std::chrono::steady_clock::now() + 200ms;
    while (!a2_done.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < settle)
        std::this_thread::yield();
    check(!a2_done.load(), "a second push into A waits while A's lane step is held");
    src.open.store(true, std::memory_order_release);
    held.join();
    other.join();
    second.join();
    check(a2_done.load(), "and returns once A's step lets the lane lock go");
    eg.close(a);
    eg.close(b);
    check(src.live.load() == 0, "nothing leaked");
}

void test_slot_size() {
    std::printf("the per-peer egress slot is at most 24 B (pinned by static_assert):\n");
    check(sizeof(void*) != 8 || sizeof(egress_peer_t) <= 24, "sizeof(egress_peer_t) <= 24");
    std::printf("  sizeof(egress_peer_t) = %zu B\n", sizeof(egress_peer_t));
}

}  // namespace

/** @brief The flush the #2888 case holds inside its claim, and the case's view of it. */
struct held_flush_t {
    std::mutex m;
    std::condition_variable cv;
    bool entered = false;   // the flush holds the role, inside the hook
    bool returned = false;  // the flush returned
    bool release = false;   // the hook may return
};
held_flush_t g_held;

/**
 * @brief #2888: a flush that finds nothing waiting takes no writer role, so a send beside it
 *        writes directly.
 *
 * The send's frame cannot wait (its builder answers null, as a link's frame over its TX budget
 * does), so it is written only if the send takes the direct path. A flush held inside its claim
 * by the seam would push it onto the waiting path, where it is shed. The case waits for the
 * flush to either reach the seam or return, both definite events, and sends then.
 */
void test_empty_flush_takes_no_role() {
    std::printf("a flush that finds nothing waiting leaves a send beside it the direct path:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    fake_sock_t sock;
    tr::detail::egress_flush_hook_t::hook = [] noexcept {
        std::unique_lock l(g_held.m);
        g_held.entered = true;
        g_held.cv.notify_all();
        g_held.cv.wait(l, [] { return g_held.release; });
    };
    std::thread flusher([&] {
        (void)flush(eg, p, sock);
        const std::lock_guard l(g_held.m);
        g_held.returned = true;
        g_held.cv.notify_all();
    });
    {
        std::unique_lock l(g_held.m);
        g_held.cv.wait(l, [] { return g_held.entered || g_held.returned; });
    }
    const bytes_t own(8, std::byte{7});
    tr::net::egress_once_t cannot_wait([]() -> egress_frame_t* { return nullptr; });
    const egress_result_t r = eg.send(
        p, lane_of(&vertex_a, 4), cannot_wait, [&](auto) { return sock.write(own); },
        [&](const egress_frame_t& f, std::size_t off) { return sock.write(f, off); },
        [&] { ++sock.condemned; });
    {
        const std::lock_guard l(g_held.m);
        g_held.release = true;
        g_held.cv.notify_all();
    }
    flusher.join();
    tr::detail::egress_flush_hook_t::hook = nullptr;
    check(r.shed == 0 && marks(sock.got) == std::vector<std::uint8_t>{7},
          "the send is written directly, not shed");
    eg.close(p);
    check(src.live.load() == 0, "nothing leaked");
}

/** @brief Run @p body on a thread; true iff it returned within 5 s. A body that never returns
 *         fails the case and ends the test, so a spin cannot hang the suite. */
template <class Body>
bool returns(const char* what, Body&& body) {
    std::atomic<bool> done{false};
    std::thread t([&] {
        body();
        done.store(true);
    });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!done.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    if (!done.load()) {
        check(false, what);
        std::fflush(stdout);
        std::_Exit(1);  // the thread spins on: nothing else can end it
    }
    t.join();
    return true;
}

/**
 * @brief with_role on a peer a write found dead, with frames still queued: it runs its
 *        function once and lets the role go, asking for nothing more.
 */
void test_with_role_on_a_dead_peer() {
    std::printf("with_role on a dead peer with frames queued returns, arms nothing:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    fake_sock_t sock;
    sock.room = 0;  // the first frame stays on the wire, the next two wait in a lane
    const delivery_lane_t a = lane_of(&vertex_a, 4);
    for (std::uint8_t m = 1; m <= 3; ++m) (void)send(eg, p, sock, src, m, a);
    sock.dead = true;
    (void)flush(eg, p, sock);  // the write finds the socket dead: the lane keeps its frames
    check(!p.busy(), "a dead peer is not busy, frames queued or not");
    int ran = 0;
    int armed = 0;
    bool idle = false;
    check(returns("with_role returned",
                  [&] {
                      (void)eg.with_role(
                          p,
                          [&](bool nothing_more) {
                              ++ran;
                              idle = nothing_more;
                          },
                          [&] { ++armed; });
                  }),
          "with_role returned");
    check(ran == 1 && idle, "its function ran once, told nothing more can be written");
    check(armed == 0, "and nothing was asked of a dead socket");
    check(eg.close(p).lost == 2, "the close counts the two frames still queued");
    check(src.live.load() == 0, "nothing leaked");
}

/**
 * @brief A sender pushes while with_role holds the role and leaves its frame to the holder:
 *        with_role asks for writability and lets the role go, and the flush that follows
 *        writes the frame.
 */
void test_with_role_leaves_a_push_to_the_flush() {
    std::printf("with_role leaves a frame pushed meanwhile to the writability flush:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    fake_sock_t sock;
    const delivery_lane_t a = lane_of(&vertex_a, 4);
    int armed = 0;
    egress_result_t pushed;
    check(returns("with_role returned",
                  [&] {
                      (void)eg.with_role(
                          p,
                          [&](bool) {
                              // Another thread's send finds the role held: it pushes and leaves.
                              std::thread sender([&] { pushed = send(eg, p, sock, src, 9, a); });
                              sender.join();
                          },
                          [&] { ++armed; });
                  }),
          "with_role returned");
    check(pushed.shed == 0 && sock.got.empty(), "the sender's frame waits, unwritten");
    check(armed == 1, "with_role asked for writability once");
    (void)flush(eg, p, sock);
    check(marks(sock.got) == std::vector<std::uint8_t>{9}, "the flush writes it");
    eg.close(p);
    check(src.live.load() == 0, "nothing leaked");
}

/**
 * @brief The interleaving of #3270, on the waiter's rule since #3396: with_role asks for
 *        writability, the waiter's turn (its flush cannot claim the held role, and nothing waits
 *        yet) finds the role held and leaves the request to the holder, and only then a sender
 *        pushes, finds the role held and leaves its frame to the holder. The holder finds the
 *        waiter's mark as it lets the role go and asks again, so the next flush writes the frame.
 *        A rule that looked only at waiting frames withdrew the request here, and the frame
 *        waited with no writer and no request.
 */
void test_a_held_role_rearms_after_release() {
    std::printf("a waiter leaves the write request to the holder, which asks again:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    fake_sock_t sock;
    const delivery_lane_t a = lane_of(&vertex_a, 4);
    int arms = 0;
    bool left = false;  // the waiter left the request to the holder
    bool nothing_waited = false;
    egress_result_t pushed;
    const bool ran = eg.with_role(
        p, [](bool) {},
        [&] {
            if (++arms > 1) return;  // the holder asking again, once it let the role go
            // The waiter's turn: its flush cannot claim the held role, and it decides as the
            // stream endpoint does (disarm_flushed).
            nothing_waited = !p.wants_write() && flush(eg, p, sock).shed == 0 && sock.got.empty();
            left = !egress_t::waiter_arms(p);
            // Then another thread's send finds the role held: it pushes and leaves.
            std::thread sender([&] { pushed = send(eg, p, sock, src, 7, a); });
            sender.join();
        });
    check(ran && nothing_waited, "with_role ran; the waiter's flush found nothing to write");
    check(left, "the waiter left the request to the holder: the role was held");
    check(arms == 2, "the holder asked again as it let the role go");
    check(pushed.shed == 0 && sock.got.empty(), "the sender's frame waits in its lane");
    check(egress_t::waiter_arms(p), "and with the role free, a waiter arms for it itself");
    (void)flush(eg, p, sock);
    check(marks(sock.got) == std::vector<std::uint8_t>{7}, "the next flush writes the frame");
    check(!p.busy() && !egress_t::waiter_arms(p), "after which the egress is idle");
    eg.close(p);
    check(src.live.load() == 0, "nothing leaked");
}

/**
 * @brief #3396: a sender holds a frame for a full socket and asks for writability; inside
 *        its role still, the waiter disarms and finds the role held, so it leaves the request
 *        to the holder. The holder finds the mark as it lets the role go, claims the role again
 *        and takes a fresh turn, which holds the frame and asks again. Nothing is left waiting
 *        with nobody asking for the socket.
 */
void test_a_waiter_mark_rearms_the_holder() {
    std::printf("a waiter that disarms after the holder's arm is answered by a second arm:\n");
    counting_source_t src;
    egress_t eg(src);
    egress_peer_t p;
    eg.open(p);
    fake_sock_t sock;
    sock.room = 0;  // the peer is not reading
    int arms = 0;
    bool left = false;
    egress_result_t r;
    {
        const bytes_t own(8, std::byte{1});
        tr::net::egress_once_t once([&] { return frame(src, 1); });  // its reference ends here
        r = eg.send(
            p, lane_of(&vertex_a, 4), once, [&](auto) { return sock.write(own); },
            [&](const egress_frame_t& f, std::size_t off) { return sock.write(f, off); },
            [&] { ++sock.condemned; },
            [&] {
                if (++arms == 1) left = !egress_t::waiter_arms(p);  // the waiter, in between
            });
    }
    check(r.shed == 0 && left, "the frame is held; the waiter found the role held and left it");
    check(arms == 2, "the holder asked for writability again after the waiter's disarm");
    check(p.wants_write() && egress_t::waiter_arms(p),
          "the frame stays held, and a waiter with the role free arms for it");
    sock.room = SIZE_MAX;
    (void)flush(eg, p, sock);
    check(marks(sock.got) == std::vector<std::uint8_t>{1}, "the next flush writes it once");
    check(!egress_t::waiter_arms(p), "after which nothing waits");
    eg.close(p);
    check(src.live.load() == 0, "nothing leaked");
}

int main() {
    std::printf("== #2144: the shared-frame egress module ==\n");
    test_slot_size();
    test_sample_is_latest_wins();
    test_stream_order_and_arms();
    test_one_ring_per_vertex();
    test_part_write_resumes();
    test_stalls_are_counted_never_judged();
    test_sample_never_stalls();
    test_close_and_refusal();
    test_empty_flush_takes_no_role();
    test_stalled_peer_does_not_delay_others();
    test_lane_lock_is_per_peer();
    test_close_races_senders();
    test_concurrent_handoff();
    test_with_role_on_a_dead_peer();
    test_with_role_leaves_a_push_to_the_flush();
    test_a_held_role_rearms_after_release();
    test_a_waiter_mark_rearms_the_holder();
    test_queued_relay_value_is_right_sized();
    test_relayed_rope_keep_follows_the_vertex_hint();
    return tr::testing::summary("egress_test");
}
