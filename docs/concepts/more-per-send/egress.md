# In the egress: one frame, lanes and the writer

## In one paragraph

The egress is the one module every stream link sends through, and it merges three things. A send
that has to wait builds its frame once, and every peer it reaches holds a reference to that one
block, so a fan-out to N peers is one encoding, not N. Each peer keeps one lane per vertex, at
the depth the sending vertex declared: at depth 1 a newer frame replaces the waiting one, so a
slow peer holds one frame per vertex rather than a backlog. And senders merge into one writer: the
first sender to find a peer idle writes, and every other sender leaves its frame and returns,
so no producer waits on another's write. Replies and control frames get a lane of their own, so
a stream cannot crowd out an answer.

## The picture

```{mermaid}
:caption: "Legend: green = vertex, orange = ring, vermillion = peer. One frame, two peers, one lane each, plus the control lane."
flowchart LR
    accTitle: One shared frame reaching two peers through per-vertex lanes
    accDescr: A vertex's send that has to wait builds one egress frame. Peer 1 and peer 2 each hold a reference to it in their lane for that vertex. Each peer also has a control lane for replies and control frames, served round-robin with the vertex lanes.
    V("vertex /s"):::vertex -->|"build once"| F[/"egress frame, one block"/]
    F -->|reference| L1[("peer 1: lane /s")]:::ring
    F -->|reference| L2[("peer 2: lane /s")]:::ring
    C1[("peer 1: control lane, 11")]:::ring
    L1 ==>|"round-robin"| P1[[peer 1]]:::peer
    C1 ==>|"round-robin"| P1
    L2 ==> P2[[peer 2]]:::peer
```

## When you need it

You rarely choose anything here: the egress acts on every stream link. What you choose is the
sending vertex's depth, which decides what a slow peer gets. Leave it at 1 for state, where the
newest value is all a late peer needs. Give it a depth when a slow peer must still receive every
frame up to a bound, as for a stream of samples or a log.

## How it works

### Lane depth: the newest frame, or a queue

```{mermaid}
:caption: "Legend: orange = ring. What a slow peer's lane holds after three sends it has not taken yet."
flowchart LR
    accTitle: Depth-1 and depth-N lanes under a slow peer
    accDescr: Three frames arrive for a peer that is not reading. A depth-1 lane keeps only frame 3, the newest. A depth-4 lane keeps frames 1, 2 and 3 in order; when it is full, the best-effort arm sheds the oldest and the reliable arm refuses the newest, counted either way.
    S[/"frames 1, 2, 3 for a slow peer"/] --> D{"sending vertex's depth"}
    D -->|"1, the default"| A[("lane holds frame 3")]:::ring
    D -->|"N = 4"| B[("lane holds frames 1, 2, 3")]:::ring
    B -->|"full, best-effort: shed the oldest, counted"| B
    B -->|"full, reliable: refuse the newest, counted"| B
```

| | Depth 1 (SAMPLE) | Depth N (STREAM) | Control lane |
| --- | --- | --- | --- |
| Merges | a slow peer's backlog for one vertex into its newest frame | nothing; frames queue in order | replies and control frames, apart from the streams |
| Selected by | the sending vertex's retention depth when the edge is admitted | `set_policy(v, {.retention = retention_t::N, .depth = n})` on the sending vertex; its `ring_reliable` picks the arm | a frame from no vertex: a reply, a control frame, a forwarded record |
| Default | depth 1 for a stored vertex | best-effort | `tr::net::kEgressControlDepth` = 11, compile-time, best-effort |
| Trades away | intermediate frames to that peer | a pointer per entry while frames wait | nothing for streams; a full control lane sheds its oldest, counted |
| Use when | the value is state | a slow peer needs each frame up to a bound | automatic |

Lanes are served round-robin, FIFO inside one, so a fast vertex cannot push another vertex's
frames out. A lane's ring is drawn from the link's source when its first frame waits and goes
back when its last one leaves, so a peer that keeps up holds no ring at all. Stalls are counted,
never judged: a peer that stopped reading is closed by the application's own liveness check, on
its own clock. [Reference 22 §3.4](../../reference/22-backpressure-and-sizing.md#34-mixed-control--stream-on-one-link)
explains why 11 is enough for one stalled session's own replies.

### The shared frame and the writer

A send that finds its peer idle writes straight from the caller's memory and builds nothing. A
send that has to wait copies the link's framing and the head spans into one block from the
link's `memory.io` source and keeps the payload by reference, never copied. The first sender to
find a peer idle takes the writer role by try-lock, writes, and drains the lanes before it lets
go; a sender that finds a writer in flight leaves its reference and returns. A write the socket
cuts short keeps its frame with an offset, so a partial write never desyncs the stream. There is
no API: every stream link adapts this module.

### Resending the current value after a drop

A newest-value frame that has to wait needs a block, and the link's source can refuse it. The
frame is then dropped and counted, and its subscription is marked as owed, in one byte the record
already had to spare ([#2252](https://github.com/avatarsd-llc/libtracer/issues/2252)). When the
peer's socket has taken everything that waited, the link reports room, and the vertex's value of
that moment is encoded and sent, once, however many frames were dropped. A write that comes first
sends its own value and clears the mark. A STREAM frame is never owed: each one is its own sample.
No clock is read: the event is the socket's writability.

## Cost

### Wire bytes

None. The egress changes when and how often a frame is written, never its bytes.

### Allocations

A send to an idle peer: none. A send that waits: one frame block from the link's `memory.io`,
shared by every peer it reaches, plus a lane ring of one header and one pointer per depth entry
when the lane's first frame waits. `egress_lock_count_test` pins that a send takes no mutex,
whether the peer is idle or busy.

### Latency

The writer never waits on another sender's write. A depth-1 lane delivers the newest value, never
a stale backlog. The egress is inside every relay row of the counted-metrics ledger: 4 syscalls
and about 1 task switch per relayed frame for the WebSocket and TCP relays at 64 B, 1 KiB, 4 KiB
and 16 KiB (ledger `syscalls` and `switches`, rows `ws-relay-srv` and `tcp-relay-srv`). No bench
isolates the shared frame against per-peer copies; a fan-out row of `bench_peer_counts` at N
peers would.

### Flash and RAM per target

| Target | RAM per stream peer | Flash |
| --- | --- | --- |
| NARROW | one egress record, 16 B on a 32-bit target, pinned by `egress_peer_t`'s static_assert (ledger `ram_per_peer`, row `stream egress slot`); a lane ring only while frames wait | not isolated: inside each stream link's size-gate row |
| MID | as NARROW | as NARROW |
| WIDE | 24 B on x86-64, the same ledger row | as NARROW |

## What the library does not do

- It keeps no buffer per subscriber, and no ring for a peer that keeps up.
- It never blocks a sender on a socket, and never closes a peer for being slow: that is the
  application's liveness check.
- It does not re-send a dropped frame. A dropped newest-value frame is followed by the vertex's
  current value; a dropped STREAM frame, or one of a subscription above the written vertex, is
  not.

## Pitfalls

- **Symptom:** a slow peer misses intermediate values of a field. **Cause:** a depth-1 lane keeps
  only the newest frame, by design. **Fix:** give the sending vertex a STREAM depth if every value
  matters, and size it.
- **Symptom:** a full control lane sheds replies. **Cause:** forwarded records or replies to
  other links share it with no bound. **Fix:** move bulk forwarding to its own vertex, so it gets
  a lane.

## Where the rules live

**Normative source:** [v1 §1](../../spec/v1.md#1-scope) leaves the transport below the TLV to
its binding, so the egress is the reference implementation's and not normative; the frames it
carries are [v1 §3](../../spec/v1.md#3-wire-format).

**Exercised by:** `egress_test`, `egress_lock_count_test`, `egress_inversion_test`,
`ws_reply_backpressure_test`, `tcp_reply_backpressure_test`.

Next concept: [At the socket](socket.md). Go deeper:
[reference 22 §3.4](../../reference/22-backpressure-and-sizing.md#34-mixed-control--stream-on-one-link),
then the [transport module's egress](../../modules/transport.md#the-egress), then
[v1 §1](../../spec/v1.md#1-scope).
