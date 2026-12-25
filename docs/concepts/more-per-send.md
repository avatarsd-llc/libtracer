# More per frame and per send

## In one paragraph

Per-item overhead costs on every hop: a TLV header and a routing walk per sample, a syscall and
a TCP segment per frame, a wake per enqueue, an edge per subscriber. libtracer has a dozen ways to
pay it once for many items, and they sit at different layers. The application merges samples
into one value (a BATCH record). The graph merges an unflushed run of writes into one delivery.
The egress merges an encoding across peers, a slow peer's backlog into its newest frame, and
pieces of a frame into one gathered send. A hint from the producer merges back-to-back frames
into full TCP segments. The wait module merges a burst of enqueues into one wake. A learned
route merges a long name into an 11-byte element. This page sets them side by side: what each one
merges, who controls it, what it costs, and which ones are only proposed. The library never
decides a batch size, a count or a window, and it reads no clock to decide one.

## The picture

```{mermaid}
:caption: "Legend: purple = application, green = vertex, orange = ring, vermillion = peer."
flowchart LR
    accTitle: Where each technique merges work on the way from producer to consumer
    accDescr: The application composes a BATCH record and assigns it to vertex /s, then propagates it. The fan-out builds one egress frame once for every peer. Each peer has one lane per vertex and a control lane. The elected writer sends with a gather list and the more-follows hint over TCP. The receiving node reads in bounded passes into the receiving vertex's STREAM ring, which the subscriber reads.
    subgraph TX["sending node"]
        A([application]):::app -->|"compose BATCH"| V("vertex /s"):::vertex
        V -->|"propagate: frame built once"| F[/egress frame/]
        F --> L1[("lane: peer 1, /s")]:::ring
        F --> L2[("lane: peer 2, /s")]:::ring
        K[("control lane, depth 11")]:::ring
    end
    subgraph RX["receiving node"]
        P[["peer 1"]]:::peer -->|"bounded read pass"| R[("STREAM ring at /c")]:::ring
        R --> U([subscriber]):::app
    end
    L1 ==>|"TCP: gather + more-follows"| P
    K ==>|"round-robin with lanes"| P
```

## When you need it

Reach for these when per-item cost, not payload, sets your throughput or your power budget:
small samples at a high rate, many subscribers of one vertex, a slow peer on a shared link, a
microcontroller whose task wakes per frame. When values are large and rare, one write per value
is already the cheap path; most of the techniques below then cost nothing and do nothing.

Most of them need no action at all. Of the ones that do, the application chooses three: whether
to compose a batch, whether to hold a burst with the more-follows hint, and how deep its own
receiving ring is.

## How it works

Status: **main** has shipped; **in flight** is milestoned for v0.25.0; **proposed** is an open
issue with no design. Each row links its tracking issue; the RFC and ADR behind each row are in
[History](#history).

| Technique | What it merges | Who controls it | Status |
| --- | --- | --- | --- |
| BATCH record, framed or packed | samples in time into one value; a uniform stream spends 0 B per sample on time | the application composes it | main ([Batching](batching.md)) |
| `propagate` FOLD | a swept subtree into one branch-write frame | the application's `propagate` call | main; reading a folded batch is open, [#2394](https://github.com/avatarsd-llc/libtracer/issues/2394) (FOLD subscriber reads a folded batch) |
| `assign` then `propagate` | an unflushed run of writes into one delivery, the newest on a plain vertex, the list on a STREAM | the application's choice of verb | main |
| Delivery class (CONFLATE default) | nothing today: the class bits select no behaviour | carried in the subscription, read by nothing | main as a carried field; see [Delivery classes](#delivery-classes-today) |
| Egress lane per (peer, vertex) | a slow peer's frames for one vertex: depth 1 keeps the newest, depth N queues | the local vertex's declared depth and arm | main |
| Control lane | replies and control frames into their own ring, depth 11, served round-robin | compile-time constant | main |
| Shared egress frame | the encoding of one send to N peers into one block | automatic | main |
| Writer that never waits | senders: a sender that finds a write in flight leaves its frame and returns | automatic | main; [#2252](https://github.com/avatarsd-llc/libtracer/issues/2252) (non-blocking writer) is still open |
| Resend the current value after a drop | a dropped latest-value frame into one dirty bit, re-encoded on writability | automatic | in flight, [#2252](https://github.com/avatarsd-llc/libtracer/issues/2252) (non-blocking writer); not on main |
| One doorbell per burst | enqueues into one wake of the owning task | automatic, lwIP adapter | main |
| Scatter-gather send | a frame's header and payload pieces into one `writev`/`sendmsg` | automatic, every link | main |
| `more_follows_t` | back-to-back frames into full TCP segments under `TCP_NODELAY` | the producer, per burst | main, [#3225](https://github.com/avatarsd-llc/libtracer/issues/3225) (coalesce back-to-back frames); lwIP's PSH handling: [#3339](https://github.com/avatarsd-llc/libtracer/issues/3339) (lwIP PSH behaviour) |
| Bounded read pass | reads per session per pass: at most 2, each only while the session's egress is idle | compile-time constant | main, [#3154](https://github.com/avatarsd-llc/libtracer/issues/3154) (pause reads on reply backpressure) |
| Learned PAIR chain | a canonical name run into an 11-byte element per hop | automatic, learned at subscribe | main ([Addresses](wire/address.md)) |
| Batched stream confirmation | one "received up to N" write per batch instead of an ack per frame | the application | main, as a documented pattern |
| Ring depth at the receiver | queued samples at the consumer's own STREAM ring | the consumer, on its own vertex | main ([The STREAM ring](graph/stream-ring.md)) |
| Per-hop batching from measured link cost | frames per hop, sized from MTU, RTT and send cost | none yet | proposed, [#2488](https://github.com/avatarsd-llc/libtracer/issues/2488) (per-hop batching RFC candidate) |
| Subscription coalescing at a hop | N downstream subscriptions to one remote vertex into one upstream edge | none yet | proposed, [#3349](https://github.com/avatarsd-llc/libtracer/issues/3349) (N edges for N clients behind a hop) |

**The application's layer.** A batch is a value the application composes and pushes with the
ordinary write; [Batching](batching.md) covers the record, its two carriages and its read-back.
The other application-level merge is the verb: `write` delivers every write, while a run of
`assign` calls followed by one `propagate` delivers once, with the newest value on a plain vertex
and the full since-flush list on a STREAM vertex. Arrays have no mechanism of their own: they
travel as a BATCH or into a STREAM ring. A stream never acks per frame; when a sender needs to
know what arrived, the receiver writes back one watermark per batch, as
[reference 18 §Confirming a stream](../reference/18-composition-over-the-network.md#confirming-a-stream-none-a-per-op-reply-or-a-batched-watermark)
describes.

### Delivery classes today

A subscription carries a delivery class: CONFLATE, the default and what an absent word decodes
to, then IMMEDIATE, BATCH and STREAM. **No class is honoured today, CONFLATE included.** The bits
are decoded, stored and read back from `:subscribers[]`, and nothing in the delivery path reads
them: the egress never looks at them, and `delivery_class_honour_test` pins that three edges
differing only in their class see the same deliveries. What a class names comes from elsewhere:
the verb (`write` or `assign` then `propagate`), the receiving vertex's role (a STREAM ring keeps
every entry, a plain vertex keeps the newest) and the egress lane's depth. Choose those, not the
class.

```{admonition} Open question: what the delivery-class bits are for
Header comments and reference 05 still say the other classes land later.
[#3351](https://github.com/avatarsd-llc/libtracer/issues/3351) (no delivery class is honoured)
tracks correcting that text; [#2164](https://github.com/avatarsd-llc/libtracer/issues/2164)
(remove the unused delivery_class bits) proposes removing the bits before the v1.0 wire freeze.
```

**The egress.** A send that finds its peer idle writes straight from the caller's memory and
builds nothing. A send that has to wait builds its frame once, in one block from the link's own
source, and every peer it reaches holds a reference to that block. Each peer then holds one ring
per lane, where a lane is a (peer, vertex) pair at the depth the local vertex declared. Depth 1
is a SAMPLE: a newer frame overwrites the waiting one, so a slow peer holds one frame per vertex.
Depth N is a STREAM: frames leave in order, and a full ring sheds the oldest (best-effort) or
refuses the newest (reliable), counted either way. Frames from no vertex, such as replies, ride
the control lane, so a streamer cannot starve the answers. Lanes are served round-robin, FIFO
inside one, and a ring exists only while a frame waits in it.
[Reference 22 §3.4](../reference/22-backpressure-and-sizing.md#34-mixed-control--stream-on-one-link)
sizes the control lane.

**The writer.** The first sender to find a peer idle takes the writer role by try-lock and
drains the lanes before it lets go; every other sender leaves its frame and returns, so a
producer never waits on another sender's write. Each write hands the link one gather list: the
link's framing, the head spans and the payload pieces go to one `writev` or `sendmsg`, never
flattened into a copy.

**The more-follows hint.** Every TCP and WebSocket socket has Nagle's algorithm off, so each
write leaves at once and a burst of small frames goes out one segment per frame. A producer that
knows more frames follow holds every write but the last with a `tr::net::more_follows_t` guard,
which sets `MSG_MORE`; the last write, made with no guard alive, sends everything the socket
holds. The bytes wait in the socket's send queue, not in a library buffer. The guard is
thread-local and covers every stream write the thread makes while it lives, including a reply
the library sends on that thread, so keep its scope tight. The
[transport module page](../modules/transport.md#the-egress) carries the API. On lwIP the hint
holds nothing: under `TCP_NODELAY` each write leaves at once, and writes merge only while a
segment waits for the peer's window. What lwIP then does with the PSH bit is being documented in
[#3339](https://github.com/avatarsd-llc/libtracer/issues/3339) (lwIP PSH behaviour).

**The wake and the read.** On the lwIP adapter, the first enqueue to an empty queue posts one
wake to the owning task, and later enqueues in the same burst post nothing. On the receive side,
a stream server reads a session at most twice per pass, and only while that session's egress is
idle, so one busy peer cannot hold the driver and a stalled session's own replies always fit its
control lane.

**The route.** A remote subscription learns a PAIR chain at subscribe, and each delivery is then
addressed by 11-byte elements instead of the name runs they stand for; the forwarder keeps no
state for it. [Addresses](wire/address.md) explains the chain and when it goes stale.

## Cost

### Wire bytes

| Technique | Bytes saved, measured or structural |
| --- | --- |
| BATCH, packed and uniform | a flat 20 B overhead per batch at 64 B, 1 KiB, 4 KiB and 16 KiB of samples: the table is in [Batching §Wire bytes](batching.md#wire-bytes) |
| Learned PAIR chain | 11 B per hop against `1 + len` per NAME; it pays once a node's local part exceeds 11 B ([Addresses §Wire bytes](wire/address.md#wire-bytes)) |
| Depth-1 lane, resend after drop | no byte added; a dropped frame is never re-sent, only the newest |
| Batched confirmation | one small write per batch on the return path, against none for latest-value flows |
| Everything else | no wire byte: the techniques change segments, syscalls and wakes, not frames |

TCP segments per frame, measured on loopback for a blast to one subscriber with Nagle's algorithm
off (the #3225 changelog figures):

| Frame size | Without the hint | With `more_follows_t` | Nagle on, for reference |
| ---: | ---: | ---: | ---: |
| 64 B | 0.87 | 0.006 | 0.027 |
| 1 KiB | 0.52 | 0.034 | 0.041 |
| 4 KiB | not measured | not measured | not measured |
| 16 KiB | not measured | not measured | not measured |

At 4 KiB and above a frame fills several segments on its own, so the hint saves at most the tail
segment per frame. A `perf-local` blast row at those sizes would measure it.

### Allocations

A send to an idle peer allocates nothing. A send that waits draws one frame block from the link's
own egress source, shared by every peer it reaches, and a lane's ring is drawn when its first
frame waits and released when its last one leaves. `compose_batch` allocates one head segment per
batch, flat from 64 B to 64 KiB ([Batching §Allocations](batching.md#allocations)). The hint, the
doorbell, the read pass and the gather list allocate nothing.

### Latency

The writer never waits on another sender. A depth-1 lane delivers the newest value, never a stale
backlog. Two traps sit with the application. A batch waits until the application decides it is
full. A burst held with `more_follows_t` whose last write never reaches a socket the burst wrote
leaves those bytes to Linux's probe timer, armed at the retransmission timeout of at least
200 ms; a lone held write on loopback arrives after about 207 ms. The doorbell and the read pass
are not benched; a wake-count row on the C6 would measure the doorbell.

### Flash and RAM per target

| Target | RAM | Flash |
| --- | --- | --- |
| NARROW | per waiting lane: a lane header plus one pointer per depth entry, only while a frame waits; the control lane holds at most 11 | the egress module is shared by every stream link; no gate row isolates these techniques |
| MID | same; the doorbell is one binary semaphore per driver pass, on the task's stack | same |
| WIDE | same | same |

Not measured per technique: the size gates pin one flash and RAM row per transport (see
[Transports](transports.md)), and the egress is inside each of them.

## What the library does not do

- It does not pick a batch size, count or window, and it does not batch frames per hop; that is
  proposed in [#2488](https://github.com/avatarsd-llc/libtracer/issues/2488) (per-hop batching
  RFC candidate).
- It reads no clock and arms no timer to flush anything. Held TCP bytes wait in the kernel.
- It keeps no per-subscriber buffer at the fan-out edge. A queue is a lane at the sending peer's
  declared depth or a ring at the receiving vertex.
- It does not coalesce subscriptions at a hop: N clients behind one hop cost the producer N
  edges ([#3349](https://github.com/avatarsd-llc/libtracer/issues/3349), N edges for N clients
  behind a hop).
- It does not honour a delivery class (see [above](#delivery-classes-today)).
- It does not batch UDP receives; `recvmmsg` is noted as a later option and has no issue.

## Pitfalls

- **Symptom:** a subscriber that asked for IMMEDIATE or STREAM still sees only the newest value.
  **Cause:** the class selects nothing; its own vertex is plain, or the sender's lane is depth 1.
  **Fix:** make the receiving vertex a STREAM of the depth you need.
- **Symptom:** the last frames of a burst arrive about 200 ms late on Linux. **Cause:** the burst
  ended with a hinted write, or its last write reached other sockets than the earlier ones.
  **Fix:** write the last frame with no `more_follows_t` alive, to every subscriber the burst
  reached.
- **Symptom:** replies on a link are delayed by a burst. **Cause:** a `more_follows_t` scope wider
  than the burst also held the replies the thread sent. **Fix:** scope the guard to the burst's
  own writes.
- **Symptom:** a slow peer misses intermediate values of a field. **Cause:** a depth-1 lane keeps
  only the newest frame, by design. **Fix:** declare a STREAM depth on the vertex if every value
  matters, and size it.

## Where the rules live

**Normative source:** [v1 §3](../spec/v1.md#3-wire-format), which incorporates the batch record
in [reference 05 §User range](../reference/05-protocol-tlvs.md#user-range-0x80--0xff), the
subscription and its delivery policy in
[reference 05 §0x04 SUBSCRIBER](../reference/05-protocol-tlvs.md#0x04--subscriber) and the
chain in
[reference 05 §Path element PAIR](../reference/05-protocol-tlvs.md#path-element-pair-escape-kind--0x16--routing-semantics).
[v1 §1](../spec/v1.md#1-scope) leaves the transport below the TLV to its binding: the lanes,
the writer, the hint, the doorbell and the read pass are the reference implementation's, not
normative.

**Exercised by:** `batch-composed-standalone`, `batch-packed-roundtrip`, `batch_test`,
`delivery_class_honour_test`, `ring_pressure_test`, `egress_test`, `egress_lock_count_test`,
`ws_more_follows_test`, `lwip_send_flags_test`, `wait_lwip_doorbell_test`.

## History

:::{dropdown} How these techniques got here
- [RFC-0025](../spec/rfcs/0025-stream-class-values.md) (accepted 2026-08-12) defined the delivery
  classes; Amendment 2 moved every queue to the receiving vertex, Amendment 3 made a batch the
  flush's wire form with FOLD, Amendment 4 (2026-08-23) made batching user-orchestrated, and
  Amendment 5 (2026-10-18) added the packed block.
- [ADR-0085](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0085-ingress-drain-budget-waits-for-the-idle-task-not-a-clock.md)
  (2026-10-03) drained many frames per wake on the ESP-IDF WebSocket link; it is superseded, its
  link and drain setting deleted, and the bounded read pass replaced it.
- [ADR-0087](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0087-the-peer-path-is-one-frame-ingress-one-shared-egress-frame-one-wait-module-per-node.md)
  (2026-10-14) made egress one shared frame per send, one ring per (peer, vertex), the control
  lane, the elected writer and one doorbell per burst; #2144 (one shared-frame egress module)
  built it, replacing the deleted httpd_ws link's per-path slot.
- The maintainer ruling of 2026-10-22 on #2252 (non-blocking writer) made the writer never wait;
  resending the current value after a drop is still in flight under the same issue.
- [RFC-0029](../spec/rfcs/0029-one-path-primitive.md) made the PAIR chain the learned route.
- [ADR-0089](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0089-scatter-gather-is-the-one-required-transport-send.md)
  (2026-11-08) made the gathered send the one required transport send.
- #3154, #3197 (AWAIT answers in the control lane) and #3210 (TCP server reply bound) bounded
  the read pass and sized the control lane (v0.24.1).
- #3225 (coalesce back-to-back frames) turned Nagle's algorithm off on WebSocket sockets and
  added `more_follows_t`.
:::

Next concept: [Transports](transports.md). Go deeper:
[reference 22 §1](../reference/22-backpressure-and-sizing.md#1-the-pipeline-map), then
[reference 05 §0x04 SUBSCRIBER](../reference/05-protocol-tlvs.md#0x04--subscriber), then
[v1 §3](../spec/v1.md#3-wire-format).
