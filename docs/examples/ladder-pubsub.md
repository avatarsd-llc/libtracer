# Step 1: in-process publish and subscribe

**What you'll build:** a node where a write to `/sensor/temp` runs your callback and is also
delivered to a second vertex, `/display/temp`. Then you remove the callback and see that the
vertex-to-vertex subscription keeps working.

**Time:** 10 minutes. **You need:** [the first program](first.md).

CI builds and runs this program as `example_ladder_pubsub`.

## The code

```{literalinclude} /cpp/core/examples/ladder_pubsub.cpp
:language: cpp
:linenos:
```

The entry is `example_main()`, as in the first program; on Linux the
[same `main`](first.md#the-code) calls it.

## The code, step by step

**The graph.** `graph_t g;` with no argument draws from the build's default memory: the host
heap's slab pool on Linux, the static arena on a microcontroller. The first program passed a
buffer instead; [step 3](ladder-memory.md) returns to that.

**1. A callback.** `subscribe(path, callback)` runs the callback inside every `write` of the
vertex, on the thread that wrote, before `write` returns. The callback receives the published
value by reference, the same block the vertex holds, so nothing is copied. The callback is
bound by address: it must stay alive until it is unsubscribed.

```{literalinclude} /cpp/core/examples/ladder_pubsub.cpp
:language: cpp
:start-at: "// 1. A callback."
:end-before: "// 2. A vertex as the target."
```

**2. A vertex as the target.** `subscribe(src, target)` makes every write of `/sensor/temp` a
write of `/display/temp`. Delivery is a write, so the target could be a handler vertex
([step 2](ladder-handler.md)) or, as in the first program, a vertex on another node. This is
the same subscription the first program bound with `graph_t::subscribe`, with a local target.

**3. Unsubscribe.** `unsubscribe(sub)` removes the callback. The handle comes from the
callback form only; the vertex-to-vertex subscription is removed by clearing the producer's
`:subscribers` entry, which this step does not need.

```{literalinclude} /cpp/core/examples/ladder_pubsub.cpp
:language: cpp
:start-at: "// 3. Unsubscribe"
:end-before: "return deliveries"
```

## Expected output

```text
callback: /sensor/temp = 20
callback: /sensor/temp = 21
/display/temp = 21
after unsubscribe: 2 callbacks, /display/temp = 22
```

## What this step leaves out

Waiting for a value from another thread (`await`) needs the application's clock for its
deadline and has its own page, [`await`](graph-await.md). Subscribing to a whole subtree is
[one edge, a whole subtree](sub-subtree.md).

## Next

[Step 2: a handler vertex](ladder-handler.md) runs your code on a write instead of storing it.
