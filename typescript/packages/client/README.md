# @avatarsd-llc/libtracer-client (EXPERIMENTAL)

The libtracer **client SDK** that the web-UI of the originating production
firmware (an ESP32-C6 smart-agriculture node) builds against
([#56](https://github.com/avatarsd-llc/libtracer/issues/56),
[ADR-0034](../../../docs/adr/0034-typescript-client-sdk.md) /
[ADR-0035](../../../docs/adr/0035-implementing-rfc-0004-remote-operation-addressing.md)).
It composes the cross-validated wire codec (`@avatarsd-llc/libtracer`) over an
**injected** transport seam (`@avatarsd-llc/libtracer-ws`'s `TransportWs` satisfies
it structurally), so it runs in the browser or Node and is testable against an
in-memory fake with no socket.

> **Experimental — `0.1.0`, pre-1.0.** The client speaks the
> [RFC-0004](../../../docs/spec/rfcs/0004-remote-operation-addressing.md)
> remote-operation envelope (`FWD` / `FIELD`) the v1 spec §3 fast-tracks: a
> path-addressed `read` / `write` / `readField` / `writeField` / `subscribe`, each a
> `FWD` request answered by a reply write to its own reply path
> ([RFC-0030](../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
> §8). Error-reply codes
> are **provisional** until the ERROR registry
> ([#8](https://github.com/avatarsd-llc/libtracer/issues/8)) pins them.

## What it does

```ts
import { LibtracerClient, encodeValue } from '@avatarsd-llc/libtracer-client';
import { TransportWs } from '@avatarsd-llc/libtracer-ws';

const transport = new TransportWs('ws://robot.local:9000');
await transport.connect();
const client = new LibtracerClient(transport);

// Path-addressed remote operations over RFC-0004 FWD — each resolves the reply write it is answered by:
const temp = await client.read('/sensor/temp');                  // -> VALUE TLV
await client.write('/sensor/temp', encodeValue(new Uint8Array([0x01])));
const subs = await client.readField('/sensor/temp', ':subscribers[]'); // -> POINT of SUBSCRIBER slots
// The client has no deadline of its own; the caller's signal is its clock.
const soon = await client.read('/sensor/temp', { signal: AbortSignal.timeout(2000) });

// subscribe = a field-write of a SUBSCRIBER into :subscribers[]; deliveries fire the handler.
// The record names no target, which means "the writer": the producer delivers back to this client.
// It resolves with the producer's entry for it: { slot, generation } (RFC-0030 §9.7).
const { entry, unsubscribe } = await client.subscribe('/sensor/temp', (value) => render(value));
// unsubscribe() clears the producer's entry: the empty STATUS to :subscribers[N] carrying its
// generation. It detaches the handler once the producer replies; once the entry is gone or its
// slot holds another, the same clear answers NOT_FOUND and clears nothing.
await unsubscribe();

// A reply whose outcome is a top-level ERROR rejects with a typed FwdError (.code / .codeName, e.g. "NOT_FOUND").
client.onError((err) => console.error('inbound decode error', err));
```

**A reply finds its request by token.** Each request seeds its `src` with the reply endpoint and
a reply token of its own, `~o` followed by 20 hex digits: a per-client epoch and a count that
never repeats. The node answers with a write to that `src`. The client accepts it only when the
token names a request still pending, the write came on this client's transport, its outcome has
the request's shape (a value for a read, the empty `STATUS` for a write, an entry identity for a
`:subscribers` write, or a top-level `ERROR` for any), and it asks for no reply itself. Anything
else is dropped and counted in `client.replyUnmatched`. Any number of requests may be
outstanding, in any order, to any mix of vertices (RFC-0030 §9).

**The client holds no timer.** A request ends when its reply arrives, when the transport closes
(a `FwdError` whose `codeName` is `"TRANSPORT_DOWN"`), or when the caller's `AbortSignal` aborts; every operation takes `{ signal }`. For a deadline pass
`AbortSignal.timeout(ms)`. A request without one waits for its reply or for the transport to close.

**There is no remote await.** RFC-0030 §10 retired the `AWAIT` and `REPLY` opcodes; an await
comes back as a one-shot subscription
([#3713](https://github.com/avatarsd-llc/libtracer/issues/3713)). Until then, `subscribe` and
unsubscribe after the first delivery.

**A `SUBSCRIBER`'s target is a place on the producer.** `encodeSubscriber(target)` names a vertex
of the producer or a path through one of its links, so `writeField(producer, ':subscribers[]',
encodeSubscriber(target))` wires two places together without this client in between.
`encodeSubscriber(null)` names no target, which means the writer; that is what `subscribe` sends,
each time from a return path of its own, `<reply-ep>/sub<n>/~o<token>`. The producer drops the
token and delivers to `<reply-ep>/sub<n>` (RFC-0021 Amendment 4), so two subscriptions to one
producer stay two entries.

**`DELIVERY_PERMANENT` is for links between devices.** The bit asks the producer to keep the entry
when the connection closes. A client that dialled a listener, as a browser does, has no name that
outlasts its connection, so the producer refuses the bit and `subscribe` rejects with a `FwdError`
whose `codeName` is `"INVALID_PATH"`. Subscribe again after a reconnect instead.

The pure builders (the exact bytes, transport-free) are also exported — the FWD /
FIELD envelope builders and the payload builders, each pinned to a conformance
vector:

```ts
import { encodeFwd, encodeField, encodeReplyWrite, FWD_OP, encodeSubscriber } from '@avatarsd-llc/libtracer-client';

encodeSubscriber(['sensor', 'temp']);                          // === subscriber-path vector
encodeSubscriber(null);                                        // === subscriber/no-target vector
encodeFwd({ op: FWD_OP.READ, dst: ['sensor', 'temp'], src: ['reply-ep', '~o00000001000000000001'] }); // === fwd-read vector
encodeField(':subscribers[]');                                 // === field-append vector
encodeReplyWrite(['~o00000001000000000001'], identity, pairBody); // a responder's answer: === subscriber/append-returns-identity
```

## Surfaces

| Surface | Status | Pinned by |
| --- | --- | --- |
| `read` / `write` / `readField` / `writeField` / `subscribe` over `FWD` | **implemented** (RFC-0004) | `fwd-read`, `fwd-write-value`, `fwd-write-subscriber-field`, `subscriber/append-idempotent`, `subscriber/append-composed-target-drops-token` |
| reply writes matched by token (RFC-0030 §8–§9) | **implemented** | `fwd-reply-result`, `fwd-reply-error`, `reply-0x15-forward-chain*`, `test/reply-correlation.test.mjs` |
| `encodeFwd` / `encodeReplyWrite` / `encodeField` builders + `decodeFwd` | **implemented** | `fwd-*`, `field-*`, `subscriber/append-returns-identity` |
| `encodeValue` / `encodeSubscriber` / `encodePath` payload builders | **implemented** | `value-bool-true`, `value-ll-u32`, `value-ts-abs`, `subscriber-path`, `subscriber/*`, `path-sensor-temp` |
| inbound VALUE delivery, a `FWD{WRITE}` routed to its subscription by `dst` | **implemented** | `test/roundtrip.test.mjs` |
| typed `FwdError` on a reply's top-level `ERROR` | **implemented** (codes provisional) | `fwd-reply-error`, `fwd-reply-error-with-description`; an `ERROR` inside a `STATUS` is no error (`reply-error-wrapped-not-an-error`). ERROR registry (#8) pins the code set |

## Dependencies

`@avatarsd-llc/libtracer` is a required `peerDependency` (the cross-validated
codec — [ADR-0033](../../../docs/adr/0033-npm-subpackage-monorepo.md)).
`@avatarsd-llc/libtracer-ws` is an **optional** peer (the seam is structural; the
client never imports it — inject any `{ send, onFrame }`). ESM-only, `node >= 20` (the reply token's epoch comes from the global Web Crypto `getRandomValues`).

## Tests

```sh
npm run build && npm test   # from typescript/
```

- `test/vectors.test.mjs` — every outbound builder (`encodeValue`/`encodeSubscriber`/
  `encodePath`/`encodeFwd`/`encodeField`) matches its conformance vector
  byte-for-byte; `decodeFwd` parses the reply-write vectors.
- `test/reply-correlation.test.mjs` — token matching: replies in any order, and the refusals
  (another link's token, a duplicate, the wrong shape, a non-empty `src`).
- `test/roundtrip.test.mjs` — mock-transport round-trip: the exact `FWD` bytes each
  op emits, the reply write resolves the op / an ERROR rejects it, injected deliveries, and a real
  `TransportWs` echo.
- `test/interop.test.mjs` — **end-to-end** against a live C++ `fwd_node_server` over
  a real socket (every op, incl. a live subscribe delivery and an aborted read). Guarded on
  `LIBTRACER_FWD_NODE_SERVER`; the CI `fwd-interop` job builds the binary and runs it.
