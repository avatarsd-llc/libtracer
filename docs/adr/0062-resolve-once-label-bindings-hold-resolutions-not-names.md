# Resolve once, then dereference: a label binding holds the *resolved* target — a generation-stamped `vertex_handle_t` or a `transport_t*` — not a path and a link NAME

<!-- status: superseded; superseded-by: RFC-0032 -->

Status: **accepted; implemented** in increment 2 — the cached registry slot, read directly on the warm forward hop (`cpp/core/src/fwd_router.cpp:1549`), and the allocation-free `resolved_binding_t` steady-state lookup (`cpp/core/include/libtracer/route_handle.hpp:281`); see the §Erratum below for what this ADR's original invalidation argument got wrong and the A/B it was closed on. **Refines [RFC-0004](../spec/rfcs/0004-remote-operation-addressing.md) §E.1 / [ADR-0035](0035-implementing-rfc-0004-remote-operation-addressing.md)** — it changes what a `handle_binding_t` *holds*, not the label plane, so the wire bytes are byte-identical and **no RFC applies**. Upholds [RFC-0009](../spec/rfcs/0009-vertex-removal-and-subscriber-eviction.md) §B.6 (re-virginize: a revived vertex inherits nothing) and [ADR-0056](0056-vertex-handle-infallible-register.md) (a handle is opaque and pointer-sized). Depends on [#494](https://github.com/avatarsd-llc/libtracer/issues/494) having made `link_down` the single funnel for link teardown. Grounded by a `/grill-with-docs` session against the code. **Superseded by [RFC-0032](../spec/rfcs/0032-delete-compact-streams-ride-the-chain.md)** (accepted 2026-10-09): the label bindings it refines are deleted.

## Context

RFC-0004 already delivers "resolve the route once, then address it by a small token": a producer `advertise`s a `label ↔ route` binding over a link, and every subsequent sample rides as `COMPACT{label, payload}` with the route absent from the wire. Each hop swaps the label MPLS-style; the terminus expands it and applies the write.

What the label eliminated is the **wire** cost. It did not eliminate the **resolution** cost, because a binding stores bytes and names rather than resolutions:

- **Terminus** (`fwd_router.cpp:474-478`): `deliver_local(binding->local_route, …)` — and `local_route` is, by its own doc, "the local dst PATH TLV bytes **to resolve** + write" (`route_handle.hpp:56`). Every delivery on an established flow re-walks the path.
- **Forwarding hop** (`fwd_router.cpp:483`): `registry_.by_name(binding->down_link)` — `down_link` is a `std::string` (`route_handle.hpp:53`), so every compact frame pays a linear registry scan. The `bench_forward_demux` baseline measures that scan at **~1.0–1.4 ns per registered link**, linear in table size.

So an established, hot flow — the case delivery compaction exists for — still re-resolves both ends on every frame. The resolution is *known* and *stable*; only its cached form is missing.

## Decision

**A binding holds the resolved target.** `handle_binding_t` gains, alongside (not replacing) what it stores today:

1. **Forwarding hop** — a dereference instead of a registry scan. The originally-stated invalidation argument was wrong (see the erratum below); **as implemented, the binding caches the registry SLOT (`const child_registry_t::child_t*`), not the `transport_t*`** — teardown nulls `slot->link` in place, so a stale cache reads `nullptr`. The tombstone *is* the invalidation.

2. **Terminus** — a **generation-stamped** `vertex_handle_t`: the pair `(handle, generation)`, delivered only when the vertex's current generation matches.

The generation stamp is load-bearing and is the non-obvious half of this decision. A `vertex_handle_t` never dangles — the vertex map is pinned, pointer-stable and insert-only (`graph.hpp:51-62`) — but `retire()` **re-virginizes the same object**: a retired-then-revived path keeps its `vertex_t` while shedding all owner state, ACEs included (RFC-0009 §B.6; `retire_test.cpp`'s confused-deputy case). Today's per-delivery re-resolution is *accidentally* safe against this: a retired path fails to resolve, so delivery stops. Caching a bare handle would therefore **introduce the bug that re-resolution currently prevents** — an established subscriber flow continuing to deliver into a path after it was retired and re-created for a different owner. A misdelivery across an ownership boundary is a confused deputy, not merely a stale read.

**A generation mismatch is treated as exactly what it is: a stale label.** It drops the frame, fires the existing `on_stale_label` observer, and NACKs upstream to prompt a re-advertise — the RFC-0004 §E.1 self-heal path, already implemented and tested (`fwd_router.cpp:463-472`). No second invalidation mechanism is introduced, and the flow re-binds itself without a handshake.

**A binding caches the address, never the authorization.** ACL gating stays per-operation on the resolved vertex. A label is an addressing shortcut; it must not become a capability that outlives the grant that created it.

## Considered options

- **Retire evicts bindings directly**, via a reverse path→labels index. **Rejected:** exact and eager, but it requires maintaining a reverse index on every bind and puts that work on `retire()`'s path under the map lock — a cost paid by every retire to serve the compact-flow minority, and a second invalidation mechanism alongside the stale-label one that already works.
- **Cache the `transport_t*` only**, leaving the terminus re-resolving. **Rejected as the whole answer:** it sidesteps the generation question but forfeits the same-host dereference, which is the larger of the two wins (a full path walk, versus a short-string scan).
- **Encode the registry key as raw TLV bytes and `memcmp`** — the originating idea. **Rejected on conformance:** a `NAME` may legally be emitted with `opt.LL=1`, and `opt` also carries `TS`/`CR`, so the same path has multiple valid encodings; receivers MUST accept every `LL`/`CW`/`TF` variant (CONTEXT §Capability negotiation). A raw-byte key silently fails to route a conforming peer. Caching the *resolution* rather than matching the *encoding* gets the same win without the conformance hazard. *(**Premise removed, not refuted, by [RFC-0018](../spec/rfcs/0018-packed-path-segments.md) §4** — accepted 2026-08-06: a `PATH` body is now a packed run of `[u8 len][utf8]` segment records with no per-segment option byte, so one address has exactly one spelling and a raw-byte key is conformant by construction. This ADR's own decision — a binding holds a *resolution*, not a path and a link name — is unaffected and stands.)*
- **Do nothing** — the measured strip-K delta is ~3 ns on an ~82 ns hop. **Rejected:** this is not about strip-K's delta. It removes work from the steady state of every established flow, and it is what makes the ADR-0061 descent affordable *by construction* — a hot flow bypasses the demux walk entirely rather than paying a cheaper version of it.

## Erratum (2026-07-25, found while implementing increment 2)

The Decision above claimed the cached `transport_t*` is "safe only because #494 made teardown funnel through `remove_child` → `link_down` → `clear_link`, which already drops every label binding on the departing link." **That is wrong.**

`route_handle_t::clear_link(L)` erases the tables *keyed by* link `L` — `L`'s own ingress and egress bindings. It does **not** touch a binding stored under a *different* link that merely *points at* `L`. And that is the normal shape of a forwarding binding: `bind_ingress(inbound_name, label, {down_link, out_label})` stores it under the **inbound** link while `down_link` names the **outbound** one.

So when the downstream link departs, an upstream binding retains `down_link = "B"`. Today that is harmless: the next delivery calls `by_name("B")`, gets `nullptr` (since #494 tombstones the entry), and drops. **Caching the pointer would convert that clean miss into a use-after-free** — re-introducing, in a second place, precisely the dangling-`transport_t*` class #494 closed in the registry.

> **Erratum 2 (#716): "today that is harmless" was wrong for the RECONNECT case.** The
> paragraph above reasons about link *departure*, where the registry tombstone turns the
> retained `down_link` into a clean miss. On a **(re)connect** the link does not depart — the
> registry entry is live and `by_name("B")` resolves — so the surviving cross-link binding is
> not missed at all: it is *used*, swapping onto an `out_label` that died with the table
> `clear_link` erased. The downstream `HANDLE_NACK`s that label; `on_nack` looks it up in the
> table just erased and returns silently; the upstream never saw the reconnect and never
> re-advertises. The flow drops every delivery, permanently, with nothing reported. The
> asymmetry this erratum correctly identified therefore needed a fix, not merely a caveat —
> the "sweep on teardown" option listed below, scoped to the cleared link's crossing bindings
> and paid only on the cold `clear_link` path. It is normative in
> [reference/05](../reference/05-protocol-tlvs.md) §route-handle and RFC-0004 §E.1, and
> changes no wire surface: the recovery cascade emits only frames those documents already
> specify. The **slot-caching** resolution below is untouched by this — it answers the
> departure hazard, which is a different failure.

> **Erratum 3 (#827): the sweep erratum 2 called for is only half of the rule.** Erratum 2
> reasoned about the bindings a node *holds* when a link reconnects, and the sweep it produced
> can only erase those. It does not reach a forwarding binding that is still being *made*: an
> `ADVERTISE` is processed on its inbound link's rx thread while the reconnect is processed on
> the downstream link's, so the hop mints its out-label and retains its egress route against
> the pre-clear tables and binds the swap after the sweep has already scanned that inbound
> link. The binding lands aimed at the out-label the sweep existed to invalidate, and the
> outcome is byte-for-byte erratum 2's: the downstream `HANDLE_NACK`s a label `on_nack` can no
> longer answer, the upstream never learns, and the flow is permanently and silently dead.
> Erratum 2 narrowed the defect to a window; it did not close it.
>
> The fix is the **"generation-stamp the link too"** option this ADR listed below and set aside
> for adding "a second generation concept" — a judgement worth correcting, because the concept
> is no longer second: RFC-0024's saturating generation is shipped machinery, and mirroring it
> costs one node-wide counter that every `clear_link` advances and every per-link table stamps.
> A forwarding hop samples the downstream link's stamp before it mints anything and hands it
> back when it binds; a mismatch refuses the binding. The refusal and the sweep are one
> critical section, so there is no third interleaving in which a binding outlives the tables it
> names. Refusing degrades exactly like an unbindable label, so the recovery cascade and the
> wire surface are the ones erratum 2 already specified. Normative in
> [reference/05](../reference/05-protocol-tlvs.md) §route-handle and RFC-0004 §E.1.
>
> The slot-caching resolution below is again untouched — it answers link *departure*, a third
> distinct failure. What this erratum records is that the sweep and the stamp are not competing
> options, as the list below framed them: the sweep handles bindings that exist, the stamp
> handles bindings in flight, and neither covers the other's case.

The terminus half is unaffected: its generation stamp ([#511](https://github.com/avatarsd-llc/libtracer/pull/511)) is a different mechanism and does not rely on this claim.

**Options considered for the forward half:**

- **Generation-stamp the link too**, mirroring the vertex stamp: a binding holds `(transport_t*, link_generation)` and re-checks. Symmetric with the terminus half, but adds a second generation concept.
- **Sweep on teardown**: `remove_child` walks every link's bindings clearing any `down` matching the departing transport. Exact, but O(links × labels) on a path that already runs under the graph locks `link_down` takes.
- **Cache the terminus only**, leaving the forward hop resolving by name. Forfeits the registry-scan win but keeps the larger terminus win.

**RESOLVED — a fourth option none of those named: cache the registry SLOT, not the link.** Teardown already nulls `slot->link` in place (the #494 tombstone), so a stale cached slot reads `nullptr` — the same clean miss an unresolved lookup gives, at one dereference instead of a scan. It needs **no second generation concept and no teardown sweep**, because the invalidation mechanism already exists and is simply read one level up.

That option was unavailable when this erratum was written: slot addresses were not stable, because `children_` was a `std::vector` whose `push_back` reallocated ([#521](https://github.com/avatarsd-llc/libtracer/issues/521) — measured: 16 of 17 slot addresses moved after later appends). [ADR-0063](0063-connection-table-lock-free-reads-trait-serialized-writes.md) made the table an append-only chunked list, and slot addresses permanently stable, which is what unblocked it. **The container decision therefore had to precede this one**, and that ordering is the real lesson of this erratum.

**Implemented** in increment 2 alongside a second finding this erratum did not anticipate: `route_handle_t::lookup_ingress` returned the binding **by value**, copying a `std::string` and a `std::vector` out of the label table on *every* frame — before anything checked whether the flow was already resolved. The steady-state lookup now returns `resolved_binding_t`, ~24 trivially copyable bytes with no route payload; the owning lookup is taken only on the cold re-resolve.

**Measured** (`cpp/bench/bench_compact_delivery.cpp`, host p50, branch vs `main` built in a separate worktree):

| | main | increment 2 |
| --- | ---: | ---: |
| warm terminus delivery | 298 ns | **202 ns** (−32%) |
| allocations per frame | 13 | **9** |
| bytes per frame | 655 | **443** |
| warm forwarding hop (512 B) | 202 ns | 180 ns (−11%) |

> **Correction (2026-07-26): the allocation columns above undercount.** `bench_compact_delivery`
> overrode only the throwing `operator new(size)`, but libtracer's heap backend allocates through
> `::operator new(bytes, std::nothrow)` (`mem_heap.hpp`), so the payload-sized store copy was
> invisible to the counter. With the full set of overrides — matching `bench_forward_heap`, which
> always had them — the same increment-2 build measures **11 allocations / 735 B** at payload 64,
> not 9 / 443. The latency figures are unaffected (the counter is armed outside the timed window),
> and the *direction* and *relative* saving hold; only the absolute allocation counts were wrong.

The forwarding gain is small because the scan it removes was already cheap at that link count; that path is dominated by `encode_compact`'s fresh vector and the COMPACT frame's own owning decode — **neither of which is resolution**, and which are the next lever here.

## Consequences

- **The forward-demux scan stops being the steady-state cost.** ADR-0061's strip-K descent is paid on a flow's first frame; established flows dereference. This weakens the case for optimizing the descent further, and should be stated in ADR-0061 so the two are not tuned independently.
- **`handle_binding_t` grows**, and the binding becomes invalidation-sensitive in two directions: link teardown (already handled by `clear_link`) and vertex retirement (the new generation check). Both funnel into the one stale-label path.
- **`vertex_t` needs a retire generation** — a counter bumped on retire, readable for comparison. This is new state on the vertex, so it is subject to the same per-vertex footprint scrutiny as [#388](https://github.com/avatarsd-llc/libtracer/issues/388)/[#392](https://github.com/avatarsd-llc/libtracer/issues/392); it should share a word with existing flags rather than adding one.
- **Concurrency:** the generation compare sits on a lock-free delivery read while `retire()` writes it, so the counter is atomic and the pairing is TSan-gated — the same gate RFC-0014 S5 already carries.
- **Bench gate:** `bench_forward_demux` extends with a compact-flow point, so the win is measured rather than asserted. `bench_forward_heap`'s `allocs=0` forward gate must continue to hold — a cached binding must not allocate on delivery.
- **The client-originated half is a separate, wire-visible surface and needs an RFC.** Letting a *client's* repeated `read`/`write`/`await` on one `dst` bind a label once — rather than only producer-side `delivery_compact` flows — is the full "every call becomes a dereference". It reverses who originates the `ADVERTISE`, so it is a wire-behavior change; replies are unaffected (`src` still accumulates hop-by-hop, so the return route needs nothing new). Tracked as [#504](https://github.com/avatarsd-llc/libtracer/issues/504); this ADR covers only the local, byte-identical half.
