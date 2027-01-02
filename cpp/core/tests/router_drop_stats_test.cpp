/**
 * @file
 * @brief #1503 step 3 — `fwd_router_t` exposes its four injected seams, and its cold-path
 *        drops are COUNTED instead of silent.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The census (#1503, finding 2) found ~15 sites in `fwd_router.cpp` that lose a frame and
 * tell nobody, against the router's OWN stated doctrine ("the event is COUNTED rather than
 * merely handled", `fwd_router.hpp`). This file pins the counters that close them, and the
 * accessors that let a host reach the seams whose exhaustion produced them.
 *
 * @section shape What a case here has to prove
 *
 * A drop is invisible by construction, so a bare "the counter went up" proves little on its
 * own — a counter bumped on the WRONG arm would also go up. Every case therefore asserts
 * three things:
 *
 *   - the INSTRUMENT: the injected seam was actually asked and actually refused (or the
 *     frame really was the malformed shape), so the case is not vacuous;
 *   - the counter moved by EXACTLY one, and the OTHER counters did not — the per-cause split
 *     is the whole point of the #1503 Q3 ruling, and a bucket that catches everything is
 *     worth nothing to an operator sizing a seam;
 *   - the POSITIVE CONTROL: the same flow with the seam un-armed counts NOTHING, which is
 *     what pins "failure path only" (STYLE.md §Introspection, counting doctrine 1) — a
 *     counter bumped on the success arm fails here.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "peer_link_by_name.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree: decodes the replies

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;
using tr::net::fwd_router_t;
using tr::net::kBusLinks;
using tr::net::router_stats_t;
using tr::net::transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_fwd;
using tr::testing::check;

/**
 * @brief A `mem_backend_t` that serves from the heap until armed, then refuses.
 *
 * The `fwd_flatten_backend_test` pattern, reused deliberately: that file already proves the
 * seam is CONSULTED at these sites, so this file can stand on it and assert only the count.
 */
class arming_backend_t final : public tr::mem::mem_backend_t {
   public:
    arming_backend_t() noexcept : mem_backend_t("test_arming") {}

    [[nodiscard]] tr::view::segment_t* alloc(
        std::size_t size, tr::mem::alloc_hint_t hint = tr::mem::alloc_hint_t::NONE) override {
        if (armed_ || budget_ == 0) {
            ++refusals_;
            return nullptr;
        }
        if (budget_ > 0) --budget_;
        ++draws_;
        return tr::mem::heap_backend().alloc(size, hint);
    }
    void destroy(tr::view::segment_t* seg) noexcept override {
        tr::mem::heap_backend().destroy(seg);
    }

    /** @brief Refuse every subsequent allocation (the exhaustion stand-in). */
    void arm() noexcept { armed_ = true; }
    /** @brief Serve again — the positive control's precondition. */
    void disarm() noexcept {
        armed_ = false;
        budget_ = -1;
    }
    /** @brief Serve the next @p k allocations, then refuse EVERY one after them (not only the
     *         next): a refusal step of a sweep stands for exhaustion from that draw on. */
    void serve_only(int k) noexcept { budget_ = k; }
    /** @brief How many allocations were SERVED. */
    [[nodiscard]] int draws() const noexcept { return draws_; }
    /** @brief How many allocations were REFUSED — the instrument check. */
    [[nodiscard]] int refusals() const noexcept { return refusals_; }

   private:
    bool armed_ = false;
    int budget_ = -1;  // allocations left before refusing; negative: no limit
    int draws_ = 0;
    int refusals_ = 0;
};

/**
 * @brief A `block_source_t` that serves from the heap until armed, then refuses.
 *
 * The block-seam twin of @ref arming_backend_t. Delegation, not a private allocator: a
 * served block IS the heap source's, so it is reclaimed exactly as an un-injected router's
 * would be, and the ONLY difference between armed and un-armed is the `nullptr`.
 */
class arming_source_t final : public tr::mem::block_source_t {
   public:
    arming_source_t() noexcept : block_source_t("test_arming_src") {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (armed_ || budget_ == 0) {
            ++refusals_;
            return nullptr;
        }
        if (budget_ > 0) --budget_;
        ++draws_;
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }

    /** @brief Refuse every subsequent draw. */
    void arm() noexcept { armed_ = true; }
    /** @brief Serve the next @p k draws, then refuse EVERY one after them (not only the next):
     *         a refusal step of a sweep stands for exhaustion from that draw on. */
    void serve_only(int k) noexcept { budget_ = k; }
    /** @brief Serve again, without limit. */
    void disarm() noexcept {
        armed_ = false;
        budget_ = -1;
    }
    /** @brief How many draws were REFUSED — the instrument check. */
    [[nodiscard]] int refusals() const noexcept { return refusals_; }
    /** @brief How many draws were SERVED — what a leg that allocates nothing leaves unmoved. */
    [[nodiscard]] int draws() const noexcept { return draws_; }

   private:
    bool armed_ = false;
    int budget_ = -1;  // draws left before refusing; negative: no limit
    int refusals_ = 0;
    int draws_ = 0;
};

/** @brief A point-to-point endpoint that counts what it was handed (a bus peer's slot). */
struct p2p_link_t : transport_t {
    std::size_t received = 0; /**< @brief Frames this endpoint was handed. */
    void send(std::span<const std::byte>) override { ++received; }
    void send(std::span<const std::span<const std::byte>>) override { ++received; }
};

/** @brief A multi-peer (bus) transport with a fixed name→endpoint peer table. */
struct bus_link_impl_t : transport_t, tr::net::bus_link_t {
    std::vector<std::pair<std::string, p2p_link_t*>> peers; /**< @brief name → endpoint. */
    std::size_t broadcasts = 0; /**< @brief Frames sent at the bus endpoint itself. */
    void send(std::span<const std::byte>) override { ++broadcasts; }
    void send(std::span<const std::span<const std::byte>>) override { ++broadcasts; }
    tr::net::bus_link_t* bus() override { return this; }
    transport_t* peer_link_of(tr::net::peer_handle_t p) override {
        return tr::testing::peer_link_by_name(*this, p);
    }
    transport_t* peer_link(std::string_view name) override {
        for (auto& [n, l] : peers) {
            if (n == name) return l;
        }
        return nullptr;
    }
    void enumerate_peers(const tr::net::bus_link_t::peer_visitor_t& visit) const override {
        for (const auto& [n, l] : peers) visit(n);
    }
    /** @brief The handle's index into @ref peers is its name (#1294). */
    [[nodiscard]] std::string_view peer_name(tr::net::peer_handle_t peer,
                                             std::span<char>) const override {
        if (!peer.valid() || peer.index >= peers.size()) return {};
        return peers[peer.index].first;
    }
};

/** @brief A link that records what the router sends back, and can push ropes upward. */
class rec_link_t : public transport_t {
   public:
    explicit rec_link_t(bool ropes = false) : ropes_(ropes) {}
    void send(std::span<const std::byte> frame) override {
        sent.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte>& f = sent.emplace_back();
        for (const std::span<const std::byte>& s : iov) f.insert(f.end(), s.begin(), s.end());
    }
    [[nodiscard]] bool delivers_ropes() const override { return ropes_; }
    void inject(tr::view::rope_t frame) { (void)rx_.deliver_rope(std::move(frame)); }
    std::vector<std::vector<std::byte>> sent; /**< @brief Frames the router handed down. */

   private:
    bool ropes_ = false;
};

// --- wire builders -----------------------------------------------------------------

/** @brief Append @p src to @p dst. */
void append(std::vector<std::byte>& dst, const std::vector<std::byte>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

/** @brief A `NAME` TLV. */
std::vector<std::byte> b_name(std::string_view s) {
    std::vector<std::byte> out;
    tr::wire::emit_name(out, s);
    return out;
}

/** @brief A `PATH` TLV over the given `/`-segments. */
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    return tr::testing::b_path(segs);
}

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::array<std::byte, 4> raw{};
    tr::detail::store_le(std::span<std::byte>(raw), v, 4);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief An opaque `VALUE` TLV holding one byte. */
std::vector<std::byte> b_value_u8(std::uint8_t v) {
    const std::byte b{v};
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief `FIELD{ NAME "subscribers", VALUE u8 index_mode=ELEMENT }` — the `:subscribers[]`
 *         append. */
std::vector<std::byte> b_field_subscribers_append() {
    std::vector<std::byte> body;
    append(body, b_name("subscribers"));
    append(body, b_value_u8(1));
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief `SUBSCRIBER{ PATH target }`, or `SUBSCRIBER{}` for an empty @p target. */
std::vector<std::byte> b_subscriber(const std::vector<std::byte>& target) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, target);
    return out;
}

/** @brief A rope over @p bytes split into @p links links, its chain on @p src when given. */
tr::view::rope_t as_rope(std::span<const std::byte> bytes, std::size_t links,
                         tr::mem::block_source_t* src = nullptr) {
    tr::view::rope_t r = src != nullptr ? tr::view::rope_t(*src) : tr::view::rope_t{};
    if (bytes.empty() || links == 0) return r;
    const std::size_t step = (bytes.size() + links - 1) / links;
    for (std::size_t off = 0; off < bytes.size(); off += step) {
        const std::size_t n = std::min(step, bytes.size() - off);
        tr::view::segment_ptr_t seg = tr::view::heap_alloc(n);
        std::memcpy(seg->bytes.data(), bytes.data() + off, n);
        r.append(tr::view::view_t::over(std::move(seg)));
    }
    return r;
}

/**
 * @brief Every field of @p a and @p b except @p except, compared.
 *
 * The "and no OTHER counter moved" half of each case. Written as a total over the struct so
 * that a field ADDED to `router_stats_t` without a case of its own is still covered by every
 * existing case's cross-check, rather than silently dropping out of the assertions.
 */
bool only_moved(const router_stats_t& a, const router_stats_t& b, std::size_t router_stats_t::*ex,
                std::size_t by) {
    const std::array<std::size_t router_stats_t::*, 8> all{
        &router_stats_t::flatten_dropped,   &router_stats_t::forward_iov_dropped,
        &router_stats_t::arena_dropped,     &router_stats_t::assemble_dropped,
        &router_stats_t::reply_iov_dropped, &router_stats_t::delivery_iov_dropped,
        &router_stats_t::malformed_rx,      &router_stats_t::reply_unmatched};
    return std::all_of(all.begin(), all.end(), [&](std::size_t router_stats_t::*f) {
        return b.*f - a.*f == (f == ex ? by : std::size_t{0});
    });
}

// --- the four seams a host could not reach ------------------------------------------

/**
 * @brief Each seam accessor reports the object that was INJECTED, not a copy or a default.
 *
 * The reason this matters is #1492's exact loop: step 2 put `stats()` on
 * `mem::block_source_t`, but a host that took a DEFAULT seam had no way to name the object
 * to call it on. Identity is the assertion — a "census struct" that copied the numbers out
 * would pass a value check and still leave the host unable to poll.
 */
void test_seam_accessors_report_the_injected_objects() {
    std::printf("the four injected seams are reachable, and are the objects passed in:\n");
    graph_t g;
    arming_source_t link_src;
    arming_source_t rx_src;
    arming_backend_t flat;
    arming_backend_t egress;
    fwd_router_t router(g, tr::net::boot_epoch_t{1},
                        {.link_src = &link_src, .rx = &rx_src, .flat = &flat, .egress = &egress});

    check(&router.link_source() == &link_src, "link_source() is the injected link source");
    check(&router.rx_source() == &rx_src, "rx_source() is the injected rx source");
    check(&router.flatten_backend() == &flat, "flatten_backend() is the injected flatten seam");
    check(&router.egress_backend() == &egress, "egress_backend() is the injected egress seam");

    // And the DEFAULTED router names the process-wide net sub-pool rather than nothing (#1777,
    // ADR-0083 Q21): a host that injected none of them can still poll all four.
    fwd_router_t plain(g, tr::net::boot_epoch_t{1});
    check(&plain.link_source() == &tr::mem::net_source(),
          "a defaulted router names the net sub-pool for link state");
    check(&plain.rx_source() == &tr::mem::net_source(), "and for rx");
    check(&plain.flatten_backend() == &tr::mem::net_backend(), "and the net backend to flatten");
    check(&plain.egress_backend() == &tr::mem::net_backend(), "and to egress");

    const router_stats_t z = router.drop_stats();
    check(only_moved(router_stats_t{}, z, &router_stats_t::malformed_rx, 0),
          "a fresh router counts nothing at all");
}

// --- flatten: the cold bus-name rejection -------------------------------------------

/**
 * @brief A refused bus-name-rejection flatten counts exactly one `flatten_dropped`.
 *
 * The site `fwd_flatten_backend_test` proves is REACHED; here it must also be counted. The
 * frame is well-formed and its rejection is the ADR-0073 §3 answer, so nothing else on the
 * path has any reason to move — which makes the cross-check meaningful.
 *
 * @note Needs the bus module PRESENT. Under `kBusLinks = false` the router is told
 *       `tr::net::bus_of` is nullptr and mounts the bus as a point-to-point child, so there is
 *       no bus name to reject and the flatten seam is never asked. Its caller in `main` gates it.
 */
void test_flatten_refusal_is_counted() {
    std::printf("a refused bus-name-rejection flatten is counted as flatten_dropped:\n");
    graph_t g;
    arming_backend_t fb;
    fwd_router_t router(g, tr::net::boot_epoch_t{1}, {.flat = &fb});
    bus_link_impl_t bus;
    p2p_link_t alice;
    bus.peers.emplace_back("alice", &alice);
    rec_link_t in(/*ropes=*/true);
    (void)router.attach_link("net/ws-server/srv", bus);
    (void)router.attach_link("net/ws-client/in", in);

    const std::vector<std::byte> misroute =
        b_fwd(fwd_op_t::WRITE, b_path({"net", "ws-server", "srv", "sensor", "temp"}),
              b_path({"origin"}), {}, b_value_u32(0x0C0FFEE0u));

    const router_stats_t before = router.drop_stats();
    fb.arm();
    in.inject(as_rope(misroute, 4));
    const router_stats_t after = router.drop_stats();

    check(fb.refusals() > 0, "instrument: the flatten seam was ASKED and refused");
    check(in.sent.empty(), "and the frame was dropped (no reply)");
    check(only_moved(before, after, &router_stats_t::flatten_dropped, 1),
          "exactly one flatten_dropped, and no other counter moved");

    // The positive control: with memory back the SAME frame is answered, and NOTHING is
    // counted. This is the arm that fails if a bump ever migrates onto the success path.
    fb.disarm();
    in.inject(as_rope(misroute, 4));
    check(in.sent.size() == 1, "the same frame is answered once memory returns");
    check(only_moved(after, router.drop_stats(), &router_stats_t::flatten_dropped, 0),
          "and the served flatten counts NOTHING (failure path only)");
}

// --- arena: the terminus decode the rx source could not serve ------------------------

/**
 * @brief An rx source that cannot serve the terminus arena counts `arena_dropped`, not
 *        `malformed_rx`.
 *
 * The split is the #1503 Q3 ruling in its sharpest form: these two live behind ONE
 * `std::expected`, and telling them apart is the difference between "grow the node's rx
 * budget" and "a peer is sending garbage". `decode_into` documents
 * `TLV_NESTING_TOO_DEEP` as *"exceeds this receiver's decode resources"*, and that is the
 * discriminator the router reads.
 */
void test_arena_refusal_counts_apart_from_malformed() {
    std::printf("a terminus decode the rx source refuses counts arena_dropped:\n");
    graph_t g;
    (void)g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
    arming_source_t rx;
    fwd_router_t router(g, tr::net::boot_epoch_t{1}, {.rx = &rx});
    rec_link_t up;
    (void)router.attach_link("up", up);

    const std::vector<std::byte> write =
        b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"origin"}), {}, b_value_u32(0x1234u));

    // Baseline FIRST, un-armed: the frame is a good one, so if it did not resolve cleanly
    // here the armed run below would be measuring the wrong thing.
    const router_stats_t start = router.drop_stats();
    router.on_frame("up", write);
    check(only_moved(start, router.drop_stats(), &router_stats_t::malformed_rx, 0),
          "control: the well-formed frame counts nothing at all");

    const router_stats_t before = router.drop_stats();
    rx.arm();
    router.on_frame("up", write);
    const router_stats_t after = router.drop_stats();

    check(rx.refusals() > 0, "instrument: the rx source was ASKED and refused");
    check(only_moved(before, after, &router_stats_t::arena_dropped, 1),
          "exactly one arena_dropped — and malformed_rx did NOT move");

    rx.disarm();
    router.on_frame("up", write);
    check(only_moved(after, router.drop_stats(), &router_stats_t::arena_dropped, 0),
          "and the served decode counts nothing");
}

// --- malformed: the other side of that same split ------------------------------------

/**
 * @brief A frame this node cannot parse counts `malformed_rx`, and only that.
 *
 * ONE bucket by ruling (#1503 Q3): a bad envelope, a truncated frame and an unknown opcode
 * all read to an operator as the same symptom, and none of them is sized against. What must NOT
 * happen is any of them landing in a RESOURCE counter — a phantom `arena_dropped` would send
 * a deployment off growing a slab that was never short.
 */
void test_malformed_frames_land_in_one_bucket() {
    std::printf("two unrelated malformed shapes share the one malformed_rx bucket:\n");
    graph_t g;
    (void)g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
    fwd_router_t router(g, tr::net::boot_epoch_t{1});
    rec_link_t up;
    rec_link_t rope_up(/*ropes=*/true);
    (void)router.attach_link("up", up);
    (void)router.attach_link("rope", rope_up);

    // A FWD envelope with `.pl` cleared: a FWD body is a child list, never an opaque
    // payload, so the decode refuses it as FRAME_INVALID.
    std::vector<std::byte> body;
    append(body, tr::testing::fwd_op_child(static_cast<std::uint8_t>(fwd_op_t::WRITE)));
    append(body, b_path({"sink"}));
    append(body, b_path({"origin"}));
    const std::vector<std::byte> bad = tr::testing::fwd_envelope(body, /*structured=*/false);

    const router_stats_t before = router.drop_stats();
    router.on_frame("up", bad);
    const router_stats_t mid = router.drop_stats();
    check(only_moved(before, mid, &router_stats_t::malformed_rx, 1),
          "the unstructured envelope counts one malformed_rx and nothing else");

    // The ROPE tier's own malformed arm, at a completely different site: a well-formed FWD
    // with its last byte lopped off, delivered as a multi-link rope. `tlv_view_t::over`
    // refuses it. The point of the case is that a second, unrelated malformed site lands in
    // the SAME bucket rather than inventing a counter of its own.
    std::vector<std::byte> truncated =
        b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"origin"}), {}, b_value_u32(3));
    truncated.pop_back();
    rope_up.inject(as_rope(truncated, 3));
    check(only_moved(mid, router.drop_stats(), &router_stats_t::malformed_rx, 1),
          "and so does a truncated frame arriving on the rope tier");

    // The retired REPLY opcode (RFC-0030 §10.1): dropped by every receiving node, never
    // answered, and counted in the same bucket.
    const router_stats_t pre_retired = router.drop_stats();
    const std::size_t answered = up.sent.size();
    router.on_frame("up", tr::testing::b_fwd_raw_op(tr::graph::kRetiredReplyOp, b_path({"sink"}),
                                                    b_path({"origin"}), {}, b_value_u32(4)));
    check(only_moved(pre_retired, router.drop_stats(), &router_stats_t::malformed_rx, 1) &&
              up.sent.size() == answered,
          "and so does a frame with the retired REPLY op byte (3), unanswered");

    // The positive control: a GOOD frame of the same shape counts nothing.
    const router_stats_t after = router.drop_stats();
    router.on_frame("up", b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"origin"}), {},
                                b_value_u32(0x2222u)));
    check(only_moved(after, router.drop_stats(), &router_stats_t::malformed_rx, 0),
          "control: the well-formed twin counts nothing");
}

// --- the frames the router cannot route and answers to nobody (#3587) ------------------

/** @brief @ref bus_link_impl_t as a bus that delivers ropes, able to push a frame upward from
 *         any handle, one it cannot name included. */
struct rope_bus_t final : bus_link_impl_t {
    [[nodiscard]] bool delivers_ropes() const override { return true; }
    /** @brief Push @p frame up the peer rope receiver as peer @p index. */
    void inject(std::uint32_t index, tr::view::rope_t frame) {
        const tr::net::peer_handle_t peer{tr::wire::pair_t{.index = index, .generation = 1}};
        (void)peer_rx_.deliver_rope(peer, std::move(frame));
    }
};

/**
 * @brief The rope tier counts every frame it cannot route: once, in `malformed_rx`, with
 *        nothing answered or written and the link still served afterwards.
 */
void test_unroutable_ropes_are_counted() {
    std::printf("a rope the router cannot route is counted once and the link stays up:\n");
    graph_t g;
    const path_t sink = *path_t::parse("/sink");
    (void)g.register_vertex(sink, role_t::STORED_VALUE);
    fwd_router_t router(g, tr::net::boot_epoch_t{1});
    rec_link_t in(/*ropes=*/true);
    (void)router.attach_link("in", in);
    const std::vector<std::byte> write =
        b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"origin"}), {}, b_value_u32(1));

    // The good WRITE above with its last half, or all of it, in device memory.
    std::vector<std::byte> dev_bytes = write;
    const auto device_from = [&](std::size_t at) {
        tr::view::rope_t r = as_rope(std::span<const std::byte>(write).first(at), 1);
        r.append(tr::view::view_t::over(
            tr::view::borrow_device(std::span<std::byte>(dev_bytes).subspan(at))));
        return r;
    };
    const std::array<std::byte, 2> runt{std::byte{0x0F}, std::byte{0x40}};
    const auto dropped = [&](tr::view::rope_t frame, std::size_t by, const char* what) {
        const router_stats_t before = router.drop_stats();
        const std::size_t sent = in.sent.size();
        in.inject(std::move(frame));
        const router_stats_t after = router.drop_stats();
        check(only_moved(before, after, &router_stats_t::malformed_rx, by) &&
                  after.retired_rx == before.retired_rx,
              what);
        check(in.sent.size() == sent && !g.read(sink).has_value(), "  nothing answered or written");
    };
    dropped(device_from(write.size() / 2), 1, "a host link then a device link: one malformed_rx");
    dropped(device_from(0), 1, "a single device link: one malformed_rx");
    dropped(as_rope(runt, 2), 1, "a two-link rope shorter than a header: one malformed_rx");
    dropped(as_rope(runt, 1), 1, "the same runt in one host link: one malformed_rx");
    dropped(as_rope(b_value_u32(7), 2), 1, "an outer VALUE in two links: one malformed_rx");
    std::vector<std::byte> report;
    tr::wire::emit_tlv(report, type_t::ERROR, opt_t{.pl = true}, b_value_u32(0x30));
    dropped(as_rope(report, 2), 0, "a bare ERROR report: not counted, it is no lost work");

    const router_stats_t before = router.drop_stats();
    in.inject(as_rope(write, 2));
    check(in.sent.size() == 1 && g.read(sink).has_value(),
          "control: the link is still up, and the host twin is written and answered");
    check(only_moved(before, router.drop_stats(), &router_stats_t::malformed_rx, 0),
          "control: and counts nothing");
}

/** @brief A rope from a bus peer its link does not name is counted; a named peer's is served. */
void test_unnamed_bus_peer_is_counted() {
    std::printf("a rope from a bus peer the link does not name is counted:\n");
    graph_t g;
    (void)g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
    fwd_router_t router(g, tr::net::boot_epoch_t{1});
    rope_bus_t bus;
    p2p_link_t alice;
    bus.peers.emplace_back("alice", &alice);
    (void)router.attach_link("net/ws-server/srv", bus);
    const std::vector<std::byte> write =
        b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"origin"}), {}, b_value_u32(1));

    const router_stats_t before = router.drop_stats();
    bus.inject(1, as_rope(write, 2));
    const router_stats_t mid = router.drop_stats();
    check(only_moved(before, mid, &router_stats_t::malformed_rx, 1) && alice.received == 0,
          "an unnamed peer's frame counts one malformed_rx and reaches nobody");
    bus.inject(0, as_rope(write, 2));
    check(only_moved(mid, router.drop_stats(), &router_stats_t::malformed_rx, 0) &&
              alice.received == 1,
          "control: the named peer is answered and counts nothing");
}

/**
 * @brief A reply write whose rope-tier flatten the byte backend refuses is counted as
 *        `flatten_dropped`; served, it reaches the reply endpoint and, matching no pending
 *        request, counts `reply_unmatched`.
 */
void test_reply_flatten_is_counted() {
    std::printf("a refused reply-write flatten is counted as flatten_dropped:\n");
    graph_t g;
    arming_backend_t fb;
    fwd_router_t router(g, tr::net::boot_epoch_t{1}, {.flat = &fb});
    rec_link_t in(/*ropes=*/true);
    (void)router.attach_link("in", in);

    // A reply write addressed to a token this node never issued (RFC-0030 §8.3).
    const std::string token = tr::testing::reply_token(1, 0, 1);
    const std::array<std::string_view, 1> segs{token};
    const std::vector<std::byte> reply =
        tr::testing::b_fwd_reply(tr::testing::b_path(segs), tr::testing::b_error(0x0021));

    const router_stats_t before = router.drop_stats();
    fb.arm();
    in.inject(as_rope(reply, 2));
    const router_stats_t mid = router.drop_stats();
    check(fb.refusals() == 1,
          "instrument: the reply endpoint asked the flatten seam and was refused");
    check(only_moved(before, mid, &router_stats_t::flatten_dropped, 1),
          "exactly one flatten_dropped, and no other counter moved");
    fb.disarm();
    in.inject(as_rope(reply, 2));
    check(fb.draws() == 1 &&
              only_moved(mid, router.drop_stats(), &router_stats_t::reply_unmatched, 1),
          "control: served, it matches nothing and counts one reply_unmatched");
    check(in.sent.empty(), "and neither is ever answered");
}

// --- delivery: the remote fan-out iov table -------------------------------------------

/**
 * @brief The remote fan-out leg draws NOTHING from the graph's source, so
 *        `delivery_iov_dropped` has no refusal left to count.
 *
 * This case used to arm the control source and watch `deliver_remote`'s iov table (#981) be
 * refused while the write itself succeeded. Two maintainer-ruled changes retired that
 * premise, and the case went red from the first of them — invisibly, because `main()`
 * returned 0 until #1636:
 *
 *   - #873 phase 1 (09feda62) put the value channel on the ONE injected source, so an armed
 *     source now refuses the WRITE itself, by value, before any fan-out runs;
 *   - RFC-0028 slice 9 (2d5b10e0) deleted the per-delivery iov table: `deliver_remote` now
 *     hands the link three stack head spans plus the value (`transport_t::send(head, value,
 * lane)`).
 *
 * `delivery_iov_dropped` survives only on the unreachable head-overflow arm. What this case
 * pins instead is the property slice 9 bought: a subscribed write draws exactly as many
 * blocks as an unsubscribed one, and a write the source refuses delivers nothing and moves
 * no router counter — the refusal is the graph's, answered by value.
 */
void test_delivery_draws_nothing_from_the_source() {
    std::printf("the fan-out leg draws nothing from the graph source (RFC-0028 slice 9):\n");
    arming_source_t ctl;
    graph_t g(ctl);
    fwd_router_t router(g, tr::net::boot_epoch_t{1});
    rec_link_t client;
    (void)router.attach_link("client", client);

    const vertex_handle_t feed =
        g.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    const vertex_handle_t quiet =
        g.register_vertex(*path_t::parse("/sensor/quiet"), role_t::STORED_VALUE);
    router.on_frame("client", b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"client"}),
                                    b_field_subscribers_append(), b_subscriber({})));
    // Warm both vertices so a first-write setup draw cannot skew the comparison below.
    (void)g.write(feed, as_rope(b_value_u32(0x01010101u), 1));
    (void)g.write(quiet, as_rope(b_value_u32(0x01010101u), 1));
    client.sent.clear();  // discard the subscribe's reply and the warm-up delivery

    // The unsubscribed twin is the yardstick: what a write costs with no fan-out at all.
    const router_stats_t start = router.drop_stats();
    const int quiet_from = ctl.draws();
    check(g.write(quiet, as_rope(b_value_u32(0xA1A1A1A1u), 1)).has_value(),
          "yardstick: the unsubscribed write succeeds");
    const int unsubscribed = ctl.draws() - quiet_from;
    const int feed_from = ctl.draws();
    check(g.write(feed, as_rope(b_value_u32(0xA1A1A1A1u), 1)).has_value(),
          "the subscribed write succeeds");
    const int subscribed = ctl.draws() - feed_from;
    check(client.sent.size() == 1, "instrument: the subscription really delivers");
    check(subscribed == unsubscribed,
          "the delivery drew nothing from the source beyond the write's own blocks");
    check(only_moved(start, router.drop_stats(), &router_stats_t::delivery_iov_dropped, 0),
          "control: a delivered fan-out counts nothing");

    const router_stats_t before = router.drop_stats();
    const int refusals_before = ctl.refusals();
    client.sent.clear();
    ctl.arm();
    check(!g.write(feed, as_rope(b_value_u32(0xB2B2B2B2u), 1)).has_value(),
          "an armed source refuses the WRITE itself, by value (#873 phase 1)");
    const router_stats_t after = router.drop_stats();
    ctl.disarm();

    check(ctl.refusals() > refusals_before, "instrument: the source was ASKED and refused");
    check(client.sent.empty(), "and nothing went on the wire");
    check(only_moved(before, after, &router_stats_t::delivery_iov_dropped, 0),
          "no router counter moved — the refusal is the graph's, not the fan-out leg's");

    // The positive control: deliveries resume, still counting nothing.
    check(g.write(feed, as_rope(b_value_u32(0xC3C3C3C3u), 1)).has_value(), "the next write lands");
    check(client.sent.size() == 1, "and delivers once the source serves again");
    check(only_moved(after, router.drop_stats(), &router_stats_t::delivery_iov_dropped, 0),
          "counting nothing for the delivery that succeeded");
}

// --- terminus: rope growth on the receiving link's source -------------------------------

/** @brief The bytes stored at @p v (empty when it holds no value). */
std::vector<std::byte> stored(graph_t& g, vertex_handle_t v) {
    std::vector<std::byte> out;
    const auto r = g.read(v);
    if (!r || !*r) return out;
    for (const tr::view::view_t& l : (*r)->links()) {
        const std::span<const std::byte> b = l.bytes();
        out.insert(out.end(), b.begin(), b.end());
    }
    return out;
}

/**
 * @brief Terminus rope growth refuses instead of aborting, and the receiving link pays for it.
 *
 * A request split across more links than a rope holds inline needs chains for the lazy decode
 * the terminus walks: the walk's copy of the request, its body, each child. Those chains are
 * drawn from the receiving link's source. When that source is exhausted, the request is
 * dropped as one counted `assemble_dropped` and answered from the stack, and the link keeps
 * serving: the next request lands.
 */
void test_terminus_rope_growth_refused() {
    std::printf("terminus rope growth refuses, and draws from the receiving link's source:\n");
    graph_t g;
    const vertex_handle_t sink = g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
    arming_source_t rx;
    fwd_router_t router(g, tr::net::boot_epoch_t{1}, {.rx = &rx});
    rec_link_t up(/*ropes=*/true);
    (void)router.attach_link("rope", up);
    const auto write = [](std::uint32_t v) {
        return b_fwd(fwd_op_t::WRITE, b_path({"sink"}), b_path({"origin"}), {}, b_value_u32(v));
    };

    // Receiver pays. The same request split two ways: two links fit a rope's inline chain and
    // need no chain anywhere in the walk; six do not, and their chains must come from the
    // receiving link's source rather than a process-wide one.
    const router_stats_t start = router.drop_stats();
    int from = rx.draws();
    up.inject(as_rope(write(0x1111u), 2));
    const int two = rx.draws() - from;
    from = rx.draws();
    up.inject(as_rope(write(0x2222u), 6));
    const int six = rx.draws() - from;
    check(stored(g, sink) == b_value_u32(0x2222u), "control: the six-link request lands");
    check(six > two, "and its chains are drawn from the receiving link's source");
    check(only_moved(start, router.drop_stats(), &router_stats_t::assemble_dropped, 0),
          "counting nothing");

    // The same six-link request with that source exhausted: refused, counted, answered.
    const router_stats_t before = router.drop_stats();
    const int refused = rx.refusals();
    std::size_t replies = up.sent.size();
    rx.arm();
    up.inject(as_rope(write(0x3333u), 6));
    rx.disarm();
    const router_stats_t mid = router.drop_stats();
    check(rx.refusals() > refused, "instrument: the receiving link's source was asked and refused");
    check(stored(g, sink) == b_value_u32(0x2222u), "the refused request is not applied");
    check(only_moved(before, mid, &router_stats_t::assemble_dropped, 1),
          "exactly one assemble_dropped, and no other counter");
    check(up.sent.size() == replies + 1, "the requester is answered from the stack");

    // A frame whose own chain already sits on the receiving link's source, as a link that
    // reassembles on its own budget delivers it: copying it for the walk grows that chain
    // there, and the refusal is the same counted drop.
    tr::view::rope_t on_link = as_rope(write(0x4444u), 6, &rx);
    replies = up.sent.size();
    rx.arm();
    up.inject(std::move(on_link));
    rx.disarm();
    const router_stats_t late = router.drop_stats();
    check(stored(g, sink) == b_value_u32(0x2222u), "a frame on the link's own source is refused");
    check(only_moved(mid, late, &router_stats_t::assemble_dropped, 1),
          "counted as one assemble_dropped");
    check(up.sent.size() == replies + 1, "and answered from the stack");

    // The link is still up and serving.
    up.inject(as_rope(write(0x5555u), 6));
    check(stored(g, sink) == b_value_u32(0x5555u), "the link still serves: the next request lands");
    check(only_moved(late, router.drop_stats(), &router_stats_t::assemble_dropped, 0),
          "and counts nothing");
}

/** @brief A `VALUE` TLV of 48 bytes that leads with @p seq, so each request stores apart. */
std::vector<std::byte> b_value_48(std::uint32_t seq) {
    std::array<std::byte, 48> raw{};
    tr::detail::store_le(std::span<std::byte>(raw), seq, 4);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief The registered u16 code of a reply write's top-level `ERROR`, 0 if none. */
std::uint16_t reply_status(std::span<const std::byte> frame) {
    const tr::testing::reply_t r = tr::testing::read_reply(frame);
    return r.ok ? r.error.value_or(0) : 0;
}

/** @brief Whether @p t holds, anywhere below it, a `VALUE` carrying one pair (an identity). */
bool holds_identity(const tr::wire::tlv_t& t) {
    if (t.type == type_t::VALUE && t.payload.size() == tr::wire::kPairBytes) return true;
    return std::any_of(t.children.begin(), t.children.end(), holds_identity);
}

constexpr std::uint16_t kBackpressure = 0x0040;  // tr::flow::backpressure

/**
 * @brief Refuse a seam at EVERY draw a terminus request takes from it, one sweep step per
 *        draw: step k serves the first k draws and refuses every draw after them.
 *
 * The request is split into twelve links, so its 48-byte payload spans three or more of them.
 * Every step must end one of two ways, never both: the request is applied, no counter moves
 * and a requester that asked for a reply gets one that is not BACKPRESSURE (the refused draw
 * had a fallback, as a pinned value has its copy arm); or nothing is applied, exactly one
 * `assemble_dropped` is counted and the requester gets BACKPRESSURE (nothing at all with an
 * empty `src`). The process stays up at every step, the sweep refuses at least once with a
 * counted drop, and the link serves the next request afterwards.
 *
 * @param seam    The refusing seam: the receiving link's source or the flatten backend.
 * @param replies Whether the request asks for a reply (a non-empty `src`).
 * @param make    The request for sequence number `seq`.
 * @param landed  Whether the request for `seq` was applied.
 * @param ok_answer Whether an applied request's reply is the right one.
 */
template <class Seam, class Make, class Landed, class Answer>
void sweep_refusals(std::string_view arm, fwd_router_t& router, rec_link_t& up, Seam& seam,
                    bool replies, Make make, Landed landed, Answer ok_answer) {
    constexpr std::size_t kLinks = 12;
    const std::string name(arm);
    std::uint32_t seq = 1;
    const int from = seam.draws();
    up.sent.clear();
    up.inject(as_rope(make(seq), kLinks));
    const int whole = seam.draws() - from;
    check(landed(seq), name + ": control: the request lands when served whole");
    check(up.sent.size() == (replies ? 1u : 0u) && (!replies || ok_answer(up.sent.back())),
          name + ": control: and is answered as asked");
    check(whole >= 1, name + ": instrument: the request draws the seam");

    bool every_step_settles = true;
    int drops = 0;
    for (int k = 0; k < whole; ++k) {
        ++seq;
        const router_stats_t before = router.drop_stats();
        up.sent.clear();
        seam.serve_only(k);
        up.inject(as_rope(make(seq), kLinks));
        seam.disarm();
        const router_stats_t after = router.drop_stats();
        const bool lands = landed(seq);
        const bool dropped = only_moved(before, after, &router_stats_t::assemble_dropped, 1);
        const bool quiet = only_moved(before, after, &router_stats_t::assemble_dropped, 0);
        const bool answered = replies ? up.sent.size() == 1 &&
                                            (dropped ? reply_status(up.sent.back()) == kBackpressure
                                                     : ok_answer(up.sent.back()))
                                      : up.sent.empty();
        every_step_settles =
            every_step_settles && answered && ((lands && quiet) || (!lands && dropped));
        drops += dropped ? 1 : 0;
    }
    std::printf("  %s: %d draws per request, %d of %d refusal steps dropped\n", name.c_str(), whole,
                drops, whole);
    check(every_step_settles,
          name + ": every step is applied and answered, or dropped, counted and refused");
    check(drops > 0, name + ": and at least one step is a counted drop");
    ++seq;
    up.inject(as_rope(make(seq), kLinks));
    check(landed(seq), name + ": the link still serves the next request");
}

/** @brief The sweep on the receiving link's source, for a write answered with an ack. */
template <class Make, class Landed>
void sweep_rx_refusals(std::string_view arm, fwd_router_t& router, rec_link_t& up,
                       arming_source_t& rx, bool replies, Make make, Landed landed) {
    // An applied write is acknowledged, never with an ERROR.
    sweep_refusals(arm, router, up, rx, replies, make, landed,
                   [](std::span<const std::byte> f) { return reply_status(f) == 0; });
}

/** @brief The creation hook's state: the graph, and the parent the children land under. */
struct creator_t {
    graph_t* g = nullptr;
    int made = 0;
};

/** @brief A creation hook that registers the named child under `/dir`. */
tr::graph::result_t<void> create_child(void* ctx, vertex_handle_t, std::span<const std::byte>,
                                       std::string_view, const tr::view::rope_t&) {
    auto* c = static_cast<creator_t*>(ctx);
    const std::string path = "/dir/c" + std::to_string(c->made);
    (void)c->g->register_vertex(*path_t::parse(path), role_t::STORED_VALUE);
    return {};
}

/** @brief The k-th-draw sweep on each store arm: a pinned value, a lent field, a create. */
void test_terminus_refusal_at_every_draw() {
    std::printf("terminus refusal at every draw of the receiving link's source:\n");
    graph_t g;
    arming_source_t rx;
    fwd_router_t router(g, tr::net::boot_epoch_t{1}, {.rx = &rx});
    rec_link_t up(/*ropes=*/true);
    (void)router.attach_link("rope", up);

    // A value write the vertex shares: the payload is pinned as a subrope of the frame.
    const vertex_handle_t shared =
        g.register_vertex(*path_t::parse("/shared"), role_t::STORED_VALUE);
    check(g.set_policy(shared, {.share_hint = tr::graph::share_hint_t::SHARE}).has_value(),
          "(setup: /shared is declared SHARE)");
    sweep_rx_refusals(
        "pinned value write", router, up, rx, /*replies=*/true,
        [](std::uint32_t seq) {
            return b_fwd(fwd_op_t::WRITE, b_path({"shared"}), b_path({"origin"}), {},
                         b_value_48(seq));
        },
        [&](std::uint32_t seq) { return stored(g, shared) == b_value_48(seq); });

    // A field write: the payload is lent to the field surface as a subrope of the frame.
    const vertex_handle_t dev = g.register_vertex(*path_t::parse("/dev"), role_t::STORED_VALUE);
    std::vector<tr::graph::app_field_t> table;
    table.push_back(tr::graph::app_field_t{.name = "kp", .access = tr::graph::app_access_t::RW});
    check(g.set_policy(dev, {.app_fields = std::move(table)}).has_value(),
          "(setup: /dev declares :settings.app.kp)");
    std::vector<std::byte> names;
    for (const char* n : {"settings", "app", "kp"}) tr::wire::emit_name(names, n);
    std::vector<std::byte> selector;
    tr::wire::emit_tlv(selector, type_t::FIELD, opt_t{.pl = true}, names);
    tr::graph::field_path_t kp;
    for (const char* n : {"settings", "app", "kp"})
        (void)kp.steps.push_back(tr::graph::field_step_t{.name = n});
    sweep_rx_refusals(
        "lent field write", router, up, rx, /*replies=*/true,
        [&](std::uint32_t seq) {
            return b_fwd(fwd_op_t::WRITE, b_path({"dev"}), b_path({"origin"}), selector,
                         b_value_48(seq));
        },
        [&](std::uint32_t seq) {
            const auto r = g.read(dev, kp);
            if (!r || !*r) return false;
            std::vector<std::byte> got;
            for (const tr::view::view_t& l : (*r)->links())
                got.insert(got.end(), l.bytes().begin(), l.bytes().end());
            return got == b_value_48(seq);
        });

    // A write that creates its target through the parent's hook, each request a new child.
    // A build that binds kCreationHooks = false has no hook to install, so the arm is skipped.
    if (!tr::graph::kCreationHooks) {
        std::printf("  creating write: skipped (this build binds kCreationHooks = false)\n");
    } else {
        creator_t creator{.g = &g};
        const vertex_handle_t dir = g.register_vertex(*path_t::parse("/dir"), role_t::STORED_VALUE);
        check(g.set_creation_hook(dir, {&create_child, &creator}).has_value(),
              "(setup: /dir creates its children)");
        sweep_rx_refusals(
            "creating write", router, up, rx, /*replies=*/true,
            [&](std::uint32_t seq) {
                creator.made = static_cast<int>(seq);
                const std::string child = "c" + std::to_string(seq);
                return b_fwd(fwd_op_t::WRITE, b_path({"dir", child}), b_path({"origin"}), {},
                             b_value_48(seq));
            },
            [&](std::uint32_t seq) {
                const auto v = g.find(path_t::parse("/dir/c" + std::to_string(seq))->key());
                return v.has_value() && stored(g, *v) == b_value_48(seq);
            });
    }

    // An unacknowledged write (empty `src`): no reply either way, and a refusal still counts.
    sweep_rx_refusals(
        "unacknowledged write", router, up, rx, /*replies=*/false,
        [](std::uint32_t seq) {
            return b_fwd(fwd_op_t::WRITE, b_path({"shared"}), b_path({}), {}, b_value_48(seq));
        },
        [&](std::uint32_t seq) { return stored(g, shared) == b_value_48(seq); });
}

/**
 * @brief A remote subscribe whose reverse-direction list spans links, swept over the flatten
 *        backend: every refusal is either no edge and one counted drop, or the edge with an
 *        acknowledgement that carries its identity, never both.
 */
void test_subscribe_refusal_at_every_flatten() {
    std::printf("remote subscribe refusal at every flatten:\n");
    graph_t g;
    arming_backend_t flat;
    fwd_router_t router(g, tr::net::boot_epoch_t{1}, {.flat = &flat});
    rec_link_t up(/*ropes=*/true);
    (void)router.attach_link("rope", up);
    const vertex_handle_t sensor =
        g.register_vertex(*path_t::parse("/sensor"), role_t::STORED_VALUE);

    // The reverse list: two pair records, so it is wide enough to straddle the request's links.
    std::array<std::byte, 2 * tr::wire::kPathPairRecordBytes> records{};
    tr::wire::path_pair_store(std::span(records).subspan<0, tr::wire::kPathPairRecordBytes>(),
                              tr::wire::path_pair_t{.index = 3, .generation = 7});
    tr::wire::path_pair_store(
        std::span(records)
            .subspan<tr::wire::kPathPairRecordBytes, tr::wire::kPathPairRecordBytes>(),
        tr::wire::path_pair_t{.index = 4, .generation = 9});
    std::vector<std::byte> reverse;
    tr::wire::emit_tlv(reverse, type_t::PATH_REF_REVERSE, opt_t{}, records);

    // The installed edges, counted by what one write delivers back over the link.
    std::size_t edges = 0;
    std::uint32_t tick = 0;
    const auto deliveries = [&] {
        const std::size_t sent = up.sent.size();
        (void)g.write(sensor, as_rope(b_value_u32(++tick), 1));
        return up.sent.size() - sent;
    };
    sweep_refusals(
        "remote subscribe", router, up, flat, /*replies=*/true,
        [&](std::uint32_t seq) {
            std::vector<std::byte> tail = b_subscriber({});
            append(tail, reverse);
            // A return route of its own: one target has one entry.
            return b_fwd(fwd_op_t::WRITE, b_path({"sensor"}),
                         b_path({"origin", std::to_string(seq)}), b_field_subscribers_append(),
                         tail);
        },
        [&](std::uint32_t) {
            const std::vector<std::vector<std::byte>> replies = up.sent;  // keep the answer
            const std::size_t now = deliveries();
            up.sent = replies;
            const bool added = now == edges + 1;
            edges = now;
            return added;
        },
        [](std::span<const std::byte> f) {
            const auto dec = tr::wire::decode(f);
            return reply_status(f) == 0 && dec && holds_identity(*dec);
        });
}

}  // namespace

int main() {
    std::printf("fwd_router_t seam accessors + counted cold drops (#1503 step 3)\n\n");

    test_seam_accessors_report_the_injected_objects();
    std::printf("\n");
    if constexpr (kBusLinks) {
        test_flatten_refusal_is_counted();
    } else {
        // The bus-name rejection exists only with the bus module; a bus-closed build has no
        // such flatten site. Skipped and said so, rather than `bus`-labelling the whole target
        // and losing the five tier-blind cases from the configuration that ships without one.
        std::printf("bus-name rejection flatten: SKIPPED (kBusLinks = false)\n");
    }
    std::printf("\n");
    test_arena_refusal_counts_apart_from_malformed();
    std::printf("\n");
    test_malformed_frames_land_in_one_bucket();
    std::printf("\n");
    test_unroutable_ropes_are_counted();
    std::printf("\n");
    if constexpr (kBusLinks)
        test_unnamed_bus_peer_is_counted();
    else
        std::printf("unnamed bus peer: SKIPPED (kBusLinks = false)\n");
    std::printf("\n");
    test_reply_flatten_is_counted();
    std::printf("\n");
    test_delivery_draws_nothing_from_the_source();
    std::printf("\n");
    test_terminus_rope_growth_refused();
    std::printf("\n");
    test_terminus_refusal_at_every_draw();
    std::printf("\n");
    test_subscribe_refusal_at_every_flatten();
    std::printf("\n");

    return tr::testing::summary("router_drop_stats");
}
