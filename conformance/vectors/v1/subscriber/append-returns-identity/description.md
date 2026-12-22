# subscriber/append-returns-identity

FWD{ op=REPLY, dst=/x, src=<pair 2:0>, kind=RESULT, payload=VALUE{ u32 slot=0, u32 generation=1 } }:
the reply a terminus sends to the append in `subscriber/append-idempotent`.

**Behavioural expectation** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§9.7 item 1): a `WRITE` to `:subscribers[]` that installs an edge answers a `RESULT` whose payload
is **one 8-byte `VALUE`**: the entry's `u32` slot index, then its `u32` generation, little-endian
(the same shape as a PAIR). Here that is slot `0`, generation `1`, the first entry minted on the
node. A duplicate append answers these same bytes. A replace that installs an edge answers the same
shape: the slot it named and the new generation.

The reply's `dst` is the request's `src` (`/x`), and its `src` is seeded with the PAIR of the vertex
that served it (RFC-0029 §6.2), here `/sensor/temp` at slot 2, generation 0.

The C++ suite `cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`) compares these
bytes with the reply its terminus sends. The Rust and TypeScript bindings decode the payload into
the entry identity (`subscriber_entry` / `decodeSubscriberEntry`).

```
0f402b00010001000306000200017806000b0000160802000000000000000100010000010008000000000001000000
```
