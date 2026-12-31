# Retire drops a producer's subscriptions (L4 graph)

`retire(vh)` marks a vertex and its whole subtree **logically absent** and re-virginizes
each one: the previous owner's `:acl`, value seam, stored value, history, app-field table,
`:subscribers[]`, owner-side storage declarations and delivery mode are all cleared, so a
later revive of the same address inherits nothing of the retired owner
([RFC-0009 §B](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0009-vertex-removal-and-subscriber-eviction.md)).
This example subscribes both *on* a leaf and on its parent, retires the leaf, revives it,
and shows which edge survived.

## What to notice

- **Retirement delivers nothing and wakes no `await` (§B.5).** A subscriber learns a
  producer went away from the absence of writes, not from a retirement event — the example
  keeps an ancestor subscriber in place specifically to catch a spurious delivery.
- **Edges on an ancestor are untouched.** They belong to a vertex that was not retired, so
  the parent's subscription still observes the revived leaf's writes. The leaf's own edge
  does not come back.
- **The allocation is not freed.** A `vertex_handle_t` never dangles — the vertex map is
  pinned and insert-only
  ([ADR-0057](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0057-graph-composite-vertex-tree.md))
  — so the vertex is *emptied*, not erased, and a later registration reuses it. The retired
  owner's `vertex_handle_t` names the registration it was minted for, so a write through it
  after the revive answers `NOT_FOUND` and never reaches the new owner (#3428).
- **There is no wire operation that reaches here.** Retirement is owner-side; a peer goes
  through the device's own logic, which is what calls it. It is idempotent, and the root
  cannot be retired.
- **This is the only owner-side eviction that exists today.** There is no per-subscriber
  heartbeat and no `:liveness.*` field. The transport-level counterpart
  ([04 §Link departure evicts edges](../reference/04-communication-flows.md)), evicting every
  temporary edge that delivers over a departed link in one sweep without retiring the target
  vertices (RFC-0009 §D), is
  `graph_t::evict_link_edges`, which needs a live link and so is not shown here.

## Source

```{literalinclude} /cpp/core/examples/sub_retire.cpp
:language: cpp
:linenos:
```

See also: [graph model](../reference/02-graph-model.md) ·
[communication flows](../reference/04-communication-flows.md) ·
[graph module](../modules/graph.md).
