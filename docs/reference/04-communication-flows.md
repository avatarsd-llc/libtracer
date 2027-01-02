# Reference 04 — Communication flows

> **Status**: descriptive. It explains v1 and the reference implementation; v1 wins.
> **Audience**: an implementer building the operation surface — the sequence-diagram catalog for
> every protocol-level flow, from a local read to a multi-hop remote write and its rejection.
> **See also**: [05-protocol-tlvs.md](05-protocol-tlvs.md) for the byte-precise TLV each flow
> carries; [ADR-0006 — read/write/await API, no
> connect](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0006-read-write-await-api-no-connect.md)
> for the API-surface rationale.

---

## The three primitive operations

The entire control and data surface is three operations. Every flow below decomposes into them.

| Primitive | Effect | Blocks? | Returns |
| ---- | ---- | ---- | ---- |
| `read(path)` | Fetch the last-known-value at `path` | No (configurable: blocks under `reliable`) | TLV view (ownership transferred to caller) or NOT_FOUND |
| `write(path, tlv)` | Push `tlv` to `path`, fan out to subscribers | No (back-pressure may queue) | OK or error code |
| `await(path)` | A one-shot subscription: the next write at `path`, local or below a connection vertex, ends it once | No (the application's waiter blocks, with its own deadline) | the value, to the record's sink; TIMEOUT from the waiter |

Subscriptions, QoS and ACL — every control surface — are encoded as **writes to fields under the `:` separator**. There is no separate `subscribe()`, `connect()` or `set_qos()` verb.

---

## Read

```
Caller                              Local router                Vertex
  |                                       |                       |
  | read("/sensor/temp")                  |                       |
  |─────────────────────────────────────>|                       |
  |                                       | resolve_vertex("/sensor/temp")
  |                                       |──────────────────────>|
  |                                       |                       |
  |                                       |                       |── lookup last-known-value
  |                                       |                       |
  |                                       | <─ TLV view ──────────|
  |                                       | (refcount += 1)       |
  | <─ TLV view (ownership transferred) ──|                       |
  |                                       |                       |
```

- A vertex with no last-known-value answers `STATUS=ERROR(NOT_FOUND)` (or NULL/None, per language binding).
- With `reliability = reliable` in the **subscription's** delivery policy ([RFC-0022](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.A — it was a per-vertex `:settings.reliability` knob until then, and nothing consumed it), a read MAY block until the next write, degenerating into `await`.
- Reading a control field (`:subscribers[]`, `:settings.X`, `:schema`) returns that field's current value. `:schema` answers with the vertex's introspectable schema whether or not data has ever been written.

---

## Write: publish and fan-out

```
Publisher              Local router            Vertex            Subscriber 1   Subscriber 2
   |                       |                     |                    |             |
   | write("/sensor/temp", VALUE{...})           |                    |             |
   |─────────────────────>|                     |                    |             |
   |                       | resolve_vertex     |                    |             |
   |                       |───────────────────>|                    |             |
   |                       |                     |── update LKV       |             |
   |                       | enumerate subs    <─|                    |             |
   |                       |───────────────────>|                    |             |
   |                       | <── [sub1, sub2] ──|                    |             |
   |                       |                                          |             |
   |                       |── view.refcount += 2 (one per subscriber) |             |
   |                       |                                          |             |
   |                       | dispatch view ──────────────────────────>|             |
   |                       |                                          |             |
   |                       | dispatch view ────────────────────────────────────────>|
   |                       |                                          |             |
   |                       |── publisher's reference released         |             |
   | <── OK ───────────────|                                          |             |
   |                       |                       (later, sub1 releases its view)  |
   |                       |                       (later, sub2 releases its view)  |
   |                       |                       segment refcount → 0, freed      |
```

Invariants:

- TLV ownership transfers from the publisher to the router on `write`. The publisher does not touch `tlv` after the call returns.
- The router clones (refcount-bumps) the view per subscriber. **No bytes are copied.**
- Each subscriber's queue holds the view; when the subscriber consumes and releases, its refcount drops.
- The backing segment is freed only when the last view is released.

One write propagates exactly **one hop plus upward bubbling**: the written vertex's own subscriptions, plus each ancestor's subtree subscription ([RFC-0005 — subtree subscriptions](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0005-subtree-subscriptions.md)), which is strictly rootward and therefore bounded by tree height.

---

## Delivery is terminal

A delivery landing on a target vertex T performs exactly the **target-local** effects of a write — the store per T's role (overwrite for a stored value, append for a stream), T's write-ACL gate, the `await` readiness wake, and T's own local reaction. It **MUST NOT** re-dispatch to T's `:subscribers[]`, and it does not bubble from T ([RFC-0007 — delivery terminates at the target](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0007-delivery-terminates-at-target.md), accepted; implementation record [ADR-0051](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0051-delivery-terminates-at-target-no-dispatch-limits.md)).

Whether, when and with what value T's own subscribers are notified is exclusively the decision of the logic **behind** T: a controller reads its input ports and writes its output ports on its own execution; a handler re-emits when it chooses; a plain stored-value vertex simply holds the value ([ADR-0017 — in-band vertex creation, controller orchestration](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0017-in-band-vertex-creation-controller-orchestration.md)).

This is why the two-hop wiring the formation model uses reads as a pipeline rather than as an amplifier:

```
write /A/sensor:subscribers[]     += SUBSCRIBER{ target = /B/ctrl/0/in }
write /B/ctrl/0/out:subscribers[] += SUBSCRIBER{ target = /B/actuator }
```

A sample written to `/A/sensor` is delivered into `/B/ctrl/0/in` and stops there. The controller behind `/B/ctrl/0` runs, and *its* write to `/B/ctrl/0/out` is a new write — a fresh instance of the fan-out flow — which is what reaches `/B/actuator`. An implementation that instead re-fans on delivery turns those two lines into an unbounded loop the moment the controller's output is wired back anywhere upstream. (The wiring itself is described at [13-network-formation.md](13-network-formation.md).)

Consequences:

- **Dispatch-level subscription cycles are impossible by construction.** No depth cap, hop counter, drain queue or deduplication mechanism exists in the delivery plane, and none is needed. Depth caps are synthetic limits that silently truncate legitimate deep chains; detecting suspicious wiring (feedback loops, dead chains) is design-time analyzer tooling, not runtime enforcement.
- **Chains do not relay.** With `A→B` and `B:subscribers→C`, a write to A does **not** reach C. Subscribe C to A directly — one subtree subscription covers a whole subtree with one edge — or make B a controller or handler whose logic re-emits.
- **The target-perspective claim holds.** A delivery is indistinguishable from a direct write *at the target*: same store, same ACL gate, same readiness. What is not part of delivery is the *continuation* of propagation.

**How a remote delivery learns its chain** ([RFC-0029](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0029-one-path-primitive.md) §7). A delivery is `FWD{WRITE, src = empty}` and has no reply leg, so a subscription edge learns its chain elsewhere. A subscribe request that crosses hops accumulates the reverse chain unconditionally: each forwarding hop prepends its element for the link the request arrived on, as a PAIR or as NAMEs, to the request's `PATH_REF_REVERSE` child, and the responder stores it beside the canonical return route. An edge that holds no chain — a mount-routed subscription whose record spelled its target, whichever door made it, or a permanent edge after its link went down — learns on its **first fire**: that one delivery carries a non-empty `src` naming its node's reply endpoint with a reply token in the tail, the terminus answers with a reply write whose `0x15` child carries the forward chain, and every later delivery is `src`-empty again. A refused chain is a drop; the edge falls back to its canonical route on the next delivery and re-learns. *Implementation status:* the reverse chain is accumulated with no flag (#2245, learn the PAIR chain with no flag); the first-fire learn is not implemented.

`dst`-monotonicity of `FWD` routes is a separate property of a separate plane: it bounds how far a **remote operation** travels between nodes ([07-host-embedding.md](07-host-embedding.md) §loop safety), whereas terminal delivery bounds how far a **subscription** propagates within a graph. Neither implies the other, and an implementation needs both.

Each edge carries exactly one `target`, and the target is **subscription-unaware**: a delivery looks like a direct write, and the target cannot tell which subscription, or that any subscription, produced it. Several subscriptions may fan into one target; they resolve by the target's role (overwrite for a stored value, append for a stream), not by the target arbitrating. The target's own write `:acl`, plus any firmware arity, gates fan-in, so a single-input sink refuses a second writer with no orchestrator present. The target grows no source machinery, yet its data can span a scalar to a rope or stream.

---

## Await: a one-shot subscription

```
Application                   Vertex (local, or the remote's below a door)
   |                              |
   | await(path, record)          |
   |─────────────────────────────>|── install a :subscribers[] entry, one_shot
   | <── returns at once ─────────|
   |                              |
   ...                            ... the application's waiter blocks, or not ...
   |                              |
   |                              | <── publisher write happens
   |                              |── clear the entry, deliver once
   | <── the value, to the sink ──|
   |                              |
```

`await` installs an entry with `delivery_policy` bit 8 (`one_shot`,
[RFC-0030](../spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§10.4). The producer removes it in the step that emits its first delivery, so no second delivery
leaves, and of two racing writes exactly one delivers. libtracer never waits and reads no clock:
a synchronous await is the application waiting on the record (the std block's `posix_waiter_t`,
[#3713](https://github.com/avatarsd-llc/libtracer/issues/3713)) with a deadline on its own clock,
and a deadline that passes first cancels the record and answers `TIMEOUT`.

**There is no remote `await` operation.** On the wire, opcode 2 is retired, and a terminus answers
an `AWAIT` that asked for a reply with `ERROR{tr::schema::type_mismatch}` and drops one that did
not ([05 §Reserved range](05-protocol-tlvs.md#reserved-range-0x0f--0x1f)). An await below a
connection vertex is an ordinary `:subscribers[]` append with the `one_shot` bit and no `PATH`,
whose `src` ends in two reply tokens: the await's own, which the entry's one delivery is matched
to, then the append's, whose answer is the entry's identity. A cancel clears the entry by that
identity; an entry nobody clears goes when it fires once (a late reply, dropped) or with its link.
The terminus holds no waiter, no deadline and no parked reply: the only state is the entry, on
the producer, charged as every entry is.

A subscriber that wants persistent, callback-driven delivery uses **subscribe via field-write** (next flow), not repeated `await` calls.

---

## Subscribe via field-write

```
Subscriber              Local router        Publisher's vertex
   |                       |                       |
   | tlv_t *sub = tlv_new_subscriber(            |
   |     target_path = "/local/handler",         |
   |     settings   = {delivery_policy=0}        |  ; absent/0 = best-effort, no latch
   | );                                            |
   |                       |                       |
   | write("/sensor/temp:subscribers[]", sub)    |
   |─────────────────────>|                       |
   |                       | resolve_field        |
   |                       |─────────────────────>|
   |                       |                       |── allocate next free slot N
   |                       |                       |── store SUBSCRIBER TLV at slot N
   |                       |                       |── update :schema
   |                       | <── slot index N ────|
   | <── OK (slot N) ─────|                       |
   |                                                |
   ...                                              ... future writes to /sensor/temp
   ...                                              ... fan out to /local/handler
```

Effects once the subscribe write returns:

- A SUBSCRIBER TLV exists at `/sensor/temp:subscribers[N]`.
- Every future write to `/sensor/temp` produces a delivery to `/local/handler`, a path resolved from the publisher's root, carrying the publisher's payload — and, per the previous section, stops there.

The SUBSCRIBER TLV layout is defined in [05-protocol-tlvs.md](05-protocol-tlvs.md) §`SUBSCRIBER`.

There is no `subscribe()` verb — a subscription **is** a control-plane field-write of a `SUBSCRIBER` into `:subscribers[]`. A remote append answers the entry's identity, its slot and a generation (a replace answers the identity it installed), and a retry of the same append answers the same entry instead of adding a second one, so subscribing, retrying and unsubscribing by identity each take one round trip ([05-protocol-tlvs.md](05-protocol-tlvs.md) §entry identity). Over a transport the same write arrives as an `FWD{WRITE}`. Its record may omit the target, which means the writer: the producer composes the path back from the request's `src`. That binds a *remote* subscriber, after which the producer fan-out streams deliveries back (see [05 §Producer fan-out](05-protocol-tlvs.md#producer-fan-out-to-remote-subscribers)):

```{mermaid}
sequenceDiagram
    accTitle: Subscribing by writing a SUBSCRIBER record
    accDescr: The subscriber writes a SUBSCRIBER with a target and qos to /sensor/temp:subscribers[] on the producer node, which field-writes it into slot N of the vertex and acknowledges, with a reply write when the subscriber is remote. Later writes to /sensor/temp fan out to that slot, by local re-dispatch or by FWD WRITE to a remote subscriber.
    autonumber
    participant App as Subscriber
    participant N as Producer node
    participant V as /sensor/temp
    App->>N: write("/sensor/temp:subscribers[]",<br/>SUBSCRIBER{ target, qos })
    N->>V: field_write → store SUBSCRIBER at slot N
    V-->>N: ok
    N-->>App: ack (when remote, a reply write: FWD{WRITE} to src, VALUE slot and generation)
    Note over App,V: future writes to /sensor/temp fan out to the slot —<br/>local re-dispatch, or FWD{WRITE} (chain delivery) to a remote subscriber
```

---

## Unsubscribe via field-write

```
Subscriber                              Publisher's vertex
   |                                          |
   | write("/sensor/temp:subscribers[3]",     |
   |       STATUS{ok})                        |
   |─────────────────────────────────────────>|
   |                                          |── slot 3 cleared
   |                                          |── update :schema
   | <── OK ──────────────────────────────────|
```

An indexed write to `:subscribers[N]` is resolved by **what it carries**, not by the index alone: the empty-`STATUS` sentinel clears the slot, a `SUBSCRIBER` replaces the slot's edge, anything else answers `TYPE_MISMATCH` and leaves the slot untouched ([02-graph-model.md](02-graph-model.md) §writing `:subscribers[N]`).

After a clear:

- A cleared slot receives no further fan-out from the parent vertex.
- Slot index N may be reallocated by a future `subscribers[]` append.
- An address that names the entry by its generation, `:subscribers[N]` plus the generation the append answered, no longer reaches slot N: a read, a replace or a clear through it answers `tr::path::not_found` ([05-protocol-tlvs.md](05-protocol-tlvs.md) §entry identity).
- In-flight TLVs dispatched before the clear but not yet consumed from the subscriber's queue are NOT recalled. A subscriber may receive a few more TLVs after the unsubscribe call returns.

The subscribe write needs `READ` on the publisher's vertex and `WRITE` on the target, tested once, when the edge is admitted; the same two rights let any party clear it ([RFC-0036](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md) §3.4, as amended). The edge then delivers until it is cleared or its lifetime ends ([05 §Entry lifetime](05-protocol-tlvs.md#entry-lifetime)), and each delivery into a local target is gated by `WRITE` under the subject the edge was admitted under. When that subject's `READ` ends afterwards (an ACE's `expires_ns` passes, or an `:acl` write withdraws it), the application clears the edges admitted under it with `graph_t::expire_subscriptions()`, which judges each edge as a read under that subject would be judged and needs no slot numbers ([05-protocol-tlvs.md](05-protocol-tlvs.md) §`0x0A`, What an expiry bounds).

---

## Storage policy is declared owner-side — there is no flow

```
Owner (host API, no wire)         Vertex
   |                                |
   | g.set_policy(v, {N, 8})        |
   |───────────────────────────────>|
   |                                |── (the next store trims to the new depth)
   |                                |

Peer                              Vertex
   |                                |
   | write("/sensor/temp:settings.history_keep_last",
   |       VALUE{u32=8})            |
   |───────────────────────────────>|
   | <── ERROR{tr::schema::not_found} ──|
```

The vertex's `:settings` **core namespace is empty** ([RFC-0022](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.B): every flat knob name
answers `SCHEMA_NOT_FOUND`, on read and on write, caller-independently. The two survivors of the
old knob set are declared through the host API — `vertex_policy_t::retention` for the STREAM ring depth
(§3.C) and `vertex_policy_t::share_hint` for the copy-or-share hint (Amendment 3, which replaced
[RFC-0028](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0028-lean-value-path.md) §5.3's byte threshold, itself the successor of the §3.D pin ratio) — and **neither has any wire surface at all**. A declaration applies to the **next** store; in-flight dispatches are not
re-evaluated.

A declaration reaches exactly the vertex it names. **Nothing is inherited** (§3.F): no subtree
push, no ancestor walk, and no propagation question when a parent is reconfigured after its
children exist.

**The vertex an owner declares depth on is the vertex that holds the ring — the RECEIVING one.**
A producer never queues ([RFC-0025](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0025-stream-class-values.md)
§4.6.1, Amendment 2): its writes are always the lock-free path, and there is no fan-out-edge ring
to configure. A consumer that wants depth makes **its own target vertex** a STREAM and declares
depth there, bounded in **bytes** by that vertex's **own** injected source. So there is no flow
here for the same reason twice over: the declaration is host-side, and the party declaring it is
the party that owns the memory. Under overload the receiver ring is where the pressure contract
binds — best-effort sheds oldest with `FLOW_ADDRESS_SHIFT_GAP` and accounting, reliable answers
`FLOW_BACKPRESSURE` back to the producer, which slows to the consumer's rate.

`settings.app.*` is the only writable namespace below `settings` (RFC-0010 §A), and there is no
atomic multi-field settings write: writes are per-field, and a bare `:settings` write resolves
nothing.

**Delivery** policy is not written here at all — it belongs to the subscription, and travels in
its `SUBSCRIBER` record (§Subscribe via field-write).

---

## Multi-hop FWD forwarding

A remote operation rides an **`FWD`** frame that carries its own route ([RFC-0004 — remote operation addressing](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0004-remote-operation-addressing.md), implemented per [ADR-0035](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0035-implementing-rfc-0004-remote-operation-addressing.md)): `dst` holds the remaining hops and shrinks by a whole `net/<module>/<name>[/<peer>]` mount run per hop (RFC-0014 S2a), not one NAME; `src` accumulates the same run as the way back. A remote endpoint is addressed by path-suffix through a transport vertex ([ADR-0027 — transport and connections are vertices](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0027-transport-and-connections-are-vertices.md)) — see [13-network-formation.md](13-network-formation.md) and [CONTEXT.md §Path-as-route](../../CONTEXT.md). Each node plays one of two roles per frame, decided by whether the **leading** `dst` segments
match one of its mount runs (longest first) — not by the first segment alone:

- **Forward hop** — the leading `dst` segments match one of this node's transport mount runs. The hop reads roughly three TLV headers **by offset**, with no decoded tree; a **single-link (contiguous)** frame gathers into a stack array of layout-derived size and allocates nothing on the hop (CI-gated at zero allocations for that arm; the gate covers the hop's own work against a stub link, not the shipping transport's `iovec` table, which spills to the heap above 16 spans), while a **multi-link rope** frame draws its scatter-gather table from the injected receive source, because the sub-span count is the sender's choice and is known only at run time. It strips that whole leading mount run from `dst`, prepends the inbound link's own mount run to `src`, and scatter-gather-sends the result: stack-built replacement heads plus untouched views over the original frame bytes.
- **Terminus** — the leading `dst` segments name a local, non-transport vertex. The frame is arena-decoded into a flat pre-order array of span nodes over the frame bytes, drawn from an injected **nothrow** block source (see [09 §where the wire decode draws from](09-memory-substrate.md)); the operation is applied to the local graph, and, when `src` is not empty, the reply write's head is direct-emitted into one exactly-sized segment and sent over the link the request arrived on.

Exhaustion of the terminus decode budget is a **reject**, never an allocation failure and never an abort: the decode answers `tr::tlv::nesting_too_deep`, RFC-0006's "exceeds this receiver's decode resources" ([ADR-0065 — failable allocation gets its own seam](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0065-failable-allocation-gets-its-own-seam-block-source.md)). Nesting depth has no protocol constant; it is whatever the receiver's injected decode resources permit ([RFC-0006 — resource-bounded nesting depth](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0006-resource-bounded-nesting-depth.md)).

```{mermaid}
sequenceDiagram
    accTitle: One FWD operation through a forward hop
    accDescr: The client sends FWD with dst /h/sensor/temp to the forward hop. The hop reads about three headers by offset, with no decoded tree and no heap allocation for a contiguous frame, demuxes the leading dst mount run to a transport child, strips that run, prepends its inbound-link mount run to src and scatter-gather sends to the terminus. The terminus arena-decodes the frame, applies the read or write to the local vertex, and direct-emits one reply write, a FWD WRITE to the accumulated src with an empty src of its own, back over the arrival link. The hop routes the reply by the same step: its empty src stays empty and its reverse child gains the hop's element. At the client the reply's token names the pending request, which it ends.
    autonumber
    participant C as Client node
    participant H as Forward hop
    participant T as Terminus node
    C->>H: FWD{op, dst=/h/sensor/temp, src=/~oT, payload?}
    Note over H: offset dispatch — read ~3 headers by offset,<br/>no decoded tree, zero heap allocations for a<br/>contiguous frame, injected receive source for a rope
    H->>H: leading dst mount run → transport child<br/>(child-registry demux)
    H->>T: strip leading dst mount run · prepend inbound-link mount run to src (/c/~oT)<br/>scatter-gather send: stack heads + untouched frame views
    Note over T: leading dst segments name a local vertex → terminus
    T->>T: arena-decode the frame into a flat<br/>pre-order array of span nodes
    T->>T: apply the operation — read or write —<br/>to the local vertex
    T->>H: FWD{WRITE, dst=/c/~oT, src=[], outcome, 0x15{T}}<br/>direct-emitted into one exactly-sized segment
    Note over H: the reply routes by the same per-hop step:<br/>its empty src stays empty, 0x15 gains H's element
    H->>C: FWD{WRITE, dst=/~oT, src=[], outcome, 0x15{H, T}}
    Note over C: the token names a pending request:<br/>matched on the link its request used, ended once
```

Invariants:

- **Forwarders are stateless.** There is no per-request table: the forward route is the shrinking `dst` and the return route is the growing `src`, both carried in the frame. A hop may reboot mid-operation and the reply routes regardless. *Scope of the claim ([RFC-0029](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0029-one-path-primitive.md) §9.1): a hop holds **no hard state** — nothing whose loss changes an answer — and no per-request state, ever. A learned chain of PAIR elements, held by the origin or by a subscription edge, is soft: a stale one costs one refused operation (`tr::path::not_found`) and the holder re-sends against the canonical string it still holds. A stream delivery is chain delivery and leaves no per-flow state on the hops, so the reboot property above holds for it too. It carries an empty `src`, so a stale element in its chain is dropped at that hop with no answer; the edge's chain is cleared by a departure (RFC-0029 §8) and its next fire learns again (§7.2). A minting hop holds no per-flow state either.*
- **Loop-free by construction.** `dst` is consumed monotonically per hop, so a delivery travels exactly as far as its explicit route and no further — a physical cycle is harmless per-op, not rejected (there is no revisit check). No dedup state exists anywhere on the path; parallel links to one peer are *different explicit addresses* (deliberate redundancy), not auto-multipath.
- **The payload bytes never move on a forward hop.** Only the two route PATHs are rewritten; the rest of the frame is sent as views over the inbound bytes.
- **A reply is a write and expects no reply** ([RFC-0030](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.3): it is a `WRITE` to the request's `src`, with an empty `src` of its own, and routes hop by hop along that return route to the requester's reply endpoint. Its `0x15` child grows by each node's part of the **forward** route — a PAIR where the node can issue one, its NAME run where not, never nothing — so the requester learns the chain it spells its next request with (RFC-0030 §8.7).
- **Replies carry no ordering promise, and none is needed** *(informative)*. Nothing in the spec orders the replies on one link: a request forwarded across a mount answers later than a local one sent after it, and overtaking is normal. `FWD` carries no correlation field; each request's `src` ends in a **reply token** the requester minted, and the reply's `dst` ends in the same token. The requester matches a reply by that token, and only when it arrives on the link, and from the peer, its request used ([RFC-0030](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.2, [05 §`0x0F`](05-protocol-tlvs.md)). Arrival order plays no part, so any number of requests may be outstanding on one link; a reply that matches nothing is dropped and counted.

---

## Address-shift fanout

A publisher splits a logical message across N child endpoints with a shared timestamp; subscribers either process slices independently or assemble per group.

```
Publisher                  Router                  Subscriber on parent vertex
   |                          |                       /camera/frame  (subtree subscription)
   |                          |                                    |
   | for i in 0..N-1:         |                                    |
   |   write("/camera/frame/<i>", VALUE{ts=T, bytes=slice_i})       |
   |─────────────────────────>|                                    |
   |                          |── resolve concrete path             |
   |                          |── bubble to parent's subscription   |
   |                          |   (RFC-0005 vertical bubbling)      |
   |                          |── dispatch view ──────────────────>|
   |                          |                                    |── enqueue
   |                          |                                    |   (assemble or stream)
   ... continues for all N slices ...
```

Subscriber assembly follows `:settings.address_shift.*` — see [03-addressing.md](03-addressing.md) §address-shift slicing.

---

## Link departure evicts edges

There is no per-subscriber liveness: no heartbeat, no deadline engine, no liveness checker and no `:liveness.*` field, and the library reads no clock that such a checker would need. A subscriber that stops consuming is noticed only through its link: a link that departs evicts its temporary edges (below), and a frozen peer is closed by a check each transport runs on the application's `now` ([#2198](https://github.com/avatarsd-llc/libtracer/issues/2198)).

A **link** dropping — a TCP or WS peer disconnecting, a QUIC or WebTransport connection closing. Every subscriber edge that delivers over that link stops at once. The runtime evicts the **temporary** ones, the default, in one sweep: each is cleared and its slot freed for reuse, **without** retiring the target vertices themselves ([RFC-0009 — vertex removal and subscriber eviction](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0009-vertex-removal-and-subscriber-eviction.md) §D; see [02-graph-model.md](02-graph-model.md) §Vertex lifecycle). This keeps a crashed or departed peer from pinning delivery slots. An edge whose record sets `permanent` stays in its slot and pauses: nothing is queued for it, and it delivers the next write once the link is up again. An edge whose target is a vertex on the producer has no link in its path, so no departure touches it, also when the peer that wrote it leaves ([05 §Entry lifetime](05-protocol-tlvs.md#entry-lifetime)). Connectionless kinds (UDP) and buses (CAN) fire no departure; there the application judges a silent peer itself, from the `now` it passes in ([18](18-composition-over-the-network.md) §Partition).

---

## Backpressure and rejection

Memory exhaustion is the first failure a constrained node meets, and it is a **flow** outcome rather than a fault: an exhausted injected resource yields a value, never an abort and never a silent fallback to a resource the host did not offer. Four distinct sites can run out, and they answer differently.

```{mermaid}
sequenceDiagram
    accTitle: Where a write meets each memory bound
    accDescr: A client sends FWD WRITE to dst /b/sensor. If the link RX backend is exhausted while reassembling, the frame is drained and counted as a drop with no reply, since no route is known yet. If the decode budget is exhausted, the frame is rejected as tlv nesting too deep. If the value backend is exhausted, the write is rejected as backpressure, and the client gets a reply write carrying a top-level ERROR. A success reply too large to assemble becomes an addressed ERROR backpressure reply on the same link, never a silent drop.
    autonumber
    participant C as Client node
    participant L as Link (receiver side)
    participant D as Decode
    participant V as Vertex store
    C->>L: FWD{WRITE, dst=/b/sensor, src=/~oT, payload}
    L->>L: reassemble into a segment from the RX backend
    Note over L: ① RX backend exhausted →<br/>drain the frame's bytes, count a drop,<br/>NO reply (no route is known yet)
    L->>D: complete frame
    Note over D: ② decode budget exhausted →<br/>reject: tr::tlv::nesting_too_deep
    D->>V: apply the write
    Note over V: ③ value backend exhausted →<br/>reject: tr::flow::backpressure
    V-->>C: FWD{WRITE, dst=/~oT, src=[]}<br/>ERROR{ VALUE u16 LE }
    Note over V,C: ④ a SUCCESS reply too large to assemble<br/>becomes an addressed ERROR backpressure reply<br/>on the same link — never a silent drop
```

| Site | Condition | What the peer observes |
| ---- | ---- | ---- |
| ① Link receive | The receive backend cannot allocate a segment for the reassembled frame | Nothing. The frame's bytes are drained, a drop is counted, and no reply is emitted — the route to reply along has not been parsed yet |
| ② Decode | The receiver's injected decode resources cannot hold the open-node state or the node array | The codec classifies the refusal `tr::tlv::nesting_too_deep` — RFC-0006's "exceeds this receiver's decode resources" — and that is what the terminus COUNTS on (`arena_dropped`). What goes on the wire is an **addressed** reply write carrying `ERROR{tr::flow::backpressure}`, built on the stack from the request's own bytes ([#1612](https://github.com/avatarsd-llc/libtracer/issues/1612)) — the arena that refused cannot fund the reply, and nothing else is asked to; routes too long for the stack store are a counted drop, nothing sent ([#2480](https://github.com/avatarsd-llc/libtracer/issues/2480)) |
| ③ Store | The vertex's value backend has no free slot, or the value exceeds a slot | A reply write carrying `ERROR{tr::flow::backpressure}` |
| ④ Reply assembly | The reply's link table or head segment cannot be allocated | An **addressed** reply write carrying `ERROR{tr::flow::backpressure}`, routed back along the accumulated `src` on the same link |

An addressed answer goes only to a request whose `src` is not empty: an unacknowledged write is
refused in silence at every site.

Rules that hold at every site:

- **Exhaustion is a value.** A rejected operation MUST return an error; it MUST NOT throw, and on a build without exceptions it MUST NOT abort. This is what makes a bounded node's memory ceiling the host's injected resource rather than a hidden global heap. ⚠️ *The reference implementation does not yet meet this everywhere*: the second step of the `try_reserve` probe ([#850](https://github.com/avatarsd-llc/libtracer/issues/850)) still allocates through a throwing path, so a `-fno-exceptions` node can still abort on it. (The route-handle label tables were a second until [#603](https://github.com/avatarsd-llc/libtracer/issues/603) moved them onto the failable substrate, and [#1951](https://github.com/avatarsd-llc/libtracer/issues/1951) deleted them with `COMPACT`. The CAN egress window vector was a third until [#1110](https://github.com/avatarsd-llc/libtracer/issues/1110) deleted the table outright — `can_framing.hpp` derives each window from the payload length, the mode and the index, so the framing allocates nothing and cannot fail.) The rule stands; the residual is a conformance gap, not an amendment to it. Its corollary at a terminus: **the reply must not need the memory that just refused.** A refusal answered through the seam that refused it is not an answer — the terminus therefore builds its `tr::flow::backpressure` reply on the stack, from the request's own route bytes, through no allocator at all ([#1612](https://github.com/avatarsd-llc/libtracer/issues/1612)): the one addressed-error builder writes it into a 384 B stack store whose overflow refuses ([#2480](https://github.com/avatarsd-llc/libtracer/issues/2480)). A request whose `src` cannot be located in the raw frame has nowhere to reply to and stays a counted drop, and so does one whose routes are too long for that store.
- **No silent fallback.** A store whose injected pool is exhausted rejects rather than allocating from somewhere else. A silent fallback would breach the bounded-memory guarantee the host bought by injecting the pool.
- **A reply is preferable to a drop where a route exists.** Site ④ exists because a dropped reply is indistinguishable from a dead session: a client waiting on a deadline tears the session down and redials, the redial re-primes the same oversized reply and fails the same way, and the peer stays wedged. An addressed error is a shape the client handles, and the error frame is small enough to allocate on exactly the fragmented heap that could not build the large one.
- **Backpressure is reported, not policed.** The protocol specifies the error reporting, not the policy: an implementation may drop, queue, or block, and it may count drops per link.

**This is a divergence, not a settled rule.** The four sites above answer arena and allocation exhaustion with **different error concepts** — a decode budget exhausted is classified `tr::tlv::nesting_too_deep` by the codec but answered `tr::flow::backpressure` on the wire at the router's terminus ([#1612](https://github.com/avatarsd-llc/libtracer/issues/1612)), a store exhausted answers `tr::flow::backpressure`, and a decode invoked from a branch write cannot distinguish "the value did not parse" from "the arena ran out" and answers `tr::schema::type_mismatch` for both. A second implementer therefore cannot infer *which* resource ran out from the error concept alone. The conformance suite must either **pin one concept per site** or **declare the mapping open** and stop testing it; the choice is not made. The per-consumer divergence is catalogued at [09-memory-substrate.md](09-memory-substrate.md) §how the consumers answer.

---

## Network partition and recovery

```
Forwarder             Transport module      External peer
   |                       |                      |
   | (steady-state)        |                      |
   | <── data ─────────────|<───────── data ──────|
   |                       |                      |
   |                       | (session dies: TCP RST, WS close, QUIC close)
   |                       |── link down          |
   |── evict every temporary edge that            |
   |   delivers over it (evict_link_edges);       |
   |   permanent ones pause                       |
   |── owner publishes the connection's           |
   |   link state (DORMANT)                       |
   |                                              |
   ... time passes ...                            ...
   |                                              |
   |                       | (the link re-dials, or the peer dials back)
   |                       |<──────── reconnect ──|
   |                       |── link up            |
   |── owner publishes link state (UP);           |
   |   nothing is re-emitted                      |
   |── permanent edges deliver the next write;    |
   |   the application re-applies the             |
   |   temporary ones on UP                       |
```

A reconnect restores the link, and the permanent edges over it deliver from the next write on; nothing is re-emitted. A temporary edge is gone, and its subscriber receives nothing until the subscription is applied again. That is the application's job, on the next `UP` ([18](18-composition-over-the-network.md) §Partition). With the self-heal engine (`kSelfHealLinks`) a lost socket under an engine-managed `DIAL` link is repaired beneath the registered link and every edge survives; that is not the default build ([13](13-network-formation.md) §link liveness).

There is no automatic graph-state merge and no timestamp comparison. A vertex holds the last write that reached it: if both sides wrote during the partition, the later arrival wins, whatever its timestamp ([ordering](../concepts/concurrency/ordering.md)). A timestamp is per producer and is not comparable across nodes.

Cluster consensus, CRDTs and vector-clock causality are explicitly **out of scope** for v1. Layer them above libtracer if needed.

---

## Auxiliary flows

### Schema discovery

```
Caller                              Vertex
   |                                   |
   | read("/sensor/temp:schema")       |
   |──────────────────────────────────>|
   | <── POINT (PL=1) {                |
   |       NAME "temp"                  |
   |       SETTINGS (PL=1) { }          |  ; the synthesized protocol part: EMPTY
   |       NAME "doc"                   |  ; the intent document, iff installed
   |       VALUE <UTF-8 document>       |  ; (RFC-0010 Amendment 5), verbatim
   |       NAME "app"                   |  ; the owner part, iff a descriptor
   |       SETTINGS (PL=1) {            |  ; table is installed
   |         NAME "setpoint"            |
   |         SETTINGS (PL=1) { ... }    |
   |       }                            |
   |     } ───────────────────────────|
```

`:schema` is the introspection root. Tooling — a live-graph browser, a conformance test, a code generator — walks `:schema` on every vertex of interest. A field absent from the emitted schema is a field the vertex does not answer to; the schema is the authority, not a documented field table.

The synthesized protocol part enumerates the implemented `settings.*` knobs, and there are none ([RFC-0022](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.B) — so it is empty, and therefore complete. The empty `SETTINGS` is emitted rather than omitted, so a generic renderer walks the same record shape whatever the vertex declares.

The `doc` pair is the device maker's **intent document** ([RFC-0010](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0010-owner-app-fields-and-schema.md#amendment-5-2026-10-12--schema-carries-a-makers-intent-document-2105) Amendment 5): UTF-8 text, one per vertex, whose one normative key is the `contract` URI. A client that has never seen the vertex reads it to learn what the vertex is for; a client that already knows the device checks `contract` and parses nothing else. A vertex without one omits the pair.

### Vertex enumeration

```
Caller                              Local router
   |                                   |
   | read("/sensor")                   |
   |──────────────────────────────────>|
   | <── POINT (PL=1) {                |
   |       NAME "sensor"               |
   |       POINT child_temp            |
   |       POINT child_humidity        |
   |       ...                         |
   |     } ──────────────────────────|
```

Reading a parent vertex returns a POINT TLV whose children include a POINT for each sub-vertex, alongside the other metadata children the POINT specification defines ([05-protocol-tlvs.md](05-protocol-tlvs.md)). Browsing the graph is therefore ordinary reading:

```
read("/")              -> top-level children
read("/sensor")        -> sensors
read("/sensor/temp")   -> the temperature value
read("/sensor/temp:schema")  -> what fields exist
```

---

## Error propagation

Every flow that can fail answers with a status. On the wire that is an empty STATUS for success, or an ERROR: a reply write carries one at top level, and a STATUS body carries zero or more. Each ERROR carries a registered `tr::<concept>::<error>` identity as a u16, little-endian, in its first-child VALUE ([RFC-0002 — protocol error model](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0002-protocol-error-model.md) §C/§D). The registry is closed: applications never emit protocol errors. Codes are listed in [05-protocol-tlvs.md](05-protocol-tlvs.md) §error codes.

A caller sees an error through the **synchronous return** of `read`, `write` or `await` locally, as the operation's result. Remotely it sees it in the reply write to its request: a payload that is one top-level `ERROR{ VALUE u16 }`, not wrapped in `STATUS`, which the host API hands to the pending handle as the outcome's error. That path is complete and is what a conforming implementation must produce.

**Asynchronous** error notification — a subscriber learning about a transport-down event without polling — has **no ratified spelling**. The `:status` field this page once named is not a valid selector; a field read or write to it answers `tr::schema::not_found`, and the schema a vertex actually emits does not carry it (surface under review, [#584](https://github.com/avatarsd-llc/libtracer/issues/584)). When a spelling is ratified it is intended to be an ordinary subscription over the ordinary subscribe-via-field-write flow, with no special API; until then, such notifications reach a subscriber only as writes the publisher's own logic emits, or through the connection vertex's link state.

---

## The static-path write flow

> **Normative reference**: [../spec/v1.md](../spec/v1.md) §3.1.4.
> **See also**: [03-addressing.md](03-addressing.md) §static path handles; [05-protocol-tlvs.md](05-protocol-tlvs.md) §static / pre-encoded PATH TLV.

This is the MCU-friendly variant of `write`. The path's PATH TLV is encoded once — at build time or at init — and the hot path operates on a path **handle** (a pointer or a small index) rather than a string. There is no `snprintf`, no allocation and no parser walk on the publisher side.

### Init-time path encoding

```mermaid
sequenceDiagram
    accTitle: Registering a path once at startup
    accDescr: At startup the application calls tracer_path_register for /sensor/temp. The registry validates it against the addressing rules, allocates the PATH TLV bytes once in a long-lived segment and returns the handle h_sensor_temp. A build-time literal skips this phase, with its PATH TLV in .rodata.
    participant App as Application init
    participant Reg as Path registry
    participant Mem as Long-lived segment

    Note over App,Mem: Once at startup
    App->>Reg: tracer_path_register("/sensor/temp")
    Reg->>Reg: validate per addressing rules<br/>(segments, length caps, reserved chars)
    Reg->>Mem: allocate PATH TLV bytes once
    Reg->>App: path handle h_sensor_temp

    Note over App,Mem: For build-time literals,<br/>this entire phase is skipped —<br/>the PATH TLV is in .rodata.
```

A build-time literal skips the fallible runtime parse: the path constructor parses a string literal **once** at construction ([ADR-0054 — parse-once path constructor](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0054-path-t-parse-once-constructor.md)), so a literal path pays no per-call parsing, while a runtime string uses the fallible parse entry point. Registering that path once yields the hot-path vertex handle.

### Hot-path write through a path handle

```mermaid
sequenceDiagram
    accTitle: One write on the hot path
    accDescr: A publisher loads its path handle in one memory read and calls tracer_write with the value. Dispatch keys on the PATH bytes with no string parse and no allocation, stores the value as the last-known value of the vertex, enqueues a refcounted view for each of two subscribers and returns OK synchronously. The subscribers consume and release independently.
    participant Pub as Publisher (task / sample loop)
    participant Hnd as Path handle
    participant Disp as Router dispatch
    participant Vtx as Vertex
    participant S1 as Subscriber 1
    participant S2 as Subscriber 2

    Pub->>Hnd: load handle (1 memory read)
    Pub->>Disp: tracer_write(handle, value_tlv)
    Note over Disp: dispatch keyed on PATH bytes<br/>(no string parse, no alloc)
    Disp->>Vtx: store as last-known-value
    Disp->>S1: refcount += 1, enqueue view
    Disp->>S2: refcount += 1, enqueue view
    Disp-->>Pub: OK (synchronous return)

    Note over S1,S2: subscribers consume and<br/>release independently
```

The bytes flowing through the router are identical to the string-form write at the top of this document. The only difference is **where the path bytes came from** — a pre-encoded blob versus a freshly parsed string.

### Cross-mode equivalence

A subscriber registered against `/sensor/temp` in string form receives deliveries from a publisher writing through a static handle for `/sensor/temp`, and vice versa: [v1 §3.1.1](../spec/v1.md#31-static-path-handle-conformance) makes the two writes indistinguishable on the wire. Dispatch is keyed on canonical PATH TLV bytes, and both forms produce the same key.

```mermaid
flowchart TB
    accTitle: Three publishers, one dispatch key
    accDescr: A publisher with a build-time .rodata PATH TLV, one with a heap PATH TLV allocated once at init, and one that writes by string form, which is parsed and canonicalized, all reach the same dispatch table key, the canonical PATH TLV bytes, and so the same /sensor/temp vertex.
  subgraph PubBuild["Publisher (build-time path)"]
    P1[".rodata PATH TLV<br/>for /sensor/temp"]
    P2["tracer_write(P1, value)"]
    P1 --> P2
  end

  subgraph PubInit["Publisher (init-registered path)"]
    Q1["heap PATH TLV<br/>for /sensor/temp<br/>(allocated once at init)"]
    Q2["tracer_write(Q1, value)"]
    Q1 --> Q2
  end

  subgraph PubStr["Publisher (string-form, hosted)"]
    R1["tracer_write_str(&quot;/sensor/temp&quot;, value)"]
    R2["parse + canonicalize"]
    R1 --> R2
  end

  subgraph Router["Router dispatch"]
    KEY["dispatch table key:<br/>canonical PATH TLV bytes"]
  end

  P2 --> KEY
  Q2 --> KEY
  R2 --> KEY

  KEY --> Vtx["/sensor/temp vertex<br/>(same target for all three)"]
```

This diagram is the assertion behind [../spec/v1.md](../spec/v1.md) §3.1.1 condition (1): byte-equivalence on the wire after canonicalization.

### Cost envelope

The figures below are **estimated from instruction counts** for a Cortex-M4 at 100 MHz. They are not bench output, no committed benchmark targets this part, and they are not a number any implementation is required to hit — they exist to show the *shape* of the gap between the two forms.

| Mode | Per-write cost (Cortex-M4 @ 100 MHz, estimated from instruction counts) |
| ---- | ---- |
| Build-time literal handle | ~10 cycles to load the handle + ~30 cycles dispatch lookup = **~0.4 µs** |
| Init-registered handle | Identical: the handle's bytes live in heap rather than flash, but the access pattern is the same |
| String-form (`snprintf` + parse) | 1–10 µs depending on path depth and libc |

The same figures appear in [06-user-data-packing.md](06-user-data-packing.md) §MCU-friendly publishing; the two statements are one figure and must agree.

Neither flow is callable from an interrupt handler: no libtracer call is, because a write draws a block, may take a stripe lock and opens a reclamation bracket on the calling thread's records. A handler hands the sample to a task, which writes ([threads](../concepts/concurrency/threads.md)). The string form is fine on a hosted platform where the publisher runs in a worker thread.

### Errors specific to the static flow

A static-handle write can answer:

- `ERROR{tr::path::not_found}` — the handle is well-formed but the target vertex is unbound, for instance because a transport module that owned the vertex was unloaded. The handle's bytes remain valid; only the resolution failed.
- `ERROR{tr::path::in_use}` — only at init-time path registration, never on the hot path. A handle that survives init has been validated.

There is no invalid-path error on the hot path: invalidity is detected exclusively at encode time. That is the payoff of paying for validation once.

---

## Pitfalls

### `:subscribers` is addressed whole

`:subscribers` takes exactly one selector step. `[]` appends an edge and `[N]` addresses one slot; there is nothing *inside* a slot to address, because a SUBSCRIBER record is stored and served as one TLV, never member-wise. Any multi-step selector under it — `:subscribers[0].liveness.last_seen_ns`, or any mistyped tail at all — names nothing and answers `tr::schema::not_found`. The read half and the write half agree on this.

The failure mode this bound exists to remove is **silent data loss, not a rejected write**. Before the bound existed, the indexed arm was an unconditional clear: a write to `:subscribers[0].liveness.last_seen_ns` wrote nothing, **destroyed slot 0's edge**, and answered success — byte-identical to a legitimate `[0]` clear. An implementation that resolves the index before validating the remaining selector steps reproduces exactly this: it silently unsubscribes a third party and reports OK. Validate the selector shape *first*, and reject a multi-step selector before any slot is touched.

There is no per-subscriber liveness field to address under a slot: the `:liveness.*` names are not implemented and answer `tr::schema::not_found`.

### `:status` is not a field

Asynchronous status has no ratified wire spelling. A field read or write to `:status` answers `tr::schema::not_found`, and no vertex emits it in its schema. An implementation that publishes deadline, liveness or transport-down events by writing `/path:status` gets a rejection on every emission and its subscribers never see the event; one that subscribes to `/path:status` gets a rejection at subscribe time. The synchronous STATUS return from `read` / `write` / `await` is unaffected and is the only error channel that exists.

### Re-fanning on delivery

An implementation that treats an incoming delivery as an ordinary write *including its fan-out* — rather than as target-local effects only — creates a delivery plane in which subscription cycles exist. The visible symptom is not a subtle one: a two-line configuration wiring a controller's input and output produces an unbounded loop, and the usual reflex is to add a dispatch-depth cap, which then silently truncates legitimate deep chains. Delivery terminates at the target; there is no cap because there is nothing to bound.

### Reading the resource from the error concept

Exhaustion sites do not share one error concept, so an error identity does not tell a caller which resource ran out. `tr::schema::type_mismatch` from a branch write can mean either "the payload is not a well-formed tree" or "the decode arena was exhausted"; `tr::tlv::nesting_too_deep` means "this receiver's decode resources were exceeded", which is a statement about the receiver, not about the frame being illegal. An implementation that maps either onto "the peer sent garbage" and tears the link down will tear links down under memory pressure. Treat both as retryable against a receiver whose budget may recover, and do not infer frame validity from them.

### Waiting for a reply that a drop consumed

A frame rejected at the link's receive backend produces no reply, because the route to reply along has not been parsed yet. A client that treats reply timeout as session death redials, re-sends, and re-fails on the same exhausted backend. Reply timeout means "no answer arrived", not "the peer is gone"; back off before redialling, and do not treat a redial as a fresh chance at the same oversized operation.

## History

:::{dropdown} How the communication flows got here
- The deadline-expiry and per-subscriber liveness flows (a heartbeat checked by a timer) and the
  partition flow's timestamp last-write-wins and re-emit on reconnect were described as intent but
  never implemented; they were deleted, as the no-timers rule forbids the first and the code does
  neither of the others.
- The `:settings.deadline_ns` knob that used to accept writes nothing read was **removed** by
  [RFC-0022](../spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.E — a
  writable knob no code honours is worse than an absent one, which at least answers
  `SCHEMA_NOT_FOUND`.
- Since [RFC-0022](../spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md)
  §3.B there are no `settings.*` knobs for the synthesized protocol part to enumerate — so it is
  empty, and therefore for the first time complete.
- RFC-0027's opt-in path-label table was the one place a minting hop held per-flow state until
  RFC-0029 slice S3 deleted it (#2244, delete the path-label plane).
:::
