# Retirement — leaving the graph empties a vertex, it does not erase it (L4 graph)

`retire` marks a vertex and its whole subtree **logically absent**
([RFC-0009](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0009-vertex-removal-and-subscriber-eviction.md)
§A.1 / §B): the path then reads `NOT_FOUND`, identical to never-existed. There is **no
distinct `retired` status** — no such code is allocated, and the collapse is an accepted cost
rather than an oversight ([reference 02](../reference/02-graph-model.md) §Retirement
notification).

## What to notice

- **The object is not freed, and the old handle acts on nothing.** The vertex map is pinned and
  insert-only
  ([ADR-0057](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0057-graph-composite-vertex-tree.md)),
  so a later registration at the path reuses the vertex. A `vertex_handle_t` carries the
  registration it was minted for, so after the retirement a read or write through it answers
  `NOT_FOUND` and never reaches the new owner
  ([ADR-0056 amendment](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0056-vertex-handle-infallible-register.md),
  #3428). The example writes through the old handle after the revive to show it.
- **Retirement takes the subtree.** `/zone/air/humidity` goes with `/zone/air`.
- **It is idempotent and silent.** Retiring an already-retired vertex succeeds and does
  nothing; the retirement delivers along no edge and wakes no `await` (§B.5), which is why
  disappearance is observable only by polling.
- **Revival inherits nothing.** A write does not revive the address (a miss creates nothing);
  a later registration does, and the
  revived vertex takes its *live ancestor's* ACL policy, never the retired owner's (§B.6) — a
  stale grant cannot outlive the retirement.
- **`collect()` is the embedder's, and is not needed here.** A retired vertex parks its
  detached value seam iff a handler was installed at registration; these vertices carry none,
  so nothing is parked. A bus node with peer churn must call `graph_t::collect()`, so must a
  node whose transport connections are removed (each removal parks its link), and
  `graph_t::parked_seam_count()` makes an uncollected park observable
  ([reference 02](../reference/02-graph-model.md) §Vertex lifecycle).

## Source

```{literalinclude} /cpp/core/examples/graph_retire.cpp
:language: cpp
:linenos:
```

See also: [graph module](../modules/graph.md) ·
[creation](graph-creation-hook.md) (the other half of the lifecycle) ·
[graph model reference](../reference/02-graph-model.md).
