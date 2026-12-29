/**
 * @file
 * @brief A PAIR hop takes no graph lock, and stays correct while vertices are being added.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * #1939 (RFC-0029 §13.2 S6): resolving `(index, generation)` is a bounds check, a slot load
 * and a generation compare over an append-only vertex index whose size is published
 * atomically (the ADR-0063 pattern), so the PAIR arm of a hop never waits on the graph's map
 * lock. Two cases, both driven at the wire seam through the production `fwd_router_t`:
 *
 * - **No lock.** The graph draws its tables from a source that can be told to BLOCK inside
 *   `try_alloc`. A registration is started on a second thread with the source armed, so it
 *   stops inside an allocation it makes under the unique map lock. While it is stopped, a
 *   PAIR-spelled WRITE through a point-to-point connection vertex must still forward. A hop
 *   that took the map lock, even shared, would wait for the registration and the case fails
 *   on its deadline.
 * - **Concurrent growth.** One thread registers vertices across many index chunks and
 *   directory regrowths while another drives PAIR hops; every hop forwards. Run under TSan
 *   (the `tsan` CI job builds every test with `-fsanitize=thread`), this is the data-race
 *   check of the lock-free index.
 * - **No mint of the successor's generation.** One thread retires and revives a vertex at the
 *   same path; another mints for its slot (`vertex_slot_at`, the forwarder's mint) the whole
 *   time. A revival does not bump, so a mint that read the bumped generation off a vertex
 *   still flagged registered would issue an element that validates against the NEXT tenant
 *   (#603). Every mint made entirely inside one `retire` call must therefore be the retiring
 *   tenant's generation or nothing. Since #2061 a retire clears the flag BEFORE the bump, so
 *   this holds lock-free too; what the case pins is that the mint's shared hold keeps it
 *   true if the bump ever moves first again (ADR-0062's order). Measured: it fails with the
 *   hold removed and the bump moved first, and passes with either one kept.
 * - **A same-named re-add is a new tenancy** (RFC-0029 §8.2 rule 1, #3569). The out child is
 *   removed and attached again under the same name over a connection vertex nobody retired.
 *   The PAIR minted before the removal must be refused `NOT_FOUND` back down the inbound link,
 *   the answer that sends the origin to the canonical route, and never reach the re-added
 *   link; an element minted after the re-add forwards (the control). Before `remove_child`
 *   restamped the vertex the old PAIR resolved to the new tenancy and forwarded.
 * - **No door mid-retire.** A NAME hop through a connection vertex whose `:acl` admits only
 *   `admin` is refused for `p0`. One thread retires and revives that vertex, rewriting its
 *   `:acl` before each retire; another sends `p0`'s WRITE through the mount the whole time. A
 *   retire clears the vertex's own ACEs while reverting it, and with nothing else bearing an
 *   `:acl` the graph is then open by default, so a door still flagged registered at that point
 *   would admit `p0`. A retire clears the whole subtree's registration flags FIRST, and the
 *   access check behind `graph_t::allows` tests the flag again after the gate (#2061), so a
 *   hop made entirely inside one `retire` call must never forward (#1940). Each half alone
 *   fails this case: without the reorder the recheck still sees the flag up (13 runs of 13),
 *   and without the recheck a hop that passed the test before the retire began reads the ACEs
 *   it cleared (3 runs of 13; that window is narrower). With both, 0 runs of 13.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/transport.hpp"
#include "pair_body.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using namespace std::chrono_literals;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::testing::check;
using tr::wire::opt_t;
using tr::wire::path_pair_t;
using tr::wire::type_t;
using bytes_t = std::vector<std::byte>;

/** @brief A heap source that, once armed, parks the next `try_alloc` until released. */
class parking_source_t final : public tr::mem::block_source_t {
   public:
    parking_source_t() noexcept : tr::mem::block_source_t("parking") {}
    /** @brief Serve from the heap; when armed, park first (once). */
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (armed_.exchange(false)) {
            std::unique_lock lk(m_);
            parked_ = true;
            cv_.notify_all();
            cv_.wait(lk, [this] { return released_; });
        }
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    /** @brief Return to the heap. */
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        tr::mem::heap_source().release(p, bytes, align);
    }
    /** @brief Park the next allocation. */
    void arm() { armed_.store(true); }
    /** @brief Wait up to @p d for an allocation to be parked. */
    bool wait_parked(std::chrono::milliseconds d) {
        std::unique_lock lk(m_);
        return cv_.wait_for(lk, d, [this] { return parked_; });
    }
    /** @brief Let the parked allocation (and every later one) through. */
    void release_all() {
        const std::lock_guard lk(m_);
        released_ = true;
        cv_.notify_all();
    }

   private:
    std::atomic<bool> armed_{false};
    std::mutex m_;
    std::condition_variable cv_;
    bool parked_ = false;
    bool released_ = false;
};

/** @brief A counting point-to-point link; the inbound one also injects frames. */
struct link_t : tr::net::transport_t {
    std::atomic<std::size_t> n{0}; /**< @brief Frames sent through this link. */
    void send(std::span<const std::byte> f) override {
        keep({&f, 1});
        n.fetch_add(1);
    }
    void send(std::span<const std::span<const std::byte>> parts) override {
        keep(parts);
        n.fetch_add(1);
    }
    /** @brief The last frame sent through this link, its parts joined. */
    bytes_t last() {
        const std::lock_guard lk(m_);
        return last_;
    }
    /** @brief Deliver @p frame as one this link received. */
    void inject(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }

   private:
    /** @brief Keep @p parts, joined, as the last frame. */
    void keep(std::span<const std::span<const std::byte>> parts) {
        const std::lock_guard lk(m_);
        last_.clear();
        for (const auto p : parts) last_.insert(last_.end(), p.begin(), p.end());
    }
    std::mutex m_;
    bytes_t last_;
};

/** @brief The error code of a FWD ERROR reply, 0 for any other frame. */
std::uint16_t error_code_of(std::span<const std::byte> frame) {
    const auto dec = tr::wire::decode(frame);
    if (!dec || dec->children.size() < 5) return 0;
    const auto& kind = dec->children[3].payload;
    if (kind.size() != 1 || std::to_integer<std::uint8_t>(kind[0]) !=
                                static_cast<std::uint8_t>(tr::graph::reply_kind_t::ERROR))
        return 0;
    const tr::wire::tlv_t& status = dec->children[4];
    if (status.type != type_t::STATUS || status.children.empty()) return 0;
    const tr::wire::tlv_t& err = status.children[0];
    if (err.type != type_t::ERROR || err.children.empty() || err.children[0].payload.size() < 2)
        return 0;
    const auto code = err.children[0].payload;
    return static_cast<std::uint16_t>(std::to_integer<std::uint16_t>(code[0]) |
                                      (std::to_integer<std::uint16_t>(code[1]) << 8));
}

/** @brief `tr::path::not_found`, the one answer every PAIR refusal carries (RFC-0029 §6). */
constexpr std::uint16_t kNotFound = 0x0020;

/** @brief A WRITE whose `dst` is the PAIR @p head followed by one NAME, from @p src. */
bytes_t pair_write(path_pair_t head, std::initializer_list<std::string_view> src = {}) {
    bytes_t body;
    tr::testing::emit_path_pair(body, head);
    (void)tr::wire::emit_path_segment(body, "leaf");
    bytes_t dst;
    tr::wire::emit_tlv(dst, type_t::PATH, opt_t{}, body);
    const std::byte b{0x5A};
    bytes_t value;
    tr::wire::emit_tlv(value, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return tr::testing::b_fwd(fwd_op_t::WRITE, dst, tr::testing::b_path(src), {}, value);
}

/** @brief A node: the out link's connection vertex, the out and in children, and the PAIR. */
struct node_t {
    explicit node_t(tr::mem::block_source_t& src) : g(src) {
        (void)g.register_vertex(path_t("/net/tcp/out"), role_t::STORED_VALUE);
        check(router.attach_link("net/tcp/out", out), "out mounted");
        check(router.attach_link("net/tcp/in", in), "in mounted");
        const auto v = g.find(path_t("/net/tcp/out").key());
        const auto slot = v ? g.vertex_slot(*v) : std::nullopt;
        check(slot.has_value(), "the out connection vertex has a slot");
        frame = pair_write(slot.value_or(path_pair_t{}));
    }
    ~node_t() {
        (void)router.remove_child("net/tcp/out");
        (void)router.remove_child("net/tcp/in");
    }
    graph_t g;
    fwd_router_t router{g};
    link_t out;
    link_t in;
    bytes_t frame;
};

/** @brief A PAIR hop completes while a registration holds the unique map lock. */
void hop_takes_no_lock() {
    std::printf("a PAIR hop forwards while a registration holds the map lock:\n");
    parking_source_t src;
    node_t n(src);
    // Park the next table allocation, and start a registration that will make one under the
    // unique map lock. A fresh vertex is one allocation at least, so the first one parks.
    src.arm();
    std::thread writer([&] {
        for (int i = 0; i < 64; ++i)
            (void)n.g.register_vertex(path_t("/grow/v" + std::to_string(i)), role_t::STORED_VALUE);
    });
    check(src.wait_parked(5s), "the registration parked inside an allocation");
    std::atomic<bool> done{false};
    std::thread hop([&] {
        n.in.inject(n.frame);
        done.store(true);
    });
    bool forwarded = false;
    for (int i = 0; i < 400 && !forwarded; ++i) {
        forwarded = done.load() && n.out.n.load() == 1;
        if (!forwarded) std::this_thread::sleep_for(5ms);
    }
    check(forwarded, "the PAIR hop forwarded without waiting for the registration");
    src.release_all();
    hop.join();
    writer.join();
}

/** @brief PAIR hops stay correct while the vertex index grows underneath them. */
void hops_during_growth() {
    std::printf("PAIR hops forward while vertices are added concurrently:\n");
    parking_source_t src;  // never armed: a plain heap source
    node_t n(src);
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        // 2000 vertices: 31 chunks of 64 slots and four directory regrowths.
        for (int i = 0; i < 2000; ++i)
            (void)n.g.register_vertex(path_t("/grow/v" + std::to_string(i)), role_t::STORED_VALUE);
        stop.store(true);
    });
    std::size_t sent = 0;
    while (!stop.load() || sent < 1000) {
        n.in.inject(n.frame);
        ++sent;
    }
    writer.join();
    check(n.out.n.load() == sent, "every PAIR hop forwarded during the growth");
    check(n.g.vertex_slot_count() > 2000, "the index grew past 2000 slots");
}

/** @brief A PAIR minted before a same-named re-add never reaches the re-added child. */
void readd_refuses_the_old_pair() {
    std::printf("a same-named re-add refuses the PAIR minted before it:\n");
    parking_source_t src;  // never armed: a plain heap source
    node_t n(src);
    const auto out_slot = [&n] {
        const auto v = n.g.find(path_t("/net/tcp/out").key());
        return v ? n.g.vertex_slot(*v) : std::nullopt;
    };
    const std::optional<path_pair_t> before = out_slot();
    check(before.has_value(), "the out connection vertex has a slot");
    const bytes_t old_frame = pair_write(before.value_or(path_pair_t{}), {"origin"});
    n.in.inject(old_frame);
    check(n.out.n.load() == 1, "the PAIR forwards while its tenancy lasts (the control)");

    check(n.router.remove_child("net/tcp/out"), "the out child is removed");
    check(n.router.attach_link("net/tcp/out", n.out),
          "and attached again under the same name, its connection vertex kept");
    const std::optional<path_pair_t> after = out_slot();
    check(
        after && before && after->index == before->index && after->generation != before->generation,
        "the vertex keeps its slot, and its generation moved");

    const std::size_t answers = n.in.n.load();
    n.in.inject(old_frame);
    check(n.out.n.load() == 1, "the old PAIR never reaches the re-added tenancy");
    check(n.in.n.load() == answers + 1 && error_code_of(n.in.last()) == kNotFound,
          "it is answered NOT_FOUND down the inbound link, so the origin goes canonical");

    n.in.inject(pair_write(after.value_or(path_pair_t{}), {"origin"}));
    check(n.out.n.load() == 2, "an element minted for the re-added tenancy forwards");
}

/** @brief A mint made inside a retire never carries the successor tenant's generation. */
void mint_never_carries_successor() {
    std::printf("a mint inside a retire never issues the next tenant's generation:\n");
    graph_t g;
    const path_t at("/churn/v");
    const auto first = g.vertex_slot(g.register_vertex(at, role_t::STORED_VALUE));
    check(first.has_value(), "the churned vertex registered with a slot");
    if (!first) return;
    const std::uint32_t index = first->index;
    // `seq` is odd while a `retire` call is in progress; `retiring` is the generation of the
    // tenant that call retires, published before `seq` turns odd.
    std::atomic<std::uint32_t> seq{0};
    std::atomic<std::uint32_t> retiring{0};
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> bad{0};
    std::atomic<std::size_t> inside{0};
    std::thread minter([&] {
        while (!stop.load(std::memory_order_acquire)) {
            const std::uint32_t s0 = seq.load(std::memory_order_acquire);
            const std::uint32_t g0 = retiring.load(std::memory_order_acquire);
            const auto e = g.vertex_slot_at(index);
            const std::uint32_t s1 = seq.load(std::memory_order_acquire);
            if (s0 != s1 || (s0 & 1u) == 0 || !e) continue;
            inside.fetch_add(1, std::memory_order_relaxed);
            if (e->generation != g0) bad.fetch_add(1, std::memory_order_relaxed);
        }
    });
    constexpr int kCycles = 20000;
    for (int i = 0; i < kCycles; ++i) {
        const auto h = g.find(at.key());
        if (!h) break;
        retiring.store(g.retire_generation(*h), std::memory_order_release);
        seq.fetch_add(1, std::memory_order_acq_rel);  // odd: a retire is in progress
        (void)g.retire(*h);
        seq.fetch_add(1, std::memory_order_acq_rel);  // even: it has returned
        (void)g.register_vertex(at, role_t::STORED_VALUE);
    }
    stop.store(true, std::memory_order_release);
    minter.join();
    std::printf("  (%zu mints landed inside a retire)\n", inside.load());
    check(bad.load() == 0, "no mint inside a retire carried the successor's generation");
}

/** @brief The test resolver (ADR-0018): the caller context IS the subject token. */
std::expected<void, tr::wire::err_t> caller_is_subject(void*, std::string_view c,
                                                       tr::mem::bytes_t& out, std::uint64_t&) {
    const auto* p = reinterpret_cast<const std::byte*>(c.data());
    return tr::testing::subject_into(out, std::vector<std::byte>(p, p + c.size()));
}

/** @brief An `:acl` that admits `admin` to everything and nobody else. */
bytes_t admin_only_acl() {
    const auto* p = reinterpret_cast<const std::byte*>("admin");
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::span<const std::byte>(p, 5),
        .access_mask = tr::graph::kAceRights,
        .expires_ns = 0,
    };
    return tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
}

/** @brief A `VALUE` TLV carrying one byte. */
bytes_t value_byte() {
    const std::byte b{0x5A};
    bytes_t out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, std::span<const std::byte>(&b, 1));
    return out;
}

/** @brief A hop made inside a retire never crosses the door with its ACEs already cleared. */
void no_door_mid_retire() {
    std::printf("a hop inside a retire never crosses a door whose ACEs are already gone:\n");
    graph_t g;
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {caller_is_subject, nullptr});
    fwd_router_t router{g};
    link_t out;
    const path_t at("/net/tcp/out");
    const path_t acl_at("/net/tcp/out:acl");
    const bytes_t acl = admin_only_acl();
    check(router.attach_link("net/tcp/out", out), "out mounted with its connection vertex");
    check(g.write(acl_at, tr::testing::make_value(acl)).has_value(), ":acl written");
    const bytes_t frame =
        tr::testing::b_fwd(fwd_op_t::WRITE, tr::testing::b_path({"net", "tcp", "out", "leaf"}),
                           tr::testing::b_path({}), {}, value_byte());
    router.on_frame("p0", frame);
    check(out.n.load() == 0, "p0 is refused at the door (the control)");
    // `seq` is odd while a `retire` call is in progress.
    std::atomic<std::uint32_t> seq{0};
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> bad{0};
    std::atomic<std::size_t> inside{0};
    std::thread sender([&] {
        while (!stop.load(std::memory_order_acquire)) {
            const std::uint32_t s0 = seq.load(std::memory_order_acquire);
            const std::size_t n0 = out.n.load(std::memory_order_acquire);
            router.on_frame("p0", frame);
            const std::size_t n1 = out.n.load(std::memory_order_acquire);
            const std::uint32_t s1 = seq.load(std::memory_order_acquire);
            if (s0 != s1 || (s0 & 1u) == 0) continue;
            inside.fetch_add(1, std::memory_order_relaxed);
            if (n1 != n0) bad.fetch_add(1, std::memory_order_relaxed);
        }
    });
    constexpr int kCycles = 20000;
    for (int i = 0; i < kCycles; ++i) {
        const auto h = g.find(at.key());
        if (!h) break;
        seq.fetch_add(1, std::memory_order_acq_rel);  // odd: a retire is in progress
        (void)g.retire(*h);
        seq.fetch_add(1, std::memory_order_acq_rel);  // even: it has returned
        (void)g.register_vertex(at, role_t::STORED_VALUE);
        (void)g.write(acl_at, tr::testing::make_value(acl));
    }
    stop.store(true, std::memory_order_release);
    sender.join();
    std::printf("  (%zu hops made inside a retire)\n", inside.load());
    check(bad.load() == 0, "no hop inside a retire crossed the door");
    (void)router.remove_child("net/tcp/out");
}

}  // namespace

int main() {
    hop_takes_no_lock();
    hops_during_growth();
    readd_refuses_the_old_pair();
    mint_never_carries_successor();
    no_door_mid_retire();
    return tr::testing::summary("pair_hop_lock_free");
}
