// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
//
// The path object (RFC-0030 §5) and the host-API doors that take one.

#include "libtracer/core/path_object.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "libtracer/core/graph.hpp"
#include "libtracer/core/guard.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/path.hpp"

namespace tr::graph {

namespace {

// How many times a read retries a racing write before it reads nothing. Writes come from doors
// and matched replies, so a reader that loses this many times in a row is losing to a storm,
// and the canonical form is the answer anyway.
constexpr int kReadTries = 4;

}  // namespace

bool path_object_t::begin_write(std::uint32_t& s) const noexcept {
    if constexpr (std::atomic<std::uint32_t>::is_always_lock_free) {
        s = b_->seq.load(std::memory_order_relaxed);
        if ((s & 1U) != 0 || !b_->seq.compare_exchange_strong(s, s + 1, std::memory_order_relaxed))
            return false;
    } else {
        // No atomic RMW on this target (rv32imc, Cortex-M0): the take is a load and a store
        // inside the build's one critical section, as `rmw_counter_t`'s guarded bump is.
        // Readers take no section: every store they observe is one aligned word.
        static_assert(::tr::guard<guard_t>, "config_t::guard_t must be a complete tr::guard here");
        const ::tr::guard_scope_t<guard_t> section(b_);
        s = b_->seq.load(std::memory_order_relaxed);
        if ((s & 1U) != 0) return false;
        b_->seq.store(s + 1, std::memory_order_relaxed);
    }
    std::atomic_thread_fence(std::memory_order_release);
    return true;
}

void path_object_t::end_write(std::uint32_t s) const noexcept {
    b_->seq.store(s + 2, std::memory_order_release);
}

std::optional<vertex_slot_t> path_object_t::element0() const noexcept {
    if (b_ == nullptr) return std::nullopt;
    // The reader half of the seqlock: an even, unchanged counter around the loads proves both
    // words came from one write. A reader that keeps losing reads no pair, which sends the
    // door to the canonical bytes.
    for (int t = 0; t < kReadTries; ++t) {
        const std::uint32_t s = b_->seq.load(std::memory_order_acquire);
        if ((s & 1U) != 0) continue;
        const std::uint32_t index = b_->e0_index.load(std::memory_order_relaxed);
        const std::uint32_t gen = b_->e0_gen.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (b_->seq.load(std::memory_order_relaxed) != s) continue;
        if (gen == kGenerationSaturated) return std::nullopt;
        return vertex_slot_t{.index = index, .generation = gen};
    }
    return std::nullopt;
}

void path_object_t::set_element0(std::optional<vertex_slot_t> e) const noexcept {
    // A saturated generation is never honoured (deref_vertex_slot), so it doubles as "none".
    // A write that loses the counter to another is dropped: the next door resolves again. The
    // element already held is not written again, so a request through a door, which misses here
    // every time, costs no write.
    const std::uint32_t index = e ? e->index : 0;
    const std::uint32_t gen = e ? e->generation : kGenerationSaturated;
    if (b_->e0_index.load(std::memory_order_relaxed) == index &&
        b_->e0_gen.load(std::memory_order_relaxed) == gen)
        return;
    std::uint32_t s = 0;
    if (!begin_write(s)) return;
    b_->e0_index.store(index, std::memory_order_relaxed);
    b_->e0_gen.store(gen, std::memory_order_relaxed);
    end_write(s);
}

std::size_t path_object_t::chain(std::span<std::byte> out) const noexcept {
    if (b_ == nullptr) return 0;
    for (int t = 0; t < kReadTries; ++t) {
        const std::uint32_t s = b_->seq.load(std::memory_order_acquire);
        if ((s & 1U) != 0) continue;
        const std::uint32_t len = b_->chain_len.load(std::memory_order_relaxed);
        if (len == 0 || len > out.size()) return 0;
        // Whole words into a local copy, then one copy of the bytes out once the read held.
        std::array<std::uint32_t, kChainWords> words;
        for (std::size_t w = 0; w * 4 < len; ++w)
            words[w] = b_->chain[w].load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (b_->seq.load(std::memory_order_relaxed) != s) continue;
        std::memcpy(out.data(), words.data(), len);
        return len;
    }
    return 0;
}

bool path_object_t::learn(std::span<const std::byte> chain) const noexcept {
    // A chain naming a reply endpoint is no route: requests made on it would end in a token.
    if (b_ == nullptr || chain.empty() || wire::holds_reply_token(chain)) return false;
    if (chain.size() > kPathChainCapacity) {
        // The reply taught a chain this build cannot hold, so the one held is no longer the
        // route: drop it and stay canonical (§5.4).
        clear_chain();
        return false;
    }
    // The chain as whole words, its tail zero-padded. One the object already holds is not
    // written again: a steady route costs a compare per reply and no write (a torn read only
    // costs a rewrite).
    std::array<std::uint32_t, kPathChainCapacity / 4> words{};
    std::memcpy(words.data(), chain.data(), chain.size());
    const std::size_t n = (chain.size() + 3) / 4;
    bool same = b_->chain_len.load(std::memory_order_relaxed) == chain.size();
    for (std::size_t w = 0; same && w < n; ++w)
        same = b_->chain[w].load(std::memory_order_relaxed) == words[w];
    if (same) return true;
    std::uint32_t s = 0;
    if (!begin_write(s)) return false;
    for (std::size_t w = 0; w < n; ++w) b_->chain[w].store(words[w], std::memory_order_relaxed);
    b_->chain_len.store(static_cast<std::uint32_t>(chain.size()), std::memory_order_relaxed);
    end_write(s);
    return true;
}

void path_object_t::clear_chain() const noexcept {
    // Length 0 is "no chain", and a single store needs no counter: a reader that loaded the old
    // length before it either finishes its copy and is confirmed by the counter, or reads 0.
    // A clear that races a learn in progress can be overwritten by that learn's length store,
    // which brings the learned chain back. That is harmless: the cache is soft, and a refused
    // chain is cleared again by the next NOT_FOUND (§5.2).
    if (b_ != nullptr) b_->chain_len.store(0, std::memory_order_relaxed);
}

void path_object_t::release() noexcept {
    drop_share(b_);
    b_ = nullptr;
}

const void* path_object_t::share() const noexcept {
    if (b_ == nullptr) return nullptr;
    b_->refs.fetch_add(1, std::memory_order_relaxed);
    return b_;
}

bool path_object_t::learn_shared(const void* share, std::span<const std::byte> chain) noexcept {
    if (share == nullptr) return false;
    // A view over the shared block, let go before it could release anything.
    path_object_t view{const_cast<body_t*>(static_cast<const body_t*>(share))};
    const bool learned = view.learn(chain);
    view.b_ = nullptr;
    return learned;
}

std::size_t path_object_t::chain_shared(const void* share, std::span<std::byte> out) noexcept {
    if (share == nullptr) return 0;
    path_object_t view{const_cast<body_t*>(static_cast<const body_t*>(share))};
    const std::size_t len = view.chain(out);
    view.b_ = nullptr;
    return len;
}

void path_object_t::drop_share(const void* share) noexcept {
    if (share == nullptr) return;
    auto* const b = const_cast<body_t*>(static_cast<const body_t*>(share));
    // The last holder frees the block, the object's release or a pending request's end,
    // whichever comes last (RFC-0030 §5.1 item 4).
    if (b->refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    mem::block_source_t* const src = b->src;
    const std::size_t bytes = b->block_bytes;
    b->~body_t();
    src->release(b, bytes, alignof(body_t));
}

result_t<path_object_t> graph_t::make_path(std::string_view text) {
    const result_t<path_t> parsed = path_t::parse(text, *tables_);
    if (!parsed) return std::unexpected(parsed.error());
    if (!parsed->field().empty()) return std::unexpected(status_t::INVALID_PATH);
    const std::span<const std::byte> key = parsed->key();
    const std::size_t bytes = sizeof(path_object_t::body_t) + key.size();
    void* const mem = tables_->try_alloc(bytes, alignof(path_object_t::body_t));
    if (mem == nullptr) return std::unexpected(status_t::BACKPRESSURE);
    auto* const b = new (mem) path_object_t::body_t{};
    auto* const tail = reinterpret_cast<std::byte*>(b + 1);
    if (!key.empty()) std::memcpy(tail, key.data(), key.size());
    b->src = tables_;
    b->block_bytes = bytes;
    b->key = tail;
    b->key_len = static_cast<std::uint32_t>(key.size());
    b->e0_gen.store(kGenerationSaturated, std::memory_order_relaxed);
    return path_object_t{b};
}

result_t<path_object_t> graph_t::make_path(std::span<const std::byte> key) {
    if (key.size() > kMaxPathBytes || !wire::packed_path_valid_key(key))
        return std::unexpected(status_t::INVALID_PATH);
    void* const mem =
        tables_->try_alloc(sizeof(path_object_t::body_t), alignof(path_object_t::body_t));
    if (mem == nullptr) return std::unexpected(status_t::BACKPRESSURE);
    auto* const b = new (mem) path_object_t::body_t{};
    b->src = tables_;
    b->block_bytes = sizeof(path_object_t::body_t);
    b->key = key.data();
    b->key_len = static_cast<std::uint32_t>(key.size());
    b->e0_gen.store(kGenerationSaturated, std::memory_order_relaxed);
    return path_object_t{b};
}

std::optional<vertex_handle_t> graph_t::resolve(const path_object_t& p) const {
    if (p.empty()) return std::nullopt;
    if (const std::optional<vertex_slot_t> e = p.element0())
        if (const std::optional<vertex_handle_t> vh = deref_vertex_slot(e->index, e->generation))
            return vh;
    // No element 0, or a stale one (§5.2 Fallback): the canonical bytes, which always answer.
    vertex_t* const v = find_ptr(p.key());
    if (v == nullptr) {
        p.set_element0(std::nullopt);
        return std::nullopt;
    }
    const vertex_handle_t vh = handle_of(v);
    p.set_element0(vertex_slot(vh));
    return vh;
}

result_t<value_ref_t> graph_t::read(const path_object_t& p, std::string_view caller) const {
    const std::optional<vertex_handle_t> vh = resolve(p);
    if (!vh) return std::unexpected(status_t::NOT_FOUND);
    return read(*vh, caller);
}

result_t<value_ref_t> graph_t::read(const path_object_t& p, const field_path_t& field,
                                    std::string_view caller) const {
    const std::optional<vertex_handle_t> vh = resolve(p);
    if (!vh) return std::unexpected(status_t::NOT_FOUND);
    return read(*vh, field, caller);
}

result_t<std::optional<value_ref_t>> graph_t::read(const path_object_t& p, pending_t& pending,
                                                   std::string_view caller) const {
    return read(p, field_path_t{}, pending, caller);
}

result_t<std::optional<value_ref_t>> graph_t::read(const path_object_t& p,
                                                   const field_path_t& field, pending_t& pending,
                                                   std::string_view caller) const {
    // A path object that learned its chain names a target below a door: the door first, with
    // no local walk, as `write_through` does; the walk runs only if the door gives it back.
    const bool below_door = p.b_ != nullptr && p.b_->chain_len.load(std::memory_order_relaxed) != 0;
    std::optional<vertex_handle_t> vh = below_door ? std::nullopt : resolve(p);
    if (!vh) {
        // Not here: the remote's own root answers, through the door the path crosses
        // (RFC-0030 §6.1).
        const view::rope_t none;
        const result_t<bool> sent = door({.op = fwd_op_t::READ,
                                          .key = p.key(),
                                          .field = field,
                                          .payload = none,
                                          .pending = &pending,
                                          .path = &p},
                                         caller);
        if (!sent) return std::unexpected(sent.error());
        if (*sent) return std::optional<value_ref_t>{};
        if (below_door) vh = resolve(p);
    }
    if (!vh) return std::unexpected(status_t::NOT_FOUND);
    result_t<value_ref_t> r = read(*vh, field, caller);
    if (!r) return std::unexpected(r.error());
    return std::optional<value_ref_t>{std::move(*r)};
}

result_t<bool> graph_t::write_through(const path_object_t& p, const field_path_t& field,
                                      view::rope_t value, std::string_view caller,
                                      pending_t* pending) {
    // A path object that learned its chain names a target below a door, where no local vertex
    // is ever made (RFC-0030 §6.2): the write goes to the door first, with no local walk (and
    // so no map lock), and the walk runs only if the door gives it back (the chain went stale
    // and the path crosses no door any more, §5.2 Fallback). The door sends one that asks for
    // no reply on the chain, and one with a record canonically.
    const bool below_door = p.b_ != nullptr && p.b_->chain_len.load(std::memory_order_relaxed) != 0;
    std::optional<vertex_handle_t> vh = below_door ? std::nullopt : resolve(p);
    if (!vh) {
        // A target below a door is the remote's to write, and no local vertex is made for it
        // (RFC-0030 §6.2). The door is asked before any creation hook, so a hook on a connection
        // vertex never shadows the remote.
        const result_t<bool> sent = door({.op = fwd_op_t::WRITE,
                                          .key = p.key(),
                                          .field = field,
                                          .payload = value,
                                          .pending = pending,
                                          .path = &p},
                                         caller);
        if (!sent || *sent) return sent;
        if (below_door) vh = resolve(p);
    }
    if (vh) {
        const result_t<void> r = write(*vh, field, std::move(value), caller);
        if (!r) return std::unexpected(r.error());
        return false;
    }
    // A miss creates only where a parent's creation hook admits it (RFC-0030 §7), as the string
    // form's does; the vertex it makes is the one the object names from now on. A field write
    // never creates.
    if (p.empty() || !field.empty()) return std::unexpected(status_t::NOT_FOUND);
    const result_t<vertex_t*> made =
        find_or_create_ptr(p.key(), caller, [&]() -> const view::rope_t& { return value; });
    if (!made) return std::unexpected(made.error());
    const vertex_handle_t at = handle_of(*made);
    p.set_element0(vertex_slot(at));
    const result_t<void> r = write_impl(*made, at.gen(), std::move(value), caller, nullptr);
    if (!r) return std::unexpected(r.error());
    return false;
}

result_t<void> graph_t::write(const path_object_t& p, view::rope_t value, std::string_view caller) {
    const result_t<bool> r = write_through(p, field_path_t{}, std::move(value), caller, nullptr);
    if (!r) return std::unexpected(r.error());
    return {};
}

result_t<void> graph_t::write(const path_object_t& p, const field_path_t& field, view::rope_t value,
                              std::string_view caller) {
    const result_t<bool> r = write_through(p, field, std::move(value), caller, nullptr);
    if (!r) return std::unexpected(r.error());
    return {};
}

result_t<bool> graph_t::write(const path_object_t& p, view::rope_t value, pending_t& pending,
                              std::string_view caller) {
    return write_through(p, field_path_t{}, std::move(value), caller, &pending);
}

result_t<bool> graph_t::write(const path_object_t& p, const field_path_t& field, view::rope_t value,
                              pending_t& pending, std::string_view caller) {
    return write_through(p, field, std::move(value), caller, &pending);
}

result_t<bool> graph_t::door(const door_request_t& req, std::string_view caller) const {
    // An empty object names nothing, and so crosses no door.
    const auto seam = door_.get();
    if (req.key.empty() || seam.fn == nullptr) return false;
    if (!caller.empty() && acl_enforced()) {
        // The deepest vertex the path names here. None at all fails closed: a door with no
        // connection vertex refuses under enforcement (#1938 stage 2).
        vertex_t* at = nullptr;
        wire::key_view_t::record_cursor_t walk{wire::key_view_t{req.key}};
        std::size_t i = 0;
        for (std::optional<wire::key_view_t::record_t> rec = walk.at(i); rec; rec = walk.at(++i))
            if (vertex_t* const v = find_ptr(req.key.first(rec->end))) at = v;
        const acl_right_t right =
            req.op == fwd_op_t::WRITE ? acl_right_t::WRITE : acl_right_t::READ;
        if (at == nullptr || !acl_allows(at, caller, right))
            return std::unexpected(status_t::PERMISSION_DENIED);
    }
    return seam.fn(seam.ctx, req);
}

result_t<subscription_t> graph_t::subscribe(const path_object_t& src, subscriber_fn_t fn, void* ctx,
                                            delivery_policy_t policy) {
    const std::optional<vertex_handle_t> vh = resolve(src);
    if (!vh) return std::unexpected(status_t::NOT_FOUND);
    subscriber_t s;
    s.callback = fn;
    s.callback_ctx = ctx;
    s.policy = policy;
    return admit_subscriber(vh->ptr_, vh->gen(), std::move(s), {});
}

result_t<void> graph_t::retire(const path_object_t& p) {
    const std::optional<vertex_handle_t> vh = resolve(p);
    if (!vh) return std::unexpected(status_t::NOT_FOUND);
    const result_t<void> r = retire(*vh);
    if (r) p.set_element0(std::nullopt);
    return r;
}

}  // namespace tr::graph
