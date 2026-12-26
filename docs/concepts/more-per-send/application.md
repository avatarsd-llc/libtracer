# In the application: batches, flushes and the receiving vertex

## In one paragraph

The cheapest merges are the ones the application makes, because it knows what its data is. It
can compose many samples into one BATCH value, so they share one frame, one route walk and one
ring entry. It can choose its verb: `write` delivers every write, while a run of `assign` calls
followed by one `propagate` delivers once from a plain vertex, the newest value. From a STREAM
vertex the same flush sends every owed entry, one frame each, so it merges nothing on the wire.
And the consumer chooses what its own receiving vertex keeps: a STREAM ring of every entry, or
only the newest value. These three choices, the verb, the batch and the receiving vertex's role,
decide what a subscriber sees. The subscription's delivery-class bits decide nothing, and
delivery classes are being removed
([#2164](https://github.com/avatarsd-llc/libtracer/issues/2164), remove the unused
delivery_class bits).

## The picture

```{mermaid}
:caption: "Legend: purple = application, green = vertex. Three ways to send five samples."
flowchart LR
    accTitle: Five samples sent three ways
    accDescr: Five write calls give five deliveries. Five assign calls then one propagate on a plain vertex give one delivery of the newest value; on a STREAM vertex the same flush gives five deliveries, one frame per owed entry. One BATCH record composed from the five samples and written once gives one delivery that carries all five.
    A([application]):::app -->|"5 x write"| V1("vertex"):::vertex
    V1 -->|"5 deliveries"| S1([subscriber]):::app
    A -->|"5 x assign, 1 x propagate"| V2("vertex"):::vertex
    V2 -->|"plain: 1 delivery, the newest. STREAM: 5 frames"| S2([subscriber]):::app
    A -->|"compose BATCH, 1 x write"| V3("vertex"):::vertex
    V3 -->|"1 delivery, 5 samples inside"| S3([subscriber]):::app
```

## When you need it

Compose a batch when per-sample framing dominates: an ADC sweep, a PWM timeline, a fixed-rate
capture, any array that is produced together. Use `assign` and `propagate` when only the
latest state matters and the consumer reads slower than you produce. Write one at a time when
each value is an event worth its own delivery, such as a control setpoint or a discrete command.
Make the receiving vertex a STREAM only when the consumer must see every entry.

## How it works

### Single writes, a flush, or a batch

| | `write` | `assign` then `propagate` | BATCH record |
| --- | --- | --- | --- |
| Merges | nothing: each write is a delivery | on a plain vertex, an unflushed run into one delivery; on a STREAM vertex, nothing | samples in time into one value |
| API | `graph_t::write(v, value)` | `graph_t::assign(v, value)`, then `graph_t::propagate(v)` | `tr::wire::compose_batch`, or `tr::wire::encode_packed_batch`, then `write` or `assign` + `propagate` |
| Default | the verb every example uses | none: the application calls `propagate` when it chooses | none: the application decides when a batch is full |
| Delivers | every write, in order | the newest value on a plain vertex; on a STREAM vertex, each owed entry as its own frame, in order | one value; the reader walks it with `tr::wire::read_batch` |
| Trades away | a frame and a route walk per value | the intermediate values, on a plain vertex | per-sample latency: a sample waits for its batch |
| Use when | each value is an event | the consumer needs the state, not the history | samples are produced together or at a fixed rate |
| Not when | the producer outruns the consumer and only the state matters | every intermediate value matters on a plain vertex | samples are rare, or each one must leave at once |

A batch is framed (one `VALUE` per sample) or packed (one block of `n x width` bytes), and
standalone or folded into a `propagate(v, emission_mode_t::FOLD)` branch write; on a uniform
stream its per-sample time costs 0 bytes. [Batching](../batching.md) covers the record, its
carriages and its read-back. Arrays have no other mechanism: they travel as a BATCH, or entry by
entry into a STREAM ring.

### What the receiving vertex keeps

```{mermaid}
:caption: "Legend: green = vertex, orange = ring. The receiver's role decides depth, not the sender."
flowchart LR
    accTitle: The receiving vertex's role decides what is kept
    accDescr: The same five deliveries reach two receiving vertices. A plain stored vertex keeps only the newest value. A STREAM vertex with depth 8 keeps all five in its ring, and when the ring is full it sheds the oldest entry on the best-effort arm or refuses the newest on the reliable arm.
    P("producer vertex"):::vertex -->|"5 deliveries"| N("plain vertex: keeps the newest"):::vertex
    P -->|"5 deliveries"| R[("STREAM vertex, depth 8: keeps all 5")]:::ring
    R -->|"full, best-effort (default): shed the oldest, counted"| R
    R -->|"full, reliable: refuse the newest, counted"| R
```

| | Plain vertex | STREAM vertex |
| --- | --- | --- |
| API | `register_vertex(path, role_t::STORED_VALUE)` | `register_vertex(path, role_t::STREAM)`, then `set_policy(v, {.retention = retention_t::N, .depth = n})` |
| Default | retention `LAST`: the newest value | retention `N` at depth 1; best-effort (`ring_reliable = false`); the graph's default ring source |
| Costs | one value | one ring entry per delivery, bounded in bytes by the vertex's own source |
| Trades away | intermediate values | RAM, and a write premium over the lock-free path |

The consumer owns the depth; nothing is asked of the producer and no depth crosses the wire.
[The STREAM ring](../graph/stream-ring.md) covers the ring, its arms and its gap signal.

### Delivery classes are being removed

A subscription carries two delivery-class bits, and **no class is honoured, including the one an
absent word decodes to.** The bits are decoded, stored and read back from `:subscribers[]`, and
nothing in the delivery path reads them. `delivery_class_honour_test` pins it: three edges that
differ only in their class bits see the same deliveries. What a class's name promises comes from
the verb, the receiving vertex's role and the sending vertex's egress lane depth
([In the egress](egress.md)). Delivery classes are being removed in v0.25.0 by
[#2164](https://github.com/avatarsd-llc/libtracer/issues/2164) (remove the unused delivery_class
bits); do not set them.

### Confirming a stream

A stream never acknowledges per frame. When a sender has to know what arrived, the receiving
application writes back one "received up to N" per batch, which costs one small write per batch
on the return path and no round trip waited on.
[Reference 18 §Confirming a stream](../../reference/18-composition-over-the-network.md#confirming-a-stream-none-a-per-op-reply-or-a-batched-watermark)
sets the three choices side by side.

## Cost

### Wire bytes

A BATCH saves a 4-byte header per sample when packed and spends 0 bytes per sample on time when
uniform; the table at 64 B, 1 KiB, 4 KiB and 16 KiB is in
[Batching §Wire bytes](../batching.md#wire-bytes). A flush from a plain vertex sends one frame where
`write` sent one per value; a flush from a STREAM vertex sends one frame per owed entry, the same
bytes as that many writes. A STREAM receiver adds no byte on the wire.

### Allocations

`compose_batch` allocates one head segment of about 196 B per batch, flat from 64 B to 64 KiB
per sample (`batch_compose_alloc_test`). A STREAM receiver draws one ring entry per delivery
from its own source; a plain vertex replaces its value.

### Latency

Measured by `bench_publish_leg`, one host, p50: `assign` alone, no subscriber, 69 ns; `write`
with one subscriber, 91 ns. Four writers on one STREAM vertex reach 0.08x to 0.42x of the
lock-free aggregate rate per round (`bench_writer_fanin`). Batching adds the wait the application
chooses before calling a batch full. No bench isolates the batch's own delivery; a
compose-and-propagate row in `bench_compose_net` would.

### Flash and RAM per target

| Target | RAM | Flash |
| --- | --- | --- |
| NARROW | no field, role or counter for batching or flushing; a STREAM ring at the receiver only, sized by the consumer | the batch functions, linked only if called; not gated separately |
| MID | as NARROW | as NARROW |
| WIDE | as NARROW | as NARROW |

## What the library does not do

- It does not decide when a batch is full or when to `propagate`. Those are the application's
  `if` statements; the retired `batch_count` and `batch_window_ns` keys are read by nothing.
- It keeps no buffer per subscriber, and the producer never queues.
- It does not honour a delivery class.

## Pitfalls

- **Symptom:** a subscriber that set a class bit still sees only the newest value. **Cause:** the
  bits select nothing, and its receiving vertex is plain. **Fix:** make the receiving vertex a
  STREAM of the depth you need.
- **Symptom:** the receiving ring refuses or sheds after you start batching. **Cause:** it was
  sized for samples, and one entry is now a whole batch. **Fix:** size the ring in bytes against
  the batch.

## Where the rules live

**Normative source:** [v1 §3](../../spec/v1.md#3-wire-format), which incorporates the batch
record in [reference 05 §User range](../../reference/05-protocol-tlvs.md#user-range-0x80--0xff)
and the subscription in
[reference 05 §0x04 SUBSCRIBER](../../reference/05-protocol-tlvs.md#0x04--subscriber); a
vertex's role, depth and arm are host state, with no wire surface.

**Exercised by:** `batch-composed-standalone`, `fold-carries-composed-batch`,
`history-depth-host-only`, `batch_test`, `batch_compose_alloc_test`, `propagate_fold_test`,
`delivery_class_honour_test`, `ring_pressure_test`.

Next concept: [In the egress](egress.md). Go deeper:
[reference 22 §3.5](../../reference/22-backpressure-and-sizing.md#35-high-rate-acquisition--recipe-c-compose--swap--push),
then [reference 05 §0x04 SUBSCRIBER](../../reference/05-protocol-tlvs.md#0x04--subscriber),
then [v1 §3](../../spec/v1.md#3-wire-format).
