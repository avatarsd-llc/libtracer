/**
 * @file
 * @brief #3714 — the real-time door path: a write below a door, and the match of the reply to
 *        an acknowledged one, take no allocation and no lock, and the steady write leaves on
 *        the chain the path object learned.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Node A writes `/net/mem/b/v` through its door to B. One acknowledged write binds the path
 * object's chain (RFC-0030 §8.7): element 0 is A's PAIR for the door, then B's PAIR for `v`.
 * From then on an unacknowledged write is sent on that chain, straight to the door's link.
 *
 * @section instrument What is counted
 *
 * - **Allocations:** a global `operator new` counter (every form replaced, on the
 *   `handler_write_alloc_test` precedent), and every plane of A's router (link, rx, flatten,
 *   egress) is a backend that draws through it, so a draw from any of them is counted too.
 * - **Locks:** `pthread_mutex_lock` and `pthread_mutex_trylock` interposed, per thread, on the
 *   `egress_lock_count_test` precedent. Under a sanitizer, whose runtime intercepts the same
 *   entry points, nothing is interposed and the lock half skips; the self-check in `main`
 *   skips it too wherever the interposer is not reached.
 * - **Copies:** A's link records where each gathered span points; the payload span must be the
 *   caller's own bytes, and A's link table must come from the stack (no draw, above).
 *
 * Windows: the steady unacknowledged write (the control loop's hop), the acknowledged write's
 * send, and the reply's arrival and match at A. B's side runs outside every window: it is the
 * responder's cost, not the requester's. Each window runs after a settle pass, so a one-off
 * (the pending index's first use) is not charged to the steady state.
 */

#include <dlfcn.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

/** @brief Global-new calls while @ref g_arm is set. */
std::size_t g_allocs = 0;
bool g_arm = false;
/** @brief Mutex acquisitions made by this thread through the interposed entry points. */
thread_local unsigned t_locks = 0;

void* counted(std::size_t n) {
    if (g_arm) ++g_allocs;
    return std::malloc(n == 0 ? 1 : n);
}

void* counted_aligned(std::size_t n, std::size_t align) {
    if (align <= alignof(std::max_align_t)) return counted(n);
    if (g_arm) ++g_allocs;
    const std::size_t rounded = ((n == 0 ? 1 : n) + align - 1) / align * align;
    return std::aligned_alloc(align, rounded);
}

}  // namespace

#if defined(__GLIBC__) && !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_ADDRESS__)
#define TR_LOCK_COUNT_INTERPOSED 1
extern "C" {
/** @brief Counting interposer for `pthread_mutex_lock`: the real call, plus a tally. */
int pthread_mutex_lock(pthread_mutex_t* m) noexcept {
    static auto real =
        reinterpret_cast<int (*)(pthread_mutex_t*)>(::dlsym(RTLD_NEXT, "pthread_mutex_lock"));
    ++t_locks;
    return real(m);
}
/** @brief Counting interposer for `pthread_mutex_trylock`: the real call, plus a tally. */
int pthread_mutex_trylock(pthread_mutex_t* m) noexcept {
    static auto real =
        reinterpret_cast<int (*)(pthread_mutex_t*)>(::dlsym(RTLD_NEXT, "pthread_mutex_trylock"));
    ++t_locks;
    return real(m);
}
/** @brief The shared locks too: `std::shared_mutex` is a `pthread_rwlock_t` on glibc, the
 *         host's `tr::shared_mutex_t`, which the graph's map lock is. */
#define TR_RWLOCK_INTERPOSER(name)                                                   \
    int name(pthread_rwlock_t* l) noexcept {                                         \
        static auto real =                                                           \
            reinterpret_cast<int (*)(pthread_rwlock_t*)>(::dlsym(RTLD_NEXT, #name)); \
        ++t_locks;                                                                   \
        return real(l);                                                              \
    }
TR_RWLOCK_INTERPOSER(pthread_rwlock_rdlock)
TR_RWLOCK_INTERPOSER(pthread_rwlock_wrlock)
TR_RWLOCK_INTERPOSER(pthread_rwlock_tryrdlock)
TR_RWLOCK_INTERPOSER(pthread_rwlock_trywrlock)
#undef TR_RWLOCK_INTERPOSER
}
#endif

void* operator new(std::size_t n) {
    void* const p = counted(n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t n) {
    void* const p = counted(n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return counted(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return counted(n); }
void* operator new(std::size_t n, std::align_val_t a) {
    void* const p = counted_aligned(n, static_cast<std::size_t>(a));
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void* operator new[](std::size_t n, std::align_val_t a) { return operator new(n, a); }
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_aligned(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
    return counted_aligned(n, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {

using tr::graph::graph_t;
using tr::graph::path_object_t;
using tr::graph::path_t;
using tr::graph::pending_outcome_t;
using tr::graph::pending_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::testing::check;
using tr::wire::opt_t;
using tr::wire::type_t;

/** @brief Writes per counted window. */
constexpr std::size_t kWrites = 64;

/** @brief A plane of A's router that draws through the counted global `operator new`. */
struct counted_backend_t : tr::mem::mem_backend_t {
    counted_backend_t() : mem_backend_t("counted") {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        return ::operator new(bytes, std::align_val_t(align), std::nothrow);
    }
    void release(void* p, std::size_t, std::size_t align) noexcept override {
        ::operator delete(p, std::align_val_t(align));
    }
};

/**
 * @brief A's link to B: it delivers owning frames up (ropes), and keeps the last frame sent in
 *        a fixed buffer, so recording a send allocates nothing.
 */
class rt_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        const std::span<const std::byte> one[1] = {frame};
        send(std::span<const std::span<const std::byte>>(one));
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        ++sends;
        len = 0;
        last_span = iov.empty() ? nullptr : iov.back().data();
        for (const std::span<const std::byte>& s : iov) {
            if (len + s.size() > buf.size()) return;
            if (!s.empty()) std::memcpy(buf.data() + len, s.data(), s.size());
            len += s.size();
        }
    }
    [[nodiscard]] bool delivers_ropes() const override { return true; }
    /** @brief A frame arriving from B, handed up as the link's receiver would. */
    void arrive(tr::view::view_t frame) { rx_.deliver(std::move(frame)); }
    /** @brief The last frame sent, as bytes. */
    [[nodiscard]] std::vector<std::byte> last() const { return {buf.begin(), buf.begin() + len}; }

    std::size_t sends = 0;
    const std::byte* last_span = nullptr; /**< @brief Where the last gathered span pointed. */

   private:
    std::array<std::byte, 4096> buf{};
    std::size_t len = 0;
};

/** @brief B's link to A: it queues B's replies for the test to carry. */
class queue_link_t : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        q.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte>& f = q.emplace_back();
        for (const auto& s : iov) f.insert(f.end(), s.begin(), s.end());
    }
    std::vector<std::vector<std::byte>> q;
};

/** @brief What the record's sink saw; it copies nothing, so it allocates nothing. */
struct got_t {
    int calls = 0;
    bool acked = false;
};

void on_got(void* ctx, const pending_outcome_t& out) {
    auto* g = static_cast<got_t*>(ctx);
    ++g->calls;
    g->acked = !out.error && out.payload.total_length() == 4;  // the empty STATUS
}

/** @brief A `VALUE` TLV of @p n bytes. */
std::vector<std::byte> value_tlv(std::size_t n) {
    const std::vector<std::byte> raw(n, std::byte{0x5A});
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief The allocations and locks @p op takes on this thread. */
template <class F>
std::pair<std::size_t, unsigned> counts_in(F&& op) {
    const unsigned locks = t_locks;
    g_allocs = 0;
    g_arm = true;
    op();
    g_arm = false;
    return {g_allocs, t_locks - locks};
}

/** @brief A and B; A's router draws every plane through the counter. */
struct pair_t {
    counted_backend_t planes;
    graph_t ga;
    graph_t gb;
    fwd_router_t a{ga,
                   tr::net::boot_epoch_t{1},
                   {.link_src = &planes, .rx = &planes, .flat = &planes, .egress = &planes}};
    fwd_router_t b{gb, tr::net::boot_epoch_t{2}};
    rt_link_t a_to_b;
    queue_link_t b_to_a;
    tr::graph::vertex_handle_t v = gb.register_vertex(*path_t::parse("/v"), role_t::STORED_VALUE);

    pair_t() {
        (void)a.attach_link("net/mem/b", a_to_b);
        (void)b.attach_link("net/mem/a", b_to_a);
    }
    /** @brief Carry A's last frame to B, and B's answer, if any, back into a view for A. */
    std::optional<tr::view::view_t> through_b() {
        const std::vector<std::byte> f = a_to_b.last();
        b.on_frame("net/mem/a", f);
        if (b_to_a.q.empty()) return std::nullopt;
        std::optional<tr::view::view_t> r = tr::view::over_bytes(b_to_a.q.back());
        b_to_a.q.clear();
        return r;
    }
};

void steady_write(bool lock_counts) {
    std::printf("a write below a door, on a learned chain: no allocation, no lock, no copy\n");
    pair_t n;
    const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
    const std::vector<std::byte> value = value_tlv(64);
    const tr::view::rope_t val{tr::testing::make_value(value)};
    const std::byte* const payload = val.links()[0].bytes().data();

    // One acknowledged write binds the chain.
    got_t got;
    pending_t rec{&on_got, &got};
    check(n.ga.write(p, val, rec).value_or(false),
          "  the acknowledged write went through the door");
    std::optional<tr::view::view_t> reply = n.through_b();
    check(reply.has_value(), "  B answered it");
    if (reply) n.a_to_b.arrive(std::move(*reply));
    check(got.calls == 1 && got.acked && !rec.armed(), "  ... and the ack matched, once");
    std::array<std::byte, tr::graph::kPathChainCapacity> chain{};
    const std::size_t len = p.chain(chain);
    check(len == 2 * tr::wire::kPathPairRecordBytes,
          "  the chain is learned: the door, then B's v");

    // The steady write, settled once, then counted.
    check(n.ga.write(p, val).has_value(), "  an unacknowledged write is sent");
    const std::size_t before = n.a_to_b.sends;
    const auto [allocs, locks] = counts_in([&] {
        for (std::size_t i = 0; i < kWrites; ++i) (void)n.ga.write(p, val);
    });
    check(n.a_to_b.sends == before + kWrites, "  every write reached the door's link");
    check(allocs == 0, "  no allocation, from the heap or any plane");
    if (lock_counts) check(locks == 0, "  no lock");
    check(n.a_to_b.last_span == payload, "  the link is handed the caller's own payload bytes");
    const auto sent = tr::wire::decode(n.a_to_b.last());
    const std::span<const std::byte> tail = std::span<const std::byte>(chain).subspan(
        tr::wire::kPathPairRecordBytes, len - tr::wire::kPathPairRecordBytes);
    // Read off the bytes, as a hop reads them: the FWD header, the op VALUE, then `dst`'s PATH
    // header and body (the host tree decoder reads a PATH body as NAME records, which a PAIR is
    // not).
    const std::vector<std::byte> f = n.a_to_b.last();
    constexpr std::size_t kDst = 9;  // FWD header 4 + op VALUE 5
    const bool on_chain =
        f.size() > kDst + 4 + tail.size() && f[kDst] == std::byte{0x06} &&
        tr::detail::load_le<std::uint16_t>(std::span(f).subspan(kDst + 2, 2)) == tail.size() &&
        std::ranges::equal(std::span(f).subspan(kDst + 4, tail.size()), tail);
    check(on_chain, "  dst is the chain past element 0: B's PAIR, not the names");
    check(sent && sent->children[2].type == type_t::PATH && sent->children[2].payload.empty(),
          "  src is empty: no reply is asked for");
    (void)n.through_b();
    const auto stored = n.gb.read(n.v);
    check(stored && *stored && (*stored)->link_count() == 1 &&
              (*stored)->only().bytes().size() == value.size(),
          "  B applied the chain-spelled write");
}

void reply_match(bool lock_counts) {
    std::printf("an acknowledged write's send and its reply's match: no allocation, no lock\n");
    pair_t n;
    const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
    const tr::view::rope_t val{tr::testing::make_value(value_tlv(64))};
    got_t got;
    pending_t rec{&on_got, &got};
    const auto round = [&](bool counted) {
        std::pair<std::size_t, unsigned> sent{};
        if (counted)
            sent = counts_in([&] { (void)n.ga.write(p, val, rec); });
        else
            (void)n.ga.write(p, val, rec);
        std::optional<tr::view::view_t> reply = n.through_b();
        if (!reply) return std::make_pair(sent, std::pair<std::size_t, unsigned>{~0u, ~0u});
        if (!counted) {
            n.a_to_b.arrive(std::move(*reply));
            return std::make_pair(sent, sent);
        }
        return std::make_pair(sent, counts_in([&] { n.a_to_b.arrive(std::move(*reply)); }));
    };
    (void)round(false);  // settle: the index's first use, the chain's first learn
    check(got.calls == 1 && got.acked, "  the settling round was acknowledged");
    const auto [send, match] = round(true);
    check(got.calls == 2 && got.acked && !rec.armed(), "  the counted round was acknowledged");
    check(send.first == 0, "  the send allocates nothing");
    check(match.first == 0, "  the match allocates nothing");
    if (lock_counts) {
        check(send.second == 0, "  the send takes no lock");
        check(match.second == 0, "  the match takes no lock");
    }
}

/**
 * @brief #1946's re-teach: a stream of unacknowledged writes, never answered, cannot see the far
 * side re-route. Its writes are dropped there until the application's next acknowledged request,
 * whose reply replaces the chain; then the stream delivers again.
 */
void stream_rebinds() {
    std::printf("an unacknowledged stream re-binds on the next acknowledged request\n");
    pair_t n;
    const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
    const tr::view::rope_t val{tr::testing::make_value(value_tlv(8))};
    got_t got;
    pending_t rec{&on_got, &got};
    const auto ack = [&] {
        (void)n.ga.write(p, val, rec);
        if (std::optional<tr::view::view_t> reply = n.through_b())
            n.a_to_b.arrive(std::move(*reply));
    };
    const auto applied = [&] {
        const auto stored = n.gb.read(n.v);
        return stored && *stored;
    };
    ack();
    std::array<std::byte, tr::graph::kPathChainCapacity> before{};
    const std::size_t before_len = p.chain(before);
    check(got.calls == 1 && before_len != 0, "  one acknowledged write binds the chain");
    // B re-routes: `/v` is retired and made again, so the PAIR the chain holds is stale.
    check(n.gb.retire(n.v).has_value(), "  (B retires /v)");
    n.v = n.gb.register_vertex(*path_t::parse("/v"), role_t::STORED_VALUE);
    check(n.ga.write(p, val).has_value(), "  an unacknowledged write is still sent");
    (void)n.through_b();
    check(!applied() && n.b_to_a.q.empty(), "  ... on the stale chain: B drops it, says nothing");
    ack();
    std::array<std::byte, tr::graph::kPathChainCapacity> after{};
    const std::size_t after_len = p.chain(after);
    check(got.calls == 2 && got.acked, "  the acknowledged request went canonical and was applied");
    check(after_len == before_len && !std::ranges::equal(std::span(after).first(after_len),
                                                         std::span(before).first(before_len)),
          "  its reply replaced the chain");
    const std::vector<std::byte> streamed = value_tlv(16);
    check(n.ga.write(p, tr::view::rope_t{tr::testing::make_value(streamed)}).has_value(),
          "  the stream goes on");
    (void)n.through_b();
    const auto stored = n.gb.read(n.v);
    check(stored && *stored && (*stored)->link_count() == 1 &&
              (*stored)->only().bytes().size() == streamed.size(),
          "  ... on the new chain, and B applies it again");
}

/** @brief The stale-chain fallback, counted: a chain whose door PAIR no longer names the door is
 *         dropped by the write that finds it, and that write goes canonical, with no allocation
 *         and no lock (the one after it, with no chain, walks the graph first). */
void stale_chain_falls_back(bool lock_counts) {
    std::printf("a stale chain falls back to the canonical hop: no allocation, no lock\n");
    pair_t n;
    const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
    const tr::view::rope_t val{tr::testing::make_value(value_tlv(64))};
    got_t got;
    pending_t rec{&on_got, &got};
    (void)n.ga.write(p, val, rec);
    if (std::optional<tr::view::view_t> reply = n.through_b()) n.a_to_b.arrive(std::move(*reply));
    std::array<std::byte, tr::graph::kPathChainCapacity> chain{};
    const std::size_t len = p.chain(chain);
    check(len == 2 * tr::wire::kPathPairRecordBytes, "  the chain is learned");
    // Element 0 one generation on: the door it names is not the door's tenancy.
    auto e0 = *tr::wire::path_pair_at(std::span<const std::byte>(chain).first(len), 0);
    ++e0.generation;
    tr::wire::path_pair_store(std::span<std::byte>(chain).first<tr::wire::kPathPairRecordBytes>(),
                              e0);
    check(p.learn(std::span<const std::byte>(chain).first(len)), "  (a stale chain is held)");
    const std::size_t before = n.a_to_b.sends;
    const auto [allocs, locks] = counts_in([&] { (void)n.ga.write(p, val); });
    check(n.a_to_b.sends == before + 1, "  the write was sent");
    check(allocs == 0, "  no allocation");
    if (lock_counts) check(locks == 0, "  no lock");
    std::array<std::byte, tr::graph::kPathChainCapacity> now{};
    check(p.chain(now) == 0, "  the stale chain is dropped");
    const std::vector<std::byte> f = n.a_to_b.last();
    constexpr std::size_t kDst = 9;
    check(f.size() > kDst + 4 && f[kDst + 4] != std::byte{0x00},
          "  dst is canonical: a NAME, not a PAIR");
    (void)n.through_b();
    const auto stored = n.gb.read(n.v);
    check(stored && *stored, "  B applied it");
}

/** @brief The wide forms draw exactly one block each, from egress: a payload of more links than
 *         the stack table holds draws the link table, and a head past the stack's 96 bytes (a
 *         long selector) draws a head-sized segment. */
void wide_forms() {
    std::printf("the wide forms draw one block each\n");
    pair_t n;
    const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
    const std::vector<std::byte> value = value_tlv(64);
    tr::view::rope_t seven;
    for (int i = 0; i < 7; ++i)
        seven.append(tr::testing::make_value(std::span(value).subspan(i * 8, 8)));
    (void)n.ga.write(p, seven);  // settle
    const auto [links, l_locks] = counts_in([&] { (void)n.ga.write(p, seven); });
    check(links == 1, "  a payload of seven links: one block, the link table");
    const std::string step(40, 'a');
    const auto long_sel = path_t::parse("/x:" + step + "." + step + "." + step);
    check(long_sel.has_value(), "  (a 122-byte selector parses)");
    const tr::view::rope_t val{tr::testing::make_value(value)};
    (void)n.ga.write(p, long_sel->field(), val);  // settle
    const auto [head, h_locks] = counts_in([&] { (void)n.ga.write(p, long_sel->field(), val); });
    check(head == 1, "  a head past 96 bytes: one block, the head");
    (void)l_locks;
    (void)h_locks;
}

/** @brief On a graph that enforces an ACL, a caller other than the owner is judged at the
 *         deepest vertex the path names here, which walks the graph's map under its shared
 *         lock: the lock-free claim is the owner's (or an open graph's). And a door whose
 *         connection vertex retired refuses the node's own request under enforcement: the
 *         request ends through its sink, with no frame, no allocation and no lock. */
void acl_door(bool lock_counts) {
    std::printf("an enforcing graph: a guest's door write takes the map lock; a door refusal\n");
    pair_t n;
    n.ga.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                  {&tr::testing::caller_is_subject_into, nullptr});
    const std::string_view admin = "admin";
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = tr::graph::kAceInherit,
        .subject = std::as_bytes(std::span<const char>(admin.data(), admin.size())),
        .access_mask = tr::graph::kAceRights,
        .expires_ns = 0,
    };
    const auto acl = tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
    check(n.ga.write(path_t("/net/mem/b:acl"), tr::view::rope_t{tr::testing::make_value(acl)})
              .has_value(),
          "  (the door's :acl admits admin)");
    const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
    const tr::view::rope_t val{tr::testing::make_value(value_tlv(64))};
    (void)n.ga.write(p, val, "admin");  // settle
    const auto [allocs, locks] = counts_in([&] { (void)n.ga.write(p, val, "admin"); });
    check(allocs == 0, "  admin's write allocates nothing");
    if (lock_counts)
        std::printf("    admin's write takes %u lock(s): graph_t::door's ACL walk (find_ptr)\n",
                    locks);
    // The door's connection vertex retires while its link stays: the router's own gate fails
    // closed (`door_judges`), and the request ends through its sink.
    const path_object_t door = std::move(*n.ga.make_path("/net/mem/b"));
    if (!n.ga.retire(door).has_value()) {
        std::printf("  SKIP: the connection vertex cannot be retired under its link here\n");
        return;
    }
    got_t got;
    pending_t rec{&on_got, &got};
    const auto [e_allocs, e_locks] = counts_in([&] { (void)n.ga.write(p, val, rec); });
    check(got.calls == 1 && !rec.armed(), "  the request ended at the door, through its sink");
    check(e_allocs == 0, "  ... with no allocation");
    // The path object holds no chain here (the door's retire ended it), so the write walks the
    // local graph first, under the map lock: the door's own end takes none after it.
    if (lock_counts)
        std::printf("    the refused write takes %u lock(s): its local walk, holding no chain\n",
                    e_locks);
}

/** @brief A departure between the door's hop and its arm: the departure's scan runs before the
 *         record is published, so it cannot end it. The door ends it itself, `TRANSPORT_DOWN`,
 *         and sends nothing (fault-injection builds). */
struct down_at_arm_t {
    static inline fwd_router_t* router = nullptr;
    static void run() noexcept {
        tr::detail::door_arm_hook_t::hook = nullptr;
        router->link_down("net/mem/b");
    }
};

void departure_while_arming() {
    std::printf("a departure between the door's hop and its arm ends the request\n");
    if constexpr (!tr::graph::kFaultInjection) {
        std::printf("  SKIP: this build binds no fault-injection seams\n");
    } else {
        pair_t n;
        const path_object_t p = std::move(*n.ga.make_path("/net/mem/b/v"));
        const tr::view::rope_t val{tr::testing::make_value(value_tlv(64))};
        got_t got;
        pending_t rec{&on_got, &got};
        const std::size_t before = n.a_to_b.sends;
        down_at_arm_t::router = &n.a;
        tr::detail::door_arm_hook_t::hook = down_at_arm_t::run;
        check(n.ga.write(p, val, rec).has_value(), "  the write went through the door");
        tr::detail::door_arm_hook_t::hook = nullptr;
        check(got.calls == 1 && !rec.armed(), "  the request ended, once");
        check(n.a_to_b.sends == before, "  nothing was sent");
        check(n.a.origin_link_downs() == 1, "  the end is counted");
    }
}

}  // namespace

int main() {
    std::printf("#3714 — the real-time door path\n\n");
    bool lock_counts = false;
#if defined(TR_LOCK_COUNT_INTERPOSED)
    {
        pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
        const unsigned before = t_locks;
        pthread_mutex_lock(&m);
        pthread_mutex_unlock(&m);
        lock_counts = t_locks == before + 1;
    }
    if (lock_counts) {
        // The shared form must be reached too, or a map lock would pass as none.
        std::shared_mutex sm;
        const unsigned before = t_locks;
        sm.lock_shared();
        sm.unlock_shared();
        lock_counts = t_locks == before + 1;
    }
#endif
    if (!lock_counts) std::printf("(the lock counter is not reached here: lock checks skipped)\n");
    steady_write(lock_counts);
    reply_match(lock_counts);
    stream_rebinds();
    stale_chain_falls_back(lock_counts);
    wide_forms();
    acl_door(lock_counts);
    departure_while_arming();
    return tr::testing::summary("door_rt_alloc");
}
