# @avatarsd-llc/libtracer-ws

WebSocket transport for [libtracer](https://github.com/avatarsd-llc/libtracer) —
an RFC 6455 frame codec plus a `TransportWs` client that carries libtracer TLV
frames over WebSocket. It is **wire-compatible with the C++
`tr::net::transport_ws`** (`cpp/links/ws/include/libtracer/ws/ws.hpp`,
`cpp/links/ws/src/transport_ws.cpp`): a TS client interoperates with a C++ server and
vice versa.

A transport is a vertex behind a swappable seam
([ADR-0027](../../../docs/adr/0027-transport-and-connections-are-vertices.md)),
and WebSocket is the first reliable transport
([ADR-0029](../../../docs/adr/0029-websocket-first-transport-quic-deferred-per-link.md)).
The core (`@avatarsd-llc/libtracer`) is a `peerDependency`
([ADR-0033](../../../docs/adr/0033-npm-subpackage-monorepo.md)), so this
package never pulls a WebSocket dependency into a consumer that only needs the
in-process codec.

## Three entry points

```ts
// 1) The pure, socket-free RFC 6455 frame codec (cross-validated byte-for-byte
//    against the C++ codec). Use it where you frame bytes yourself.
import { acceptKey, encodeClientFrame, decodeFrame, Opcode } from '@avatarsd-llc/libtracer-ws/ws';

// 2) The TransportWs client (delegates framing to the runtime's WebSocket).
import { TransportWs } from '@avatarsd-llc/libtracer-ws';
import { encode, TYPE } from '@avatarsd-llc/libtracer';

// 3) The Noise link over WebSocket, initiator side (reference/23 §13).
import { NoiseWsClient, generateStaticKey } from '@avatarsd-llc/libtracer-ws/noise';
```

## Carrying a TLV

A libtracer TLV is carried as **one RFC 6455 BINARY frame** (opcode `0x2`),
exactly as the C++ transport does. The client masks its frames (RFC 6455 §5.1);
the server's frames are unmasked. `TransportWs.send()` puts the whole TLV on the
wire as a single BINARY frame, and `onFrame()` delivers each inbound frame's
payload.

```ts
const transport = new TransportWs('ws://host:9000');
transport.onFrame((bytes) => {
  /* bytes is one inbound TLV */
});
await transport.connect();
transport.send(encode({ type: TYPE.NAME, opt: { pl: false }, payload, children: [], trailer: null }));
```

### WebSocket implementation

Framing is delegated to the runtime's `WebSocket` — native in the browser and in
Node >= 22. On older Node, pass an implementation explicitly:

```ts
import { WebSocket } from 'ws';
const transport = new TransportWs('ws://host:9000', { WebSocket });
```

The hand-rolled codec at the `/ws` subpath is what guarantees cross-implementation
agreement and is available for environments without a `WebSocket`.

## A Noise link over WebSocket

`@avatarsd-llc/libtracer-ws/noise` is the initiator of the Noise link binding on the WebSocket
carrier ([reference/23](../../../docs/reference/23-noise-link-binding.md) §13), for a browser
tab or a Node application. Each frame travels inside a Noise session, one transport message per
frame, and nothing is ever sent in clear. `NoiseWsClient` implements the same `send` /
`onFrame` / `onClose` seam as `TransportWs`, so a `LibtracerClient` runs over it unchanged.

```ts
import { NoiseWsClient, generateStaticKey } from '@avatarsd-llc/libtracer-ws/noise';
import { LibtracerClient } from '@avatarsd-llc/libtracer-client';

const tab = generateStaticKey(); // store tab.privateKey where only this origin reads it

// A claim: XXpsk3 under a PSK the application supplies (the client family).
const link = new NoiseWsClient('wss://relay.example/tracer', {
  staticPrivateKey: tab.privateKey,
  psk: claimPsk, // 32 bytes
  verify: (boardKey, credential) => (trusted(boardKey, credential) ? 'board' : null),
  deadlines: { attempt: 5000, rekeyAfter: 3_600_000 },
});
await link.connect(performance.now()); // resolves when the session is acknowledged
const boardKey = link.remoteStatic; // keep it: later sessions use IK with it, and no PSK

const client = new LibtracerClient(link);
setInterval(() => link.poll(performance.now()), 1000); // the app's clock drives every deadline
```

- **Patterns.** The client family makes its first contact with XXpsk3 and its later sessions
  and rekeys with IK: pass the `remoteStatic` a claim gave you, and no `psk`. A browser is in
  the client family: it holds a claim PSK, never the fleet PSK (§13.9). `family: 'device'` uses
  XXpsk3 and IKpsk2 under a fleet PSK, for a Node tool that is trusted with it.
- **The verifier is synchronous.** `verify` is called once per handshake with the responder's
  proven static key (X25519 form) and its credential, and must answer at once: return a
  truthy subject to accept. Every falsy return refuses (`null`, `undefined`, `false`, `0`, `''`,
  `NaN`), so `(key, cred) => cred.length && lookup(cred)` refuses an empty credential. A returned
  promise or other thenable is a refusal at run time, as is a throw, and that run-time check is
  the guarantee: the type rejects an `async` verifier only where the subject type is inferred.
  Do any lookup before `connect()`. A refusal
  closes the connection and holds the link until `release()`, whose key, if any, applies to
  the next `connect()`.
- **Rekeys stay on the verified peer.** A rekey goes to the static key the current session's
  verifier accepted, and checks that the responder presents it again; nothing passed later
  changes that.
- **No clock, no timer.** The client reads no clock. Pass the application's `now` to
  `connect(now)` and to `poll(now)`, which returns the next deadline. An attempt or session that
  started outside a `poll` is stamped by the next one. Without `poll`, nothing expires by time,
  and an unanswered attempt ends only when the connection closes.
- **The carrier.** The client offers the `tracer-noise-v2` subprotocol, closes a connection
  on which it was not selected, on which an extension (such as `permessage-deflate`) was
  negotiated, or whose socket does not report its extensions. It waits for the server's
  challenge and never retransmits. It refuses a `maxFrame` too small for the handshake of its
  configuration (§13.2).
- **Receive bound in Node.** A browser cannot cap a message before it is complete, so the client
  checks the bound on delivery, before copying anything. In Node, pass the `ws` package's
  `WebSocket`. The client calls it with `{ maxPayload: maxFrame + 25, perMessageDeflate: false }`,
  so the socket refuses a larger message before buffering it (`ws` then closes the connection,
  where a server would only discard it). Its default `maxPayload` is 100 MiB. Another Node
  implementation must be given that limit by the application.
- **Sending.** A frame is refused, counted in `dropped_tx`, while the socket's `bufferedAmount`
  is above `maxBufferedAmount` (1 MiB by default).
- **Randomness.** Ephemeral keys come from `crypto.getRandomValues` unless `randomBytes` is
  injected. An injected source must never repeat an output: a repeated ephemeral key on both
  sides repeats the session keys. The client copies what it returns.
- **Crypto.** X25519, ChaCha20-Poly1305, SHA-256 and HMAC come from the
  [`@noble`](https://paulmillr.com/noble/) libraries, pinned exactly: `@noble/ciphers` 2.5.0,
  `@noble/curves` 2.5.2, `@noble/hashes` 2.5.1. Their audits are of earlier versions:
  `@noble/ciphers` 1.0.0 (Cure53, 2024), `@noble/curves` 2.3.0 (Trail of Bits, 2026) and 1.6.0
  (Cure53, 2024), `@noble/hashes` 1.0.0 (Cure53, 2022). Web Crypto has no ChaCha20-Poly1305, and
  not every browser offers X25519 in it. The subpath is separate, so a consumer of the plain
  transport loads none of it. The `@noble` packages need Node 20.19 or later.
- **Wiping.** The client overwrites with zeros every secret array it owns once it is dead:
  handshake chaining keys, ephemeral keys and Diffie-Hellman outputs when a handshake ends, a
  session's keys when it is replaced or discarded, and everything at `close()`. `destroy()`
  also wipes the static private key, the PSK and its MAC key, and ends the object. JavaScript
  cannot reach everything: copies made inside `@noble`, copies the engine makes when it moves
  or optimizes memory, and the caller's own arrays (the key you passed in, or kept in storage)
  are outside the client's reach.
- **Conformance.** The tests replay the `noise/` vectors `ws-xxpsk3-claim-transcript`,
  `ws-ik-transcript`, `ws-handshake-transcript`, `ws-challenge-replay-ik` and
  `ws-challenge-replay` byte for byte.

A browser page that dials a relay node with this client is in
[`examples/browser/noise-relay.html`](../../examples/browser/noise-relay.html).
