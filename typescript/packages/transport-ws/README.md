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
await link.connect(); // resolves when the session is acknowledged
const boardKey = link.remoteStatic; // keep it: later sessions use IK, with no PSK

const client = new LibtracerClient(link);
setInterval(() => link.poll(performance.now()), 1000); // the app's clock drives every deadline
```

- **Patterns.** The client family makes its first contact with XXpsk3 and its later sessions
  and rekeys with IK (pass `remoteStatic`, no `psk`). `family: 'device'` uses XXpsk3 and IKpsk2
  under a fleet PSK, as two devices do.
- **The verifier.** `verify` is called once per handshake with the responder's proven static
  key (X25519 form) and its credential. Return a subject to accept, `null` to refuse. A refusal
  closes the connection and holds the link until `release()`.
- **No clock, no timer.** The client reads no clock. Pass the application's `now` to `poll`;
  it returns the next deadline. Without `poll`, nothing expires by time, and an unanswered
  attempt ends only when the connection closes.
- **The carrier.** The client offers the `tracer-noise-v2` subprotocol, closes a connection
  on which it was not selected or on which an extension (such as `permessage-deflate`) was
  negotiated, waits for the server's challenge, and never retransmits.
- **Crypto.** X25519, ChaCha20-Poly1305, SHA-256 and HMAC come from the audited
  [`@noble`](https://paulmillr.com/noble/) libraries, because Web Crypto has no
  ChaCha20-Poly1305 and not every browser offers X25519 in it. Keys are drawn from
  `crypto.getRandomValues` unless a source is injected. The subpath is separate, so a consumer
  of the plain transport loads none of it. The `@noble` packages need Node 20.19 or later.
- **Conformance.** The tests replay the `noise/` vectors `ws-xxpsk3-claim-transcript`,
  `ws-ik-transcript`, `ws-handshake-transcript`, `ws-challenge-replay-ik` and
  `ws-challenge-replay` byte for byte.

A browser page that dials a relay node with this client is in
[`examples/browser/noise-relay.html`](../../examples/browser/noise-relay.html).
