/**
 * @file
 * @brief #3282 — the zero-block local write: a `retention_t::NONE` vertex with only callback
 *        subscribers, written through one long-lived borrowed segment, draws nothing per write.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The pattern the graph module page documents: the caller borrows its own buffer once
 * (`view::borrow_const` over the graph's value source, one control block), then writes
 * `view_t::over(seg)` by handle per call. The relay delivers from the stack and keeps nothing,
 * so after setup the graph's injected source sees zero draws across `kWrites` writes, the
 * process-wide default value source is left holding nothing new and never passes its earlier
 * high-water mark, and every callback (the vertex's own and an ancestor's) sees every write. A
 * second case pins the caveat beside it: a retaining TARGET adopts the borrowed bytes by reference,
 * so the caller's buffer is what the target holds.
 */

#include <array>
#include <cstddef>
#include <cstdio>
#include <span>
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
 * @brief The caveat: a retaining TARGET adopts the borrowed bytes by reference, not by copy,
 *        so the caller must not reuse its buffer while the target holds the value.
 */
void test_retaining_target_references_borrowed_bytes() {
    std::printf("  a retaining TARGET holds the caller's bytes by reference\n");
    const std::vector<std::byte> buffer = value_tlv();
    tr::mem::borrowed_backend_t borrowed(tr::mem::heap_source(), tr::mem::mem_space_t::HOST);
    graph_t g;
    const vertex_handle_t v = g.register_vertex(path_t("/r/relay"), role_t::STORED_VALUE, {},
                                                {.retention = retention_t::NONE});
    (void)g.register_vertex(path_t("/r/keep"), role_t::STORED_VALUE);
    check(g.subscribe(path_t("/r/relay"), path_t("/r/keep")).has_value(),
          "a retaining target subscribes");
    const tr::view::segment_ptr_t seg = tr::view::borrow_const(buffer, borrowed);
    check(g.write(v, tr::view::view_t::over(seg)).has_value(), "the write lands");
    const auto held = g.read(path_t("/r/keep"));
    check(held.has_value() && (*held)->link_count() == 1, "the target retains one link");
    check(held.has_value() && (*held)->only().owner.get() == seg.get() &&
              (*held)->only().bytes().data() == buffer.data(),
          "... which is the caller's borrowed segment, not a copy");
}

}  // namespace

/** @brief Run the zero-block local write probes. */
int main() {
    std::printf("Zero-block local write (#3282):\n");
    test_zero_draws();
    test_retaining_target_references_borrowed_bytes();
    return tr::testing::summary("zero_block_write");
}
