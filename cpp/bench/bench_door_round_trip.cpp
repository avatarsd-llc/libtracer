/**
 * @file
 * @brief One request round trip through a door: a host-API read of a remote vertex, the
 *        request out, the reply write back, the pending record ended (#1946).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Node A reads `/net/mem/b/v` through its door to B. The two links are synchronous, so the whole
 * round trip runs inside the read call: A's door mints the token and sends, B's terminus answers
 * with a reply write over the arrival link, and A's reply endpoint matches it to the pending
 * record and runs the sink. What one iteration costs is therefore the requester's door and
 * matching plus the responder's terminus, with no queue and no thread between them.
 *
 * Rows (`RESULT` / `RESULT_PMU`, batch-timed, best of the rounds the harness runs):
 *
 *   door-rt-read   <size>   a READ of a `<size>`-byte value, the value in the reply
 *   door-rt-write  <size>   an acknowledged WRITE of `<size>` bytes, the empty STATUS back
 *
 * at 64 B, 1 KiB, 4 KiB, 16 KiB and 64 KiB. Each point is checked before it is timed: the sink
 * must have run once with the value's size (read) or the empty STATUS (write), or the point is
 * not the one it names and the bench exits 1. A `NOTE rss_kib=` line gives the peak RSS after
 * the point.
 */

#include <sys/resource.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

#include "bench_common.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"

namespace {

using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::pending_outcome_t;
using tr::graph::pending_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

/** @brief A link that hands every frame straight to the far router, on this thread. */
class sync_link_t : public transport_t {
   public:
    fwd_router_t* far = nullptr; /**< @brief The router at the other end. */
    std::string_view as;         /**< @brief The name the far router mounts this link under. */
    void send(std::span<const std::byte> frame) override { far->on_frame(as, frame); }
    void send(std::span<const std::span<const std::byte>> iov) override {
        flat_.clear();
        for (const auto& s : iov) flat_.insert(flat_.end(), s.begin(), s.end());
        far->on_frame(as, flat_);
    }

   private:
    bytes_t flat_;
};

/** @brief What the sink saw: how many ends, and the last payload's size. */
struct got_t {
    std::size_t calls = 0;
    std::size_t bytes = 0;
    bool error = false;
};

void on_got(void* ctx, const pending_outcome_t& out) {
    auto* g = static_cast<got_t*>(ctx);
    ++g->calls;
    g->bytes = out.payload.total_length();
    g->error = out.error.has_value();
}

bytes_t value_tlv(std::size_t n) {
    bytes_t raw(n, std::byte{0x5A});
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief One refcounted segment holding @p b, as a one-link rope. */
tr::view::rope_t rope_of(const bytes_t& b) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(b.size());
    std::copy(b.begin(), b.end(), seg->bytes.data());
    tr::view::rope_t r;
    r.append(tr::view::view_t::over(std::move(seg)));
    return r;
}

long rss_kib() {
    rusage u{};
    (void)getrusage(RUSAGE_SELF, &u);
    return u.ru_maxrss;
}

/** @brief A and B joined by two synchronous links; B holds `/v`. */
struct pair_t {
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga, tr::net::boot_epoch_t{1}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{2}};
    sync_link_t a_to_b;
    sync_link_t b_to_a;
    tr::graph::vertex_handle_t v = gb.register_vertex(*path_t::parse("/v"), role_t::STORED_VALUE);
    pair_t() {
        a_to_b.far = &b;
        a_to_b.as = "net/mem/a";
        b_to_a.far = &a;
        b_to_a.as = "net/mem/b";
        (void)a.attach_link("net/mem/b", a_to_b);
        (void)b.attach_link("net/mem/a", b_to_a);
    }
};

int run_point(bool write, std::size_t size) {
    pair_t n;
    const bytes_t value = value_tlv(size);
    (void)n.gb.write(n.v, rope_of(value));
    const auto p = n.ga.make_path("/net/mem/b/v");
    if (!p) return 1;
    got_t got;
    pending_t rec{&on_got, &got};
    const auto once = [&] {
        if (write)
            (void)n.ga.write(*p, rope_of(value), rec);
        else
            (void)n.ga.read(*p, rec);
    };
    once();
    const bool ok = got.calls == 1 && !got.error && (write ? got.bytes == 4 : got.bytes >= size);
    if (!ok) {
        std::fprintf(stderr, "bench_door_round_trip: %s at %zu B is not the point it names\n",
                     write ? "write" : "read", size);
        return 1;
    }
    const char* mode = write ? "door-rt-write" : "door-rt-read";
    const bench::batch_timing_t t = bench::time_batches(once, 200'000'000);
    bench::emit_batch("libtracer", mode, size, 1, 1, t.ops_per_s, t.ops_per_s,
                      t.ops_per_s * static_cast<double>(size) / 1e6, t);
    std::printf("NOTE mode=%s size=%zu rss_kib=%ld\n", mode, size, rss_kib());
    return 0;
}

}  // namespace

int main() {
    bench::emit_clock_floor();  // the run's clock floor, ahead of its rows (#1804)
    constexpr std::size_t kSizes[] = {64U, 1024U, 4096U, 16384U, 65536U};
    for (const bool write : {false, true})
        for (const std::size_t size : kSizes)
            if (const int rc = run_point(write, size); rc != 0) return rc;
    return 0;
}
