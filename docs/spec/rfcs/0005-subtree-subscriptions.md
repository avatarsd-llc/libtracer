<!--
SPDX-License-Identifier: CC-BY-4.0
SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
-->

# RFC 0005 — Subtree subscriptions: vertical bubbling, branch-write decomposition, write-creates

<!-- status: accepted -->

| Field | Value |
| ---- | ---- |
| **RFC** | 0005 |
| **Title** | Subtree subscriptions: vertical bubbling, branch-write decomposition, write-creates |
| **Status** | **accepted** (2026-07-03, maintainer-ratified design grill). **Amendment 1** (§D, 2026-08-15, [#1139](https://github.com/avatarsd-llc/libtracer/issues/1139)) narrows §D's creation MUST to the **local** arm: a **remote** `FWD{WRITE}` with no `:field` selector to an unresolved `dst` answers `tr::path::not_found` and creates nothing; creation from a peer goes through the [ADR-0059](../../adr/0059-creator-endpoint-creation-and-removal-are-writes-to-a-vertex.md) creator endpoint, where it is typed, catalogued and ACL-gated. The **local** host API keeps write-creating, and §B's decomposition still creates landing vertices beneath an already-resolved, already-gated target. §A bubbling, §B decomposition and §C's one-store invariant are untouched. **Amended by [RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md)** (accepted 2026-10-07): §D (creation refused by default, opt-in hook). |
| **Author(s)** | AvatarSD (maintainer) |
| **Created** | 2026-07-03 |
| **Comment window** | waived by the maintainer (solo-maintainer project, GOVERNANCE.md window dead ceremony) |
| **Tracking issue** | [#66](https://github.com/avatarsd-llc/libtracer/issues/66) |
| **Target spec version** | v1 (draft refinement — no released v1 yet, so no v2 needed) |

> **Partially superseded by [RFC-0008](0008-vertex-operations-assign-propagate.md) (2026-07-06, amended 2026-07-06b):** the per-subscriber, value-based `delivery_mode` / ON_CHANGE byte-diff delivery filter (§A) is removed; selective propagation is now **structural** (`assign` advances a per-vertex write sequence, `propagate` sweeps and flushes the pending vertices), not value-based. `delivery_mode` survives redefined as a value-agnostic **per-vertex** policy (`UNCONDITIONAL`/`IF_NEWER` default/`EXPLICIT`) governing whether an ancestor sweep includes a vertex. The subtree-subscription, vertical-bubbling, branch-write-decomposition, and write-creates semantics all stand — RFC-0008 restates bubbling in terms of `propagate` over the write-sequence selection.

> **§C/§E amended by [RFC-0016](0016-composed-branch-read.md) (2026-07-20):** the composed subtree-read this RFC deferred is now specified and accepted — a plain `READ` of a vertex with ≥ 1 registered child serves the **composed branch read**, the folded `POINT` tree of its registered subtree (landed stored TLVs verbatim), the read-side dual of the §B decomposition. §C's one-store invariant and cross-leaf atomicity non-promise stand unchanged and carry into RFC-0016.

> **§E `delivery_scope = SNAPSHOT` deferral struck (2026-08-21, [RFC-0025](0025-stream-class-values.md) §4.1.2 Amendment 3):** the last producer-side re-aggregation deferral is discharged — **by reframing it as a branch write**. `propagate` gains a FOLD emission mode emitting one branch-write frame per sweep in the RFC-0016 `POINT`-tree grammar, which is §Motivation-2's "one frame per subtree — decomposed at the terminus into per-leaf truth". §B's terminus slicing is unchanged, this RFC's retired-LIST ban stands (one frame per subtree, never a container across several), and §B's trailer-carrying-node rejection is not tripped because RFC-0025's Amendment 1 moved sample time into payload `TIME` children. See §E.

> **§E child-removal deferral struck (2026-08-12, [#937](https://github.com/avatarsd-llc/libtracer/issues/937)):** the last deferred point — child-removal delivery semantics — is ruled, not specified: **no removal-push surface exists, normatively.** The vertex-delete surface this deferral waited on landed as retirement ([RFC-0009](0009-vertex-removal-and-subscriber-eviction.md)), whose §B.5 requires that retirement deliver nothing and wake nothing; the ruling agrees with it. See §E for the full statement.

## Summary

Every subscription becomes a **subtree subscription**: a `SUBSCRIBER` edge on a
vertex V observes writes to V **and to every descendant of V** (a leaf
subscription is the trivial case). A write at a vertex therefore delivers to
subscribers at that vertex and at each of its ancestors — **vertical bubbling** —
carrying the **written TLV as-is** (the frame at the granularity the producer
chose), through the existing delivery machinery. Symmetrically in the write
direction, a **branch write** — a `POINT` (`0x07`) tree written to V —
**decomposes**: each value-carrying node lands at the corresponding descendant
vertex as a refcount **subview** of the written frame (address-shift-style
zero-copy slicing, no re-encoding), and each covered subscription point is
notified once with its slice. A write (including a decomposed one) targeting a
vertex that does not exist **creates it**, `mkdir -p` style, gated by the
existing `CREATE` ACL bit. Together these resolve
[#66](https://github.com/avatarsd-llc/libtracer/issues/66)'s structural-
observation ask and the batching story, with **no new wire verbs and no new type
codes** — the one wire-layout change is that `POINT` gains an optional `VALUE`
child (the vertex's own value).

## Motivation

1. **Structural observation (#66).** `io_layer`-style "notify on child
   appear / value change" maps onto "subscribe to the parent" only if the parent
   subscription actually sees descendant writes. Previously reference/02
   §composite subscription *described* this, but the semantics (what exactly is
   delivered, when, at what cost to non-subscribed writers) were unratified and
   unimplemented. This RFC pins them. A newly **appeared** child surfaces as its
   first write bubbling to the parent subscriber (and write-creates means
   appearance *is* the first write — after **amendment 1** a peer-originated
   appearance is a create through the ADR-0059 creator endpoint, which is itself
   a write and bubbles identically); a child's **value change** surfaces the
   same way. Child **removal** delivery was the one open point of #66 —
   explicitly out of scope here (there was no vertex-delete surface yet). It is
   no longer open: ruled 2026-08-12 by
   [#937](https://github.com/avatarsd-llc/libtracer/issues/937) — **no
   removal-push surface exists** (see §E).
2. **Batching without a wire container.** A producer that samples many leaves
   coherently needs a way to push them together. The branch write gives it one
   frame per subtree — decomposed at the terminus into per-leaf truth — while
   "several subtrees" is simply N self-contained frames in one `send(iov)`.
   There is **no wire batch container** (the retired-LIST lesson, ADR-0003).
3. **The producer owns cadence.** Rate caps, flush intervals, dirty tracking and
   timers are **explicitly not libtracer concerns**: the producer decides when
   and at what granularity to push (leaf, branch, several subtrees), and there
   is no per-subscriber QoS beyond the existing byte-agnostic delivery policy.
   Recording this boundary is part of this RFC's rationale.

## Proposed change

### A. Subtree subscription semantics (vertical bubbling)

- A subscription edge stored at vertex V (`:subscribers[]`, docs/reference/05
  §`0x04`) MUST observe writes to V and to any descendant of V.
- A write at vertex W MUST deliver to the subscribers of W and of each ancestor
  of W, **once per subscriber**, in addition to W's own fan-out.
- The delivered payload is the **written TLV as-is** — the exact frame the
  producer wrote, at the granularity it was written. No re-encoding, no
  path-tagging envelope. Local subscribers receive the same `view_t`/span they
  do today; remote subscribers receive it through the existing return-route
  `FWD{WRITE}` delivery path unchanged. Any provenance a consumer needs beyond
  this travels **in the data** (CONTEXT.md §SUBSCRIBER direction); wire-level
  concrete-path tagging for remote deliveries remains the separate, still-draft
  RFC-0003 proposal and is not changed by this RFC.
- The per-subscriber delivery policy (`delivery_mode`, ON_CHANGE byte-diff,
  `delivery_compact`, …) applies to bubbled deliveries exactly as to direct
  ones — the policy is evaluated at the subscriber's edge, producer-side.
- `await` is unchanged: it observes stores **at its own vertex** (the readiness
  plane of a single identity). Subtree observation is a subscription concern.

**Cost model (normative for the reference implementation, informative for
others).** The write path MUST stay near-free when nobody listens: the
implementation maintains per-vertex listener bookkeeping updated at
subscribe/unsubscribe time so a write performs the ancestor walk **only when a
subscriber exists at or above it**. The reference implementation stores on each
vertex (a) its own active-subscriber count and (b) an **ancestor-listener
count** — the number of active subscriber slots on strict ancestors —
maintained by a subtree walk at subscribe/unsubscribe (control-plane frequency)
and summed from the ancestor chain when a vertex is created (O(depth), so
vertices born under a live subscription are covered). The write hot path pays
exactly **one relaxed atomic load** when idle. This scheme was chosen over the
alternative (a boolean "listener-at-or-above" flag set by subscribe walking the
subtree) because a counter composes under multiple overlapping subscriptions
and unsubscribe without re-walking, and the creation-time sum covers
late-created descendants for free; both schemes walk the same subtree at
subscribe time. The walk-only-when-listening property is observable via
`graph_t::ancestor_walks()`.

### B. Branch write (`POINT` decomposition)

**Wire layout.** `POINT` (`0x07`, docs/reference/05 §`0x07`) gains one optional
child, immediately after the leading `NAME`:

```
POINT (PL=1) {
  NAME           vertex_name        ; required — the leaf segment (first child)
  VALUE          value              ; NEW, optional — the vertex's OWN value
  DESCRIPTION    description        ; optional (descriptor use)
  SETTINGS       default_settings   ; optional (descriptor use)
  SUBSCRIBER     sub_N…             ; zero or more (descriptor use)
  POINT          child_N…           ; zero or more, recursive
}
```

**Semantics.** A write whose payload TLV is a `POINT` is a **branch write**: the
written tree is rooted **at the target vertex** (the root `POINT`'s `NAME` MUST
equal the target's leaf segment — mismatch is `tr::path::invalid`), and it
DECOMPOSES:

- Each **value-carrying node** (a `POINT` carrying a `VALUE` child) MUST be
  stored at the corresponding descendant vertex — the vertex whose path is the
  target's path extended by the chain of `NAME`s — as a refcount-bumped
  **subview of the written frame** (zero copy; the ADR-0041/0042 small-payload
  one-copy rules at a remote terminus apply to the whole frame once, before
  decomposition, exactly as today).
- **Values are the truth at the vertices where they land; a branch is a view.**
  A node without a `VALUE` stores nothing (its vertex's stored value, if any,
  is untouched).
- A landing vertex that does not exist is **created** (§D).
- Each covered subscription point is notified **once**, with the smallest
  subview of the written frame covering every value landed at-or-below it: the
  `VALUE` slice for a leaf landing site, the node's whole `POINT` subtree for
  an interior node, and the written TLV as-is at the root and (via §A
  bubbling) above it.
- **Strictness.** In a branch write, a node's children MUST be exactly: the
  leading `NAME`, at most one `VALUE`, and zero or more `POINT` sub-branches;
  any other child type, a second `VALUE`, or any trailer-carrying node
  (`opt.TS/CR/CW/TF` set anywhere in the tree) is rejected with
  `tr::schema::type_mismatch` and nothing lands. (A stored slice is a subview —
  a trailer could not be sliced off without a copy; stored values are
  trailer-less at rest, ADR-0041 §4.) A branch carrying no `VALUE` anywhere is
  a valid no-op: nothing stored, nothing delivered.
- A `POINT` written to a HANDLER-role vertex is handed to its `on_write` as-is
  (the handler owns its own semantics); decomposition applies to the graph's
  stored-value plane.

Example — one frame updates two leaves and the parent observes the whole branch:

```{mermaid}
sequenceDiagram
    accTitle: Decomposing a written subtree
    accDescr: A producer writes a POINT tree to /s holding values for /s/t and the not-yet-existing /s/u. /s admits it, stores the VALUE-a slice at /s/t and creates /s/u to store VALUE-b without copying, then /s/t's subscriber gets its slice and /s's subscriber gets the written branch as-is, with the same frame bubbling to any ancestor subscriber.
    autonumber
    participant P as Producer
    participant S as /s (subscriber here)
    participant T as /s/t (subscriber here)
    participant U as /s/u (created on the fly)
    P->>S: write POINT{NAME s, POINT{NAME t, VALUE a}, POINT{NAME u, VALUE b}}
    Note over S: decompose — admission (ACL/create) first, then land
    S->>T: store subview VALUE a (refcount, zero copy)
    S->>U: write-creates /s/u, store subview VALUE b
    T-->>T: notify subscriber with its VALUE-a slice
    S-->>S: notify subscriber with the written branch TLV as-is
    Note over S: …and bubble the same frame to any ancestor subscriber
```

### C. Reads — one store per vertex; atomicity non-promise

- **Invariant:** ONE store per vertex — a write at any granularity lands in the
  same canonical last-known-value slot that reads serve. A read MUST return the
  **latest stored value**, which is **≥** (at least as new as) what any
  subscriber of that path last saw — never behind a notification, but
  legitimately newer (a later write may have landed since).
- **Cross-leaf atomicity is explicitly NOT promised.** Each leaf store is a
  consistent refcounted snapshot; the branch is **not a transaction**. In the
  reference implementation, branch **admission** (shape validation, creation
  gating, per-landing-vertex WRITE gating) is all-or-nothing — a denial rejects
  the whole branch with nothing landed — but **application** is per-leaf: a
  concurrent reader may observe some leaves updated before others, and a
  handler-role landing site may refuse its slice without un-landing the rest.
  Producers needing snapshot coherence use the existing coherent-sampling
  group identity (`(origin, ts)`, ADR-0019), not a transactional write.
- ~~`READ` of a vertex keeps its existing meaning: it returns **that vertex's**
  stored value only. This RFC does **not** add a composed subtree-read
  operation (a read that re-assembles a `POINT` tree from descendant stores) —
  the existing `read(<parent>:children[])` member enumeration and per-leaf
  reads cover the current need. A composed subtree-read is a possible
  follow-on RFC.~~ **⚠ Superseded by
  [RFC-0016](0016-composed-branch-read.md) (2026-07-20):** that follow-on
  landed — a plain `READ` of a vertex with ≥ 1 registered child now serves the
  **composed branch read** (the folded `POINT` tree of its registered subtree,
  landed stored TLVs verbatim); a leaf read still returns that vertex's stored
  value only, byte-identically. The invariant and the atomicity non-promise
  above stand unchanged and carry into RFC-0016.

### D. Write-creates (`mkdir -p`, CREATE-gated)

> **⚠ Amended by [RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §7
> (accepted 2026-10-07).** The creation MUST below, and Amendment 1's local/remote asymmetry,
> are withdrawn: a data write whose walk misses answers `tr::path::not_found` and creates
> nothing, whatever its origin (the local host API, a `FWD{WRITE}` terminus, or a branch
> write's landing site). Creation is opt-in app logic on the parent, a creation hook
> (RFC-0030 §7.2), gated by `CREATE` on that parent. The text of this section and of
> Amendment 1 is kept as the record.

- A **data write** (no `:field` selector) targeting a vertex that does not
  exist MUST create it — and every missing intermediate level — as
  stored-value vertices, then proceed as a normal write. This replaces the
  previous `tr::path::not_found` outcome for local `write(path)` and for the
  remote `FWD{WRITE}` terminus. **⚠ Narrowed by amendment 1 below (2026-08-15,
  [#1139](https://github.com/avatarsd-llc/libtracer/issues/1139)):** the MUST
  binds the **local** arm only. At the remote `FWD{WRITE}` terminus the
  pre-RFC-0005 `tr::path::not_found` **stands**, and a peer creates through the
  ADR-0059 creator endpoint instead.
- Creation is gated by the **existing `CREATE` access bit** (docs/reference/05
  §`0x0A`, ADR-0017/0020) evaluated on the **nearest existing ancestor**'s
  effective ACL — exactly the ACL every vertex of the missing chain would
  inherit. Denial is `tr::access::denied` (`PermissionDenied`), and nothing is
  created. With no existing ancestor at all, creation is open (the
  ACL-presence opt-in). As with `mkdir -p`, intermediates created during a
  branch write's admission may persist even if the write is subsequently
  denied at a deeper gate.
- **`:field` writes do not create** (there is no vertex whose control surface
  they could address), and `read`/`await` of a nonexistent vertex keep
  `tr::path::not_found`. Subscribing to a not-yet-existing vertex is therefore
  still an error; pre-create it with a data write (or `:children[]`) first.

**Amendment 1 ([#1139](https://github.com/avatarsd-llc/libtracer/issues/1139), 2026-08-15) — the
REMOTE arm of §D is withdrawn: a peer's fieldless `FWD{WRITE}` to an unresolved `dst` answers
`tr::path::not_found` and creates nothing.** Maintainer ruling on
[#1139](https://github.com/avatarsd-llc/libtracer/issues/1139) (option A, 2026-08-12, with the
local-overload sub-question ruled the same day). **Instrument: amendment**, not erratum —
`GOVERNANCE.md` §"Errata, amendments, and the comment window" reserves "a behaviour a conforming
peer could observe" for an amendment, and this changes a `MUST` and the reply a peer gets. Comment
window waived by default while solo-maintained, invoked here as waived
(`docs/implementations.md:13` still reads `_(none yet)_`, so the waiver's revert trigger has not
fired). The normative content, in full:

- **The remote rule.** A `FWD{WRITE}` with **no `:field` selector** whose `dst` resolves to no
  vertex at the terminus MUST answer `tr::path::not_found` (`0x0020`) and MUST NOT create the
  target or any intermediate level. This is the same answer `read`, `await` and a `:field` write
  already give, so the terminus now has **one** miss answer rather than one per op class. The
  caller backs off and retries until whatever owns that structure establishes it — `not_found`'s
  disposition is permanent-for-this-address, and that is the honest report: the address does not
  exist and this peer is not the party who may bring it into being.
- **The local rule is unchanged, deliberately.** `graph_t::write(path, value)` and the rest of the
  in-process host API keep write-creating, `mkdir -p` and all, under the §D CREATE gate as
  written. The in-process caller is the node's **own** trusted code and owns its graph's
  structure; creation authority is *local-or-governed-channel*. **The asymmetry is the ruling, not
  an oversight left inside it** — two write paths with different creation semantics is normally a
  trap, and it is admitted here because the two paths differ in exactly the property that
  matters: one caller is the owner, the other is a peer.
- **§B decomposition still creates, and needs no carve-out to.** A branch write lands values at
  descendants of a `dst` that **resolved** — so the creation gate has a real nearest existing
  ancestor (the target itself, already WRITE-gated by admission), the depth is bounded by the
  `POINT` nesting of a frame the peer already had to fit and pay for, and the catalog-free column
  is the only one left. That is a governed create, not the ungoverned one this amendment removes.
- **Creation from a peer has a channel, and had one before this amendment.** ADR-0059 (accepted
  2026-07-17) makes creation and removal **writes to a creator endpoint vertex**: device-known
  types only, ACL-gated, the catalog declared per vertex — so the permission is per-vertex and the
  logic behind it polymorphic by construction. [RFC-0013](0013-creatable-child-type-catalog.md) §7
  already stated the split in as many words ("a plain **data** write still creates stored-value
  vertices `mkdir -p`-style **without consulting any catalog**"). Relative to that channel, remote
  write-create contributed only: no catalog, an untyped `STORED_VALUE`, **no ACL at all when the
  graph holds no ancestor above the address**, no count bound, no depth bound, and allocations
  drawn from the global heap rather than the node's injected source. Every column it won is a
  column nobody asked to win.
- **§1's appearance mechanism survives intact.** "A newly appeared child surfaces as its first
  write bubbling to the parent subscriber (and write-creates means appearance *is* the first
  write)" is what made this arm look load-bearing. It is not, because **a create through the
  creator endpoint IS a write to a vertex** and bubbles to the parent subscriber exactly as
  before. Only the *origin* of an appearance moves — from "any peer writing any address" to "a
  create the device's own catalog admitted". Nothing about §A changes.
- **Compatibility.** Newly-erroring space, not newly-defined space: the §D remote behaviour
  reverts to the `tr::path::not_found` that preceded RFC-0005, inside the same unreleased v1
  draft. `docs/implementations.md:13` reads `_(none yet)_`, so no registered implementation
  depends on it. A peer that relied on write-create to materialize its own address must move to
  the creator endpoint. **No conformance vector changes**: the v1 vectors are decode/encode byte
  vectors, and no vector encodes a terminus's answer to an unresolved-`dst` WRITE.
- **The allocator bypass is closed on the same PR, and would have been either way.** §D's
  creation path drew its per-level scratch and its per-level key copy from the **global heap**,
  bypassing the graph's injected `block_source_t` — [#873](https://github.com/avatarsd-llc/libtracer/issues/873)'s
  bypass, on the one path a remote peer could drive. Those temporaries are now gone entirely
  (the level walk stores nothing and the registration takes borrowed bytes) — a stronger bound
  than routing them to an injected source, since they were the part that scaled with the key's
  DEPTH, which is the peer's choice. The path still serves the local and §B arms that remain.
  (The `vertex_t` objects themselves stay heap-allocated; that is #873's wider arena question,
  not this amendment's.)

### E. Explicitly out of scope (recorded rationale)

**Not libtracer's, by design:** rate caps, flush intervals, dirty tracking,
timers — the producer owns cadence and explicitly pushes (a leaf, a branch, or
several subtrees; batching is N self-contained frames in one `send(iov)`, never
a wire batch container). No per-subscriber QoS beyond the existing
byte-agnostic delivery policy. **Deferred:** ~~child-removal delivery semantics
(#66's remaining open point — tied to a future vertex-delete surface)~~ (ruled
2026-08-12 by [#937](https://github.com/avatarsd-llc/libtracer/issues/937) — no
longer deferred: **no removal-push surface exists, normatively.** The
vertex-delete surface landed as retirement, and
[RFC-0009](0009-vertex-removal-and-subscriber-eviction.md) §B.5 requires that
retirement deliver nothing and wake nothing — no tombstone delta, no
`STATUS=ERROR(NOT_FOUND)` at the removed child's path, no pushed snapshot diff.
A subscriber learns that a child is gone only by re-reading: enumerating
`:children[]`, or diffing a composed branch read
([RFC-0016](0016-composed-branch-read.md)). Revisited only when a real consumer
— the [#58](https://github.com/avatarsd-llc/libtracer/issues/58) reconciler, or
the SPA — demonstrates the need, and because §B.5 forbids the mechanism, any
future push surface is a new amendment, not a reopening of this deferral);
wire-level concrete-path tagging of remote deliveries (RFC-0003, draft);
~~`delivery_scope = SNAPSHOT` producer-side re-aggregation~~ (the aggregate remains
available as a read — since 2026-07-20 the **composed branch read** of
[RFC-0016](0016-composed-branch-read.md); the default delivery is still the written
TLV as-is) — **no longer deferred as of 2026-08-21**:
[RFC-0025](0025-stream-class-values.md) §4.1.2 (Amendment 3) un-defers it by
**reframing it as a branch write** — `propagate` gains a FOLD emission mode emitting
**one branch-write frame per sweep** in the RFC-0016 `POINT`-tree grammar, which is
exactly the "one frame per subtree — decomposed at the terminus into per-leaf truth"
of §Motivation-2 above. §B's terminus slicing is unchanged, the retired-LIST ban of
this section stands (one frame per subtree, never a container across several), and the
fold is encodable as a branch write precisely because RFC-0025's Amendment 1 moved
sample time out of the trailer into payload `TIME` children, so §B's
trailer-carrying-node rejection is not tripped; ~~a composed subtree-read op (§C)~~
(specified and accepted 2026-07-20 as RFC-0016 — no longer deferred).

### Files this RFC edits

- `docs/reference/05-protocol-tlvs.md` — §`0x04` SUBSCRIBER (subtree
  semantics + bubbling), §`0x07` POINT (the `VALUE` child + branch-write
  decomposition).
- `docs/reference/02-graph-model.md` — §write semantics (write-creates, the
  one-store invariant, the atomicity non-promise), §observing structural
  change (aligned to bubbling).
- `CONTEXT.md` — glossary entries: *subtree subscription / vertical bubbling*,
  *branch write / decomposition*, *write-creates*; the composite-subscription
  entry updated to the ratified delivery semantics.
- `cpp/core/` reference implementation + `cpp/core/CHANGELOG.md`.

## Compatibility

- **No existing conformance vector changes.** The `POINT` `VALUE` child is
  optional and NAME-position compatible (older descriptor consumers skip
  unknown/extra children by type, per §`0x07`'s existing child-typing rule);
  the codec already parses it generically. New behavior occupies previously-
  erroring space: writes that returned `tr::path::not_found` now create, and
  `POINT` payloads that stored opaquely now decompose — both are v1-draft
  refinements ratified before any release froze the old behavior. (**Amendment 1**
  gives the first half back on the remote arm: a peer's fieldless `FWD{WRITE}` to
  an unresolved `dst` returns to `tr::path::not_found`, inside the same unreleased
  v1 draft and with no registered implementation to migrate.)
- New vectors MAY be added under `tlv-types/` for POINT-with-VALUE (additive;
  adding a vector is not a spec change per spec §4).
- Implementations migrate by (1) bubbling writes to ancestor subscribers,
  (2) decomposing `POINT` writes, (3) creating on data-write miss. A node that
  has not migrated interoperates for all previously-valid traffic; it differs
  only in the newly-defined cases.

## Alternatives considered

- **A `:children_changed` facet / structural-event TLV** — rejected in #66
  triage already: it would duplicate what subscribe-to-the-parent delivers.
- **Per-leaf SUBSCRIBER edges for subtree coverage** — rejected: O(subtree)
  edges, and misses late-created children; the composite subscription with
  bubbling is one edge and covers write-created descendants by construction.
- **Delivering ancestors a re-encoded delta tagged with the concrete path** —
  rejected for this RFC: it re-encodes on the hot path and invents delivery
  metadata; the written-TLV-as-is rule keeps delivery zero-copy
  (scatter-gather/refcount of the written frame) and leaves wire path-tagging
  to RFC-0003 where remote interop actually needs it.
- **A wire batch container for coherent multi-leaf pushes** — rejected
  (ADR-0003 retired LIST): the branch write already *is* the container with
  semantics (a `POINT` tree), and multi-subtree batching is N frames in one
  `send(iov)`.
- **A boolean listener flag instead of counters** — see §A cost model.
- **Transactional branch application** — rejected: cross-leaf atomicity would
  require a global or subtree-wide lock across stores and handler dispatch,
  violating the lock-free LKV hot path (ADR-0015) for a guarantee coherent
  sampling already provides at the data level.

## Discussion

The 14-day comment window is waived by the maintainer for this RFC (the
standing solo-maintainer ruling also recorded on RFC-0002); the design was
ratified in the 2026-07-03 maintainer grilling session and is recorded here
with its rationale. Sustained objections: none.
