# More per frame and per send

```{toctree}
:hidden:
:maxdepth: 1

In the application <more-per-send/application>
In the egress <more-per-send/egress>
At the socket <more-per-send/socket>
Across a hop <more-per-send/hops>
```

## In one paragraph

Every item a node sends pays some costs once per item: a TLV header and a routing walk per
sample, a syscall and a TCP segment per frame, a wake per enqueue, an edge per subscriber, and
25 bytes per frame on a Noise hop. libtracer has a dozen ways to pay these once for many items,
and they act at different layers of the stack. The application merges samples into one BATCH
value, and an unflushed run of writes on a plain vertex into one delivery. The egress builds a
frame once for every peer and keeps only a slow peer's newest frame. The socket layer gathers a
frame's pieces into one send, and a producer's hint packs a burst of frames into full TCP
segments. The receiver wakes once per burst and reads in bounded passes, and a learned route
shrinks each hop's address to 11 bytes. This page maps where each one acts and helps you pick;
its four child pages take one layer each. The library never decides a batch size, a count or a
window, and it reads no clock to decide one.

## The picture

```{mermaid}
:caption: "Legend: purple = application, green = vertex, orange = ring, grey dashed = not the library. Edge labels are the techniques."
flowchart LR
    accTitle: Where each technique acts, from the publishing application to the subscriber
    accDescr: Outbound on the sending node, the application composes a BATCH or chooses write or assign and propagate, the vertex fans out with the frame built once, and the egress holds one lane per peer and vertex plus a control lane. The socket gathers pieces and honours the more-follows hint. The link carries the frame over TCP, WebSocket or UDP, under Noise per hop, through a forwarding hop that follows the PAIR route. Inbound on the receiving node, the socket wakes the task once per burst, the read pass bounds the reads, and the frame lands in the receiving vertex, a STREAM ring or a newest-value vertex, which the subscriber reads.
    subgraph TX["sending node"]
        A([application]):::app -->|"BATCH, write or assign + propagate"| V("vertex and its edges"):::vertex
        V -->|"frame built once, shared"| L[("lanes per peer and vertex, control lane")]:::ring
        L -->|"gather, more_follows_t"| S1["socket: lwIP or kernel"]:::notlib
    end
    S1 ==>|"TCP, WS or UDP, Noise per hop"| H[[forwarding hop]]
    subgraph RX["receiving node"]
        S2["socket"]:::notlib -->|"one wake per burst, bounded read pass"| R[("receiving vertex: STREAM ring or newest value")]:::ring
        R --> U([subscriber]):::app
    end
    H ==>|"PAIR route, 11 B per hop"| S2
```

The sending node is publish and egress; the receiving node is ingress and delivery. Each edge
label is a technique, and the child pages draw its variants.

## When you need it

Most of these act on their own, and the default path is already the cheap one for large or rare
values. Reach for the rest when per-item cost sets your throughput, latency or power budget.

```{mermaid}
:caption: "Which one do I use. Diamonds are the questions; boxes name the technique."
flowchart TB
    accTitle: Which technique to use
    accDescr: Continuous control values use write, and the newest value wins in a depth-1 lane. A discrete operation uses one write with a reply, which rides the control lane. Array frames use a BATCH record, packed when the samples are fixed width. Telemetry where only the latest matters uses assign and propagate at the consumer's rate; telemetry where every sample matters uses a STREAM ring at the receiver, fed by batches. Over TCP or WebSocket, wrap a burst in more_follows_t. Over a hop the PAIR route is automatic, and batching is the way to cut per-hop cost, because per-hop batching and subscription coalescing are only proposed.
    Q{"what are you sending?"}
    Q -->|"continuous control"| C1["write, newest wins in a depth-1 lane"]
    Q -->|"discrete operation"| C2["one write with a reply, control lane"]
    Q -->|"array frames"| C3["BATCH record, packed if fixed width"]
    Q -->|telemetry| T{"every sample matters?"}
    T -->|"no: assign + propagate at the consumer's rate"| C4["plain vertex, newest value"]
    T -->|yes| C5["STREAM ring at the receiver, fed by batches"]
    C3 --> W{"how does it leave?"}
    C5 --> W
    W -->|"TCP or WS burst: wrap it in more_follows_t"| C6["full segments on Linux"]
    W -->|"through a hop"| C7["PAIR route, automatic, batch to cut per-hop cost"]
```

[In the application](more-per-send/application.md) covers the first five boxes,
[At the socket](more-per-send/socket.md) the hint, and [Across a hop](more-per-send/hops.md)
the route.

## How it works

Status: **main** has shipped; **v0.25.0** is milestoned for that release and not on main yet;
**proposed** is an open issue with no design. The RFC and ADR behind each row are in
[History](#history).

| Technique | What it merges | Acts at | Status | Page |
| --- | --- | --- | --- | --- |
| BATCH record, framed or packed | samples in time into one value | application | main | [application](more-per-send/application.md) |
| `write` against `assign` + `propagate` | on a plain vertex, an unflushed run of writes into one delivery; a STREAM vertex's flush sends one frame per entry | application | main | [application](more-per-send/application.md) |
| `propagate` FOLD | a swept subtree into one branch-write frame | application | main; [#2394](https://github.com/avatarsd-llc/libtracer/issues/2394) (FOLD subscriber reads a folded batch) open | [application](more-per-send/application.md) |
| Receiving vertex's role and depth | samples queued at the consumer, or only the newest kept | receiver | main | [application](more-per-send/application.md) |
| Batched stream confirmation | one "received up to N" write per batch | application | main, a documented pattern | [application](more-per-send/application.md) |
| Delivery classes | nothing: the bits select no behaviour | none | being removed in v0.25.0, [#2164](https://github.com/avatarsd-llc/libtracer/issues/2164) (remove the unused delivery_class bits) | [application](more-per-send/application.md#delivery-classes-are-being-removed) |
| Shared egress frame | one send's encoding for N peers into one block | egress | main | [egress](more-per-send/egress.md) |
| Lane per (peer, vertex) | a slow peer's backlog for one vertex: depth 1 keeps the newest | egress | main | [egress](more-per-send/egress.md) |
| Control lane | replies and control frames into their own ring | egress | main | [egress](more-per-send/egress.md) |
| Writer that never waits | senders: a busy peer takes the frame and the sender returns | egress | main; [#2252](https://github.com/avatarsd-llc/libtracer/issues/2252) (non-blocking writer) open | [egress](more-per-send/egress.md) |
| Resend the current value after a drop | a dropped newest-value frame into one dirty bit | egress | v0.25.0, [#2252](https://github.com/avatarsd-llc/libtracer/issues/2252) (non-blocking writer) | [egress](more-per-send/egress.md) |
| Scatter-gather send | a frame's pieces into one `writev` or `sendmsg` | socket | main | [socket](more-per-send/socket.md) |
| `more_follows_t` | back-to-back frames into full TCP segments | socket | main, [#3225](https://github.com/avatarsd-llc/libtracer/issues/3225) (coalesce back-to-back frames); on lwIP the hint holds nothing and PSH is clear on every gathered write, documented by #3339 (state what lwIP does with PSH, merged) | [socket](more-per-send/socket.md) |
| One doorbell per burst | a burst of enqueues into one wake of the owning task | socket, lwIP | main | [socket](more-per-send/socket.md) |
| Bounded read pass | reads per session per pass, at most 2 | socket | main | [socket](more-per-send/socket.md) |
| Learned PAIR route | a name run into an 11-byte element per hop | hop | main | [hops](more-per-send/hops.md) |
| Per-hop batching from measured link cost | frames per hop | hop | proposed, [#2488](https://github.com/avatarsd-llc/libtracer/issues/2488) (per-hop batching RFC candidate) | [hops](more-per-send/hops.md) |
| Subscription coalescing at a hop | N clients' subscriptions into one upstream edge, with no republishing | hop | proposed for v0.26.0, [#3349](https://github.com/avatarsd-llc/libtracer/issues/3349) (N edges for N clients behind a hop) | [hops](more-per-send/hops.md) |

Three things decide how a value is delivered: the operation verb, the receiving vertex's role
and the egress lane's depth. The subscription's delivery-class bits decide nothing. Delivery
classes are being removed ([#2164](https://github.com/avatarsd-llc/libtracer/issues/2164),
remove the unused delivery_class bits, scheduled for v0.25.0 by the maintainer decision of
2026-12-25).

## Worked example

Each variant below is one way the same samples reach the wire. The middle column names the call
or setting that produces it, so you can reproduce the frames from your own code.

| # | Variant | Produced by | What changes on the wire |
| ---: | --- | --- | --- |
| 1 | Single writes | `graph_t::write(v, value)`, once per value | one frame per value |
| 2 | App BATCH record | `tr::wire::compose_batch(backend, tr::wire::batch_carriage_t::STANDALONE, base_ns, samples, offsets_ns)`, then `write`; packed: `tr::wire::encode_packed_batch` | one `0x80` record: a `TIME` base, the offsets on a non-uniform stream, then the samples |
| 3 | STREAM entries | receiver: `register_vertex(path, role_t::STREAM)`, then `set_policy(v, {.retention = retention_t::N, .depth = n})`; sender: `write` per entry, or `assign` per entry and one `propagate` on a STREAM source | one frame per entry either way, the same bytes as variant 1: a STREAM flush merges nothing; depth lives at the receiver, with no wire byte |
| 4 | Timeline with `dt_ns` | `compose_batch` with `offsets_ns` empty, and the stream's descriptor declaring `dt_ns != 0`; the reader passes it to `tr::wire::read_batch` | as variant 2 with no offset run: 0 B per sample on time |
| 5 | `assign` + `propagate` flush, plain vertex | `graph_t::assign(v, value)` per value, then `graph_t::propagate(v)`; a subtree: `propagate(v, emission_mode_t::FOLD)` | from a plain vertex, one frame with the newest value; FOLD gives one branch-write frame for the subtree |
| 6 | Forwarded frame with a PAIR route | automatic for a subscription made through a mount; chain cache `config_t::kPathChainBytes` (default 40) | the destination path is PAIR elements, 11 B each, one fewer per hop |
| 7 | Coalesced WS or TCP segment | `const tr::net::more_follows_t more;` around all but the last write of a burst | the same frames, packed into fewer TCP segments on Linux |
| 8 | Noise transport message per hop | a `tr::net::noise_link_t` built from a `tr::net::noise_config_t`; on ESP-IDF, crypto through `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA=y` (default `n`) | the frame encrypted, plus a type byte, an 8-byte nonce and a 16-byte tag: 25 B |

A remote subscription's `SUBSCRIBER` record still carries the delivery-class bits, bits 6–7 of
its delivery-policy word. They are carried and read by nothing, and they are being removed
([#2164](https://github.com/avatarsd-llc/libtracer/issues/2164), remove the unused
delivery_class bits).

### Wire frames, byte by byte

```{include} more-per-send/_frames.md
```

## Cost

Each child page carries its own Wire bytes, Allocations, Latency and Flash and RAM tables. The
figures here are the ones that move a design. Each one is exact layout arithmetic, measured with
its source named, or marked as an estimate.

### Wire bytes

| Technique | Bytes | Source |
| --- | --- | --- |
| BATCH, packed and uniform | 20 B per batch, flat at 64 B, 1 KiB, 4 KiB and 16 KiB of samples | layout, [Batching §Wire bytes](batching.md#wire-bytes) |
| PAIR element | 11 B per hop, against `1 + len` per NAME | layout, [Addresses §Wire bytes](wire/address.md#wire-bytes) |
| Noise hop | 25 B per frame, so 25 B per batch when batched | layout, [Noise links §Wire bytes](security/noise-link.md#wire-bytes) |
| Everything else | no byte: segments, syscalls and wakes change, frames do not | structural |

### Allocations

A send to an idle peer allocates nothing; a send that waits draws one frame block, shared by
every peer it reaches. A composed batch costs one head segment of about 196 B, measured by
`batch_compose_alloc_test`. The hint, the doorbell, the read pass and the gather list allocate
nothing. See [In the egress §Allocations](more-per-send/egress.md#allocations).

### Latency

Two waits belong to the application. A batch waits until the application calls it full. A burst
held by `more_follows_t` whose last write never reaches a socket waits, on Linux, for the
kernel's probe timer, at least 200 ms. Nothing else on this page adds a wait. The per-layer rows
are on the child pages.

### Flash and RAM per target

| Target | RAM | Flash |
| --- | --- | --- |
| NARROW | per stream peer, one egress record: 16 B on a 32-bit target, pinned by `egress_peer_t`'s static_assert (ledger `ram_per_peer`, row `stream egress slot`); a lane ring only while a frame waits | not isolated: inside each transport's size-gate row |
| MID | as NARROW; one subscription edge is about 430 B, measured on an ESP32 node ([reference 22 §3.1](../reference/22-backpressure-and-sizing.md#31-bounded-mcu-node-esp32-class-tens-of-kb-heap)) | as NARROW |
| WIDE | 24 B per stream peer; 318 B per remote subscription (ledger `ram_per_peer`, row `ws remote subscription`) | as NARROW |

## What the library does not do

- It does not pick a batch size, count or window, and it reads no clock to flush anything.
- It keeps no per-subscriber buffer at the fan-out edge. A queue is either a lane at the sending
  node, at its vertex's depth, or a ring at the receiving vertex.
- It does not batch frames per hop, coalesce subscriptions at a hop, or batch UDP receives.
- It does not honour a delivery class.

## Pitfalls

- **Symptom:** a subscriber misses intermediate values. **Cause:** a newest-value receiving
  vertex, or a depth-1 lane at a slow peer, keeps only the newest. **Fix:** make the receiving
  vertex a STREAM of the depth you need, and give the sending vertex a depth if a slow peer
  drops frames on the way.
- **Symptom:** many small frames per second saturate a link or a microcontroller's task.
  **Cause:** one frame per sample. **Fix:** compose a BATCH per period, and hold bursts with
  `more_follows_t`.

## Where the rules live

**Normative source:** [v1 §3](../spec/v1.md#3-wire-format), which incorporates the batch record
in [reference 05 §User range](../reference/05-protocol-tlvs.md#user-range-0x80--0xff), the
subscription in
[reference 05 §0x04 SUBSCRIBER](../reference/05-protocol-tlvs.md#0x04--subscriber), the route in
[reference 05 §Path element PAIR](../reference/05-protocol-tlvs.md#path-element-pair-escape-kind--0x16--routing-semantics)
and the Noise binding in [reference 23](../reference/23-noise-link-binding.md).
[v1 §1](../spec/v1.md#1-scope) leaves the transport below the TLV to its binding: the lanes,
the writer, the hint, the doorbell and the read pass belong to the reference implementation and
are not normative.

**Exercised by:** `batch-composed-standalone`, `pair-hop-egress`, `batch_test`,
`delivery_class_honour_test`, `egress_test`, `ws_more_follows_test`, `wait_lwip_doorbell_test`,
`pair_test`, `frame_unfold_test`.

## History

:::{dropdown} How these techniques got here
- [RFC-0025](../spec/rfcs/0025-stream-class-values.md) (accepted 2026-08-12) defined delivery
  classes. Amendment 2 moved every queue to the receiving vertex, Amendment 3 made a batch the
  flush's wire form with FOLD, Amendment 4 (2026-08-23) made batching user-orchestrated, and
  Amendment 5 (2026-10-18) added the packed block.
- [ADR-0085](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0085-ingress-drain-budget-waits-for-the-idle-task-not-a-clock.md)
  (2026-10-03) drained many frames per wake on the ESP-IDF WebSocket link. It is superseded: the
  link and its drain setting are deleted, and the bounded read pass replaced it.
- [ADR-0087](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0087-the-peer-path-is-one-frame-ingress-one-shared-egress-frame-one-wait-module-per-node.md)
  (2026-10-14) made egress one shared frame per send and one ring per (peer, vertex), with the
  control lane, the elected writer and one doorbell per burst. #2144 (one shared-frame egress
  module) built it and replaced the deleted httpd_ws link's per-path slot.
- The maintainer ruling of 2026-10-22 on #2252 (non-blocking writer) made the writer never wait.
  Resending the current value after a drop is still to come under the same issue.
- [RFC-0029](../spec/rfcs/0029-one-path-primitive.md) made the PAIR chain the learned route.
- [ADR-0089](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0089-scatter-gather-is-the-one-required-transport-send.md)
  (2026-11-08) made the gathered send the one required transport send.
- #3154 (pause reads on reply backpressure), #3197 (AWAIT answers in the control lane) and
  #3210 (TCP server reply bound) bounded the read pass and sized the control lane (v0.24.1).
- #3225 (coalesce back-to-back frames) turned Nagle's algorithm off on WebSocket sockets and
  added `more_follows_t`.
- #3339 (state what lwIP does with PSH) documented that the hint holds nothing on lwIP, measured
  on an ESP32-C6, and that lwIP leaves PSH clear on every write of more than one piece.
- The maintainer decision of 2026-12-25 on #2164 (remove the unused delivery_class bits)
  scheduled the bits' removal for v0.25.0.
:::

Next concept: [In the application](more-per-send/application.md). Go deeper:
[reference 22 §1](../reference/22-backpressure-and-sizing.md#1-the-pipeline-map), then
[reference 05 §0x04 SUBSCRIBER](../reference/05-protocol-tlvs.md#0x04--subscriber), then
[v1 §3](../spec/v1.md#3-wire-format).
