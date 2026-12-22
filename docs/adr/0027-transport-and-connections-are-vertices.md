# A transport — and each connection within it — is a first-class `/` vertex, created and configured through the same in-band API as any other vertex

<!-- status: accepted; superseded-in-part-by: ADR-0059 -->

Status: accepted. **Refined by [ADR-0059](0059-creator-endpoint-creation-and-removal-are-writes-to-a-vertex.md)** on one narrow point: the **`:children[]` spelling** of the §Decision worked example (`write /B/net/quic:children[] += SPEC{type=client, …}`, and "*its catalog is `{client, listener}`*") is superseded — creation is a write to a **creator endpoint vertex** (`write /net/export SPEC{type,name,config}`), and the catalog is that endpoint's own `:schema`. **This ADR's substance is untouched and is what ADR-0059 leans on**: transports and connections are `/` vertices, and distinct identity ⇒ `/`. Only the *spelling* of the creation write changes; what gets created, and that it is a vertex, does not.

> **Erratum (2026-07-30), [#583](https://github.com/avatarsd-llc/libtracer/issues/583):** the §Decision worked example shows
> `(read):stats   await (link up / down)` on a connection vertex. **A per-connection `:stats`
> FACET is not implemented and never was**: `:stats` is not a facet *of the addressed vertex*,
> and a write to any `:stats` spelling answers `ERROR{tr::schema::not_found}`, as does an
> `await`, which ignores a `:field` selector entirely ([#585](https://github.com/avatarsd-llc/libtracer/issues/585)).
> **Amended 2026-08-23 ([#1503](https://github.com/avatarsd-llc/libtracer/issues/1503)):** the
> name `stats` IS now in the field namespace, which reads
> `{subscribers, acl, children, settings, schema, identity, stats}` — but in the opposite
> shape to this example. RFC-0010 Amendments 1 and 2 make `:stats.<class>.<name>` a
> **node-scoped** census in the `:identity` mould: it takes no vertex, every vertex answers
> identically, and a link's counters are read as `<any-vertex>:stats.link.<child>` rather than
> as a facet of that link's connection vertex. The example is annotated rather than rewritten,
> and this ADR's substance — distinct identity ⇒ `/` vertex — does not depend on the spelling. Prose elsewhere in this ADR that uses the *word* "stats" to mean
> "a subsystem with its own lifecycle and counters" is the correct statement of that rule and is
> untouched.

> **Erratum (2026-08-03) — §Decision 2's closing clause "bounded only by `MAX_HOPS`" is withdrawn.**
> It is a fourth site of the clause [ADR-0038](0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md)'s
> 2026-07-30 erratum retracted ("**No such cap exists.** … And it must not be implemented"); that
> erratum's own 2026-07-31 correction records that the retraction had to sweep the *citing* documents
> and names three sites (ADR-0038 ×2, ADR-0037's Status line) — this one was missed. No hop counter,
> hop cap or `MAX_HOPS` constant exists anywhere under `cpp/core/`. **What actually bounds a
> bare-FWD
> route is `dst`-monotonicity alone.** The arbitrary-folding / self-healing claim the clause was
> attached to stands on its own and never depended on the cap.

> **Erratum (2026-08-20), [#1392](https://github.com/avatarsd-llc/libtracer/issues/1392) — the `:settings` spelling of a connection's scalars is superseded.**
> The §Decision worked example and the rule of thumb below it put a connection's `addr` / `port` /
> `role` / `keepalive` in its `:settings`. **That namespace no longer exists**:
> [RFC-0022](../spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.B
> (as replaced by its Amendment 1) deleted `settings_t` outright, so a write to any flat name under
> `:settings` answers `SCHEMA_NOT_FOUND` caller-independently and only the read container plus its
> reserved `app` subkey survive. A connection's scalars are **creation-time config**, carried in the
> creating `SPEC` and parsed into the transport-private `tr::net::conn_settings_t` — an ADR-0021
> §Decision 3 *device-private* facet, reached through the transport kind's own config door, with no
> post-creation edit of any kind. **This ADR's substance is untouched**: the dividing rule
> *distinct lifecycle/identity ⇒ `/` vertex; scalar config of a thing ⇒ config on that thing* is
> exactly what still holds — only the spelling of its second half moved. The current statement is
> [reference/19](../reference/19-transports-are-vertices.md) §What is a vertex, and what is not.

[ADR-0021](0021-colon-field-plane-is-the-vertex-ioctl.md) established the `:` field plane as a vertex's `ioctl` and **rejected** turning a vertex's *control facets* (`/v/acl`, `/v/subscribers`) into `/` sub-vertices, because that dissolves one-identity atomicity. [ADR-0017](0017-in-band-vertex-creation-controller-orchestration.md) made vertex creation an in-band, ACL-gated `:children[]` write. The open question for third-party network formation: **how does an orchestrator (typically a web UI) bring up a transport link — e.g. a QUIC connection from B to A?** A first sketch squeezed it into a `transport_quic:peers[]` field. This ADR rejects that and places the transport in the path tree.

## Decision

**A transport is a vertex, and each connection/listener inside it is its own vertex** — addressed with `/`, configured with `:`, created with `:children[]`, observed with `await`, and ACL-gated like everything else:

```
/mydevice/net/quic/                       ← transport vertex
            ├─ server/      :settings{ bind_addr, port, role=LISTEN }
            └─ peers/
                 └─ <peerA>/ :settings{ addr, port, role=DIAL, keepalive }
                            :acl{…}   (read):stats   await (link up / down)
```

This **does not contradict [ADR-0021](0021-colon-field-plane-is-the-vertex-ioctl.md)**, and the distinction is the whole point:

- **`:` facets** are control surfaces *of one data vertex's identity* (a sensor's `:acl`, `:subscribers`). Making *those* `/` children would dissolve the vertex — rejected by ADR-0021, still rejected.
- **`/` vertices** are *genuinely distinct subsystem identities with their own lifecycle, stats, and children*. A transport, and each live connection, **is** such a thing — it is created and destroyed, it has up/down state to `await`, it has per-connection stats and its own ACL. It is not a facet of a sensor; it is its own component. So it belongs in the path tree.

Rule of thumb: **distinct lifecycle/identity ⇒ `/` vertex; scalar config of a thing ⇒ `:settings` on that thing.** (So a connection's `addr`/`port`/`role` are its `:settings`, not `/params/<addr>` path nodes.)

Two consequences make the model close on itself:

1. **Opening a connection is the same in-band creation as instantiating a controller ([ADR-0017](0017-in-band-vertex-creation-controller-orchestration.md)).** The transport vertex supports `:children[]`; its catalog is `{client, listener}`. A web UI opens a QUIC link with the identical mechanism it uses to create a PID controller:
   ```
   write /B/net/quic:children[] += SPEC{ type=client, peer=A, addr=A_addr, role=DIAL }
   ```
   A node is therefore **one path tree** — data endpoints, controllers, *and* transports — all read/written, created, ACL'd, `await`'d, and reconciled uniformly. This is what lets a third party form the whole network with nothing but ordinary vertex writes (the "uniformly exploit the edge-node capability from the web UI" requirement).

2. **Default link direction: the consumer dials, the producer pushes** — the SSE / HTTP-server-streaming shape that pairs with consumer-initiated subscription ([ADR-0026](0026-consumer-initiated-subscription-client-write.md)). The consumer (client) opens the link by creating a `role=DIAL` connection on *its own* transport; the producer accepts and fans out back over it. This also resolves NAT for the common case — the constrained leaf dials *out*. `role` is an explicit per-connection setting, so the direction is **overridable**: a constrained-producer-with-many-consumers (or NAT-on-both-sides) flips to dialing *out* to **any peer that has ≥2 transports** — a forwarding hop, *not* a "router" role ([ADR-0014](0014-router-cycle-termination-hop-count.md), [reference 07](../reference/07-host-embedding.md)). Because any node can forward, the network folds arbitrarily (pure-decentralized, self-healing), bounded only by `MAX_HOPS`.

## Considered options

- **Transport config as a `:settings`/`:peers[]` field on some vertex.** Rejected: a connection has independent lifecycle, up/down state, stats, and ACL — it is an identity, not a facet. Cramming N connections into one field loses per-connection `await`/ACL and breaks the uniformity that makes orchestration generic.
- **Out-of-band transport config (a TOML file / private API).** Rejected: a third-party orchestrator could then not form links with the same read/write it uses for everything else; it would need a side channel and per-device adapters.
- **Connection parameters as `/`-path nodes (`/quic/peers/<addr>/params/<port>`).** Rejected: blurs the `:`-vs-`/` rule. The *connection* is the identity (`/…/peers/<peerid>`); its scalars are `:settings`.

## Consequences

- **The web UI is not special.** It is an ephemeral peer with delegated admin that writes transport-connection vertices and subscriber edges into other devices, then disconnects — leaving those devices linked. Orchestration needs no orchestration-specific protocol.
- **Transport links participate in the same ACL, `await`, and reconcile machinery** as data and controllers — one model, one mental model.
- **Dial direction is a deployment knob**, not a protocol rule; the consumer-dials default + forwarding-hop fallback covers leaf-out, fan-out-server, and folded-mesh topologies. There are **no `router`/`orchestrator` roles** — only transient hats any peer wears; the network is pure-decentralized and self-healing. The end-to-end flow is in [reference/13](../reference/13-network-formation.md).
