// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
//
// The path object (RFC-0030 §5) and the host-API doors that take one.

#include "libtracer/core/path_object.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "fwd_reply.hpp"
#include "graph_fields.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/guard.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/pair.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/tlv_emit.hpp"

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
    return read(p, field_path_t{}, caller);
}

result_t<value_ref_t> graph_t::read(const path_object_t& p, const field_path_t& field,
                                    std::string_view caller) const {
    if (const std::optional<vertex_handle_t> vh = resolve(p)) return read(*vh, field, caller);
    // Below a door the answer is the remote's, and this form waits for nothing (RFC-0030 §10.3):
    // the door is only asked whether the path crosses one, and nothing is sent.
    const view::rope_t none;
    const result_t<bool> at_door =
        door({.op = fwd_op_t::READ, .key = p.key(), .field = field, .payload = none, .probe = true},
             caller);
    if (!at_door) return std::unexpected(at_door.error());
    return std::unexpected(*at_door ? status_t::NOT_SUPPORTED : status_t::NOT_FOUND);
}

result_t<std::optional<value_ref_t>> graph_t::read(const path_object_t& p, pending_t& pending,
                                                   std::string_view caller) const {
    return read(p, field_path_t{}, pending, caller);
}

result_t<std::optional<value_ref_t>> graph_t::read(const path_object_t& p,
                                                   const field_path_t& field, pending_t& pending,
                                                   std::string_view caller) const {
    if (const std::optional<vertex_handle_t> vh = resolve(p)) {
        result_t<value_ref_t> r = read(*vh, field, caller);
        if (!r) return std::unexpected(r.error());
        return std::optional<value_ref_t>{std::move(*r)};
    }
    // Not here: the remote's own root answers, through the door the path crosses (RFC-0030 §6.1).
    const view::rope_t none;
    const result_t<bool> sent = door({.op = fwd_op_t::READ,
                                      .key = p.key(),
                                      .field = field,
                                      .payload = none,
                                      .pending = &pending,
                                      .path = &p},
                                     caller);
    if (!sent) return std::unexpected(sent.error());
    if (!*sent) return std::unexpected(status_t::NOT_FOUND);
    return std::optional<value_ref_t>{};
}

result_t<bool> graph_t::write_through(const path_object_t& p, const field_path_t& field,
                                      view::rope_t value, std::string_view caller,
                                      pending_t* pending) {
    if (const std::optional<vertex_handle_t> vh = resolve(p)) {
        const result_t<void> r = write(*vh, field, std::move(value), caller);
        if (!r) return std::unexpected(r.error());
        return false;
    }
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

result_t<void> graph_t::await(const path_object_t& p, await_t& a, std::string_view caller) {
    if (a.armed()) return std::unexpected(status_t::BACKPRESSURE);
    a.graph_ = this;
    a.path_ = &p;
    a.identity_.store(0, std::memory_order_relaxed);
    if (const std::optional<vertex_handle_t> vh = resolve(p)) {
        // Locally, a one-shot callback edge. Armed before the edge exists, since a write may
        // deliver it before the admission returns.
        subscriber_t s;
        s.callback = &await_t::on_local;
        s.callback_ctx = &a;
        s.policy.bits = delivery_policy_t::kOneShot;
        // The caller's subject rides the edge for expiry alone (`expire_subscriptions`): a
        // caller whose READ is revoked while it waits gets no write, and the await ends
        // PERMISSION_DENIED. Delivery stays the owner's, into this node's own callback.
        if (!caller.empty() && s.make_remote(*tables_, caller) == nullptr)
            return std::unexpected(status_t::BACKPRESSURE);
        // A callback edge is the owner's alone (RFC-0036 Amendment 1), so the caller the
        // application acts for is judged by the subscription gate itself, as its own
        // `:subscribers[]` append would be: READ on the vertex, with its inheritance, and no
        // target right, since the target is this node's own callback.
        reg_read_t gate{.gen = vh->gen()};
        if (!may_subscribe(vh->ptr_, true, false, target_key_t{}, nullptr, caller, gate))
            return std::unexpected(status_t::PERMISSION_DENIED);
        a.local_.store(true, std::memory_order_release);
        const result_t<subscription_t> sub =
            admit_subscriber(vh->ptr_, vh->gen(), std::move(s), {});
        if (!sub) {
            a.local_.store(false, std::memory_order_release);
            return std::unexpected(sub.error());
        }
        a.sub_ = *sub;
        return {};
    }
    // Through a door, the append `SUBSCRIBER{ SETTINGS{ NAME "delivery_policy", VALUE one_shot }
    // }`, with no `PATH`: the producer takes the reply path as the target (RFC-0021 Amendment 4).
    std::array<std::byte, 48> scratch;
    mem::bump_source_t frame(scratch, *tables_);
    mem::bytes_t members(frame);
    mem::bytes_t qos(frame);
    mem::bytes_t sub(frame);
    if (!wire::emit_name(members, "delivery_policy") ||
        !wire::emit_value_le(members, delivery_policy_t::kOneShot, 2) ||
        !wire::emit_tlv(qos, wire::type_t::SETTINGS, wire::opt_t{.pl = true},
                        mem::as_span(members)) ||
        !wire::emit_tlv(sub, wire::type_t::SUBSCRIBER, wire::opt_t{.pl = true}, mem::as_span(qos)))
        return std::unexpected(status_t::BACKPRESSURE);
    lent_bytes_t record;  // the door copies it into the frame
    const view::rope_t payload(record.lend(mem::as_span(sub)));
    field_path_t field;
    (void)field.steps.push_back(  // the first of kMaxFieldDepth slots: cannot be full
        field_step_t{.name = "subscribers", .indexed = true, .append = true});
    const result_t<bool> sent = door({.op = fwd_op_t::WRITE,
                                      .key = p.key(),
                                      .field = field,
                                      .payload = payload,
                                      .pending = &a.entry_,
                                      .path = &p,
                                      .inner = &a.value_},
                                     caller);
    if (!sent) return std::unexpected(sent.error());
    if (!*sent) return std::unexpected(status_t::NOT_FOUND);
    return {};
}

result_t<void> graph_t::retire(const path_object_t& p) {
    const std::optional<vertex_handle_t> vh = resolve(p);
    if (!vh) return std::unexpected(status_t::NOT_FOUND);
    const result_t<void> r = retire(*vh);
    if (r) p.set_element0(std::nullopt);
    return r;
}

// Defined here, with core, though `fwd_reply.hpp` declares it: an await on a local vertex decodes
// an `ERROR` delivery with it, in a build that carries no net plane (#3713).
status_t status_of_error_code(std::uint16_t code) noexcept {
    switch (static_cast<wire::err_t>(code)) {
        case wire::err_t::PATH_NOT_FOUND:
            return status_t::NOT_FOUND;
        case wire::err_t::ACCESS_DENIED:
            return status_t::PERMISSION_DENIED;
        case wire::err_t::SCHEMA_TYPE_MISMATCH:
            return status_t::TYPE_MISMATCH;
        case wire::err_t::FLOW_BACKPRESSURE:
            return status_t::BACKPRESSURE;
        case wire::err_t::FLOW_TIMEOUT:
            return status_t::TIMEOUT;
        case wire::err_t::SCHEMA_NOT_FOUND:
            return status_t::SCHEMA_NOT_FOUND;
        case wire::err_t::PATH_IN_USE:
            return status_t::PATH_IN_USE;
        case wire::err_t::TRANSPORT_DOWN:
            return status_t::TRANSPORT_DOWN;
        case wire::err_t::FLOW_NOT_SUPPORTED:
            return status_t::NOT_SUPPORTED;
        default:
            // Every other registered code (and one this build does not know) names a request
            // this node cannot act on as sent.
            return status_t::INVALID_PATH;
    }
}

// --- pending_t ---------------------------------------------------------------------------------

pending_t::~pending_t() {
    // Nothing here may wait for a reply or a link down still reading the record, and letting the
    // record go under it would be a use after free: destroying a record in flight is the
    // caller's error (cancel, then wait for `armed()` to turn false), and it fails loudly.
    if (cancel() == cancel_t::IN_FLIGHT || armed()) std::terminate();
}

pending_t::cancel_t pending_t::cancel() noexcept {
    // Through the door that armed it, by the pointer it stored there (a graph with no door
    // links none); the owner is published after it, so this load orders the pointer too.
    net::fwd_router_t* const r = owner_.load(std::memory_order_acquire);
    return r != nullptr ? canceller_(r, *this) : cancel_t::NOT_ARMED;
}

// --- await_t (RFC-0030 §10.4) -------------------------------------------------------------

namespace {

/** @brief The status a delivered top-level `ERROR` carries (its first child, a 2-byte `VALUE`,
 *         RFC-0002 §C), which no write can deliver as a value; `nullopt` for a value. A retire of
 *         the awaited vertex hands its one-shot edge `tr::path::not_found`. */
[[nodiscard]] std::optional<status_t> ended_by(const view::rope_t& r) {
    std::array<std::byte, 10> head{};  // ERROR header, VALUE header, u16
    std::size_t n = 0;
    r.walk([&](std::span<const std::byte> b) {
        for (const std::byte x : b)
            if (n < head.size()) head[n++] = x;
    });
    const auto is = [](std::byte b, wire::type_t t) {
        return b == static_cast<std::byte>(std::to_underlying(t));
    };
    if (n == 0 || !is(head[0], wire::type_t::ERROR)) return std::nullopt;
    const bool coded = n == head.size() && is(head[4], wire::type_t::VALUE) &&
                       head[6] == std::byte{2} && head[7] == std::byte{0};
    return status_of_error_code(
        coded ? tr::detail::load_le<std::uint16_t>(std::span<const std::byte>(head).last(2)) : 0);
}

}  // namespace

await_t::~await_t() {
    // As for the pending handle: an await in flight cannot be let go without a use after free.
    if (cancel() == pending_t::cancel_t::IN_FLIGHT || armed()) std::terminate();
}

void await_t::on_value(void* ctx, const pending_outcome_t& out) {
    // The first delivery, or the value record's own end (link down). The append's answer can no
    // longer matter, so its record ends too.
    auto* const a = static_cast<await_t*>(ctx);
    (void)a->entry_.cancel();
    a->fn_(a->ctx_, out);
}

void await_t::on_entry(void* ctx, const pending_outcome_t& out) {
    auto* const a = static_cast<await_t*>(ctx);
    // A refused append, or its link gone: no delivery can come, so the await ends here, once,
    // unless the value record ended first.
    if (out.error) {
        if (a->value_.cancel() == pending_t::cancel_t::CANCELLED) a->fn_(a->ctx_, out);
        return;
    }
    // The entry's identity, an 8-byte VALUE (RFC-0030 §9.7; the door matched only that shape
    // or the empty STATUS, which names none): its last 8 bytes, slot then generation.
    std::array<std::byte, 16> raw{};
    std::size_t n = 0;
    out.payload.walk([&](std::span<const std::byte> b) {
        for (const std::byte x : b) raw[n++ % raw.size()] = x;
    });
    if (n <= wire::kPairBytes || n > raw.size()) return;  // a VALUE header, then the pair
    const std::span<const std::byte> pair = std::span<const std::byte>(raw).subspan(n - 8, 8);
    const std::uint64_t slot = tr::detail::load_le<std::uint32_t>(pair.first(4));
    const std::uint32_t gen = tr::detail::load_le<std::uint32_t>(pair.last(4));
    a->identity_.store(slot << 32 | gen, std::memory_order_release);
}

void await_t::on_local(void* ctx, const value_t& value) {
    auto* const a = static_cast<await_t*>(ctx);
    const view::rope_t r = value.rope();
    // A top-level ERROR is never a written value: it is the retire that ended the edge.
    const std::optional<status_t> ended = ended_by(r);
    a->fn_(a->ctx_, pending_outcome_t{.error = ended, .payload = ended ? view::rope_t{} : r});
    a->local_.store(false, std::memory_order_release);  // the record is the caller's again
}

pending_t::cancel_t await_t::cancel() noexcept {
    if (local_.load(std::memory_order_acquire)) {
        // The clear is the claim a write also takes: whichever lands first decides.
        if (graph_ == nullptr || !graph_->unsubscribe(sub_)) return pending_t::cancel_t::NOT_ARMED;
        local_.store(false, std::memory_order_release);
        return pending_t::cancel_t::CANCELLED;
    }
    const pending_t::cancel_t c = value_.cancel();
    (void)entry_.cancel();
    const std::uint64_t id = identity_.exchange(0, std::memory_order_acq_rel);
    if (c != pending_t::cancel_t::CANCELLED || id == 0 || graph_ == nullptr || path_ == nullptr)
        return c;
    // The producer's entry, cleared by its identity with a write that asks for no reply: a
    // cleared or reused slot answers NOT_FOUND there and changes nothing (RFC-0030 §9.7 rule 3).
    field_path_t field;
    (void)field.steps.push_back(field_step_t{
        .name = "subscribers", .indexed = true, .index = static_cast<std::uint16_t>(id >> 32)});
    field.steps.set_generation(static_cast<std::uint32_t>(id));
    std::array<std::byte, 8> scratch;
    mem::bump_source_t frame(scratch, graph_->table_source());
    mem::bytes_t empty(frame);
    if (!wire::emit_tlv(empty, wire::type_t::STATUS, wire::opt_t{}, {})) return c;
    lent_bytes_t record;
    (void)graph_->write(*path_, field, view::rope_t(record.lend(mem::as_span(empty))));
    return c;
}

}  // namespace tr::graph
