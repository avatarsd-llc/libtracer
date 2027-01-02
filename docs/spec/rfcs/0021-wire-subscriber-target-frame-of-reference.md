<!--
SPDX-License-Identifier: CC-BY-4.0
SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
-->

# RFC 0021 — The frame of reference of a wire SUBSCRIBER's PATH target

<!-- status: accepted -->

| Field | Value |
| ---- | ---- |
| **RFC** | 0021 |
| **Title** | The frame of reference of a wire SUBSCRIBER's PATH target |
| **Status** | **accepted** — maintainer ruling 2026-08-01: §3's fork is resolved in favour of **(b), the producer's frame**, and §E is answered **1 — `SUBSCRIBE` is sufficient authority**. Comment window waived for a sole maintainer (precedent: RFC-0020). **Implemented (#491)**: §4.B.1 (mount-routed target) and the mount-involving refusals of §4.B.3 are live at the wire door. **Amendment 1** (§4.B.2, 2026-08-15, [#491](https://github.com/avatarsd-llc/libtracer/issues/491)) closes §7 open question 3 by **RESTRICT**: the wire door is **mount-routed-only**, §4.B.2's purely-local arm is **rejected**, and a `PATH` matching no mount keeps the arrival-session (sender's-frame) meaning **permanently** — which is what the implementation already does and what every existing sender sends. **Erratum** (2026-10-08, [#2016](https://github.com/avatarsd-llc/libtracer/issues/2016)): reference/05 now says `target_path` is optional on the routed append, as §4.D already did. **Amendment 2** (accepted 2026-12-30, [#3517](https://github.com/avatarsd-llc/libtracer/issues/3517)) withdraws Amendment 1: a `PATH` always names a place on the producer. **Implemented** by #3517 in the C++ reference implementation. **Amendment 3** (accepted 2026-12-30, [#3460](https://github.com/avatarsd-llc/libtracer/issues/3460)) lets the record say whether it outlives the connection in its target path. **Implemented** by #3460 in the C++ reference implementation. **Amendment 4** (accepted 2027-01-01, [#1946](https://github.com/avatarsd-llc/libtracer/issues/1946)) refines Amendment 2 rule 2: a target composed from a return address that ends in a reply token drops that one segment. **Implemented** by #1946 in the C++ reference implementation. **Amendment 5** (accepted 2027-01-01, [#1946](https://github.com/avatarsd-llc/libtracer/issues/1946)) refines Amendment 3 rule 7: a duplicate append whose way back moved refreshes the entry in place, by the entry's own subject only. **Implemented** by #1946 in the C++ reference implementation. |
| **Author** | filed from the #491 refutation, 2026-08-01 |
| **Amends** | [RFC-0004](0004-remote-operation-addressing.md) §D (operation semantics), §E (delivery/fanout). Amendments 2 and 3 also amend [RFC-0009](0009-vertex-removal-and-subscriber-eviction.md) §D.5, [RFC-0022](0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.A, [RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.7 item 2, [RFC-0035](0035-subscribers-slot-surface-suspend-and-manage.md) §3, §6.2 and §9, and [RFC-0036](0036-two-rights-fields-are-paths-under-their-vertex.md) §3.4 |
| **Tracking** | [#491](https://github.com/avatarsd-llc/libtracer/issues/491) |
| **Related** | [ADR-0026](../../adr/0026-consumer-initiated-subscription-client-write.md) (consumer-initiated subscription), [ADR-0061](../../adr/0061-per-transport-mount-routing-strip-k-l5-demux.md) (strip-K descent), [ADR-0073](../../adr/0073-naming-authority-the-application-mints-one-predicate-gates.md) §Consequences erratum, [#739](https://github.com/avatarsd-llc/libtracer/issues/739) (`subscribe_toward`, the host-local dual) |

## 1. Summary

A `SUBSCRIBER` TLV may carry a `PATH` child. The wire encoding for it exists and is pinned by a conformance vector; **its meaning is not defined by any normative text**, and the reference implementation discards it. This RFC asks the protocol to say what that `PATH` means — specifically, **whose frame of reference it is spelled in** — and proposes that when it routes through a transport mount it is the *delivery route in the producer's own frame*, binding the edge to that mount link rather than to the session the subscribe-write arrived on.

## 2. Motivation — a documented capability does not work

[CONTEXT.md](../../../CONTEXT.md) §Network formation describes an **orchestrator** that joins temporarily, wires data flows between *other* devices, and departs, "leaving the wired devices talking to each other — the patch-cable that outlives the hand." [ADR-0026](../../adr/0026-consumer-initiated-subscription-client-write.md) makes the subscribe-write identical whether it comes from the consumer, from firmware, or from a third-party orchestrator.

A conformance test built to that model (issue #491, branch `test/491-orchestrate-and-depart`) **fails**, and the failure is structural rather than a bug:

1. The wire `:subscribers[]` door discards the `SUBSCRIBER`'s `PATH` child outright — `s.target_key.reset()` in `graph_t::subscribe_wire`, commented *"a PATH child names the consumer at ITS origin — never a local re-dispatch target."* The edge is instead bound to `(caller = the arrival session, return_route = the accumulated src)`.
2. Deliveries therefore ride back to **whoever wrote the subscription** — the orchestrator — not to the consumer it named.
3. When the orchestrator departs, `fwd_router_t::link_down` → `graph_t::evict_link_edges` removes that edge, so nothing survives at all.

The host-side dual that *does* resolve a mount-path target, `fwd_router_t::subscribe_toward` ([#739](https://github.com/avatarsd-llc/libtracer/issues/739)), is reachable only in-process — there is no wire door onto it.

**The precise error to avoid repeating** (recorded as an erratum on ADR-0073 §Consequences): ADR-0026 is correct that an orchestrator issues the *identical write*. What does not follow is that an identical write yields an identical **binding** — the binding is derived from the *arrival session*, which differs for a third party.

## 3. The fork this RFC exists to resolve

A `SUBSCRIBER`'s `PATH` child can be read two ways, and v1 never said which:

| reading | meaning | consequence |
| --- | --- | --- |
| **(a) consumer's own frame** — today's implementation comment | "this is who I am, at my node" — informational provenance | the field is inert on the wire; third-party origination is impossible; CONTEXT.md's orchestrator model is aspirational |
| **(b) producer's frame** — this RFC's proposal | "deliver to this address, resolved from *your* root" | third-party origination works; the edge outlives its writer |

Reading (b) is the same frame every other routed address on the wire already uses: a `FWD`'s `dst` is resolved from the receiver's root, and a subscription's delivery *is* a write (RFC-0004 §D). Under (a) the `PATH` is the only address on the wire spelled in the sender's frame — an inconsistency that is itself an argument for (b).

## 4. Proposed change

### A. The `PATH` child is the delivery target, in the producer's frame

A `SUBSCRIBER` carrying a `PATH` child MUST have that path resolved **from the receiving (producer) node's own root**, by the same resolution a `FWD` `dst` receives — the strip-K mount descent of ADR-0061.

### B. Resolution outcomes

1. **Routes through a transport mount** — the leading segments name a registered mount, with a residual below it. The edge binds to `(link = that mount's registry identity, return_route = the residual)`. This is exactly what `subscribe_toward` computes in-process today.
2. **Names a purely local vertex** — no mount is involved. ~~The edge binds as a **local re-dispatch target**, identically to the in-process subscribe door.~~ **REJECTED by amendment 1 (2026-08-15) — see below.** The wire door is mount-routed-only: a `PATH` matching no mount keeps the **arrival-session (sender's-frame)** binding, permanently and by decision rather than by deferral. §7 open question 3 is closed.
3. **Resolves to nothing**, or names a mount exactly with no residual, or (per [RFC-0020](0020-bus-name-not-a-routable-next-hop.md)) names a bus link's own connection NAME — the subscribe-write is **rejected**; §F fixes the code. **The mount-involving arms only:** a target that names no mount at all is the same address as outcome 2's, and after amendment 1 it is not an error at all — it is the defined arrival-session binding.

> **Withdrawn by Amendment 2 (2026-12-30), below.** The text is kept as the record.

**Amendment 1 ([#491](https://github.com/avatarsd-llc/libtracer/issues/491), 2026-08-15) — outcome
B.2 is withdrawn: the wire door is MOUNT-ROUTED-ONLY, and a `SUBSCRIBER` `PATH` matching no mount
keeps the arrival-session (sender's-frame) meaning permanently.** Maintainer ruling on §7 open
question 3 (RESTRICT, 2026-08-15). **Instrument: amendment**, not erratum —
`GOVERNANCE.md` §"Errata, amendments, and the comment window" reserves "a behaviour a conforming
peer could observe" for an amendment, and this fixes what a peer's non-mount `PATH` means. Comment
window waived by default while solo-maintained, invoked here as waived (solo-maintainer project;
precedent RFC-0020 and this RFC's own 2026-08-01 ruling). The normative content, in full:

- **The rule.** A `SUBSCRIBER` `PATH` child is resolved per §A, and **only** the mount-routed
  outcome B.1 binds a delivery route. A `PATH` whose resolution involves **no mount** does not
  enter §B at all: the edge binds to the arrival session and the accumulated `src`, exactly as
  §D's absent-`PATH` case does, and the `PATH` is provenance in the **sender's own** frame —
  reading (a) of §3, kept deliberately for this one address shape. It is **not** an error and
  MUST NOT answer `0x0021`; §F's rejection covers the mount-involving arms of B.3 only.
- **The blast radius is the reason.** The wire door is peer-triggered, and permitting B.2 would
  let a remote peer provoke **edge allocations on arbitrary local vertices** of the producer's
  graph — an address space the peer chooses, unbounded by any mount the producer registered.
  That is precisely the class [ADR-0080](../../adr/0080-reclamation-policy-is-a-build-time-closed-per-target-seam.md)
  and [ADR-0079](../../adr/0079-allocation-store-composition-defaults-to-per-plane-mid.md) fence:
  peer-driven allocation against an injected, per-target-bounded store. Restricting the door to
  mount-routed targets bounds the reachable set to links the producer itself registered.
- **No capability is lost, only a remote spelling.** The **in-process** door
  (`fwd_router_t::subscribe_toward`, [#739](https://github.com/avatarsd-llc/libtracer/issues/739),
  and `graph_t::subscribe`) still reaches purely-local vertices with a local re-dispatch target.
  The node's own trusted code keeps the full frame of reference; what is excluded is the peer's
  ability to spell that same target over the wire. This is the same *local-or-governed-channel*
  asymmetry [RFC-0005](0005-subtree-subscriptions.md)
  amendment 1 drew for write-create, and it is drawn here for the same reason: the two callers
  differ in exactly the property that matters — one is the owner, the other is a peer.
- **Permitting would have broken every existing sender.** §5's compatibility claim was already
  recorded **FALSE** (below): the TypeScript client's `subscribe` sends
  `SUBSCRIBER{PATH <its own reply endpoint>}` on **every** subscription, and most of
  `cpp/core/tests/acl_test.cpp` spells the `PATH` the same way — all in the CONSUMER's frame. Under a
  full §B those become either a wrong-frame local binding or a `0x0021` refusal. RESTRICT is the
  only arm under which those senders stay correct **as written**, and it is the arm the shipped
  implementation (#491) already takes — so this amendment costs zero code.
- **Compatibility.** Nothing changes: no code, no vector, no byte. The amendment converts a
  deferral into a decision, so the reference implementation's existing behaviour becomes the
  defined behaviour rather than a placeholder for an unruled arm. **No conformance vector
  changes** — vector `subscriber/target-local` (§G.2) is withdrawn with the arm it tested.

### C. Lifetime — the property the whole change exists for

Because outcome B.1 stores the **mount** link, the edge is no longer keyed to the writer's session, so the writer's departure does not evict it: `evict_link_edges(<writer's session>)` no longer matches. The edge instead lives and dies with the *delivery* link, which is the correct lifetime — it is the link the data actually flows over.

### D. Absent `PATH` child — unchanged

> **Restated by Amendment 2 (2026-12-30), rule 2.**

A `SUBSCRIBER` with no `PATH` child keeps today's behaviour exactly: bind to the arrival session, deliver along the accumulated `src`. This is the consumer-subscribes-for-itself case, which is the overwhelmingly common one, and it is untouched. **No existing flow changes.**

### E. Access control — the open question this RFC most needs answered

The `SUBSCRIBE` gate on the producer's `:acl` continues to run under the *writer's* caller context (#81, ADR-0026): an orchestrator must hold `SUBSCRIBE` on the producer to wire anything at all.

But (b) grants a genuinely new power: **a third party holding `SUBSCRIBE` on a producer can direct that producer's data to any node the producer can reach.** Under (a) it could only direct data to itself. Candidate answers, none yet ruled:

1. `SUBSCRIBE` is sufficient — the right to subscribe already implies the right to route the data, and an orchestrator that can write a subscription can equally read the value and forward it.
2. A distinct right is required for a subscription whose target is not the writer (a "wire-elsewhere" right), so a merely-observing peer cannot redirect a stream.
3. The producer's node validates the target against its own policy (e.g. targets must be links the producer created).

Answer 1 is the smallest and is probably right — the forwarding argument is strong — but the asymmetry deserves to be stated deliberately rather than inherited.

**Ruled 2026-08-01: answer 1.** The power (b) appears to grant is not new. A peer holding `SUBSCRIBE` on a producer can already subscribe, receive every value, and forward it wherever it likes; (b) makes that path *efficient* and *survivable*, it does not extend the peer's reach. A distinct "wire-elsewhere" right would gate a capability the existing right already implies, and a gate that can be walked around is not a control. The asymmetry is therefore accepted deliberately, which is what §E existed to force.

### F. Errors

A `PATH` child that fails §B.3 answers `tr::path::invalid` (`0x0021`), the code RFC-0020 uses for an unroutable next-hop, carried in the ordinary `REPLY{kind=ERROR}`. It MUST NOT silently degrade to the arrival-session binding — a silent degradation is precisely the failure mode that made #491 look like it worked (the write answered `RESULT` while binding something else).

### G. Conformance vectors

1. `subscriber/target-mount-routed` — a `SUBSCRIBER{PATH …}` naming a path through a mount; the producer's subsequent write emits a `FWD{WRITE}` on the *mount* link with `dst` = the residual.
2. ~~`subscriber/target-local` — a `PATH` naming a local vertex; delivery is a local re-dispatch.~~ **Withdrawn by amendment 1 (2026-08-15)** with the §4.B.2 arm it tested; the non-mount `PATH` is covered by vector 4's arrival-session binding.
3. `subscriber/target-unroutable` — rejected with `0x0021`, and **no edge appended**.
4. `subscriber/no-target` — the absent-`PATH` case still binds to the arrival session (the regression guard for §D). **Banked** by the erratum of 2026-10-08 below.
5. An end-to-end vector for the departure property: after the writer's link is torn down, the producer still delivers to the target (the #491 recipe).

## 5. Compatibility

- **No new TLV, no new type code, no encoding change.** The `PATH` child already exists in the encoder and is pinned by the `tlv-types/subscriber-path` conformance vector — which is a **structural** vector ("structurally faithful", category `tlv-types`) and asserts nothing about the wire door's semantics, so it does not constrain this change.
- **It is a behaviour change** for any sender that sends a `PATH` today and relies on it being ignored. **Correction (#491, factual):** this RFC's claim that *"nothing in this tree relies on the old reading"* is wrong. The TypeScript client's `subscribe` sends `SUBSCRIBER{PATH <its own reply endpoint>}` on every subscription, and most of `cpp/core/tests/acl_test.cpp` spells the `PATH` the same way — the CONSUMER's frame, per reading (a). Under a full §B.3 those all answer `0x0021`. That is why the implementation binds outcome B.1 alone. **Settled by amendment 1 (2026-08-15):** the remaining arms are no longer available to a later ruling — B.2 is rejected and the non-mount `PATH` keeps the sender's-frame meaning those senders already rely on, so this correction stops being a caveat and becomes one of the ruling's three grounds.
- §D keeps every consumer-subscribes-for-itself flow byte-identical.

## 6. Alternatives considered

1. **Status quo, documented.** Say plainly that third-party origination is not supported, and correct CONTEXT.md and `reference/13` to match. Cheapest, and honest — but it deletes a capability the project's own model describes as central, and it leaves `subscribe_toward` as an in-process-only asymmetry.
2. **A new control verb** that exposes `subscribe_toward` over the wire. Strictly more surface (a new field or frame shape) for the same result the existing `PATH` child can express. Rejected on minimalism unless §3's fork is decided *against* (b), in which case this becomes the only route.
3. **Orchestrator proxies the deliveries.** Defeats the purpose — the orchestrator must be able to depart; this is the browser-relay the whole model exists to retire.

## 7. Open questions

1. ~~§3's fork: reading (a) or (b)?~~ **Ruled 2026-08-01: (b), the producer's frame.** The decisive argument is §3's own: a `FWD`'s `dst` is resolved from the receiver's root and a subscription's delivery *is* a write, so under (a) the `SUBSCRIBER` `PATH` would be the only address on the wire spelled in the *sender's* frame. An inconsistency that arbitrary is far likelier to be an accident of implementation than a design. §5's one real caveat — that (b) is a behaviour change for a sender relying on the field being ignored — is void while the wire is `DRAFT` and pinning is instructed.
2. ~~§E: is `SUBSCRIBE` sufficient authority?~~ **Ruled 2026-08-01: yes** — see §4.E.
3. **Reopened and reversed by Amendment 2 (2026-12-30).** ~~Should outcome B.2 (a local target through the wire door) be permitted at all, or is the wire door restricted to mount-routed targets?~~ **Ruled 2026-08-15: RESTRICT** — the wire door is mount-routed-only, §4.B.2 is rejected, and a `PATH` matching no mount keeps the arrival-session (sender's-frame) meaning permanently. See **amendment 1** in §4.B. Three grounds: (a) the wire door is peer-triggered, and B.2 would let a remote peer provoke edge allocations on **arbitrary local vertices** — the ADR-0079/ADR-0080-fenced class — whereas mount-routed-only bounds the reachable set to links the producer registered; (b) **no capability is lost**, because the in-process door still reaches purely-local vertices and only the *remote spelling* is excluded; (c) §5's compat claim was already recorded FALSE, so permitting would break **every** existing sender (the TS client, `cpp/core/tests/acl_test.cpp`), while RESTRICT is what the shipped implementation (#491) already does and costs no code. The senders are therefore **not** corrected: the sender's-frame `PATH` keeps a defined meaning.
4. Does the delivery-compaction opt-in (RFC-0004 §E.1) interact with a mount-routed target? The route handle is per `(link, route)`, and both are now the mount's — expected to work unchanged, but it wants a vector.

## Erratum (2026-10-08) — `target_path` is optional on the routed append ([#2016](https://github.com/avatarsd-llc/libtracer/issues/2016))

**What the text said.** [`reference/05`](../../reference/05-protocol-tlvs.md) §`0x04`, the
SUBSCRIBER payload layout: `PATH target_path ; required — where to dispatch matched writes`,
with no exception for any door.

**What the behaviour is.** §4.D: a `SUBSCRIBER` with no `PATH` child, written to
`:subscribers[]` by a routed append (an inbound `FWD{WRITE}`, RFC-0004 §D), binds to the arrival
session and delivers along the accumulated `src`. RFC-0004's summary says the same from the other
side: the consumer-stored target *is* the `src` route its subscribe accumulated. The reference
core has admitted that record since the routed subscribe shipped: `graph_t::subscribe_wire`
parses the record, binds the return route and the arrival link, and reads a `PATH` child only
when it routes through a mount (§4.B.1). The local field door (`:subscribers[]` and
`:subscribers[N]` written by a field write) is different: it delivers to a local target, so it
refuses a record that names none `tr::schema::type_mismatch` (#598).

**Which change made them diverge.** None. The "required" label came with the first reference
draft (`aa21a483`), before the routed subscribe existed, and was never revised when RFC-0004
§D (2026-06-28) and this RFC's §4.D made the return route the target on that door.

**The correction.** The reference/05 layout now labels `target_path` required by a local target
and optional on a routed append, and a paragraph under the layout states both doors: the field
write MUST refuse a record without a target, and the routed append MUST admit it and deliver
along the return route. Reference/05's note on the string form vs the PATH-TLV form stops
pointing at an open question for the routed door. The conformance vector `subscriber/no-target`,
which §G.4 proposed, is banked: the empty `SUBSCRIBER{}` (`04 40 00 00`), admitted on the
routed append and refused by the local field door, bound by
`cpp/core/tests/op_resolve_test.cpp` `test_routed_append_needs_no_target`.

**Instrument: erratum, not amendment** ([GOVERNANCE.md](../../../.github/GOVERNANCE.md)). **No
wire surface moves**: no codepoint, error code or frame shape changes, and a receiver that
implements §4.D already admits this record exactly as the corrected text says.

## Amendment 2 (2026-12-30, accepted) — one rule for every subscription write: the `PATH` is a place on the producer ([#3517](https://github.com/avatarsd-llc/libtracer/issues/3517))

**Status:** **accepted** by the maintainer on 2026-12-30. The comment window is waived by default
while the project is solo-maintained ([GOVERNANCE.md](../../../.github/GOVERNANCE.md)).
**Implemented** by [#3517](https://github.com/avatarsd-llc/libtracer/issues/3517) in the C++
reference implementation, together with Amendment 3, and the annex text changed with it.

**Instrument: amendment.** A conforming peer can observe every change here. No TLV, type code, op,
right or error code is added.

**What it replaces.** Amendment 1, in full, with §4.B outcome 2, §4.D and §7 question 3. §4.A,
§4.B.1, §4.C, §4.E and §4.F stand. It also amends the texts listed under "Text that changes".

### Why

Creating a subscription is an ordinary `WRITE` to `<vertex>:subscribers[]`
([RFC-0004](0004-remote-operation-addressing.md) §D). A write means the same thing whoever sends it.
This one does not:

| The record's `PATH` | A peer appends it (`[]`) | A peer replaces a slot with it (`[N]`) |
| --- | --- | --- |
| routes through a mount | delivers to that path | delivers to that path |
| names a vertex on the producer | ignored: delivers back to the writer, and answers `RESULT` | delivers to that vertex |
| names nothing on the producer | ignored: delivers back to the writer, and answers `RESULT` | admitted, and delivers nowhere until the vertex exists |

So one record has two meanings, and the `:subscribers[]` listing shows a path that is not where the
data goes. Every browser tab reads back as the same `client/sub1`. §4.F forbids that silence for a
mount; Amendment 1 kept it for every other path.

### The rule

**Normative.**

1. **One meaning.** The `PATH` of a `SUBSCRIBER` written to `:subscribers[]` or `:subscribers[N]` is
   the delivery target, resolved from the **producer's** root, whoever wrote the record: the
   consumer, the producer or a third party. A producer MUST NOT read it in the sender's frame.
2. **An omitted `PATH` means the writer.** When a routed `WRITE` carries a `SUBSCRIBER` with no
   `PATH`, the producer MUST take the target from the request's return address: its own name for the
   link the request arrived on (the mount run, and the peer segment on a peer-named link), followed
   by the request's `src` as it arrived. From there the write is the same write as one that spelled
   that path. A record with no `PATH` and no return address (an owner's write in process, or a routed
   write with an empty `src`) names no target and is refused `tr::schema::type_mismatch`.
3. **What the target resolves to decides the delivery, and nothing else does.**
   - **Through a mount:** §4.B.1, unchanged.
   - **A vertex on the producer:** the edge delivers into that vertex, as the in-process subscribe
     does.
   - **A mount it cannot deliver through:** `tr::path::invalid` (§4.F), unchanged.
   - **Nothing on the producer:** a peer's write MUST be refused `tr::path::not_found`, and no edge
     is appended or replaced. The owner MAY still name a vertex that does not exist yet, so firmware
     can wire its graph in any order.
4. **Rights decide who may write it, not identity.** The gate is
   [RFC-0036](0036-two-rights-fields-are-paths-under-their-vertex.md) §3.4: READ on the source, and
   WRITE on a local target or READ on the connection vertex of a remote one. It runs before the
   duplicate check and before rule 3's `tr::path::not_found` is answered to a caller without READ on
   the source. A target below a peer of a peer-named link is gated the same way for every writer; it
   is no longer the owner's alone.
5. **Identity is the target and the options, not the creator.** An append whose resolved target and
   `delivery_policy` equal a live entry's MUST answer that entry's identity and MUST NOT install a
   second edge, whoever wrote either one. The first admission's subject stays on the entry.
6. **The listing shows the target.** A `:subscribers[]` or `:subscribers[N]` read returns each
   entry's full target `PATH` in the producer's frame, a composed one included, and the option
   children its subscriber set. It carries no slot, generation or creator.

**A link whose peers have no names.** A flat listener's peers share one link name, so the path that
rule 2 composes does not tell them apart. Such an entry is bound to the arrival session's pair, as
today, and the pair is part of its identity under rule 5. Its listing shows the link's name followed
by the `src`. A path written explicitly through that listener does not name one peer, and stays
refused (§4.F).

### Example

Board A accepts a connection from board C1. A reaches C1's sensor at
`/net/ws-server/client1/1wire/sensor`, and C1 calls its link to A `/net/ws-client/client1`.

| Who subscribes the sensor to A's `/control/input` | `PATH` in the record | Return address on arrival at C1 | Target C1 stores |
| --- | --- | --- | --- |
| A itself | omitted | `/net/ws-client/client1/control/input` | `/net/ws-client/client1/control/input` |
| a third device | `/net/ws-client/client1/control/input` | the third device's | `/net/ws-client/client1/control/input` |

Both writes name one entry. A never computes its backward path: the hops spell it into `src`, as
they do for the reply to a `READ` or a `WRITE`.

A record in the writer's frame would need no omitted form, but the producer could reach a third
party's target only back through the third party. Every sample would cross that device, and the edge
would end when it left. That is the relay §6 alternative 3 rejects.

### Amendment 1's three grounds

1. **Blast radius.** Amendment 1 feared that a peer could provoke edges on arbitrary local vertices.
   RFC-0036 Amendment 1 came later: a peer now needs READ on the source and WRITE on the target. A
   peer with those rights can already install the same edge with a `[N]` replace. Rule 3 refuses a
   target that does not exist, rule 5 folds duplicates, and the edge still ends with the session that
   made it. With no resolver installed any peer may do it, as with every other gate of the open
   default.
2. **"No capability is lost."** One was: an orchestrator could not wire two vertices of one board by
   an append.
3. **Existing senders.** They do break. See Compatibility.

### Compatibility

**A breaking change before 1.0, with no compatibility arm.**

- A client that sends its own reply endpoint as the `PATH` (the TypeScript client does) is refused
  `tr::path::not_found`. It MUST omit the `PATH`. If that path happens to name a vertex on the
  producer, the edge binds there, subject to WRITE on it.
- A peer's `[N]` write with no `PATH` was refused `tr::schema::type_mismatch`. It now replaces the
  entry with one that delivers to the writer. The slot-clear sentinel is still the empty `STATUS`.
- A peer's `[N]` write naming a missing vertex was admitted. It is now refused.
- Two parties that append the same record now share one entry, so a clear by either removes it for
  both.

### What does not change

- **The lifetime of an edge** (§4.C, [RFC-0009](0009-vertex-removal-and-subscriber-eviction.md)
  §D.5). An edge a peer makes to a local target still ends with the session that made it, also when
  another party's append was answered with that entry.
  Amendment 3, below, changes that
  ([#3460](https://github.com/avatarsd-llc/libtracer/issues/3460)).
- **The delivery frame,** and the reverse chain of [RFC-0029](0029-one-path-primitive.md) §7.1. An
  entry that rule 2 composed stores the chain; an entry whose `PATH` was spelled starts without one
  (RFC-0029 §7.2).

### Text that changes with the implementation

- [reference/05](../../reference/05-protocol-tlvs.md), a normative annex: §`0x04` (where
  `target_path` is required, "Producer fan-out to remote subscribers", "Entry identity", Validation)
  and §`0x06` "Note on string form vs PATH-TLV form".
- [reference/13](../../reference/13-network-formation.md): §Departure and §Boundaries.
- [reference/18](../../reference/18-composition-over-the-network.md): "The wire subscribe door is
  mount-routed only".
- [RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.7 item 2, "the same party".
- [RFC-0036](0036-two-rights-fields-are-paths-under-their-vertex.md) §3.4: a peer's target that does
  not exist yet is refused, not admitted unjudged.
- [RFC-0004](0004-remote-operation-addressing.md) §D, the forward note to this RFC.

### Conformance vectors

| Vector | Change |
| --- | --- |
| `subscriber/target-local` | reinstated (§4.G.2): a peer's append naming a vertex on the producer delivers into it |
| `subscriber/target-unresolved` | new: a peer's append naming nothing is refused `tr::path::not_found`, and no entry is added |
| `subscriber/no-target` | its bytes stay; the listing now shows the composed `PATH` |
| `subscriber/no-target-refused` | its bytes stay; the refusal now covers only a write with no return address |
| `subscriber/duplicate-other-party` | new: the same record from two parties answers one identity |

## Amendment 3 (2026-12-30, accepted) — the record says how long it lives ([#3460](https://github.com/avatarsd-llc/libtracer/issues/3460))

**Status:** **accepted** by the maintainer on 2026-12-30. The comment window is waived by default
while the project is solo-maintained ([GOVERNANCE.md](../../../.github/GOVERNANCE.md)).
**Implemented** by [#3460](https://github.com/avatarsd-llc/libtracer/issues/3460) in the C++
reference implementation, together with Amendment 2
([#3517](https://github.com/avatarsd-llc/libtracer/issues/3517)), and the annex text changed with it.

**Instrument: amendment.** A conforming peer can observe every change here. It assigns one reserved
`delivery_policy` bit. No TLV, type code, op, right or error code is added.

**What it replaces.** §4.C, rule 5 of Amendment 2, and the lifetime bullet under Amendment 2's "What
does not change". It also amends the texts listed under "Text that changes".

### Why

Today every entry that stores a connection is deleted when that connection closes
([RFC-0009](0009-vertex-removal-and-subscriber-eviction.md) §D.5). Which connection it stores
depends on the target and on who wrote it:

| Target | Written by | Deleted when |
| --- | --- | --- |
| through a mount | anyone | the mount's connection closes |
| a vertex on the producer | a peer | the **writer's** connection closes |
| a vertex on the producer | the owner | never: it stands until cleared |

Two things are wrong with that. A link between two boards is lost at every dropped connection, and
someone must write it again. A link inside one board is lost when the browser that made it leaves,
though no data ever crossed that browser's connection. The record shows neither.

### The rule

**Normative.**

1. **The record says it.** `delivery_policy` bit 10 (`0x0400`) is `permanent`. `1` is a permanent
   entry and `0` a temporary one. A `:subscribers[]` or `:subscribers[N]` read shows the bit as
   written. A producer MUST NOT decide an entry's lifetime from anything outside the record and its
   target, such as who wrote it or which connection the write arrived on.
2. **A record that does not say is temporary.** An absent `delivery_policy` reads as all zero, as for
   every other bit.
3. **Temporary.** The producer MUST remove the entry when the connection its target routes through
   closes (RFC-0009 §D.5). This is today's behaviour for a target through a mount.
4. **Permanent.** The producer MUST keep the entry when that connection closes. While the connection
   is down the entry delivers nothing, and no delivery is queued for it. When the connection is up
   again, the next write is delivered. The entry keeps its slot, generation, target and options, and
   drops its reverse chain ([RFC-0029](0029-one-path-primitive.md) §7.2). Only a clear, a replace,
   its own `one_shot` delivery or the removal of the vertex it sits on ends it.
5. **A target on the producer has no connection in its path,** so no departure removes the entry,
   whatever its bit says and whoever wrote it. It stands until it is cleared or replaced, or its
   vertex is removed.
6. **A permanent entry needs a target that can come back.** A record with `permanent` = 1 whose target
   routes through a peer that has no name lasting beyond its connection MUST be refused
   `tr::path::invalid`, and no entry is added or replaced. That covers a peer of a flat listener, and
   a peer whose name the listener made up for one connection. Such a target takes a temporary entry.

   > **Forward note.** [RFC-0031](0031-bus-session-anchors-are-children-of-their-door.md)
   > Amendment 1 (accepted 2026-12-30) defines which peer names last beyond a connection.
7. **One entry per target; the last write wins.** This replaces rule 5 of Amendment 2. An append whose
   resolved target equals a live entry's MUST NOT install a second entry:
   - **The same `delivery_policy`,** compared without bit 9 (`suspended`,
     [RFC-0035](0035-subscribers-slot-surface-suspend-and-manage.md) §6.2): nothing changes, and the
     append answers the live entry's identity. A retry after a lost reply is therefore safe.
   - **A different one:** the append replaces the live entry in its slot, exactly as a `SUBSCRIBER`
     written to `:subscribers[N]` does. It passes the same gate, takes the new writer's subject, and
     answers the slot with a new generation. A refused replace leaves the live entry as it was.

   The creator is not part of the identity. On a listener whose peers have no names, the arrival
   session's pair still is (Amendment 2, "A link whose peers have no names").

**The connection in the path** is the producer's own link: the first hop of the target. The producer
does not see a connection beyond it close. A link that never reports a departure (UDP, CAN) never
removes an entry, as today.

**Permanent is not persistent.** An entry is state in memory. It does not survive a restart of the
producer, which writes its links again from firmware or stored configuration, as today.

### Example

| Link | Record | When the connection closes |
| --- | --- | --- |
| board to board: `/net/ws-client/b/control/input` | `permanent` = 1 | stays, pauses, and continues when `b` is back |
| a browser's live view: no `PATH` | bit absent | removed |
| inside one board: `/control/input`, written by a browser | either | the browser leaving changes nothing |

### Why temporary is the default

- It is what the bit's zero already means: a sender that predates the bit keeps today's lifetime for
  every target that has a connection in its path.
- The two mistakes cost differently. A link that was meant to be permanent is missed at the first
  reconnect, and writing it again with the bit fixes it. An entry left behind by every browser tab is
  noticed only when the producer's memory runs out.

### What bounds the entries that stay

Amendment 2 answered the blast-radius concern partly with "the edge still ends with the session that
made it". For a target on the producer that is no longer true, and a permanent entry through a mount
stays too. What bounds them now:

- the gate: READ on the source, and WRITE on a local target or READ on the connection vertex of a
  remote one ([RFC-0036](0036-two-rights-fields-are-paths-under-their-vertex.md) §3.4);
- one entry per target (rule 7), where before each different policy word added one;
- a local target must exist (Amendment 2, rule 3);
- the producer's own store and its admission seam, which refuse an entry they have no room for.

Paths through a mount are the writer's to choose, so a peer with those rights can add many permanent
entries, and they no longer go with a connection. With no resolver installed any peer has the rights.
A node that untrusted peers can reach installs one.

### Compatibility

- A sender that does not set the bit sees one change in lifetime: an entry it makes to a target on
  the producer stays after it leaves. It clears the entry when it is done.
- Two appends that name one target with different policies used to make two entries. Now the second
  replaces the first, also when another party wrote the first. The first writer's guarded clear then
  answers `tr::path::not_found`, because the generation changed.
- A producer that predates the bit ignores it, as it must ignore every reserved bit, and treats the
  entry as temporary. A writer sees the bit in the read-back either way, so the read-back does not
  prove that the producer honours it.

### Text that changes with the implementation

- [reference/05](../../reference/05-protocol-tlvs.md), a normative annex: §`0x04`, the
  `delivery_policy` table and "Entry identity".
- [reference/13](../../reference/13-network-formation.md): §Departure and the self-healing list.
- [reference/18](../../reference/18-composition-over-the-network.md): "Eviction is not parking".
- [CONTEXT.md](../../../CONTEXT.md): "Session".
- RFC-0009 §D.5: "every subscriber edge that named that link".
- [RFC-0022](0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.A and RFC-0035 §3:
  the reserved bits become 11–15.
- [RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.7 item 2: what makes an
  append a duplicate.
- RFC-0035 §6.2 and §9: a different policy word replaces, and a departure no longer ends every
  suspension.

### Conformance vectors

| Vector | Change |
| --- | --- |
| `subscriber/policy-permanent` | new: `delivery_policy` = `0x0400` |
| `subscriber/policy-reserved-bits` | same bytes; the reserved bits narrow to 11–15 |
| `subscriber/permanent-unnamed-peer` | new: rule 6's refusal, and no entry is added |
| `subscriber/same-target-replaces` | new: the same target with another policy answers the same slot and a new generation |
| `subscriber/duplicate-other-party` | unchanged from Amendment 2: the same record from two parties answers one identity |

## Amendment 4 (2027-01-01, accepted) — an omitted target drops the reply token ([#1946](https://github.com/avatarsd-llc/libtracer/issues/1946))

**Status:** **accepted** by the maintainer on 2027-01-01. The comment window is waived by default
while the project is solo-maintained ([GOVERNANCE.md](../../../.github/GOVERNANCE.md)), and it is
not invoked. **Implemented** by [#1946](https://github.com/avatarsd-llc/libtracer/issues/1946) in
the C++ reference implementation, and the annex text changed with it.

**Instrument: amendment.** A conforming peer can observe the change: it moves the target a
producer composes for one record shape. No TLV, type code, op, right or error code is added.

**What it refines.** Rule 2 of Amendment 2, "an omitted `PATH` means the writer". It is a design
refinement that follows from [RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§8–§9: a request that wants a reply ends its `src` in a reply token, a segment beginning `~o` that
[reference/03](../../reference/03-addressing.md) §Reserved segment prefix reserves, and a subscribe
request wants its acknowledgement.

### Why

Rule 2 composes the target from the return address, and the return address of a subscribe request
that asks for its acknowledgement ends in the token of that request. A target that kept the token
would send every delivery as a reply write to a request that has already ended: the requester
would drop each one as unmatched (RFC-0030 §9.3), and the subscription would deliver nothing.

### The rule

**Normative.**

1. When a producer composes a `SUBSCRIBER`'s omitted target from the request's return address
   (Amendment 2, rule 2), and the last segment of that return address matches the reserved
   reply-endpoint grammar (a NAME segment beginning with the two bytes `~o`), the producer MUST
   strip **exactly that one segment**. It MUST NOT strip any other segment, and it MUST NOT strip
   anything from a target that the record spelled.
2. The append's acknowledgement is a reply write to the **full** `src`, token included (RFC-0030
   §8.3), and the requester matches it by that token (RFC-0030 §9.2).
3. Every delivery goes to the **stripped** target. The entry's listing (Amendment 2, rule 6) and
   its identity (Amendment 3, rule 7) are those of the stripped target.
4. A requester that omits the target and asks for the acknowledgement seeds the append's `src` as
   the local path its deliveries go to, followed by the token.

### Example

A subscribes its `/display/temp` to `/sensor/temp` on B, through B's door on A. A seeds the append's
`src` as `/display/temp/~o<token>`, and B composes the target from the return address:

| | Path on B |
| --- | --- |
| return address | `net/ws-server/a/display/temp/~o<token>` |
| the acknowledgement's `dst` | `net/ws-server/a/display/temp/~o<token>` |
| the composed target, every delivery's `dst` | `net/ws-server/a/display/temp` |

The acknowledgement reaches A's reply endpoint and ends A's pending request. Each delivery is an
ordinary write to A's `/display/temp`.

### Compatibility

A writer that does not end its `src` in a reply token sees no change. A writer that does and that
omits the target now has its deliveries at the path before the token.

### Text that changes with the implementation

- [reference/05](../../reference/05-protocol-tlvs.md), a normative annex: §`0x04` "An omitted
  `target_path` means the writer" and §`0x15`'s created seed.
- [docs/spec/v1.md](../v1.md) §3 and its changelog.

### Conformance vectors

| Vector | Change |
| --- | --- |
| `subscriber/append-composed-target-drops-token` | new: an append with no `PATH` and `src` `display/temp/~o<token>` acknowledges to the full `src` and delivers to the target without the token |

## Amendment 5 (2027-01-01, accepted) — a duplicate append refreshes its way back ([#1946](https://github.com/avatarsd-llc/libtracer/issues/1946))

**Status:** **accepted** by the maintainer on 2027-01-01. The comment window is waived by default
while the project is solo-maintained ([GOVERNANCE.md](../../../.github/GOVERNANCE.md)), and it is
not invoked. **Implemented** by [#1946](https://github.com/avatarsd-llc/libtracer/issues/1946) in
the C++ reference implementation, and the annex text changed with it.

**Instrument: amendment.** A conforming peer can observe the change: a duplicate append that used to
leave the entry as it was now updates how the entry's deliveries come back, or is refused. No TLV,
type code, op, right or error code is added.

**What it refines.** Rule 7 of Amendment 3, "one entry per target; the last write wins", in its
first case, the same `delivery_policy`. It is a design refinement that follows from
[RFC-0030](0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8: every request that wants
its acknowledgement carries a `0x15` chain, so a subscribe relayed by a hop always carries the
hop's element for the session it came from.

### Why

An entry stores the way its deliveries go back: the return route, the link it arrived on and, when
the subscribe was relayed, the `0x15` reverse chain. When a relayed writer's session ends and a new
one comes back under the same name, the hop's element for it moves to a new generation. The
writer's new subscribe names the same target with the same options, so rule 7 answers the live
entry and keeps its old chain. The hop refuses that chain's first element (RFC-0029 §5.1), and the
writer's deliveries stop, although its subscribe was answered.

### The rule

**Normative.**

1. **The way back.** An entry's way back is its return route, the link pair it delivers over and its
   reverse chain.
2. **A duplicate that moved refreshes.** When an append matches a live entry under rule 7 with the
   same `delivery_policy`, and its way back differs from the entry's, the producer MUST replace the
   entry's way back with the append's **in place**, if and only if both hold:
   1. the append passes the full gate a new entry would: `READ` on the producer vertex, and the
      target-side right of [RFC-0036](0036-two-rights-fields-are-paths-under-their-vertex.md)
      Amendment 1 and [RFC-0014](0014-creator-endpoint-connection-lifecycle-and-link-liveness.md) Amendment 6;
   2. the append's subject equals the subject the entry was admitted under.
3. **What a refresh keeps.** The entry keeps its slot, its generation, its subject, its target and
   its options. The append answers the entry's identity, as any duplicate does. The producer counts
   each refresh; the reference core's counter is `graph_t::subscription_refreshes()`.
4. **Otherwise refused.** An append that fails either condition of rule 2 MUST be refused: failing
   the gate answers what the gate answers, and another subject answers `tr::access::denied`. The
   entry is unchanged.
5. **A node with no subjects.** On a node that judges no subject (no subject resolver), condition
   2.2 holds for every append. Such a node is open access: any writer could create the entry anew,
   so a refresh grants nothing a new entry would not.
6. **The same way back** is still the plain duplicate of rule 7: nothing changes, and the append
   answers the entry's identity whoever wrote it. A target that the record spells carries no reverse
   chain, so two parties that spell the same target still share one entry unchanged.

### Example

Writer W subscribes through hop A to `/sensor/temp` on B. A's session to W is `p0`, whose element on
A is `<pair 4:1>`; B stores the entry with the chain `<pair 7:1>, <pair 4:1>, ...`. W's connection
drops and comes back as `p0` again, now `<pair 4:2>` on A. W subscribes again:

| | Before this amendment | With it |
| --- | --- | --- |
| B's answer | the entry's identity | the entry's identity |
| the entry's chain | `<pair 7:1>, <pair 4:1>, ...` (A refuses it) | `<pair 7:1>, <pair 4:2>, ...` |
| the next write to `/sensor/temp` | reaches no one | reaches W |

### Compatibility

A writer whose way back did not move sees no change. A writer that subscribes again after a
reconnect receives its deliveries again. A writer under another subject that appended a live entry
whose way back differs used to be answered the identity; it is now refused.

### Text that changes with the implementation

- [reference/05](../../reference/05-protocol-tlvs.md), a normative annex: §`0x04`, the bullet after
  "One entry per target; the last write wins".
- [docs/spec/v1.md](../v1.md) §3 and its changelog.

### Conformance vectors

| Vector | Change |
| --- | --- |
| `subscriber/duplicate-refreshes-way-back` | new: a duplicate append carrying a new `0x15` chain answers the live entry's identity; the subject is not on the wire, so the refresh and the refusal are bound by the C++ suite |
