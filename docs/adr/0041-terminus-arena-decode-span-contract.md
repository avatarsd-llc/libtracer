# The terminus reads a flat arena tree, not `tlv_t` — `wire::decode_into`, the borrowed-span contract, span-aliased `path_key`, and trailer-sliced stores

<!-- status: accepted -->

Status: accepted. **Implements [ADR-0038](0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md) invariant #5 / [ADR-0039](0039-pmr-memory-model-host-aligned-allocation.md) §3** (the terminus arena), pinning the design grilled 2026-07-02. Brick 5 of the #83 Stage-2 flip.

> **Superseded in part by [RFC-0018](../spec/rfcs/0018-packed-path-segments.md)** (accepted 2026-08-06): a `PATH` body is now `opt.PL=0` and a packed run of `[u8 len][utf8]` **segment records**, so it carries no child headers at all. §1's `canonical_path` node flag and §3's non-canonical re-emit fallback are **gone** — the span-alias into the vertex-map key is now **unconditional**, which is the guarantee §3 was arguing toward rather than a weakening of it. Everything else here — the flat arena, the borrowed-span contract, trailer-sliced stores, the resolver rewrite — is untouched and in force.

> **Superseded in part by [RFC-0018](../spec/rfcs/0018-packed-path-segments.md)** (accepted 2026-08-06): a `PATH` body is now `opt.PL=0` and a packed run of `[u8 len][utf8]` **segment records**, so it has no child headers at all. §1's `canonical_path` node flag and §3's non-canonical re-emit fallback are **gone** — the span-alias is now **unconditional**, which is the guarantee §3 was arguing toward rather than a weakening of it. Everything else here — the flat arena, the borrowed-span contract, trailer-sliced stores, the resolver rewrite — is untouched and in force.

## Context

The terminus is the one place a node must read the whole FWD tree ([ADR-0038](0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md) inv. #1 confines full decode there). Today it pays the `wire::decode` `std::vector<tlv_t>` spine (~8–12 heap allocs per frame) and then re-materializes bytes it already has: `path_key` re-emits every `dst` NAME, the reply head stages the route bytes through **four** copies (`encode` → `head_children` → `head` → segment), and a WRITE stores the payload via `encode` + `over_bytes` (two copies — and `encode` re-emits the trailer, violating the *"stored TLVs are trailer-less"* convention of [ADR-0035](0035-implementing-rfc-0004-remote-operation-addressing.md)).

Two shapes were weighed: **(A)** a general `tlv_view` concept templating the codec over both backings, and **(B)** a terminus-local arena with the reply built from byte spans, leaving the shared `tlv_t` codec untouched. **B was chosen** (maintainer call): smaller blast radius, faster (spans, no re-encode), and it does not template the cross-core codec type that three implementations keep byte-identical. A is unnecessary generality — no reader outside the terminus needs the arena.

## Decision

### 1. `wire::decode_into(span, std::pmr::memory_resource&) → tlv_arena_t`

A new decoder (own header, `tlv_arena.hpp` — `frame.hpp`/`tlv_t`/`decode`/`encode` are **untouched**) that parses a frame into a **flat, pre-order array of arena nodes** drawn from the injected resource. Each node holds *structure only*; every byte span points into the **inbound frame**:

- `type`, `opt`;
- `wire` — the TLV's header+body span, **trailer excluded** (for whole-TLV copies: the stored value, the route bytes);
- `body` — the body span (payload for opaque nodes; the children region for `PL=1` nodes);
- `end` — one-past-the-last-descendant index (pre-order subtree encoding: children of `i` start at `i+1`; iterate `j = i+1; while (j < node[i].end) j = node[j].end`);
- `canonical_path` — for a PATH node, true iff every child header is exactly `02 00 <u16 len>` (a bare canonical NAME).

Same validation as `decode` (bounds, reserved bits, `kMaxDepth`, CRC via the two-span overloads), iterative, no recursion. The arena borrows both the resource's memory and the input frame; it is a *resolve-scoped* object, never stored.

### 2. The borrowed-span contract (the review rule)

**A span into the inbound frame may be *read*, *copied once to its owner*, or *sub-viewed off a refcounted owner* — it may never be stored as a borrowed span.** Applied:

| datum | treatment |
| --- | --- |
| dispatch reads (op, timeout, field walk) | raw span, zero-copy |
| vertex lookup key | **span-aliased** (below), zero-copy |
| reply head route bytes | copied **once**, directly into the head segment |
| WRITE stored value | ownership transfer ⇒ `over_bytes(node.wire)` — **one** copy, trailer-sliced by construction |
| remote-subscriber `return_route` | ownership transfer ⇒ **one** copy at subscribe (into a refcounted segment — staged follow-up so each later full-route delivery *ropes* the stored route instead of copying it: O(deliveries) → O(1) copies, and in-flight ropes keep it alive across unsubscribe) |
| `field_path_t` step names | stay owned strings — control-plane frequency, mostly SSO; a resolve-local `string_view` variant is a profiling-gated non-goal (`field_path_t` is shared with long-lived `path_t`) |

> **Note (2026-08-20, [#1448](https://github.com/avatarsd-llc/libtracer/issues/1448)): the `return_route` row's *staged follow-up* has landed, and it landed for the whole cold half rather than for the route alone.** No amendment is owed — this is the end state §2 was pointing at, reached more completely — but the row's parenthetical is now history rather than a plan, and the shape is worth stating where the rule is stated.
>
> A remote subscriber's route is copied **once at subscribe** into a refcounted segment, exactly as prescribed. What changed is the *holder*: since [#1442](https://github.com/avatarsd-llc/libtracer/issues/1442) the whole `subscriber_remote_t` — link, caller, `return_route`, `reverse_route`, compact flag — is one immutable refcount-shared record, and since #1448 the **dispatch snapshot (`edge_view_t`) holds that record** instead of copying five fields out of it. So a delivery now takes **one relaxed increment** where §2 asked only that it not re-copy the route bytes: O(1) copies over the subscription's life is met with the constant at *zero*, and "in-flight ropes keep it alive across unsubscribe" is met by the snapshot's own reference rather than by the route's.
>
> The review rule itself is untouched and is not stretched by this. §2 governs **spans into the inbound frame**; `edge_view_t` stores an *owner*, never a borrow, and the `std::string_view`s its `link()` / `caller()` accessors return are call-scoped views of that owned record — not frame spans, and not stored. If anything the invariant is easier to check than before: there is now exactly one place a subscription's wire bytes live, and every reader of them provably holds a reference to it.

When the [ADR-0038](0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md) §4 refcounted receiver seam lands (M5+), the WRITE store may become a **subview of the refcounted frame** (zero-copy) under a copy-small/reference-big threshold (the subview pins the whole frame until the next write — amplification is the price; threshold via `:settings`).

### 3. Span-aliased `path_key` — the frame *is* the key

`path_key`'s output (`02 00 <len LE> <bytes>` per NAME) is **byte-identical to a canonical PATH body**. So for a `canonical_path` node, `graph_.find(node.body)` dispatches with **zero key materialization** — the flag is computed for free during the arena walk (it reads every child header anyway). Non-canonical PATHs (a foreign encoder using LL-widened or trailer-carrying NAMEs) fall back to the re-emit. Our own encoders always produce the canonical form, so the common case pays nothing.

### 4. Trailer-sliced stores (behavior fix, ratified)

The stored WRITE value and the stored return route copy `node.wire` — header+body, **trailer excluded by construction**. This *fixes* the existing violation where `encode(*payload)` re-emitted an arriving CRC trailer into the stored value, contradicting the trailer-less-at-rest convention. Stored bytes change for CRC-carrying writes (they lose the trailer — the convention's intent).

### 5. The resolver walks the arena; the `tlv_t` overloads are removed

`op_resolver_t::resolve` is **rewritten** over `tlv_arena_t` (maintainer: the rewrite is desired, not avoided). The `resolve(const tlv_t&)` overloads are **deleted** (public API change → `cpp/core/CHANGELOG.md`); callers (`fwd_router_t` terminus, tests, the FWD node server) migrate to `decode_into`. The reply head is **direct-emitted** into one exactly-sized segment (all lengths are known from node spans) — the four-stage staging dies. `fwd_router_t` gains the [ADR-0039](0039-pmr-memory-model-host-aligned-allocation.md) §1 `std::pmr::memory_resource*` constructor parameter (defaulted to `get_default_resource()`); the terminus arena draws from it **directly** — the library holds **no internal buffer** (maintainer call, 2026-07-02, revising this ADR's earlier stack-buffer-front sketch: a 16 KB-class task stack cannot spare per-frame kilobytes, and the memory policy belongs wholly to the injection seam). A host that wants a zero-global-heap terminus injects a pool/monotonic resource over its own slab (ADR-0039 §2 one-slab model); the default resource is the standard heap — a terminus may allocate (ADR-0039). Control frames (ADVERTISE/COMPACT/NACK) and the observability sinks (`inbound_cb_`/`reply_cb_`, test/SDK-facing) keep `wire::decode`/`tlv_t` — they are flow-setup/originator paths, allowed to allocate per [ADR-0039](0039-pmr-memory-model-host-aligned-allocation.md).

> **Amendment (2026-07-26): COMPACT is no longer flow-setup.** The sentence above rests on all three control types being setup traffic. [ADR-0062](0062-resolve-once-label-bindings-hold-resolutions-not-names.md) made a warm `COMPACT` the **steady-state per-sample data frame** — the thing an established flow sends on every sample — so "allowed to allocate" stopped applying to it. Measured, the owning decode cost 3 allocations for the tree spine plus 5 more re-encoding a payload already contiguous in the frame: together ~55–63% of a warm terminus frame. `COMPACT` and `HANDLE_NACK` are now read **by offset** via `peek_control`, with `crc_check_t::VERIFY` passed explicitly so verify-before-apply (§1) is preserved rather than inherited from the decode. **ADVERTISE keeps its tree** — it walks NAME segments and re-encodes a stripped route — but decodes only the route sub-span, never the whole frame. The observability sinks are unchanged.

### Deliberate non-goals

Roping small route bytes as borrowed views into the reply (a `view::borrow` costs a ~32 B control-block allocation to avoid a ~30 B copy — the copy wins, same lesson as the Brick-2 stack heads); templating the codec (option A); `field_path_t` string_view-ification.

## Consequences

- Terminus decode+dispatch: ~10–14 global-heap allocs → **0 from the global heap under an injected slab resource** (a handful of bounded pmr draws from the host's own memory; span-aliased key); route bytes: 3–4 staged copies → **1** into the head segment; WRITE store: 2 copies → **1**, trailer-less; the READ reply payload stays the existing zero-copy refcount-roped view. The heap bench's terminus mode reports the residual count.
- New surface: `wire::decode_into`, `tlv_arena_t`/`arena_tlv_t` (`tlv_arena.hpp`); `fwd_router_t(graph, memory_resource*)`. Removed: `op_resolver_t::resolve(const tlv_t&, …)` overloads. `wire::decode`/`encode`/`tlv_t`/conformance vectors: byte-for-byte untouched.
- Equivalence is testable: for every conformance vector, `decode` and `decode_into` must agree node-for-node (type/opt/payload bytes/trailer handling) — the arena is gated by the same vectors as the tree decoder.
- The heap bench gains a terminus mode (armed window around one `resolve`) reporting the alloc count — decode+dispatch at 0, reply construction O(1), the ownership copies visible and bounded.

## Erratum — the arena no longer draws from a `std::pmr::memory_resource`

*(2026-07-27, [#588](https://github.com/avatarsd-llc/libtracer/issues/588).)*

Everywhere this ADR names the decoder's memory seam — §1's signature, §5's "draws directly from `fwd_router_t`'s `std::pmr::memory_resource*`", and the Consequences' `fwd_router_t(graph, memory_resource*)` — read `tr::mem::block_source_t` instead:

```cpp
wire::decode_into(std::span<const std::byte>, tr::mem::block_source_t&)
tlv_arena_t::tlv_arena_t(tr::mem::block_source_t&)
fwd_router_t(graph_t&, std::pmr::memory_resource* = default,
             mem::block_source_t* rx = &mem::heap_source())
```

The `memory_resource` parameter stays on `fwd_router_t` — it still serves the `route_handle` label tables — but the **arena** draws from the appended `rx`. A bounded host must now inject **both**; injecting only the resource leaves the arena on the global heap.

**Why**, and this is the part that matters for the span contract: all three of the decoder's allocations (the node array, the sink's open-node stack, the walk stack's spill) are sized by the peer's frame, on a path behind no ACL. Through `std::pmr` their failure mode is `std::bad_alloc`, which on a `-fno-exceptions` target is the link-wrapped `abort()` stub — measured: exit 134 before, `TLV_NESTING_TOO_DEEP` after. The status is not new; [RFC-0006](../spec/rfcs/0006-resource-bounded-nesting-depth.md) already defines it as "exceeds this receiver's decode resources". See [ADR-0065](0065-failable-allocation-gets-its-own-seam-block-source.md).

On composing a bounded terminus, one correction to an earlier revision of this erratum: a `bump_source_t` over the slab with `null_source()` upstream is the honest form of a `monotonic_buffer_resource` with a `null_memory_resource` upstream — same bump, same slab, refusal by return value rather than by throw — but it is **scope-lifetime only**, and `fwd_router_t::rx_` is not. A bump block is never reclaimed, so a long-lived bump seam fills and then refuses every frame (measured: 6 decoded, 194 rejected). Bounding the terminus for real needs a **recycling** block source. That is now [`pool_source_t`](0067-bounded-recycling-source-and-per-owner-topology.md) (2026-07-28) — and note that the terminus source is taken **per router child**, not shared, because a pool shared across receive threads is measured-worse than the heap it replaces (ADR-0067 §3).
