/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/core/graph.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory_resource>
#include <new>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "graph_fields.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/init_fault.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_slab_pool.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/tlv.hpp"
#include "libtracer/core/tlv_arena.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/platform/wait.hpp"

namespace tr::graph {

using wire::encode;
using wire::key_view_t;
using wire::opt_t;
using wire::tlv_node_t;
using wire::type_t;
namespace {

/** @brief A canonical `NAME` TLV header: type, `opt = 0`, `u16` length. */
inline constexpr std::size_t kNameHeaderBytes = 4;

/**
 * @brief The stack frame a wide fan-out snapshots into before it reaches the table source
 *        (#1885): eight times the inline width, so it scales with the build's stated stack
 *        budget — 64 views (3 KiB) on a 64-bit host, 16 on the ESP-IDF fragment's two.
 */
inline constexpr std::size_t kFanoutFrameBytes = 8 * vertex_t::kInlineFanout * sizeof(edge_view_t);

/**
 * @brief The link an edge's cold half DELIVERS over — the one it holds (#1816); not valid for
 *        an edge with no cold half or a `:subscribers[]` field-write edge, which delivers
 *        locally and stores no route even when it stores its arrival link as its session
 *        (#2135).
 */
link_pair_t delivery_link(const remote_ptr_t& remote) noexcept {
    return remote && !remote->return_route.empty() ? remote->link : link_pair_t{};
}

// ---------------------------------------------------------------------------------------------
// ADR-0080 — the reclamation seam's machinery, for both policies.
//
// Under `reclaim_qsbr` (the default, ADR-0080 Amendment 1) the grace point is a property OF
// EVERY THREAD. The dispatch bracket is the QSBR thread record's count: the transition from 0 is
// this thread's announcement and the transition to 0 its quiescent state. The retired pairs
// cannot live on this thread, because the thread that retires is typically NOT the one that
// completes the grace period; they sit in the domain's shared table (`%qsbr.hpp`
// §qsbr_why_global). Under `reclaim_strict` nothing is tracked and every release is inline.
//
// `graph_t` gains NO data member under either policy, so no field's offset moves.
// ---------------------------------------------------------------------------------------------

/**
 * @brief Bracket one dispatch on this thread — ADR-0080's grace-point instrument.
 *
 * Constructed once per `fan_out` (and once per ADR-0049 durability latch), never per edge, so
 * the cost is independent of fan-out width as the ADR requires. Under `reclaim_strict` the
 * object is empty.
 */
class dispatch_scope_t {
   public:
    dispatch_scope_t() noexcept {
        // Only the OUTERMOST section announces (`enter` keeps the count, shared with the
        // router's frame bracket). An inner one is already covered by the announcement the
        // outer one made, and re-announcing at a NEWER epoch would let a scan conclude past a
        // retirement the outer snapshot still names.
        if constexpr (reclaim_policy_t::kDefersToDispatchExit) detail_qsbr::enter();
    }
    dispatch_scope_t(const dispatch_scope_t&) = delete;
    dispatch_scope_t& operator=(const dispatch_scope_t&) = delete;

    /** @brief Leaving the OUTERMOST section is this thread's quiescent state. */
    ~dispatch_scope_t() {
        // Go quiescent FIRST, so this thread's own announcement is already withdrawn when the
        // drain scans — otherwise every drain would see itself as a reason to defer, and a node
        // with one dispatching thread would reclaim nothing, ever. A dispatch inside a router
        // frame is not the outermost section: the frame's own exit is the quiescent point.
        if constexpr (reclaim_policy_t::kDefersToDispatchExit)
            if (detail_qsbr::leave()) pass_quiescent_state<reclaim_policy_t>();
    }
};

/**
 * @brief The frame bracket a fan-out opens for its remote edges, under `reclaim_strict` only:
 *        once, at the first remote edge, so a fan-out over F links pays one outermost bracket
 *        instead of F.
 *
 * Under `reclaim_qsbr` the dispatch bracket already announces, so there is nothing to open.
 * Under `reclaim_strict` it is the router's frame bracket (`%detail_qsbr::frame_scope_t`), and
 * each remote delivery's own bracket then nests inside it. A fan-out with no remote edge never
 * opens it, so an in-process write pays nothing (ADR-0038 §3a). The bracket only grows: it opens
 * before the first remote edge's reads and closes after the last, which can only defer a free.
 *
 * The open and the close are out of line: a fan-out pays one flag test per edge inline, and
 * the bracket's body is emitted once instead of in each of `fan_out`'s two loops.
 */
class remote_frame_t {
   public:
    remote_frame_t() = default;
    remote_frame_t(const remote_frame_t&) = delete;
    remote_frame_t& operator=(const remote_frame_t&) = delete;
    /** @brief Open the bracket before @p e's delivery if @p e is remote and it is not open yet. */
    void cover(const edge_view_t& e) noexcept {
        if constexpr (!reclaim_policy_t::kDefersToDispatchExit)
            if (!open_ && e.has_remote_leg()) open(open_);
    }
    /** @brief Close it, if it was opened; the outermost close is a quiescent state. */
    ~remote_frame_t() {
        if constexpr (!reclaim_policy_t::kDefersToDispatchExit)
            if (open_) close();
    }

   private:
    /**
     * @brief Enter the frame bracket and set @p opened.
     *
     * The flag goes by reference on purpose: once it has escaped into an out-of-line call, the
     * compiler cannot know it across the deliveries that follow, so it keeps one copy of each
     * `fan_out` loop instead of splitting it into a before-open and an after-open copy.
     */
    [[gnu::noinline]] static void open(bool& opened) noexcept {
        detail_qsbr::enter();
        opened = true;
    }
    /** @brief Leave the frame bracket; the outermost leave is a quiescent state. */
    [[gnu::noinline]] static void close() noexcept {
        if (detail_qsbr::leave()) graph_t::thread_quiescent();
    }
    bool open_ = false; /**< @brief Whether @ref cover entered. */
};

/**
 * @brief Retire one `{ctx, release}` pair at the bound policy's grace point — the whole of
 *        `unsubscribe`'s policy body, in one place.
 *
 * Under `reclaim_qsbr` the domain decides inline-vs-defer by SCANNING every participant, which
 * is what sees a sibling thread's live snapshot; with none mid-dispatch it releases inline.
 * Under `reclaim_strict` the release is always inline.
 *
 * @return False when the pair was REFUSED a slot in the domain's shared table. The OOM rule,
 *         stated once: the hook is then **never** run. That is a deliberate leak and the only
 *         safe answer — running it here would end a context's lifetime while a fan-out, here or on
 *         another thread, still holds it in its snapshot. The caller counts it and says so.
 */
[[nodiscard]] inline bool retire_pair(const retired_callback_t& pair) {
    if constexpr (reclaim_policy_t::kDefersToDispatchExit) {
        return detail_qsbr::retire(pair.ctx, pair.release);
    } else {
        pair.release(pair.ctx);
        return true;
    }
}

/**
 * @brief One vertex's own path SEGMENT text — its packed key record minus the length byte.
 *
 * The seam RFC-0018 opened, in one place. A vertex-map key record used to BE a `NAME` TLV, so
 * every `:children` / composed-read member borrowed `name()` verbatim as its POINT
 * body. A packed record is `[u8 len][text]` and those members are POINT composites, not
 * `PATH` bodies — the RFC removes `NAME` from `PATH` bodies only — so the text is what the
 * member carries and the `NAME` framing is emitted around it. Empty for the root, whose
 * record is empty.
 */
[[nodiscard]] std::span<const std::byte> child_segment(const vertex_t& v) noexcept {
    const std::span<const std::byte> rec = v.name();
    return rec.empty() ? rec : rec.subspan(1);
}

// Canonical-key NAME navigation (last segment, parent, ancestor/child, level
// split) lives in one locus: tr::wire::key_view_t (key_view.hpp).

// ACE evaluation and the typed :acl parse live in security_acl.hpp (ADR-0050):
// a pure per-target policy (acl_policy_t — ALLOW-only MCU profile by default,
// the full first-match-per-bit host policy when a fragment binds it), the
// effective-ACL merge semantics (effective_acl_t), and parse_acl/encode_acl.
// The graph keeps only the ancestor walk (inside the lazy per-vertex cache
// rebuild) and the subtree-precise invalidation below.

/**
 * @brief True iff the opt byte @p o carries no trailer bits.
 *
 * A branch write (RFC-0005)
 * stores refcount subviews of the written frame, so a trailer inside the tree
 * cannot be sliced off without a copy — trailer-carrying nodes are rejected
 * (TYPE_MISMATCH), keeping stored values trailer-less at rest (ADR-0041 §4). The FOLD
 * emission holds a stored value to the same rule before framing it as a §B node, so the
 * parse and the emit read one predicate.
 */
[[nodiscard]] bool trailer_less(const opt_t& o) noexcept {
    return !o.ts && !o.cr && !o.cw && !o.tf;
}

/**
 * @brief The subview of `frame_view` covering `span` — a refcount bump on the written frame's
 *        segment, never a byte copy (RFC-0005 §decomposition).
 *
 * Precondition:
 * `span` points into `frame_view.bytes()` (it is an arena span over that frame).
 */
[[nodiscard]] view::view_t slice_of(const view::view_t& frame_view,
                                    std::span<const std::byte> span) {
    const std::size_t off = static_cast<std::size_t>(span.data() - frame_view.bytes().data());
    return frame_view.subview(off, span.size());
}

/**
 * @brief One node of a branch write's plan (RFC-0005), and the landing site it becomes: the vertex
 *        key, the VALUE slice that lands there (empty when the node carries no value of its own),
 *        the slice this vertex's subscribers are notified with, and what the apply half did there.
 *
 * `notify` is RFC-0005 §B's leaf/interior choice, made ONCE by the parse: the VALUE for a leaf
 * node, the node's whole POINT subtree for an interior node (the smallest subview covering every
 * write at-or-below the subscription point), and empty when no value lands at-or-below it. The
 * root is tagged once after the parse — `vx` is the written vertex and `notify` the whole written
 * TLV — so no later pass re-detects it by key or address.
 */
struct branch_node_t {
    mem::bytes_t key;       /**< @brief The landing vertex's canonical key (table source, #1778). */
    view::view_t store{};   /**< @brief The node's own VALUE slice; empty on a value-free node. */
    view::view_t notify{};  /**< @brief The §B notify slice; empty when nothing lands below. */
    vertex_t* vx = nullptr; /**< @brief The resolved landing vertex: the root, or a site with a
                                 VALUE once admitted; null on a value-free interior node. */
    /**
     * @brief What this site's own store published here — null until the apply loop, and on a
     *        site whose store soft-failed. clear_pending compares it against the vertex's
     *        current LKV so a racing assign's mark keeps its delivery (#1185); a null on a vertex
     *        that holds an LKV simply fails that compare, which is the safe direction (a
     *        duplicate delivery, never a lost one).
     */
    value_ref_t stored;
    /**
     * @brief Did this site's own admission filter REFUSE its slice? Distinct from a null
     *        `stored`, which a soft-failed store also produces: the notify half must not fan a
     *        refused slice out, and it must keep fanning out a soft-failed one (that value did
     *        reach the seam; only its retention failed).
     */
    bool refused = false;
    /** @brief `vx`'s retirement generation when admission resolved it; the store drops the
     *         slice if a retire overtook it since (RFC-0009 §B.6.1). */
    std::uint32_t gen = 0;
};

/**
 * @brief Parse the POINT tree of a branch write into @p out (post-order;
 *        children precede their parent).
 *
 * @p key is the root node's canonical vertex key — the caller already folded
 * the root's leading NAME into it. STRICT (like parse_acl): children are the
 * leading NAME, at most one VALUE (the node's own value), and POINT
 * sub-branches; anything else — or any trailer-carrying node — is
 * TYPE_MISMATCH, so a stored slice never carries semantics the decomposition
 * would silently mangle. ITERATIVE (an explicit open-node stack): nesting depth
 * is bounded only by the receiver's decode resources (RFC-0006), so a recursive
 * walk over wire-derived structure could overflow the call stack on a
 * deep-but-admitted frame.
 *
 * Kept out of line (#2879): inlined, its open-node stack and locals would stay in
 * write_branch's frame across the landing and fan-out below the parse.
 *
 * @return Whether a VALUE lands anywhere in the tree, or the strict-shape error.
 */
[[gnu::noinline, nodiscard]] result_t<bool> parse_branch_node(
    const wire::tlv_arena_t& a, std::uint32_t root, const view::view_t& frame_view,
    std::span<const std::byte> key, mem::block_array_t<branch_node_t>& out,
    mem::block_source_t& src) {
    /**
     * @brief One open POINT node: its arena index, the sibling cursor over its
     *        remaining children, its key, and the strict-shape accumulators.
     */
    struct open_t {
        std::uint32_t node = 0;       /**< @brief This node's arena pre-order index. */
        std::uint32_t next = 0;       /**< @brief Next unvisited child (arena pre-order index). */
        mem::bytes_t key;             /**< @brief This node's canonical vertex key. */
        view::view_t store{};         /**< @brief The node's own VALUE slice, if any. */
        bool has_point_child = false; /**< @brief A POINT sub-branch was seen. */
        bool subtree_value = false;   /**< @brief A VALUE landed at or below this node. */
    };

    // Validate a POINT node's shape (structured, trailer-less, leading NAME) and
    // open it with the sibling cursor past that NAME. The open-node stack, the plan and every
    // key are core containers over @p src (#873 phase 1, #1778): a refusal soft-fails the
    // whole branch write as BACKPRESSURE (the store-leg status), never an abort — and with no
    // probe-then-commit window left (#850, #981), on an MCU node too.
    //
    // The node's key starts as a copy of @p base — the whole target key for the root, the
    // parent's key for a sub-branch — with room reserved for one more packed record (RFC-0018:
    // a length byte plus the name), and the NAME's body is answered so a sub-branch can append
    // that record within capacity. @p base may view a key on the stack: the push relocates the
    // `open_t`, never the key's block.
    mem::block_array_t<open_t> stack(src);
    const auto open = [&a, &stack, &src](
                          std::uint32_t node,
                          std::span<const std::byte> base) -> result_t<std::span<const std::byte>> {
        if (!a[node].opt.pl || !trailer_less(a[node].opt))
            return std::unexpected(status_t::TYPE_MISMATCH);
        const std::uint32_t cn = wire::tlv_arena_t::first_child(node);
        if (cn >= a[node].end || a[cn].type != type_t::NAME)
            return std::unexpected(status_t::TYPE_MISMATCH);
        if (!stack.push_back(
                open_t{.node = node, .next = a.next_sibling(cn), .key = mem::bytes_t(src)}) ||
            !stack.back().key.reserve(base.size() + 1 + a[cn].body.size()) ||
            !stack.back().key.append(base.data(), base.size()))
            return std::unexpected(status_t::BACKPRESSURE);
        return a[cn].body;
    };
    if (const auto o = open(root, key); !o) return std::unexpected(o.error());

    for (;;) {
        open_t& top = stack.back();
        if (top.next >= a[top.node].end) {
            // Node complete — emit its landing site (post-order) and fold its
            // subtree-has-value into the parent. The notify slice is the §B leaf/interior
            // choice; a value-free leaf's empty `store` doubles as its empty notify.
            const bool subtree_value = top.subtree_value;
            view::view_t notify = top.has_point_child && subtree_value
                                      ? slice_of(frame_view, a[top.node].wire)
                                      : top.store;
            if (!out.push_back(branch_node_t{.key = std::move(top.key),
                                             .store = std::move(top.store),
                                             .notify = std::move(notify),
                                             .vx = nullptr,
                                             .stored = value_ref_t{},
                                             .refused = false}))
                return std::unexpected(status_t::BACKPRESSURE);
            stack.pop_back();
            if (stack.empty()) return subtree_value;
            stack.back().subtree_value |= subtree_value;
            continue;
        }
        const std::uint32_t ci = top.next;
        const wire::arena_tlv_t& c = a[ci];
        top.next = a.next_sibling(ci);
        if (c.type == type_t::VALUE) {
            if (!top.store.empty() || !trailer_less(c.opt))
                return std::unexpected(status_t::TYPE_MISMATCH);
            top.subtree_value = true;
            top.store = slice_of(frame_view, c.wire);
        } else if (c.type == type_t::POINT) {
            top.has_point_child = true;
            // The child key = parent key + one NAME record, composed failably (#477): open()
            // reserved the exact final size, so the emit's false means only an illegal
            // segment. `top` is invalidated by the push inside open().
            const auto name = open(ci, mem::as_span(top.key));
            if (!name) return std::unexpected(name.error());
            if (!wire::emit_path_segment(stack.back().key, *name))
                return std::unexpected(status_t::INVALID_PATH);
        } else {
            return std::unexpected(status_t::TYPE_MISMATCH);
        }
    }
}

/**
 * @brief One Composite child record of `key` starting at `i` (ADR-0057 decomposition): the end of
 *        the well-framed NAME record at `i`, EXTENDED to the key's end when the record itself or
 *        the remainder after it is ragged — mirroring key_view_t::parent()'s framing (a ragged tail
 *        glues onto the last well-framed record), so tree decomposition and byte navigation
 *        (ancestor keys, bubbling order) agree even on malformed register_vertex_key blobs.
 *
 * The framing is read through key_view_t::record_end, the one locus of it (#888); what stays
 * HERE is only the ragged-tail RULE above, which is this decomposition's own and not shared.
 * `record_end` reports ragged as 0, which is what the local lambda this replaces reported too.
 */
[[nodiscard]] std::size_t segment_end(std::span<const std::byte> key, std::size_t i) noexcept {
    const key_view_t k{key};
    const std::size_t e = k.record_end(i);
    if (e == 0 || e == key.size()) return key.size();
    return k.record_end(e) == 0 ? key.size() : e;  // ragged remainder: glue it onto this record
}

/**
 * @brief True when @p src is the build's default root (@ref mem::default_root) — the test the
 *        constructor's "process-default fold" turns on (#873 phase 1, #1777).
 *
 * A graph handed nothing keeps the ADR-0047 §2 devirtualized `HEAP` reclaim arm on its value
 * segments (@ref mem::heap_backend draws from the root's value sub-pool on a `kSlabPool`
 * build), and on such a build derives its value and table sub-pools from the root. The
 * adapters over an INJECTED root are used only where a host actually injected something. One
 * branch, at construction, never again.
 */
[[nodiscard]] bool is_default_source(const mem::block_source_t* src) noexcept {
    return src == nullptr || src == &mem::default_root();
}

/**
 * @brief The sub-pool @p sub when @p src is the build's default root (the graph DERIVES its
 *        sub-pools from the host root, #1777, or the MCU arena, #1783), else @p src itself: an
 *        injected root serves every purpose.
 */
[[nodiscard]] mem::block_source_t* sub_pool(mem::block_source_t& src,
                                            mem::block_source_t& sub) noexcept {
    return is_default_source(&src) ? &sub : &src;
}

/** @brief The retention a role holds when its policy names none (RFC-0028 §5.4). */
[[nodiscard]] constexpr retention_t default_retention(role_t role) noexcept {
    return role == role_t::HANDLER  ? retention_t::NONE
           : role == role_t::STREAM ? retention_t::N
                                    : retention_t::LAST;
}

/** @brief The legal (role, retention) pairings: `STORED_VALUE` `NONE`|`LAST`, `STREAM`
 *         `NONE`|`N`, `HANDLER` `NONE`. */
[[nodiscard]] constexpr bool retention_legal(role_t role, retention_t r) noexcept {
    return r == retention_t::NONE || (r == retention_t::LAST && role == role_t::STORED_VALUE) ||
           (r == retention_t::N && role == role_t::STREAM);
}

/** @brief Whether @p policy's retention is legal for @p role (unset is always legal). */
[[nodiscard]] bool policy_legal(role_t role, const vertex_policy_t& policy) noexcept {
    return retention_legal(role, policy.retention.value_or(default_retention(role)));
}

/**
 * @brief Name every member @p p leaves unset with what @p vx holds now (#2239), so the policy
 *        `apply_policy` sees is whole and an unset member moves nothing.
 *
 * Retention is not named here: unset, `apply_policy` resolves it to the role's default, and
 * `set_policy` names the vertex's own first. Unset app fields are named as a borrowed view of
 * the table already installed, which `apply_policy` sees as the same declaration and leaves in
 * place, values included. A placeholder holds what an undeclared vertex does (RFC-0009 §B.6),
 * so at registration this names the defaults.
 */
void name_unset(vertex_policy_t& p, const vertex_t& vx) noexcept {
    p.depth = p.depth.value_or(vx.retention_depth());
    p.share_hint = p.share_hint.value_or(vx.share_hint());
    p.ring_source = p.ring_source.value_or(vx.ring_source());
    p.ring_reliable = p.ring_reliable.value_or(vx.ring_reliable());
    p.delivery_mode = p.delivery_mode.value_or(vx.delivery_mode());
    p.app_fields =
        std::move(p.app_fields)
            .value_or(app_fields_decl_t{borrowed_fields_t::unchecked(vx.app_field_slots())});
}

/** @brief Whether @p k lies in the subtree whose root key is @p lo: a parent's key is a
 *         byte-prefix of every descendant's (RFC-0008 §B). */
[[nodiscard]] bool in_subtree(std::span<const std::byte> lo,
                              std::span<const std::byte> k) noexcept {
    return k.size() >= lo.size() && std::equal(lo.begin(), lo.end(), k.begin());
}

/** @brief The `[first, last)` run of @p set's keys in the subtree whose root key is @p lo —
 *         contiguous in byte order, starting at the lower bound of @p lo. */
template <class Set>
[[nodiscard]] std::pair<typename Set::pos_t, typename Set::pos_t> subtree_run(
    const Set& set, std::span<const std::byte> lo) {
    const typename Set::pos_t first = set.lower_bound(lo);
    typename Set::pos_t last = first;
    while (last != set.end_pos() && in_subtree(lo, mem::as_span(set.at(last).key)))
        last = set.next(last);
    return {first, last};
}

}  // namespace

graph_t::own_pool_t::own_pool_t(mem::block_source_t& src) noexcept {
    // Over the platform heap; none when @p src is injected. A refused pool is a sizing bug, as
    // for every other construction-time draw. On the MCU arena (#1783) the graph draws its
    // tables from the arena's table sub-pool, which it shares and does not own.
    if (!is_default_source(&src)) return;
    if constexpr (!mem::kSlabPool) {
        pool = &mem::table_source();
    } else {
        // Page-sized base slabs, not the shared pools' 64 KiB: every default graph opens a slab
        // per class it touches, so the base slab IS the per-graph floor (64 KiB: 640 KiB for a
        // graph with one subscribed leaf; 4 KiB: 48 KiB). Tables are control-plane state, so
        // the extra carves a small slab costs never reach a write.
        constexpr std::size_t kSlabBytes = 4096;
        pool = mem::make_in<mem::host_pool_t>(
            mem::heap_source(), "tables",
            std::span<const std::size_t, mem::host_pool_t::classes()>(config_t::kSizeClasses),
            mem::heap_source(), kSlabBytes);
        if (pool == nullptr) mem::exhausted_at_init(mem::heap_source(), "graph_t");
    }
}

graph_t::own_pool_t::~own_pool_t() {
    if constexpr (mem::kSlabPool)
        mem::drop_in(mem::heap_source(), static_cast<mem::host_pool_t*>(pool));
}

void graph_t::trim_tables() noexcept {
    if constexpr (mem::kSlabPool) {
        if (own_tables_.pool != nullptr) static_cast<mem::host_pool_t*>(own_tables_.pool)->trim();
    }
}

graph_t::graph_t(mem::block_source_t& src, graph_hooks_t hooks,
                 config_stamp_t<config_t> /*stamp: this build's configuration, #3436*/)
    : own_tables_(src),
      park_(own_tables_.or_root(src)),
      vertex_slots_(own_tables_.or_root(src)),
      src_backend_(src),
      child_types_(own_tables_.or_root(src)),
      identity_record_(own_tables_.or_root(src)),
      pending_(own_tables_.or_root(src)),
      unconditional_(own_tables_.or_root(src)),
      ctl_(&src),
      values_(sub_pool(src, mem::value_source())),
      tables_(&own_tables_.or_root(src)) {
    // The process-default FOLD, resolved in the BODY: `&src_backend_` is only taken once its
    // lifetime has started. A few stores at construction, never read again.
    // On the host default root (#1777) values and rings draw from the value sub-pool and
    // every table from the table sub-pool (both resolved in the initializer list, so the link
    // index is built on the right one); `value_backend_` stays `heap_backend()`, which draws
    // from the value sub-pool on that build.
    if (!is_default_source(&src)) value_backend_ = &src_backend_;
    schema_catalogs_.src = tables_;
    intent_documents_.src = tables_;
    admissions_.src = tables_;
    // Both structural roots, in one table-source block. The anchors' private root (#1223)
    // takes NO vertex slot: it is never an anchor itself and no element can name it, and
    // giving it one would put a second unaddressable hole in an index whose only documented
    // hole is slot 0. A source too small for the roots and the first index chunk is a sizing
    // bug (ADR-0056, ADR-0083).
    roots_ = mem::make_block<roots_t>(*tables_, *tables_);
    if (!roots_ || !vertex_slots_.reserve_next()) mem::exhausted_at_init(*tables_, "graph_t");
    // Each seam lands in its own slot (#2239), exactly as a later `set_hook` would put it.
    set_hook(&graph_hooks_t::subject_lookup, hooks.subject_lookup);
    set_hook(&graph_hooks_t::subscription_observer, hooks.subscription_observer);
    set_hook(&graph_hooks_t::remote_delivery, hooks.remote_delivery);
    set_hook(&graph_hooks_t::wire_target, hooks.wire_target);
    set_hook(&graph_hooks_t::stats_sampler, hooks.stats_sampler);
    set_hook(&graph_hooks_t::link_hold, hooks.link_hold);
    // A build without the seam has no `fn` to store (#1841): the member is an empty type there,
    // so an install does not compile rather than being dropped. The generic lambda is what lets
    // the discarded arm name a member the closed build does not have.
    set_hook(&graph_hooks_t::link_name, hooks.link_name);
    [this](const auto& hook) {
        if constexpr (requires { hook.fn; }) session_admission_.set(hook.fn, hook.ctx);
    }(hooks.session_admission);
    // Readers enter their frame bracket with a plain store from here on where the process may
    // use `membarrier` (qsbr.hpp §qsbr_asym); elsewhere this is `false` and changes nothing.
    (void)detail_qsbr::asym_ready();
    // Likewise the ACL gate's pin (#3281, edge_pin.hpp `kGateAsym`): from here on it announces
    // with a plain store, and a rebuild pays one `membarrier` per displaced merge instead.
    detail_ep::register_gate_asym();
    // Slot 0 is the structural root (RFC-0024 §6.4): the index is seeded here so it stays
    // allocation-ordered from the first vertex_t this graph owns. The root is not a
    // registrable address, so no bound path ever names slot 0 — it is in the vector because
    // leaving a hole there would make "slot i is the i-th vertex_t allocated" false.
    vertex_slots_.push_back(root());
    root()->slot_memo_ = 0;
    // The one built-in creation-catalog type (#82, ADR-0017): `stored_value` makes a
    // plain last-writer-wins vertex at the composed child key. Its optional SPEC
    // `config` SETTINGS is ignored for now (a stored-value has no instantiation params
    // beyond the standard `:settings` field, written separately). Devices add richer
    // types (controllers, transport connections — #83) via register_child_type.
    register_child_type("stored_value", {[](void*, graph_t& g, std::span<const std::byte> child_key,
                                            const tlv_node_t*) -> result_t<vertex_handle_t> {
                                             return g.register_vertex_key(child_key,
                                                                          role_t::STORED_VALUE);
                                         },
                                         nullptr});
}

void graph_t::register_child_type(std::string_view type, child_factory_t factory) {
    // Exclusive: an insert moves the entries `create_child` reads (#1049). Setup-only by
    // doctrine; locked so that a caller who ignores that gets a serialized registration
    // rather than a torn read of a table driven by a peer's bytes.
    const std::unique_lock lock(child_types_mutex_);
    mem::string_t key(*tables_);
    child_factory_t* const slot =
        key.assign(type) ? child_types_.try_emplace(std::move(key), factory).value : nullptr;
    if (slot == nullptr) mem::exhausted_at_init(*tables_, "register_child_type");
    *slot = factory;  // a re-registration replaces
}

vertex_handle_t graph_t::register_vertex(const path_t& path, role_t role, handlers_t handlers,
                                         vertex_policy_t policy) {
    const std::size_t ceiling_refusals = vertex_ceiling_refusals_.load(std::memory_order_relaxed);
    result_t<vertex_handle_t> h = try_register_vertex(path, role, handlers, std::move(policy));
    // PATH_IN_USE on a compile-site literal is a source bug, not a runtime outcome — fail loud
    // (ADR-0056, mirroring path_t(std::string_view)) rather than hand back a result the caller
    // would only `*`-deref unchecked. A genuine runtime path uses try_register_vertex.
    // BACKPRESSURE is a sizing bug either way, reported before the abort: the vertex ceiling
    // when this call bumped its refusal count (#1314), else the table source running dry, named
    // with the sub-pool and the bytes it was asked for (ADR-0056 amendment, ADR-0083).
    if (!h && h.error() == status_t::BACKPRESSURE &&
        vertex_ceiling_refusals_.load(std::memory_order_relaxed) != ceiling_refusals) {
        config_t::fault_sink_t::report(
            init_fault_t{.kind = init_fault_kind_t::VERTEX_CEILING,
                         .call = "register_vertex",
                         .ceiling = vertex_ceiling_.load(std::memory_order_relaxed)});
        std::abort();
    }
    if (!h && h.error() == status_t::BACKPRESSURE)
        mem::exhausted_at_init(*tables_, "register_vertex");
    if (!h) std::abort();
    return *h;
}

result_t<vertex_handle_t> graph_t::try_register_vertex(const path_t& path, role_t role,
                                                       handlers_t handlers,
                                                       vertex_policy_t policy) {
    return register_vertex_key_span(path.key(), role, handlers, {}, std::move(policy));
}

result_t<vertex_handle_t> graph_t::register_vertex_key(std::span<const std::byte> key, role_t role,
                                                       handlers_t handlers, vertex_policy_t policy,
                                                       std::span<const std::byte> schema_catalog,
                                                       retire_room_t* rollback) {
    // The key is BORROWED for the call (#1781): the descent below never retains the argument —
    // every record it keeps is copied into the graph's name block (#2672) — so a caller holding
    // a `std::vector`, a core array or a frame's bytes passes them as they are (#1139).
    return register_vertex_key_span(key, role, handlers, schema_catalog, std::move(policy),
                                    rollback);
}

void graph_t::unseal(vertex_handle_t vh) noexcept {
    // A handle from an earlier registration lifts nothing: its vertex was retired, which
    // lifted the seal, and a later tenant's seal is that tenant's.
    if (vertex_t* const v = vh.get()) v->unseal();
}

std::unique_lock<tr::shared_mutex_t> graph_t::lock_map_exclusive() const {
    // Counted only while waiting: a walk that sees the count yields (#2846), and one that
    // starts after the lock is taken simply blocks on its shared hold.
    map_writers_waiting_.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock lock(map_mutex_);
    map_writers_waiting_.fetch_sub(1, std::memory_order_relaxed);
    return lock;
}

result_t<vertex_handle_t> graph_t::register_vertex_key_span(
    std::span<const std::byte> key, role_t role, const handlers_t& handlers,
    std::span<const std::byte> schema_catalog, vertex_policy_t policy, retire_room_t* rollback) {
    // Refused BEFORE the descent, so an illegal policy registers nothing — not even the
    // placeholder levels a descent would create.
    if (!policy_legal(role, policy)) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    const auto lock = lock_map_exclusive();
    // Descend the Composite tree (ADR-0057), creating unregistered PLACEHOLDER nodes for
    // missing intermediate levels — invisible to find/read_children until a registration
    // fills them in place (matching the flat map, where intermediates did not exist).
    // NOTHING is inherited (RFC-0022 §3.F). The descent carries no policy down with it:
    // with `settings_t` deleted there is no per-vertex policy left to inherit, so there is
    // no ancestor walk, no cached ancestor reference, and no question about what happens to
    // descendants when a parent's configuration changes after they exist. The two owner-side
    // magnitudes are declared per vertex, by the owner, or they are at their defaults.
    vertex_t* node = root();
    std::size_t i = 0;
    while (i < key.size()) {
        // Nothing registers below a sealed vertex, not even a placeholder level: its owner's
        // rollback room (below) holds exactly the subtree it had when the seal went on.
        if (node->sealed()) return std::unexpected(status_t::BACKPRESSURE);
        const std::size_t e = segment_end(key, i);
        const std::span<const std::byte> record{key.data() + i, e - i};
        vertex_t* child = node->child_by_record(record);
        if (child == nullptr) {
            // Charge the creation against the vertex-slot census BEFORE allocating (#1314).
            // This is the one door every creation goes through — a local registration, and
            // every vertex a creation hook registers for a write that missed (RFC-0030 §7) —
            // so counting here is what makes hook-created vertices COUNTED vertices. Count, then
            // act (#838's shape): past the ceiling the creation answers BACKPRESSURE, the
            // injected-store exhaustion status, and the refusal is tallied so the bound is
            // observable rather than inferred. Default is kNoVertexCeiling, so an un-sized node is
            // byte-for-byte unchanged.
            if (vertex_slots_.size() >= vertex_ceiling_.load(std::memory_order_relaxed)) {
                vertex_ceiling_refusals_.fetch_add(1, std::memory_order_relaxed);
                return std::unexpected(status_t::BACKPRESSURE);
            }
            // A placeholder is a plain STORED_VALUE with no handlers, so `adopt_identity`'s
            // early return fires and it allocates NO extension block. Every failable step —
            // the name, the index slot, the vertex, its parent's child entry — runs before
            // anything is linked in, so a refused creation (#1778) leaves the tree and the index
            // as they were. Placeholders made by EARLIER levels of this descent stay: they are
            // invisible, and the next registration down this path reuses them.
            child = make_placeholder(*node, record);
            if (child == nullptr) return std::unexpected(status_t::BACKPRESSURE);
        }
        node = child;
        i = e;
    }
    if (node->registered()) return std::unexpected(status_t::PATH_IN_USE);
    // A rollback room, drawn before anything changes and under the lock that will seal the
    // vertex, so the retire that names it meets the subtree counted here (an earlier life's
    // placeholders included) and draws nothing.
    if (rollback != nullptr) {
        std::size_t subtree = 1;
        std::size_t seams = 0;  // the node is a placeholder: no seam of its own yet
        node->for_each_descendant([&subtree, &seams](vertex_t& x) {
            ++subtree;
            seams += std::size_t{x.has_value_seam()};
        });
        if (!rollback->key_.reserve(key.size()) || !rollback->gone_.reserve(subtree) ||
            !park_room(seams))
            return std::unexpected(status_t::BACKPRESSURE);
        park_tail_.reserved += seams;
        rollback->seams_ += seams;
    }
    // The RFC-0014 Amendment 3 `:schema` catalog is copied in here, before `fill` adopts the
    // handlers: the catalog is the graph's (one node per declaring address, #2032), the vertex
    // keeps only the flag bit that says it exists. We are under the unique map lock,
    // which is exactly the hold `declare_schema_catalog` requires.
    // Same treatment, same hold, and for the same reason (see `graph_t::admissions_`): the two
    // ADMISSION filters are taken here, before `fill` adopts the rest, so the seam block
    // `adopt_identity` may allocate is byte-for-byte the one it allocated before this feature.
    // Each declaration raises its vertex flag as it lands (#1778). A declaration published for
    // a refused registration is never read once the refusal lowers the flags again, and a later
    // declaration at this address republishes over it anyway.
    // The policy lands on the still-unregistered node first (#1778), the delivery mode with its
    // sweep-set entry included (#1920): a refusal anywhere in this chain leaves a placeholder,
    // which `find` does not answer for and a sweep skips. The refusal clears every declaration
    // back off it, and takes back a mode that landed with its entry, so the next registration
    // here, through a door that brings no policy (a creation hook's), inherits nothing of the
    // refused one. The sweep lock nests inside the map lock here, and only in this direction:
    // nothing takes the map lock under the sweep lock (ADR-0057).
    name_unset(policy, *node);
    const bool mode_moves = node->delivery_mode() != *policy.delivery_mode;
    if (!apply_policy(node, role, std::move(policy),
                      mode_moves ? key : std::span<const std::byte>{}) ||
        !declare_schema_catalog(node, schema_catalog) || !declare_admission(node, handlers) ||
        !node->fill(role, handlers, *tables_)) {
        node->clear_declarations();
        if (mode_moves) {
            const std::lock_guard slock(sweep_mutex_);
            node->set_delivery_mode(delivery_mode_t::IF_NEWER);
            (void)unconditional_.erase(key);
        }
        return std::unexpected(status_t::BACKPRESSURE);
    }
    node->seal(rollback != nullptr);
    return handle_of(node);
}

bool graph_t::declare_schema_catalog(vertex_t* v, std::span<const std::byte> catalog) {
    // The overwhelming majority: no node, no flag, no cost.
    if (catalog.empty()) return true;
    // ONE node per address, republished in place through its latch (#2032): a reader sees
    // this declaration or the previous one, whole, and a refusal leaves the previous standing.
    schema_catalog_node_t* const node = schema_catalogs_.find_or_make(v);
    if (node == nullptr || !node->publish(*tables_, catalog)) return false;
    v->mark_schema_catalog();
    return true;
}

namespace {

/** @brief Words a catalog block header takes: the catalog length. */
constexpr std::size_t kCatalogHeadWords = 1;
/** @brief Bytes of catalog one word carries. */
constexpr std::size_t kCatalogBytesPerWord = sizeof(std::uint32_t);

/** @brief The words a declaration of @p catalog_bytes catalog bytes needs. */
constexpr std::size_t catalog_words(std::size_t catalog_bytes) noexcept {
    return kCatalogHeadWords + (catalog_bytes + kCatalogBytesPerWord - 1) / kCatalogBytesPerWord;
}

}  // namespace

bool graph_t::schema_catalog_node_t::publish(mem::block_source_t& src,
                                             std::span<const std::byte> catalog) {
    const std::size_t need = catalog_words(catalog.size());
    return decl.publish([&](catalog_side_t& side) {
        catalog_block_t* block = side.block.load(std::memory_order_relaxed);
        if (block == nullptr || block->words < need) {
            // Grow: at least double, so the superseded chain stays under the live block.
            const std::size_t words = std::max(need, block != nullptr ? 2 * block->words : need);
            void* const raw = src.try_alloc(sizeof(catalog_block_t) + words * sizeof(std::uint32_t),
                                            alignof(catalog_block_t));
            if (raw == nullptr) return false;
            auto* const grown = new (raw) catalog_block_t{words, nullptr, block};
            auto* const first = reinterpret_cast<std::atomic<std::uint32_t>*>(
                static_cast<std::byte*>(raw) + sizeof(catalog_block_t));
            for (std::size_t i = 0; i < words; ++i) new (first + i) std::atomic<std::uint32_t>(0);
            grown->word = std::launder(first);
            // Release: a reader that loads this pointer, on either side, meets the
            // construction above. The superseded block stays readable on the chain.
            side.block.store(grown, std::memory_order_release);
            block = grown;
        }
        std::atomic<std::uint32_t>* const w = block->word;
        w[0].store(static_cast<std::uint32_t>(catalog.size()), std::memory_order_relaxed);
        std::size_t at = kCatalogHeadWords;
        for (std::size_t i = 0; i < catalog.size(); i += kCatalogBytesPerWord) {
            std::uint32_t packed = 0;
            std::memcpy(&packed, catalog.data() + i,
                        std::min(kCatalogBytesPerWord, catalog.size() - i));
            w[at++].store(packed, std::memory_order_relaxed);
        }
        return true;
    });
}

bool graph_t::schema_catalog_node_t::copy_catalog(mem::bytes_t& out) const noexcept {
    // A retry overwrites what a torn copy left in `out`, so only the validated copy remains.
    // Every index is bounded by the block's own capacity: a copy torn by a concurrent rewrite
    // is discarded by the latch only after it was made, so it must not reach past the block.
    return decl.read([&out](const catalog_side_t& side) {
        out.clear();
        const catalog_block_t* const block = side.block.load(std::memory_order_acquire);
        if (block == nullptr) return true;
        const std::atomic<std::uint32_t>* const w = block->word;
        const std::size_t len =
            std::min<std::size_t>(w[0].load(std::memory_order_relaxed),
                                  (block->words - kCatalogHeadWords) * kCatalogBytesPerWord);
        if (!out.resize_for_overwrite(len)) return false;
        for (std::size_t i = 0; i < len; i += kCatalogBytesPerWord) {
            const std::uint32_t packed =
                w[kCatalogHeadWords + i / kCatalogBytesPerWord].load(std::memory_order_relaxed);
            std::memcpy(out.data() + i, &packed, std::min(kCatalogBytesPerWord, len - i));
        }
        return true;
    });
}

void graph_t::schema_catalog_node_t::release_storage(mem::block_source_t& src) noexcept {
    for (catalog_side_t& side : decl.sides()) {
        for (catalog_block_t* b = side.block.load(std::memory_order_relaxed); b != nullptr;) {
            catalog_block_t* const older = b->superseded;
            const std::size_t bytes = sizeof(catalog_block_t) + b->words * sizeof(std::uint32_t);
            b->~catalog_block_t();  // the atomic words are trivially destructible
            src.release(b, bytes, alignof(catalog_block_t));
            b = older;
        }
    }
}

bool graph_t::declare_admission(vertex_t* v, const handlers_t& h) {
    // The overwhelming majority: no node, no flag, no cost.
    if (!h.on_admit && !h.on_app_field_admit && !h.on_app_field_read) return true;
    // ONE node per address: a re-registration republishes into the node the address already
    // has (#2032), and a reader never sees a mix of this registration's hooks and the previous
    // occupant's (see `admission_node_t`). The creation hook starts empty, as a new
    // registration's does.
    admission_node_t* const node = admissions_.find_or_make(v);
    if (node == nullptr) return false;
    node->publish({h.on_admit, h.on_app_field_admit, h.on_app_field_read, {}});
    v->mark_admission();
    return true;
}

const graph_t::admission_node_t* graph_t::admission_for(const vertex_t* v) const noexcept {
    // Walks only for a vertex whose flag says it installed one — tested HERE, so no caller
    // repeats it: the list holds one node per declaring address, and a node is immortal, so no
    // lock is needed to read one. A node whose flag is clear holds a previous occupant's hooks
    // and is never answered for.
    return v->has_admission() ? admissions_.find(v) : nullptr;
}

result_t<void> graph_t::set_creation_hook(vertex_handle_t parent, creation_hook_t hook) {
    if constexpr (!config_t::kCreationHooks) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    // The unique map lock: `publish` requires it, and it orders the install against a
    // retirement, which clears the flag under the same hold. The handle is checked under it, so
    // a retire and a new registration cannot slip between the check and the install (#3428).
    const auto lock = lock_map_exclusive();
    vertex_t* const v = parent.get();
    if (v == nullptr || !v->registered()) return std::unexpected(status_t::NOT_FOUND);
    // Republished into the vertex's own node with only the hook replaced: its filters carry
    // over unchanged when it has any, and a node left by a previous occupant contributes none.
    admission_node_t* const node = admissions_.find_or_make(v);
    if (node == nullptr) return std::unexpected(status_t::BACKPRESSURE);
    admission_hooks_t hooks = v->has_admission() ? node->current() : admission_hooks_t{};
    hooks.on_create = hook;
    node->publish(hooks);
    v->mark_creation_hook();
    return {};
}

creation_hook_t graph_t::creation_hook_for(const vertex_t* v) const noexcept {
    // The same walk @ref admission_for makes, behind its own flag, so a miss under a parent
    // with no hook costs one relaxed bit test. Closed out, there is no slot to read.
    if constexpr (config_t::kCreationHooks) {
        if (const admission_node_t* const n =
                v->has_creation_hook() ? admissions_.find(v) : nullptr)
            return n->read(&admission_node_t::side_t::on_create);
    }
    return {};
}

bool graph_t::declared_catalog(const vertex_t* v, mem::bytes_t& out) const noexcept {
    // Behind the flag bit, so a vertex that declared nothing does not walk; a node is immortal.
    const schema_catalog_node_t* const n =
        v->has_schema_catalog() ? schema_catalogs_.find(v) : nullptr;
    if (n == nullptr) {
        out.clear();
        return true;
    }
    return n->copy_catalog(out);
}

void graph_t::retire_subtree(vertex_t* v, gone_edges_t& gone) {
    // Pre-order, under the UNIQUE map lock. First the WHOLE subtree is flipped unregistered
    // (map-lock state — invisible to find from here on), before any vertex's state reverts.
    // The access check reads ACEs with no lock and then tests the registration of the vertex
    // it was asked about once more (`acl_allows`). A retire clears this vertex's ACEs, and a
    // descendant with none of its own is judged by them, so every vertex they gate must
    // already read as gone by the time any of them is cleared. Then, order within a vertex
    // matters:
    //  (1) read its active-edge count and unwind exactly that contribution, its own and
    //      every descendant's listeners_above_, BEFORE revert takes the slot table — the
    //      note_subscribers every clear runs, under the unique lock its callers' shared
    //      hold excludes;
    //  (2) [the caller clears the subtree's sweep-set keys as one prefix range];
    //  (3) revert the vertex's own state (fail-closed: clears own ACEs first, so the
    //      bearing-ancestor walk stops seeing this vertex before anything else changes);
    //  (4) recurse. Placeholders are walked too (§B.3): reverting one is a harmless no-op,
    //      but a registered descendant may hang below it.
    // Step (4) is now ITERATIVE rather than a recursive call per level (#690): the per-vertex
    // body is hoisted into one lambda applied to `v` and then, in the same pre-order, to every
    // descendant. Steps (1)-(3) keep their order within each vertex, which is what the note
    // above is about; only the descent changed.
    //
    // The lambdas mutate vertex STATE (registered flag, listeners, value seam) but never the
    // tree's SHAPE, so they honour for_each_descendant's no-structural-mutation contract -- the
    // walk re-reads the sibling list on each ascent and an insert or erase mid-walk would move
    // the position it resumes from.
    const auto retire_one = [this, &gone](vertex_t& x) {
        note_subscribers(&x, -static_cast<std::int32_t>(x.own_subs()));
        // Park the detached value seam (if any — the seam exists iff a handler was installed
        // at registration, whatever the role): a lock-free reader may still hold the old
        // pointer, so it is never freed here. The park's other end is the public collect(),
        // which the embedder calls at a moment it knows no reader holds a seam (#576); the
        // graph's own teardown is a growth backstop only. Under map_mutex_.
        // Parking links the seam into an intrusive chain, and the edge array moves into room
        // `retire` reserved, so neither step can fail mid-walk (#1778).
        detached_edges_t table;
        (void)store_intent_document(&x, {});  // a clear: draws nothing, cannot fail
        if (value_handlers_t* seam = x.revert_to_placeholder(table))
            (void)park_.push_back({{seam, nullptr}});  // reserved: cannot fail
        (void)gone.push_back(std::move(table));        // reserved: cannot fail
    };
    v->mark_unregistered();
    v->for_each_descendant([](vertex_t& x) { x.mark_unregistered(); });
    retire_one(*v);
    v->for_each_descendant(retire_one);
}

std::uint32_t graph_t::retire_generation(vertex_handle_t vh) const noexcept {
    // The vertex's own stamp, whichever registration the handle names: a diagnostic read.
    return vh.ptr_->retire_gen();
}

std::size_t graph_t::vertex_slot_count() const noexcept {
    return vertex_slots_.size();  // lock-free: the index publishes its size (#1939)
}

void graph_t::set_vertex_ceiling(std::size_t max_vertices) noexcept {
    vertex_ceiling_.store(max_vertices, std::memory_order_relaxed);
}

std::size_t graph_t::vertex_ceiling() const noexcept {
    return vertex_ceiling_.load(std::memory_order_relaxed);
}

std::uint64_t graph_t::vertex_ceiling_refusals() const noexcept {
    return vertex_ceiling_refusals_.load(std::memory_order_relaxed);
}

/**
 * @brief One anchor's NAME record — the whole of an anchor's key (#1223).
 *
 * `try_build_key` stops at the node whose parent is null, and an anchor's parent (`anchor_root()`)
 * is that node, so this single record IS the key retirement's sweep cleanup sees. The caller
 * composes @p id to contain characters `path::valid_segment` rejects, which is what makes the
 * rendered bytes unreachable from any address; framing it as an ordinary packed segment
 * record is what keeps `key_view_t`'s decomposition well-defined over it.
 *
 * @return false when the table source refused the record's block (#1778).
 */
static bool anchor_record(std::string_view id, mem::bytes_t& rec) noexcept {
    // Reserved first, so the emit's only failure is an id that is no legal record — which,
    // as before, simply renders nothing.
    if (!rec.reserve(id.size() + 1)) return false;
    (void)wire::emit_path_segment(rec, id);
    return true;
}

result_t<vertex_handle_t> graph_t::register_session_anchor(std::string_view id) {
    mem::bytes_t rec(*tables_);
    if (!anchor_record(id, rec)) return std::unexpected(status_t::BACKPRESSURE);
    const auto lock = lock_map_exclusive();
    vertex_t* node = anchor_root()->child_by_record(mem::as_span(rec));
    if (node == nullptr) {
        // FIRST sight of this id: one allocation, one slot, forever. Every later arrival on
        // the same id lands on the branch below and re-fills THIS object, which is the whole
        // bounded-across-churn property — a listener with `max_peers` slots can only ever ask
        // for `max_peers` distinct ids, so anchors are bounded by the accept policy and not
        // by how often clients reconnect (ADR-0044 §Amendment's measurement).
        // Failable steps first, as in the registration descent (#1778).
        node = make_placeholder(*anchor_root(), mem::as_span(rec));
        if (node == nullptr) return std::unexpected(status_t::BACKPRESSURE);
    }
    // Live already ⇒ the caller is telling us about a session that never left. Refuse rather
    // than re-fill: a second fill() would NOT bump the generation (only retirement does), so
    // silently succeeding here would hand out a handle whose staleness signal never moved.
    if (node->registered()) return std::unexpected(status_t::PATH_IN_USE);
    // Revive in place — the same call `register_vertex_key` makes on a retired placeholder,
    // against the same object at the same slot. The generation was bumped by the RETIRE that
    // made this reachable, so the revived anchor already reads as a different tenancy to any
    // element minted against its predecessor.
    if (!node->fill(role_t::STORED_VALUE, handlers_t{}, *tables_))
        return std::unexpected(status_t::BACKPRESSURE);
    return handle_of(node);
}

std::optional<vertex_handle_t> graph_t::find_session_anchor(std::string_view id) const {
    mem::bytes_t rec(*tables_);
    if (!anchor_record(id, rec)) return std::nullopt;
    const std::shared_lock lock(map_mutex_);
    vertex_t* const node = anchor_root()->child_by_record(mem::as_span(rec));
    if (node == nullptr || !node->registered()) return std::nullopt;
    return handle_of(node);
}

std::optional<graph_t::session_anchor_route_t> graph_t::session_anchor_route(
    vertex_handle_t vh) const noexcept {
    const vertex_t* const v = vh.get();
    if (v == nullptr) return std::nullopt;
    // The anchor id is one PACKED segment record whose payload is `:<mount>/<peer>` (see
    // `session_anchor_id`). Both `:` and `/` are characters `path::valid_segment` forbids,
    // so the leading-`:` test alone separates every anchor from every addressable vertex —
    // no parent walk, no lock (the key record is immutable for the vertex's life).
    const std::span<const std::byte> rec = v->name();
    if (rec.size() <= 1) return std::nullopt;  // length byte + at least ":m/p"
    const std::string_view id{reinterpret_cast<const char*>(rec.data()) + 1, rec.size() - 1};
    if (id.size() < 4 || id.front() != ':') return std::nullopt;
    const std::size_t slash = id.rfind('/');
    // rfind, not find: a mount NAME may itself be qualified (`net/ws`), while a session's
    // routable name is one segment and can never contain `/` (`path::valid_segment` gates
    // every peer name a transport stamps).
    if (slash == std::string_view::npos || slash <= 1 || slash + 1 >= id.size())
        return std::nullopt;
    return session_anchor_route_t{.mount = id.substr(1, slash - 1), .peer = id.substr(slash + 1)};
}

std::size_t graph_t::session_anchor_slots() const noexcept {
    const std::shared_lock lock(map_mutex_);
    std::size_t n = 0;
    anchor_root()->for_each_child([&n](const vertex_t&) { ++n; });
    return n;
}

vertex_t* graph_t::make_placeholder(vertex_t& parent, std::span<const std::byte> record) noexcept {
    // The name first, from the same injected source (#1991, #2672). A placeholder has no
    // handlers, so `adopt_identity` allocates no extension block.
    const std::byte* const name = names_.try_copy(record);
    vertex_t* const fresh =
        name != nullptr && vertex_slots_.reserve_next()
            ? mem::make_in<vertex_t>(*tables_, role_t::STORED_VALUE, std::span{name, record.size()},
                                     handlers_t{}, *tables_)
            : nullptr;
    if (fresh != nullptr) {
        // The slot this vertex is about to take, stamped BEFORE the link publishes it, so no
        // reader sees the word written. A graph past the memo's 23 bits leaves the rest to
        // `vertex_slot`'s scan.
        if (vertex_slots_.size() < vertex_t::kNoSlotMemo)
            fresh->slot_memo_ = static_cast<std::uint32_t>(vertex_slots_.size());
        // Subtree-subscription init (RFC-0005): a vertex born under a subscribed ancestor
        // starts with the ancestor-listener count already summed — O(1) from the parent's
        // maintained counters (under the same unique lock the note_subscribers walks exclude,
        // so the sum and a concurrent subscribe walk never double-count); the write path's
        // is-anyone-listening check stays a single relaxed load.
        fresh->init_listeners_above(parent.listeners_above() + parent.own_subs());
        if (parent.add_child(fresh, *tables_) != nullptr) {
            // One slot per vertex_t ALLOCATION (RFC-0024 §6.4), appended under the same
            // unique map-lock hold that linked it in, so slot order is allocation order.
            // Placeholders take a slot too: they are ordinary vertex_t objects that a later
            // registration fills IN PLACE, so skipping them here would hand the same object
            // two different slots depending on which side of its fill() the mint happened.
            vertex_slots_.push_back(fresh);
            return fresh;
        }
        mem::drop_in(*tables_, fresh);
    }
    if (name != nullptr) names_.give_back(name, record.size());
    return nullptr;
}

std::optional<vertex_slot_t> graph_t::vertex_slot(vertex_handle_t vh) const noexcept {
    const vertex_t* const v = vh.get();
    if (v == nullptr) return std::nullopt;
    // ONE hold covers both fields. Retirement takes this lock uniquely, so the generation
    // read here cannot straddle a retire that the index read did not see; splitting them
    // into two acquisitions is how a mint ends up stamped with the SUCCESSOR tenant's
    // generation — a well-formed element naming a vertex the operation never reached.
    const std::shared_lock lock(map_mutex_);
    // Saturated ⇒ permanently unbindable (RFC-0024 §4.4 rule 3). Refused BEFORE the scan,
    // so the one caller that can be told "no" is told cheaply and falls back to canonical.
    // Read INSIDE the hold for the reason above: at the ceiling the difference between the
    // two orderings is an immortal element, not a stale one.
    // The registration the handle names, still current under the hold (#3428); a saturated
    // generation is refused by the same test.
    const std::uint32_t gen = v->retire_gen();
    if (!bound_generation_matches(gen, vh.gen())) return std::nullopt;
    // The memo (#1486). Written ONCE at slot assignment under a unique hold on this very
    // lock, never invalidated (slots are immortal — the index is insert-only and
    // pointer-stable, ADR-0057, and a retire re-virginizes in place), so a plain read under
    // the shared hold is race-free and needs no ordering of its own.
    //
    // It is re-validated rather than trusted, and the two compares are not defensive
    // decoration: they are what keeps a `vertex_t` that no graph ever slotted — the tests
    // build them directly, and `anchor_root()` is one — resolving exactly as it did before,
    // by falling through to the scan below. Cost of the fast path is a bounds test and one
    // pointer compare against a vertex-index element, against a scan measured at 450 ns per
    // 10^3 resident vertices and 410 us at 10^6 (#1485/#1496) — held, all of it, under the
    // shared map lock that every reader queues behind. Route formation over M bindings was
    // O(M x N) for it; at M = N = 10^6 that is ~200 s of pure scan.
    const std::uint32_t memo = v->slot_memo_;
    if (memo != vertex_t::kNoSlotMemo && memo < vertex_slots_.size() && vertex_slots_[memo] == v)
        return vertex_slot_t{.index = memo, .generation = gen};
    for (std::size_t i = 0; i < vertex_slots_.size(); ++i) {
        if (vertex_slots_[i] == v)
            return vertex_slot_t{.index = static_cast<std::uint32_t>(i), .generation = gen};
    }
    return std::nullopt;  // not this graph's vertex — defensive, unreachable via the API.
}

std::optional<vertex_slot_t> graph_t::vertex_slot_at(std::uint32_t index) const noexcept {
    // The MINT keeps the shared hold, so it never depends on the ORDER of a retire's steps.
    // A revival does not bump, so a mint that read the bumped generation off a vertex still
    // flagged registered would stamp the SUCCESSOR tenant's number onto an element (#603).
    // Today `retire_subtree` clears the registration BEFORE the bump, and the generation load
    // is an acquire of the bump's release, so a lock-free mint that saw the bump would also
    // see the placeholder. But that rests on one ordering inside `retire`, and
    // `revert_to_placeholder`'s ADR-0062 note asks for the bump before anything else: the
    // order that reopens the window. Under the hold, which a retire keeps unique throughout,
    // the mint sees a whole retire or none of it, in either order. `pair_hop_lock_free_test`
    // fails with the hold removed AND the bump moved first, and passes with either kept.
    // The honouring side needs no hold (#1939, argued in `deref_vertex_slot`).
    const std::shared_lock lock(map_mutex_);
    if (index >= vertex_slots_.size()) return std::nullopt;
    const vertex_t* const v = vertex_slots_[index];
    const std::uint32_t gen = v->retire_gen();
    if (gen == kGenerationSaturated) return std::nullopt;  // permanently unbindable (§4.4 r3)
    // A retired-but-not-yet-revived vertex is a PLACEHOLDER, and minting for one is how an
    // element outlives the tenancy it was issued against: refused on the side that ISSUES an
    // element as well as on the side that honours one — the same symmetry rule 3 needed. A
    // hop that cannot mint STRIPS the mint answer (§7.1 erratum 1) and the origin stays
    // canonical.
    if (!v->registered()) return std::nullopt;
    return vertex_slot_t{.index = index, .generation = gen};
}

std::optional<vertex_handle_t> graph_t::registered_vertex_at(std::uint32_t index) const noexcept {
    // LOCK-FREE (#1939): a door holds a SLOT, not an element, so there is no generation to
    // validate and none is issued. The index is append-only with a published size, so an
    // in-range slot is a written one; a placeholder is no door.
    if (index >= vertex_slots_.size()) return std::nullopt;
    vertex_t* const v = vertex_slots_[index];
    if (!v->registered()) return std::nullopt;
    std::atomic_thread_fence(std::memory_order_acquire);  // pairs with `fill`'s release store
    return handle_of(v);
}

bool graph_t::allows(vertex_handle_t v, std::string_view caller, acl_right_t right) const {
    vertex_t* const vx = v.get();
    return vx != nullptr && acl_allows(vx, caller, right);
}

std::optional<vertex_handle_t> graph_t::deref_vertex_slot(std::uint32_t index,
                                                          std::uint32_t generation) const noexcept {
    // LOCK-FREE (#1939): the PAIR arm of a hop takes no graph lock. The index is append-only
    // with an atomically published size (ADR-0063's pattern), so a lookup is a bounds check,
    // a slot load and a generation compare.
    //
    // Bounds check (RFC-0024 §5.1 step 1). Out of range is the only way the deref itself
    // could fault, and it cannot get past here.
    if (index >= vertex_slots_.size()) return std::nullopt;
    vertex_t* const v = vertex_slots_[index];
    // A SATURATED element is refused whatever the slot says (RFC-0024 §4.4 rule 3), and it
    // is refused HERE and not only at the mint. Everywhere below the ceiling "generations
    // only ever move forward" is the whole guard: a stale element compares lower and can
    // never become valid again. At the ceiling the counter stops, so that argument stops
    // too — a saturated element would keep matching its slot through every subsequent
    // retire and revive, delivering tenant A's operations into tenants B, C, D … forever
    // with no drop ever. That is #603's misroute with the guard in place of the address,
    // which is precisely what rule 3 exists to close, so "permanently unbindable" has to be
    // enforced on the side that HONOURS an element, not only on the side that issues one.
    //
    // Both halves live in `bound_generation_matches`, a total function, so the ceiling clause
    // is exercised by static_assert rather than by a test that would need 2^32 retirements.
    //
    // Generation compare (§5.1 step 2). A mismatch means the vertex was retired (and
    // possibly re-created for a DIFFERENT owner) since the mint, so the answer is discarded
    // rather than delivered into whatever now occupies the address.
    const std::uint32_t v_gen = v->retire_gen();
    if (!bound_generation_matches(v_gen, generation)) return std::nullopt;
    // A retired-but-not-yet-revived vertex is a PLACEHOLDER: invisible to find/read, so the
    // bound form must not be the one spelling that reaches it. That covers the
    // never-registered intermediates too, which hold slots (they are vertex_t allocations) but
    // are no address.
    //
    // The generation is read AGAIN after the registration test, and that second read is what
    // the shared hold used to provide. A retire clears the registration and bumps the
    // generation; a revival sets the registration again. A reader that saw the old generation and
    // then the REVIVED registration has its second read ordered after the bump (the revival's
    // release store is what it acquired), so it refuses, instead of honouring a stale element
    // against the successor tenancy (#603).
    if (!v->registered()) return std::nullopt;
    std::atomic_thread_fence(std::memory_order_acquire);  // pairs with `fill`'s release store
    if (v->retire_gen() != v_gen) return std::nullopt;
    // Authorization is NOT settled here (§6.2): the caller's op re-evaluates acl_allows at
    // this vertex, for its own right, exactly as the canonical spelling does.
    return handle_of(v);
}

result_t<void> graph_t::retire(vertex_handle_t vh, std::size_t reserved, retire_room_t* room) {
    vertex_t* root = vh.get();
    // A handle from an earlier registration names one already retired: retiring it again is
    // the idempotent no-op RFC-0009 §B makes it, and the vertex's new tenant, if any, is not
    // touched (#3428). The graph root has no parent and is not a retirable vertex.
    if (root == nullptr) return {};
    if (root->parent() == nullptr) return std::unexpected(status_t::INVALID_PATH);

    // The caller's room, drawn at registration (`register_vertex_key`), else one drawn now.
    retire_room_t own(*this);
    retire_room_t& r = room != nullptr ? *room : own;
    // The subtree's keys are exactly the sweep-set entries that start with its root's key (a
    // parent's key is a byte-prefix of every descendant's), so one rendered key is the whole
    // cleanup list — rendered BEFORE anything changes, so a refusal retires nothing (#1778).
    mem::bytes_t& lo = r.key_;
    if (!try_build_key(root, lo)) {
        refused_retire_.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(status_t::BACKPRESSURE);
    }
    gone_edges_t& gone = r.gone_;  // the slot tables the retirement dropped (#1816, #1778)
    {
        const auto lock = lock_map_exclusive();
        // The caller's reserved park slots become this retirement's room; a refusal below
        // hands them back, so they are consumed exactly when the call succeeds.
        // A room's park entries (value seams that were below a sealed vertex) count as named.
        const std::size_t room_seams = std::exchange(r.seams_, 0);
        reserved += room_seams;
        assert(park_tail_.reserved >= reserved && "retire: more slots named than reserved");
        park_tail_.reserved -= reserved;
        // Idempotent (§B.4): an already-retired / never-filled placeholder is a no-op.
        if (!root->registered()) return {};
        // One edge-table entry per vertex the walk can visit and one park entry per value seam
        // it will detach, reserved BEFORE anything changes, so a refusal retires nothing and the
        // walk below cannot fail halfway (#1778). Under the unique map lock no seam can come or go.
        std::size_t n = 1;
        std::size_t seams = std::size_t{root->has_value_seam()};
        root->for_each_descendant([&n, &seams](vertex_t& x) {
            ++n;
            seams += std::size_t{x.has_value_seam()};
        });
        if (!gone.reserve(n) || !park_room(seams)) {
            park_tail_.reserved += reserved;
            r.seams_ = room_seams;  // still the room's, for a retry
            refused_retire_.fetch_add(1, std::memory_order_relaxed);
            return std::unexpected(status_t::BACKPRESSURE);
        }
        const std::size_t parked_before = park_.size();
        retire_subtree(root, gone);
        // Close the epoch AFTER every seam above is unpublished: a router frame that loaded
        // one of them is online at this epoch or older, and collect() waits it out.
        const std::uint32_t epoch = detail_qsbr::advance();
        for (std::size_t i = parked_before; i < park_.size(); ++i) park_[i].epoch = epoch;
    }
    // Each dropped edge gives its admission record back (#2814), outside every graph lock: an
    // edge is reported exactly twice over its life, and retirement is one of its ends (#1816).
    // The tables themselves are destroyed with the room — outside the locks too.
    // The walk above already unwound the listener count, so what goes back here is its link
    // hold and its session charge (#1841), the producer having just retired, so the
    // event names none. An edge with no link or no session gives back nothing on that side.
    for (const detached_edges_t& table : gone)
        table.for_each_edge([this](const pub_edge_t& e) { release_admission(e.remote, nullptr); });
    // Drop the retired vertices from the sweep sets — AFTER releasing the map lock, so the
    // sweep lock is not held across the retire walk. A stale entry would otherwise (a) leak, and
    // worse (b) silently re-enroll a revived vertex into UNCONDITIONAL sweeping through the leaked
    // key, overriding the IF_NEWER reset revert_to_placeholder just applied. A concurrent sweep
    // tolerates a not-yet-erased key: find_ptr skips the unregistered vertex, so delivery never
    // lands on a retired one either way.
    //
    // Between the unlock and this lock another thread may register under the subtree and
    // enroll or mark the newcomer (#1884), so the run is filtered, not erased whole: each
    // entry names its vertex, and the entry goes only when that vertex no longer belongs in
    // the set. The retire walk above reset every retired vertex to IF_NEWER and dropped its
    // pending-mark hint; only a newcomer's own mode store or mark puts either back, and both
    // happen under the sweep lock held here. So an UNCONDITIONAL entry whose vertex is not
    // UNCONDITIONAL is the retiree's, and a pending entry whose hint is down is too. The
    // window is closed.
    {
        const std::lock_guard slock(sweep_mutex_);
        const auto [ui, uj] = subtree_run(unconditional_, mem::as_span(lo));
        (void)unconditional_.erase_if(ui, uj, [](const key_set_t::entry_t& e) {
            return e.value->delivery_mode() != delivery_mode_t::UNCONDITIONAL;
        });
        const auto [pi, pj] = subtree_run(pending_, mem::as_span(lo));
        pending_count_.fetch_sub(
            pending_.erase_if(
                pi, pj, [](const key_set_t::entry_t& e) { return !e.value->has_pending_mark(); }),
            std::memory_order_relaxed);
    }
    return {};
}

/**
 * @brief Free every parked value seam and run every parked release that no router frame can
 *        still reach — the embedder-called other end of retirement's park (#576).
 *
 * One QSBR horizon covers the whole call, taken BEFORE the map lock: its fence is paid once
 * and never under the lock (with the asymmetric fence, its `membarrier` only when a scan after
 * the fence finds a ripe front). An entry parked after it waits for the next call (qsbr.hpp
 * §qsbr_horizon). Epochs grow in park order, so the ripe entries are a prefix of the park. They
 * are taken in stack-sized batches under the map lock, which draws nothing, and freed outside it.
 */
void graph_t::collect() {
    // From a callback, nothing: a release may join a thread that is waiting on this one. The
    // parked links are left for the next call from an application thread.
    if (tr::net::on_callback_thread()) return;
    constexpr std::size_t kBatch = 16;
    const detail_qsbr::horizon_t h = detail_qsbr::horizon([this](const detail_qsbr::horizon_t& h0) {
        const std::shared_lock lock(map_mutex_);
        return park_.size() != 0 && h0.past(park_[0].epoch);
    });
    std::size_t used = 0;  // the most the park held, parked or reserved, during this call
    for (;;) {
        std::array<retired_callback_t, kBatch> taken{};
        std::size_t n = 0;
        {
            // Under the map lock: nothing but the take, one compare per entry. The lock is what
            // serialises us against retire_subtree's append; no user code runs under it.
            const auto lock = lock_map_exclusive();
            auto& p = park_;
            used = std::max(used, p.size() + park_tail_.reserved);
            for (; n < kBatch && n < p.size() && h.past(p[n].epoch); ++n) taken[n] = p[n].release;
            p.erase_front(n);
            // The last batch gives back what the interval since the previous call did not use:
            // a burst of retires does not hold its high-water block for the life of the graph,
            // and a park that fills to the same level between every two calls keeps its block
            // instead of regrowing it each time. `used` covers the room promised to a later
            // park_reserved; a refused smaller block keeps the park as it is.
            if (n < kBatch) p.shrink(used);
        }
        // Freed HERE — outside every graph lock, on the caller's thread. So a release may
        // re-enter the graph, and a slow one blocks no reader or writer.
        for (std::size_t i = 0; i < n; ++i) free_parked(park_.source(), taken[i]);
        if (n < kBatch) return;
    }
}

result_t<void> graph_t::park_release(retired_callback_t release) {
    if (const result_t<void> r = reserve_park(); !r) return r;
    park_reserved(release);
    return {};
}

bool graph_t::park_room(std::size_t n) noexcept {
    // Room for every entry parked or reserved, plus @p n more. A park that must grow takes at
    // least twice its capacity, so a run of retires (or of per-connection reservations)
    // between two collect() calls copies the park a logarithmic number of times, not once
    // each (#2845); a need that fits draws nothing. The fallback to exact growth means a
    // source refusal comes only where exact growth would be refused too. Every growth of the
    // park is drawn here, from the source the constructor gave it.
    // The bound (`kParkEntries`) is checked here and nowhere else: past it the growth is
    // refused, never served by evicting an entry. Doubling never grows the block past it.
    const std::size_t want = park_.size() + park_tail_.reserved + n;
    const std::size_t cap = park_.capacity();
    const std::size_t grown =
        std::min(kParkEntries, std::max(want, std::size_t{want > cap} * 2 * cap));
    return want <= kParkEntries && (park_.reserve(grown) || park_.reserve(want));
}

result_t<void> graph_t::reserve_park(std::size_t n) {
    const auto lock = lock_map_exclusive();
    if (!park_room(n)) {
        refused_park_.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(status_t::BACKPRESSURE);
    }
    park_tail_.reserved += n;
    return {};
}

void graph_t::unreserve_park(std::size_t n) noexcept {
    const auto lock = lock_map_exclusive();
    assert(park_tail_.reserved >= n && "unreserve_park without as many reservations");
    park_tail_.reserved -= n;
}

void graph_t::park_reserved(retired_callback_t release) noexcept {
    const auto lock = lock_map_exclusive();
    assert(park_tail_.reserved != 0 && "park_reserved without a reservation");
    --park_tail_.reserved;
    // A null hook has nothing to run, so nothing is parked. It must not be: a null hook is how
    // `retire` marks a value seam, and collect() would free the caller's context as one.
    if (release.release == nullptr) return;
    // The caller has unpublished what @p release frees; this closes the epoch after it. The
    // reservation kept room for it, so the append cannot be refused.
    (void)park_.push_back({release, detail_qsbr::advance()});
}

std::size_t graph_t::parked_seam_count() const {
    const std::shared_lock lock(map_mutex_);
    std::size_t n = 0;
    for (const parked_t& e : park_) n += e.release.release == nullptr;
    return n;
}

std::size_t graph_t::park_capacity() const {
    const std::shared_lock lock(map_mutex_);
    return park_.capacity();
}

// ---- The per-link departure index's doors (#1071). The index itself — its slots, the
// carry, the name scan — is `link_index_t` (link_index.cpp, #1710); `graph_t` keeps only
// the evictions below, because they walk the vertex tree under the map lock.

std::size_t graph_t::link_index_name_lookups() const { return link_index_.name_lookups(); }

link_id_t graph_t::intern_link(std::string_view link_name) { return link_index_.intern(link_name); }

link_id_t graph_t::intern_link_hinted(std::string_view link_name, std::uint32_t& hint) {
    return link_index_.intern_hinted(link_name, hint);
}

void graph_t::release_link(link_id_t token) { link_index_.release(token); }

std::size_t graph_t::link_edge_candidates(std::string_view link_name) const {
    return link_index_.candidate_count(link_name);
}

std::size_t graph_t::evict_link_edges(std::string_view link_name, link_pair_t link,
                                      std::optional<vertex_handle_t> landed) {
    // Two-phase, per the graph.hpp lock-order docs — but the first phase is now an INDEX
    // LOOKUP rather than a walk of the whole vertex tree (#1071). What it replaced collected
    // every vertex in the graph holding any subscriber edge, into a global-heap vector sized
    // to that set, on a path whose caller is a peer hanging up: one browser tab's departure
    // was priced by every other peer's subscriptions, on the ESP-IDF link's shared HTTP
    // server task. The candidates here are exactly the vertices THIS link ever subscribed
    // on, and the list is the index's own entry moved out, so the path allocates nothing.
    //
    // The second phase is unchanged and still carries the whole locking argument: evict per
    // vertex, each under its own stripe lock inside a FRESH shared map hold. The per-vertex
    // hold makes the {clear edges, unwind counters} pair atomic against a concurrent
    // retire() (unique map lock), which reads own_subs() before zeroing it — interleaving
    // there would double-subtract descendants' listeners_above_. Between vertices everything
    // may interleave: a vertex retired meanwhile has an empty edge list (k == 0, no-op), and
    // a subscribe admitted meanwhile for a DEAD link is the pre-existing races' window,
    // resolved by the transport calling this hook after the link stopped delivering — the
    // index does not change that window, because it is populated at the same own_subs bump
    // the old walk's predicate read (see link_index_t).
    //
    // The empty key still matches nothing (#1056), one step earlier than before: it is now
    // refused at the index instead of per vertex.
    if (link_name.empty()) return 0;
    // One connection of a link whose connections follow one another under its name (its
    // epoch, `link_epoch_t`) is narrower than the name: the link's other edges stay, so the
    // entry is COPIED, as `evict_route_edges` copies it, and stays for the link's own departure.
    const bool whole = link.peer.index != net::link_epoch_t::kIndex;
    const mem::block_array_t<vertex_t*> candidates = link_index_.candidates(link_name, whole);
    std::size_t total = 0;
    std::size_t routed = 0;  // the edges that held `link` (#1816), given back below
    const auto evict_at = [&](vertex_t* v) {
        const std::shared_lock lock(map_mutex_);
        std::size_t quiet = 0;  // suspended edges were never counted (#1533)
        const std::size_t k = v->evict_link_edges(link_name, link, routed, quiet);
        // The k-fold note_subscribers, under the same shared hold as the clear (RFC-0005
        // bookkeeping: descendants' writes stop bubbling here). A stale index entry, whose
        // vertex's edges went individually, evicts nothing and moves nothing.
        note_subscribers(v, -static_cast<std::int32_t>(k - quiet));
        total += k;
    };
    for (vertex_t* v : candidates) evict_at(v);
    // The landed vertex last, and unconditionally: a vertex the walk above already evicted
    // finds nothing left to clear, and one the index no longer names is the case it is for.
    if (landed) evict_at(landed->get());
    // Outside every graph lock: the receiver takes its own control-plane lock (#1816).
    hold_link(link, false, routed);
    // A connection's departure ends only the edges made in it: their charges go back one by
    // one, and the session, which the link's own edges still hold, does not end.
    if (!whole) {
        release_edges({}, link_name, nullptr, total);
        return total;
    }
    // The session's teardown event (#1841), once per departure and whatever it held: the
    // embedder refunds the session's whole charge here instead of tracking each edge.
    (void)session_event(session_event_t::kind_t::END, link_name, nullptr, {});
    return total;
}

std::size_t graph_t::evict_route_edges(std::string_view link_name, link_pair_t link,
                                       std::span<const std::byte> route_wire) {
    // Byte-for-byte the evict_link_edges discipline (see its comment): snapshot under one
    // shared hold, evict per vertex under a fresh shared hold + the vertex's stripe lock,
    // unwind the RFC-0005 bookkeeping by exactly the count each vertex reports. Only the
    // per-vertex predicate differs — link AND stored-route equality instead of link alone.
    if (link_name.empty() || route_wire.empty()) return 0;
    // Same index, same saving as its whole-link sibling — but the entry is COPIED, not
    // taken: this reclaims only the edges matching one route, so the link keeps whatever
    // else it holds and must stay indexed for its eventual teardown.
    // Classify the echo's form ONCE, here, where wire types are spoken: a `PATH` whose body
    // opens with an escape record is element-spelled — a refused reverse-list delivery
    // (RFC-0024 §7.1 amendment 1, spelled per RFC-0029 §4.2) — and matches the stored
    // reverse chain's emitted suffix; a canonical route opens with a NAME and runs the
    // byte-equal match. The 4-byte header is the grammar's (`PATH` is never `opt.LL`).
    const bool bound_echo =
        route_wire.size() > 4 &&
        static_cast<wire::type_t>(std::to_integer<std::uint8_t>(route_wire[0])) ==
            wire::type_t::PATH &&
        std::to_integer<std::uint8_t>(route_wire[4]) == wire::kPackedEscapeLen;
    const mem::block_array_t<vertex_t*> candidates =
        link_index_.candidates(link_name, /*take=*/false);
    std::size_t total = 0;
    for (vertex_t* v : candidates) {
        const std::shared_lock lock(map_mutex_);
        std::size_t quiet = 0;
        const std::size_t k = v->evict_route_edges(link, route_wire, bound_echo, quiet);
        note_subscribers(v, -static_cast<std::int32_t>(k - quiet));
        total += k;
    }
    // Every match was keyed on its delivery link, so every one held `link` (#1816) and was
    // charged to `link_name` as its session (#1841): both go back, one edge at a time.
    release_edges(link, link_name, nullptr, total);
    return total;
}

result_t<vertex_handle_t> graph_t::find_or_create(std::span<const std::byte> key,
                                                  std::string_view caller,
                                                  function_ref_t<const view::rope_t&()> payload) {
    result_t<vertex_t*> p = find_or_create_ptr(key, caller, payload);
    if (!p) return std::unexpected(p.error());
    return handle_of(*p);
}

result_t<void> graph_t::hide_from_enumeration(vertex_handle_t vh) {
    // The UNIQUE map lock, the same one `fill` / `mark_unregistered` take: the bit is read by
    // every `:children[]` walk under the SHARED lock, so writing it under the unique lock is
    // what keeps a listing from being gathered half-hidden. It is set once, at mint, on a
    // control-plane path — nothing here is hot. The handle is checked under it (#3428).
    const auto lock = lock_map_exclusive();
    vertex_t* const v = vh.get();
    if (v == nullptr || !v->registered()) return std::unexpected(status_t::NOT_FOUND);
    v->mark_enumeration_hidden();
    return {};
}

result_t<vertex_t*> graph_t::find_or_create_ptr(std::span<const std::byte> key,
                                                std::string_view caller,
                                                function_ref_t<const view::rope_t&()> payload) {
    if (vertex_t* v = find_ptr(key)) return v;
    // RFC-0030 §7.1: a miss creates nothing, whatever the write's origin. The `mkdir -p` walk
    // that stood here (RFC-0005 §D) is gone, and with the hook policy closed (the default)
    // this is the whole of the miss arm.
    if constexpr (!config_t::kCreationHooks) return std::unexpected(status_t::NOT_FOUND);
    // §7.2: walk shallowest-first; a missing level is decided by its parent's hook, and a level
    // the hook created is the parent of the next. Validate the whole key FIRST: raggedness is
    // found at the LAST record, so a walk that created as it went would let a hook materialize
    // the valid prefix of an illegally-spelled key before refusing it (#436). The walk stores
    // nothing between levels (#1139/#873).
    const key_view_t kv{key};
    if (!kv.for_each_level([](key_view_t) noexcept { return true; }))
        return std::unexpected(status_t::INVALID_PATH);
    vertex_t* parent = root();
    std::optional<status_t> failed;
    (void)kv.for_each_level([&](key_view_t level) {
        const std::span<const std::byte> pk = level.bytes();
        if (vertex_t* const child = find_ptr(pk)) {
            parent = child;
            return true;
        }
        // The WRITE gate (RFC-0036 §3.2: creating is a write to the parent) runs before the
        // payload is asked for, so a writer the parent's ACL
        // denies provokes no draw (a span-delivered remote payload is copied to be shown).
        const creation_hook_t hook = creation_hook_for(parent);
        const view::rope_t* value = nullptr;
        if (!hook)  // no hook here: the miss is the answer
            failed = status_t::NOT_FOUND;
        else if (!acl_allows(parent, caller, acl_right_t::WRITE))
            failed = status_t::PERMISSION_DENIED;
        else if ((value = &payload())->total_length() == 0)  // the payload could not be held
            failed = status_t::BACKPRESSURE;
        else if (const result_t<void> r = hook(handle_of(parent), pk, caller, *value); !r)
            failed = r.error();
        else if ((parent = find_ptr(pk)) == nullptr)  // the hook said yes and made nothing
            failed = status_t::NOT_FOUND;
        return !failed;
    });
    if (failed) return std::unexpected(*failed);
    return parent;  // the deepest level: found, or created by its parent's hook
}

std::uint64_t graph_t::target_canonical_resolves() const noexcept {
    return instrument_.resolve_count();
}

std::uint64_t graph_t::ancestor_walks() const noexcept { return instrument_.walk_count(); }

graph_t::delivery_drops_t graph_t::delivery_drops() const noexcept {
    return {.no_target = drops_no_target_.load(std::memory_order_relaxed),
            .denied = drops_denied_.load(std::memory_order_relaxed),
            .out_of_memory = drops_oom_.load(std::memory_order_relaxed),
            .fan_out_truncated = drops_truncated_.load(std::memory_order_relaxed)};
}

void graph_t::count_drop(drop_reason_t why, std::uint64_t n) noexcept {
    // The one counting door (#896). Exhaustive on purpose — no default: a new reason
    // must choose a counter here, it cannot fall through into silence, which is the
    // exact failure this centralization is fixing.
    switch (why) {
        case drop_reason_t::NO_TARGET:
            drops_no_target_.fetch_add(static_cast<std::size_t>(n), std::memory_order_relaxed);
            return;
        case drop_reason_t::DENIED:
            drops_denied_.fetch_add(static_cast<std::size_t>(n), std::memory_order_relaxed);
            return;
        case drop_reason_t::OUT_OF_MEMORY:
            drops_oom_.fetch_add(static_cast<std::size_t>(n), std::memory_order_relaxed);
            return;
        case drop_reason_t::FAN_OUT_TRUNCATED:
            drops_truncated_.fetch_add(static_cast<std::size_t>(n), std::memory_order_relaxed);
            return;
    }
}

void graph_t::count_snapshot_drops(const vertex_t::snapshot_drops_t& drops) noexcept {
    // ONE cause since #1448: the per-edge copy cannot fail any more (the cold half is a
    // refcount share, not an owning string copy), so the snapshot's only shed is the
    // wide-fan-out capacity degrade. OUT_OF_MEMORY as a DELIVERY cause is unaffected —
    // the target leg's store (a declined slot, ring or clone) still reports it.
    if (drops.truncated != 0) count_drop(drop_reason_t::FAN_OUT_TRUNCATED, drops.truncated);
}

/**
 * @brief Record a store's sheds as delivery drops — out of line ON PURPOSE.
 *
 * `noinline` keeps `dispatch_edge_target` at its pinned shape: RFC-0028 slice 10 moved
 * graph.cpp's inline budget and GCC began inlining this whole body (the own-subs-wide
 * multiply) into the per-target leg, +43 B on a symbol the ratchet holds flat. As a call it
 * is the one-test early return on a clean write, exactly as before.
 */
[[gnu::noinline]] void graph_t::count_store_drops(vertex_t* v,
                                                  const vertex_t::store_drops_t& drops) noexcept {
    if (!drops.any()) return;  // the clean write pays exactly this test
    // Two sheds now, both at the RECEIVER's ring and both under RFC-0025 §4.4's best-effort
    // arm. `ring_shed` is drop-oldest: the admission was funded by evicting queued entries,
    // each one a delivery the consumer will never see and each one a
    // `tr::flow::address_shift_gap` point (surfaced in order by the drain). `ring_append` is
    // the floor case — the source could not fund the entry even with the ring emptied.
    // Counting BOTH is what keeps the §4.4 promise that every loss is accounted; a shed with
    // no accounting is non-conforming, and silence is the one forbidden behaviour.
    //
    // A shed STREAM ring append under memory pressure. For a STREAM the drain IS the fan-out,
    // so the entry that never entered the ring is a delivery every subscriber loses — counted
    // at the width it sheds, one per subscriber, never one per event. Same width, same cause
    // and same reasoning as the handler notify-clone leg that sheds a whole fan-out.
    //
    // own-subs-wide by DECISION, not by oversight: the ancestor legs a bubble would also have
    // served stay uncounted because #854's close ruling dropped ancestor-leg drop
    // instrumentation outright. A vertex with no subscribers of its own counts nothing, which
    // is why this is guarded rather than a bare add of zero.
    const std::uint64_t lost = (drops.ring_append ? 1U : 0U) + drops.ring_shed;
    if (const std::uint64_t n = v->own_subs(); n != 0)
        count_drop(drop_reason_t::OUT_OF_MEMORY, n * lost);
}

void graph_t::note_subscribers(vertex_t* v, std::int32_t delta) {
    // The caller holds the map lock across this AND the slot change it counts — shared, or the
    // unique hold retirement already has — so the pair is one step against the unique-lock
    // writers. Vertex creation: a newborn either sees the moved own_subs_ in its creation-time
    // sum or is already linked and walked here, never both. Retirement: it reads own_subs()
    // and takes the slot table under its unique hold, so it sees a count and a table that
    // agree. Counters are atomics. The descendants are exactly v's child-link subtree
    // (ADR-0057), placeholders included, so a later fill inherits a correct count. A zero delta
    // (a toggle, a replace that changed no count, a vertex with no delivering edge) walks
    // nothing, and touches no edge block, which a vertex never subscribed to does not have.
    if (delta == 0) return;
    v->bump_own_subs(delta);
    // Iterative (vertex_t::for_each_descendant): this was self-recursion at ~208 B a frame, and
    // graph depth is a peer-chosen segment count -- see #690 and that function's docs.
    v->for_each_descendant([delta](vertex_t& c) { c.bump_listeners_above(delta); });
}

bool graph_t::clear_subscriber_slot(vertex_t* v, std::size_t slot, std::uint32_t expect,
                                    std::string_view caller, std::string_view link,
                                    void** retired_ctx) {
    // ONE out-of-line clear for both doors, so `vertex_t::clear_edge` is compiled once rather
    // than inlined here and again out of line in graph_fields.cpp (#1711, rv32 flash).
    //
    // The observer's view of the departing edge must be taken BEFORE the clear — clear_edge
    // RECLAIMS the slot's stored SUBSCRIBER, so afterwards there is nothing left to name the
    // target with. Skipped entirely with no observer installed (observing_subscriptions).
    const view::view_t cleared_tlv =
        observing_subscriptions() ? v->edge_source(slot).value_or(view::view_t{}) : view::view_t{};
    remote_ptr_t retired_remote;
    bool was_suspended = false;
    {
        // The slot and the count change under ONE shared map hold, as set_suspended and
        // evict_link_edges take them: a retire in between would count the cleared edge and
        // then see it uncounted a second time. RFC-0005 counts delivering edges only, so a
        // suspended one gives nothing back.
        const std::shared_lock lock(map_mutex_);
        if (!v->clear_edge(slot, expect, retired_ctx, &retired_remote, &was_suspended))
            return false;
        note_subscribers(v, -static_cast<std::int32_t>(!was_suspended));
    }
    // The rest of the cleared edge's admission record (#2814): its link hold (#1816) and its
    // session charge (#1841).
    release_admission(retired_remote, v);
    // Only a slot that WAS active is an unsubscribe; clearing an already-empty one changed
    // nothing and must not be reported as a removal. The event names the cleared edge's session
    // and its generation, which the clear landed only on (`expect`).
    notify_subscription(sub_event_t::kind_t::REMOVED, v, caller, link, retired_remote, cleared_tlv,
                        slot, expect);
    return true;
}

vertex_t* graph_t::find_ptr(std::span<const std::byte> key) const {
    const std::shared_lock lock(map_mutex_);
    // O(segments) Composite child walk from the root (ADR-0057); a placeholder terminus
    // (an unregistered intermediate) is "no such vertex", as under the flat map.
    vertex_t* node = root();
    std::size_t i = 0;
    while (i < key.size()) {
        const std::size_t e = segment_end(key, i);
        node = node->child_by_record(key.subspan(i, e - i));
        if (node == nullptr) return nullptr;
        i = e;
    }
    // The returned raw pointer is used by callers OUTSIDE this shared_lock. That is
    // sound only because the tree is insert-only (see root_'s declaration): each
    // vertex_t is owned by its parent via a non-moving unique_ptr allocation and is
    // never destroyed while the graph lives. `retire()` (RFC-0009) upholds this — it
    // marks a vertex unregistered and EMPTIES it (re-virginize), but never detaches or
    // frees, so a held handle stays dereferenceable. Any future reclamation still needs
    // a real lifetime scheme (refcount / epoch); a bare detach would dangle these.
    return node->registered() ? node : nullptr;
}

bool graph_t::try_build_key(const vertex_t* v, mem::bytes_t& out) noexcept {
    // Render-on-demand full key (ADR-0057): ancestors' packed records concatenated
    // root-down. Parent links and name bytes are immutable — no lock. Two passes: size,
    // then one exact block filled deepest-record-last. A refusal leaves `out` empty, so a
    // writer-thread mark/drain leg drops or defers (#477) and a wiring caller answers
    // BACKPRESSURE (#1778) — never an abort.
    std::size_t total = 0;
    for (const vertex_t* n = v; n->parent() != nullptr; n = n->parent()) total += n->name().size();
    out.clear();
    if (!out.resize_for_overwrite(total)) return false;
    std::size_t w = total;
    for (const vertex_t* n = v; n->parent() != nullptr; n = n->parent()) {
        const std::span<const std::byte> rec = n->name();
        w -= rec.size();
        std::memcpy(out.data() + w, rec.data(), rec.size());
    }
    return true;
}

std::optional<vertex_handle_t> graph_t::find(std::span<const std::byte> key) const {
    vertex_t* p = find_ptr(key);
    if (p == nullptr) return std::nullopt;
    return handle_of(p);
}

share_hint_t graph_t::share_hint(vertex_handle_t v) const noexcept {
    const vertex_t* const vx = v.get();
    return vx != nullptr ? vx->share_hint() : share_hint_t::DEFAULT;
}

retention_t graph_t::retention(vertex_handle_t v) const noexcept {
    const vertex_t* const vx = v.get();
    return vx != nullptr ? vx->retention() : retention_t::NONE;
}

result_t<void> graph_t::set_policy(vertex_handle_t v, vertex_policy_t policy) {
    // The unique map lock, the hold registration and retirement take (#2669): a vertex no longer
    // registered is a placeholder whose members the next registration at its path names its
    // unset ones with, so a policy landing there would reach that occupant. Refused like the
    // other owner-side verbs, and so is a handle from an earlier registration, checked under
    // the hold (#3428). `apply_policy` runs under this hold at registration too.
    const auto lock = lock_map_exclusive();
    vertex_t* const vx = v.get();
    if (vx == nullptr || !vx->registered()) return std::unexpected(status_t::NOT_FOUND);
    // Only the members the caller names move (#2239): every other one is named with what the
    // vertex holds, which is legal by construction.
    policy.retention = policy.retention.value_or(vx->retention());
    if (!policy_legal(vx->role(), policy)) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    name_unset(policy, *vx);
    // The key is rendered only for a mode that moves; it is scratch, so a refusal here leaves
    // nothing either.
    mem::bytes_t key(*tables_);
    const bool mode_moves = vx->delivery_mode() != *policy.delivery_mode;
    if ((mode_moves && !try_build_key(vx, key)) ||
        !apply_policy(vx, vx->role(), std::move(policy),
                      mode_moves ? mem::as_span(key) : std::span<const std::byte>{}))
        return std::unexpected(status_t::BACKPRESSURE);
    return {};
}

result_t<void> graph_t::set_intent_document(vertex_handle_t v, std::string_view doc) {
    // The unique map lock, the hold registration and retirement take (#2669): a vertex no longer
    // registered is refused, so a document cannot outlive the retirement that cleared it and
    // reach the next occupant at the address. Refused like `set_policy`.
    const auto lock = lock_map_exclusive();
    vertex_t* const vx = v.get();
    if (vx == nullptr || !vx->registered()) return std::unexpected(status_t::NOT_FOUND);
    if (!store_intent_document(vx, doc)) return std::unexpected(status_t::BACKPRESSURE);
    return {};
}

bool graph_t::store_intent_document(const vertex_t* v, std::string_view doc) noexcept {
    // A clear never draws a node: an address with none has nothing to clear.
    intent_document_node_t* const n =
        doc.empty() ? intent_documents_.find(v) : intent_documents_.find_or_make(v);
    if (n == nullptr) return doc.empty();
    const std::lock_guard lock(vertex_stripe_of(v).m);
    n->doc = doc;
    return true;
}

bool graph_t::emit_intent_document(const vertex_t* v, mem::bytes_t& out) const noexcept {
    const intent_document_node_t* const n = intent_documents_.find(v);
    if (n == nullptr) return true;
    // Copied under the stripe lock the writer takes, so once a clear or a replacement returns
    // no read touches the old bytes.
    const std::lock_guard lock(vertex_stripe_of(v).m);
    return n->doc.empty() || wire::emit_name_value(out, "doc", n->doc);
}

/**
 * @brief Apply a (legal) policy all-or-nothing (#1883), skipping every member that already
 *        holds — so a default policy on a fresh vertex touches nothing and allocates nothing.
 *
 * Every block a member can be refused is drawn first (`vertex_t::stage_policy`, and the owned
 * field table built aside), then the delivery mode lands with its sweep-set entry when
 * @p mode_key names the vertex (an empty key: the mode does not move). Only then are the
 * members applied, and none of them can be refused any more: a refusal before that point
 * leaves blocks with no observable effect.
 *
 * Order matters in one place: the ring source is bound BEFORE the retention, because binding
 * drains the ring and a depth set first would be applied to a ring about to be emptied anyway;
 * either order is correct, this one does the drain once.
 */
bool graph_t::apply_policy(vertex_t* vx, role_t role, vertex_policy_t&& policy,
                           std::span<const std::byte> mode_key) {
    const bool ring_moves = std::pair(vx->ring_source(), vx->ring_reliable()) !=
                            std::pair(*policy.ring_source, *policy.ring_reliable);
    // A HANDLER is NONE by role and carries no bit for it. Only `N` touches the extension
    // block, so `N` is what draws a STREAM's (#2001), and a `NONE` vertex keeps neither slot
    // nor ring — nor, with no other member declared, any extension block at all.
    const retention_t retention = policy.retention.value_or(default_retention(role));
    // Compared as the build reads it, so a policy naming the build's default moves nothing.
    const bool hint_moves = vx->share_hint() != effective_share_hint(*policy.share_hint);
    // Owner-facing declaration (RFC-0010 §A.2) — a local host API, so no ACL gate. An owning
    // table is always (re)declared, so its values reset; a borrowed one already installed is
    // the same declaration and keeps its stored values; none declared over a table installed
    // uninstalls it. An empty span is the null one on both sides, so two empties compare equal.
    // An unset table arrives named as a view of the installed one (`name_unset`), so it moves
    // nothing (#2239).
    const app_fields_decl_t& fields = *policy.app_fields;
    if (fields.failed()) return false;  // its owning copy was refused at construction (#2288)
    const std::span<const app_field_slot_t> have = vx->app_field_slots();
    const std::span<const app_field_slot_t> want = fields.borrowed().slots();  // empty if owned
    const bool fields_move = !fields.owned().empty() || std::pair(have.data(), have.size()) !=
                                                            std::pair(want.data(), want.size());
    // Stage: a member that moves draws its blocks now. A ring or a field group already there
    // is kept, so staging one for a member that moves back to its default draws nothing.
    vertex_ext_t* e = nullptr;
    if (ring_moves || hint_moves || fields_move || retention == retention_t::N) {
        e = vx->stage_policy(ring_moves, fields_move, *tables_);
        if (e == nullptr) return false;
    }
    app_field_table_t built(*tables_);
    built.slots = want;  // a borrowed table is viewed in place and allocates nothing
    if (!vertex_t::build_owning_table(fields.owned(), built) ||
        (!mode_key.empty() && !apply_delivery_mode(vx, *policy.delivery_mode, mode_key)))
        return false;
    // Nothing below can be refused: every block is drawn and the mode has landed.
    if (ring_moves) (void)vx->set_ring_source(*policy.ring_source, *policy.ring_reliable, *tables_);
    if (role != role_t::HANDLER) (void)vx->set_retention(retention, *policy.depth, *tables_);
    if (hint_moves) (void)vx->set_share_hint(*policy.share_hint, *tables_);
    if (fields_move) vx->install_app_fields(*e, std::move(built));
    return true;
}

/** @brief Bytes the receiver ring currently holds reserved — the byte bound's observable. */
result_t<std::size_t> graph_t::ring_reserved_bytes(vertex_handle_t v) const {
    const vertex_t* const vx = v.get();
    if (vx == nullptr) return std::unexpected(status_t::NOT_FOUND);
    if (vx->role() != role_t::STREAM) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    return vx->ring_reserved_bytes();
}

/** @brief The cumulative gap census: how many shed points this receiver's ring has taken. */
result_t<std::uint64_t> graph_t::stream_gaps(vertex_handle_t v) const {
    const vertex_t* const vx = v.get();
    if (vx == nullptr) return std::unexpected(status_t::NOT_FOUND);
    if (vx->role() != role_t::STREAM) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    return vx->ring_gap_count();
}

namespace {
/** @brief The ACL gate's stack frame for a resolved subject token (#1781): past this many
 *         bytes the token spills to the graph's table source. */
constexpr std::size_t kSubjectFrameBytes = 64;
/** @brief How many times the ACL gate re-reads a subject hook slot whose publish is in flight
 *         before it refuses the caller (@ref tr::sink_slot_t::get_settled, which yields every
 *         64 reads). A publish is a handful of stores, so this is only ever approached by a
 *         publisher preempted inside one. */
constexpr std::uint32_t kHookSettleReads = 1U << 16;
}  // namespace

graph_t::gate_verdict_t graph_t::acl_judge(vertex_t* v, std::string_view caller,
                                           acl_right_t right) const {
    // The trusted channel is the EMPTY caller context — a local API call — settled FIRST,
    // before the hook slot is read and before the resolver runs (#905). It used to be a
    // resolver return value (`nullopt`), whose natural reading ("I cannot name this caller")
    // meant "grant everything", every gate included. A remote op carries the inbound link's
    // NAME, so it cannot spell this arm: it carries its caller through
    // `make_remote(src, caller)`. #974 was a second, since-deleted net-plane write path (the
    // COMPACT terminus, #1951) that once carried none: unattributed, it landed here and was
    // waved through every ACE. Any net-plane write path must carry a caller for that reason.
    // Ahead of the slot read (#3285): an owner-wired edge's delivery is one branch here, and a
    // `set_hook` republish it overlaps cannot drop it as UNDECIDED, since the verdict for the
    // owner never depended on the hook.
    if (caller.empty()) return gate_verdict_t::ALLOWED;
    // ONE coherent read of the {fn, ctx} pair for the whole gate (#1049) — never a
    // re-read at the call below, which is what let a concurrent install free the
    // std::function predecessor's captures under a gate that was already inside it.
    // The unset slot was answered by the inline presence test in `acl_allows`; one cleared
    // since reads back as no function, below.
    //
    // Installed, the gate reads a SETTLED slot: a reader that overlaps a `set_hook` republish
    // waits the publish out rather than reading the slot as unset. A slot that does not settle
    // within the bound refuses the caller, and is no answer about the caller's rights.
    const auto settled = subject_lookup_.get_settled(kHookSettleReads);
    if (!settled) return gate_verdict_t::UNDECIDED;
    const auto lookup = *settled;
    if (lookup.fn == nullptr)
        return gate_verdict_t::ALLOWED;  // cleared by the republish it waited out
    // The token lands in a stack frame first (#1781): a subject is a short name or id, so a
    // gated operation allocates nothing for it, and a longer one spills to the table source.
    std::array<std::byte, kSubjectFrameBytes> frame_bytes;
    mem::bump_source_t frame(frame_bytes, *tables_);
    mem::bytes_t token(frame);
    // The application's `now` for ACE expiry rides beside the token (RFC-0037): the library
    // reads no clock. A seam that leaves the sentinel supplies none, and leases fail closed.
    std::uint64_t now = kAceNowUnknown;
    // Every error refuses the caller (PERMISSION_DENIED). `ACCESS_DENIED` says the caller is
    // not a subject; any other code says the seam reached no answer this time.
    if (const auto named = lookup.fn(lookup.ctx, caller, token, now); !named) {
        constexpr gate_verdict_t kUnnamed[] = {gate_verdict_t::UNDECIDED, gate_verdict_t::REFUSED};
        return kUnnamed[named.error() == wire::err_t::ACCESS_DENIED];
    }
    const std::span<const std::byte> subject = mem::as_span(token);
    // The wildcard spelling is RESERVED in the subject-token space (#908): the wire has one
    // spelling for a subject, so a principal that could BE `EVERYONE@` is indistinguishable
    // from the wildcard ACE. Enforced HERE, which is the only site that invokes
    // the subject seam at all, rather than left to every integrator to blacklist — and
    // BEFORE the bearing-ancestor walk,
    // so a misconfigured resolver is refused at an unguarded vertex too. Fail closed, exactly
    // like the resolver's own error arm above.
    if (is_reserved_subject(subject)) return gate_verdict_t::REFUSED;
    const auto bit = static_cast<std::uint32_t>(right);
    // #361 §3: ACL state lives only on BEARING vertices (those with own ACEs). A bare
    // vertex walks the immutable parent chain LOCK-FREE (has_own_aces is an atomic;
    // parent links never change) to its nearest bearing ancestor and evaluates that
    // vertex's cached merge through the kAceInherit projection — which IS the bare
    // vertex's effective list (the filter is idempotent and order-preserving over
    // "own + inherited-ancestors"). No cache, no ext block, is ever allocated on the
    // bare descendant; RAM stops scaling as ancestors x descendants.
    // `v` is never null: every caller hands in a vertex it found or holds, and the walk stops
    // at the root, so it never steps past one either.
    vertex_t* bearer = v;
    while (bearer->parent() != nullptr && !bearer->has_own_aces()) bearer = bearer->parent();
    // No ACL anywhere up the chain (root excluded): open by default.
    gate_verdict_t verdict = gate_verdict_t::ALLOWED;
    if (bearer->parent() != nullptr) {
        const bool self = bearer == v;

        // The ADR-0050 cached effective-ACE merge, now held by the BEARER: the data-plane
        // check evaluates ONE pre-merged list (own ACEs + INHERIT-flagged ancestor ACEs,
        // evaluation order) — no per-operation ancestor rebuild. The walk runs only inside
        // the rebuild lambda, on the first check after a :acl write marked the bearer dirty
        // (subtree-precise via the ADR-0057 child links — see the `:acl` write in
        // graph_fields.cpp). The rebuild runs UNLOCKED (#361 §2 striped locks), taking each
        // ancestor's stripe one at a time. Root excluded (the flat-map walk never evaluated
        // the empty key); placeholder intermediates hold empty ACE lists, so merging them is
        // the no-op the old walk's skip was.
        // The merge arrives seeded with the bearer's own ACEs; each ancestor adds its
        // INHERIT-flagged ones, nearest first. A refused table refuses the caller (#2287): the
        // cache stays stale and the next check rebuilds, so it is no answer about the rights.
        verdict =
            bearer
                ->with_effective_aces(
                    *tables_,
                    [&](ace_table_t& merged) {
                        bool ok = true;
                        // `ancestor` is never null: it starts at the bearer's parent, non-null in
                        // this arm, and steps only to a non-null parent (#1685).
                        for (vertex_t* ancestor = bearer->parent(); ancestor->parent() != nullptr;
                             ancestor = ancestor->parent()) {
                            ok &= ancestor->with_aces([&merged](std::span<const ace_t> aces) {
                                return merged.append(aces, kAceInherit);
                            });
                        }
                        return ok;
                    },
                    // Inlined by attribute: with the expiry test below, GCC 13.3 would otherwise
                    // emit the evaluation out of line — one more call on every gate.
                    [&] [[gnu::always_inline]] (std::span<const ace_t> merged) {
                        // The application's `now` is used only when an ACE in the list can
                        // expire (#1685): `expires_ns == 0` never compares against it, so a list
                        // of standing grants (every gated forward hop that carries no lease) is
                        // evaluated the same whether or not the application supplied one, and `0`
                        // stands in for it.
                        const bool leased = std::ranges::any_of(merged, &ace_t::expires_ns);
                        // A bare descendant evaluates the INHERITABLE SUBSEQUENCE of the bearer's
                        // merge. Filtered in place (order-identical) rather than against a second,
                        // projected vector — see effective_acl_t::allows.
                        return static_cast<gate_verdict_t>(
                            effective_acl_t::allows(merged, subject, bit, leased ? now : 0,
                                                    self ? std::uint8_t{0} : kAceInherit));
                    })
                .value_or(gate_verdict_t::UNDECIDED);
    }
    // Recheck the vertex's registration after the gate, on the vertex in hand (vertices are
    // insert-only, so the pointer is still the caller's). Every operation found `v` registered
    // before it got here, but holds no lock since, and a retire reverts a vertex's ACEs with
    // the rest of its state, so the gate may have read the state of a vertex that is gone.
    // `retire_subtree` flips the whole subtree unregistered BEFORE it clears any ACEs (a
    // release store, then the release clear of the OWN_ACES bit and the stripe-locked clear of
    // the list), so a gate that read a cleared ACE sees the flag down here, through this fence,
    // and refuses. The root is the one vertex asked unregistered on purpose: it is the parent
    // of a top-level creation, and it is never registered and never retired.
    std::atomic_thread_fence(std::memory_order_acquire);
    if (!v->registered() && v->parent() != nullptr) return gate_verdict_t::REFUSED;
    return verdict;
}

void graph_t::mark_subtree_acl_dirty(vertex_t* v) {
    // Iterative (#690). Reached from the `:acl` write, so its depth is peer-chosen.
    v->mark_acl_cache_dirty();
    v->for_each_descendant([](vertex_t& c) { c.mark_acl_cache_dirty(); });
}

/**
 * @brief The HANDLER-role arm of the read contract: answer the value the `on_read` seam
 *        hands back, or `NOT_FOUND` when the vertex exposes none.
 *
 * ONE spelling, called from BOTH read doors — @ref graph_t::read and, since RFC-0008
 * Amendment 2, @ref graph_t::await. `await` is the readiness form of a data READ, so the
 * value it hands back after a wake must be the value `read` would have handed back at that
 * instant; it used to call `read_stored()` directly and so answered `NOT_FOUND` at a HANDLER
 * vertex *after the awaited write arrived*. Sharing the arm is what keeps the two doors from
 * drifting again.
 *
 * @warning The READ gate is the CALLER's: both doors check `acl_right_t::READ` up front (await
 *          must, so a denied caller cannot camp on the condvar), and this arm does NOT
 *          re-check. Do not call it from an ungated site.
 *
 * Out of line, and reached only through a taken branch: the retaining arm of either door keeps
 * its `read_stored()` fast path, which pays no handler-dispatch cost at all.
 */
result_t<value_ref_t> graph_t::composed_or_backpressure(view::rope_t&& r) const noexcept {
    value_ref_t out = value_ref_t::composed(std::move(r), *values_);
    if (!out) return std::unexpected(status_t::BACKPRESSURE);
    return out;
}

[[gnu::noinline]] result_t<value_ref_t> graph_t::read_handler_gated(vertex_t* v,
                                                                    const reg_read_t& reg) const {
    // Load the seam ONCE: it is an atomic pointer a concurrent retire may swap to
    // null (RFC-0009 §B.6), so a check-then-call across two loads would race — the
    // second load could see the cleared seam and throw bad_function_call. The parked
    // block keeps this reference valid even if the swap fires right after the load.
    const value_handlers_t& h = v->handlers();
    // The handler seam answers the one read type itself (RFC-0028 D11), so its reference
    // goes back as it came: a handler that holds a value already costs no allocation here,
    // and one that computes a value minted the block (one, for a scalar) in the hook. An
    // empty reference on success is the hook's refused allocation, answered as such.
    // The seam runs only while the registration the read resolved still holds (after the load).
    if (h.on_read && reg.holds(v)) {
        result_t<value_ref_t> produced = h.on_read();
        if (produced && !*produced) return std::unexpected(status_t::BACKPRESSURE);
        return produced;
    }
    return std::unexpected(status_t::NOT_FOUND);
}

result_t<value_ref_t> graph_t::read(vertex_handle_t vh, std::string_view caller,
                                    mem::block_source_t* walk) const {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    reg_read_t reg;
    if (!acl_allows(v, caller, acl_right_t::READ, reg))
        return std::unexpected(status_t::PERMISSION_DENIED);
    if (v->role() == role_t::HANDLER) return read_handler_gated(v, reg);
    // The branch/leaf fork (RFC-0005 §C follow-on): a vertex with ≥ 1 registered child
    // serves the composed branch read — the folded POINT tree of its registered
    // descendants' landed LKVs. AFTER the handler seam (a HANDLER target's on_read keeps
    // precedence); a leaf falls through to the LKV path byte-identically to before.
    if (v->has_registered_child()) {
        // The composed branch read BUILDS a value, so it wraps rather than shares. Measured
        // 1.00x against the old copy-out (30 paired samples): the subtree walk dominates the
        // one control block this costs.
        return read_subtree_folded(vh, caller, walk);
    }
    value_ref_t sp = v->read_stored();  // lock-free
    // Nothing published, or published by a registration other than the one the read resolved.
    if (!sp || !reg.holds(v)) return std::unexpected(status_t::NOT_FOUND);
    // The published value is handed back BY REFERENCE. This used to be `return *sp`, which
    // copied the rope and so cloned one segment_ptr_t per link — a contended refcount RMW per
    // link, on the line every reader of this vertex shares.
    return sp;
}

[[gnu::noinline]] void graph_t::dispatch_edge_target(const edge_view_t& e, const value_t& value) {
    // The bound spelling first (#830): a slot deref is a bounds check, a slot load and a
    // generation compare — flat at every address depth — where `find_ptr` walks the key
    // segment by segment. `deref_vertex_slot` refuses a stale generation, a saturated one, an
    // out-of-range index and an unregistered (placeholder) vertex, so a refusal here means
    // "this answer is no longer trustworthy", NOT "no target": we fall through to the
    // canonical walk, which is the same resolution the edge did before this cache existed.
    // Drop-never-misroute (RFC-0024 §5.1) is therefore preserved with no drop added at all.
    vertex_t* target = nullptr;
    std::uint32_t gen = e.binding.generation;  // what the deref just matched
    if (e.binding.bound()) {
        if (const auto bound = deref_vertex_slot(e.binding.index, e.binding.generation))
            target = bound->get();
    }
    if (target == nullptr) {
        instrument_.tick_resolve();  // compiled out unless kInstrumentCounters (#1664)
        target = find_ptr(*e.target_key);
        if (target != nullptr) gen = target->retire_gen();
    }
    // Each of the three drops below is counted before returning (delivery_drops()). The
    // drop itself is specified — this leg fails alone and the write still succeeded — but
    // an UNCOUNTED drop is indistinguishable from a delivery that never had to happen, for
    // an operator and for a benchmark alike.
    if (target == nullptr) {
        count_drop(drop_reason_t::NO_TARGET, 1);
        return;
    }
    // Fan-in gate (#81, ADR-0026): the delivery is an ordinary write to the target,
    // gated by the TARGET's :acl WRITE right under the edge's stored caller context.
    // Denial drops this delivery.
    //
    // Read TWICE, deliberately (#1448). The context is borrowed from the shared cold half
    // now, so each read is a handle load, a null test and a select — and `acl_allows` may
    // write through the graph, so the compiler cannot CSE the two. Hoisting it into a local
    // that stays live across the ACL call and the clone was MEASURED: 148 -> 145 instructions
    // here, at +36 B of spill, which is the wrong side of the trade for a leg whose byte pin
    // is otherwise unmoved by this change.
    // The store below re-tests `gen` (`store_value`).
    if (subject_lookup_.installed() &&
        acl_judge(target, e.caller(), acl_right_t::WRITE) != gate_verdict_t::ALLOWED) {
        count_drop(drop_reason_t::DENIED, 1);
        return;
    }
    // Delivery TERMINATES at the target (ADR-0051 / RFC-0007): apply exactly the
    // target-local effects of a write — store (LKV/history per role), await wake, and the
    // target's own handler reaction (all inside store_value) — and NEVER re-dispatch to the
    // target's own :subscribers[], never bubble. Propagation past a target is exclusively
    // the target's own logic (a controller re-emits on its execution; a handler re-emits
    // when it chooses), so a dispatch-level subscription cycle cannot form — no depth cap,
    // no dedup, no drain queue. An app wanting pure relay subscribes the consumer directly.
    // Delivery TERMINATES here, so the target's own edges are never dispatched by this write —
    // but a STREAM target's ring still feeds the next propagate over it, exactly as an assign's
    // does. A shed append therefore loses that deferred delivery, and is counted at the
    // TARGET's own-subs width (the shed is the target's, not the source's).
    //
    // This is the RECEIVER seam: `target` is the consumer's own vertex, so if it is a STREAM
    // the ring materializes THERE and is charged against the source THAT vertex injected
    // (RFC-0025 §4.6.1 clause 2). The §4.4 arm is the receiving vertex's own declaration
    // (`graph_t::set_ring_source`) rather than a bit read off this edge — the RULED reading
    // since RFC-0025's 2026-08-24 §4.4 selector erratum (#1204), which demoted the
    // subscription's `reliability` bits to carried-verbatim-read-by-nothing rather than
    // commissioning a per-edge selector. The arm is NOT read here on purpose, and the erratum
    // banks why: `edge_view_t` is the always-inlined per-edge body of the wide fan-out loop,
    // whose size is a cliff rather than a slope — one added field there was enough to flip the
    // inline estimate and cost 12% (#1223 / #1250). Under the reliable arm the admission is refused
    // and this leg counts the declined delivery; a LOCAL producer writing the receiving vertex
    // directly gets the BACKPRESSURE status itself, which is the whole reach v1 has (the wire
    // carrier waits on the credit window §4.6.1 clause 7 parks).
    //
    // The target ADOPTS the delivered value (RFC-0028 D2, slice 4): its slot takes one more
    // reference on the block the source published — one `retain`, one exchange — instead of
    // cloning the links into a rope and minting a block of its own. K targets are K refcount
    // bumps, not K allocations. The admission filter, the ring admission and the handler
    // reaction all still run, inside the adopting `store_value`, on the shared block.
    vertex_t::store_drops_t store_drops;
    auto stored = store_value(target, gen, value, store_drops, e.caller(), nullptr);
    if (!stored) {
        // The cause is now read off the status rather than assumed. Every refusal this leg
        // could see used to be a resource one (`BACKPRESSURE` — a declined slot publish, a
        // declined ring admission, or the rope arm's clone or block), so counting it as
        // OUT_OF_MEMORY was exact.
        // The target's admission filter adds a leg that is not: a filter refusing a delivery
        // is a POLICY refusal, of a piece with the fan-in ACL denial counted a few lines above,
        // and folding it into the memory counter would make an operator read a rejected value
        // as an exhausted node. One status test, on a path already off the hot arm.
        // A HANDLER target that is gone, or has no `on_write`, answers NOT_FOUND and was
        // counted as a missing target where that was decided (`handler_write`).
        if (stored.error() != status_t::NOT_FOUND)
            count_drop(stored.error() == status_t::BACKPRESSURE ? drop_reason_t::OUT_OF_MEMORY
                                                                : drop_reason_t::DENIED,
                       1);
        return;
    }
    // Dropped by name, not by the destructor: `reset` always inlines the decrement, while the
    // destructor's inlining followed the rest of this file and flipped this function's pinned
    // size on unrelated edits (#2710).
    stored->reset();
    count_store_drops(target, store_drops);
}

[[gnu::noinline]] void graph_t::dispatch_edge_remote(const edge_view_t& e, const value_t& value) {
    // Remote delivery (#136): a write fans out to a remote subscriber as a
    // chain FWD{WRITE} via the injected sink — outside the
    // vertex lock, like every other dispatch leg, since the sink does transport I/O.
    //
    // The coherent slot read lives HERE, in the noinline leg, not in the always_inline
    // dispatch body that calls it (#1049): `dispatch_edge`'s per-edge test stays the one
    // relaxed load it always was, and this leg — already off the wide-fan-out critical
    // path — pays the sequence read. An empty snapshot means the sink was cleared or is
    // mid-publish; that edge is skipped for this write, which is the sink_slot_t contract.
    const auto sink = remote_sink_.get();
    if (sink.fn == nullptr) return;
    // The five wire fields are read straight off the SHARED cold half (#1448) rather than
    // out of five members the snapshot had copied for us. The snapshot holds a reference to
    // this record, so the caller `string_view` below is valid for the whole sink call and the
    // two route clones are the same refcount bumps `remote_delivery_t` always took — what
    // disappeared is the pair of `std::string` copies and the pair of `view_t` clones the
    // SNAPSHOT paid, per remote edge, per delivery. `has_remote_leg()` gated this call, so
    // the handle is non-null here; assert it rather than re-testing on the hot path.
    const subscriber_remote_t* r = e.remote.get();
    assert(r != nullptr && "dispatch_edge gates the remote leg on a populated cold half");
    // The lane key's contract (delivery_lane_t::key): an address aligned to at least 4 bytes,
    // whose two low bits a link may use for its own tag.
    static_assert(alignof(subscriber_remote_t) >= 4, "delivery_lane_t::key must be 4-aligned");
    sink.fn(
        sink.ctx,
        remote_delivery_t{.link = r->link,
                          .return_route = r->return_route,
                          .reverse_route = r->reverse_route,
                          .caller = r->caller(),
                          .lane = {.key = r, .depth = r->lane_depth, .reliable = r->lane_reliable}},
        value);
}

/**
 * @brief `always_inline` — and the two legs above `noinline` — because the wide fan-out loop's
 *        per-edge cost is this function's body, so it must stay inlined in that loop: the
 *        target/remote legs live in the two helpers above precisely to keep this body's inline
 *        estimate small (the callback leg is the in-process hot case). The split is ENFORCED
 *        by attribute, not left to the inliner's estimate, because one added aggregate field
 *        in the remote leg was enough to flip that estimate — this body fell out of the loop
 *        and the in-process delivery gate paid 12% (#1223 steps 3+4; same hazard as #1250).
 */
[[gnu::always_inline]] inline void graph_t::dispatch_edge(const edge_view_t& e,
                                                          const value_t& value) {
    // The ONE dispatch of a subscription edge's three legs — shared by the per-write
    // fan_out and the admission durability latch (ADR-0049), so the legs cannot diverge.
    // Always called OUTSIDE the vertex lock (each leg may re-enter the graph or do I/O).
    if (e.callback != nullptr)
        e.callback(e.callback_ctx, value);  // the value by const ref (sink may clone links)
    if (e.target_key) dispatch_edge_target(e, value);
    if (e.has_remote_leg() && remote_sink_.installed()) dispatch_edge_remote(e, value);
}

void graph_t::fan_out_slice(vertex_t* v, const view::view_t& slice, std::string_view caller) {
    // The branch path's half of RFC-0008 Amendment 3 (#2208): a peer's slice landing at a
    // suppressing HANDLER ran its `on_write` and is not delivered at its subscription point.
    // The tree delivered at the branch root and above is the ROOT's write, and carving this
    // slice out of it would mean re-encoding the tree — the same limit admission states.
    if (!write_ctx_t{.subject = caller, .link = nullptr, .session = {}}.is_local_owner() &&
        v->role() == role_t::HANDLER && !v->handlers().deliver_written)
        return;
    const value_storage_t<1> sv{slice, values_};
    fan_out(v, sv.get());
}

void graph_t::fan_out(vertex_t* v, const value_t& value) {
    // NOBODY SUBSCRIBED HERE ⇒ do no snapshot work at all (#635). When this gate landed
    // `snapshot_edges` took the vertex STRIPE mutex, shared by kVertexLockStripes-many
    // vertices, so without it two unrelated vertices serialised their writes on nothing but a
    // hash collision — ×8.6 (fan-0) and ×12.3 (fan-1) against the same write on distinct
    // stripes, and NEGATIVELY scaling. The fan-1 half has since deleted that mutex from the
    // read path, so this gate now saves the pin claim and the copy loop, not a lock. RFC-0005's
    // near-free promise is kept this way by mark_pending; fan_out was the verb that did not.
    //
    // This is the delivery-skipping read, so it is the ORDERED one — see
    // vertex_t::own_subs_ordered for the Dekker pairing against ADR-0049's subscribe latch,
    // and graph_t::field_write for the bump that has to precede the slot append to close it.
    // Unsubscribe needs no such care: its decrement lands AFTER clear_edge, so a stale
    // non-zero count only costs a snapshot that finds nothing.
    //
    // It does NOT gate bubbling: an ancestor's subscribers are listeners_above_'s business
    // and both callers check that separately.
    const std::uint32_t own = v->own_subs_ordered();
    if (own == 0) return;

    // ADR-0080's grace-point bracket, taken ONCE for this whole fan-out and deliberately
    // BELOW the gate above: a publish nobody subscribed to — the cheapest and commonest write
    // there is — never touches it at all. Everything from here on may invoke user code, so
    // from here on an `unsubscribe()` reaching this thread is a RE-ENTRANT one and must park
    // its `{ctx, release}` pair rather than free it under the snapshot built below.
    const dispatch_scope_t dispatch_scope;

    // Snapshot every active edge UNDER AN EDGE PIN (vertex_t::snapshot_edges), released
    // before we dispatch (callbacks / re-dispatch may re-enter the graph). Delivery is
    // value-agnostic — no per-subscriber comparison — so every active edge receives
    // `value`; WHICH vertices propagate is the per-vertex delivery_mode decided by the
    // sweep (RFC-0008). Small fan-out (the common case) placement-constructs into a RAW
    // stack buffer — no per-publish allocation and no dead stack zeroing (an
    // edge_view_t array default-construct cost ~18 ns/op of rep-stos zeroing here).
    edge_snapshot_t inline_buf;

    // Wide fan-out (> kInlineFanout) draws its snapshot from THIS call's own stack frame
    // first and from the graph's table source past it, and a dry source is a counted
    // truncation, never an abort (#1885) — the `mem::bump_source_t` shape the propagate paths
    // use (#1778). It replaces a `thread_local` vector that grew to the widest fan-out its
    // thread ever saw and never gave it back: a library-internal buffer, which is exactly what
    // this tree does not keep. A frame per call also deletes that buffer's re-entrancy guard,
    // since a callback that re-publishes gets a frame of its own. The frame is built only on
    // the wide arm, so the small fan-out (incl. the fan-1-vs-Zenoh path) pays one compare for
    // it; on the small arm `overflow` is reached only when a subscriber was added between
    // the gate's count read and the snapshot, and then it draws from the table source directly.
    // The width test reuses that read (#2673: a second read is a second edge-block load).
    std::array<std::byte, kFanoutFrameBytes> scratch;
    std::optional<mem::bump_source_t> frame;
    if (own > vertex_t::kInlineFanout) frame.emplace(scratch, *tables_);
    mem::block_array_t<edge_view_t> overflow(frame ? static_cast<mem::block_source_t&>(*frame)
                                                   : *tables_);
    vertex_t::snapshot_drops_t drops;
    const std::size_t n = v->snapshot_edges(inline_buf, overflow, drops);
    // Fold BEFORE dispatching: these deliveries were abandoned inside the snapshot, and
    // dispatch re-enters the graph (a callback may publish, and a nested publish must not be
    // able to swallow this tally).
    if (drops.any()) count_snapshot_drops(drops);
    // Every remote edge after the first nests in one frame bracket (see `remote_frame_t`).
    remote_frame_t remote_frame;
    if (overflow.empty())
        for (std::size_t i = 0; i < n; ++i) {
            remote_frame.cover(inline_buf[i]);
            dispatch_edge(inline_buf[i], value);
        }
    else
        for (const edge_view_t& e : overflow) {
            remote_frame.cover(e);
            dispatch_edge(e, value);
        }
}

result_t<value_ref_t> graph_t::store_value(vertex_t* v, role_t role, std::uint32_t gen,
                                           view::rope_t&& value, vertex_t::store_drops_t& drops,
                                           std::string_view caller, const net::link_kind_t* link,
                                           vertex_t::ring_take_t* take) {
    drops = vertex_t::store_drops_t{};
    if (role == role_t::HANDLER) return handler_write_rope(v, gen, std::move(value), caller, link);
    // ADMISSION (the retaining roles' pre-store seam). It sits HERE — inside the one function
    // every store goes through, and above the tail every storing role shares — because that is
    // the only placement under which the filter cannot be bypassed: `write`, `assign`, a
    // `FWD{WRITE}` terminus, an inbound edge's fan-in delivery and each landing site of a
    // branch-POINT decomposition all reach storage through this call and no other. Admission is
    // a property of the VERTEX, not of a door; a filter that only saw remote writes would state
    // an invariant the owner could break by accident.
    //
    // BEFORE `store`, therefore before the sequence bump, the `await` wake, the STREAM ring
    // admission and every delivery: the callers deliver what this function RETURNS (the
    // published LKV pointer) or, on the STREAM arm, what the ring drained, so a normalised value
    // is the only value any subscriber can observe and a refused one is observable nowhere.
    //
    // The flag test is the whole cost to a vertex that installed no filter: one relaxed load of
    // the vertex's already-hot flags word, and no list walk. The filter
    // itself lives on the GRAPH (`graph_t::admissions_`) rather than on the vertex, so it costs
    // the seam-bearing and app-field-bearing vertices nothing either — the reason that member
    // states, measured. The null re-test is not redundant with the bit: retirement clears the
    // bit and leaves the node parked, so a racing store may see one without the other, and a
    // vertex mid-retire has no invariant left to defend — it admits, rather than turning a
    // retire into spurious write failures.
    //
    // THE one allocation a publish costs (RFC-0028 §5.1): the value's block, refcount and
    // link chain together, drawn from the graph's source and moved — not cloned — out of the
    // caller's rope. Exhaustion is a `nullptr` by value; the rope is then still the caller's.
    // It is minted BEFORE the filter runs, because the filter reads the value as a `value_t`
    // (RFC-0028 D10) and this block is the one an admitted write publishes anyway: an
    // admitted write still costs exactly one block, and only a refusal pays for one it frees.
    value_ref_t block = value_ref_t::adopt(value_t::make(std::move(value), *values_));
    if (block && v->has_admission()) {
        admission_t decided = admit(v, *block, caller, link);
        if (!decided) return std::unexpected(decided.error());
        // Engaged ⇒ store the NORMALISED rope instead. The writer's block dies here, which is
        // the point: nothing downstream can reach the spelling the filter rejected.
        if (*decided) block = value_ref_t::adopt(value_t::make(std::move(**decided), *values_));
    }
    return publish_value(v, role, gen, std::move(block), drops, take);
}

[[gnu::noinline]] result_t<bool> graph_t::handler_write(vertex_t* v, std::uint32_t gen,
                                                        const value_t& value,
                                                        const write_ctx_t& ctx) {
    const value_handlers_t& h = v->handlers();  // load once — a retire may swap it out
    // Then the registration, AFTER the seam (the fence orders it): a new registration installs
    // its seam only after the retire before it bumped the generation, so a snapshot of the new
    // owner's seam fails this test, and this write never runs on a later registration
    // (RFC-0009 §B.6.1). Gone and seamless are one answer, a target that cannot take it.
    std::atomic_thread_fence(std::memory_order_acquire);
    if (!h.on_write || !v->same_registration(gen)) {
        count_drop(drop_reason_t::NO_TARGET, 1);
        return std::unexpected(status_t::NOT_FOUND);
    }
    // The subject is NOT re-derived here (#375): `ctx.subject` is the identical value the
    // WRITE gate one stack frame up passed to `acl_allows`, so the handler and the ACL
    // that admitted the write cannot disagree about who wrote. The ctx is a borrowed
    // view the caller built on its stack — no allocation, nothing stored on the vertex.
    if (result_t<void> r = h.on_write(value, ctx); !r) return std::unexpected(r.error());
    v->wake_waiters();
    return h.deliver_written;  // the snapshot's own flag; the handler consumed the value
}

[[gnu::noinline]] result_t<void> graph_t::handler_write_deliver(vertex_t* v, std::uint32_t gen,
                                                                view::rope_t&& value,
                                                                std::string_view caller,
                                                                const net::link_kind_t* link) {
    // A handler stores no LKV (the user handler consumes the value), so there is no
    // published pointer to deliver from — the hot roles deliver the exact pointer
    // store_value hands back. There is no CLONE either, and that is #1505: the ONE value the
    // handler reads by reference (RFC-0028 D10) is the value this vertex's own subscribers are
    // delivered, built once on this frame by MOVING the writer's links in (no block, no
    // refcount traffic), or — past `kUnstoredInline` links — as one block from the graph's
    // source.
    //
    // What the clone #1505 removed cost, measured (#1516's bench_source_role): past the
    // rope's inline link capacity (knee between 2 and 3 links) it was one heap block on EVERY
    // handler write, ~40 ns flat in fan-out — a per-write term, paid in full even at fan-out
    // zero — and it made the non-retaining role the more expensive one at multi-link values,
    // inverting the ordering the role system advertises.
    //
    // No OUT_OF_MEMORY tally here, and the leg it counted is not merely narrower — it is
    // IMPOSSIBLE. This frame used to shed the vertex's ENTIRE fan-out when the notify clone
    // could not be allocated, counted one per subscriber (the widest drop in the graph). The
    // one resource this path can still be refused — the block of a chain past the inline
    // bound — is taken BEFORE the handler runs, so a refusal is the writer's BACKPRESSURE and
    // nothing ran. #854's own-subs-wide ruling is ANNOTATED, not overturned: OUT_OF_MEMORY
    // still counts on the assign path's shed pending mark (mark_pending, at own-subs width)
    // and on dispatch_edge_target's declined store (at width 1), so the reason code stays live
    // and `1 never stands in for N` still holds everywhere it can still be raised.
    const write_ctx_t ctx{.subject = caller, .link = link, .session = {}};
    const auto run = [&](const value_t& val) -> result_t<void> {
        const result_t<bool> delivers = handler_write(v, gen, val, ctx);
        if (!delivers) return std::unexpected(delivers.error());
        // RFC-0008 Amendment 3 (#2208): a handler registered `deliver_written = false` delivers
        // only what its LOCAL OWNER writes — its publish path for the value it applied. A peer's
        // write (a FWD{WRITE} terminus, a session) ran `on_write` and is acknowledged as ever,
        // and is delivered to nobody: not here, and not by bubbling. The flag is the one the
        // seam that ran carried, never a second read that a retire could have swapped.
        if (ctx.is_local_owner() || *delivers) deliver_vertex(v, val);
        // Eager delivery flushes any pending mark a prior assign left — but only while
        // what this write published is still current (#1185); on the handler leg that is
        // the null "consumed" sentinel, matching the handler's permanently null LKV.
        clear_pending(v, nullptr);
        return {};
    };
    if (value.link_count() <= kUnstoredInline) {
        const value_storage_t<kUnstoredInline> sv{std::move(value), values_};
        return run(sv.get());
    }
    const value_ref_t block = value_ref_t::adopt(value_t::make(std::move(value), *values_));
    if (!block) return std::unexpected(status_t::BACKPRESSURE);
    return run(*block);
}

[[gnu::noinline]] result_t<value_ref_t> graph_t::handler_write_rope(vertex_t* v, std::uint32_t gen,
                                                                    view::rope_t&& value,
                                                                    std::string_view caller,
                                                                    const net::link_kind_t* link) {
    // The handler reads a `value_t` (RFC-0028 D10). A local write owns its rope, so the links
    // MOVE into storage on this frame — no block, no refcount traffic — exactly the relay's
    // shape; a chain past the inline bound takes one block from the graph's source instead.
    // Out of line so the 200-odd bytes of storage stay off `store_value`'s own frame.
    // The storing tail delivers what it is handed back: the empty "consumed" sentinel.
    const write_ctx_t ctx{.subject = caller, .link = link, .session = {}};
    if (value.link_count() <= kUnstoredInline) {
        const value_storage_t<kUnstoredInline> sv{std::move(value), values_};
        const result_t<bool> written = handler_write(v, gen, sv.get(), ctx);
        if (!written) return std::unexpected(written.error());
        return value_ref_t{};
    }
    const value_ref_t block = value_ref_t::adopt(value_t::make(std::move(value), *values_));
    if (!block) return std::unexpected(status_t::BACKPRESSURE);
    const result_t<bool> written = handler_write(v, gen, *block, ctx);
    if (!written) return std::unexpected(written.error());
    return value_ref_t{};
}

result_t<value_ref_t> graph_t::store_value(vertex_t* v, std::uint32_t gen, const value_t& value,
                                           vertex_t::store_drops_t& drops, std::string_view caller,
                                           const net::link_kind_t* link) {
    // A HANDLER stores nothing and reads the value by reference (RFC-0028 D10): it is handed
    // the delivered block itself — no clone of its links, no block of its own — exactly as a
    // stored target adopts it below. What it keeps past the call it keeps through
    // `value_ref_t::keep`, which is also what makes caller-owned storage safe to hand it.
    // One role reading for both arms (#2115): the clone arm below hands it to the rope overload
    // rather than letting that overload read the role again.
    const role_t role = v->role();
    if (role == role_t::HANDLER) {
        drops = vertex_t::store_drops_t{};
        // A delivery terminates at its target: nothing re-delivers, so the flag is unused.
        const write_ctx_t ctx{.subject = caller, .link = link, .session = {}};
        const result_t<bool> written = handler_write(v, gen, value, ctx);
        if (!written) return std::unexpected(written.error());
        return value_ref_t{};  // the "consumed" sentinel
    }
    // A value with no source is CALLER-OWNED storage (`value_storage_t`, the slice a branch
    // write delivers without storing): a reference kept past the call would outlive the frame
    // it lives in, so it takes the rope arm above — one clone of the links. `try_rope` is
    // nothrow and allocates nothing while the chain fits the rope's inline links; a refused
    // spill is BACKPRESSURE by value, which the delivery leg counts as OUT_OF_MEMORY.
    if (value.source() == nullptr) {
        view::rope_t clone{*tables_};  // a spilled chain is the graph's, never the heap's
        if (!value.try_rope(clone)) {
            drops = vertex_t::store_drops_t{};
            return std::unexpected(status_t::BACKPRESSURE);
        }
        return store_value(v, role, gen, std::move(clone), drops, caller, link);
    }
    drops = vertex_t::store_drops_t{};
    // The admission filter still runs, on the SHARED block itself — no clone of its links —
    // and only a normalisation mints a block of the vertex's own. A filter that admits
    // unchanged costs the adoption nothing more. Same seam, same `caller`, same placement above
    // the storing tail as the rope arm — admission is a property of the vertex, not of a door.
    if (v->has_admission()) {
        admission_t decided = admit(v, value, caller, link);
        if (!decided) return std::unexpected(decided.error());
        if (*decided)
            return publish_value(v, role, gen,
                                 value_ref_t::adopt(value_t::make(std::move(**decided), *values_)),
                                 drops);
    }
    // ADOPT (RFC-0028 D2): one more reference on the block that is already the value. Zero
    // allocations, zero copies — the target's slot and the source's hold the same block, which
    // is released through the source it was drawn from when the last of them lets go.
    return publish_value(v, role, gen, value_ref_t::share(&value), drops);
}

admission_t graph_t::admit(vertex_t* v, const value_t& value, std::string_view caller,
                           const net::link_kind_t* link) const {
    const admit_hook_t on_admit = admission_hook(v, &admission_node_t::side_t::on_admit);
    if (!on_admit) return std::optional<view::rope_t>{};
    // Same `caller` the ACL gate one frame up ran on (#375): the filter and the gate that
    // admitted the write cannot disagree about who wrote. `link` is the arrival link's catalog
    // identity (#1650) — a pointer the router resolved once per link, never looked up here.
    const write_ctx_t ctx{.subject = caller, .link = link, .session = {}};
    return on_admit(value, ctx);
}

result_t<value_ref_t> graph_t::publish_value(vertex_t* v, role_t role, std::uint32_t gen,
                                             value_ref_t sp, vertex_t::store_drops_t& drops,
                                             vertex_t::ring_take_t* take) {
    // The storage verb has ONE tail for every role now (RFC-0025 §4.6.1 clause 1): publish the
    // LKV lock-free, bump the sequence, wake awaiters. A PRODUCER NEVER QUEUES — the ring the
    // STREAM arm used to append here moved to the RECEIVING vertex, below.
    //
    // The retained width is measured ONLY for a STREAM. `total_length()` walks the value's
    // links, and a producer must not pay a walk for a queue it does not have:
    // measured, hoisting it out of this branch cost the 4-writer plain-write point ~30%.
    //
    // A vertex that retains NOTHING (`retention_t::NONE`, RFC-0028 §5.4) keeps neither slot nor
    // ring: the write still moves the sequence and wakes awaiters, and the caller delivers the
    // value it gets back and then lets it go. `write_impl` never reaches here for such a vertex
    // (it relays from the stack); this arm serves the stores that do — a target delivery, which
    // adopts the source's block, and a branch landing site.
    if (v->retains_none()) {
        if (!sp) return std::unexpected(status_t::BACKPRESSURE);  // the block was refused
        v->wake_waiters();
        return sp;
    }
    // The store's own role reading decides the ring arm (#2115), never a second load: a write
    // that read STORED_VALUE and raced a revive as STREAM used to queue an entry here AND
    // deliver the value directly, so the next drain delivered it a second time.
    const bool receives = role == role_t::STREAM;
    const std::size_t retained = receives && sp ? sp->total_length() + kRingEntryOverhead : 0;
    using stored_t = vertex_t::store_result_t;
    const stored_t got = sp ? v->store(sp, gen) : stored_t::DECLINED;
    // vertex_t::store soft-fails its LKV allocation nothrow (#477), and a block that could not
    // be minted is the same event: report it as the injected-resource status (BACKPRESSURE,
    // ADR-0060 §3), never abort.
    if (got == stored_t::DECLINED) return std::unexpected(status_t::BACKPRESSURE);
    // A retire overtook the store (RFC-0009 §B.6.1): the vertex this write resolved is gone, so
    // nothing is held, nothing is queued and nothing is delivered — counted as a write whose
    // target no longer exists. The answer is the empty "nothing stored" success the HANDLER leg
    // already gives, which every storing caller reads as "deliver nothing".
    if (got == stored_t::DROPPED) {
        count_drop(drop_reason_t::NO_TARGET, 1);
        return value_ref_t{};
    }
    // THE RECEIVER'S QUEUE. A STREAM vertex is a consumer-owned ring: whoever wants depth
    // makes its OWN vertex a STREAM, and the entries it retains are charged, in bytes, to the
    // source that vertex injected (or, having declared none, to this graph's default). The
    // charge is reservation ADMISSION — the payload never moves, and `sp` is the same refcount
    // share the publish handed out.
    //
    // The admission runs AFTER the publish, so an awaiter woken by the sequence bump can reach
    // a drain before the entry is queued. That window defers a delivery; it never loses one —
    // the drain cursor only advances over entries that are IN the ring, so the late arrival is
    // taken by the next covering flush. Charging BEFORE the publish would instead have to
    // un-charge on an LKV soft-fail, which is a leak waiting for its first early return.
    //
    // A write hands `take` in, and the admission takes the unflushed window into it under the
    // SAME stripe section (#1713): admit-then-drain used to be two sections and a heap vector.
    //
    // The source is resolved INSIDE that section too. The graph hands only its DEFAULT; a vertex
    // that declared its own (or has already charged) has it bound in its ring state, and
    // `vertex_t::ring_admit` charges the bound source first — "per-injection-point, never a
    // shared pool" (RFC-0025 §4.6.1 clause 3), spelled once, under the lock. Reading the bound
    // source here, unlocked, raced the first admission that creates the ring state.
    if (receives && !v->ring_admit(sp, retained, *values_, drops, take))
        return std::unexpected(status_t::BACKPRESSURE);  // the RELIABLE arm of §4.4
    return sp;
}

void graph_t::deliver_unstored(vertex_t* v, const view::rope_t& value,
                               void (graph_t::*fn)(vertex_t*, const value_t&), std::size_t width) {
    if (value.link_count() <= kUnstoredInline) {
        const value_storage_t<kUnstoredInline> sv{value, values_};
        (this->*fn)(v, sv.get());
        return;
    }
    const value_ref_t heap = value_ref_t::adopt(value_t::make(value.links(), *values_));
    if (!heap) {
        count_drop(drop_reason_t::OUT_OF_MEMORY, width);
        return;
    }
    (this->*fn)(v, *heap);
}

void graph_t::bubble_up(vertex_t* v, const value_t& value) {
    // Entered only when v->listeners_above() says an ancestor subscriber exists —
    // the idle write path never walks (RFC-0005 §near-free-when-idle; the counter
    // below is what tests/benches assert on via ancestor_walks(); compiled in only when
    // config_t::kInstrumentCounters is bound, #1664).
    instrument_.tick_walk();
    // Parent pointers are immutable once linked (ADR-0057), so the walk takes NO lock —
    // the old per-ancestor find_ptr (a shared-lock + hash lookup per level) is gone. A
    // placeholder ancestor holds no edges, so its fan_out is the no-op the old walk's
    // lookup miss was; the root node is the final (empty-key) stop, as before.
    for (vertex_t* ancestor = v->parent(); ancestor != nullptr; ancestor = ancestor->parent())
        fan_out(ancestor, value);
}

namespace {
/**
 * @brief A branch write: a POINT payload (type 0x07, opt.PL=1) written to a value vertex decomposes
 *        across descendants (RFC-0005 §decomposition); anything else — VALUE, user-range records,
 *        other structured TLVs — stores as-is.
 *
 * The header sits at the
 * start of the first link (a decomposable POINT is contiguous); a device-memory link
 * is never dereferenced (and never decomposes).
 */
[[nodiscard]] bool is_branch_point(const view::rope_t& value, role_t role) {
    if (role == role_t::HANDLER || value.link_count() < 1 || !value.links()[0].is_host())
        return false;
    const std::span<const std::byte> head = value.links()[0].bytes();
    return head.size() >= 4 &&
           std::to_integer<std::uint8_t>(head[0]) == std::to_underlying(type_t::POINT) &&
           (std::to_integer<std::uint8_t>(head[1]) & 0x40) != 0;
}

}  // namespace

result_t<void> graph_t::write_impl(vertex_t* v, view::rope_t value, std::string_view caller,
                                   const net::link_kind_t* link) {
    // The generation this write resolved, read before any gate: a retire that overtakes the
    // write from here on drops its store at the slot instead of leaving it for the next
    // registration at this address (RFC-0009 §B.6.1).
    const std::uint32_t gen = v->retire_gen();
    // The ONE WRITE gate of the value-write path, so counting the refusal here counts it for
    // every plane that enters through it: an API write and a FWD{WRITE} terminus (#1068).
    // An unacknowledged delivery (an empty `src`) has no one to hand this status to, so if the
    // denial were not counted at the gate that produces it, a revoked peer streaming into a
    // protected vertex would look exactly like a quiet link. Counting an API caller's own denial as
    // well is deliberate (see delivery_drops_t
    // ::denied): `denied` means refusals, not refusals-nobody-heard-about, and a counter
    // whose value depended on WHICH door a refusal came through could not be summed.
    //
    // Every value write demands WRITE (RFC-0036 §3.2, §12 Q4): the payload-type → right table
    // of RFC-0014 Amendment 2 is gone, so the gate reads nothing of the value.
    // Every arm below re-tests `gen` where it lands (the slot's guarded store, the handler and
    // relay arms).
    if (subject_lookup_.installed() &&
        acl_judge(v, caller, acl_right_t::WRITE) != gate_verdict_t::ALLOWED) {
        count_drop(drop_reason_t::DENIED, 1);
        return std::unexpected(status_t::PERMISSION_DENIED);
    }
    // `write` is the RFC-0008 §D composition — assign the vertex, then deliver exactly
    // what it stored (a leaf VALUE, or each landed descendant of a branch POINT). This is
    // the FWD{WRITE}-terminus behavior: a TARGETED delivery of the written vertex(es), not
    // a subtree sweep. propagate(v) is the separate accumulate-then-flush primitive.
    //
    // ONE role load for the whole frame (#1477). The three forks below used to re-read
    // `role()`; now that the member is atomic the compiler may not fold those reads, and —
    // more to the point — three reads of a member a concurrent retire can store to could
    // DISAGREE with each other, letting one write take the branch-POINT decision of the
    // retiring occupant and the storage decision of the placeholder. A single snapshot makes
    // the frame internally consistent whichever of the two it caught. `store_value` takes this
    // same snapshot rather than reading the role again (#2115): a write that read a storing
    // role and stored under a revived HANDLER got the handler's empty "consumed" result back
    // and dereferenced it below.
    const role_t role = v->role();
    if (is_branch_point(value, role))
        return write_branch(v, gen, value, caller, link, /*notify=*/true);
    if (role == role_t::HANDLER)
        return handler_write_deliver(v, gen, std::move(value), caller, link);
    // RETENTION NONE (RFC-0028 §5.4): the pure relay. Nothing is kept, so nothing needs a
    // block of its own — the value is delivered from the stack exactly as the HANDLER arm above
    // delivers it, and a vertex whose subscribers are all callbacks draws ZERO blocks per
    // write. A target subscriber still gets a block of its own (it retains; the source did
    // not mint one to share). One relaxed test of the flag byte the admission check reads.
    if (v->retains_none()) return relay_write(v, gen, std::move(value), caller, link);
    vertex_t::store_drops_t store_drops;
    // The STREAM arm's drain buffer, filled by the ring admission itself (#1713): stack-first,
    // so the common write — whose window is its own entry — allocates nothing for it.
    vertex_t::ring_take_t taken(*values_);
    const result_t<value_ref_t> stored =
        store_value(v, role, gen, std::move(value), store_drops, caller, link,
                    role == role_t::STREAM ? &taken : nullptr);
    if (!stored) return std::unexpected(stored.error());
    if (!*stored) return {};  // a retire overtook the store: counted, nothing to deliver
    if (role == role_t::STREAM) {
        // Drain this RECEIVER's ring and advance its cursor, so a later propagate over the
        // same stream does not re-deliver what went out here (RFC-0008 §E). The entries are
        // the ones its own admission just queued — a queue, in order, not a coalesce.
        //
        // If the admission was SHED, this drain finds less than was written — or nothing at
        // all — and the whole fan-out is abandoned without ever reaching the dispatch plane's
        // counting sites (#1003). The write still succeeds; the tally is what makes the loss
        // something an operator can see, and the drain's gap out-param is what makes it
        // something the CONSUMER can see, in order, at the shed point.
        //
        // The drain already HAPPENED, inside the admission's own lock section (#1713). Only a
        // store that never reached the ring (its role moved under a racing retire) left the
        // take disengaged, and that one falls back to the separate drain it always had.
        count_store_drops(v, store_drops);
        if (!taken.engaged()) {
            deliver_current(v);
        } else {
            for (const value_ref_t& sp : taken.entries()) deliver_vertex(v, *sp);
        }
    } else {
        // Deliver exactly what was stored (RFC-0008 §D): the published LKV pointer —
        // no notify reclone of the rope on the hot write path.
        deliver_vertex(v, **stored);
    }
    // Eager delivery flushes any pending mark a prior assign left — but only while what
    // this write published is still v's current LKV (#1185).
    clear_pending(v, stored->get());
    return {};
}

/**
 * @brief The `retention_t::NONE` write: admit, move the sequence, deliver from the stack, keep
 *        nothing (RFC-0028 §5.4).
 *
 * The HANDLER arm's delivery shape without the handler: `deliver_unstored` wraps the rope in a
 * `value_storage_t` on this frame, so callback subscribers see the value and nothing is
 * allocated for it. The admission filter still runs — it is a property of the vertex, not of
 * whether the vertex keeps what it admits — and a normalised value is the one delivered.
 */
result_t<void> graph_t::relay_write(vertex_t* v, std::uint32_t gen, view::rope_t value,
                                    std::string_view caller, const net::link_kind_t* link) {
    if (v->has_admission()) {
        // The filter reads a `value_t` (RFC-0028 D10): show it the writer's links on this frame
        // (a refcount clone per link, as the relay's own delivery below takes), or — past the
        // inline bound — in one block, which a relay that retains nothing frees on return.
        admission_t decided = [&]() -> admission_t {
            if (value.link_count() <= kUnstoredInline) {
                const value_storage_t<kUnstoredInline> sv{value, values_};
                return admit(v, sv.get(), caller, link);
            }
            const value_ref_t block = value_ref_t::adopt(value_t::make(value.links(), *values_));
            if (!block) return std::unexpected(status_t::BACKPRESSURE);
            return admit(v, *block, caller, link);
        }();
        if (!decided) return std::unexpected(decided.error());
        if (*decided) value = std::move(**decided);
    }
    v->wake_waiters();
    // The width read is the edge-table load; the registration is tested after it (the fence
    // orders the two), so a write that overlaps a retire and a new registration — and any
    // subscriber the new one took — is refused rather than delivered to a later registration's
    // subscribers (RFC-0009 §B.6.1). Counted as a missing target, like a stored
    // write a retire overtook.
    const std::size_t width = v->own_subs() + v->listeners_above();
    std::atomic_thread_fence(std::memory_order_acquire);
    if (!v->same_registration(gen)) {
        count_drop(drop_reason_t::NO_TARGET, 1);
        return std::unexpected(status_t::NOT_FOUND);
    }
    deliver_unstored(v, value, &graph_t::deliver_vertex, width);
    return {};
}

namespace {
/**
 * @brief Does @p v RETAIN a last-known-value — the one hard dependency RFC-0008's
 *        sweep plane has on the state plane?
 *
 * `STORED_VALUE` and `STREAM` publish an LKV every store unless declared `retention_t::NONE`
 * (RFC-0028 §5.4); a `HANDLER` hands the value to `on_write` and keeps nothing
 * (`graph_t::store_value`'s null success sentinel). Since `propagate` takes no value argument
 * — "the last-known-value is the single source of truth", RFC-0008 §C — the
 * accumulate-then-flush pair has nothing to flush at a vertex that retains nothing, and
 * RFC-0008 Amendment 2 refuses it at the verb rather than sweeping silence. Two loads on two
 * cold verbs.
 */
[[nodiscard]] bool retains(const vertex_t* v, role_t r) noexcept {
    return r != role_t::HANDLER && !v->retains_none();
}
}  // namespace

result_t<void> graph_t::assign(vertex_handle_t vh, view::rope_t value, std::string_view caller) {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    // The registration the handle names (#3428), which every store below is held to.
    const std::uint32_t gen = vh.gen();
    if (subject_lookup_.installed() &&
        acl_judge(v, caller, acl_right_t::WRITE) != gate_verdict_t::ALLOWED)
        return std::unexpected(status_t::PERMISSION_DENIED);
    // A non-retaining vertex has no state plane for the STATE half to land in (RFC-0008
    // Amendment 2). AFTER the ACL gate, so the refusal discloses the role only to a caller
    // already admitted to write. `SCHEMA_NOT_FOUND` is the taxonomy's contract-mismatch
    // status — the same answer `history` / `drain_unflushed` give a non-STREAM vertex —
    // and deliberately NOT `BACKPRESSURE`: nothing is under pressure and a retry will
    // never succeed. Use `write`, which dispatches the handler seam and delivers eagerly.
    // One snapshot for both forks, for the reason `write_impl` states (#1477).
    const role_t role = v->role();
    if (!retains(v, role)) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    // The STATE half only (RFC-0008 §A): swap the last-known-value / append the stream
    // ring / wake await, then mark v for the next covering
    // sweep. A branch POINT assigns each descendant the same way. Sends nothing.
    // An `assign` is an API call — no link carried it, so its admission sees a null link.
    if (is_branch_point(value, role))
        return write_branch(v, gen, value, caller, nullptr, /*notify=*/false);
    vertex_t::store_drops_t store_drops;
    const result_t<value_ref_t> stored =
        store_value(v, role, gen, std::move(value), store_drops, caller, nullptr);
    if (!stored) return std::unexpected(stored.error());
    if (!*stored) return {};  // a retire overtook the store: counted, nothing to mark
    // A shed ring append here loses the delivery the NEXT covering sweep would have drained
    // — deferred, not eager, but lost all the same, and the sweep has no way to know an
    // entry was ever meant to be there.
    count_store_drops(v, store_drops);
    mark_pending(v);
    return {};
}

result_t<void> graph_t::write_branch(vertex_t* v, std::uint32_t gen, const view::rope_t& value,
                                     std::string_view caller, const net::link_kind_t* link,
                                     bool notify) {
    // A decomposable POINT is contiguous, so decode reads the materialized head:
    // single-link (the ④a case — ingress values are single-link until ④b), that is
    // the sole link with zero copy; a multi-link POINT pays one flatten here (the
    // interim until the ④b rope-cursor decode). Every node span points into `head`,
    // so each landed slice is head.subview(...) — a refcount bump, never a byte copy.
    // The flatten draws from the ADR-0060 value_backend_ — the whole decomposition's
    // durable bytes then live in one pooled segment. The refusal keeps its cause (#917):
    // an exhausted pool surfaces as BACKPRESSURE (§3 — transient, a retry may succeed)
    // rather than letting decode_into read an empty head back as a malformed value, while
    // a DEVICE-link value, which no retry makes CPU-decodable, is TYPE_MISMATCH.
    const std::expected<view::view_t, tr::view::flatten_err_t> head =
        value.try_materialize(*value_backend_);
    if (!head) {
        return std::unexpected(head.error() == tr::view::flatten_err_t::NO_MEMORY
                                   ? status_t::BACKPRESSURE
                                   : status_t::TYPE_MISMATCH);
    }
    // The decode, the root key, the plan and the sites draw from the injected table source, not
    // a stack array (#2879): a write that never takes this path budgets no frame for it, and a
    // bounded node's own store caps a branch tree as it caps every other table. A refused draw
    // for the decode, the root key, the plan or the sites answers BACKPRESSURE and is counted
    // once as an out_of_memory drop; a value refused for its shape stays TYPE_MISMATCH and
    // counts nothing. The flatten above draws from the durable value store, not this scratch,
    // and vertex creation below is its own path: neither is counted here. `decode_into`
    // reports a refused draw as TLV_NESTING_TOO_DEEP ("exceeds this receiver's decode
    // resources", RFC-0006).
    mem::block_source_t& src = *tables_;
    // post-order; plan.back() is the root. The branch's shape sets the node count, so this is
    // the growth a bounded node must be able to cap (#873 phase 1).
    mem::block_array_t<branch_node_t> plan(src);
    result_t<bool> parsed = false;
    {
        // Scoped: the arena and the root key go back to the source before the landing and
        // fan-out below run, so they never sit under the deepest frames.
        const std::expected<wire::tlv_arena_t, wire::err_t> arena =
            wire::decode_into(head->bytes(), src);
        // The written tree is rooted AT `v`: render its full key once (ADR-0057
        // render-on-demand), the node-key prefix of the whole plan. NOTHROW (#477).
        mem::bytes_t root_key_bytes(src);
        if (!arena) {
            parsed = std::unexpected(arena.error() == wire::err_t::TLV_NESTING_TOO_DEEP
                                         ? status_t::BACKPRESSURE
                                         : status_t::TYPE_MISMATCH);
        } else if (!try_build_key(v, root_key_bytes)) {
            parsed = std::unexpected(status_t::BACKPRESSURE);
        } else {
            parsed = parse_branch_node(*arena, 0, *head, mem::as_span(root_key_bytes), plan, src);
        }
        // The root POINT's leading NAME, which the parse has just shape-checked, must name this
        // vertex; a mismatch is an addressing error, not a shape error, and it outranks the
        // value-free no-op below.
        if (parsed && !std::ranges::equal((*arena)[wire::tlv_arena_t::first_child(0)].body,
                                          key_view_t{v->name()}.last_segment()))
            parsed = std::unexpected(status_t::INVALID_PATH);
    }
    if (!parsed) {
        count_drop(drop_reason_t::OUT_OF_MEMORY,
                   std::uint64_t{parsed.error() == status_t::BACKPRESSURE});
        return std::unexpected(parsed.error());
    }
    if (!*parsed) return {};  // a value-free branch is a no-op write
    // A landing site is a plan node with a VALUE of its own; `sites` lists them so the passes
    // below walk only those, and each site's outcome lives on its node.
    mem::block_array_t<branch_node_t*> sites(src);
    if (!sites.reserve(plan.size())) {
        count_drop(drop_reason_t::OUT_OF_MEMORY, 1);
        return std::unexpected(status_t::BACKPRESSURE);
    }
    // Tag the root ONCE: it lands at `v` itself (already WRITE-gated by write_impl), and its
    // subscription point is notified with the whole written TLV as-is. The notify is
    // move-assigned from a fresh copy: a copy-assignment straight from `*head` trips GCC's
    // -Wmaybe-uninitialized (a false positive on the SRA'd view at -Os, IDF v6.0).
    plan.back().vx = v;
    plan.back().gen = gen;  // the caller's reading, taken when it resolved v
    plan.back().notify = view::view_t(*head);

    // Admission: resolve every landing vertex and gate WRITE on each BEFORE any store, so a
    // denial or a miss rejects the whole branch with nothing landed. A missing landing site is
    // NOT_FOUND unless its parent's creation hook creates it (RFC-0030 §7.1); a vertex a hook
    // created stays if a later site refuses, as any registration would.
    for (branch_node_t& node : plan) {
        if (node.store.empty()) continue;
        if (node.vx == nullptr) {               // every site but the root, tagged above
            std::optional<view::rope_t> slice;  // built only if a creation hook is asked
            const result_t<vertex_t*> ensured = find_or_create_ptr(
                mem::as_span(node.key), caller,
                [&]() -> const view::rope_t& { return slice.emplace(node.store); });
            if (!ensured) return std::unexpected(ensured.error());
            node.vx = *ensured;
            // The gate re-reads the generation it judges and re-tests nothing: the store
            // re-tests the site's reading where it lands.
            reg_read_t gate{.gen = node.vx->retire_gen()};
            if (!acl_allows(node.vx, caller, acl_right_t::WRITE, gate))
                return std::unexpected(status_t::PERMISSION_DENIED);
            node.gen = gate.gen;
        }
        (void)sites.push_back(&node);  // reserved
    }

    // Apply: land every slice. Admission was atomic; application is per-vertex and
    // best-effort (a handler-role landing site may refuse its slice without
    // un-landing the others) — the branch is NOT a transaction (RFC-0005
    // §atomicity non-promise; each leaf is its own consistent refcounted snapshot).
    for (branch_node_t* const site : sites) {
        vertex_t::store_drops_t store_drops;
        const role_t role = site->vx->role();
        result_t<value_ref_t> r =
            store_value(site->vx, role, site->gen, site->store, store_drops, caller, link);
        // A landing site's own admission filter may refuse its slice, and per the
        // non-transaction rule above that un-lands nothing else. Record it so the notify
        // half skips THIS site: the branch's per-site refusal is worth exactly as much as
        // the plain path's if a subscriber can still see the slice that was refused.
        // BACKPRESSURE keeps its old behaviour (delivered, unretained) — that is a
        // resource event, not a verdict on the value — so it reads as "not refused".
        // An empty success from a storing role is a store a retire overtook (RFC-0009 §B.6.1,
        // already counted): the site's next registration is not this write's audience, so it
        // is skipped like a refusal. A HANDLER site's empty success is its ordinary "consumed".
        site->refused = r ? !*r && role != role_t::HANDLER : r.error() != status_t::BACKPRESSURE;
        site->stored = std::move(r).value_or(value_ref_t{});
        // Counted ONLY on the assign half. The notify half below delivers each covered site's
        // slice through fan_out and then mark_flushed()es the cursor, so on that path the ring
        // was never the delivery vehicle: a shed append costs a HISTORY entry, not a delivery,
        // and counting it would be the overcount that makes delivery_drops() lie the other way.
        if (!notify) count_store_drops(site->vx, store_drops);
    }

    if (!notify) {
        // The assign half (RFC-0008 §B branch-assign): mark each landed vertex for the
        // next covering propagate sweep; deliver nothing, bubble nothing. A pass of its own,
        // after every store, rather than folded into the store loop: interleaving the two
        // measured ~6% slower on a wide branch assign.
        for (const branch_node_t* site : sites) mark_pending(site->vx);
        return {};
    }

    // Notify: one delivery per covered subscription point, with its slice — the
    // VALUE for a leaf landing site, the node's POINT subtree for an interior
    // node, and the whole written TLV as-is at the root and (via bubbling) above.
    //
    // TWO LIMITS of admission on THIS path, stated rather than papered over. (1) The slices
    // fanned out here are cut from the WRITTEN tree, not read back from what each site stored,
    // so a filter that NORMALISES a branch slice changes what is retained and read, not what
    // this eager notify delivers — the pre-existing property of the branch path, unchanged.
    // (2) The bubbled delivery below carries the whole written tree to ancestor subscribers,
    // which no per-site skip can carve a refused leaf out of without re-encoding the tree.
    // REFUSAL at the site's own subscription point is what is enforced here, and it is the half
    // that matters: the vertex whose invariant the filter defends never delivers the value it
    // rejected.
    //
    // The refusal is the node's own flag, so a wide branch pays one test per node here, not a
    // scan of every site per node.
    for (const branch_node_t& node : plan) {
        if (node.refused || node.notify.empty()) continue;
        vertex_t* vx = node.vx != nullptr ? node.vx : find_ptr(node.key);
        if (vx != nullptr) fan_out_slice(vx, node.notify, caller);
    }
    if (v->listeners_above() > 0)
        deliver_unstored(v, value, &graph_t::bubble_up, v->listeners_above());
    // Eager branch delivered these landing sites — clear any pending mark (a prior assign)
    // and advance stream drain cursors so a later sweep does not re-deliver (RFC-0008 §E).
    for (const branch_node_t* site : sites) {
        clear_pending(site->vx, site->stored.get());
        if (site->vx->role() == role_t::STREAM) site->vx->mark_flushed();
    }
    return {};
}

void graph_t::deliver_vertex(vertex_t* v, const value_t& value) {
    fan_out(v, value);
    // Vertical bubbling (RFC-0005): every subscription observes its vertex AND all
    // descendants, so a delivery also fans out to each ancestor's subscribers. Gated on
    // one relaxed load when nobody listens above.
    if (v->listeners_above() > 0) bubble_up(v, value);
}

void graph_t::deliver_current(vertex_t* v) {
    if (v->role() == role_t::STREAM) {
        // A stream is a queue (RFC-0008 §E): drain the RECEIVER's ring entries appended since
        // the last flush, in order — NOT a coalesce. Snapshot under the lock
        // (vertex_t::take_unflushed), deliver outside — into a stack-first buffer, so a sweep
        // over a short window allocates nothing for it (#1713).
        vertex_t::ring_take_t batch(*values_);
        if (v->take_unflushed(batch) == 0) return;  // nothing appended since the last flush
        for (const value_ref_t& sp : batch.entries()) deliver_vertex(v, *sp);
        return;
    }
    // STORED_VALUE: the last-known-value, once. HANDLER / never-assigned: null LKV, nothing.
    const value_ref_t sp = v->read_stored();
    if (!sp) return;
    deliver_vertex(v, *sp);
}

result_t<void> graph_t::propagate(vertex_handle_t v) {
    // The sweep root's OWN delivery is unconditional (below), and it reads the LKV — so a root
    // that retains nothing is a sweep that was always going to deliver its own value nowhere.
    // Refused at the verb, with `assign`'s status and for `assign`'s reason (RFC-0008
    // Amendment 2). Descendants are untouched by this: a sweep rooted at a RETAINING ancestor
    // still walks past non-retaining vertices exactly as before — they simply carry no mark,
    // because `assign` no longer admits one.
    vertex_t* const vx = v.get();
    if (vx == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    if (!retains(vx, vx->role())) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    propagate_impl(vx);
    return {};
}

result_t<void> graph_t::propagate(vertex_handle_t v, emission_mode_t mode) {
    // PER_VERTEX is the one-arg door verbatim — not a re-implementation of it, so the shipped
    // default cannot drift from the mode that names it (RFC-0008 §D stays the default;
    // RFC-0025 §4.1.2 clause 5 adds the alternative, it does not move the floor). The FOLD
    // body lives beside the other folds, below `read_subtree_folded`, because it shares their
    // header framing.
    if (mode != emission_mode_t::FOLD) return propagate(v);
    // The non-retaining refusal is the VERB's, not the emission mode's: a fold rooted at a
    // vertex that retains nothing has the same nothing to fold (RFC-0008 Amendment 2), and
    // refusing it here keeps the two modes answering alike for the same root.
    vertex_t* const vx = v.get();
    if (vx == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    if (!retains(vx, vx->role())) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    return propagate_folded_impl(vx);
}

void graph_t::propagate_impl(vertex_t* v) {
    // The argument is always delivered — a direct propagate is never gated by the vertex's
    // own delivery_mode (RFC-0008 §C, the EXPLICIT escape hatch, and "notify its own subs"
    // is policy-independent).
    deliver_current(v);
    // Sweep the strict descendants: DRAIN the IF_NEWER pending set over v's prefix range,
    // and ITERATE the UNCONDITIONAL set over it. A subtree is a contiguous prefix range of
    // the key order (RFC-0008 §B). Snapshot the keys under sweep_mutex_, then deliver
    // outside it — delivery re-enters the graph (fan_out/re-dispatch), like fan_out itself.
    // Every allocation in the snapshot is failable and drawn from the table source (#477,
    // #1778): a refused key render skips the sweep, and a refusal mid-collection stops it
    // BEFORE draining the affected mark — the undelivered entries stay in their sets, so the
    // sweep defers instead of aborting. The scratch is a stack frame first (#1778): a sweep
    // over a short subtree takes nothing from the table source's class locks, and a longer
    // one spills to the table source.
    std::array<std::byte, 512> scratch;
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t lo_key(frame);
    if (!try_build_key(v, lo_key)) return;  // refused: marks retained — the next sweep retries
    const std::span<const std::byte> lo = mem::as_span(lo_key);
    key_list_t to_deliver(frame);
    bool own_drained = false;  // v's own mark went with the drain (v was delivered above)
    {
        const std::lock_guard lock(sweep_mutex_);
        // Collect BEFORE the drain: a refusal leaves this and later marks for the next
        // covering sweep instead of silently losing them. The drained run goes in one erase.
        const auto [first, end] = subtree_run(pending_, lo);
        key_set_t::pos_t last = first;
        for (; last != end; last = pending_.next(last)) {
            const std::span<const std::byte> k = mem::as_span(pending_.at(last).key);
            if (k.size() != lo.size() && !to_deliver.push(k)) break;  // strict descendant
            own_drained = own_drained || k.size() == lo.size();
        }
        // v itself, if present, was delivered above. An empty run takes no atomic RMW: the
        // plain propagate of an unmarked vertex is this path's common case.
        if (last != first)
            pending_count_.fetch_sub(
                pending_.erase_if(first, last, [](const key_set_t::entry_t&) { return true; }),
                std::memory_order_relaxed);
        // Iterate, do not drain; a refusal defers the rest to the next sweep.
        const auto [ufirst, uend] = subtree_run(unconditional_, lo);
        for (key_set_t::pos_t i = ufirst; i != uend; i = unconditional_.next(i)) {
            const std::span<const std::byte> k = mem::as_span(unconditional_.at(i).key);
            if (k.size() != lo.size() && !to_deliver.push(k)) break;
        }
    }
    // Drop the pending-mark hint (#1712) of every vertex this sweep drained — but only where
    // the key is STILL absent, checked under the sweep lock, so the hint invariant holds
    // exactly: a key in `pending_` always has its vertex's hint up. Without the re-check, a
    // mark landing between the drain and the drop (another thread's assign, or a callback
    // of an EARLIER vertex in this very sweep) would keep its key and lose its hint; the
    // eager write that followed would skip retiring it, and the next covering sweep would
    // re-deliver what that write already delivered (RFC-0008 §B, 2026-09-30 erratum: an
    // eager write's clear means "a later covering sweep does not re-deliver").
    //
    // Two phases because resolving a key takes the map lock, which never nests under the
    // sweep lock: resolve outside it, then ONE more sweep-lock section for the whole batch —
    // a sweep cost, never an eager-write one. The resolved pointers are the delivery list
    // too, so no key is resolved twice. On a refusal for that list the hints stay up (a
    // stale-up hint costs one slow-path probe, never a delivery) and delivery resolves per key.
    mem::block_array_t<vertex_t*> targets(frame);
    if (!targets.reserve(to_deliver.size())) {
        for (std::size_t i = 0; i < to_deliver.size(); ++i) {
            if (vertex_t* u = find_ptr(to_deliver[i])) deliver_current(u);
        }
        return;
    }
    bool any_hint = own_drained && v->has_pending_mark();
    for (std::size_t i = 0; i < to_deliver.size(); ++i) {
        vertex_t* const u = find_ptr(to_deliver[i]);
        (void)targets.push_back(u);  // reserved: cannot fail; nullptr = vanished mid-sweep
        any_hint = any_hint || (u != nullptr && u->has_pending_mark());
    }
    if (any_hint) {  // an UNCONDITIONAL-only sweep is never hinted and takes no second lock
        const std::lock_guard lock(sweep_mutex_);
        if (own_drained && v->has_pending_mark() && !pending_.contains(lo))
            v->set_pending_mark(false);
        for (std::size_t i = 0; i < targets.size(); ++i) {
            vertex_t* const u = targets[i];
            if (u != nullptr && u->has_pending_mark() && !pending_.contains(to_deliver[i]))
                u->set_pending_mark(false);
        }
    }
    for (vertex_t* const u : targets) {
        if (u != nullptr) deliver_current(u);
    }
}

void graph_t::mark_pending(vertex_t* v) {
    // EXPLICIT never rides an ancestor sweep; UNCONDITIONAL is already a permanent sweep
    // member — neither needs a pending mark. IF_NEWER marks only when someone observes at
    // or above v (else a sweep would deliver nowhere — the idle-write fast path keeps the
    // unobserved write off the shared lock, RFC-0005 listeners gate).
    if (v->delivery_mode() != delivery_mode_t::IF_NEWER) return;
    // The OWN half is the SEQ_CST read (#1140), for the same reason fan_out's is (#635) and
    // to the #555 standard — this is a SKIP gate, and the work it skips is never re-offered:
    // a vertex that misses its mark enters no sweep set, so an ancestor propagate delivers it
    // nowhere and only a LATER write can re-mark it. Omitted, not deferred.
    //
    // The pairing, and the outcome it excludes. PUBLISHER (assign): store the LKV, seq_cst
    // (`vertex_t::store` -> `lkv_slot_t::store`), THEN load this count, seq_cst. SUBSCRIBER
    // (`admit_subscriber`): bump the count, seq_cst (`bump_own_subs`, and #635 moved it AHEAD
    // of the slot verb), THEN load the LKV into ADR-0049's durability latch, seq_cst
    // (`vertex_t::add_edge` -> `lkv_.load()`). Both sides seq_cst puts all four accesses in
    // one total order S: a publisher that reads zero here precedes the subscriber's bump in
    // S, hence precedes the subscriber's latch load, so the latch carries the value this
    // skipped mark would have swept. The forbidden observation — the skip says
    // write-before-subscribe while the latch hands the subscriber the PRE-write value, saying
    // subscribe-before-write, and the value reaches nobody — is not in S. A RELAXED load does
    // not join S and excludes nothing: architecturally reachable on aarch64/rv32 (a shipped
    // target), latent on x86-64 only because the seq_cst LKV store lowers to a locked `xchg`.
    // The other interleaving (count already bumped, slot not yet appended) costs one pending
    // mark and one sweep that finds a value the latch also delivered — a duplicate, never a
    // loss. The ANCESTOR half stays relaxed BY RULING (#854, refuted): the latch snapshots
    // the subscribed ANCESTOR's own LKV, never a descendant's, so a stale zero there has no
    // forbidden observation to exclude. See `vertex_t::own_subs_ordered`.
    if (v->own_subs_ordered() == 0 && v->listeners_above() == 0) return;
    // The key render and the set insert both allocate on the writer thread, from the table
    // source and failably (#477, #1778): on a refusal the pending mark is dropped (that
    // deferred delivery is shed, exactly like an eager delivery leg under the same pressure),
    // never an abort.
    //
    // "Exactly like an eager delivery leg" is now true of the COUNTING too (#1003). It was
    // not: the eager legs have counted since the counting door landed while these two shed in
    // silence, and a comment asserting a symmetry the code did not have is what hid this. An
    // unmarked vertex is delivered by no sweep at all, so with no later write to re-mark it
    // the assigned value is never delivered — a lost delivery, not a deferred one. Counted at
    // the same one-per-subscriber width; the rare overcount when a later write DOES re-mark is
    // accepted, because undercounting a real loss is the worse failure.
    mem::bytes_t key(*tables_);  // outside the lock (a lock-free parent walk)
    if (!try_build_key(v, key)) {
        count_drop(drop_reason_t::OUT_OF_MEMORY, v->own_subs());
        return;
    }
    const std::lock_guard lock(sweep_mutex_);
    // Re-read the mode UNDER this lock (#895) — the check at the top is only a fast path.
    // set_delivery_mode holds the SAME lock across the mode store and both set edits, so a
    // flip landing between that unlocked read and this insert would otherwise leave the key
    // in BOTH sets (UNCONDITIONAL ⇒ the next covering propagate collects it from each and
    // delivers the vertex twice in one sweep), or in pending_ for a vertex now EXPLICIT,
    // which an ancestor sweep must never include. Re-reading here is what makes the two
    // sets mutually exclusive by construction. It joins the probe's condition rather than
    // taking a `return` of its own so `key`'s cleanup stays single-exit — worth 4 of the 18
    // instructions per assign the two-exit spelling cost (`perf stat -e instructions:u`).
    // The shed is ATTRIBUTED from the insert's own answer: only a refused insert is a dropped
    // delivery. A mode that flipped to EXPLICIT / UNCONDITIONAL under the lock sheds nothing
    // (neither wants a mark), and an insert that finds the key already present sheds nothing
    // either — the mark is there and the next covering sweep will deliver. Still single-exit,
    // so `key`'s cleanup keeps the shape the paragraph above paid for.
    // The pending-mark hint (#1712) is raised here, under the lock, on every mark that leaves
    // a key in the set — a fresh insert or one already present. Every drop is also taken
    // under this lock and only over an absent key, so a set member's hint is always up.
    const bool if_newer = v->delivery_mode() == delivery_mode_t::IF_NEWER;
    const key_set_t::emplace_result_t ins = if_newer ? pending_.try_emplace(std::move(key), v)
                                                     : key_set_t::emplace_result_t{nullptr, false};
    if (ins.value != nullptr) v->set_pending_mark(true);
    if (ins.inserted)
        pending_count_.fetch_add(1, std::memory_order_relaxed);
    else if (if_newer && ins.value == nullptr)
        count_drop(drop_reason_t::OUT_OF_MEMORY, v->own_subs());
}

void graph_t::clear_pending(vertex_t* v, const value_t* delivered) {
    // Same idle fast path as mark_pending: an unobserved vertex was never marked.
    if (v->own_subs() == 0 && v->listeners_above() == 0) return;
    // Unmarked-vertex fast path (#1712): this vertex holds no mark, so there is nothing to
    // retire — no key render, no allocation, no graph-wide sweep lock, however many OTHER
    // vertices are marked. Racing a concurrent mark_pending is the same safe direction as the
    // count gate below: the mark stays for the next covering sweep.
    if (!v->has_pending_mark()) return;
    // Empty-set fast path (the per-eager-write case when nobody uses assign+propagate):
    // no key render, no sweep lock. Racing a concurrent mark_pending here leaves the mark
    // for the next covering sweep — the always-safe direction (one duplicate delivery of
    // the current LKV at worst, never a lost one).
    if (pending_count_.load(std::memory_order_relaxed) == 0) return;
    // Failable key render (#477): on a refusal keep the stale mark — the same safe direction.
    // Never an abort on the writer thread.
    std::array<std::byte, 256> scratch;  // the key is a stack frame first (#1778)
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t key(frame);  // outside the lock
    if (!try_build_key(v, key)) return;
    const std::lock_guard lock(sweep_mutex_);
    // Erase only while the value this call's own store published is still v's CURRENT LKV
    // (#1185, the #854-survivor locked-erase drop). A concurrent assign publishes a NEW
    // LKV and only then inserts the mark, both after its store — so a differing pointer
    // here says a value this writer never delivered is live, and its mark is the only
    // thing that will ever deliver it. Erasing it would lose that delivery outright;
    // keeping it costs one duplicate delivery of the current LKV at the next covering
    // sweep, exactly what the two fast paths above already permit. The compare is a
    // POINTER identity, and it is sound because `delivered` holds a strong reference for
    // the whole call: the published control block cannot be freed and its address reused
    // underneath the comparison. Both the racing insert and this erase take sweep_mutex_,
    // so a mark that survives is precisely one whose value a sweep still owes. (The
    // handler leg's null "consumed" sentinel matches a handler's permanently null LKV and
    // erases as before — a handler sweep delivers nothing anyway, deliver_current on a
    // null LKV.)
    if (v->read_stored().get() != delivered) return;
    // The hint drops with the mark — or alone, when it was stale over an absent key. Under
    // the lock, so no racing mark can raise it between the erase and the drop.
    v->set_pending_mark(false);
    if (pending_.erase(mem::as_span(key))) pending_count_.fetch_sub(1, std::memory_order_relaxed);
}

bool graph_t::apply_delivery_mode(vertex_t* v, delivery_mode_t mode,
                                  std::span<const std::byte> key) {
    // The one failable step, taken before anything changes (#1778): the set entry, drawn only
    // when the key is not in the set yet. It goes in UNDER the same lock as the mode store and
    // the pending erase, so no sweep ever sees the key in both sets (#895). An entry already
    // there names @p v: a key has one node for the graph's life (ADR-0057), and a retiree's
    // entry that `retire` has not dropped yet is kept from here on, because @p v is now
    // UNCONDITIONAL (#1884).
    const std::lock_guard lock(sweep_mutex_);
    mem::bytes_t k(*tables_);
    if (mode == delivery_mode_t::UNCONDITIONAL && !unconditional_.contains(key) &&
        (!mem::assign_bytes(k, key) ||
         unconditional_.try_emplace(std::move(k), v).value == nullptr))
        return false;
    v->set_delivery_mode(mode);
    // Leaving IF_NEWER retires any mark below, and the pending-mark hint (#1712) with it:
    // UNCONDITIONAL is swept via unconditional_ now (no double membership) and EXPLICIT is
    // never ancestor-swept.
    if (mode != delivery_mode_t::IF_NEWER) {
        v->set_pending_mark(false);
        if (pending_.erase(key)) pending_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    if (mode != delivery_mode_t::UNCONDITIONAL) (void)unconditional_.erase(key);
    return true;
}

/**
 * @brief Write a value into an already-resolved vertex (RFC-0008 §D).
 *
 * DOCTRINE — write-vs-retire (#1477, the ruling). `write(vertex_handle_t)` takes NO map lock,
 * while `retire` mutates the vertex under the unique one. Serialising a write against a
 * retire of the SAME vertex is therefore the CALLING PLANE's responsibility, not the graph's,
 * and that is a decision rather than an omission:
 *
 * - A map lock here would sit on the delivery hot path, which ADR-0019/#1431 spent real work
 *   making lock- and branch-free (delivery is byte- and instruction-identical per `link_id_t`
 *   since then). Paying a graph-wide lock per write to fence a control-plane event is the
 *   wrong trade at every point on the NARROW/MID/WIDE spectrum. RULED OUT.
 * - A stateful debug assert ("the caller holds an appropriate guard") would need the graph to
 *   model a guard it does not own, in a plane it cannot name. RULED OUT.
 *
 * What the graph DOES owe is that the race is well-defined rather than UB. Every member a
 * lock-free reader touches on this path is atomic: the LKV slot, `edges_`, `ext_` and its
 * value seam, the subscriber counters, `flags_`, `retire_gen_`, `delivery_mode_` (#895) and,
 * since #1477, `role_`. A write that races a retire may see the retiring occupant's role or
 * the placeholder default, and either answer is a legal outcome of an unordered pair of
 * operations — the caller decides which it wanted by ordering them.
 *
 * The transport plane shows the shape a plane's own fence takes: `ctl_txn_t`'s `ops_m_`
 * (#492 S6 / PR #1473) is held across BOTH phases of the decide-then-act seam, which is what
 * makes its write-vs-retire window unreachable. Any future two-phase scheme un-masks the same
 * window and owes itself the same fence.
 */
result_t<void> graph_t::write(vertex_handle_t v, view::rope_t value, std::string_view caller,
                              const net::link_kind_t* link) {
    vertex_t* const vx = v.get();
    if (vx == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    return write_impl(vx, std::move(value), caller, link);
}

result_t<void> graph_t::write(vertex_handle_t vh, const field_path_t& field, view::rope_t value,
                              std::string_view caller, const net::link_kind_t* link,
                              std::string_view session, link_pair_t session_link,
                              subscriber_entry_t* entry) {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    if (field.empty()) return write_impl(v, std::move(value), caller, link);
    // A field write targets a contiguous control TLV (settings / acl / subscribers);
    // materialize it (single-link: zero copy) before the field surface parses it. A
    // multi-link value's flatten draws from the ADR-0060 value_backend_. The refusal keeps
    // its cause (#917): an exhausted pool surfaces the injected-resource BACKPRESSURE
    // (§3 — transient) rather than letting field_write read an empty head back as a
    // malformed value, while a DEVICE-link value — permanently un-parsable on the CPU —
    // is TYPE_MISMATCH.
    const std::expected<view::view_t, tr::view::flatten_err_t> head =
        value.try_materialize(*value_backend_);
    if (!head) {
        return std::unexpected(head.error() == tr::view::flatten_err_t::NO_MEMORY
                                   ? status_t::BACKPRESSURE
                                   : status_t::TYPE_MISMATCH);
    }
    return field_write(
        v, field, *head,
        write_ctx_t{
            .subject = caller, .link = link, .session = session, .session_link = session_link},
        entry);
}

result_t<value_ref_t> graph_t::await(vertex_handle_t vh, std::uint64_t now, std::uint64_t deadline,
                                     std::string_view caller) {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    // ARM FIRST (#2655): the arm is where this await begins. Nothing before it reads the
    // vertex, so a write ordered before it is exactly a write before the call, and every write
    // after it unlinks the waiter, the gate below included (the subject seam is application
    // code and may write). Disarmed on every exit, a throwing wait included. The generation is
    // read here too, ahead of the gate: the gate's answer and the value served after the wake
    // then belong to one registration (RFC-0009 §B.6.2).
    const reg_read_t reg{.gen = vh.gen(), .checked = true};
    await_deadline_t d{.owner = this, .deadline = deadline};
    await_waiter_t w{.ctx = &d};
    v->arm_waiter(w, reg.gen);
    struct disarm_on_exit_t {
        await_waiter_t& w;
        ~disarm_on_exit_t() { (void)vertex_t::disarm_waiter(w); }
    } const disarm{w};
    // A vertex that is not registered has no registration to await under: NOT_FOUND, as a read
    // of it answers (§C.2). One test suffices: a retire after it moves the generation, which the
    // wake re-tests.
    if (!reg.holds(v)) return std::unexpected(status_t::NOT_FOUND);
    // await is the readiness form of a data READ — same gate, and a denied caller never
    // sleeps: it leaves before the wait, its waiter unlinked on the way out.
    if (!acl_allows(v, caller, acl_right_t::READ))
        return std::unexpected(status_t::PERMISSION_DENIED);
    if (deadline <= now) return std::unexpected(status_t::TIMEOUT);
    // One executor (#2596): nothing else can write or expire while this call runs, so a change
    // that has not landed yet cannot land before it returns. It answers as an expired deadline
    // does instead of waiting. Its own thread wrote any change that did land (the gate may write).
    if constexpr (tr::kSingleExecutor) {
        if (w.armed) return std::unexpected(status_t::TIMEOUT);
    }
    if (!vertex_t::wait_for_change(w)) return std::unexpected(status_t::TIMEOUT);
    return await_value(vh, w);
}

std::uint64_t graph_t::expire_awaits(std::uint64_t now) noexcept {
    // The stripes are process-wide, so a blocking waiter names its graph; one that is this
    // graph's and due leaves the list exactly as a change takes it, and its thread wakes on
    // the notify. A stripe with no waiter of either kind costs one load.
    std::uint64_t next = kNoDeadline;
    for (std::size_t idx = 0; idx < kVertexLockStripes; ++idx) {
        vertex_stripe_t& st = vertex_stripe_at(idx);
        if (st.waiters.load(std::memory_order_seq_cst) == 0) continue;
        const std::lock_guard lock(st.m);
        bool expired = false;  // notify only a stripe whose waiter this call ended
        for (await_waiter_t** p = &st.armed; *p != nullptr;) {
            await_waiter_t* const w = *p;
            // Only a blocking waiter (no fire) carries a deadline; an armed one's ctx is its own.
            auto* const d = w->fire == nullptr ? static_cast<await_deadline_t*>(w->ctx) : nullptr;
            const bool mine = d != nullptr && d->owner == this;
            if (!mine || d->deadline > now) {
                if (mine) next = std::min(next, d->deadline);
                p = &w->next;
                continue;
            }
            *p = w->next;
            w->armed = false;
            w->next = nullptr;
            d->expired = true;  // the waiter reads it under st.m
            st.waiters.fetch_sub(1, std::memory_order_seq_cst);
            expired = true;
        }
        if (expired) vertex_stripe_cv(idx).notify_all();
    }
    return next == kNoDeadline ? 0 : next;
}

result_t<value_ref_t> graph_t::await_value(vertex_handle_t vh, const await_waiter_t& w) const {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    // The registration the await was armed under, re-tested after what is read or run below, as
    // `read` re-tests its own: a waiter stays armed across a retire, and the write that wakes it
    // may belong to a later registration at this address (RFC-0009 §B.6.2). Local awaits too.
    const reg_read_t reg{.gen = w.gen, .checked = true};
    // Serve the woken value through the SAME ROLE DISPATCH `read` runs (RFC-0008 Amendment 2).
    // A HANDLER vertex answers `read` from its `on_read` seam and stores nothing, so the old
    // `read_stored()` here answered NOT_FOUND *after* the awaited write landed — await
    // contradicting the read contract it names as its own. The degradation that remains is the
    // read contract's: a handler with no `on_read` still answers NOT_FOUND, exactly as `read`
    // does. ACL was checked up front, so the arm is entered already gated.
    //
    // A RETAINING vertex (STORED_VALUE / STREAM) keeps the published fast path below,
    // untouched — the branch/leaf fork `read` takes is deliberately NOT mirrored here: await
    // observes assigns at ITS OWN vertex (RFC-0008 §A), so a branch vertex's await hands back
    // that vertex's own last-known-value, as it always has, not the composed subtree fold.
    if (v->role() == role_t::HANDLER) return read_handler_gated(v, reg);
    value_ref_t sp = v->read_stored();
    // never assigned, or assigned under a registration this await did not begin under
    if (!sp || !reg.holds(v)) return std::unexpected(status_t::NOT_FOUND);
    return sp;
}

result_t<void> graph_t::arm_await(vertex_handle_t vh, await_waiter_t& w, std::string_view caller) {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    // The registration the handle names, re-tested before the gate, so the gate's answer is
    // never recorded under a later registration. A vertex that is not registered parks nothing:
    // NOT_FOUND, as `await` answers.
    const reg_read_t reg{.gen = vh.gen(), .checked = true};
    if (!reg.holds(v)) return std::unexpected(status_t::NOT_FOUND);
    // The same up-front gate `await` runs: a denied caller cannot park a waiter either.
    if (!acl_allows(v, caller, acl_right_t::READ))
        return std::unexpected(status_t::PERMISSION_DENIED);
    // A waiter with no fire is a blocking await's (#2579): armed here it would be read as one,
    // its ctx taken for an await_deadline_t, and never fired.
    if (w.fire == nullptr) return std::unexpected(status_t::TYPE_MISMATCH);
    v->arm_waiter(w, reg.gen);
    return {};
}

bool graph_t::disarm_await(await_waiter_t& w) noexcept { return vertex_t::disarm_waiter(w); }

result_t<std::size_t> graph_t::history(vertex_handle_t vh, std::span<value_ref_t> out) const {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    if (v->role() != role_t::STREAM) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    // local-only helper => local (empty) context, which re-tests nothing
    if (subject_lookup_.installed() &&
        acl_judge(v, {}, acl_right_t::READ) != gate_verdict_t::ALLOWED)
        return std::unexpected(status_t::PERMISSION_DENIED);
    return v->history_into(out);  // one refcount share per entry, no allocation
}

result_t<std::size_t> graph_t::drain_unflushed(vertex_handle_t vh,
                                               mem::block_array_t<value_ref_t>& out,
                                               std::uint64_t* gap_before) {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    if (v->role() != role_t::STREAM) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    // Same gate as `history`, for the same reason: a drain hands back the same ring entries a
    // history read serves, so an ungated drain would be a READ-gate bypass (local-only helper
    // => local (empty) context).
    if (subject_lookup_.installed() &&
        acl_judge(v, {}, acl_right_t::READ) != gate_verdict_t::ALLOWED)
        return std::unexpected(status_t::PERMISSION_DENIED);
    return v->drain_unflushed(out, gap_before);
}

result_t<void> graph_t::mark_flushed(vertex_handle_t vh) {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    if (v->role() != role_t::STREAM) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    // No ACL gate: nothing is disclosed and nothing is delivered — the cursor just moves. The
    // owner-side shape `propagate` and `set_retention` already carry.
    v->mark_flushed();
    return {};
}

result_t<subscription_t> graph_t::admit_subscriber(vertex_t* v, std::uint32_t gen, subscriber_t s,
                                                   std::string_view caller,
                                                   std::optional<std::size_t> slot,
                                                   link_id_t link_token, std::uint32_t expect,
                                                   std::string_view session,
                                                   std::string_view link) {
    // The single admission step (ADR-0049): every door lands here, so the READ gate
    // and the transient-local durability latch apply UNIFORMLY — which invariants fire no
    // longer depends on which door an edge entered through.
    // The subscription gate (#81, ADR-0026, RFC-0036 Amendment 1), one for every party:
    // appending a subscriber edge requires READ on this (the producer's) :acl, under the
    // door's caller context — a subscription delivers what a read would — and WRITE on the
    // edge's target. A replace (`slot`) passed READ and WRITE on the displaced edge's target at
    // its own door, the `:subscribers[N]` arm, before the slot was looked up; READ is not run
    // twice, and the new edge's target is judged here.
    //
    // The verdict is about THIS registration of `v`, so its retirement generation is read
    // first (ADR-0062): the slot verb below lands only while it is still the same one.
    // That slot verb is this append's re-test: an append that overlaps a retire and a new
    // registration answers NOT_FOUND there. The gate re-reads the generation it judges and
    // re-tests nothing, so the landing below is held to the gate's own reading.
    reg_read_t gate{.gen = gen};
    if (!may_subscribe(v, !slot, s.callback != nullptr, s.target_key, s.remote.get(), caller, gate))
        return std::unexpected(status_t::PERMISSION_DENIED);
    // The landing is held to the registration the door resolved (#3428): a gate that judged a
    // later one cannot carry the edge onto it.
    const std::uint32_t generation = gen;
    // The edge's identity (RFC-0030 §9.7, #3429), minted here for every admitted edge, an
    // owner's local one included, and carried into its published entry by the slot verb.
    s.generation = mint_entry_generation();
    const std::uint32_t minted = s.generation;

    // Mint the local target's binding ONCE, here (#830) — after every door has finished
    // deciding what `s.target_key` is (`subscribe_wire` CLEARS it for a remote binding, so a
    // mint at any earlier door would bind an edge that has no local target). The canonical
    // walk this replaces is `find_ptr` per delivery, linear in the target's address depth;
    // the deref that replaces it is flat. Failure here is not an error: an unbound edge
    // simply keeps the canonical spelling, which is what a target that does not exist yet,
    // one that is a placeholder, and one whose generation has saturated all get.
    // `vertex_slot` answers nothing for an absent (null) target, so that case needs no test.
    if (s.target_key) {
        if (const auto slot = vertex_slot(handle_of(find_ptr(*s.target_key))))
            s.binding = target_binding_t{.index = slot->index, .generation = slot->generation};
    }

    // Latch the current value to the new subscriber iff THIS SUBSCRIBER asked for it
    // (`policy.durability_request()`, RFC-0022 §3.A) and the producer already holds an LKV
    // (RFC-0004 §D / Q4) — for EVERY door, not just the wire one (the ADR-0049 behavior
    // alignment). Before RFC-0022 the predicate was the producer's single
    // `settings.durability` flag, which latched for every subscriber of a transient-local
    // vertex whether or not it wanted the replay. vertex_t::add_edge appends the
    // slot and snapshots the latch's dispatch view + the LKV atomically under the vertex
    // lock; delivery runs OUTSIDE it (the remote sink does transport I/O; a callback /
    // target re-dispatch may re-enter the graph) through the SAME dispatch_edge legs a
    // write fans out with.
    // The observer's inputs, captured BEFORE `s` is moved into the slot verb below and before
    // a replace overwrites the slot it displaces. Both are refcount clones of already-owned
    // segments, so this costs no byte copy — and it is skipped outright unless an observer is
    // installed. Both are built in the one expression that tests it, so each view is
    // constructed once.
    struct observed_t {
        view::view_t admitted;   // the record this admission lands
        view::view_t displaced;  // an append names no slot: `edge_source(kNoSlot)` is empty
    };
    const observed_t observed =
        observing_subscriptions()
            ? observed_t{s.source_view,
                         v->edge_source(slot.value_or(vertex_t::kNoSlot)).value_or(view::view_t{})}
            : observed_t{};
    // An append that carries a SUBSCRIBER record is checked for a duplicate under the slot
    // verb's lock (RFC-0030 §9.7 rule 2); a replace names its slot and never is.
    vertex_t::edge_match_t match;
    // The link hold (#1816): a clone of the admitted edge's cold half, so its delivery link
    // can be named after `s` is moved into the slot, and the cold half a replace displaces.
    const remote_ptr_t admitted = s.remote;
    remote_ptr_t displaced;

    edge_latch_t latch;
    std::size_t idx = 0;
    // THE ADMISSION RECORD (#2814). An admitted edge holds four charges, and they are one
    // record: taken below in one order, refused whole, and given back whole by
    // `release_admission`, the one release every edge that ends one at a time goes through —
    // this step's own refusal, a replace's displaced edge, a clear and a retirement. The record
    // stores nothing: the edge's own cold half names its link and its session, and whether
    // the edge was counted is what the verb that ended it answers.
    //
    // The edge block comes first, ahead of every charge, so a refusal there leaves nothing to
    // undo: the listener count lives in it (#2673). An append reserves it (an exhausted table
    // source refuses BACKPRESSURE, the answer the append's own refusal gives); a replace
    // allocates nothing, because an edgeless vertex has no slot a `:subscribers[N]` index could
    // name.
    //
    // 1. The session's ADMIT (#1841): an embedder's per-session budget refuses here,
    //    BACKPRESSURE, with nothing yet taken, and ahead of the index entry, so a refusal a
    //    peer can repeat never grows the index. A local edge has no session (its door passes
    //    none), so it is never offered.
    // 2. The link hold (#1816), taken BEFORE the edge can be seen: a departure that evicts the
    //    edge the instant it lands gives the hold back, and must find one to give. Outside
    //    every graph lock, as the receiver takes its own.
    // 3. The departure index entry (#1071), under the link the edge is admitted OVER. The
    //    spelling is `vertex_t::evict_link_edges`'s, not a paraphrase of it: the NAME of the
    //    link whose pair the edge stores first, `caller` when it stores none. The stored link
    //    is the link the edge was admitted over, which for a field_write edge is a link with no
    //    route (#2135); a field_write that no link carried has only its caller (#943), and
    //    keying on the delivery link alone un-indexes either. Deliberately BEFORE the append
    //    and not conditional on it succeeding: the index is a superset (see link_index_t), so
    //    an admission the slot verb then refuses leaves a stale entry, which costs one no-op
    //    eviction, whereas indexing only on success would open a window where the edge is live
    //    and unindexed — a departure could then miss it, which is a leaked subscriber edge
    //    rather than a wasted comparison. The carried token rides along (#1417) and is CHECKED
    //    against that spelling rather than trusted: the two cases where it is the wrong key — a
    //    mount-routed target, whose delivery link is the mount's and not the arrival's, and the
    //    `caller` fallback — are exactly the ones the name compare inside rejects, so neither
    //    can silently un-index the edges #943 and #1071 fixed.
    // 4. The listener count, raised BEFORE the slot exists, not after (#635), and with the slot
    //    change under one shared map hold (below). fan_out SKIPS the entire snapshot when this
    //    count reads zero, so a raise that TRAILED the append would leave a window where the
    //    edge is live and invisible: a publish landing in it delivers to nobody, while the
    //    latch taken inside the edge verb already holds the PREVIOUS value — the new subscriber
    //    would miss that write outright. Raising first inverts the window into the harmless
    //    direction (a count with no slot yet ⇒ one snapshot that finds nothing).
    //    vertex_t::own_subs_ordered carries the ordering argument. The count is settled inside
    //    that hold for every outcome, a displaced edge's included, so `release_admission` gives
    //    back only the hold and the session charge.
    //
    // A refused index entry (#1778: the table source is exhausted) refuses the admission for
    // the same reason, since an edge that no departure can find is a leak and not a degraded
    // delivery, and it is answered as the REFUSED an append whose array could not be published
    // answers. So from the ADMIT on there is one refusal arm, and it releases the record.
    //
    // Every refusal below answers from one table, indexed by `edge_replace_t`'s refusals, which
    // lead that enumeration: an index no slot answers to (OUT_OF_RANGE), a source that could
    // not carry the edge (REFUSED) and an edge that changed under the write (EDGE_CHANGED). A
    // replace with no block is the first, an append whose block was refused the second. The
    // last entry, NOT_FOUND, is for an admission that ran no slot verb at all (below).
    constexpr status_t kRefusal[] = {status_t::INVALID_PATH, status_t::BACKPRESSURE,
                                     status_t::PERMISSION_DENIED, status_t::NOT_FOUND};
    if (slot ? !v->has_edges() : !v->reserve_edges(*tables_))
        return std::unexpected(kRefusal[!slot]);
    // A refused ADMIT has taken nothing. An append that retries a live subscription still
    // answers that entry (RFC-0030 §9.7 rule 2), so the refusal looks for it first; a replace
    // names its own slot and is not looked up.
    if (!session_event(session_event_t::kind_t::ADMIT, session, v, caller)) {
        constexpr vertex_t::same_subscription_fn_t kLookup[] = {&same_subscription, nullptr};
        const std::size_t live = v->duplicate_of(s, kLookup[slot.has_value()], match);
        const result_t<subscription_t> answer[] = {
            std::unexpected(status_t::BACKPRESSURE),
            subscription_t{v, {static_cast<std::uint32_t>(live), match.generation}}};
        return answer[live != vertex_t::kNoSlot];
    }
    hold_link(delivery_link(admitted), true);
    // A refused entry runs no slot verb: the landing below is held to the ceiling generation,
    // which `bound_generation_matches` never accepts (vertex_handle.hpp pins that clause with a
    // static_assert), and it answers REFUSED's BACKPRESSURE rather than NOT_FOUND.
    const bool indexed = link_index_.index_vertex(session, link_token, v);
    const std::uint32_t lands_on[] = {kGenerationSaturated, generation};
    constexpr std::size_t kNoVerb[] = {1, std::size(kRefusal) - 1};
    // An append answers in the replace verb's terms, so both share the refusal arm below: a
    // fresh slot is a FILLED_EMPTY add, and a `kNoSlot` is REFUSED — the injected resource
    // could not carry the edge (#477 / #635: publishing the new edge array is the one
    // allocation an append now makes), BACKPRESSURE being the injected-resource status
    // (ADR-0060 §3), the same one the store leg answers on exhaustion.
    // A duplicate (RFC-0030 §9.7 rule 2) swapped nothing in and added no listener, which is
    // how a swap of a live edge is counted: its speculative raise goes back.
    constexpr vertex_t::edge_replace_t kAppended[] = {vertex_t::edge_replace_t::FILLED_EMPTY,
                                                      vertex_t::edge_replace_t::REFUSED,
                                                      vertex_t::edge_replace_t::REPLACED_ACTIVE};
    // What each outcome gives back of the speculative count, indexed by `edge_replace_t`. Only
    // filling a CLEARED slot is genuinely a new listener, and a displaced SUSPENDED edge was
    // never counted (#1533), so it is an add too. Swapping a live one leaves the count be, and
    // a refusal adds nothing — both give the speculative raise back. The unwind costs a second
    // subtree walk on a control-plane-COLD path, which is the right side to pay on:
    // over-counting only ever buys a snapshot that finds nothing, while under-counting drops a
    // delivery. A REFUSED replace changed nothing (#1622): the displaced edge still delivers,
    // so the raise and hold go back exactly as for an index no slot answers to, and an
    // unpublished append would be a subscription that never receives.
    constexpr std::int32_t kGiveBack[] = {1, 1, 1, 0, 1, 0};
    // A registration retired since the gate lands nothing, whether or not the address has been
    // registered again since: the verdict was about the vertex that left, and a retired vertex
    // carries no edge into a later registration. It answers NOT_FOUND, as an unsubscribe and
    // the owner-side setters (#2669) do for a vertex that is no longer registered: the refusal
    // no slot verb gives. The generation test is `bound_generation_matches`, the one every
    // generation check uses: at the ceiling the counter stops, a retire since can no longer be
    // told apart, and the admission is refused the same way.
    vertex_t::edge_replace_t r = vertex_t::edge_replace_t::EDGE_CHANGED;
    std::size_t refusal = kNoVerb[indexed];  // until a slot verb runs
    {
        // The count and the slot change under ONE shared map hold, as set_suspended and
        // evict_link_edges take them: a retire (unique hold) reads own_subs() before zeroing
        // it and takes the slot table, so it must see the two agree, and registration cannot
        // change while it is held.
        const std::shared_lock lock(map_mutex_);
        if (v->registered() && bound_generation_matches(v->retire_gen(), lands_on[indexed])) {
            note_subscribers(v, +1);  // RFC-0005: descendants' writes now bubble here
            // The #635 window (#2849): counted, no slot yet. A test runs its racing write here.
            ::tr::detail::fire_fault_hook<::tr::detail::admit_count_raised_hook_t>();
            if (slot) {
                // RFC-0009 §D.1 replace: the SAME door, so the latch below applies identically
                // to a replace and to an append (ADR-0049); the READ gate ran at the `[N]` arm.
                // An index no slot answers to is a malformed address, not a silent no-op — and
                // refusing it is what stops a wire-supplied `:subscribers[65535]` from growing
                // the slot vector.
                r = v->replace_edge(*slot, std::move(s), expect, &latch, &displaced);
                idx = *slot;
            } else {
                idx = v->add_edge(std::move(s), &latch, *tables_, &same_subscription, &match);
                r = kAppended[(idx == vertex_t::kNoSlot) + 2u * match.found];
            }
            refusal = std::to_underlying(r);
            note_subscribers(v, -kGiveBack[refusal]);
        }
    }
    // The refusals lead the enumeration, so one test takes them all and the table names the
    // status.
    if (r <= vertex_t::edge_replace_t::EDGE_CHANGED) {
        release_admission(admitted, v);
        return std::unexpected(kRefusal[refusal]);
    }
    // A duplicate landed nothing: its record goes back whole, as a refusal's does, and it
    // answers the live entry it matched, which changed in no way an observer could see. Only
    // an append that carries a record can be one; it answers the live entry's generation.
    if (match.found) {
        release_admission(admitted, v);
        return subscription_t{v, {static_cast<std::uint32_t>(idx), match.generation}};
    }
    // The displaced edge's record goes back next, right behind the slot verb as a clear's does,
    // so a replace is net zero on every charge before the observer's two calls or the latched
    // replay below; its count already went back inside the hold. Its hold and its charge trail
    // the admitted edge's, taken above, so a replace over the same link or session never lets
    // either touch zero between the two (#1816, #1841).
    release_admission(displaced, v);
    // A replace that displaced an edge — delivering or suspended — is two events, in
    // causal order: the old subscription ended and a new one began. Reporting only the
    // ADDED would leave an observer's inventory holding an edge that no longer exists. The
    // REMOVED names the session the displaced edge was charged to, not the replacer's, and its
    // generation: the replace landed only on the edge `expect` names.
    if (r != vertex_t::edge_replace_t::FILLED_EMPTY)
        notify_subscription(sub_event_t::kind_t::REMOVED, v, caller, link, displaced,
                            observed.displaced, idx, expect);

    // The ADR-0049 durability latch is the one dispatch that does NOT come through `fan_out`,
    // so it brackets itself: a latched replay invokes the same user callback a publish does,
    // and an `unsubscribe()` issued from inside it is just as re-entrant (ADR-0080). Scoped to
    // the `if`, so an admission that latched nothing constructs nothing.
    if (latch.value) {
        const dispatch_scope_t dispatch_scope;
        dispatch_edge(latch.edge, *latch.value);
    }
    // Last, and only on the success path: an edge the caller was told about is an edge that
    // landed. No graph lock is held here — the slot verb released the vertex stripe lock and
    // its block released the map hold — and the durability latch has already been
    // dispatched, so the observer never runs interleaved with this subscription's own replay.
    notify_subscription(sub_event_t::kind_t::ADDED, v, caller, link, admitted, observed.admitted,
                        idx, minted);
    return subscription_t{v, {static_cast<std::uint32_t>(idx), minted}};
}

std::string_view graph_t::edge_session(const remote_ptr_t& remote, std::span<char> scratch) const {
    // The session's NAME, asked of the link object (#1941): the edge stores its link as a
    // pair, and only the session seam still keys by name. An edge no link carried has its
    // caller as its session (#943), and a local edge has none. A build without the session seam
    // charges no session at all, so it names none.
    if constexpr (!kSessionAdmission) {
        return {};
    } else {
        const auto name = link_name_.get();
        if (!remote) return {};
        return remote->link.valid() && name.fn != nullptr ? name.fn(name.ctx, remote->link, scratch)
                                                          : remote->caller();
    }
}

void graph_t::release_admission(const remote_ptr_t& remote, const vertex_t* v) const {
    // A build without the session seam has no name slot (its read is the uninstalled constant)
    // and its RELEASE folds away below, so nothing here survives.
    std::array<char, net::kPeerNameChars> scratch{};
    const std::string_view session = edge_session(remote, scratch);
    // The hold and the charge of this one edge, as `release_edges` gives back n of them. Not
    // through it: called here, the RELEASE folds away in a build without the seam and takes
    // the name above with it, where an out-of-line call would still have to be handed one.
    hold_link(delivery_link(remote), false);
    (void)session_event(session_event_t::kind_t::RELEASE, session, v, {});
}

void graph_t::release_edges(link_pair_t link, std::string_view session, const vertex_t* v,
                            std::size_t n) const {
    // One event per edge, like the hold (#1816): the receiver keeps a plain count and nothing
    // else. In a build without the seam the loop's body is `true` and folds away.
    hold_link(link, false, n);
    for (std::size_t i = 0; i < n; ++i)
        (void)session_event(session_event_t::kind_t::RELEASE, session, v, {});
}

bool graph_t::dispatch_session_event(session_event_t::kind_t kind, std::string_view session,
                                     const vertex_t* v, std::string_view caller) const {
    // The coherent read (#1049), then dispatch from the snapshot. A local edge, which has no
    // session, never reaches here (`session_event`): its admission is the owner's own decision.
    const auto hook = session_admission_.get();
    if (hook.fn == nullptr) return true;
    // A refused producer render reports an EMPTY producer, as `notify_subscription`'s does: the
    // session is the decision's key, and the producer is context. Nothing renders on END.
    std::array<std::byte, 256> scratch;  // a stack frame first (#1778)
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t producer(frame);
    if (v != nullptr) (void)try_build_key(v, producer);
    return hook.fn(hook.ctx, session_event_t{.kind = kind,
                                             .session = session,
                                             .producer = wire::key_view_t{mem::as_span(producer)},
                                             .caller = caller});
}

void graph_t::notify_subscription(sub_event_t::kind_t kind, const vertex_t* v,
                                  std::string_view caller, std::string_view link,
                                  const remote_ptr_t& edge, const view::view_t& sub_tlv,
                                  std::size_t slot, std::uint32_t generation) const {
    // Every door reports (#3447): the owner's own doors pass the empty caller, which the event
    // carries as an empty subject.
    if (!observing_subscriptions()) return;
    // The COHERENT read (#1049) — `observing_subscriptions` above is only the cheap hint
    // that guards the decode work below. Taken before that work so the event is built at
    // all only for a pair this call will actually dispatch to.
    const auto observer = subscription_observer_.get();
    if (observer.fn == nullptr) return;
    // Decode the target from the record ITSELF, not from the parsed slot: subscribe_wire
    // deliberately drops target_key for a remote binding, but the PATH the peer sent is still
    // what an observer wants to see (sub_event_t::target carries the caveat). A slot with no
    // stored TLV, or one whose PATH is malformed, reports an EMPTY target rather than
    // suppressing the event — the mutation happened either way.
    std::span<const std::byte> target;  // borrowed from `sub_tlv` (#1885: no copy)
    if (!sub_tlv.empty()) {
        if (const auto tlv = wire::tlv_node_t::over(sub_tlv);
            tlv && tlv->type() == type_t::SUBSCRIBER) {
            for (const wire::tlv_node_t child : tlv->children()) {
                if (child.type() != type_t::PATH) continue;
                if (const auto k = wire::path_key(child)) target = *k;
                break;
            }
        }
    }
    // A refused producer render reports an EMPTY producer, on the same terms as the target
    // above: the mutation happened either way.
    std::array<std::byte, 256> scratch;  // the render is a stack frame first (#1778)
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t producer(frame);
    (void)try_build_key(v, producer);
    // The edge's session, named as its RELEASE names it. The buffer is declared here, past the
    // early-outs; whether the frame reserves it only on this path is the compiler's choice.
    std::array<char, net::kPeerNameChars> name{};
    const std::string_view session = edge_session(edge, name);
    observer.fn(observer.ctx, sub_event_t{.kind = kind,
                                          .producer = wire::key_view_t{mem::as_span(producer)},
                                          .target = wire::key_view_t{target},
                                          .link = link,
                                          .session = session,
                                          .slot = slot,
                                          .subject = caller,
                                          .generation = generation});
}

result_t<subscriber_entry_t> graph_t::subscribe(const path_t& src, const path_t& target,
                                                delivery_policy_t policy) {
    vertex_t* v = find_ptr(src.key());
    if (!v) return std::unexpected(status_t::NOT_FOUND);
    // A field has no notification surface (reference/02 §#585): refuse a `:field` source as
    // the wire AWAIT does, rather than binding the whole vertex (#2113). A delivery lands on a
    // vertex, never in a field, so a `:field` target is refused alike instead of being dropped.
    if (!src.field().empty() || !target.field().empty())
        return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    // ADR-0049: the sugar ENCODES the same SUBSCRIBER{PATH} TLV a wire subscribe carries
    // and enters the field-write door — subscribe-time is control-plane-cold, so the
    // encode/parse round-trip is irrelevant, and the edge reads back from :subscribers[]
    // byte-identically to a wire-made one. The target path's key IS the PATH payload
    // (the packed segment records, RFC-0018 / docs/reference/03), embedded verbatim. Runs under
    // the empty (local) caller context, so a resolver that assigns local callers a
    // subject sees these too (#81, ADR-0026).
    const std::span<const std::byte> key = target.key();
    // The optional SETTINGS child, built first so its size is known when the SUBSCRIBER
    // header is emitted. An all-zero policy emits NOTHING — the absent case of RFC-0022
    // §3.A — so a caller that states no policy produces the exact bytes it did before, and
    // the existing `subscriber-path` conformance vector still describes this encoder.
    //
    // Staged on a stack frame first and the table source past it (#1885), and every refusal
    // is BACKPRESSURE: nothing has been admitted yet.
    std::array<std::byte, 256> scratch;
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t qos(frame);
    if (policy.bits != 0) {
        mem::bytes_t members(frame);
        if (!wire::emit_name(members, "delivery_policy") ||
            !wire::emit_value_le(members, policy.bits, 2) ||
            !wire::emit_tlv(qos, type_t::SETTINGS, opt_t{.pl = true}, mem::as_span(members)))
            return std::unexpected(status_t::BACKPRESSURE);
    }
    mem::bytes_t sub(frame);
    if (!sub.reserve(8 + key.size() + qos.size()) ||
        !wire::emit_header(sub, type_t::SUBSCRIBER, opt_t{.pl = true},
                           4 + key.size() + qos.size()) ||
        !wire::emit_header(sub, type_t::PATH, opt_t{}, key.size()) ||
        !sub.append(key.data(), key.size()) || !sub.append(qos.data(), qos.size()))
        return std::unexpected(status_t::BACKPRESSURE);
    // Lent for the call: the `:subscribers` door copies the record it keeps (#3297).
    lent_bytes_t record;
    field_path_t field;
    (void)field.steps.push_back(  // the first of kMaxFieldDepth slots: cannot be full
        field_step_t{.name = "subscribers", .indexed = true, .append = true});
    // The entry the append installed, or the live one it duplicated (#3429).
    subscriber_entry_t entry;
    if (const result_t<void> r =
            field_write(v, field, record.lend(mem::as_span(sub)), write_ctx_t{}, &entry);
        !r)
        return std::unexpected(r.error());
    return entry;
}

result_t<subscription_t> graph_t::subscribe(const path_t& src, subscriber_fn_t fn, void* ctx,
                                            delivery_policy_t policy) {
    vertex_t* v = find_ptr(src.key());
    if (!v) return std::unexpected(status_t::NOT_FOUND);
    if (!src.field().empty()) return std::unexpected(status_t::SCHEMA_NOT_FOUND);  // #2113
    // A callback cannot ride a TLV, so this sugar has no parse to share — it still
    // enters the same single admission step as every other door (ADR-0049), under the
    // empty (local) caller context. The policy lands on the slot directly, which is where
    // the wire door's parse would have put it.
    subscriber_t s;
    s.callback = fn;
    s.callback_ctx = ctx;
    s.policy = policy;
    return admit_subscriber(v, v->retire_gen(), std::move(s), {});
}

result_t<void> graph_t::set_suspended(const subscription_t& sub, bool suspended) {
    vertex_t* const v = sub.vertex_;
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);
    // No subscribe gate and no re-admission: the edge's admission decision stands (#1533).
    // The RFC-0005 counts are of DELIVERING edges, so the toggle moves them, under ONE shared
    // map hold with the flip, as evict_link_edges does: a concurrent retire (unique lock) reads
    // own_subs() before zeroing it and must see the pair whole. A resume counts FIRST, the
    // order admit_subscriber uses (seq_cst ahead of the entry going live, against the
    // fan-out's own_subs_ordered skip), and gives the count back if nothing changed; a suspend
    // uncounts after the flip. Over-counting in between only buys a snapshot that skips it.
    const std::shared_lock lock(map_mutex_);
    const std::int32_t up = suspended ? 0 : 1;
    note_subscribers(v, up);
    const vertex_t::edge_suspend_t r =
        v->set_edge_suspended(sub.entry_.slot, sub.entry_.generation, suspended);
    note_subscribers(v, r != vertex_t::edge_suspend_t::CHANGED ? -up : up - 1);
    if (r == vertex_t::edge_suspend_t::NOT_FOUND) return std::unexpected(status_t::NOT_FOUND);
    return {};  // no replay: a resume delivers from the next propagated value
}

result_t<bool> graph_t::is_suspended(const subscription_t& sub) const {
    if (sub.vertex_ == nullptr) return std::unexpected(status_t::NOT_FOUND);
    if (const std::optional<bool> s =
            sub.vertex_->edge_suspended(sub.entry_.slot, sub.entry_.generation))
        return *s;
    return std::unexpected(status_t::NOT_FOUND);
}

result_t<void> graph_t::unsubscribe(const subscription_t& sub) { return unsubscribe(sub, nullptr); }

result_t<void> graph_t::unsubscribe(const subscription_t& sub, subscriber_release_fn_t release) {
    if (sub.vertex_ == nullptr) return std::unexpected(status_t::NOT_FOUND);

    // The in-process counterpart of the wire ":subscribers[N] clear" (graph_fields.cpp):
    // deactivate the slot, then unwind the RFC-0005 listener bookkeeping — the SAME order and
    // the SAME helper the wire path uses, so both doors leave identical counters. clear_edge
    // RECLAIMS the slot's retained state (target key, segment pin, cold remote half) and
    // leaves an inert, index-stable shell that add_edge reuses; an in-flight delivery already
    // snapshotted the edge (ADR-0041 §2) and completes untouched — which is exactly why the
    // `{fn, ctx}` leg, the one part of that snapshot the library does NOT own a copy of, needs
    // the grace point below.
    //
    // Nothing was retired ⇒ nothing is owed. A NOT_FOUND return must not run the hook: the
    // caller may hand the same hook to several handles, and a signal for an edge that was
    // never cleared would free a context another live subscription is still delivering to.
    // The clear lands only on the edge of the handle's generation (#3429): a second or stale
    // unsubscribe, whose slot a later subscribe reused, clears nothing and releases nothing.
    void* retired_ctx = nullptr;
    if (!clear_subscriber_slot(sub.vertex_, sub.entry_.slot, sub.entry_.generation, {}, {},
                               &retired_ctx))
        return std::unexpected(status_t::NOT_FOUND);

    // The grace point (ADR-0080). Reached HERE — synchronously, before returning — whenever
    // nothing can still be holding the pair: this thread holds no dispatch under the two
    // per-thread policies, and NO participant is mid-dispatch under `reclaim_qsbr`. That is
    // every ordinary unsubscribe, and every unsubscribe at all under `reclaim_strict`. Only the
    // cases that genuinely overlap a live snapshot defer; either way the library decided by
    // itself, and the caller was told rather than asked.
    // A pair refused a slot is the one refusal that cannot leave nothing changed: the edge is
    // already gone. So it is answered and counted, and the hook is never run (`retire_pair`).
    if (release != nullptr && !retire_pair({.ctx = retired_ctx, .release = release})) {
        refused_release_.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(status_t::BACKPRESSURE);
    }
    return {};
}

graph_t::reclaim_refusals_t graph_t::reclaim_refusals() const noexcept {
    return {.release_refused = refused_release_.load(std::memory_order_relaxed),
            .park_refused = refused_park_.load(std::memory_order_relaxed),
            .retire_refused = refused_retire_.load(std::memory_order_relaxed)};
}

void graph_t::hold_link(link_pair_t link, bool held, std::size_t n) const {
    // One call per edge, never a batched delta: the receiver's reference count is the whole
    // of the hold (#1816), so it is told exactly what an edge-by-edge walk would tell it.
    if (!link.valid()) return;
    const auto hook = link_hold_.get();
    if (hook.fn == nullptr) return;
    for (std::size_t i = 0; i < n; ++i) hook.fn(hook.ctx, link, held);
}

bool graph_t::sample_stats(std::string_view seam_class, std::string_view seam_name,
                           stats_block_t* out) const noexcept {
    // One coherent {fn, ctx} read, then dispatch from the SNAPSHOT — never from the members
    // (`sink_slot.hpp`'s contract). An unset slot is the no-transport-plane node, and its
    // answer is the same "not published here" a router that does not know the seam gives.
    const auto sink = stats_sampler_.get();
    if (sink.fn == nullptr) return false;
    return sink.fn(sink.ctx, seam_class, seam_name, out);
}

result_t<void> graph_t::subscribe_wire(vertex_handle_t vh, view::view_t source_view,
                                       view::view_t return_route, std::string_view link,
                                       view::view_t reverse_route, std::string_view caller,
                                       link_id_t link_token, link_pair_t link_pair,
                                       subscriber_entry_t* entry) {
    // A handle from an earlier registration is refused first, before anything reads the vertex
    // or reaches the gate, the session seam or the link holds (#3428); the admission below
    // re-tests the handle's registration where it lands, for a retire that overtakes the call.
    vertex_t* const v = vh.get();
    // The route is this door's precondition, not an optional extra (#1055). This door's edge
    // delivers over the RETURN ROUTE and nowhere else: when `dispatch_edge` gated its remote
    // leg on the link, a routeless edge here bought one `FWD{WRITE}` per publish whose `dst`
    // was a zero-byte PATH, and since #2135 it gates on the route, so the same edge would
    // deliver nowhere at all. Either way it is a subscription that cannot be served, refused
    // once, here, rather than re-checked on every delivery. INVALID_PATH because that is what
    // an empty PATH TLV is.
    //
    // An empty LINK is refused the same way, so a routed edge always has both (#2135): a
    // route with no link would take the remote leg and hand the sink a delivery with nowhere
    // to go. Every in-tree caller passes the arrival link; an embedder's call is the case.
    // The link's PAIR is the edge's stored session (#1941), so one without it is refused
    // the same way: the edge would hold a name its delivery never reads. One refusal, indexed:
    // a stale handle's NOT_FOUND ahead of a malformed address's INVALID_PATH.
    const bool malformed = return_route.empty() || link.empty() || !link_pair.valid();
    if (const std::size_t refusal = 2u * (v == nullptr) + malformed; refusal != 0) {
        constexpr status_t kRefused[] = {status_t::NOT_FOUND, status_t::INVALID_PATH,
                                         status_t::NOT_FOUND, status_t::NOT_FOUND};
        return std::unexpected(kRefused[refusal]);
    }
    // Parse the owned SUBSCRIBER copy ONCE (ADR-0049) through the door parse every subscriber
    // door shares (#869): decode, type check, parse, and the zero-copy retain the slot keeps.
    subscriber_t s;
    if (const auto parsed = parse_wire_subscriber(source_view, s, *tables_); !parsed)
        return std::unexpected(parsed.error());
    // The subject the subscribe (READ) gate and every delivery run under (#81, ADR-0026, RFC-0021
    // §E): the WRITER's, and the link's own name for a caller that supplied none, which is byte for
    // byte what this door stored before the two claims were separated (ADR-0082). At a FLAT
    // listener every peer shares one delivery link and each has its own subject.
    const std::string_view gate = caller.empty() ? link : caller;
    subscriber_entry_t unasked;
    return admit_record(v, vh.gen(), std::move(s), gate,
                        record_route_t{.route = std::move(return_route),
                                       .reverse = std::move(reverse_route),
                                       .session = link,
                                       .pair = link_pair,
                                       .token = link_token},
                        link, std::nullopt, 0, entry != nullptr ? *entry : unasked);
}

result_t<void> graph_t::admit_record(vertex_t* v, std::uint32_t gen, subscriber_t s,
                                     std::string_view gate, record_route_t at,
                                     std::string_view link, std::optional<std::size_t> slot,
                                     std::uint32_t expect, subscriber_entry_t& entry) {
    // RFC-0021 §4.A/§4.B.1: the `PATH` child, when it routes through a MOUNT, is the delivery
    // target spelled in THIS (the producer's) frame — the same frame a `FWD`'s `dst` is
    // resolved in, because a delivery IS a write (RFC-0004 §D). The edge takes the MOUNT's link
    // and the residual below it, so `evict_link_edges(<the writer's session>)` no longer
    // matches and the subscription outlives whoever wrote it (§4.C, #491). Every door asks,
    // the owner's own field write and `subscribe(src, target)` included (#3447): RFC-0021
    // Amendment 1 leaves in-process code the full frame of reference, so a target under a mount
    // reaches the remote whichever door named it.
    //
    // A `PATH` that matches NO mount keeps its door's binding: a wire subscribe's arrival
    // session (§4.B.2 is §7's unruled open question 3, and in-tree wire senders still spell the
    // target in the CONSUMER's own frame), a field write's local edge. What is NOT tolerated is
    // the mount-involving failure — §F: a target that names a mount it cannot deliver through
    // is an error, never a silent degrade, because that silence is what made #491 look like
    // it worked.
    mem::bytes_t mount_route_tlv(*tables_);  // outlives the route view below
    // The parse never holds an empty key (`try_make_target_key` answers null for one), so an
    // engaged key is a non-empty PATH.
    if (const auto hook = wire_target_.get(); s.target_key && hook.fn != nullptr) {
        const wire_target_split_t split = hook.fn(hook.ctx, *s.target_key);
        // A bus-peer first hop binds only for the producer's owner, the empty `gate` (#3512);
        // for any other writer it is refused as an unroutable target is.
        if (split.unroutable | (split.peer_hop & !gate.empty()))
            return std::unexpected(status_t::INVALID_PATH);
        if (!split.link.empty()) {
            // The residual as ONE owned PATH TLV — the single copy of the route every later
            // delivery clones by refcount (ADR-0041 §2), the shape the accumulated `src`
            // arrives in. An empty residual never reaches here: the descent reports a mount
            // named exactly as `unroutable`.
            if (!wire::emit_tlv(mount_route_tlv, type_t::PATH, opt_t{}, split.residual))
                return std::unexpected(status_t::BACKPRESSURE);
            std::optional<view::view_t> route =
                view::over_bytes(mem::as_span(mount_route_tlv), *value_backend_);
            if (!route) return std::unexpected(status_t::BACKPRESSURE);
            // The mount's pair and its interned token move with the key they name (#1437,
            // #1941): the arrival's would index the edge under the wrong link. The reverse
            // bound route is the ARRIVAL link's (RFC-0024 §7.1), the way back to the writer,
            // which is not where this edge delivers, so it is dropped: the mount route is
            // canonical-only.
            at = record_route_t{.route = *std::move(route),
                                .session = split.link,
                                .pair = split.pair,
                                .token = split.token};
        }
    }
    // A routed edge delivers over its route alone (RFC-0004 §D): a PATH child that named no
    // mount is the consumer at ITS origin, never a local re-dispatch target, and one that named
    // a mount is the route now. The record keeps the PATH, so `:subscribers[]` reads it back.
    const bool routed = !at.route.empty();
    // A bus peer's split names its session by the peer segment, a view into the key (#3512),
    // which the admission files the edge under: the key is held to the end of this call. The
    // copy shares the key's refcounted block, so the hold costs a count, never a byte copy.
    [[maybe_unused]] const target_key_t key_hold = s.target_key;
    if (routed) s.target_key.reset();
    // The cold half: every routed edge, and a local one a subject made, whose deliveries run
    // under that subject's fan-in gate (#81). Its pair is the edge's session (#1941); a local
    // edge stores it with NO route (#2135), which adds no remote leg. An owner's local edge
    // has none, and so no session. It and the caller name draw from the table source (#1885),
    // and a refusal there is BACKPRESSURE before anything was admitted.
    if (routed || !gate.empty()) {
        subscriber_remote_t* const r = s.make_remote(*tables_, gate);
        if (r == nullptr) return std::unexpected(status_t::BACKPRESSURE);
        r->link = at.pair;
        r->return_route = std::move(at.route);
        // The completed reverse bound route (RFC-0024 §7.1 amendment 1): empty for every
        // canonical-only subscribe, and stored WITHOUT validation beyond what the resolver
        // already did: element 0 is this node's own mint, re-validated on every delivery.
        r->reverse_route = std::move(at.reverse);
        // The shape of the per-peer ring a routed edge's deliveries wait in (ADR-0087 §2): the
        // local vertex's own declaration, read once here so the delivery leg reads nothing new.
        // A vertex that never declared a depth reads 1, a SAMPLE.
        r->lane_depth = static_cast<std::uint16_t>(std::min<std::uint32_t>(
            v->retention_depth(), std::numeric_limits<std::uint16_t>::max()));
        r->lane_reliable = v->ring_reliable();
    }
    // The single admission step (ADR-0049): READ gate → append (or replace at `slot`) → latch.
    // It answers the entry's identity, the generation it minted (#3429), or a duplicate's when
    // the append was one (§9.7).
    const auto r =
        admit_subscriber(v, gen, std::move(s), gate, slot, at.token, expect, at.session, link);
    if (!r) return std::unexpected(r.error());
    entry = r->entry();
    return {};
}

result_t<view::view_t> graph_t::read_children(vertex_t* v) const {
    // The synthesized listing wins (ADR-0044): a transport/connection vertex serves
    // its live bus peers here — a snapshot of traffic, never stored graph structure.
    // Load once — a concurrent retire may swap the seam out between check and call.
    if (const value_handlers_t& h = v->handlers(); h.on_children) return h.on_children();
    // Generic member enumeration (reference 05 §SPEC read-members): the DIRECT
    // children of v in the vertex map — keys of the form <v.key><one packed record>.
    // Each member is a minimal POINT{NAME} descriptor; order is unspecified.
    // Staged on the table source (#1885); a refusal anywhere is BACKPRESSURE.
    mem::bytes_t members(*tables_);
    bool staged = true;
    {
        const auto lock = lock_map_walk();  // none while a writer waits (#2900)
        if (!lock) return std::unexpected(status_t::BACKPRESSURE);
        // A direct child contributes ONE `POINT{NAME <segment>}` member (ADR-0057 — one
        // child-list walk, no whole-map prefix scan). Placeholders (unregistered
        // intermediate levels) are not members, matching the flat map where they did
        // not exist — and neither is an enumeration-hidden child
        // (@ref vertex_t::enumerable_member): the RFC-0014 §3 creator endpoint is registered
        // and addressable but is not one of its module's connections. One predicate, shared
        // with the folded door below, so the two listings cannot disagree about membership
        // (`folded_children_test` gates them byte-for-byte).
        //
        // The child's key RECORD used to be the POINT body verbatim, because a vertex-map
        // key record and a `NAME` TLV were the same four-byte-headed bytes. RFC-0018 packs
        // the key record to `[u8 len][bytes]` and `:children[]` is a POINT composite, NOT a
        // PATH — the RFC removes `NAME` from `PATH` bodies only and leaves the type and its
        // decoder standing everywhere else — so the member is RE-FRAMED here rather than
        // borrowed: same wire shape as before this RFC, one header write per child.
        // At every child, member or not, a waiting writer goes first (#2846): the listing
        // yields as BACKPRESSURE, the answer a refused draw gives.
        v->for_each_child([this, &members, &staged](const vertex_t& c) {
            staged &= !map_writer_waiting();
            if (!staged || !c.enumerable_member()) return;
            const std::span<const std::byte> seg = child_segment(c);
            const std::size_t body = kNameHeaderBytes + seg.size();
            staged = wire::emit_header(members, type_t::POINT,
                                       opt_t{.pl = true, .ll = body > 0xFFFFu}, body) &&
                     wire::emit_name(members, seg);
        });
    }
    mem::bytes_t out(*tables_);
    if (!staged || !wire::emit_tlv(out, type_t::POINT, opt_t{.pl = true}, mem::as_span(members)))
        return std::unexpected(status_t::BACKPRESSURE);
    // `out` is non-empty by construction; `nullopt` is exactly an alloc failure
    // → BACKPRESSURE (the audited alloc/copy/over locus).
    const auto res = view::over_bytes(mem::as_span(out), *value_backend_);
    if (!res) return std::unexpected(status_t::BACKPRESSURE);
    return *res;
}

result_t<value_ref_t> graph_t::read_children_materialized(vertex_handle_t vh) const {
    vertex_t* const v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    const result_t<view::view_t> mv = read_children(v);
    if (!mv) return std::unexpected(mv.error());
    return composed_or_backpressure(view::rope_t{*mv});
}

namespace {

/**
 * @brief The POINT header width `wire::emit_header` produces for a @p body-byte body — TYPE +
 *        OPT + the u16 length, widening to u32 at the same 0xFFFF boundary `emit_tlv`
 *        auto-widens at.
 */
[[nodiscard]] constexpr std::size_t folded_hdr_len(std::size_t body) noexcept {
    return body > 0xFFFFu ? 6u : 4u;
}

/**
 * @brief What one folded node contributes ON ITS OWN, before its sub-branches: its POINT body
 *        bytes and its link count.
 *
 * The node's `NAME` header and segment text when it is @p named (null at a composed-read root
 * or a `:children` listing's outer POINT, whose identity is the addressed vertex — RFC-0016
 * §A), plus @p lkv's TLV verbatim when it carries one. The links are the one owned header
 * segment (which carries the name text too) and the stored TLV's links, which is exactly what
 * @ref append_folded_node appends — so a caller that reserves from this sum never reallocates.
 */
struct folded_own_t {
    std::size_t len = 0;   /**< @brief The node's own POINT body bytes. */
    std::size_t links = 1; /**< @brief Its own links; the owned header segment is always one. */
};

/** @brief The @ref folded_own_t of a node named by @p named carrying @p lkv (either may be null).
 */
[[nodiscard]] folded_own_t folded_own(const vertex_t* named, const value_t* lkv) noexcept {
    folded_own_t o;
    if (named != nullptr) {
        o.len += kNameHeaderBytes + child_segment(*named).size();
    }
    if (lkv != nullptr) {
        o.len += lkv->total_length();
        o.links += lkv->link_count();
    }
    return o;
}

/**
 * @brief Append one folded node's own links to @p out: its POINT header for a @p body_len body
 *        — IMMEDIATELY FOLLOWED, when it is @p named, by the `NAME` TLV of its segment text
 *        (header and text), in ONE exactly-sized OWNED segment — then @p lkv's links
 *        refcount-cloned. False ⇒ a seam refused (the caller answers `BACKPRESSURE` by value;
 *        nothing here throws).
 *
 * The ONE member emitter of the three folds — `:children` (@ref
 * graph_t::read_children_folded), the composed read (@ref graph_t::read_subtree_folded) and the
 * FOLD sweep (`propagate_folded_impl`) — so the `emit_tlv` auto-widen boundary of the header
 * framing cannot drift between them (#831): byte-identical to `wire::emit_header(out,
 * type_t::POINT, {.pl = true, .ll}, body_len)` plus `wire::emit_name` into a
 * `std::vector<std::byte>`, emitted by cursor with no throwing vector transient on the reply
 * path (the op_resolve_walk assemble pattern). The node's sub-branches are the caller's; it
 * passes their link count as @p then, so the one reservation here covers its join too.
 *
 * The name text is COPIED into the header segment, not borrowed (#2665). A borrow wraps the
 * text in a second segment whose control block the one-argument `view::borrow_const` draws
 * from the process value pool, not from @p backend, so on a graph over an injected source it
 * drew from the wrong source. The text is one packed key segment (at most 255 bytes), so the
 * copy costs less than the second draw it removes: a named node is ONE draw and ONE link, not
 * two of each, which also keeps a wide `:children` listing further off the transports' iovec
 * spill.
 *
 * @p backend is the graph's ADR-0060 `value_backend_` at every call site (#831). These are
 * PAYLOAD framing bytes — the length field wraps the stored TLV and the name records below it —
 * so they are that seam's byte class, NOT the ADR-0074 `egress` seam, which is documented and
 * sized against ROUTE bytes. Every count is PEER-influenced (a peer picks the composed root, and
 * thus how many subtree nodes fold; or whose ":children" to list, and thus how many members
 * frame), so an ADR-0067-class node with every backend at one slab would otherwise still leak
 * this framing to `malloc`. The segments escape inside the returned reply rope and are freed on
 * whichever thread drops the last reference — exactly the cross-thread self-routed reclaim
 * ADR-0060 §2 already requires of this backend. The default is `&mem::heap_backend()`, so a
 * shipped shape allocates byte-identically.
 */
[[nodiscard]] bool append_folded_node(view::rope_t& out, mem::mem_backend_t& backend,
                                      std::size_t body_len, const vertex_t* named,
                                      const value_t* lkv, std::size_t then = 0) {
    const bool ll = body_len > 0xFFFFu;  // mirror emit_tlv's auto-widen exactly
    const std::size_t len_bytes = ll ? 4u : 2u;
    const std::span<const std::byte> seg =
        named != nullptr ? child_segment(*named) : std::span<const std::byte>{};
    const std::size_t width =
        folded_hdr_len(body_len) + (named != nullptr ? kNameHeaderBytes : 0u) + seg.size();
    view::segment_ptr_t hseg = view::segment_alloc(backend, width);
    if (!hseg) return false;  // the seam refused — a null segment_ptr_t IS the refusal
    std::byte* p = hseg->bytes.data();
    *p++ = static_cast<std::byte>(std::to_underlying(type_t::POINT));
    *p++ = static_cast<std::byte>(opt_t{.pl = true, .ll = ll}.encode());
    detail::store_le(std::span<std::byte>(p, len_bytes), static_cast<std::uint32_t>(body_len),
                     len_bytes);
    p += len_bytes;
    if (named != nullptr) {
        *p++ = static_cast<std::byte>(std::to_underlying(type_t::NAME));
        *p++ = std::byte{0};
        detail::store_le(std::span<std::byte>(p, 2), static_cast<std::uint32_t>(seg.size()), 2);
        std::copy(seg.begin(), seg.end(), p + 2);  // the name text rides the same segment
    }
    // Reserve every link this node adds, plus the @p then links its caller joins after it,
    // before the first append: `out` spills into the graph's table source (#2288), which may
    // refuse, and `append` and `concat` have no failure channel.
    if (!out.try_reserve(folded_own(named, lkv).links + then)) return false;
    out.append(view::view_t::over(std::move(hseg)));  // owned POINT header (+ NAME TLV)
    if (lkv != nullptr) {  // the stored TLV verbatim — links cloned, refcount bump
        for (const view::view_t& l : lkv->links()) out.append(l);
    }
    return true;
}

}  // namespace

result_t<value_ref_t> graph_t::read_children_folded(vertex_handle_t vh, mem::block_source_t* walk,
                                                    const reg_read_t& reg) const {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    // Synthesized listing (ADR-0044): a live bus-peer snapshot, already one contiguous
    // view — a fold has nothing to gather, so it crosses as a single-link value,
    // byte-identical to the read_children path.
    // The seam runs only while the registration the read resolved still holds.
    if (const value_handlers_t& h = v->handlers(); h.on_children && reg.holds(v)) {
        const result_t<view::view_t> sv = h.on_children();
        if (!sv) return std::unexpected(sv.error());
        return composed_or_backpressure(view::rope_t{*sv});
    }
    // The folded projection of read_children: instead of concatenating every member into
    // one buffer and copying the whole listing (twice — into `out`, then into a segment),
    // gather each POINT{NAME} member as ONE scatter-gather link: the emitted POINT header
    // followed by the child's `NAME` TLV, its segment text copied in (#2665: one draw from
    // the graph's backend, where borrowing the text cost a second, from the process pool).
    // flatten() is byte-identical to
    // read_children: same headers (opt.ll auto-widened at the same 0xFFFF boundary)
    // followed by the same name bytes, in the same child order.
    //
    // Every header here — one per registered child, plus the outer one — is framed by
    // append_folded_node from the ADR-0060 value_backend_, NOT from view::over_bytes' global
    // heap (#831). The count is PEER-influenced (a peer picks which vertex's ":children" to
    // READ, and thus how many members frame), and this is the site the wire ":children" field
    // READ routes to — see append_folded_node for the full seam argument, which the
    // composed-root fold below shares verbatim.
    mem::mem_backend_t& hdr_backend = *value_backend_;
    // Both chains are peer-sized (one link per member), so a peer's request draws them from the
    // receiving link's own source (#2872), and a refusal there is the BACKPRESSURE below.
    mem::block_source_t& tables = walk_tables(walk);
    view::rope_t members{tables};
    std::size_t members_len = 0;
    bool oom = false;
    {
        const auto lock = lock_map_walk();  // none while a writer waits (#2900)
        if (!lock) return std::unexpected(status_t::BACKPRESSURE);
        v->for_each_child([this, &members, &members_len, &oom, &hdr_backend](const vertex_t& c) {
            // At every child, member or not, a waiting writer goes first (#2846): the listing
            // yields as BACKPRESSURE, the answer a refused draw gives, so it rides the same latch.
            oom |= map_writer_waiting();
            // THE membership predicate, shared verbatim with `read_children` — placeholders
            // and enumeration-hidden children (the RFC-0014 §3 creator endpoint) are not
            // members on either door.
            if (oom || !c.enumerable_member()) return;
            const std::size_t body = folded_own(&c, nullptr).len;
            oom = !append_folded_node(members, hdr_backend, body, &c, nullptr);
            members_len += folded_hdr_len(body) + body;
        });
    }
    view::rope_t out{tables};
    if (oom || !append_folded_node(out, hdr_backend, members_len, nullptr, nullptr))
        return std::unexpected(status_t::BACKPRESSURE);
    // The member count is already in hand, so take the join as ONE sized growth instead of
    // the geometric push_back ladder (a wide listing is 1 link per child). `concat` does not
    // reserve for us — that guard belongs to the caller that knows the count, not to every
    // 1-link delivery clone (#1022). The reservation is a refusal, not a hint: the chain
    // draws from the graph's table source, which may answer no (#2288), and `concat` has no
    // failure channel.
    if (!out.try_reserve(members.link_count())) return std::unexpected(status_t::BACKPRESSURE);
    out.concat(members);  // empty members (no children) => header-only rope, len 0
    return composed_or_backpressure(std::move(out));
}

result_t<value_ref_t> graph_t::read_subtree_folded(vertex_handle_t vh, std::string_view caller,
                                                   mem::block_source_t* walk) const {
    // A handle from an earlier registration is refused before the gate judges the new
    // tenant (#3428); the walk below re-tests the handle's registration under its lock, for a
    // retire that overtakes the call.
    vertex_t* root = vh.get();
    if (root == nullptr) return std::unexpected(status_t::NOT_FOUND);
    reg_read_t reg{};
    if (!acl_allows(root, caller, acl_right_t::READ, reg))
        return std::unexpected(status_t::PERMISSION_DENIED);
    reg = {.gen = vh.gen(), .checked = true};

    /**
     * @brief One included composed-read node, collected in PRE-ORDER (so the array order IS the
     *        wire order: a node's POINT header precedes its NAME/value/children bytes).
     */
    struct snap_node_t {
        const vertex_t* named = nullptr; /**< @brief The pinned vertex whose NAME leads the node
                                              (name bytes immutable); null at the root. */
        value_ref_t lkv;                 /**< @brief Its landed LKV — loaded ONCE, atomically. */
        std::size_t parent = 0;          /**< @brief Parent's index in the array (unused at the
                                              root, index 0). */
        std::size_t body_len = 0;        /**< @brief POINT body length, completed bottom-up. */
    };
    // The POINT header width and the member emission itself both come from the file-local
    // folded_hdr_len / folded_own / append_folded_node, shared with read_children_folded and
    // the FOLD sweep — one home, so the emit_tlv auto-widen boundary cannot drift between the
    // three folds (#831).
    mem::mem_backend_t& hdr_backend = *value_backend_;

    // Pass 1 — collect, under ONE shared map lock: an ITERATIVE pre-order stack machine
    // (house style, parse_branch_node). The stack is `ctl_`-backed, so its bound is the
    // allocator and it needs no synthetic cap. This comment used to attribute that to graph
    // depth being "kMaxSegments-bounded structurally"; it is not — kMaxSegments is enforced
    // only in path_t::parse, and a hook-created vertex never passes through it. Per node:
    // the ACL gate (a denied
    // vertex PRUNES its whole subtree, siblings unaffected), the placeholder skip
    // (unregistered levels are not members, exactly as read_children), one read_stored()
    // load, and the node's OWN body contribution (its NAME record below the root; its
    // stored TLV's total length verbatim). Descendant HANDLER on_read seams are NOT
    // invoked — the composed read serves landed LKVs only.
    // The node table is a core array (#873 phase 1, #1778), which relocates `snap_node_t`'s
    // reference by move. The node COUNT is peer-chosen, like the collect stack below it, so
    // the table, the stack and the reply chain all draw from the receiving link's own source
    // when a peer's request drives the read (#2872); a local read draws the graph's.
    mem::block_source_t& tables = walk_tables(walk);
    mem::block_array_t<snap_node_t> nodes(tables);
    // The reply's exact final link count, summed as each node is collected, so the reply rope
    // reserves its heap chain ONCE (nothrow) and every append below is guaranteed
    // non-reallocating. A composed-root reply is thousands of links on a fragmented heap — the
    // un-reserved spill is exactly what aborted the node.
    std::size_t total_links = 0;
    {
        /** @brief One unvisited subtree root: the vertex and its parent's array index. */
        struct work_t {
            vertex_t* v = nullptr;  /**< @brief The subtree root to collect. */
            std::size_t parent = 0; /**< @brief Its parent's index in `nodes`. */
        };
        // No hold while a writer waits (#2900): a walk that joined the read phase the writer is
        // waiting out would keep it open for the next one.
        const auto lock = lock_map_walk();
        // MIGRATED to the ADR-0065 failable seam (#981): `work_t` is a pointer plus an index
        // — trivially copyable and trivially destructible — so the collect stack takes
        // `block_array_t` over the injected `ctl_` rather than a `std::vector` +
        // `detail::try_push_back`. On the `-fno-exceptions` profile that helper can only
        // PROBE the global heap and then run the throwing `reserve`, and a context switch in
        // between lets another task take the just-freed block: the `reserve` then aborts()
        // the node (#850). One refusable `try_alloc` per growth has no such window, and it
        // draws from the node's own resource instead of the global heap. The node COUNT is
        // peer-chosen (it picks which composed root to READ), so this is exactly the growth
        // a peer can drive to exhaustion.
        mem::block_array_t<work_t> stack(tables);
        // `nodes` draws from the same store. A lambda cannot return the error, so a refused
        // push (a node or a child) latches `refused` and the loop propagates it after each
        // visit. A waiting writer (#2846) latches it too, and answers the same BACKPRESSURE.
        // Under the walk hold no retire runs, so the root's registration is re-tested once
        // here, before its value is read (RFC-0009 §B.6.1); each child is read under the hold.
        // One refusal, indexed, for the two tests that draw nothing: no hold is BACKPRESSURE,
        // and a root that is no longer the handle's registration (#3428) is NOT_FOUND. The
        // re-test reads atomics only, so it is harmless where the hold was refused.
        if (const std::size_t refusal = std::size_t{!lock} | (std::size_t{!reg.holds(root)} << 1U);
            refusal != 0) {
            constexpr status_t kRefused[] = {status_t::NOT_FOUND, status_t::BACKPRESSURE,
                                             status_t::NOT_FOUND, status_t::BACKPRESSURE};
            return std::unexpected(kRefused[refusal]);
        }
        bool refused = false;
        if (!stack.push_back(work_t{.v = root, .parent = 0}))
            return std::unexpected(status_t::BACKPRESSURE);
        while (!stack.empty()) {
            const work_t w = stack.back();
            stack.pop_back();
            const std::size_t idx = nodes.size();
            snap_node_t n;
            // The root is tagged once, as the first node collected: its identity is the
            // addressed vertex, so its node carries no NAME (RFC-0016 §A).
            n.named = idx == 0 ? nullptr : w.v;
            n.lkv = w.v->read_stored();  // ONE atomic load per node
            n.parent = w.parent;
            const folded_own_t own = folded_own(n.named, n.lkv.get());
            n.body_len = own.len;
            total_links += own.links;
            // One refusable growth, no probe window (#850, #981 closed here by #1778). A refusal
            // rides the latch: no child is pushed after it, and the node's check below answers.
            refused |= !nodes.push_back(std::move(n));
            // Push the children, then reverse the just-pushed run: the LIFO pop then
            // visits siblings in for_each_child's sorted order, keeping the array's
            // pre-order equal to the emitted wire order.
            const auto first = static_cast<std::ptrdiff_t>(stack.size());
            w.v->for_each_child([this, caller, idx, &stack, &refused](vertex_t& c) {
                // A refused push, or a writer now waiting (#2846): stop growing, so a wide
                // node keeps a writer waiting one child, not its whole width.
                if ((refused |= map_writer_waiting())) return;
                // THE membership predicate, the same one both `:children[]` doors take
                // (@ref vertex_t::enumerable_member): placeholders are not members, and
                // neither is an enumeration-hidden child. The composed read is an
                // ENUMERATION-SHAPED surface — it answers "what is under here?" — so hiding
                // that held on one such surface and not the other was a disagreement about
                // membership, not a difference in kind (RFC-0016 Amendment 1 / RFC-0014 §3).
                // Direct addressing is untouched: the hidden vertex still resolves, which is
                // exactly what makes the §6 `conn:schema` probe the discovery route.
                if (!c.enumerable_member()) return;
                // No re-test: no retire runs under the walk hold.
                reg_read_t gate{};
                if (!acl_allows(&c, caller, acl_right_t::READ, gate)) return;  // PRUNE the subtree
                refused |= !stack.push_back(work_t{.v = &c, .parent = idx});
            });
            // Yield to a waiting writer after each node too (#2846): a childless node never
            // runs the lambda above. Nothing is kept: the caller retries the whole read.
            refused |= map_writer_waiting();
            if (refused) return std::unexpected(status_t::BACKPRESSURE);
            std::reverse(stack.data() + first, stack.data() + stack.size());
        }
    }

    // Pass 2 — body lengths bottom-up: reverse pre-order visits every child before its
    // parent, so each node's completed wire size (header + body) folds into the parent.
    for (std::size_t i = nodes.size(); i-- > 1;)
        nodes[nodes[i].parent].body_len += folded_hdr_len(nodes[i].body_len) + nodes[i].body_len;

    // ONE refusable growth for the whole frame: the chain draws one block from the walk's
    // source (#2288, #2872), and a refusal is BACKPRESSURE here, before any link is taken.
    view::rope_t out{tables};
    if (!out.try_reserve(total_links)) return std::unexpected(status_t::BACKPRESSURE);

    // Pass 3 — emit, in array (= pre-order = wire) order, through the one member emitter the
    // three folds share (append_folded_node, which carries the seam and lifetime arguments).
    // Per node: an OWNED header link (the POINT header, plus the NAME TLV below the root —
    // the root's identity is the addressed vertex, RFC-0016 §A; its own stored TLV leads the
    // root body), then the stored TLV's links refcount-CLONED (no byte copy). Zero flatten
    // anywhere; a view allocation failure is the audited BACKPRESSURE pattern.
    for (const snap_node_t& n : nodes) {
        if (!append_folded_node(out, hdr_backend, n.body_len, n.named, n.lkv.get()))
            return std::unexpected(status_t::BACKPRESSURE);
    }
    return composed_or_backpressure(std::move(out));
}

namespace {

/**
 * @brief The leading TLV's type and options byte of @p r, or `nullopt` when @p r is shorter
 *        than a header or holds a link this host cannot read.
 *
 * The FOLD emission has to know whether a stored value is a plain trailer-less `VALUE` before
 * it may frame that value as an RFC-0005 §B node, and it must know it WITHOUT decoding: the
 * body is the embedder's schema and the graph never parses it (RFC-0025 claim 5). Two bytes
 * answer the question, so two bytes are what this reads. A device-resident link (`all_host()`
 * false) is not dereferenceable here at all, which is a refusal rather than a guess.
 */
[[nodiscard]] std::optional<std::pair<type_t, opt_t>> peek_tlv_head(const value_t& r) noexcept {
    if (r.total_length() < 2 || !r.all_host()) return std::nullopt;
    std::array<std::byte, 2> head{};
    std::size_t got = 0;
    r.walk([&head, &got](std::span<const std::byte> s) {
        for (const std::byte b : s) {
            if (got < head.size()) head[got++] = b;
        }
    });
    if (got < head.size()) return std::nullopt;
    return std::pair{static_cast<type_t>(std::to_integer<std::uint8_t>(head[0])),
                     opt_t::decode(std::to_integer<std::uint8_t>(head[1]))};
}

/**
 * @brief One node of the folded branch-write frame: the vertex it names, the stored `VALUE`
 *        it contributes (null on a skeleton node), and the sub-frame built for it bottom-up.
 *
 * A SKELETON node is an interior vertex the sweep did not select but a selected descendant
 * sits under. RFC-0005 §B admits it verbatim — "a node without a `VALUE` stores nothing (its
 * vertex's stored value, if any, is untouched)" — so the tree stays connected without the fold
 * inventing a value or resurrecting a stale one.
 */
struct fold_node_t {
    /** @brief A node whose two ropes spill into @p src, the graph's table source. */
    explicit fold_node_t(mem::block_source_t& src) noexcept : kids(src), frame(src) {}

    vertex_t* vx = nullptr;   /**< @brief The named vertex; its segment text is
                                          pinned and immutable, so it is borrowable. */
    value_ref_t lkv;          /**< @brief Its contributed VALUE, or null (skeleton). */
    bool selected = false;    /**< @brief True iff the sweep selected this vertex. */
    std::size_t body_len = 0; /**< @brief This node's POINT body length. */
    std::size_t kids_len = 0; /**< @brief Bytes its sub-branches contribute. */
    view::rope_t kids;        /**< @brief Those sub-branches' frames, in key order. */
    view::rope_t frame;       /**< @brief This node's WHOLE POINT TLV — the §B notify
                                    slice for an interior node. */
};

}  // namespace

bool graph_t::select_sweep(vertex_t* v, mem::bytes_t& lo, key_list_t& out) {
    if (!try_build_key(v, lo)) return false;  // refused: marks retained — the next sweep retries
    const std::span<const std::byte> los = mem::as_span(lo);
    // The same two sets, the same prefix range and the same strict-descendant test
    // propagate_impl walks (RFC-0008 §B). The ONE difference is that neither loop erases: a
    // fold that turns out to be unencodable must leave the sweep exactly as it found it, and
    // the marks it does deliver are retired afterwards by clear_pending — the #1185 compare,
    // which is strictly safer than an unconditional erase here would be.
    const std::lock_guard lock(sweep_mutex_);
    for (const key_set_t* set : {&pending_, &unconditional_}) {
        const auto [first, last] = subtree_run(*set, los);
        for (key_set_t::pos_t i = first; i != last; i = set->next(i)) {
            const std::span<const std::byte> k = mem::as_span(set->at(i).key);
            if (k.size() != los.size() && !out.push(k)) return false;
        }
    }
    return true;
}

result_t<void> graph_t::propagate_folded_impl(vertex_t* v) {
    // Every table below is per-call scratch: a stack frame first, spilling to the table
    // source (#1778), so a small fold takes nothing from its class locks.
    std::array<std::byte, 2048> scratch;
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t lo_key(frame);
    key_list_t keys(frame);
    if (!select_sweep(v, lo_key, keys)) return std::unexpected(status_t::BACKPRESSURE);
    const std::span<const std::byte> lo = mem::as_span(lo_key);

    // The node table, keyed by canonical vertex key. A child key is its parent key plus one
    // packed NAME record, so the parent is a strict PREFIX and therefore sorts FIRST: ascending
    // map order is pre-order and reverse order visits every child before its parent. That is
    // the whole reason this is an ordered map and not a hash — the two passes below need
    // exactly those two orders and nothing else. A sorted table from the table source
    // (#1778): entries MOVE on insert, so a node is addressed by index or re-found, never
    // held across an insert. Its keys are VIEWS, never copies: every key is `lo`, a selected
    // key, or a parent of one, and a parent is a prefix of its child's bytes, so all of them
    // point into `lo_key` and `keys`, which outlive the table.
    mem::sorted_map_t<std::span<const std::byte>, fold_node_t, mem::bytes_less_t> tree(frame);
    // Admit one node, resolving the vertex and validating what it may contribute. `selected`
    // false admits a skeleton: the vertex is named so the tree stays connected, and no value
    // rides it. Returns the error a §B decomposer would raise on the frame this would build.
    //
    // The root is `lo`, a strict prefix of every other key, so it is index 0 for the life of the
    // table. It is tagged once, here, as `v` itself; every other node resolves by key.
    const auto [root, root_fresh] = tree.try_emplace(lo, *tables_);
    if (root == nullptr) return std::unexpected(status_t::BACKPRESSURE);
    root->vx = v;
    const auto admit = [this, &tree](std::span<const std::byte> key,
                                     bool selected) -> result_t<fold_node_t*> {
        const auto [found, fresh] = tree.try_emplace(key, *tables_);
        if (found == nullptr) return std::unexpected(status_t::BACKPRESSURE);
        fold_node_t& n = *found;
        if (fresh) n.vx = find_ptr(key);
        if (n.vx == nullptr) return &n;  // vanished mid-sweep — propagate_impl skips it too
        if (!selected || n.selected) return &n;
        n.selected = true;
        // A STREAM's flush is its bounded since-last-flush LIST (RFC-0008 §E), and an
        // RFC-0005 §B node admits AT MOST ONE `VALUE`. A list therefore has no §B-legal seat
        // on a folded node, and the BATCH record that would seat it (RFC-0025 §4.1.2 clause 6)
        // is not a `VALUE` either, so §B strictness would reject it as "any other child type".
        // The fold refuses rather than conflating the list down to a snapshot — silently
        // dropping buffered entries would break the stream no-conflate contract §4.1.2
        // clause 2 exists to protect. Selecting PER_VERTEX is the working answer.
        //
        // This refusal is PERMANENT, and it is not what stands between a fold and a batch
        // (RFC-0025 §4.1.3, Amendment 4, clause 2). What it refuses is a PER-SAMPLE ring: N
        // separately stored entries, no single foldable value. Batching FOR a fold means
        // composing onto the vertex the sweep visits — the app ropes its samples into ONE
        // value (`wire::compose_batch`, batch.hpp) and swaps that in, after which the sweep
        // below sees an ordinary single `VALUE` and carries it with no change here at all.
        // A vertex that must keep a HISTORY of batches stays a STREAM, one ring entry per
        // batch, and delivers per-vertex; that is the app's role choice, not a workaround.
        if (n.vx->role() == role_t::STREAM) return std::unexpected(status_t::TYPE_MISMATCH);
        n.lkv = n.vx->read_stored();
        if (!n.lkv) return &n;  // never assigned: deliver_current sends nothing, so does this
        const std::optional<std::pair<type_t, opt_t>> head = peek_tlv_head(*n.lkv);
        if (!head) return std::unexpected(status_t::TYPE_MISMATCH);
        // §B strictness, enforced at the EMITTER so a folded frame is one no terminus can
        // refuse: the node's own value must be a `VALUE`, and it must be trailer-less. The
        // trailer half is REJECTION, never a silent strip — a stored slice is a subview and a
        // trailer cannot be sliced off without a copy (ADR-0041 §4). That this rule does not
        // simply outlaw folding a timed stream is RFC-0025 Amendment 1's doing: sample time
        // moved out of the trailer into payload `TIME` (`0x0C`) children INSIDE the value,
        // where §B never looks.
        const auto& [t, o] = *head;
        if (t != type_t::VALUE || !trailer_less(o)) return std::unexpected(status_t::TYPE_MISMATCH);
        return &n;
    };

    if (const result_t<fold_node_t*> r = admit(lo, true); !r) return std::unexpected(r.error());
    for (std::size_t ki = 0; ki < keys.size(); ++ki) {
        // The selected key itself, then every level between it and the root as a skeleton:
        // each must exist as a node or the tree is not a tree. Walking parents off the key
        // itself costs O(depth) per selected vertex; walking the whole subtree structurally
        // (the composed read's shape) would cost the SUBTREE, which is the wrong order for a
        // sweep whose selection is usually sparse. A selected key is a STRICT descendant, so
        // the walk always admits it.
        bool selected = true;
        for (key_view_t p{keys[ki]}; p.bytes().size() > lo.size(); p = p.parent()) {
            if (const result_t<fold_node_t*> r = admit(p.bytes(), selected); !r)
                return std::unexpected(r.error());
            selected = false;
        }
    }

    // Frame it, deepest first. Every node — the root INCLUDED — emits `POINT{ NAME, [VALUE],
    // POINT… }`: a branch-write root carries its leading NAME echoing the target's leaf
    // segment (RFC-0005 §B), which is the one root asymmetry RFC-0016 §A names against a
    // composed-READ root, and the asymmetry Amendment 3 clause 5 resolves in §B's favour — so
    // every node here is `named`, where the composed read's root is not. The member emission
    // is `append_folded_node`'s, shared verbatim with both folded reads, so the emit_tlv
    // auto-widen boundary cannot drift between the three (#831); its bytes come from the
    // ADR-0060 value_backend_ for the reason stated there.
    mem::mem_backend_t& hdr_backend = *value_backend_;
    for (std::size_t ti = tree.size(); ti-- > 0;) {
        fold_node_t& n = tree.at(ti).value;
        if (n.vx == nullptr) continue;
        const folded_own_t own = folded_own(n.vx, n.lkv.get());
        n.body_len = own.len + n.kids_len;
        if (!append_folded_node(n.frame, hdr_backend, n.body_len, n.vx, n.lkv.get(),
                                n.kids.link_count()))
            return std::unexpected(status_t::BACKPRESSURE);
        n.frame.concat(n.kids);  // the sub-branches, in key order
        if (ti == 0) break;      // the root folds into nobody
        // admit() inserted every level, so the parent is always there.
        fold_node_t& parent = *tree.find(key_view_t{tree.at(ti).key}.parent().bytes());
        if (!parent.kids.try_reserve(n.frame.link_count()))
            return std::unexpected(status_t::BACKPRESSURE);
        parent.kids.concat(n.frame);
        parent.kids_len += folded_hdr_len(n.body_len) + n.body_len;
    }

    // Deliver, and NOT one delivery per selected vertex — this is where the fold pays. Each
    // covered subscription point is notified ONCE with the smallest subview covering every
    // value at-or-below it (RFC-0005 §B): the VALUE for a leaf landing site, the node's whole
    // POINT subtree for an interior node, and the WHOLE frame at the root and (via §A
    // bubbling) above it. A remote subtree subscriber at or above the root therefore sees ONE
    // `FWD{WRITE}` where RFC-0008 §D's default emits one per selected vertex, and its terminus
    // slices that frame with the code it already has — no receive-path branch was added here,
    // and none is wanted (Amendment 3 clause 5, "terminus side: ZERO change").
    //
    // Descendant fan-outs are NOT bubbled: the root's own bubble already carries the whole
    // frame to every ancestor subscriber, exactly as the eager branch write's notify half does.
    for (std::size_t ti = tree.size(); ti-- > 1;) {  // index 0 is the root, delivered below
        const fold_node_t& n = tree.at(ti).value;
        if (n.vx == nullptr) continue;
        if (n.kids_len == 0) {
            if (n.lkv) fan_out(n.vx, *n.lkv);  // leaf landing site: its VALUE slice
        } else {  // interior node: its whole POINT subtree — a frame no vertex stored
            deliver_unstored(n.vx, n.frame, &graph_t::fan_out, n.vx->own_subs());
        }
    }
    const fold_node_t& root_node = tree.begin()->value;
    deliver_unstored(v, root_node.frame, &graph_t::fan_out, v->own_subs());
    if (v->listeners_above() > 0)
        deliver_unstored(v, root_node.frame, &graph_t::bubble_up, v->listeners_above());

    // Retire the marks this sweep just discharged — the SAME door the eager branch write uses
    // for its landing sites, and for the same reason: it erases only while the value this call
    // delivered is still the vertex's CURRENT LKV (#1185), so an assign that raced the
    // validation above keeps its mark and its delivery instead of losing both to the peek/drain
    // window an unconditional erase here would have opened.
    // `selected` is only ever set on a node whose vertex resolved.
    for (const auto& e : tree) {
        if (e.value.selected) clear_pending(e.value.vx, e.value.lkv.get());
    }
    return {};
}

result_t<value_ref_t> graph_t::read(vertex_handle_t vh, const field_path_t& field,
                                    std::string_view caller, mem::block_source_t* walk) const {
    // One read type (RFC-0028 D11): every arm answers a `value_ref_t`. The empty field IS the
    // value read, so it hands back the published reference itself; every other arm composes a
    // value nothing published and wraps it once, at the bottom.
    if (field.empty()) return read(vh, caller, walk);
    return read_field_composed(vh, field, caller, walk);
}

result_t<std::size_t> graph_t::read_subscribers(vertex_handle_t vh,
                                                mem::block_array_t<view::view_t>& out,
                                                std::string_view caller) const {
    vertex_t* v = vh.get();
    if (v == nullptr) return std::unexpected(status_t::NOT_FOUND);  // a stale handle (#3428)
    reg_read_t reg;
    if (!acl_allows(v, caller, acl_right_t::READ, reg))  // control-surface read, like ":schema"
        return std::unexpected(status_t::PERMISSION_DENIED);
    if (!v->edge_sources(out)) return std::unexpected(status_t::BACKPRESSURE);
    // The listing is the resolved registration's only (RFC-0009 §B.6.1).
    if (!reg.holds(v)) {
        out.clear();
        return std::unexpected(status_t::NOT_FOUND);
    }
    return out.size();
}

result_t<value_ref_t> graph_t::read(const path_t& path) const {
    vertex_t* v = find_ptr(path.key());
    if (!v) return std::unexpected(status_t::NOT_FOUND);
    // A plain value read SHARES the published value; a `:field` read composes one — the field
    // overload makes that split itself (RFC-0028 D11).
    return read(handle_of(v), path.field());
}

result_t<void> graph_t::write(const path_t& path, view::rope_t value) {
    // A miss is NOT_FOUND unless the parent's creation hook creates the target (RFC-0030 §7).
    // A `:field` write never creates (§7.1: there is no vertex whose control surface it could
    // address), so it never reaches the hook or the creation WRITE gate. The hit stays one lookup.
    vertex_t* v = find_ptr(path.key());
    if (v == nullptr) {
        if (!path.field().empty()) return std::unexpected(status_t::NOT_FOUND);
        const result_t<vertex_t*> made =
            find_or_create_ptr(path.key(), {}, [&]() -> const view::rope_t& { return value; });
        if (!made) return std::unexpected(made.error());
        v = *made;
    }
    // handle-based; see the vertex_handle_t overload
    return write(handle_of(v), path.field(), std::move(value));
}

result_t<value_ref_t> graph_t::await(const path_t& path, std::uint64_t now,
                                     std::uint64_t deadline) {
    vertex_t* v = find_ptr(path.key());
    if (!v) return std::unexpected(status_t::NOT_FOUND);
    // Nothing can ever wake a wait on a field (RFC-0010 §C), so answer it as the wire AWAIT
    // does instead of waiting on the whole vertex until the timeout (#2113).
    if (!path.field().empty()) return std::unexpected(status_t::SCHEMA_NOT_FOUND);
    return await(handle_of(v), now, deadline);
}

}  // namespace tr::graph
