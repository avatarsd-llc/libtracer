# In-process pub/sub (L4 graph)

The smallest complete libtracer node: a single-process [graph](../modules/graph.md) with
no transport and no wire bytes. A publisher writes `/sensor/temp`; three subscribers each
receive the value a different way:

1. a **direct in-process callback** — the `subscribe(src, callback)` sugar;
2. a **spec-faithful target vertex** — `subscribe(src, target)` re-dispatches to a
   handler-backed sink vertex;
3. a **thread blocking in `await()`** — the single-shot readiness primitive.

Delivery to (1) and (2) is a refcount-bump clone of the *same* [rope](../modules/views.md)
value — no byte copy. The example finishes by reading the last-known-value back and
declaring the STREAM ring depth owner-side (`vertex_policy_t::retention`, which has no wire
surface), then discovering the vertex shape via the `:schema` control read.

## What to notice

- **Handles, not strings, on the hot path** — the path is encoded once via the parse-once
  `path_t("…")` constructor; `register_vertex` returns a `vertex_handle_t` reused for every op.
- **The write waits for the `await`, not for a clock** — an `await` answers only a change that
  lands after it began, so the publisher writes once `expire_awaits(0)` reports the deadline of
  a pending `await`. A `now` of 0 is past no deadline, so the call only asks.
- **`await` is join-safe** — the publisher `join()`s the waiter *after* the write, so every
  delivery is complete and visible when the checks run.
- **It self-checks** — each delivery path is asserted, so the ctest smoke test guards
  *behavior*, not just a clean exit.

## Source

```{literalinclude} /cpp/core/examples/in_process_pubsub.cpp
:language: cpp
:linenos:
```

See also: [graph module](../modules/graph.md) · [views](../modules/views.md) ·
[path](../modules/path.md).
