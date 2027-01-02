# Reference 13 — Network formation

> **Status**: descriptive. It explains v1 and the reference implementation; v1 wins.
> **Audience**: anyone wiring nodes together at runtime: creating connections, granting rights and
> delegating administration.
> **See also**: [19-transports-are-vertices.md](19-transports-are-vertices.md) for the connection
> vertex itself.

```{admonition} In one paragraph
:class: tip
A libtracer network is formed by **ordinary vertex writes**. A third party — typically
a web UI — joins as an **ephemeral peer with delegated admin**, then on other devices
it (1) **creates** controllers and **transport connections** through one in-band
mechanism ([ADR-0017 — Vertex creation is an in-band, ACL-gated field-write](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0017-in-band-vertex-creation-controller-orchestration.md),
[ADR-0027 — A transport, and each connection within it, is a first-class `/` vertex](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0027-transport-and-connections-are-vertices.md)),
and (2) **binds** data flows by issuing **consumer-initiated subscribe-writes** into
producers' `:subscribers[]` ([ADR-0026 — Subscription is consumer-initiated](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0026-consumer-initiated-subscription-client-write.md)).
It then **disconnects, leaving the wired devices talking to each other.** A node is
one path tree — data endpoints, controllers, and transports — all addressed, created,
ACL'd, `await`'d, and reconciled uniformly. **There are no privileged roles**:
"orchestrator" and "router" below are *transient situations any peer can be in*. The
network is **pure-decentralized and self-healing** — it depends on no central
authority, and bindings re-establish themselves on reconnect.
```

Formation uses no orchestration-specific wire behaviour. It composes the three
primitives — `read`, `write`, `await` — with the ACL and subscriber-edge surfaces
specified elsewhere in this suite: [04 — Communication flows](04-communication-flows.md)
describes the *data* plane, and this section describes the *formation* plane built
from the same operations.

## Transient hats, not fixed roles

None of the following is a fixed role or a privileged node — they are **hats any peer
wears transiently**. The same peer is a producer on one edge and a consumer on
another; "orchestrating" means *a peer holding the rights to issue formation writes*;
"forwarding" means *a peer that has two or more connection vertices*. The network has **no central
authority**.

| Hat | What it means (transient) |
| --- | --- |
| **Owner** | The node's local host — the empty caller context — the only party that writes a vertex's `:acl` ([RFC-0036](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md) §3.3). It bootstraps the device's ACL and grants the rights a formation needs ([CONTEXT.md](../../CONTEXT.md) *ACL / subject-token*). |
| **Orchestrating** | A peer the owner granted `WRITE` where it creates and binds and `READ` where it subscribes, issuing formation writes. Usually a web UI, joining temporarily. Not architecturally special — a peer doing vertex writes, then leaving. |
| **Producing** | A vertex that holds an edge and fans out (e.g. `/A/sensor`). |
| **Consuming** | A vertex that receives delivery (e.g. `/B/in`). **Control-passive, data-rich.** |

A peer that is *orchestrating* is an **edge that exists temporarily → modifies
bindings → departs**, leaving producer and consumer wired. Because formation is just
vertex writes, the cables it patches outlive the hand that plugged them — and because
nothing privileged holds the graph together, a rebooted or reconnected peer re-forms
its own bindings (§*Self-healing without a coordinator*) with no coordinator present.

A **peer** is anything that speaks the wire format: an MCU, a host process, a container, a browser tab. Peers are symmetric, and the transport does not change a peer's standing: the same graph forms over CAN, WebSocket, TCP or UDP. A co-processor relationship (one MCU front-ending another on the same board) is a property of a product's board layout, not of the protocol; the two parts are still ordinary peers on their shared bus.

## The formation flow

```{mermaid}
sequenceDiagram
    accTitle: An orchestrator wiring a subscription between two devices
    accDescr: Peers are discovered by mDNS or static config, and the owner delegates admin to the orchestrator. The orchestrator writes a connection SPEC on consumer B, which dials producer A over QUIC. It then adds a SUBSCRIBER with target /B/in to /A/sensor:subscribers[]. A authorizes the subscriber at its fan-out gate and delivers by ordinary writes to /B/in, which B authorizes at its fan-in gate. The orchestrator disconnects, and the A to B link persists.
    participant O as Orchestrator (web UI, temp admin)
    participant B as Consumer device B
    participant A as Producer device A
    Note over O,A: 0. discover peers (mDNS / static)
    Note over O,B: 1. owner delegates admin → O
    O->>B: 2. write /B/net/quic-client/conn SPEC{name=a, config{addr=A_addr}}
    B->>A: QUIC dial (consumer dials)
    O->>A: 3. write /A/sensor:subscribers[] += SUBSCRIBER{target=/B/in}
    Note over A: A:acl authorizes the subscriber (fan-out gate)
    A-->>B: 4. fan-out: delivery = ordinary write to /B/in
    Note over B: B:acl on /B/in authorizes the writer (fan-in gate)
    O--xO: 5. orchestrator disconnects — A↔B persist
```

### Discovery

Peers are found by a discovery module emitting `(transport_label, transport_address)`
tuples — `discovery_static` (pre-configured) or `discovery_mdns` (dynamic announce);
see [10 — Module catalog](10-module-catalog.md), which also records that both are v1
*scope* with no reference module, and what the committed pieces are. Version
compatibility is settled here, not per-frame: a distinct service name, port or CAN-ID
prefix per protocol version ([ADR-0013 — Protocol-v1 scope boundaries](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0013-v1-scope-boundaries.md));
for mDNS that name is `_libtracer._tcp` ([ADR-0002](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0002-versioning-protocol-vs-release-no-per-frame-version.md)).
See also [07 — Host embedding](07-host-embedding.md).

```{admonition} The tuple carries no identity
:class: caution
**Carrying identity at the discovery layer was considered and rejected** ([RFC-0011 §Alternatives](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0011-node-identity-facet.md)),
because discovery is IP-peer bootstrap — *"what can I dial"* and nothing else
([ADR-0044](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0044-stateless-transport-peer-enumeration-separate-paths-client-side-identity.md)
point 4) — while CAN peers and nodes behind a single IP entry never appear in a
discovery record at all, and the consumers that need a node's key need it *through any
path*. A node's identity is read **in-band**, from `read <vertex>:identity`
([RFC-0011](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0011-node-identity-facet.md)),
after the dial. If a discovery record does carry a `peer_id`-shaped token, treat it as
an **unauthenticated dial hint** and never as a subject: nothing authenticates it, and
the ACL plane must not be keyed on it.
```

**A browser peer discovers nothing.** A JS/WASM binding cannot do mDNS at all, and the
formation flow does not ask it to: a browser joins by dialing a URL it was given
(§*The formation flow* — it is the *orchestrator*, the transient hat, not a discovered
peer), and it learns about other peers **in-band**, by reading the graph it just
reached — `:children[]` on a net root, the peer facets of a bus link. Discovery
therefore happens on a native peer, and the browser's knowledge of the network arrives
the same way every other fact does: as a read. This is why the tuple above is a
*module's* output rather than a step every peer performs.

### Admin delegation

A device persists **identity only** — a stable `peer_id`, and a PKI key as a stronger
subject-token where one is provisioned. It does **not** persist graph wiring. The
owner grants the orchestrator `WRITE` on the subtree it may create and bind in, and `READ`
where it subscribes (NFSv4-style ACEs with `INHERIT`; [ADR-0020 — Access control uses
NFSv4-style ACEs with inheritance](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0020-acl-nfsv4-style-aces-with-inheritance.md)).
There is no admin right to delegate: a vertex's `:acl` is written by the node's owner only, the
empty caller context of a local call ([RFC-0036](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md) §3.3). An orchestrator that has to
set an ACL asks an owner-app vertex to do it.

#### Recipe: an owner-app vertex that applies ACEs

*Informative.* The protocol defines no admin vertex type ([RFC-0036](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md) §12 Q7). A
deployment that wants a remote peer to manage ACLs registers an ordinary vertex, say
`/admin/acl`, and grants the managing peer `WRITE` on it and nothing else:

1. The vertex's write handler (or its `settings.app` admission, RFC-0010 §A.3) receives the
   request together with the writer's subject, `write_ctx_t::subject`. A request names a target
   path and the ACEs to install there; the encoding is the application's.
2. The handler decides by the application's own policy whether to honour it: who may grant what
   to whom, how far delegation goes, and what gets audited.
3. If it agrees, it writes the target's `:acl` through the host API with an empty caller, as the
   owner, and answers the request with the result of that write.

The peer never touches `:acl` itself, and a refused request changes nothing. Because the policy
lives in the application, two deployments can delegate differently without any protocol
change.

### Creation — controllers and transport connections through one mechanism

Creation is an in-band write of a `SPEC` to a device-designated **creator-endpoint
vertex** ([ADR-0059 — Creation and removal are writes to a creator endpoint vertex](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0059-creator-endpoint-creation-and-removal-are-writes-to-a-vertex.md),
superseding the `:children[]` creation-field spelling of ADR-0017). The same mechanism
brings up a transport link, because a transport — and each connection within it — is
itself a vertex (ADR-0027). For a controller the `SPEC` names a **device-catalog
type**; for a transport connection the endpoint's location supplies the type, as below.

A controller exposes its own **input-port and output-port** vertices and
**subscribes to nothing at creation** — the patch-cable model: creation exposes
ports, binding is separate.

#### The creator endpoint for transport connections

[RFC-0014 — Creator endpoint: connection lifecycle and link liveness](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
(accepted) specifies one creator endpoint **per (transport, role) module** rather than
one global catalog. A creatable pair is a self-contained module mounted flat under the
net root — conventionally `/net`, which is a *recommendation* (the constructor default,
overridable per node), never a library rule — with names like `ws-client`, `ws-server`,
`quic-client`, `can`, …, each **declared by the application** through `register_module`
(modules are declared-only, ADR-0073 §4; the spellings here are the built-ins'
*suggested* names). Each module exposes a creator-endpoint child named `conn`:

```
/net/<module>/conn                          ; the creator endpoint (a / vertex, not a : field)
   write SPEC{ name, config }   → create /net/<module>/<name>, atomically
   write NAME{ <name> }         → retire /net/<module>/<name>
   read  :schema                → the module's config catalog
/net:children[]                             ; enumerate the modules
/net/<module>:children[]                    ; enumerate that module's connection vertices
```

- **Create and remove collapse onto one control**, distinguished by the TLV type of the
  written value: `SPEC` creates, `NAME` removes. Any other payload is
  `ERROR{tr::schema::type_mismatch}`; the endpoint never falls through to an ordinary
  assign. A `NAME` naming an unresolvable connection is a **no-op success**; `NAME{conn}`
  is rejected, so the endpoint cannot self-destruct.
- **The role is positional because it *is* the module.** `ws-client` is DIAL,
  `ws-server` is LISTEN, `can` is a multi-peer bus. `SPEC` therefore carries
  `{ name, config }` with no `type` and no `role` field, and each module's `:schema` is
  its own catalog — a dial target and a bind port are different catalogs, which is the
  reason to split them.
- **This endpoint is the ONE door.** The reference implementation registers no `client` /
  `listener` child type and reads no `role` config override, so
  `write /net:children[] += SPEC{type, name, config}` answers `SCHEMA_NOT_FOUND`. There is no
  second way in. Under the same spelling, `:children[]` is an **enumeration** — the reads in
  the block above — and `:children[]` *creation* serves `stored_value` and any type an
  application registers itself with `graph_t::register_child_type`.
- **The path carries a name, never an address.** The created connection is addressed
  `/net/<module>/<name>`; `addr`, `port`, `backoff` and `connect_timeout`
  are **creation-time config** — they travel in the `SPEC`'s `config` SETTINGS and are
  parsed into the transport-private `tr::net::conn_settings_t`. They do **not** live in
  the vertex `:settings` namespace: that core namespace was emptied outright by
  [RFC-0022](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md)
  §3.B, and `conn_settings_t` is explicitly *not part of any vertex's protocol
  `:settings` surface* — a device-private facet ([ADR-0021](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0021-colon-field-plane-is-the-vertex-ioctl.md) §Decision 3)
  reached through the transport's own config door. Nor is there a post-creation
  reconfiguration door: the only accessor, `transport_vertex_t::settings_of`, hands out
  a **copy** of the record. So a peer's IP changing is *not* a `:settings` edit — today it means
  retiring the connection (`NAME`) and re-creating it (`SPEC`), which does tear down the
  routes under it, because `remove_connection` un-routes and retires the identity vertex.
  Routing that makes `/net/<module>/<name>` addressable is [ADR-0061 — Per-module mount routing](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0061-per-transport-mount-routing-strip-k-l5-demux.md).
- **Three of those four keys are consumed today.** `backoff` feeds the §4 liveness engine, and `connect_timeout` is kept and handed to the factory, with nothing on the send path waiting on it (#2304 makes it the `:settings` value compared against the app's `now`)
  ([#492](https://github.com/avatarsd-llc/libtracer/issues/492) S5, `self_heal_link_t`)
  on a kind registered `self_heal_dial` — every built-in
  point-to-point DIAL kind (`udp`, `tcp`, `ws`). On a kind not opted in (a bus kind such as
  `can`, or a provided link) they are parsed with no consumer. The per-key record,
  including which kinds honour `max_frame`, is the
  [connection-config module page](../modules/connection-config.md).
- **`SPEC` naming an existing name is `PATH_IN_USE`** — a re-`SPEC` is never a
  reconfiguration. A retrying orchestrator can treat that rejection as "already exists",
  so the create is idempotent-safe.
- **Creation is atomic.** One write yields a fully configured connection vertex; there
  is no live-but-unconfigured window.
- **Gating reuses the existing access-mask bits** (see [05 — Protocol TLVs](05-protocol-tlvs.md)):
  `SPEC` (create) and `NAME` (remove) both gate on **`WRITE` (0x02)** on the endpoint's own
  ACL, so the right is delegable without any right on the parent transport
  ([RFC-0036](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md)). An
  application that wants create-but-not-remove refuses removals from non-owners in the
  endpoint's admission filter.
- **An absent creator endpoint answers `PATH_NOT_FOUND`** — the missing-`/`-vertex
  answer, and the sanctioned creatability probe, since `conn` is hidden from
  `/net/<module>:children[]`. `SCHEMA_NOT_FOUND` is reserved for the distinct
  "endpoint present, config type unknown" case.

```{admonition} Realisation status
:class: note
The per-module creator endpoint is **implemented** (RFC-0014 S2b): declaring a module
mints `/net/<module>/conn`, a `SPEC{name, config}` written there creates
`/net/<module>/<name>` and a `NAME{<name>}` removes it, the `conn` name is reserved in
both directions, and the endpoint is **hidden** from `/net/<module>:children[]` (S4) — that
listing returns the module's member connections only, while the endpoint itself stays
addressable for the §6 creatability probe. The liveness engine (S5) is implemented too
(`tr::net::self_heal_link_t`) for kinds registered with
`transport_kind_traits_t::self_heal_dial`, and the built-in point-to-point
kinds (`udp`, `tcp`, `ws`) are opted in: a built-in DIAL connection is minted `DORMANT` with
no socket and dials on first use, so creation does not fail when the peer is down. LISTEN
connections still bind eagerly and report `LISTENING` at creation, and bus kinds (`can`) stay
eager by design. The module-side half of S3 is in too
([#1815](https://github.com/avatarsd-llc/libtracer/issues/1815)): a module may declare a
`conn:schema` catalog at `register_module`, which its endpoint serves inside Amendment 3's
`SETTINGS` and validates each `SPEC` against; a module that declares none answers the
conforming empty `SETTINGS`. A routed subscription holds its link's refcount, and the
endpoint's `WRITE` gate is in (RFC-0036). A created connection mounts and routes at
`/net/<module>/<name>`, with the module name declared by the application (never
library-derived — ADR-0073 §4), and the endpoint is the only door: a `:children[]` creation
SPEC naming `client` or `listener` answers `SCHEMA_NOT_FOUND`. RFC-0014's byte-level clauses
(the `SPEC`/`NAME`/`config` layout, the catalog reply bytes, the liveness encoding, the gate
order, the error identities) are normative (Amendment 4); its declaring clauses stand on
acceptance.
```

### Binding — consumer-initiated subscribe-writes

Data flow is established by the **consumer acting as a client** (ADR-0026): a `write`
into the **producer's** `:subscribers[]`, carrying the consumer as `target`. The edge
is **producer-held** — the producer fans out; the consumer holds nothing.

```
write /A/sensor:subscribers[]      += SUBSCRIBER{ target = /B/ctrl/0/in }
write /B/ctrl/0/out:subscribers[]  += SUBSCRIBER{ target = /B/actuator }
```

These two writes are a chain, not a loop. A delivery landing on `/B/ctrl/0/in` **stops
there** and never re-fans from that vertex ([RFC-0007 — SUBSCRIBER delivery terminates
at the target](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0007-delivery-terminates-at-target.md),
[ADR-0051 — Delivery terminates at the target](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0051-delivery-terminates-at-target-no-dispatch-limits.md);
see [04 — Communication flows](04-communication-flows.md)). The second hop happens
because the controller's own logic writes `/B/ctrl/0/out`, and that write fans out to
`/B/ctrl/0/out`'s own subscribers. Propagation past a target is the target's logic,
never the dispatcher's.

The orchestrator issues these writes on the consumer's behalf; a device's firmware or
NVS config issues the *identical* write on boot. Same operation, different driver —
there is no privileged "default binding".

### Delivery and the two ACLs

Delivery to a target is an **ordinary write**, indistinguishable from a direct one (the
target is subscription-unaware at runtime). Protection is the two endpoints' ordinary
ACLs, with no extra machinery:

| Direction | Guard | Question it answers |
| --- | --- | --- |
| **Fan-out / confidentiality** | producer's `:acl` | who may subscribe to me? |
| **Fan-in / sink protection** | consumer's `:acl` on the target (+ firmware arity) | who may write into me? |

So "multiple publishers will not feed a single sink" is enforced **device-locally**,
even with no orchestrator present — a single-input sink rejects a second writer via its
own ACL. Rejection lands at **delivery time on the consumer** (REST-server-auth shape).
The producer also judges the target when the edge is created, as far as its own node can see
it: `WRITE` on the target vertex when it is local, and `READ` on the connection vertex the edge
delivers through when it is remote ([RFC-0014](../spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md) Amendment 6). `WRITE` on a connection vertex
is the right to forward writes through it, so a read-only client is granted `READ` there and
nothing more. The same two rights, `READ` on the producer and the target's right, let any party,
the orchestrator included, create or clear an edge, whoever made it
([RFC-0036](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md)
Amendment 1). With no resolver installed every caller has both, so a node that untrusted peers
can reach installs one.

### Departure

The orchestrator disconnects. The created controllers and transport connections
remain in the devices — RAM, or NVS where the device persists them.

**A subscriber edge lives as long as its own record says, whoever wrote it.** The `PATH` of a
`SUBSCRIBER` is a place on the producer, so the orchestrator spells the consumer in the
**producer's** frame (`/net/<module>/<link>/<consumer-path>`). The edge then delivers over that
mount's link, and the orchestrator's own connection is no part of it:

| Edge | When the orchestrator leaves | When the producer's link to the consumer closes |
| --- | --- | --- |
| through a mount, temporary (the default) | stays | removed |
| through a mount, `permanent` set | stays | stays, pauses, and delivers again when the link is up |
| to a vertex on the producer | stays | not affected: no link is in its path |

A consumer that dials the producer has no lasting place in a path by itself: the listener names each
connection `p<slot>~<gen>`, and a permanent edge through such a name is refused. Where the
producer's application gives the device a **lasting name** (`/net/<module>/<listener>/<name>`), the
edge waits for that name: it pauses when the device leaves, delivers nothing to whoever takes the
connection's place, and resumes when the device is named again, on any connection
([RFC-0031](../spec/rfcs/0031-bus-session-anchors-are-children-of-their-door.md)
Amendment 1). Only an edge waits: a host-API read or write below a lasting name that no session
holds now is refused with `INVALID_PATH`, with nothing sent and no pending handle armed
([#1944](https://github.com/avatarsd-llc/libtracer/issues/1944)).

So an orchestrator that wires two devices sets the `permanent` bit of `delivery_policy`, and it
clears what it no longer wants. A `SUBSCRIBER` with **no** `PATH` means its writer: the producer
takes the target from the request's return address, so that edge delivers to the orchestrator
itself and, being temporary, goes with its connection. A target that names nothing on the producer
is refused with `tr::path::not_found`, and one that names a mount it cannot deliver through with
`tr::path::invalid`. The rules are in
[05 §Entry lifetime](05-protocol-tlvs.md#entry-lifetime) and
[05 §`0x04` SUBSCRIBER](05-protocol-tlvs.md#0x04--subscriber).

**Two devices keep talking with no third party present**; the patch cable stays. A
rebooted leaf re-establishes its links and subscriptions by re-issuing the same
client-writes from firmware or NVS config: a permanent edge is state in memory, and it does not
survive a restart of the producer that holds it.

The orchestrator never carries the data. It issues create and bind writes and leaves, and the devices deliver to each other directly; proxying the data through the orchestrator is the browser relay this model exists to retire.

## Link liveness

A connection vertex and the link it names are **two lifecycles**. The vertex is
explicit — created solely by a `SPEC` write or an owner-local registration, removed
solely by a `NAME` write or an owner-local retire. The link underneath is a state
machine managed automatically (RFC-0014).

- **There is no lazy *vertex* creation.** A plain data write to an absent or retired
  `/net/<module>/<name>` does not create or revive it — a config-less connection would
  violate the atomicity creation protects. Re-creation is `SPEC`-only. **The only lazy
  establishment is reconnection.** This needs no exception at all
  ([RFC-0030](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §7.1): a data write to a missing address is `not_found` everywhere, local or remote,
  unless the parent's owner installed a creation hook, and the net plane installs none.
- **Refcount gates `DIAL` links.** A *binding* is anything that needs the peer
  reachable — a standing subscription or `await` routed through the link, plus a
  transient hold for the duration of a one-shot `read`/`write`/`FWD`. It is **per-hop
  and local**: a multi-hop route holds a ref on *this* node's link only; the next node
  independently refs its own. The steady-state target is **socket up while refcount >
  0**. The **last standing** release closes the socket and the link goes dormant **while
  the vertex persists**. A *transient* hold evaporating is a different event: an op-woken
  socket that never acquired a standing binding **may** stay `up` until loss, and the
  reference implementation does exactly that (RFC-0014 §4.1 amendment 1 — closing eagerly
  is equally conforming, and the choice is locally observable only as op latency). What
  binds at refcount 0 is that the link **never retries in the background**, and that loss
  or a failed wake-dial there re-dormants with no retry.
- **A `LISTEN` link ignores refcount.** Its listen socket stays bound and accepting
  until the vertex is retired — reachability is its purpose. Bindings routed through its
  accepted peers do not gate it.
- **An op never waits for a dial (RFC-0014 Amendment 5).** An op on a `dormant` or
  `dialing` `DIAL` link fails at once with `link-down` and its frame is a counted drop; on a
  `dormant` link it also starts one dial attempt. A caller that wants "bring it up and
  wait" awaits `up` on the connection vertex — which resolves specifically when liveness
  reaches `up` and returns `link-down` on terminal failure — and sends after it.
- **Self-healing is the retry loop toward that target, and runs only while refcount >
  0.** Loss while in use re-dials with `backoff`, spaced on the application's `now`
  ([#2304](https://github.com/avatarsd-llc/libtracer/issues/2304)). A one-shot op's transient hold is
  released **before** self-heal is evaluated, so a lone one-shot whose dial fails drops
  the refcount to 0 and the link re-dormants with no background retry.
- **A permanently-unreachable `DIAL` peer with a standing binding retries
  indefinitely.** There is no max-attempt constant, no give-up bound and no
  terminal-failure state; `backoff` and `connect_timeout` are creation-time config
  (§Creation — the `SPEC`'s `config`, parsed into `conn_settings_t`), never hardcoded.
  A consumer distinguishes "transiently retrying" from "unreachable" by
  applying its **own** display threshold to the propagated `reconnecting` state — the
  wire stays honestly `reconnecting`.
- **Ops on a down or reconnecting link fail fast** with `link-down`; they never block
  forever on a dead peer.

The connection vertex's **value is its liveness state** — readable, `await`-able and
**subscribable**, so a subscription to `/net/<module>/<name>` streams transitions
without polling. This distinguishes the propagating connection vertex from the
write-only, non-propagating creator endpoint.

| State | Value | Role | Meaning |
| --- | --- | --- | --- |
| `dormant` | `0` | DIAL | The vertex exists; no socket. Refcount is 0 here, but refcount 0 does not imply this state (RFC-0014 §4.1). |
| `dialing` | `1` | DIAL | A dial attempt is in flight (first-ever or resumed): from the connect's start until the transport's own opening handshake completes — the connect for `tcp`, the connect and the `101` for `ws`. A handshake the peer rejects is a failed dial, as a refused connect is. |
| `reconnecting` | `2` | DIAL | Retrying toward `up` between backoff waits, whether or not previously up. |
| `up` | `3` | DIAL | Connected and past the transport's opening handshake, bidirectional. |
| `listening` | `4` | LISTEN | Listen socket bound and accepting (0 or more peers). |
| `bind-failed` | `5` | LISTEN | The listen socket could not bind — e.g. port in use. |

`dormant` takes `0` so a resting link is the falsy default. **The byte encoding becomes
normative on the merge of RFC-0014's conformance vectors** — the RFC defers it, so these
values are the reference encoding until then (`link_state_t`,
`cpp/links/common/include/libtracer/common/transport_factory.hpp:link_state_t`). A `LISTEN` vertex's liveness
reports **listen-socket reachability**, not per-accepted-peer connectivity; accepted-peer
count and identity are exposed through the connection vertex's **synthesized
`:children[]`**, built per read from the transport's own live-peer table
(`cpp/links/common/src/transport_vertex.cpp:handlers.on_children = {`) — never through `:settings`, whose
core namespace
is empty. Once up, a link is bidirectional regardless of who dialed — `role` says only *who initiates*. The liveness
engine that drives these transitions automatically is not implemented; the value is set
by the caller.

## Connection direction and folding

The default that pairs with consumer-initiated subscription is **the consumer dials,
the producer pushes** (SSE / server-streaming shape) — it also lets a constrained leaf
dial *out* through NAT. Direction is fixed by the module the connection was created
under, so it is chosen per connection: a constrained producer with many consumers, or
NAT on both sides, is served by dialing out to **any peer that has two or more connection vertices** (a
forwarding hop, not a "router" role).

**Any node with two or more connection vertices forwards** — forwarding is a required capability the
moment a node has two wires ([07 — Host embedding](07-host-embedding.md)). There is no
privileged router node, so the network **folds arbitrarily** — elided-CAN leaf →
full-TLV QUIC backbone → another fold — with the forwarder stateless and uniform across
framing modes. The bounds to design within:

- **Depth is capped by the route, and the route by its bytes.** A `FWD` frame's `dst` names
  every hop and is consumed monotonically, so a delivery travels exactly as far as its explicit
  source route — segment count ≤ 255 ([03 — Addressing](03-addressing.md);
  [RFC-0023](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0023-path-segment-cap-repriced-32-to-255.md); `kMaxSegments`,
  `cpp/core/include/libtracer/core/path.hpp:kMaxSegments`). For realistically named mounts the
  **1024-byte PATH
  budget binds first**, not the segment count: a 3-segment mount run (ADR-0061) costs its NAME
  headers plus its bytes — 20 B/hop for `/net/can/c0`, 32 B/hop for
  `/net/ws-client/board-01` — so the diameter is ≈ **30–50 hops** at 3-segment mount runs, and
  ≈ 25 at a 5-segment one. (Arithmetic over the encoding rule at
  [05 — Protocol TLVs](05-protocol-tlvs.md) §`0x06`, not a routed measurement —
  RFC-0023 §4.3, §10.)
- **A bound route is capped by hosts, not by bytes.** The second address form
  (`PATH_REF`, [05 — Protocol TLVs](05-protocol-tlvs.md) §`0x14`; [RFC-0024](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0024-bound-paths-node-scoped-vertex-ref-source-routing.md) §4.3)
  spells one fixed 8-byte element per **host** rather than a run of names per hop, so its
  diameter is a host count: **≤ 255 normatively**, and ≤ 69 *reachable* today, since every
  bound path is minted from a canonical one and inherits that form's 1024-byte budget (≤ 171
  under packed segments). The canonical ceiling above is therefore the binding one in
  practice, and the bound form's own cap sits above it deliberately — it is a property of the
  element, not of whichever body grammar `PATH` happens to use.
- **Loops cannot form.** Because `dst` is consumed by at least one segment per hop (a whole
  `net/<module>/<name>[/<peer>]` mount run, RFC-0014 S2a), a physical cycle
  is harmless per-op rather than rejected. There is no revisit check — loop-freedom is
  by construction, not by rejection — and no flooding, so no duplicate deliveries and no
  dedup state anywhere. Parallel links to one peer are distinct explicit addresses:
  deliberate redundancy a consumer subscribes to knowingly. A recursive **topology walk**
  is *not* protected by this. A walking orchestrator must carry its own **client-side,
  identity-keyed visited set**, keyed on the node identity served by the `:identity`
  facet ([RFC-0011 — Node identity facet](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0011-node-identity-facet.md)) —
  a node-scoped, pre-serialized record that every vertex of a node serves byte-identically,
  resolved above the `READ` gate so an unauthenticated peer can pin it.
- **No global ordering across folds.** Per-producer ordering only; cross-node coherence
  needs a coordinated trigger.

## Self-healing without a coordinator

Because nothing privileged holds the graph together, recovery is **local and
automatic**:

- **Permanent subscriptions stay.** The producer keeps an edge whose record sets `permanent` while
  its link is down, and delivers the next write once the link is up. Nobody writes it again.
- **Temporary subscriptions re-form themselves.** On reconnect a consumer re-issues its
  subscribe-write from firmware or NVS config (ADR-0026) — the binding repairs without
  anyone re-provisioning it. After a restart of the producer every subscription takes this path.
- **Transport-native bindings re-learn in-band.** Elided or lean bindings — a CAN
  `id↔path` map held *inside* the transport — re-establish from **advertise frames**
  (advertise + id-match), so a rejoining node re-announces its own mappings; see
  [14 — CAN transport](14-can-transport.md).
- **The link layer re-dials itself, with the self-heal engine.** Under §*Link liveness*,
  with the engine on (`kSelfHealLinks`), an engine-managed `DIAL` link with a standing
  binding retries toward `up` with `backoff` and no give-up bound. The engine is the
  registered link, so a lost inner socket never reaches the router as a departure and the
  subscriber edges survive it. **The default build has no engine** (`kSelfHealLinks =
  false`): there a lost socket reports the link down, and the router evicts every
  temporary edge that delivers over it. The application re-applies those on the next `UP`; the
  permanent ones are still there ([18](18-composition-over-the-network.md) §Partition).
- **There is no central authority to lose.** Any peer can wear any hat; a departed
  orchestrating peer or a downed forwarding hop costs only the paths through it, and the
  rest of the mesh is unaffected.

## Boundaries of the formation model

- **The model is imperative, not declarative.** It specifies the writes that produce a
  wiring, not a desired-state manifest. A reconciler that diffs a manifest against live
  state (`read` of `:children[]` / `:subscribers[]`) and converges by issuing exactly
  these create-and-bind writes is tooling over this wire model; it adds no wire
  behaviour and is out of scope here.
- **The subject token is opaque and key management is out of scope.** The ACL model
  takes a subject token from a pluggable resolver and compares it byte-for-byte; how a
  peer obtains, rotates or revokes one is not specified by the formation model. The
  `:identity` facet publishes a node's public key for pinning; it is not a key-management
  protocol.
- **A third party writes a subscription in the producer's frame.** A cross-device wire is a
  subscription, not a link. A departing orchestrator leaves board A subscribed to a producer on
  board B by writing a `SUBSCRIBER` whose `PATH` is spelled in **B's** frame — composable offline
  from the link name the orchestrator itself minted, no read-back and no route walk. The same
  write with a `PATH` that names one of B's own vertices wires two vertices of B. A bus link's own
  NAME is refused: it is not a routable next hop
  ([RFC-0020](../spec/rfcs/0020-bus-name-not-a-routable-next-hop.md)). A peer whose name the
  listener made up for one connection has no lasting name, so an edge through it can only be
  temporary.
- **Teardown is soft or hard.** *Soft* — drop the last binding; the `DIAL` link goes
  dormant, the vertex persists, and it self-heals on next use. *Hard* — a `NAME` write
  retires the vertex; subscriptions routed through the link are cascade-evicted
  (RFC-0009 §D) rather than left dangling. A far-side producer's edge back through the
  retired link delivers nothing from then on: a temporary one is removed when that producer sees
  the connection close, and a permanent one stays until someone clears it.

## Pitfalls

- **Reading `listening` as "a peer is attached".** A `LISTEN` vertex's liveness reports
  only that its listen socket is bound and accepting. An implementation that surfaces it
  as connectivity shows a server as healthy with zero peers attached and as unhealthy
  with many.
- **Re-`SPEC`ing to reconfigure.** A `SPEC` naming an existing connection is rejected
  `PATH_IN_USE`. An implementation that treats reconfiguration as "create again" never
  changes the address — and there is no `:settings` edit to reach for instead. `addr`
  and `port` are **creation-time config** (§Creation): they travel in the `SPEC`'s
  `config` and are parsed into the transport-private `tr::net::conn_settings_t`, whose
  only accessor hands out a **const** view
  (`transport_vertex_t::settings_of`,
  `cpp/links/common/include/libtracer/common/transport_vertex.hpp:transport_vertex_t::settings_of`).
  The vertex `:settings` core namespace holds nothing to write — the core has no
  `settings_t` (RFC-0022 §3.B), so every flat knob name under it answers `SCHEMA_NOT_FOUND`
  caller-independently (`cpp/core/src/graph_fields.cpp:field_surface_t::write_settings`), leaving
  only the read container and
  its reserved `app` subkey (`cpp/core/src/graph_fields.cpp:graph_t::read_settings`). Moving a peer
  therefore means
  retiring the connection (`NAME`) and re-creating it (`SPEC`), which un-routes the link
  and cascade-evicts the subscriptions routed through it (§Boundaries of the formation
  model, *hard* teardown).
- **Expecting a data write to revive a retired connection.** A data write to a missing
  vertex creates nothing (RFC-0030 §7.1); the write fails and the peer stays unreachable
  until a `SPEC` recreates it.
- **Walking a folded topology without a visited set.** FWD loop-freedom protects a
  *delivery*, because `dst` is consumed monotonically; it protects nothing about a
  recursive enumeration. A walker that keys its visited set on transport address rather
  than on the `:identity` record revisits the same node through a second link and does
  not terminate.
- **Treating a successful `:subscribers[]` append as proof the flow works.** The fan-out
  gate answers on the producer; the fan-in gate answers on the consumer at delivery
  time. A bind that the producer accepts can still be denied on every delivery, and the
  orchestrator that issued it is gone by then.
- **Assuming a one-shot op leaves a link retrying.** The transient hold is released
  before self-heal is evaluated, so a one-shot against an unreachable peer leaves the
  link dormant with no retry in progress. Only a standing binding makes the link
  self-heal. (A one-shot that *succeeds* is the other case and the opposite mistake:
  its socket may well still be up, because keep-up-until-loss at refcount 0 is a MAY the
  reference implementation takes — RFC-0014 §4.1. Neither is a state to rely on; take a
  standing binding if you need the peer reachable.)

## History

:::{dropdown} How network formation got here
- Erratum (2026-08-24): the discovery tuple used to be written `(peer_id, transport_label,
  transport_address)`. That contradicts a decision already taken
  ([RFC-0011](../spec/rfcs/0011-node-identity-facet.md) §Alternatives). Text-only — the wire surface
  does not move.
- RFC-0014's byte-level clauses are normative since Amendment 4.
- Since [#1548](https://github.com/avatarsd-llc/libtracer/issues/1548) every built-in point-to-point
  DIAL kind (`udp`, `tcp`, `ws`) is opted in to `self_heal_dial`, so creation no longer fails when
  the peer is down.
- [#492](https://github.com/avatarsd-llc/libtracer/issues/492) S7 (`:children[]` creation retired):
  the superseded global spelling `write /net:children[] += SPEC{type, name, config}`, with its
  `client` / `listener` child types and its `role` config override, was **retired**: the reference
  implementation registers those two child types no longer, so that write now answers
  `SCHEMA_NOT_FOUND`. There is no migration window. Only the two connection types died; the
  `:children[]` creation spelling RFC-0014 supersedes is **gone**.
- A `keepalive` pair had no consumer, so #1666 removed the field that stored it.
- A routed subscription holds its link's refcount since
  [#1816](https://github.com/avatarsd-llc/libtracer/issues/1816).
- [RFC-0030](../spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §7.1: since then
  reconnection as the only lazy establishment needs no exception at all.
- [RFC-0036](../spec/rfcs/0036-two-rights-fields-are-paths-under-their-vertex.md) retired RFC-0014
  Amendment 2's `CREATE`/`WRITE` split (the S2c split).
- RFC-0022 §3.B deleted `settings_t`.
- [RFC-0021](../spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendments 2 and 3
  (2026-12-30): a `SUBSCRIBER`'s `PATH` is always a place on the producer, and the record says
  whether its edge outlives the connection. Until then a `PATH` that matched no mount bound the
  writer's own session, and every edge ended with a link.
:::
