# Across a hop: routes, coalescing and per-hop batching

## In one paragraph

A forwarding hop costs per frame too: an address to read, a route to rebuild, and on a Noise
link 25 bytes of nonce and tag. On main one technique merges work here. A remote subscription
learns a PAIR chain when it is made, and each delivery is then addressed by 11-byte elements
instead of the name runs they stand for, so a hop reads an index and keeps no state for the
stream. Everything else that would merge work at a hop is proposed and not built. Per-hop
batching would size batches from measured link cost. Subscription coalescing would let N clients
behind one hop cost the producer one edge, not N, with no republishing. Until then, the way to
cut per-hop cost is the application's batch: one batch is one frame on every hop.

## The picture

```{mermaid}
:caption: "Legend: purple = application, green = vertex, vermillion = peer. A delivery without and with a forwarding hop."
flowchart LR
    accTitle: A remote delivery direct and through one forwarding hop
    accDescr: Direct, the producer vertex on node B delivers to the subscriber's node over one link, addressed by the edge's chain. Through a hop, B delivers to forwarding node A, which reads its own PAIR element, drops it from the address and forwards the frame to the client with no per-stream state; a Noise link adds 25 bytes per frame on each hop it covers.
    V("producer vertex on B"):::vertex ==>|"direct: chain of 1 element"| C1([subscriber]):::app
    V ==>|"hop 1: PAIR chain, Noise +25 B"| A[["forwarding node A"]]:::peer
    A ==>|"hop 2: one element fewer, no state on A"| C2([subscriber behind A]):::app
```

## When you need it

The chain is automatic for every remote subscription. What you choose is how many frames cross
the hops: batch at the producer when a stream crosses a constrained or encrypted hop, because
every frame pays the hop's per-frame cost and a batch pays it once. Read the proposals below if
many clients behind one gateway subscribe to the same vertex on a constrained device.

## How it works

### The learned PAIR route

| | |
| --- | --- |
| Merges | a node's canonical name run into one 11-byte PAIR element, per hop |
| Selected by | automatic: each forwarding hop prepends its element to the subscribe's reverse list, and the producer's edge keeps the chain |
| Config | `config_t::kPathChainBytes`, the inline chain cache of a host-side path object |
| Default | 40 B: room for three PAIR elements behind the first door |
| Trades away | nothing on the wire once a local part is longer than 11 B; a stale element falls back to the canonical name |
| Not when | a bus mount: a PAIR never egresses through a shared bus |

A hop reads its own element, checks bounds and generation, and forwards with the address one
element shorter. A chain that goes stale is re-learned from the canonical string, which stays the
truth. [Addresses](../wire/address.md) explains elements and staleness.

### Per-hop cost and Noise

A Noise hop adds 25 bytes per frame and never packs several frames into one message
([Noise links](../security/noise-link.md)). The hop does not batch for you: per-hop batching from
measured MTU, RTT and per-send cost is proposed in
[#2488](https://github.com/avatarsd-llc/libtracer/issues/2488) (per-hop batching RFC candidate),
with no milestone. A BATCH composed by the producer is one frame on every hop, so it pays the
25 bytes once per batch.

### Subscription coalescing at a hop (proposed)

```{mermaid}
:caption: "Legend: purple = application, green = vertex, vermillion = peer. Today, against the proposal in #3349."
flowchart LR
    accTitle: N clients behind hop A subscribing to one vertex on B, today and as proposed
    accDescr: Today each of N client subscriptions is forwarded through A, and B holds N edges and sends N copies of each change over the A to B link. As proposed, B would hold one edge per remote vertex and link, and A would fan out to its N clients on its existing route state, with no intermediate value vertex and no copy of the data held on A.
    B1("vertex on B: N edges today"):::vertex ==>|"N copies per change"| A1[["hop A"]]:::peer
    A1 ==>|"1 copy each"| C1(["N clients"]):::app
    B2("vertex on B: 1 edge, proposed"):::vertex ==>|"1 copy per change"| A2[["hop A: fan-out on route state"]]:::peer
    A2 ==>|"1 copy each"| C2(["N clients"]):::app
```

Today hops are stateless: N clients behind node A that subscribe to one vertex on node B cost B
N edges, and every change crosses the A-B link N times. Coalescing is proposed for v0.26.0 in
[#3349](https://github.com/avatarsd-llc/libtracer/issues/3349) (N edges for N clients behind a
hop), with no design yet. A downstream constraint on that issue rules out republishing: if
coalescing is adopted it lives inside the library's forwarding path, with one edge on B per
(remote vertex, link), A fanning out on its existing route state, no intermediate value vertex,
and no copy of the data held as graph state on A. An application that subscribes once on A and
republishes into a local vertex does not meet that need.

## Cost

### Wire bytes

| Per frame, per hop | Bytes | Source |
| --- | --- | --- |
| PAIR element | 11 | layout, [Addresses §Wire bytes](../wire/address.md#wire-bytes) |
| NAME element | `1 + len` | layout |
| Noise transport message | +25 | layout, [Noise links §Wire bytes](../security/noise-link.md#wire-bytes) |
| N subscriptions through a hop, today | N copies of every change on the A-B link | structural |

Above 1 KiB the address and the Noise overhead stay flat: 36 B of PAIR plus Noise is under 4% of
a 1 KiB frame, under 1% of 4 KiB and under 0.3% of 16 KiB (arithmetic).

### Allocations

None to follow a PAIR: a bounds check and two `u32` reads. A forwarding hop rebuilds the two
route headers and gathers the rest as windows into the received frame.

### Latency

Not benched per hop against a NAME spelling. `bench_chain_delivery_pair` prices delivery over a
PAIR chain at 1 and 3 hops, at 64 B, 1 KiB and 16 KiB, with batches of 1, 8 and 32; this page
quotes no figure from it.

### Flash and RAM per target

| Target | RAM | Flash |
| --- | --- | --- |
| NARROW | 40 B of chain cache per path object (default); per subscription edge on the producer, as MID | not isolated |
| MID | about 430 B per subscription edge, measured on an ESP32 node ([reference 22 §3.1](../../reference/22-backpressure-and-sizing.md#31-bounded-mcu-node-esp32-class-tens-of-kb-heap)), so N clients behind a hop cost B N times that today | not isolated |
| WIDE | 318 B per remote subscription (ledger `ram_per_peer`, row `ws remote subscription`) | not isolated |

## What the library does not do

- A hop keeps no per-stream state, and it does not coalesce subscriptions or batch frames.
- It keeps no republished copy of a remote value on a hop.

## Pitfalls

- **Symptom:** a constrained producer runs out of RAM as clients join a gateway. **Cause:** each
  client behind the gateway is its own edge on the producer. **Fix:** today, bound the number of
  clients at the gateway; coalescing is [#3349](https://github.com/avatarsd-llc/libtracer/issues/3349)
  (N edges for N clients behind a hop).
- **Symptom:** a Noise hop's overhead dominates a small-sample stream. **Cause:** 25 B per frame.
  **Fix:** compose one BATCH per period at the producer.

## Where the rules live

**Normative source:** [v1 §3](../../spec/v1.md#3-wire-format), which incorporates the route in
[reference 05 §Path element PAIR](../../reference/05-protocol-tlvs.md#path-element-pair-escape-kind--0x16--routing-semantics),
the remote fan-out in
[reference 05 §Producer fan-out](../../reference/05-protocol-tlvs.md#producer-fan-out-to-remote-subscribers)
and the Noise binding in [reference 23](../../reference/23-noise-link-binding.md).

**Exercised by:** `pair-hop-egress`, `pair-terminus`, `pair-stale-generation-not-found`,
`subscribe-reverse-list-unflagged`, `pair_test`, `pair_hop_acl_test`.

Next concept: [Transports](../transports.md). Go deeper:
[Addresses](../wire/address.md), then
[reference 05 §Producer fan-out](../../reference/05-protocol-tlvs.md#producer-fan-out-to-remote-subscribers),
then [v1 §3](../../spec/v1.md#3-wire-format).
