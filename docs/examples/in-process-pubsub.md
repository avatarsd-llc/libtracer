# In-process pub/sub (L4 graph)

The smallest complete libtracer node: a single-process [graph](../modules/graph.md) with
no transport and no wire bytes. A publisher writes `/sensor/temp`; three subscribers each
receive the value a different way:

1. a **direct in-process callback** — the `subscribe(src, callback)` sugar;
2. a **spec-faithful target vertex** — `subscribe(src, target)` re-dispatches to a
   handler-backed sink vertex;
3. an **`await()`** — a one-shot subscription that the next write ends, once.

Delivery to (1) and (2) is a refcount-bump clone of the *same* [rope](../modules/views.md)
value — no byte copy. The example finishes by reading the last-known-value back and
declaring the STREAM ring depth owner-side (`vertex_policy_t::retention`, which has no wire
surface), then discovering the vertex shape via the `:schema` control read.

## What to notice

- **Handles, not strings, on the hot path** — the path is encoded once via the parse-once
  `path_t("…")` constructor; `register_vertex` returns a `vertex_handle_t` reused for every op.
- **`await` is armed before the write, and returns at once** — it answers only a write that
  lands after it, and it delivers on the writer's thread, so every delivery is complete and
  visible when the write returns and the checks run. No thread and no clock are involved.
- **It self-checks** — each delivery path is asserted, so the ctest smoke test guards
  *behavior*, not just a clean exit.

## Source

```{literalinclude} /cpp/core/examples/in_process_pubsub.cpp
:language: cpp
:linenos:
```

See also: [graph module](../modules/graph.md) · [views](../modules/views.md) ·
[path](../modules/path.md).
