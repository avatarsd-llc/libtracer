# Subscribing is a write (Rust)

A consumer subscribes by writing a `SUBSCRIBER` into the producer's `:subscribers[]` field. A
record that names no target means its writer, so every later delivery is an ordinary `FWD{WRITE}`
addressed to the endpoint in the request's `src` (RFC-0004 §C/§D).

## What to notice

- **One operation, two uses.** The subscribe and the delivery are both `op=WRITE`. The first
  carries the `:subscribers[]` field selector; the second is addressed to the consumer.
- **The return route is the target.** The request's `src` is `/client`, and the producer delivers
  there. A `PATH` in the `SUBSCRIBER` would name a place on the producer, not on the consumer.
- **A delivery is pushed.** The producer sends it when it is written, and the consumer handles
  it like any other inbound write.

## Source

```{literalinclude} /rust/examples/fwd_subscribe.rs
:language: rust
:linenos:
```

Run it from `rust/`:

```console
$ cargo run --example fwd_subscribe
```

See also: [subscribe to one vertex (C++)](sub-callback.md) · [graph model reference](../reference/02-graph-model.md).
