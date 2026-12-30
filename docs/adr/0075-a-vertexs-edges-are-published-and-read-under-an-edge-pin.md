# A vertex's edges are published, and the fan-out reads them under an edge pin

<!-- status: accepted -->

Status: **ACCEPTED (2026-08-03).** Implements the fan-1 half of [#635](https://github.com/avatarsd-llc/libtracer/issues/635) — the half [PR #708](https://github.com/avatarsd-llc/libtracer/pull/708) left open when it closed the fan-0 half with the `own_subs_ordered() == 0` gate. Corrects [ADR-0064](0064-lkv-publish-is-waiterless-and-the-slot-becomes-lock-free.md)'s "the `snapshot_edges` lock is free where it sits", which was measured at one thread. Answers the reclamation question [ADR-0072](0072-one-reclamation-domain-graph-owned-and-backend-injected.md)'s supersession explicitly left open for this issue, **without** rebuilding the generalized domain that supersession rejected. No wire change; a `cpp/core/CHANGELOG.md` note covers `vertex_t::add_edge`'s new failure answer.

## Context

`graph_t::fan_out` reaches `vertex_t::snapshot_edges`, which copied the vertex's slot table out under the **stripe** mutex — a lock a whole SET of vertices share, because [#361](https://github.com/avatarsd-llc/libtracer/issues/361) §2 deleted the per-vertex mutex to get the blocking primitives off the MCU's RAM budget. Two vertices with nothing in common but a hash collision therefore serialized their publishes against each other.

#708 closed the idle case: a vertex nobody subscribes to now returns before touching the lock. It could not close fan-1, where the gate cannot fire, and that is the case the measurement is worst in. On a 24-core host, T threads writing T *distinct* vertices deliberately chosen to collide on one stripe, fan-1:

| T | writes/s | vs. the same write on distinct stripes |
| ---: | ---: | ---: |
| 4 | 8.30 M | |
| 8 | 4.83 M | |
| 24 | 4.59 M | **×16.6 slower** |

Note the direction. This is not "fails to scale" — aggregate throughput *falls* as threads are added past four. The premise that makes it live is the one #551/#576/#635 each record: [RFC-0014](../spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md) made connection create/remove a runtime, wire-driven operation, and the net plane forwards on multiple threads. Writers no longer arrive one at a time.

Every candidate direction reduces to the same question: if the fan-out stops holding a lock while it reads the edges, **what frees the edge list a control-plane verb displaces?** ADR-0072 answered that question once, generally, and was refuted on numbers — three reproducer-caught defects and an irreducible `seq_cst` fence on the *value-seam read path* measured at +19 %/+29 %. Its supersession is explicit that #635 keeps the question and needs its own answer.

## Decision

**A per-vertex published, immutable-after-publish edge array, read under a bounded per-participant EDGE PIN whose scope is the copy-out and nothing else, reclaimed by a retire list scanned on the control-plane mutation path.** One implementation for both targets.

- **Storage.** A vertex's `std::vector<subscriber_t> subs_` becomes `std::atomic<edge_block_t*> edges_`, null until the vertex is first subscribed to. The block owns the `:subscribers[]` slot table exactly as before — index-stable per [RFC-0009](../spec/rfcs/0009-vertex-removal-and-subscriber-eviction.md) §D.2, mutated only under the stripe lock — plus the published array that is the slot table's dispatch-side projection, and the retire list of arrays displaced from it.
- **Read.** After #708's zero-count gate, the publisher claims its thread's pin cell, announces the published array with a `seq_cst` store, re-reads and re-validates, copies the active dispatch views into the existing inline/TLS buffers, and **releases the pin before the caller's first `dispatch_edge`**. The pin is non-nestable by construction (one cell per thread), and `pin_t`'s constructor asserts the cell is empty — so a re-entrant subscriber callback (a nested wide fan-out, a bubbling ancestor delivery) that found the pin still held would abort in every debug build and in both sanitizer legs.
- **Mutate.** Writer-vs-writer stays serialized by the **existing stripe mutex**, which is kept: the mutex leaves the *publish* path, not the control plane. Under the lock the new array is built and swapped in; the displaced one is pushed onto the retire list and scanned **after the lock is released, on the mutator's own thread**. The scan **never waits** — an array some participant still announces stays parked until the next mutation's scan or the block's teardown flush.
- **Liveness is one monotone bit per published entry.** An unsubscribe flips it and is therefore allocation-free and infallible; the compacting republish that actually releases the dropped entry's refcount clones may soft-fail on OOM without ever leaving the publisher delivering to an edge the caller has torn down.
- **Exhaustion.** A thread that cannot claim a cell (`kEdgePinSlots` in `config.hpp`, per-target through the existing template + drift gate) copies the *current* array under the stripe mutex — safe because displacing an array requires that same lock. Correctness never depends on the constant; only scaling does.
- **Allocation failure.** Publishing a new array is the one allocation an append makes. On refusal `add_edge` rolls the slot back and answers `kNoSlot`, and `graph_t::subscribe` gives its speculative listener bump back and reports `BACKPRESSURE` — the injected-resource status, per the #477 nothrow doctrine.

### Why a pin is admissible here when ADR-0072 said fan-out could not hold one

Because of one code fact the supersession's general argument did not price per site: `snapshot_edges` **already copies out** — an `edge_view_t` owns its strings and refcount clones — and `fan_out` already dispatches **outside** the vertex lock. The window a pin has to cover is therefore the copy loop alone: bounded, no I/O, and provably not re-entrant, because the pin is released before the first callback. That is not the "holds a block across an unbounded, re-entrant, I/O-doing scope" the supersession attributes to fan-out.

The three #750 defects are structurally absent, not merely avoided. Readers never wait, so no mutual-wait cycle can form. The free runs on the mutator's thread outside every lock. And a published edge array owns **only library types** — `subscriber_t::callback_ctx` is caller-owned and never destroyed by us — so no embedder destructor can execute inside this machinery, which is the entire round-2/round-3 defect class.

### Measured

All arms per the #807 protocol: ≥11 interleaved A/B pairs, medians and full ranges, a claim accepted only on **disjoint** distributions. 24-core host.

| arm | T | base median | candidate median | | |
| --- | ---: | ---: | ---: | ---: | --- |
| `stripe1-fan1` | 4 | 7.56 M/s | 33.98 M/s | ×4.50 | disjoint |
| `stripe1-fan1` | 8 | 4.65 M/s | 44.74 M/s | ×9.61 | disjoint |
| `stripe1-fan1` | 16 | 4.33 M/s | 71.67 M/s | ×16.57 | disjoint |
| `stripe1-fan1` | 24 | 4.63 M/s | 86.04 M/s | ×18.58 | disjoint |
| `stripe1-fan1` (pinned) | 1 | 10.65 M/s | 11.96 M/s | ×1.12 | disjoint |

The published entry carries the HOT dispatch fields only, with the wire/gate half out of line
behind a pointer, for the reason #380 §3 gave `subscriber_t` the same split — and it is not
decoration. An entry that inlined those four members was 136 B against `subscriber_t`'s 72, and
the fan-out copy loop STREAMS the array: at fan-out 1024 that cost **+23 % on the publish**, a
regression the CI perf gate reproduced in 4/4 interleaved pairs. Split out, the entry is 48 B —
narrower than the slot it projects — and the local edge's copy is the two-pointer,
one-refcount-clone work `try_edge_view_of` always did.

Aggregate throughput is monotonically non-decreasing from T=4 to T=24 — the negative-scaling headline is gone — and T=24 reaches the deletion ceiling the issue measured (78.7 M/s) on this host. The single-threaded arm, pinned, is *faster*: ADR-0064's own argument is that this path is serializing-op-count bound, and a `seq_cst` store to the reader's own cache-line-isolated cell plus a release clear is fewer serializing operations than a mutex lock/unlock pair. That is also why a refcounted published array was rejected instead: its refcount RMW lands on a line every reader of the vertex shares.

The distinct-stripe control (`spread-fan1`) stays at unity across every T, which is what attributes the gain to the stripe. The `hot1` arms are excluded from acceptance and rejection alike, but not for the reason first recorded here. `hot1-fan1` is genuinely bistable ([#464](https://github.com/avatarsd-llc/libtracer/issues/464)) — the same two binaries, twenty minutes apart on one host, gave ×0.922 (disjoint worse) and ×0.949 (overlapping) on aggregate throughput. **`hot1-fan0` is not bistable; it moves deterministically with `sizeof(vertex_t)`.** An independent verify measured the mechanism: holding the code identical and padding the candidate back up, the arm reads 2.73 M/s at 96 B, 2.71 M/s at 104 B and 7.95 M/s at 112 B (T=8, 13 interleaved rounds). glibc rounds both a 96 B and a 104 B request into the same 112 B chunk and a 112 B request into the 128 B chunk, so the measurement groups on the allocator's **chunk class**, not on the byte count. At equal `sizeof` the movement disappears (×0.96, overlapping) — and *that* is what clears the arm. It is true that `fan_out` returns on the #708 gate (`graph.cpp:945`) before reaching one instruction of this change, but that fact alone never cleared it: this change moves every vertex's size and therefore its allocation class, which is a channel no instruction-level argument covers. Two limits on the clearing, stated rather than buried: the ablation was run at T=8 only, so the same result at T=16/24 is inferred, not measured; and the ×1.26 recorded for this arm in the implementing session, against ×0.33 in two later 13-sample runs, is unexplained.

**rv32** (`-Os`, real `cpp/core/src/graph.cpp`, GCC 15.2, single-core profile): `sizeof(vertex_t)` **80 → 72 B**, so the 32-bit ceiling that had zero headroom now has eight bytes; the TU's `.bss`+`.sbss` grows 304 → 560 B (the 32-cell pin registry, always emitted); `.text` grows 51,230 → 52,960 B. The heap moves the other way for a *subscribed* vertex: the block (20 B) plus one published array (8 B + 84 B per slot) is new resident memory that the old design built on the stack per publish instead.

## Alternatives rejected

- **The generalized reclamation domain (ADR-0072 §1–§3, PR #750).** Rejected by record and honoured here: three rounds, three reproducer-caught defects, and a measured latency regression on a shipped read path — which is a REJECT, never a trade. This design reuses the announce/scan **protocol shape** on one site's publish path, adds nothing to any read path, registers no tenants and erases no types beyond a `const void*` announcement.
- **`graph_t::collect()` as this tenant's reclaimer.** Its contract — call it where no lock-free reader holds one — is unsatisfiable here: at tens of millions of writes per second across 24 threads there is no nameable moment when no thread is mid-copy, and `collect()` does not wait. Extending it with a wait rebuilds the scan inside the seam mechanism the supersession forbids citing as precedent for this tenant.
- **A seqlock / version-validated optimistic read.** The snapshot must produce *owning* copies. A refcount increment performed on a control block freed between copy and validation is a use-after-free validation cannot undo; `memcpy`-then-validate has the same window at the bump. Safe only with deferred reclamation underneath — at which point it is this design plus a retry loop for nothing.
- **A refcounted published array (`atomic<shared_ptr<edge_array>>`).** Two disqualifiers: libstdc++'s `atomic<shared_ptr>` is spin-locked (ADR-0064 §2), and every delivery would pay a refcount RMW on a line all readers of that vertex share — the exact term ADR-0064's consequences show inverting on the true-sharing shape.
- **A per-vertex mutex.** Reintroduces the per-vertex blocking-primitive RAM #361 §2 deleted (a pthread mutex is 40 B against a 120 B vertex budget) and still serializes publish-vs-publish on one vertex.
- **`std::shared_mutex` on the stripe** (ADR-0064's measured deferral). Caps at ×2.85 at T=24 against a ×16.6 ceiling, regresses the true-sharing arm, and drags `await` onto `condition_variable_any`. Its own text anticipated being superseded by exactly this design.
- **Epoch-based reclamation instead of the pin.** Same machinery class with a worse-stated bound — parked memory scales with write rate × read-region length rather than hazard's constant-per-slot. [ADR-0069](0069-lkv-slot-is-a-compile-time-policy-hazard-reclamation.md) §2 already made this choice on a latency tie with RAM deciding; nothing about this tenant flips it.
- **Raising `kVertexLockStripes` on the host.** A probability reduction, not a fix: birthday collisions remain certain at scale, and a constant that looks like a fix invites closing the issue against it.
- **Accept and document it as a contention-only cost.** Contradicts the latency design centre — the many-core host is first-class, and it is the shape Zenoh-class comparisons are judged on.
- **A per-target policy split as the first move** (host binds the array, MCU keeps the mutex). Kept as the **pre-registered contingency** if a target's gate fails, not taken as the first move: it violates delete-don't-shrink (a knob preserving the residual mutex path before measurement forces it) and doubles the tested surface. The wait-free design is MCU-correct by construction — no spins, no priority inversion, so [ADR-0064](0064-lkv-publish-is-waiterless-and-the-slot-becomes-lock-free.md)'s single-core FreeRTOS hazard cannot arise — so the split must be earned by a failed gate.

## Consequences

- The mutex leaves the publish path outright. There is no knob keeping the old path alive on either target; the contingency above is a design to fall back to, not code sitting behind a flag.
- The cost moves to subscribe/unsubscribe, which is control-plane by nature and the correct place to pay it. A mutation now rebuilds and publishes an array rather than editing a vector in place.
- `vertex_t::add_edge` can refuse. Callers must not count a listener against `kNoSlot`; `graph_t::subscribe` is the one in-tree caller and reports `BACKPRESSURE`.
- **The graph must outlive the threads that published through it.** This is the same contract ADR-0069 §6 states for the LKV domain, and `edge_block_t`'s teardown flush is where it is stated for edge arrays. A thread still inside `snapshot_edges` when its vertex is destroyed is a use-after-free with or without this mechanism.
- Parked memory is bounded by the arrays displaced while some reader is mid-copy — a control-plane rate times a sub-microsecond window — and is flushed at teardown. It is never leaked and never waited on.
- `kEdgePinSlots` is always emitted, unlike `kHazardReaderSlots`: the publish path is not a policy binding. A single-core target sets `kCacheLineBytes` to 0 and the registry collapses to 8 bytes per cell.

## Amendment (2026-10-10): the published array holds the dispatch fields ([#1622](https://github.com/avatarsd-llc/libtracer/issues/1622))

The Storage bullet called the published array the slot table's "dispatch-side projection", and the slot table kept whole `subscriber_t` records, so every edge's callback pair, target key, binding and cold-half share were stored twice. The published array is now the only copy of those fields. The slot table keeps the cold remainder (`subscriber_slot_t`: the retained SUBSCRIBER view, the delivery policy, the occupied flag), and a republish rebuilds the array from the one it displaces. Nothing in the Read, Mutate or reclamation decisions changes: the entry width, the copy loop, the pin and the retire list are as above.

The two tables stay consistent because the verbs that bring a new edge publish it or change nothing. `add_edge` already rolled back on a refused array; a `:subscribers[N]` replace whose array is refused now also changes nothing and answers `BACKPRESSURE`. Before, it stopped the old edge and left the new one undelivered while answering success. An unsubscribe still flips the liveness bit and cannot fail; its dead entry waits in the array for the next successful republish.

**Note (2026-11-10, [#2673](https://github.com/avatarsd-llc/libtracer/issues/2673)): the own-subscriber count lives in the edge block.** `vertex_t::own_subs_` moved into `edge_block_t`, which exists only once a vertex was subscribed to, so the #708 zero-subscriber gate now reads the block pointer first and the count second. The Dekker pairing against ADR-0049's latch is unchanged in substance and is restated on the pointer: the subscriber stores `edges_` under `kDeliverySkipOrder` before it raises the count, and the publisher loads `edges_` under the same order, so a publisher that reads null is in the same total order as one that reads a zero count. `graph_t::admit_subscriber` reserves the block before the count is raised, refusing `BACKPRESSURE` when the table source cannot fund it. The block is still never displaced. `sizeof(vertex_t)` drops 44 → 40 B on rv32 and 72 → 64 B on x86-64; the block grows 24 → 28 B and 48 → 56 B, so a subscribed vertex costs the same and an edgeless one 4 B (rv32) less.

**Note (2026-11-19, [#2737](https://github.com/avatarsd-llc/libtracer/issues/2737)): the published array is the slot table.** This supersedes the Storage bullet's "the block owns the `:subscribers[]` slot table" and the #1622 note's `subscriber_slot_t`. The slot table is deleted. Its delivery-policy word was never read, its retained SUBSCRIBER view moved into a tail of the published array after the entries (`edge_pub_t::views()`), and its occupied flag became `pub_edge_t::cleared`, which rides the entry's padding. The block keeps the table's length, `edge_block_t::slot_count`, so `:subscribers[N]` indices stay stable per RFC-0009 §D.2, and a cleared slot below the length is still one an indexed write fills. The entry width, the copy loop, the pin and the retire list are unchanged: the views are read and written only under the stripe lock, never by a pinned reader. The table's first growth alone drew 8 slots, 256 B on x86-64. A vertex's first in-process subscriber now costs 128 B in 2 blocks instead of 400 B in 3, and a remote subscription costs 238 B in 3 blocks instead of 542 B in 5, measured at the default slab classes. The second figure includes the cold half's caller, which now rides the cold half's own block.

**Note (2026-12-24, [#3281](https://github.com/avatarsd-llc/libtracer/issues/3281)): the pin has a
second site, on the gated read path.** `vertex_t::with_effective_aces` pins the published
effective-ACE merge (`acl_merge_t`) across the ADR-0050 `eval` alone, so a gated read, write or
fan-in delivery whose cached merge is current takes no stripe lock. Its scope meets this ADR's
admissibility test as the copy-out does: `eval` is pure (no lock, clock or graph call), bounded, and
never nested, because no edge copy-out runs inside it and the pin is released before the edge site
or a rebuild can run. A rebuild frees the merge it displaces once no cell announces it
(`acl_merge_t::sweep`, a scan after the bearer's stripe lock is released), and a merge pinned
through its displacement is freed by the next gate or rebuild on that vertex. The per-operation cost
is one announcing store and one validating load in place of the stripe mutex's lock and unlock. The
first host bench priced the `seq_cst` announce (an `xchg` on x86-64) at about 10 ns, a 12 to 13 %
regression on the uncontended gated read, which is the cost class this ADR's Alternatives section
names as ADR-0072's read-path regression. So where the process has `membarrier` on more than one
core, and the build is not ThreadSanitizer (`detail_ep::kGateAsym`), the gate announces with a plain
store and a compiler barrier, and the reclaimer issues one `membarrier` per displaced merge before
its scan: the asymmetric fence QSBR already offers (`qsbr.hpp` §qsbr_asym), moved here to the side
that runs at control-plane rate. Without `membarrier` the announce stays `seq_cst`; on one hart it
is compiler-ordered. The edge site keeps its `seq_cst` announce. The host and ESP32-C6 benches on
#3281 price the result. The Decision text above is unchanged: its "adds nothing to any read path"
describes the first site.

**Note (2026-12-30, [#2675](https://github.com/avatarsd-llc/libtracer/issues/2675)): the edge block
and the extension block hang off one pointer.** `vertex_t::cold_` replaces `edges_` and `ext_`. It
points at the block drawn last, with that block's kind in the low address bit, and a block drawn
second holds the first where it would hold its source (`cold_block_t`), which both share. No block
grows, so `sizeof(vertex_t)` drops 40 → 36 B on rv32 and 64 → 56 B on x86-64 for every vertex,
subscribed or not. The Storage decision holds: each block is drawn once and never displaced, so the
word only ever gains one. The delivery-skip pairing moves to `cold_`: the subscriber publishes the
block under `kDeliverySkipOrder` before it raises the count, and a publisher that finds no edge
block read the word before that store in the same total order. A fan-out reads the word once, not
twice, and pays one bit test, plus one dependent load when the extension block is the newer.
