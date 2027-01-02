<!--
SPDX-License-Identifier: CC-BY-4.0
SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
-->

# fwd-router — FWD source routing and the /net plane (L4)

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone embedding the router, or writing a transport that feeds it.

```{admonition} In one paragraph
:class: tip
**`fwd_router_t`** is the node's hop-by-hop `FWD` forwarder and the whole of its remote-operation
surface. It binds one local `graph_t` to a set of named transport children held in a
**`child_registry_t`**, and on each inbound frame it does exactly one of three things: strip the
first `dst` segment and forward, resolve a local terminus and reply, or hand a fully-consumed
`REPLY` to the reply sink. It is **stateless per request** — the forward route is the shrinking
`dst` and the return route is the growing `src`, both carried in the frame — so a hop may reboot
mid-operation and the reply routes regardless. Connections themselves are vertices under `/net`
(`transport_vertex_t`), created in band and addressed at `/net/<module>/<name>`.
```

## What it does

The net plane is **explicit-source-routed `FWD` only**
([ADR-0040 — the net plane is explicit-source-routed only](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0040-net-plane-is-explicit-source-routed-only.md)).
A remote endpoint is addressed by its full path through transport vertices; each hop consumes the
segments that name its own link, so `dst` shrinks toward the target while `src` accumulates the way
back. That makes a route **loop-free by construction** and needs **no per-hop dedup state**: there
is no flooding, and no `(origin, ts)` suppression table. Two parallel links to the same peer are
therefore *two different explicit addresses* — deliberate redundancy chosen by the addresser, not
auto-multipath discovered by the router. `0x0D ROUTER` is a reserved, decodable wire code
(`type_t::ROUTER`, `cpp/core/include/libtracer/core/tlv.hpp:type_t::ROUTER`) with no implemented
mechanism behind it; source routing needs none.

Four dispositions. Three are decided by resolving the **first `dst` segment** against the registry; the fourth is decided by the `dst`'s own type code, because a bound address has no segment to resolve:

| First `dst` segment resolves to | Disposition |
| --- | --- |
| a registered transport child | **forward** — strip the segment from `dst`, prepend this node's NAME for the inbound link to `src`, scatter-gather onward |
| a local non-transport vertex | **terminus** — decode into an arena, apply the op, build `FWD{REPLY}`, send it back over the link the request arrived on |
| a `PATH_REF` `dst` with >1 element | **bound hop** — consume element 0 (bounds, generation, ACL at the dereferenced vertex), egress the residual over the link it names (§bound hop) |
| nothing, on a `REPLY` | **terminal reply** — the accumulated return route is fully consumed, so this node is the originator; the frame goes to the reply sink |

A `REPLY` routes by the same step but never accumulates `src`: a reply expects no reply
([RFC-0004 — remote operation addressing](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0004-remote-operation-addressing.md) §B).

The forward hop builds **no decoded tree at all**. It reads the frame's headers by offset, writes
the shortened `dst` and grown `src` heads into small stack buffers, and hands the transport those
heads plus untouched views of the inbound frame. Only a terminus request decodes, and it decodes
into an arena drawn from a failable block source rather than the container resource — so a
peer-sized frame arriving behind no ACL cannot exhaust the heap silently. Registry lookups take no
lock; the control-plane mutex covers `add_child` / `remove_child` only, and the forward path never
takes it.

### The bound hop

A `dst` that is a `PATH_REF` rather than a canonical `PATH` takes a fourth disposition, and it is
decided by the element **count** rather than by the registry ([RFC-0024 — bound paths](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0024-bound-paths-node-scoped-vertex-ref-source-routing.md) §3.4/§5):
**one** element left means this node is the terminus and the element names its target vertex;
**more than one** means this node is a hop, and it consumes element 0 — bounds-check the index,
compare the generation, evaluate the ACL at the dereferenced vertex for the operation's own right
— then egresses the residual over the link that vertex names. No mount descent runs at all: the
`resolve_mount_*` family is not entered, there is no digest fold and no segment compare.

One peek decides all four dispositions. The `dst`'s form — canonical `PATH`, bound `PATH_REF`, or
neither — is read once, from the three headers a frame leads with, and the two forms are mutually
exclusive by that type code. Asking the canonical question and the bound question as separate
walks costs the bound form a whole second parse of the same bytes while buying the canonical form
nothing, and it measured a bound terminus slower than the canonical terminus it exists to beat.

The element→link join is one integer per child, recorded at `add_child`: a child's mount run **is**
its connection vertex's canonical key, so the router resolves that vertex once and remembers its
slot index. It is not a route table — one entry per link, sized by the graph and never by the
traffic. **A link cannot exist without its connection vertex** (#1940): `add_child` refuses a
mount whose vertex is not registered, so "no connection vertex" always means "no route", and
`attach_link` registers the two together for a link wired by hand. A **bus** child records its
door too, where the NAME `<mount>/<peer>` and a PAIR-named session anchor are gated, but it is
never an egress: a bus mount's own `send()` broadcasts.

An opcode the build cannot name is dropped rather than forwarded: §6.2 evaluates the ACL for the
operation's **own** right, and a hop that does not know an opcode does not know its right, so
charging it the `READ` right that happens to be at hand is a guess a future write-like opcode
would cross a read-only gate on. A bound `REPLY` is refused the same way.

Any validation failure is a **drop**, and never a fall-through to the local terminus: a bound frame
this node cannot route is dropped, the origin still holds the canonical path the binding was minted
from, and re-resolving canonically and re-minting is its recovery. `src` accumulates canonically
throughout, so the reply of a bound request routes home through the ordinary descent and every hop
on the way back may be a peer that does not speak the bound form at all.

A hop that forwards a mint reply either contributes its element or **strips** the answer. Every
cannot-contribute case strips — no connection vertex for the inbound link, a saturated or retired
generation, and a list already at the 255-element cap — because a relayed list that skips a hop is
not a shorter route but a wrong one: the skipped hop would later find one element left, believe
itself the terminus, and dereference another host's element against its own vertex map.

The origin's half lives in the graph-owned path object, which caches the learned chain beside
the canonical bytes; the router keeps no origin-side calls of its own (#2436). The forwarder hop and
the remote-delivery leg's stored chain share both steps: `graph_t::deref_vertex_slot` checks the
element once, and the private `bound_egress` gates the door and answers its link.

Alongside the routing legs the router installs the graph's **remote-delivery sink**: a write to a
vertex that carries a remote subscriber fans out as `FWD{WRITE}` addressed by that subscriber's
stored return route, or over the edge's PAIR chain (RFC-0024 §7.1) with an empty `src`.

## Interface

```cpp
namespace tr::net {

class fwd_router_t {
    // graph: terminus op resolution. planes: the router's FIVE independent memory planes
    // (router_planes_t), each left null taking the graph's net plane (graph_t::net_source() /
    // graph_t::net_backend(), #3486): its injected root, else the net sub-pool:
    //   link_src  the NOTHROW block source the router's long-lived link state draws from
    //              (#603 defect 1 / ADR-0065);
    //   rx         the NOTHROW block source the terminus decode arena draws from (ADR-0065);
    //   flat       the byte backend EVERY rope flatten draws from, forward AND terminus (#730/#766);
    //   egress     the reply-egress backend (#795);
    //   retained   a remote subscription's one life-long block (#1610, #2875); null means
    //              `link_src`.
    explicit fwd_router_t(graph::graph_t& graph, const router_planes_t& planes = {});

    // `name` is this node's mount RUN for `link`: the leading dst segments that route onward
    // through it, and the run prepended to src on the way back. ANY width (#523) -- the
    // descent makes one registry pass and matches each slot against the prefix of its own
    // width, so the only bound is the path-depth budget. Returns false, always (not only in
    // debug), for a name no address could ever name: empty, with an empty or over-long
    // segment, or wider than kMaxSegments, and for a mount whose connection vertex is not
    // registered (#1940). Optional per-child failable source; null falls back to the router's.
    bool add_child(std::string_view name, transport_t& link, mem::block_source_t* rx = nullptr,
                   link_kind_t kind = {});
    // add_child, after registering the connection vertex keyed by `name` if there is none.
    bool attach_link(std::string_view name, transport_t& link, mem::block_source_t* rx = nullptr,
                     link_kind_t kind = {});
    bool remove_child(std::string_view name);   // removal, not departure
    void link_down(std::string_view link_name); // departure: evict temporary edges
    // One bus peer's departure by handle (#2237): the count of edges it reclaimed (#2591);
    // 0 for an unknown mount, a foreign handle, or a peer with nothing left to reclaim.
    std::size_t link_down(std::string_view link_name, peer_handle_t peer);

    // A LOCAL producer's subscription toward a MOUNT-PATH target is the owner's ordinary
    // graph_t::subscribe(producer, target) (#3447): every `:subscribers[]` door asks the
    // router's split_subscriber_target, the SAME strip-K descent the forward path uses
    // (ADR-0061), so a caller never hand-splits and a nested /net/A/net/B/x target works.

    // The reply sink: function pointer + opaque context, never std::function (ADR-0047).
    using reply_fn_t            = void (*)(void* ctx, const view::rope_t& reply);
    void on_reply(reply_fn_t, void* ctx = nullptr) noexcept;

    void on_frame(std::string_view inbound_name, std::span<const std::byte> frame);

    // Originate a READ or WRITE (an append is a WRITE to `:field[]`) from inside this node,
    // through the same ingress (#1645). The reply goes to the caller-owned record; the
    // caller's deadline ends it with cancel(). See "Originating an operation" below.
    class origin_t { public: origin_t(reply_fn_t, void* ctx) noexcept; bool armed() const noexcept; };
    graph::result_t<void> originate(origin_t& slot, graph::fwd_op_t op, const graph::path_t& dst,
                                    std::span<const std::byte> payload = {},
                                    const graph::path_t* reply_to = nullptr);
    bool cancel(origin_t& slot) noexcept;
    const child_registry_t& registry() const noexcept;
};

class child_registry_t {                 // the one NAME -> link demux table (ADR-0037)
    // The link and its SHAPE are ONE atomic word (#882): read as a pair or a rebind that
    // flips a name's shape hands a forward one publication's shape with another's link.
    struct egress_t { transport_t* link; bool multi_peer; };  // tombstone = null link
    struct child_t { std::string name; std::uint64_t name_digest;
                     std::vector<std::byte> mount_tlv;
                     egress_t egress() const noexcept;  transport_t* link() const noexcept;
                     bool live() const noexcept; };
    bool add(std::string name, transport_t& link);        // rebinds; false = no slot
    bool erase(std::string_view name);                    // tombstones in place
    const child_t* entry_by_name(std::string_view name) const;  // live OR tombstone; null = never held
    // ONE pass, each slot matched against the prefix of its OWN seg_count (#523) — so a
    // mount of any width resolves and there is no per-width retry. Longest match wins.
    template <class SegAt> const child_t* longest_prefix(SegAt&& at) const;  // the demux
    transport_t*   by_name(std::string_view name) const;
    static peer_route_t resolve_peer(egress_t, std::string_view peer);
    static transport_t* resolve_peer(const child_t&, peer_handle_t peer);  // a stored pair (#1941)
    std::size_t size() const noexcept;  std::size_t live_size() const noexcept;
};

}  // namespace tr::net
```

Signature source:
`cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::fwd_router_t(graph::graph_t& graph, const router_planes_t& planes = {}`
(constructor; its planes are the `router_planes_t` aggregate at
`cpp/core/include/libtracer/core/fwd_router.hpp:router_planes_t`),
`cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::add_child`
(`add_child`), `cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::reply_fn_t` (the
reply sink's function-pointer type);
`cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::add` (`add`),
`cpp/core/include/libtracer/core/child_registry.hpp:resolve_peer(egress_t eg, std::string_view peer)`
(`resolve_peer`), `cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::erase`
(`erase`), `cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::entry_by_name`
(`entry_by_name`), `cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::by_name`
(`by_name`),
`cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::size`/`cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::live_size` (`size`/`live_size`).

## Routing one inbound frame

```{mermaid}
:caption: "Legend: blue = the frame and its untouched views, vermillion = the link it leaves on."
flowchart TB
    accTitle: Routing one inbound frame
    accDescr: An inbound frame on child NAME gets an offset peek at its first dst segment, and child_registry_t finds the longest prefix. If it resolves to a link, the router strips the dst segment, prepends the inbound NAME to src and sends stack-built heads plus the untouched frame views to the transport as one iov. With no link and an op other than REPLY, the frame is arena-decoded, resolved against the graph, and answered with a FWD REPLY over the inbound link. With no link and a REPLY, it goes to the rope-native reply sink without flattening.
    IN[/"inbound frame on child NAME"/]:::frame --> PEEK["offset peek: first dst segment"]
    PEEK --> DEMUX{"child_registry_t<br/>longest_prefix"}
    DEMUX -->|"resolves to a link"| FWD["strip dst segment<br/>prepend inbound NAME to src"]
    FWD --> SG["stack-built heads<br/>+ untouched frame views"]:::frame
    SG -->|"send(iov)"| OUT[["transport_t"]]:::peer
    DEMUX -->|"no link, op != REPLY"| TERM["arena decode<br/>(nothrow block source)"]
    TERM --> RES["op_resolver_t against graph_t"]
    RES --> RPL["FWD{REPLY} back over the inbound link"]
    DEMUX -->|"no link, op == REPLY"| SINK["reply sink<br/>rope-native, no flatten"]
```

**The frame observer (#2580).** Before any of this, the router calls the build's
`config_t::frame_observer_t::on_frame(inbound_link_name)` once for each inbound frame, on every
link and on both receive tiers, on the receiving task. A frame that is then dropped as a runt,
refused as an unserved type or answered with an error is still observed; on a bus the name is
the peer's. The observer gets the link name and nothing else, valid only for the call: no frame
bytes, no copy, and no way to refuse or alter the frame, since `on_frame` is `void` and
`noexcept`. It runs on the receiving task, so it must not block. A frame the node originates
itself (`originate`) arrived on no link and is not observed. It is a compile-time policy, not a registration: the router holds no function
pointer or state for it, and the default `no_frame_observer_t` does nothing and compiles away.
An application that keeps per-link liveness or traffic counts binds its own type in its
`libtracer/config_override.hpp` (`using frame_observer_t = my_link_tally_t;`, a fragment as
[ADR-0068](../adr/0068-build-configuration-is-plain-cpp-config-header.md) describes) and keeps
the counts in that type.

## Originating an operation

A node that wants a remote value asks for it with `originate`, not by building `FWD` bytes and
feeding them to `on_frame` under a child name nothing registered (#1645). Three things make it
the same operation a peer's frame is:

- **One ingress.** `originate` builds `FWD{ op, dst, FIELD?, src, payload? }` into one
  exactly-sized segment from the `egress` plane and routes it through the path an inbound frame
  takes, with no inbound link. A forward hop strips the mount and grows `src` by nothing,
  because the origin is not a hop. A `dst` that names no mount resolves locally, and its reply
  goes straight to the caller's record before `originate` returns.
- **The requester owns the request.** The record (`origin_t`) is the caller's storage. The
  router threads armed records through an intrusive list and keeps nothing once one leaves, so
  the hops stay stateless and the router allocates nothing per request. No timer and no clock
  are involved: the caller decides how long to wait and calls `cancel` when its deadline
  passes. A reply that arrives after that goes to the `on_reply` sink, the same place an
  unpaired reply has always gone.
- **Pairing by return route.** By default each request gets its own one-record `src`, a
  reserved `~o<hex>` name that no mount begins with, so the reply's `dst` names exactly one
  record. A subscribe that names no target needs a chosen `src`, because the producer
  delivers to it, so `reply_to` supplies one. Requests that share a route pair oldest first.
- **Accepted only on the link, connection and peer its request used.** The record also keeps
  the link the request left by, the connection of it where the link has one
  (`transport_t::link_epoch`), and on a bus link the peer or session it was sent to (RFC-0030
  §9.2 rule 2). A reply whose route names the record but that arrives any other way pairs with
  nothing and reaches no sink, not even `on_reply`; `router_stats_t::reply_arrival_dropped`
  counts it. A request resolved in process is answered in process and pairs on its route
  alone.
- **Link down ends the request.** When the link the request left by goes down, or is removed,
  the record ends (RFC-0030 §9.4): its sink gets a `TRANSPORT_DOWN` error reply, and
  `origin_link_downs()` counts it. A reply that arrives later, over a new connection or a new
  link at the same address, finds no record.

```cpp
got_t got;                                            // the caller's own reply state
fwd_router_t::origin_t slot{&on_got, &got};           // on_got(void*, const rope_t&)
if (auto r = router.originate(slot, fwd_op_t::READ, path_t("/net/ws-client/up/sensor/temp")); !r)
    return r;                                         // refused: nothing was sent
// ... wait on the caller's own condition, with the caller's own deadline ...
if (timed_out && router.cancel(slot)) { /* no reply will reach on_got for this request */ }

const path_t probe("/probe");                         // must outlive the armed record
(void)router.originate(slot, fwd_op_t::WRITE,         // an append: `[]` in the dst field tail
                       path_t("/net/ws-client/up/sensor/temp:subscribers[]"), subscriber_tlv,
                       &probe);
```

`AWAIT` is not originated through this entry point.

Signature source: `cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::originate`
(`originate`), `cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::origin_t` (`origin_t`),
`cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::cancel` (`cancel`).

## Consequences

- **Stateless hops.** No per-request table means no timeout sweeper, no correlation map, and no
  memory that scales with concurrent operations. The cost is that the frame carries its own route:
  address size grows with hop count. A steady flow amortises it over the edge's PAIR chain
  (RFC-0024 §7.1), and a forwarding hop still holds no per-flow state.
- **A reply is delivered as a rope, never flattened by the router**
  (`cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::reply_fn_t`). A sink that wants
  contiguous bytes holds
  `const view_t m = reply.materialize()` and reads `m.bytes()`; a **single-link reply — the common
  case — is returned zero-copy, no allocation and no copy**, and only a multi-link reply pays one
  flatten, on demand. The escape hatch sits at the consumer, so the router never pays for a
  consumer that did not need contiguity. `m` must stay alive while its span is read.
- **The default delivery leg copies nothing.** A full-route `FWD{WRITE}` fan-out scatter-gathers a
  fresh stack head, the stored return-route bytes, an empty `src`, and one span per link of the
  stored value (`cpp/core/src/fwd_router.cpp:fwd_router_t::deliver_remote`). No delivery leg
  flattens.
- **All rope flattens on the forward AND terminus paths draw from the injected seam.** On the
  router's own side `flat` covers the cold bus-name rejection flatten. The router passes the
  same pointer to its `op_resolver_t` (#766), which threads it through the rope-tier node reader,
  so one injection covers both paths. A refused terminus flatten is answered by value: an addressed
  `kind=ERROR STATUS{BACKPRESSURE}` reply, or — when the refusal hit the reply's own route bytes,
  leaving no trustworthy address — a drop. Never a reply built on a short span. It also
  covers the rope tier's **single-link** ownership copy, so `own_wire`'s two branches allocate
  from one allocator wherever the peer's fragmentation fell. It covers the **span
  (arena) tier's** `own_wire` as well — that tier's only allocating site, and the one a
  span-delivering child (a synchronous CAN/UART link) takes on every ordinary WRITE — so which
  allocator a stored value's bytes come from does not depend on which transport delivered the
  frame. What `flat` still does **not**
  cover: the terminus arena (that is `rx`'s nothrow `block_source_t`, bounded by a different seam,
  not unbounded) and the reply head segment (genuinely unbounded on both tiers; it answers
  exhaustion by value, and folding it into `flat` would silently re-scope an injection callers have
  already sized — see
  [failable allocation and backpressure](../design/allocation-and-backpressure.md)).
- **Delivery drops rather than aborts on the value path.** The flatten,
  frame build and `iovec` reserve on the writer thread are all failable: each **drops that one
  delivery** — a subscriber misses a value under exhaustion, which is valid delivery behaviour —
  instead of raising an exception that `-fno-exceptions` would turn into `abort()`.
- **Per-frame sinks are a function pointer plus a context, not `std::function`**
  ([ADR-0047 — build-time closed module sets and compile-time seams](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0047-build-time-closed-module-sets-compile-time-seams.md)).
  These fire on the per-frame receive path, where type-erasure machinery — code size, a heap
  capability, exception paths — is the largest avoidable embedded liability. It is the same call
  shape `graph_t`'s `subscriber_fn_t` makes at L4. Passing `nullptr` clears a sink.
- **A per-child block source is a pointer branch, not a lookup.** Each transport owns its receive
  thread, so a source parked on that child's receiver context is touched by exactly one thread —
  the per-thread shape obtained by ownership rather than by a lock — and a bounded node giving each
  child its own slab makes the bound per-peer, so one noisy link cannot starve another's decode
  ([ADR-0067 — bounded recycling source and per-owner topology](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0067-bounded-recycling-source-and-per-owner-topology.md) §3).

## The /net connection model

A connection is a **vertex**, not a hidden table entry
([ADR-0027 — transports and connections are vertices](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0027-transport-and-connections-are-vertices.md)),
so it is addressable, readable, subscribable and removable by the same operations as any other
vertex.

**Creation is an ordinary write to the module's creator endpoint.** A `SPEC` written to
`/net/<module>/conn` — `write /net/<module>/conn <- SPEC{name, config}` — instantiates a
connection at `/net/<module>/<name>`, and a `NAME{<name>}` to the same endpoint removes it. The
SPEC's config carries the universal keys `kind`, `addr`, `port`, `max_frame`,
`backoff` and `connect_timeout` (`cpp/links/common/src/transport_vertex.cpp:parse_config` documents the
config shape;
`kind` is read at `cpp/links/common/src/transport_vertex.cpp:cfg.name("kind")` and the RFC-0014 §4 self-heal
pair at
`cpp/links/common/src/transport_vertex.cpp:if (const auto v = cfg.u32("backoff")) s.backoff_ms = *v`). There
is **no `type` pair
and no `role` key**: the module segment in the path fixes both the transport and the role, and
`kind` — when spelled at all — only cross-checks the module's own declaration. Extra transport kinds join the runtime catalog through
`register_transport_type`
(`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::register_transport_type(std::string_view kind, transport_factory_t factory,`) — that is how the QUIC module
extends a node without this file ever learning about it.

The net plane registers no `client` or `listener` child type, so a
`write /net:children[] += SPEC{type, name, config}` answers `SCHEMA_NOT_FOUND`. `:children[]` is
an **enumeration**: `/net:children[]` lists the modules and `/net/<module>:children[]` lists a
module's connections.

**The write is ACL-gated.** It is gated today on the creator endpoint's ordinary vertex `WRITE`
right and denied with `PERMISSION_DENIED` otherwise. Under
[RFC-0014 — creator endpoint, connection lifecycle and link liveness](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
that gate splits in two — `SPEC` (create) on `CREATE`, and its removal counterpart, a `NAME`
write, on `WRITE` — **not** `DELETE` — per
[RFC-0009 — vertex removal and subscriber eviction](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0009-vertex-removal-and-subscriber-eviction.md) §A.2.

**Mount and routing are the same path.** A created connection lives at `/net/<module>/<name>` and
routes by exactly that path: the routing key *is* the mount path, so the registry's precomputed
NAME run is exactly the prefix a hop prepends to `src` and the forward path assembles nothing per
hop (`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::make_connection_locked`,
`cpp/links/common/src/transport_vertex.cpp:Compose the mount key`;
[ADR-0061 — per-transport mount routing, strip-K L5 demux](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0061-per-transport-mount-routing-strip-k-l5-demux.md)).
The `/net/<module>` structural vertex is created lazily on first use, with `graph_.find` itself as the
dedupe rather than a second source of truth
(`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::make_connection_locked`). Because a
connection is addressed under `/net/<module>/`, a first-level local vertex cannot shadow one.

**Module naming is declared-only, by the application**
([ADR-0073](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0073-naming-authority-the-application-mints-one-predicate-gates.md)
§4). There is no derived default and no library-side auto-registration: linking a built-in
transport registers no module name, and an undeclared `(kind, role)` pair fails creation with
`SCHEMA_NOT_FOUND` (`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::module_for`). The
application declares each module
under a name it chooses through `register_module`
(`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::register_module`,
`cpp/links/common/include/libtracer/common/transport_vertex.hpp:transport_vertex_t::register_module`), a minting
boundary gated by the shared
segment-validity predicate — a reserved-character name answers `INVALID_PATH`. The built-in
transports export *suggested*-name constants (`kWsClientSuggestedModule`, …) an application may
adopt; `/net` itself is likewise only the recommended root convention (a constructor default).

**Creation is all-or-nothing.** A connection is built in three steps — register the identity
vertex, insert the `conns_` entry, wire the link into the router's `child_registry_t` — and only
the last can be refused: `add_child` answers `false` when the registry cannot grow, and it is the
only place that can say so (`cpp/core/include/libtracer/core/fwd_router.hpp:fwd_router_t::add_child`,
`cpp/core/include/libtracer/core/child_registry.hpp:child_registry_t::add`). A refusal unwinds the first
two in reverse —
retire the vertex, then erase the entry, which destroys the config-constructed socket — publishes
no liveness, and answers `BACKPRESSURE`
(`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::make_connection_locked`). Discarding that
`bool` left a connection reporting `UP` that no `dst` resolved, no inbound frame reached, and
`remove_child` did not know about — a ghost a peer could mint by creating connections until the
registry slab exhausted. A `provide_link` staging is consumed only once the wiring has succeeded
(`cpp/links/common/src/transport_vertex.cpp:(void)pending_links_.erase(staged_key)`), so a retry after the
pressure clears still finds its link.

**Liveness is the connection vertex's value.** `link_state_t` is six states —
`DORMANT`, `DIALING`, `RECONNECTING`, `UP`, `LISTENING`, `BIND_FAILED`
(`cpp/links/common/include/libtracer/common/transport_factory.hpp:link_state_t`). `DIAL` links use the first four;
`LISTEN`
links report listen-socket reachability with the last two, never a per-accepted-peer state. The
value is a 1-byte `VALUE` on the vertex, so it is `await`-able and subscribable: `subscribe
/net/<module>/<name>` streams every transition. The liveness *engine* that would drive these
automatically is not implemented — the value is set by the caller, and a config-constructed socket
reports `UP` or `LISTENING` at creation
(`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::make_connection_locked`).

**The accepted direction, and what is not realised.** RFC-0014 replaced the single global
`/net:children[]` catalog with the **per-module creator endpoint** at `/net/<module>/conn`, whose own
`:schema` is that module's config catalog. **The endpoint itself is implemented** (S2b): declaring a
module mints it, a `SPEC{name, config}` written there creates `/net/<module>/<name>` and a
`NAME{<name>}` removes it, with transport and role positional. `conn` is hidden from
`/net/<module>:children[]` (S4) while staying addressable for the creatability probe, and the old
catalog is **gone** (S7 — see above), so there is one door rather than two. A module may
declare its `conn:schema` catalog at `register_module` (S3's module-side half,
[#1815](https://github.com/avatarsd-llc/libtracer/issues/1815)): the endpoint serves it inside the
Amendment 3 `SETTINGS` and refuses a non-conforming `SPEC` `TYPE_MISMATCH`, while a module that
declares none answers the empty `SETTINGS` envelope. The `CREATE`/`WRITE` gating split (S2c) is
in; the link-liveness engine (S5, `self_heal_link_t`) runs for
kinds registered `self_heal_dial`, which since
[#1548](https://github.com/avatarsd-llc/libtracer/issues/1548) includes the built-in
point-to-point DIAL kinds. RFC-0014
delivers the *link*. The wire over it is a subscription, which an orchestrator writes in the
producer's own frame before it departs
([13 §Departure](../reference/13-network-formation.md#departure)).

### Connection settings are transport-private

`conn_settings_t` (`cpp/links/common/include/libtracer/common/transport_factory.hpp:conn_settings_t`) and
`conn_role_t` (`cpp/core/include/libtracer/core/link_kind.hpp:enum class conn_role_t`) are
a **device-private `:settings` facet** of a connection vertex
([ADR-0021 — the colon-field plane is the vertex ioctl](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0021-colon-field-plane-is-the-vertex-ioctl.md)
draws the standard / device-private line). They live on the `tr::net` leaf record and are **never**
the L4 vertex `:settings` surface — conflating the two would put `addr`, `port` and `kind` into
the universal settings surface of every vertex in the graph. (That surface's core namespace is
empty — RFC-0022 §3.B — which makes the separation structural rather than merely
disciplined.)

The record carries only the keys **every** transport kind shares. A kind's private configuration —
a QUIC certificate and key path, for instance — never lands here; that kind's own factory parses it
out of the raw config `SETTINGS` TLV handed to it alongside these settings.

Both families — the universal keys and every kind's private ones — are tabulated key by key on
[connection config](connection-config.md).

Inside the process a link is addressed by its connection vertex's handle (the router's connection-slot index), never by its name, and a bus peer by its `peer_handle_t`. There is no separate "link token": the connection vertex's handle is the link's only identity.

## Pitfalls

- **`add_child` returning `false` is not advisory.** A mount name of **any** width registers and
  resolves ([#523](https://github.com/avatarsd-llc/libtracer/issues/523)) — the descent makes one
  registry pass and matches each slot against the prefix of that slot's own `seg_count` — so there
  is no width pitfall left. What `add_child` does refuse, always and not only in debug, is a name
  no address could ever name: empty, containing an empty or over-long segment, or wider than
  `graph::kMaxSegments`; it also refuses a mount with no connection vertex (#1940), and refuses
  when the registry cannot grow. `false` means **nothing**
  was registered, so a caller that ignores it wires a link that is audible on its transport and
  resolvable by no `dst`, while `size()` and `live_size()` report the registry as healthy.
- **`remove_child` is removal; `link_down` is departure.** A link that merely dropped must take
  `link_down`, which evicts the temporary edges that deliver over it and keeps the registry entry.
  Calling `remove_child` on a reconnecting `DIAL` link permanently unroutes it, because under the
  RFC-0014 model a connection's *vertex* outlives its *socket*. Conversely, call `remove_child` **before**
  destroying the `transport_t`, or a forward can resolve a freed object.
- **Destroying a router while ANY other thread is mid-delivery aborts, unless the owner disarmed
  it and waited for `released()` (#3564).** The grace period `released()` waits for is
  process-wide: a delivery on another thread counts even when it runs on an unrelated router or
  graph. So in a process with more than one delivering thread, every router is torn down in two
  phases. Call `disarm()`, then destroy the router only once `released()` answers true. `disarm()` clears the graph seams the router installed, so no
  edge is admitted with one of its sends; `released()` is a non-blocking query that, once a QSBR
  grace period has passed, disarms the routed edges in place and answers true after a second
  grace. The library sleeps for nothing: the owner polls at its own pace, and a POSIX host can
  call `tr::platform::release_router` (`libtracer/platform/router_release.hpp`). Destroying a
  router that is not released is a programming error, like destroying a locked mutex: it is
  reported through the build's fault sink and aborts, in every build. Destroying it from inside a
  callback the graph or the router runs is the same error, because that callback's own bracket
  keeps the router from being released. With no delivery in flight on another thread, the
  destructor's own `disarm()` and `released()` already answer true, so a single-threaded owner
  needs neither call. A wire subscribe admitted after `disarm()` is answered, and gets an edge
  that delivers nothing. `tr::platform::released_router_t` is a router whose destructor releases
  it first, for a host or a test whose transports may still be delivering.
- **A NAME owns one receiver context, for the router's life (#884).** `remove_child` tombstones
  the child's `child_rx_ctx_t` where it stands — it stays on the lock-free published chain,
  because a receive thread may be walking it, but it answers no lookup — and `add_child` of that
  same NAME revives it rather than appending a second. Two consequences callers rely on: a
  re-added child resolves to its *current* tenancy on the bound path (`hop_mint` reads the
  registry slot's `conn_slot`, the same immortal slot on every registration of the name, and one
  re-added as a bus mount stops being bindable), and
  create/remove churn on a stable name set neither leaks a context nor lengthens the chain the
  bound hop walks. `receiver_ctx_count()` is the assertable form of the second, the twin of
  `child_registry_t::size()`, which follows the same rule.
- **A removed child's frames stop at the ingress (#2302).** A FWD frame that still arrives
  through a tombstoned receiver context, or through `on_frame` under a removed name, is dropped
  before any arm can forward or apply it. The `on_frame` door asks the registry once per frame
  (#2328, one child lookup per ingress frame): `child_registry_t::entry_by_name` answers the
  name's slot live, tombstoned, or absent, and the forward hop reads its mount run from that same
  slot. Only a name the registry never held takes the by-name fallback, where `src` grows by the
  bare inbound name.
- **A sink's `ctx` must outlive every possible delivery.** Sinks fire on transport receive threads,
  possibly several concurrently, and clearing a sink is the only thing that stops future calls.
- **`materialize()` returns an owner, not a span.** Holding `reply.materialize().bytes()` past the
  end of the full expression reads freed memory; bind the `view_t` to a named object first.
- **Configure children and sinks before frames flow.** `add_child` and the sink setters are
  control-plane calls; the forward path deliberately takes no lock, so concurrent reconfiguration
  is not part of the contract.
- **A bus link's own connection NAME is not a routable next-hop.** A `dst` that names a
  multi-peer link's NAME with a residual below it — rather than naming one of its peers — is
  **rejected** with `tr::path::invalid` (`0x0021`), never forwarded
  ([RFC-0020](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0020-bus-name-not-a-routable-next-hop.md)).
  Forwarding it would reach the bus endpoint's `send()`, which **broadcasts**, so one directed
  request would draw one reply per peer and scramble any client that correlates replies FIFO.
  Naming the mount *exactly* still terminates locally, and a peer-directed hop
  (`/net/<module>/<name>/<peer>/…`) still forwards — only the broadcast shape is refused.
- **A retired `ADVERTISE`, `COMPACT` or `HANDLE_NACK` is answered, never silent.** It is counted
  in `retired_rx` and answered with one bare `ERROR{tr::schema::type_mismatch}` on the link it
  came in on, even when that answer is refused (RFC-0032 §6.1, #1951). A bare outer `ERROR` is
  never answered.
- **A frame the router cannot route and answers to nobody is counted in `malformed_rx` (#3587).**
  That covers a frame holding a device-memory link or too short for a TLV header, an outer type
  that is neither `FWD`, retired nor a bare `ERROR`, and a frame from a removed child or from a
  bus peer its link does not name. A refused hop that cannot be answered, a delivery its door
  denies and a `REPLY` with no sink are still dropped uncounted.

## The rest of the plane

The router is the orchestrator, but most of the plane's surface is in the pieces
it delegates to — and each of those was extracted precisely so its rules could be
tested against hand-built frames with no live transport.

- **`op_resolver_t`** is the terminus half. When a `dst` names a vertex on *this*
  node, it applies the operation (READ / WRITE / AWAIT, plus any `:field`
  selector) against the graph and builds the reply as a rope: one exactly-sized
  head segment prepended to refcount-clones of the vertex's stored payload, never
  a serialize into a fresh buffer. It is local-only by construction — a `dst`
  that does not resolve locally is answered `NOT_FOUND`, and hop-by-hop
  forwarding stays the router's job.
- **The frame view** (`fwd_hdr_t`, `fwd_pre_t`, `dst_seg_walk_t`,
  `fwd_rebuild_t`, `stack_writer_t`) is the offset-dispatch
  cluster the forward hop reads a frame by: one header read as absolute offsets,
  the one routing peek (`peek_fwd_dst_any`) and the one `src` locator
  (`locate_fwd_src`) every arm reads, a fixed-capacity
  stack byte writer, and the shrunk-`dst` / grown-`src` head rebuild. Everything
  is templated over a cursor concept and yields **offsets, never spans**, so the
  same logic serves a contiguous frame and a link-walking rope and the caller
  re-slices from its own cursor.
- **`sink_slot_t`** (`tr::sink_slot_t` — layer-neutral; it has no `tr::net` spelling)
  holds the router's reply-terminus sink. A sink is a
  `{function pointer, context}` pair set from a control thread and read on every
  transport receive thread, so the two halves have to be published as a unit: a
  torn read hands a newly installed function the previous sink's context, and
  the sink casts that context. The slot is three words — a generation counter
  and the pair — published through the counter and read with plain atomic loads,
  so the frame path takes no lock and never spins: a reader that lands inside a
  publish reports *no sink* for that frame rather than waiting. An unset slot
  therefore costs one load, which is what the plain member it replaced cost, and
  the router serializes setters with one mutex no reader ever takes. It is the
  observer-shaped sibling of the transport plane's `receiver_slot_t`, which owns
  the same discipline plus the delivery-tier select ([transport](transport.md)).
- **The grammar** (`tr::wire::grammar`) is the shared TLV header/trailer core
  underneath all of that; it is documented with the codec on
  [frame-codec](frame-codec.md).

## API reference

```{doxygenstruct} tr::net::router_planes_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::fwd_router_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::router_stats_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::child_registry_t
:project: libtracer
:members:
```

```{doxygenclass} tr::sink_slot_t
:project: libtracer
:members:
```

### Terminus resolution

An inbound operation carries two claims, not one string: WHERE it arrived (the link name,
which the deliveries of a subscription that named no target route back through) and WHO sent it
(the opaque
per-peer handle the transport minted at accept). The ACL subject is derived from the second
at the terminus, which is what makes a per-writer subject reachable at `peer_named=false`
— see [ADR-0082 — the auth subject and `peer_named` are decoupled claims](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0082-auth-subject-and-peer-named-are-decoupled-claims-default-stays-false.md).

```{doxygenstruct} tr::graph::inbound_ref_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::op_resolver_t
:project: libtracer
:members:
```

```{doxygenenum} tr::graph::fwd_op_t
:project: libtracer
```

```{doxygenenum} tr::graph::reply_kind_t
:project: libtracer
```

### The FWD frame view

```{doxygenstruct} tr::net::fwd_hdr_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::fwd_pre_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::dst_seg_walk_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::fwd_rebuild_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::stack_writer_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::read_fwd_header
:project: libtracer
```

```{doxygenenum} tr::net::fwd_dst_kind_t
:project: libtracer
```

```{doxygenfunction} tr::net::peek_fwd_dst_any
:project: libtracer
```

```{doxygenstruct} tr::net::fwd_src_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::locate_fwd_src
:project: libtracer
```

```{doxygenstruct} tr::net::trailing_reverse_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::no_mint_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::peek_trailing_reverse
:project: libtracer
```

```{doxygenfunction} tr::net::rebuild_reply_own
:project: libtracer
```

```{doxygenfunction} tr::net::rebuild_request_reverse
:project: libtracer
```

```{doxygenfunction} tr::net::is_subscribe_request
:project: libtracer
```

```{doxygenfunction} tr::net::rebuild_fwd_forward
:project: libtracer
```

```{doxygenvariable} tr::net::kDstSegCacheSlots
:project: libtracer
```

```{doxygenvariable} tr::net::kFwdHead1Cap
:project: libtracer
```

```{doxygenvariable} tr::net::kFwdSrcHdrCap
:project: libtracer
```

```{doxygenvariable} tr::net::kFwdMaxIov
:project: libtracer
```

### The /net connection surface

```{doxygenclass} tr::net::transport_vertex_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::conn_settings_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::net::transport_factory_t
:project: libtracer
```

```{doxygentypedef} tr::net::transport_result_t
:project: libtracer
```

```{doxygenstruct} tr::net::factory_refusal_t
:project: libtracer
:members:
```

```{doxygenenum} tr::net::conn_role_t
:project: libtracer
```

```{doxygenstruct} tr::net::slim_net_t
:project: libtracer
:members:
```

## History

:::{dropdown} How the forward router got here
- `child_registry_t::size()` has had the same churn rule since #494/#521.
- `flat` started (#730) as the router's own four sites — the two ingress control-frame sub-rope
  flattens, the cold bus-name rejection flatten, and the per-delivery `COMPACT` egress one.
- The terminus half was not covered: the resolver's rope-tier flattens, one call below
  `resolve_terminus_rope`, took `rope_t::materialize`'s default global-heap backend, so a
  **fragmented** request from a peer allocated outside a bounded node's slab no matter what it had
  injected. The router now passes the same pointer to its `op_resolver_t` (#766).
- Since #793 `flat` also covers the rope tier's **single-link** ownership copy, which used to reach
  the global heap through `view::over_bytes` — so `own_wire`'s two branches no longer allocate from
  two different allocators depending on where the peer's fragmentation fell.
- Since #801 `flat` covers the **span (arena) tier's** `own_wire` as well — so which allocator a
  stored value's bytes come from no longer depends on which transport delivered the frame.
- `tr::sink_slot_t` is layer-neutral since #1049, when L4 took its three configuration seams into
  one.
- The superseded global spelling `write /net:children[] += SPEC{type, name, config}` was **retired**
  at [#492](https://github.com/avatarsd-llc/libtracer/issues/492) S7: the `client` and `listener`
  child types are no longer registered, so that write answers `SCHEMA_NOT_FOUND`. `:children[]` as
  an **enumeration** is untouched.
- #1951 (delete COMPACT): only the bus-name rejection site of `flat` survives the retirement of
  COMPACT (#1951). No delivery leg flattens since the `COMPACT` leg that did was retired (#1951).
  The label store that used to be the named residual of the delivery-drop rule went with COMPACT
  (#1951).
- The inbound-FWD and raw-frame observers that shared the sink slot were deleted, #2277.
:::

## See also

- [transport — the wire seam](transport.md) — what `fwd_router_t` sends through.
- [graph — vertices & dispatch](graph.md) — the terminus the router resolves against.
- [interface map](interface-map.md) — the net plane in the cross-cutting view.
- [Two nodes over a wire](../examples/two-node-fwd.md) — a runnable two-node forward and reply.
- [Reference 13 — network formation](../reference/13-network-formation.md) and
  [Reference 04 — communication flows](../reference/04-communication-flows.md) — the same model
  described implementation-independently.
- [Failable allocation and backpressure](../design/allocation-and-backpressure.md) — the drop rule
  and the block-source seam.
- [Concurrency and scaling](../design/concurrency/README.md) — where this implementation's measured
  costs live, with their conditions.

[#491]: https://github.com/avatarsd-llc/libtracer/issues/491
