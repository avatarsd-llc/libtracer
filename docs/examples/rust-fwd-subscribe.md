# Subscribing is a write (Rust)

A consumer subscribes by writing a `SUBSCRIBER` into the producer's `:subscribers[]` field. A
record that names no target means its writer, so every later delivery is an ordinary `FWD{WRITE}`
addressed to the request's `src` less its reply token (RFC-0004 §C/§D, RFC-0021 Amendment 4).

## What to notice

- **One operation, two uses.** The subscribe and the delivery are both `op=WRITE`. The first
  carries the `:subscribers[]` field selector; the second is addressed to the consumer.
- **The return route is the target, less the token.** The request's `src` is `/client/~o…`:
  the consumer's reply endpoint, then the token it minted so it can match the ack. The producer
  stores `/client` as the target, dropping only that last `~o` segment, and sends the ack to the
  full `src`. A `PATH` in the `SUBSCRIBER` would name a place on the producer instead.
- **A delivery is pushed and not acknowledged.** The producer sends it when it is written, with
  an empty `src`, and the consumer handles it like any other inbound write.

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
