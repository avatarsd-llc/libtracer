# `await` — a one-shot subscription (L4 graph)

`await` arms a record and returns at once. It is a subscription whose first delivery ends it
([RFC-0030](../spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§10.4): the `:subscribers[]` entry carries `delivery_policy` bit 8 (`one_shot`), and the
producer removes it in the step that delivers the first write. The same call works on a local
vertex and on one below a connection vertex, where the entry is installed on the remote device.

## What to notice

- **One delivery, then nothing.** The example writes twice; the sink runs once, with the
  first value, and the second write finds no edge.
- **libtracer never waits.** A synchronous await is the application waiting on the record with
  a deadline it measures on its own clock. `tr::platform::await_sync` (the std block's
  `posix_waiter_t`) does that with a condition variable; a deadline that passes first cancels
  the record and answers `TIMEOUT`, which is how a consumer tells a quiet vertex from a
  delivered value.
- **It is a subscription.** It observes what a subscription on the vertex observes, writes to
  descendants included (vertical bubbling,
  [RFC-0005](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0005-subtree-subscriptions.md)),
  and it is gated for `READ` as any subscribe is.

## Source

```{literalinclude} /cpp/core/examples/graph_await.cpp
:language: cpp
:linenos:
```

See also: [graph module](../modules/graph.md) ·
[in-process pub/sub](in-process-pubsub.md) (subscriptions that stay) ·
[concurrency and scaling](../reference/15-concurrency-and-scaling.md).
