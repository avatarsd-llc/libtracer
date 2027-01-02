/**
 * @file
 * @brief #3282, #3563 — the zero-block local write and the lent view: a `retention_t::NONE`
 *        vertex with only callback subscribers delivers a lent view by reference and draws
 *        nothing per write, and nothing a slot or a ring retains outlives the lender.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The pattern the graph module page documents: the caller lends its own buffer once (a
 * `view::lent_segment_t` it embeds, no draw at all, or `view::borrow_const` over the graph's
 * value source, one control block), then writes the lent view by handle per call. The relay
 * delivers from the stack and keeps nothing, so after setup the graph's injected source sees zero
 * draws across `kWrites` writes, the process-wide default value source is left holding nothing new
 * and never passes its earlier high-water mark, and every callback (the vertex's own and an
 * ancestor's) sees every write at the caller's own address.
 *
 * The one store rule (#3563): a RETAINING vertex never holds lent bytes. A lent view written to a
 * `STORED_VALUE` vertex, delivered into a retaining target, or into a STREAM target's ring is
 * copied once into one inline block from the graph's source, at every payload size the counted
 * rows cover (64 B, 1 KiB, 4 KiB, 16 KiB): one draw, one copy, and the caller may overwrite and
 * free its buffer the moment `write` returns. An OWNING view is retained by reference: one link
 * block, no copy. A lent descriptor that ends while a view of it is held is a checked-build
 * fault reported through the fault sink.
 */

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "libtracer/tracer.hpp"
#include "test_support.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::retention_t;
using tr::graph::role_t;
using tr::graph::vertex_handle_t;

using tr::testing::check;

/** @brief A pass-through block source that counts every block it serves. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    /** @brief Name it so a census can tell it apart from the process heap. */
    counting_source_t() noexcept : tr::mem::block_source_t("counting") {}

    std::size_t draws = 0;     /**< @brief Blocks served so far. */
    long long live_allocs = 0; /**< @brief Blocks not yet released. */

    /** @brief Serve from the process heap source, counting. */
    [[nodiscard]] void* try_alloc(std::size_t n, std::size_t align) noexcept override {
        void* const p = tr::mem::heap_source().try_alloc(n, align);
        if (p == nullptr) return nullptr;
        ++draws;
        ++live_allocs;
        return p;
    }
    /** @brief Release to the process heap source, counting. */
    void release(void* p, std::size_t n, std::size_t align) noexcept override {
        --live_allocs;
        tr::mem::heap_source().release(p, n, align);
    }
};

/** @brief Writes measured after setup: enough that a per-write draw cannot hide. */
constexpr std::size_t kWrites = 1000;

/** @brief A VALUE TLV over a four-byte payload, the bytes the caller keeps in its own buffer. */
std::vector<std::byte> value_tlv() {
    const std::array<std::byte, 4> payload{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{}, payload);
    return out;
}

/** @brief A VALUE TLV of exactly @p total bytes on the wire, its payload numbered. */
std::vector<std::byte> value_tlv_of(std::size_t total) {
    std::vector<std::byte> out;
    // The header widens with the length; shrink the payload until the whole TLV fits exactly.
    for (std::size_t payload = total; out.size() != total && payload > 0; --payload) {
        std::vector<std::byte> body(payload);
        for (std::size_t i = 0; i < payload; ++i) body[i] = std::byte(i * 7 + 3);
        out.clear();
        tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{}, body);
    }
    return out;
}

/** @brief The payload sizes the counted rows cover (#3563). */
constexpr std::array<std::size_t, 4> kSizes{64, 1024, 4096, 16384};

/** @brief Counts the deliveries a callback subscriber saw and the bytes it was shown. */
struct sink_t {
    std::size_t seen = 0;            /**< @brief Deliveries so far. */
    const std::byte* last = nullptr; /**< @brief Where the last delivery's bytes lived. */
    /** @brief The callback body. */
    void operator()(const tr::graph::value_t& v) {
        ++seen;
        last = v.link_count() == 1 ? v.only().bytes().data() : nullptr;
    }
};

/** @brief The pattern itself: zero draws per write after setup, every callback served. */
void test_zero_draws() {
    std::printf("  retention NONE + one borrowed segment + callback subscribers\n");
    const std::vector<std::byte> buffer = value_tlv();
    counting_source_t src;
    {
        // Declared before the graph: a value still referenced at teardown returns its control
        // block through it.
        tr::mem::borrowed_backend_t borrowed(src, tr::mem::mem_space_t::HOST);
        graph_t g(src);
        (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
        const vertex_handle_t v = g.register_vertex(path_t("/dev/relay"), role_t::STORED_VALUE, {},
                                                    {.retention = retention_t::NONE});
        sink_t own;
        sink_t above;
        const auto s_own = g.subscribe(path_t("/dev/relay"), own);
        const auto s_above = g.subscribe(path_t("/dev"), above);
        check(s_own.has_value() && s_above.has_value(), "both callbacks subscribe");

        const std::size_t before_borrow = src.draws;
        const tr::view::segment_ptr_t seg = tr::view::borrow_const(buffer, borrowed);
        check(seg && src.draws == before_borrow + 1,
              "the one borrow draws its control block from the graph's source");
        // One warm write outside the window, so any first-write lazy state lands before it.
        check(g.write(v, tr::view::view_t::over(seg)).has_value(), "the warm write lands");

        const std::size_t draws0 = src.draws;
        // The default source reports no draw count, only bytes: a write that drew and released
        // under an earlier high-water mark would not show here. The counting source above is
        // what pins zero draws; this half catches a block the writes left on the default.
        const tr::mem::source_stats_t default0 = tr::mem::value_source().stats();
        bool all_ok = true;
        for (std::size_t i = 0; i < kWrites; ++i)
            all_ok = g.write(v, tr::view::view_t::over(seg)).has_value() && all_ok;
        check(all_ok, "every write lands");
        std::printf("    %zu writes: %zu draws from the graph's source\n", kWrites,
                    src.draws - draws0);
        check(src.draws == draws0, "the writes draw nothing from the graph's source");
        const tr::mem::source_stats_t default1 = tr::mem::value_source().stats();
        check(default1.in_use == default0.in_use && default1.peak == default0.peak,
              "... and leave nothing held on the default value source");
        check(own.seen == kWrites + 1 && above.seen == kWrites + 1,
              "the vertex's own and the ancestor's callback see every write");
        check(own.last == buffer.data(), "the callback is shown the caller's own bytes");
        check(!g.read(path_t("/dev/relay")).has_value(), "the relay retains nothing");
    }
    check(src.live_allocs == 0, "graph destruction released every block it drew");
}

/**
 * @brief #3563 — a caller-embedded lent segment: a 16 B lent view written to a `retention_t::NONE`
 *        vertex with a callback subscriber makes 0 draws and 0 copies, setup included, and the
 *        callback sees the caller's own address.
 */
void test_lent_segment_zero_draws() {
    std::printf("  a lent_segment_t over 16 B: no control block, no draw, no copy\n");
    std::array<std::byte, 16> buffer{};
    for (std::size_t i = 0; i < buffer.size(); ++i) buffer[i] = std::byte(i);
    counting_source_t src;
    {
        graph_t g(src);
        const vertex_handle_t v = g.register_vertex(path_t("/lent/relay"), role_t::STORED_VALUE, {},
                                                    {.retention = retention_t::NONE});
        sink_t own;
        const auto sub = g.subscribe(path_t("/lent/relay"), own);
        check(sub.has_value(), "a callback subscribes");
        {
            tr::view::lent_segment_t warm(buffer);
            check(g.write(v, warm.view()).has_value(), "a warm write lands");
        }
        const std::size_t draws0 = src.draws;
        const tr::mem::source_stats_t default0 = tr::mem::value_source().stats();
        {
            tr::view::lent_segment_t lent(buffer);
            bool all_ok = true;
            for (std::size_t i = 0; i < kWrites; ++i)
                all_ok = g.write(v, lent.view()).has_value() && all_ok;
            check(all_ok, "every write lands");
        }
        std::printf("    %zu writes: %zu draws\n", kWrites, src.draws - draws0);
        check(src.draws == draws0, "0 draws from the graph's source, the descriptor included");
        const tr::mem::source_stats_t default1 = tr::mem::value_source().stats();
        check(default1.in_use == default0.in_use && default1.peak == default0.peak,
              "... and none from the default value source");
        check(own.seen == kWrites + 1 && own.last == buffer.data(),
              "0 copies: the callback is shown the caller's own address");
    }
    check(src.live_allocs == 0, "graph destruction released every block it drew");
}

/** @brief Where a retaining vertex's value lives, and whether its block is an inline copy. */
struct held_t {
    const std::byte* at = nullptr; /**< @brief The first byte of the retained value. */
    bool inline_copy = false;      /**< @brief The value's bytes live in its own block. */
    std::vector<std::byte> bytes;  /**< @brief The retained bytes, read back. */
};

/** @brief Read back @p p's retained value. */
held_t held_at(graph_t& g, const char* p) {
    held_t h;
    const auto r = g.read(path_t(p));
    if (!r.has_value() || (*r)->link_count() != 1) return h;
    h.at = (*r)->only().bytes().data();
    h.inline_copy = (*r)->is_inline();
    const std::span<const std::byte> b = (*r)->only().bytes();
    h.bytes.assign(b.begin(), b.end());
    return h;
}

/**
 * @brief #3563 — a lent view written to a `STORED_VALUE` vertex, delivered through an edge into a
 *        retaining target, or into a STREAM target's ring, is copied once: exactly 1 draw from
 *        the graph's source and 1 copy at every payload size, and the caller then overwrites and
 *        frees its buffer while `read` still returns the written bytes (the ASan leg checks the
 *        freed buffer is never read).
 */
void test_lent_into_retaining_vertex_copies_once() {
    std::printf("  a lent view into a retaining vertex: 1 draw, 1 copy, caller free after\n");
    for (const std::size_t n : kSizes) {
        counting_source_t src;
        {
            graph_t g(src);
            const vertex_handle_t stored =
                g.register_vertex(path_t("/c/stored"), role_t::STORED_VALUE);
            const vertex_handle_t relay = g.register_vertex(
                path_t("/c/relay"), role_t::STORED_VALUE, {}, {.retention = retention_t::NONE});
            (void)g.register_vertex(path_t("/c/keep"), role_t::STORED_VALUE);
            const vertex_handle_t ring = g.register_vertex(
                path_t("/c/ring_src"), role_t::STORED_VALUE, {}, {.retention = retention_t::NONE});
            const vertex_handle_t ring_rx = g.register_vertex(path_t("/c/ring"), role_t::STREAM);
            check(g.subscribe(path_t("/c/relay"), path_t("/c/keep")).has_value() &&
                      g.subscribe(path_t("/c/ring_src"), path_t("/c/ring")).has_value(),
                  "the retaining targets subscribe");
            const std::vector<std::byte> want = value_tlv_of(n);
            // Warm each leg once with an unrelated value, so lazy state lands outside the window.
            const std::vector<std::byte> warm = value_tlv_of(n);
            for (const vertex_handle_t h : {stored, relay, ring}) {
                tr::view::lent_segment_t w(warm);
                (void)g.write(h, w.view());
            }
            bool one_each = true;
            for (const vertex_handle_t h : {stored, relay, ring}) {
                auto buffer = std::make_unique<std::vector<std::byte>>(want);
                const std::size_t before = src.draws;
                {
                    tr::view::lent_segment_t lent(*buffer);
                    one_each = g.write(h, lent.view()).has_value() && one_each;
                }
                one_each = (src.draws - before == 1) && one_each;
                std::memset(buffer->data(), 0xEE, buffer->size());  // the caller reuses it ...
                buffer.reset();                                     // ... and frees it
            }
            check(one_each, "each leg: the write lands and draws exactly 1 block");
            const held_t s = held_at(g, "/c/stored");
            const held_t k = held_at(g, "/c/keep");
            check(s.inline_copy && s.bytes == want,
                  "STORED_VALUE: 1 inline copy, the written bytes");
            check(k.inline_copy && k.bytes == want,
                  "retaining target: 1 inline copy, the written bytes");
            std::array<tr::graph::value_ref_t, 1> entries;
            const auto got = g.history(ring_rx, entries);
            check(got.has_value() && *got == 1 && entries[0]->is_inline() &&
                      entries[0]->only().bytes().size() == want.size() &&
                      std::memcmp(entries[0]->only().bytes().data(), want.data(), want.size()) == 0,
                  "STREAM ring: the entry is 1 inline copy of the written bytes");
            std::printf("    %zu B: ok\n", n);
        }
        check(src.live_allocs == 0, "graph destruction released every block it drew");
    }
}

/**
 * @brief #3563 — an OWNING view written to a `STORED_VALUE` vertex is retained by reference:
 *        0 copies and 1 link-block draw from the graph's source, at every payload size.
 */
void test_owning_into_stored_shares() {
    std::printf("  an owning view into STORED_VALUE: 1 link block, 0 copies\n");
    for (const std::size_t n : kSizes) {
        counting_source_t src;
        {
            graph_t g(src);
            const vertex_handle_t v = g.register_vertex(path_t("/o/stored"), role_t::STORED_VALUE);
            const std::vector<std::byte> want = value_tlv_of(n);
            tr::view::segment_ptr_t seg = tr::view::heap_alloc(want.size());
            std::memcpy(seg->bytes.data(), want.data(), want.size());
            const std::byte* const at = seg->bytes.data();
            (void)g.write(v, tr::view::view_t::over(seg));  // warm
            const std::size_t before = src.draws;
            check(g.write(v, tr::view::view_t::over(seg)).has_value(), "the write lands");
            const held_t h = held_at(g, "/o/stored");
            check(src.draws - before == 1 && !h.inline_copy && h.at == at && h.bytes == want,
                  "1 draw (the link block) and 0 copies: the slot holds the writer's own bytes");
        }
        check(src.live_allocs == 0, "graph destruction released every block it drew");
    }
}

/**
 * @brief #3563 — the one copy-or-share rule on a LOCAL write, the rule a received frame takes
 *        too (op_resolve_view_test): an explicit `COPY` vertex copies owned bytes into one
 *        inline block, a `DEFAULT` vertex shares an owned multi-link rope on every build, and
 *        a `SHARE` vertex still copies a lent view. Each is exactly 1 draw at every size.
 */
void test_one_rule_on_local_writes() {
    std::printf("  one rule on a local write: COPY copies, DEFAULT shares a rope, lent copies\n");
    using tr::graph::share_hint_t;
    for (const std::size_t n : kSizes) {
        counting_source_t src;
        {
            graph_t g(src);
            const vertex_handle_t cpy = g.register_vertex(path_t("/r/copy"), role_t::STORED_VALUE,
                                                          {}, {.share_hint = share_hint_t::COPY});
            const vertex_handle_t def = g.register_vertex(path_t("/r/rope"), role_t::STORED_VALUE);
            const vertex_handle_t shr = g.register_vertex(path_t("/r/share"), role_t::STORED_VALUE,
                                                          {}, {.share_hint = share_hint_t::SHARE});
            const std::vector<std::byte> want = value_tlv_of(n);
            const std::size_t half = want.size() / 2;
            tr::view::segment_ptr_t whole = tr::view::heap_alloc(want.size());
            tr::view::segment_ptr_t head = tr::view::heap_alloc(half);
            tr::view::segment_ptr_t tail = tr::view::heap_alloc(want.size() - half);
            std::memcpy(whole->bytes.data(), want.data(), want.size());
            std::memcpy(head->bytes.data(), want.data(), half);
            std::memcpy(tail->bytes.data(), want.data() + half, want.size() - half);
            const auto rope = [&] {
                tr::view::rope_t r;
                r.append(tr::view::view_t::over(head));
                r.append(tr::view::view_t::over(tail));
                return r;
            };
            const auto lent_write = [&](vertex_handle_t v) {
                std::vector<std::byte> buffer(want);
                tr::view::lent_segment_t lent(buffer);
                return g.write(v, lent.view()).has_value();
            };
            (void)g.write(cpy, tr::view::view_t::over(whole));  // warm each leg once
            (void)g.write(def, rope());
            (void)lent_write(shr);

            std::size_t before = src.draws;
            check(g.write(cpy, tr::view::view_t::over(whole)).has_value(), "COPY: the write lands");
            const held_t c = held_at(g, "/r/copy");
            check(src.draws - before == 1 && c.inline_copy && c.at != whole->bytes.data() &&
                      c.bytes == want,
                  "COPY vertex, owned bytes: 1 draw, 1 inline copy");

            before = src.draws;
            check(g.write(def, rope()).has_value(), "DEFAULT: the write lands");
            const auto r = g.read(path_t("/r/rope"));
            check(src.draws - before == 1 && r.has_value() && (*r)->link_count() == 2 &&
                      !(*r)->is_inline() && (*r)->links()[0].bytes().data() == head->bytes.data() &&
                      (*r)->links()[1].bytes().data() == tail->bytes.data(),
                  "DEFAULT vertex, owned multi-link rope: 1 draw, shared, 0 copies");

            before = src.draws;
            check(lent_write(shr), "SHARE: the lent write lands");
            const held_t l = held_at(g, "/r/share");
            check(src.draws - before == 1 && l.inline_copy && l.bytes == want,
                  "SHARE vertex, lent view: 1 draw, 1 inline copy, outlives its lender");
            std::printf("    %zu B: ok\n", n);
        }
        check(src.live_allocs == 0, "graph destruction released every block it drew");
    }
}

/**
 * @brief #3563 — a LENT rope past the inline bound (`kUnstoredInline`, 8 links) through a
 *        `retention_t::NONE` vertex is delivered in a block of its own; a callback that keeps it
 *        (`value_ref_t::keep`) and a STREAM target each hold a copy, never the lender's bytes.
 *        The lenders end (a checked build aborts if any view of them is still held), the buffer
 *        is zeroed, and both read back the written bytes.
 */
void test_lent_rope_past_inline_bound_is_kept_as_a_copy() {
    std::printf("  a 9-link lent rope through a relay: the keeper and the ring hold copies\n");
    constexpr std::size_t kLinks = 9;
    for (const std::size_t n : kSizes) {
        counting_source_t src;
        {
            graph_t g(src);
            const vertex_handle_t relay = g.register_vertex(
                path_t("/k/relay"), role_t::STORED_VALUE, {}, {.retention = retention_t::NONE});
            const vertex_handle_t ring = g.register_vertex(path_t("/k/ring"), role_t::STREAM);
            tr::graph::value_ref_t kept;
            auto keeper = [&](const tr::graph::value_t& val) {
                kept = tr::graph::value_ref_t::keep(val);
            };
            check(g.subscribe(path_t("/k/relay"), path_t("/k/ring")).has_value() &&
                      g.subscribe(path_t("/k/relay"), keeper).has_value(),
                  "the keeper and the ring subscribe");
            const std::vector<std::byte> want = value_tlv_of(n);
            std::vector<std::byte> buffer(want);
            {
                std::vector<std::unique_ptr<tr::view::lent_segment_t>> lenders;
                tr::view::rope_t rope;
                for (std::size_t k = 0; k < kLinks; ++k) {
                    const std::size_t from = k * buffer.size() / kLinks;
                    const std::size_t to = (k + 1) * buffer.size() / kLinks;
                    lenders.push_back(std::make_unique<tr::view::lent_segment_t>(
                        std::span<const std::byte>(buffer).subspan(from, to - from)));
                    rope.append(lenders.back()->view());
                }
                check(rope.link_count() == kLinks, "the rope is past the inline bound");
                check(g.write(relay, std::move(rope)).has_value(), "the write lands");
            }  // every lender ends here
            std::memset(buffer.data(), 0xEE, buffer.size());
            const auto reads = [&](const tr::graph::value_t& val) {
                const tr::view::view_t flat = val.flatten();
                return flat.bytes().size() == want.size() &&
                       std::memcmp(flat.bytes().data(), want.data(), want.size()) == 0;
            };
            check(kept && reads(*kept), "the kept value is a copy: it reads the written bytes");
            std::array<tr::graph::value_ref_t, 1> entries;
            const auto got = g.history(ring, entries);
            check(got.has_value() && *got == 1 && reads(*entries[0]),
                  "the STREAM ring's entry is a copy: it reads the written bytes");
            kept = {};
            std::printf("    %zu B: ok\n", n);
        }
        check(src.live_allocs == 0, "graph destruction released every block it drew");
    }
}

/**
 * @brief #3563 — owned DEVICE bytes are retained by reference whatever the hint (the CPU does not
 *        copy them): under `COPY` the store and a keep share the device segment, one link block,
 *        no copy. A lent DEVICE link still cannot be retained.
 */
void test_owned_device_link_is_shared_under_copy() {
    std::printf("  an owned DEVICE link under COPY: shared, never copied\n");
    counting_source_t src;
    {
        tr::view::segment_ptr_t seg = tr::view::heap_alloc(64);
        seg->space = tr::mem::mem_space_t::DEVICE;
        const tr::view::view_t link = tr::view::view_t::over(seg);
        check(!tr::graph::value_t::copies(std::span(&link, 1), tr::graph::share_hint_t::COPY),
              "the rule shares an owned DEVICE link under COPY");
        const tr::graph::value_ref_t stored =
            tr::graph::value_ref_t::adopt(tr::graph::value_t::make_stored(
                std::span(&link, 1), tr::graph::share_hint_t::COPY, src));
        check(stored && !stored->is_inline() && stored->link_count() == 1 &&
                  stored->only().owner.get() == seg.get(),
              "the stored value references the device segment itself");
        const tr::graph::value_storage_t<1> relay{link, &src};
        const tr::graph::value_ref_t kept = tr::graph::value_ref_t::keep(relay.get(), src);
        check(kept && !kept->is_inline() && kept->only().owner.get() == seg.get(),
              "a keep shares the device segment too");
        std::array<std::byte, 16> lent_bytes{};
        const tr::view::view_t lent = tr::view::view_t::over(tr::view::borrow_device(lent_bytes));
        check(tr::graph::value_t::make_stored(std::span(&lent, 1), tr::graph::share_hint_t::COPY,
                                              src) == nullptr,
              "a lent DEVICE link still refuses");
    }
    check(src.live_allocs == 0, "every block drawn is returned");
}

/**
 * @brief #3563 — a store never adopts a relay's delivery block (it carries the relay's keep
 *        mark): a 9-link owned rope through a `NONE` relay into a `SHARE` target mints the
 *        target's own link block. Its cost is the one draw an adopt would have saved: 2 draws per
 *        write (the delivery block and the target's), and both share the writer's segments.
 */
void test_delivery_block_is_not_adopted() {
    std::printf("  a relay's 9-link delivery block is not adopted by a SHARE target\n");
    constexpr std::size_t kLinks = 9;
    constexpr std::size_t kPiece = 8;
    counting_source_t src;
    {
        graph_t g(src);
        const vertex_handle_t relay = g.register_vertex(path_t("/a/relay"), role_t::STORED_VALUE,
                                                        {}, {.retention = retention_t::NONE});
        (void)g.register_vertex(path_t("/a/keep"), role_t::STORED_VALUE, {},
                                {.share_hint = tr::graph::share_hint_t::SHARE});
        const tr::graph::value_t* seen = nullptr;
        auto watcher = [&](const tr::graph::value_t& val) { seen = &val; };
        check(g.subscribe(path_t("/a/relay"), path_t("/a/keep")).has_value() &&
                  g.subscribe(path_t("/a/relay"), watcher).has_value(),
              "the target and the watcher subscribe");
        const std::vector<std::byte> tlv = value_tlv_of(kLinks * kPiece);
        std::vector<tr::view::segment_ptr_t> blocks;
        tr::view::rope_t rope;
        for (std::size_t k = 0; k < kLinks; ++k) {
            blocks.push_back(tr::view::heap_alloc(kPiece));
            std::memcpy(blocks.back()->bytes.data(), tlv.data() + k * kPiece, kPiece);
            rope.append(tr::view::view_t::over(blocks.back()));
        }
        const std::size_t before = src.draws;
        check(g.write(relay, std::move(rope)).has_value(), "the write lands");
        check(src.draws - before == 2, "2 draws: the delivery block and the target's own block");
        const auto r = g.read(path_t("/a/keep"));
        check(r.has_value() && *r && r->get() != seen && !(*r)->keep_tests() &&
                  (*r)->link_count() == kLinks,
              "the target holds its own unmarked block, not the delivery block");
        bool shares = r.has_value() && *r;
        for (std::size_t k = 0; shares && k < kLinks; ++k)
            shares = (*r)->links()[k].owner.get() == blocks[k].get();
        check(shares, "the target's links reference the writer's segments (no copy)");
    }
    check(src.live_allocs == 0, "graph destruction released every block it drew");
}

/**
 * @brief #3563 — the SETTLED mark (`value_t::settled`): a block the store rule minted over
 *        owned HOST links that passed the class test is adopted as it is by a `DEFAULT` or
 *        `SHARE` target (0 draws, the same block), while a `COPY` target and a lent value still
 *        copy, and no block minted any other way carries the mark.
 */
void test_settled_mark() {
    std::printf("  the settled mark: adopted untested, never on a copy of the links\n");
    using tr::graph::share_hint_t;
    using tr::graph::value_ref_t;
    using tr::graph::value_t;
    for (const std::size_t n : kSizes) {
        counting_source_t src;
        {
            graph_t g(src);
            const vertex_handle_t v = g.register_vertex(path_t("/m/src"), role_t::STORED_VALUE);
            (void)g.register_vertex(path_t("/m/def"), role_t::STORED_VALUE);
            (void)g.register_vertex(path_t("/m/shr"), role_t::STORED_VALUE, {},
                                    {.share_hint = share_hint_t::SHARE});
            (void)g.register_vertex(path_t("/m/cpy"), role_t::STORED_VALUE, {},
                                    {.share_hint = share_hint_t::COPY});
            check(g.subscribe(path_t("/m/src"), path_t("/m/def")).has_value() &&
                      g.subscribe(path_t("/m/src"), path_t("/m/shr")).has_value() &&
                      g.subscribe(path_t("/m/src"), path_t("/m/cpy")).has_value(),
                  "the three targets subscribe");
            const std::vector<std::byte> want = value_tlv_of(n);
            tr::view::segment_ptr_t seg = tr::view::heap_alloc(want.size());
            std::memcpy(seg->bytes.data(), want.data(), want.size());
            (void)g.write(v, tr::view::view_t::over(seg));  // warm

            std::size_t before = src.draws;
            check(g.write(v, tr::view::view_t::over(seg)).has_value(), "the owned write lands");
            const auto s = g.read(path_t("/m/src"));
            const auto d = g.read(path_t("/m/def"));
            const auto h = g.read(path_t("/m/shr"));
            const auto c = g.read(path_t("/m/cpy"));
            check(s.has_value() && *s && (*s)->settled() && !(*s)->is_inline(),
                  "the source's block shares the writer's segment and is settled");
            check(d.has_value() && h.has_value() && d->get() == s->get() && h->get() == s->get(),
                  "DEFAULT and SHARE targets adopt the settled block itself");
            check(c.has_value() && *c && c->get() != s->get() && (*c)->is_inline() &&
                      (*c)->settled() && (*c)->only().bytes().data() != seg->bytes.data(),
                  "a COPY target still copies the settled block's bytes");
            check(src.draws - before == 2, "2 draws: the source's link block and the COPY copy");
            check(!(*s)->keep_tests(), "a settled block is not a delivery block");

            // A lent write: the source holds an inline copy; the lender's bytes go nowhere.
            std::vector<std::byte> buffer(want);
            {
                tr::view::lent_segment_t lent(buffer);
                check(g.write(v, lent.view()).has_value(), "the lent write lands");
                tr::view::rope_t r;
                r.append(lent.view());
                value_t* const raw = value_t::make(std::move(r), src);
                check(raw != nullptr && !raw->settled(), "a block over a lent link is not settled");
                (void)value_ref_t::adopt(raw);
            }
            std::fill(buffer.begin(), buffer.end(), std::byte{0});
            const auto ls = g.read(path_t("/m/src"));
            const auto ld = g.read(path_t("/m/def"));
            check(ls.has_value() && *ls && (*ls)->is_inline() && ld.has_value() &&
                      ld->get() == ls->get() && (*ls)->only().bytes().size() == want.size() &&
                      std::equal(want.begin(), want.end(), (*ls)->only().bytes().begin()),
                  "a lent value is copied once; its targets share the copy, not the lender");

            // No other way of minting a block marks it, whatever it links to.
            value_t* const again = value_t::make((*s)->links(), src);
            check(again != nullptr && !again->settled(),
                  "a block re-minted over a settled block's links is not settled");
            (void)value_ref_t::adopt(again);
            value_t* const del = value_t::make_delivered((*s)->links(), src, false);
            check(del != nullptr && !del->settled() && del->keep_tests(),
                  "a delivery block is not settled");
            (void)value_ref_t::adopt(del);
            const tr::graph::value_storage_t<1> stack{(*s)->links()};
            check(!stack.get().settled(), "a stack value is not settled");

            // A small window into a large segment: SHARE keeps it by reference, unmarked;
            // DEFAULT copies it, and the copy is settled.
            if (n >= 1024) {
                const tr::view::view_t window{seg, 0, 16};
                value_t* const shr =
                    value_t::make_stored(std::span(&window, 1), share_hint_t::SHARE, src);
                check(shr != nullptr && !shr->is_inline() && !shr->settled(),
                      "SHARE over a failing link shares it and leaves the block unmarked");
                (void)value_ref_t::adopt(shr);
                value_t* const def =
                    value_t::make_stored(std::span(&window, 1), share_hint_t::DEFAULT, src);
                check(def != nullptr && def->is_inline() && def->settled(),
                      "DEFAULT over the same link copies it, and the copy is settled");
                (void)value_ref_t::adopt(def);
            }
            std::printf("    %zu B: ok\n", n);
        }
        check(src.live_allocs == 0, "graph destruction released every block it drew");
    }
}

/**
 * @brief #3563 — two edges of the settled mark: a delivery block over a one-link rope that is
 *        an inline value's whole bytes adopts that value and writes nothing into its header,
 *        and a settled block reaching a target whose admission filter admits it unchanged is
 *        still adopted as it is, the filter reading the block itself.
 */
void test_settled_mark_edges() {
    std::printf("  the settled mark: an adopted inline value, a filtered target\n");
    using tr::graph::value_ref_t;
    using tr::graph::value_t;
    counting_source_t src;
    {
        const std::vector<std::byte> want = value_tlv_of(64);
        value_t* const inl = value_t::make_copy(want, src);
        check(inl != nullptr && inl->settled() && !inl->keep_tests(),
              "an inline value is born settled");
        tr::view::rope_t r;
        r.append(inl->only());
        value_t* const d = value_t::make_delivered(std::move(r), src, false);
        check(d == inl && d->settled() && !d->keep_tests(),
              "a delivery block over an inline value's whole bytes is that value, unmarked");
        (void)value_ref_t::adopt(d);
        (void)value_ref_t::adopt(inl);
    }
    check(src.live_allocs == 0, "the inline value was released");
    {
        graph_t g(src);
        const vertex_handle_t v = g.register_vertex(path_t("/f/src"), role_t::STORED_VALUE);
        std::size_t admitted = 0;
        const tr::graph::value_t* filtered = nullptr;
        tr::graph::handlers_t h;
        auto on_admit = [&](const tr::graph::value_t& val,
                            const tr::graph::write_ctx_t&) -> tr::graph::admission_t {
            ++admitted;
            filtered = &val;
            return std::nullopt;
        };
        h.on_admit = tr::graph::thunk(on_admit);
        (void)g.register_vertex(path_t("/f/dst"), role_t::STORED_VALUE, std::move(h));
        check(g.subscribe(path_t("/f/src"), path_t("/f/dst")).has_value(),
              "the filtered target subscribes");
        const std::vector<std::byte> want = value_tlv_of(64);
        tr::view::segment_ptr_t seg = tr::view::heap_alloc(want.size());
        std::memcpy(seg->bytes.data(), want.data(), want.size());
        (void)g.write(v, tr::view::view_t::over(seg));  // warm
        admitted = 0;
        const std::size_t before = src.draws;
        check(g.write(v, tr::view::view_t::over(seg)).has_value(), "the write lands");
        const auto s = g.read(path_t("/f/src"));
        const auto d = g.read(path_t("/f/dst"));
        check(s.has_value() && *s && (*s)->settled() && d.has_value() && d->get() == s->get(),
              "the filtered target adopts the settled block itself");
        check(admitted == 1 && filtered == s->get(), "the filter read that block, once");
        check(src.draws - before == 1, "1 draw: the source's link block, nothing for the target");
    }
    check(src.live_allocs == 0, "graph destruction released every block it drew");
}

/** @brief Run @p body in a child; true iff it died of SIGABRT. Its stderr goes to @p err. */
template <class Body>
bool aborts_with(Body body, std::string& err) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 2);
        close(fds[0]);
        body();
        _exit(0);  // not reached when the body aborts
    }
    close(fds[1]);
    char buf[512];
    for (ssize_t r; (r = read(fds[0], buf, sizeof buf)) > 0;)
        err.append(buf, static_cast<std::size_t>(r));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/**
 * @brief #3563 — a lent descriptor that ends while a view of it is still held is a checked-build
 *        fault, reported through the fault sink before the abort; one whose views are all gone
 *        ends quietly.
 */
void test_lent_outlived_is_a_fault() {
    std::printf("  a lent_segment_t ended under a held view is a checked-build fault\n");
#ifdef NDEBUG
    std::printf("    SKIP: a release build trusts the caller's contract\n");
#else
    std::array<std::byte, 8> buffer{};
    std::string err;
    const bool aborted = aborts_with(
        [&] {
            tr::view::view_t kept;
            {
                tr::view::lent_segment_t lent(buffer);
                kept = lent.view();
            }
        },
        err);
    check(aborted, "the descriptor's end aborts");
    check(err.find("lent segment ended with 1 references") != std::string::npos,
          "... after the fault sink names it");
    std::string quiet;
    check(!aborts_with(
              [&] {
                  tr::view::lent_segment_t lent(buffer);
                  const tr::view::view_t v = lent.view();
                  (void)v;
              },
              quiet),
          "a descriptor whose views are gone ends quietly");
#endif
}

}  // namespace

/** @brief Run the zero-block local write probes. */
int main() {
    std::printf("Zero-block local write and the lent view (#3282, #3563):\n");
    test_zero_draws();
    test_lent_segment_zero_draws();
    test_lent_into_retaining_vertex_copies_once();
    test_owning_into_stored_shares();
    test_one_rule_on_local_writes();
    test_lent_rope_past_inline_bound_is_kept_as_a_copy();
    test_owned_device_link_is_shared_under_copy();
    test_delivery_block_is_not_adopted();
    test_settled_mark();
    test_settled_mark_edges();
    test_lent_outlived_is_a_fault();
    return tr::testing::summary("zero_block_write");
}
