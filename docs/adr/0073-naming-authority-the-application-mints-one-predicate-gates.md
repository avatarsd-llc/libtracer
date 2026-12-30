# Naming authority: the application mints, one predicate gates every boundary

<!-- status: accepted -->

Status: **accepted; §1–§4 implemented** — §1 is `graph::valid_segment` (`cpp/core/include/libtracer/core/path.hpp:56`), called at both minting boundaries (`cpp/core/src/graph.cpp:1866`, `cpp/links/common/src/transport_vertex.cpp:137`); §2 is the `p<slot>` bus-session naming, spelled `p<slot>~<gen>` since the 2026-10-20 amendment (`cpp/links/ws/include/libtracer/ws/transport_ws.hpp:64`); §3 is the bus-NAME-with-residual rejection in the mount descent (`cpp/core/src/fwd_router.cpp:149-154`); §4 is declared-only modules answering `SCHEMA_NOT_FOUND` (`cpp/links/common/src/transport_vertex.cpp:155-157`). [#426](https://github.com/avatarsd-llc/libtracer/issues/426), [#688](https://github.com/avatarsd-llc/libtracer/issues/688) and [#621](https://github.com/avatarsd-llc/libtracer/issues/621) are closed; [#491](https://github.com/avatarsd-llc/libtracer/issues/491) is still OPEN — see the §Consequences erratum, which refuted the recipe this ADR predicted for it. §5 stays declined: [#622](https://github.com/avatarsd-llc/libtracer/issues/622). Grill ruling of 2026-08-01 over the five-issue naming cluster.

## Context

Five open issues turned out to be one question — *who may mint a name in the graph, and must every minted name be expressible in the addressing grammar?* — answered inconsistently at every boundary:

| boundary | today's minting | defect |
| --- | --- | --- |
| bus transports (ws, tcp) naming accepted peers | `<ip>:<port>` — contains two reserved characters | enumerable but unaddressable; **taints the accumulated return route**, so a reply cannot walk back (#426) |
| wire `create_child` accepting a peer-supplied name | any non-empty bytes | a peer mints `a/b` or `x:y`; the vertex registers, lists, and can never be addressed by a conforming client (#688) |
| `module_for` deriving `<kind>-client` for unregistered kinds | core invents path text for transports it has never heard of | the application does not own its own path shape (#621) |

`reference/03` already states the rule as a MUST — reserved characters (`/ : . * ?`; brackets deferred to address-index parsing) must not appear inside segment bytes — but only `path_t::parse`, the *local string* tier, enforces it. The recurring defect is the drift between tiers (same shape as #681), not any single missing check.

## Decision

### §1 — The invariant: a name that enters the graph MUST be expressible in the addressing grammar

Enumerable implies addressable — a vertex the graph will list is a vertex a conforming `dst` can reach. Enforcement is **total at every minting boundary** through **one shared predicate** (the segment-validity check `path_t::parse` already applies: reserved set, `kMaxSegmentBytes`, and segment count where composition is possible), never per-site copies. The predicate is the single place the reserved set ever changes. A wire-supplied name that fails it answers `INVALID_PATH`, the same status the local tier answers for the same bytes.

The rejection is wire-visible for #688 — a create that used to "succeed" now errors. That is the point, not a cost: what it created was unreachable, and the protocol is DRAFT.

### §2 — Session naming is two-tier: creator-chosen, else node-assigned `p<slot>`

- A connection created through the control vertex (the RFC-0014 creator endpoint) carries its **creator-chosen name**, exactly as today — preserving retried-create idempotency (`PATH_IN_USE`, not a duplicate connection).
- A session with **no creator** — a bus listener accepting an inbound peer — gets the node-assigned fallback **`p<slot>`** (the slot index is already the identity the transport uses; legal by construction; shortest possible `src` bytes on a string that rides every bus-ingress return route).
- The `<ip>:<port>` string leaves the graph: transport diagnostics only. If [#584](https://github.com/avatarsd-llc/libtracer/issues/584) rules per-peer facets in, the endpoint string is their first tenant — this ADR deliberately does not mint the first facet as a rename side effect.
- Documented semantics: *a fallback bus peer name identifies a session, not a device.* A peer that reconnects may land in a different slot. Device-stable identity is a named link — which was already true of the ephemeral-port name this replaces.

Rejected: a sanitized `ip_port` name (longer wire segments, needs a canonical collision-free encoding, and it lies about stability across slot recycling).

### §3 — A bus link's NAME is not a routable next-hop

Routing a `dst` through a bus link's own connection NAME today **broadcasts** (`ws_server_transport_t::send` fans out to every open peer), so one directed request draws N replies and scrambles FIFO reply correlation — the failure that broke the #409 topology walk. Ruled: an inbound FWD whose next hop is a bus link's NAME is **rejected**; only the link's *peer names* route. A `dst` is a directed route to one terminus; fan-out belongs to the subscription plane, where N deliveries exist because N subscribers asked. Rejected alternatives: keep-and-document (breaks one-request-one-reply by construction) and verb-dependent routing (write broadcasts, read rejects — makes addressability depend on the operation, which no other hop does).

This is spec-touching (RFC-0004 §B territory) and lands through the RFC instrument, not a silent patch.

### §4 — Modules are declared-only, by the application; `/net` is a recommendation

1. **`module_for`'s derived `<kind>-client` / `<kind>-server` fallback is removed.** Creation with an unregistered kind fails explicitly with `SCHEMA_NOT_FOUND` (the unknown-SPEC-`type` convention).
2. **No library-side auto-registration.** Linking a built-in transport registers nothing; the application explicitly registers each module under a name it chooses (built-ins keep exporting factories and may ship a suggested-name constant, but the `register_module` call is always application code). Registration is a minting boundary, so §1's predicate runs there.
3. **`/net` is demoted to a documented naming recommendation** — a convention for interop legibility, never a library rule. It is already only a constructor default; wording that implies it is structural (RFC-0014 §1 "mounted flat under `/net`") gets an erratum-grade correction.

**BREAKING twice** (derived names gone; auto-registration gone). The consumer fix is one explicit `register_module` call per module — which is the point: every module segment in the graph then traces to an application decision. Rides the v0.7.0 cut.

### §5 — Node-assigned connection names for the creator path: declined (#622)

The amendment's only gain — node-assigned naming — now exists where it is coherent (§2's creatorless fallback), while the creator path keeps the property the amendment would have destroyed: a retried create over a lossy link answers `PATH_IN_USE` instead of silently minting a second connection. An application that wants nameless-append semantics names its connections `"0"`, `"1"`, `"2"` today — zero protocol change, nothing imposed. Revival condition recorded in `.out-of-scope/node-assigned-connection-names.md`: a demonstrated need for node-assigned names *with* retry safety, whose correct shape is a client-supplied idempotency token separate from the name — strictly more machinery, which is why the status quo wins.

## Consequences

- The third-party orchestration recipe (#491) becomes fully computable **offline**: an orchestrator C creates the B→A link through B's creator endpoint under a name *C chose* (§2's creator tier — this is what §5 preserved), then writes the subscription with the B-rooted target it can compose from that name, then departs. The topology walk demotes from prerequisite to discovery aid, needed only for links the orchestrator did not create. ADR-0026 already makes the subscribe-write identical for consumer, firmware, and orchestrator — no new surface, no companion RFC.

  > **Erratum, 2026-08-01 (#491) — the last sentence of the bullet above is WRONG.** A conformance test built to this recipe (`test/491-orchestrate-and-depart`) refutes it at the subscription step, and the refutation was verified against `main`:
  >
  > 1. The wire `:subscribers[]` door executes **`s.target_key.reset()`** (`cpp/core/src/graph.cpp:1630`) — *"a PATH child names the consumer at ITS origin — never a local re-dispatch target"* — so the B-rooted target the orchestrator composed is **discarded**, and the edge binds to `(caller = the inbound session, return_route = the accumulated src)`. The producer's updates are delivered to **the orchestrator**, not to A.
  > 2. On the orchestrator's departure, `fwd_router_t::link_down` → `graph_t::evict_link_edges` (`cpp/core/src/fwd_router.cpp:691`) removes that edge, so nothing survives at all.
  > 3. The dual that *does* resolve a mount-path target, `fwd_router_t::subscribe_toward` (#739), is **host-local only** — not reachable from the wire.
  >
  > What survives: the *creation* half (step 1 — a remote creator write under a creator-chosen name) works end to end, and offline computability of the target **string** is real. What fails is the inference that an identical write yields an identical *binding* — the binding is derived from the **arrival session**, which differs for a third party. ADR-0026 is not contradicted; the conclusion drawn from it here was.
  >
  > **A companion RFC IS needed** (RFC-0004 §D territory): a ruled behaviour for a wire SUBSCRIBER whose target routes through a mount — presumably resolving it through the ADR-0061 descent and storing the mount link, so the edge outlives the writer. Tracked on #491, which is back in `needs-triage`. `reference/13` §Boundaries already flagged this gap; its open-question wording was the accurate one.
  >
  > **Note (2026-12-30):** that RFC is
  > [RFC-0021](../spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md). With its
  > Amendments 2 and 3 the recipe works as the bullet says: the target is read in the producer's
  > frame whoever writes it, and the record's `permanent` bit keeps the edge when the delivery
  > link drops.
- The #409 walk's `routable: false` special case for bus links becomes removable once §2 and §3 land.
- One predicate to maintain; a future minting boundary (e.g. #603's label tables, if labels ever surface as names) adopts it rather than re-deriving the rule.

## Amendment (2026-10-20): the §2 fallback name carries the tenancy generation

§2's fallback spelling becomes **`p<slot>~<gen>`**: the slot index, then `~`, then the generation the transport mints for that tenancy of the slot (the `peer_handle_t` generation, never 0). Both slot servers spell it this way: `slot_server_t` in `cpp/platform/blocks/posix-sockets/src/posix_endpoint.cpp` and the ESP-IDF `httpd_ws_link_t`. The name is still legal by construction (`~` is not in the reserved set) and still names a session, not a device. What changes is that a reused slot gets a **fresh** name. A route another node still holds for the previous tenancy then names nobody: the delivery is refused, and the refusal reaps the stale edge.

The rest of §2 stands. The slot is still the identity the transport uses internally: the slot part (`net::session_slot_of`) keys what is bounded by the slot, such as the session anchor ([ADR-0044](0044-stateless-transport-peer-enumeration-separate-paths-client-side-identity.md) amendment). The full name keys what belongs to one session, such as edges, labels, pending awaits and the peer-link lookup. A name with a stale generation, or with no generation, resolves to no open session. The `src` bytes grow by the generation's digits, which is the cost the §2 rationale weighed; the shortest-name argument now yields to "a name is never inherited by a later session".

## Amendment (2026-12-30): a session may carry a lasting name

*Accepted for [#3513](https://github.com/avatarsd-llc/libtracer/issues/3513) with
[RFC-0031](../spec/rfcs/0031-bus-session-anchors-are-children-of-their-door.md) Amendment 1, which
holds the rule. Implemented for the owner's host API and the WebSocket admission
and authentication results; the wire field `:name` and the name from a Noise key are not.*

§2 gains a middle tier. A session with no creator is named, in this order, by:

1. the owner, who writes the session's `:name`;
2. the link, from a name the application's admission result supplies or from a key the handshake
   proved;
3. the fallback `p<slot>~<gen>`, unchanged.

**What stays.** The application still decides: it writes `:name`, it supplies the admission result,
or it chooses a link that proves keys. §1's predicate still gates every name, and a lasting name
also refuses `~`. That character is the whole difference between the tiers: a name with `~` belongs
to one session, a name without it may return.

**What §2 rejected stays rejected.** A sanitized address "lies about stability across slot
recycling". A link may now show an address in a session name, but with the generation behind it
(`ip-10-0-0-5~41`), so it promises no more than `p0~41` does.

**Keys inside the node do not move.** Edges, awaits, labels and the anchor stay keyed by the slot
and the generation. Where the 2026-10-20 amendment says that the full name keys what belongs to one
session, read the fallback name, whatever name is in effect.
