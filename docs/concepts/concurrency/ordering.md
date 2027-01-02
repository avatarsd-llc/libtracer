# Ordering

## In one paragraph

What one vertex promises is narrow and exact. A reader sees the whole previous value or the whole
new one, never a mix. A value it holds stays valid however often the vertex is written after. Every
assign reaches the vertex's subscribers, an `await` among them, and the deliveries one thread
issues reach each subscriber in the order that thread assigned them; two threads writing one
vertex may overtake each other. Across vertices nothing is promised: two threads writing two
vertices may be seen in either order, and a registration racing an operation on the same address
may go either way. A caller that needs an order across vertices builds it, by writing one vertex,
or by putting a sequence number of its own in the value.

## The picture

```{mermaid}
:caption: "Legend: purple = application, green = vertex."
flowchart LR
    accTitle: Order per delivering thread, none across vertices
    accDescr: Writer one assigns value a then value b to vertex x, and x's subscriber receives a then b, because both deliveries run on writer one's thread. Writer two assigns c to vertex y at about the same time; nothing orders c against a or b.
    W1([writer 1]):::app -->|"assign a, then b"| X("vertex x"):::vertex
    X -->|"a, then b"| S("subscriber of x"):::vertex
    W2([writer 2]):::app -->|"assign c"| Y("vertex y"):::vertex
    Y -.->|"no order against a or b"| S
```

## When you need it

When a reader seems to see a stale value, when a subscriber receives two writes out of order,
or when two values written together must be read together.

## How it works

**A write is atomic for its vertex.** A vertex holds one value, a rope of views. A write swaps
the whole rope; a reader observes one rope or the other.

**A held value stays valid.** A read hands back a refcounted handle. A later write replaces the
vertex's value, not the one the reader holds; the refcount, adjusted with at least acquire and
release ordering, frees it when the last holder lets go. Holding a value is itself a write to
its refcount, so many threads holding one hot value contend on its cache line.

**An assign ends an `await`.** An `await` is a one-shot subscription (RFC-0030 §10.4): the
first write delivered to it after it is installed ends it, and the clear that removes its entry
is the claim, so of two racing writes exactly one delivers. A vertex keeps no waiter list, no
condition variable and no counter of its writes.

**Per subscriber, per delivering thread.** Delivery runs on the writer's thread after its store,
with no lock spanning the two, so one thread's assigns reach each subscriber in that thread's
order. Deliveries from two threads are not ordered against each other: a second writer, or a
`propagate` racing a write, may deliver a later value before an earlier one. A subscriber that
needs one order takes its writes from one thread.

**Across vertices, nothing.** The order of concurrent writes to different vertices is left open.
To publish two values that must be read together, write them as one value, a branch write or a
batch, to one vertex.

**Registration races.** A read that races the registration of its own address may resolve or answer
`NOT_FOUND` (`PATH_NOT_FOUND` on the wire). Order the two in the application if it matters.

## Cost

### Wire bytes

None. Ordering here is a property of one node.

### Allocations

None. The waiter list hangs off the vertex's lock stripe; the refcount lives in the value's
block.

### Latency

A write with no waiter on its stripe pays one load to know it, and no lock. Copying a shared handle
at 24 threads cost 32.5 ns per operation on the Ryzen AI 9 HX PRO 375 host of reference 15 §3 (12
cores, 24 threads), against 0.10 ns for a read of a word nobody writes: an owning read of a hot
value is a write.

### Flash and RAM per target

| Target | Ordering state |
| --- | --- |
| NARROW | none per vertex; the waiter count is per lock stripe |
| MID | same |
| WIDE | same |

## What the library does not do

- It does not order writes to different vertices.
- It does not order deliveries from two threads to one subscriber.
- It does not order a registration against an operation on the same address.
- It does not diff values: an assign of the same bytes is still an assign.

## Pitfalls

- **Symptom:** a reader pairs a new `x` with an old `y`. **Cause:** they are two vertices.
  **Fix:** write them as one value.
- **Symptom:** a subscriber sees an older value after a newer one. **Cause:** two threads write
  the vertex, or a `propagate` races a write. **Fix:** write it from one thread, or put a sequence
  number of the application's own in the value.
- **Symptom:** threads reading one value get slower as threads are added. **Cause:** every
  owning read writes the refcount. **Fix:** shard the value, or read it once per batch of work.

## Where the rules live

**Normative source:** [v1 §1](../../spec/v1.md#1-scope). The protocol defines what one operation
does; what concurrent ones may observe is not normative.

**Exercised by:** `await_wake_test`, `await_test`, `writer_order_race_test`, `seq_latch_test`,
`stream_admit_one_lock_test`, `lkv_slot_test`, `lkv_slot_inversion_test`.

[Reference 15 §2.1](../../reference/15-concurrency-and-scaling.md#21-obligations) derives the
obligations, and [§2.3](../../reference/15-concurrency-and-scaling.md#23-where-the-protocol-is-silent-and-arguably-should-not-be)
names the registration race; `bench_contention` and `bench_lkv_slot` measure the costs.

No conformance vector covers ordering. A two-frame vector, two `FWD{WRITE}` to one vertex and
the subscriber's deliveries in assign order, would.

## History

:::{dropdown} How the ordering rules got here
- [ADR-0064](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0064-lkv-publish-is-waiterless-and-the-slot-becomes-lock-free.md)
  made the last-known-value publish waiterless and the slot lock-free.
- [ADR-0064 Amendment 1](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0064-lkv-publish-is-waiterless-and-the-slot-becomes-lock-free.md#amendment-1-2026-11-08-2655-the-write-sequence-is-deleted)
  (2026-11-08) made a write wake `await` by unlinking its waiter, with no per-vertex counter.
:::

Next concept: back to [concurrency](../concurrency.md). Go deeper:
[reference 15 §4, why an owning read is a write](../../reference/15-concurrency-and-scaling.md#4-why-an-owning-read-is-a-write),
then [§5, which shapes scale](../../reference/15-concurrency-and-scaling.md#5-which-shapes-scale).
