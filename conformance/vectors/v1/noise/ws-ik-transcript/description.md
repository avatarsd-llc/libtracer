# noise/ws-ik-transcript

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0038 Amendment 2). `ik-browser-session`'s handshake over WebSocket, with the challenge in the prologue.

The server's challenge (nonce `60 61 … 6F`), then the IK first message (`0x20`) and second message (`0x21`) of `ik-browser-session`'s inputs, made on this connection. IK carries no MAC, so the prologue alone binds the handshake to the connection. Expected: every frame byte for byte, the handshake hash, which differs from that case's because the prologue does, and the transport keys, which equal that case's, because Noise mixes the prologue into the handshake hash only.

The Noise bytes are derived from [`ik-browser-session`](../ik-browser-session/)'s inputs with the challenge in the
prologue (reference/23 §13.8), by `gen_identity_vectors.handshake`, which derives each byte twice
(the third-party `noiseprotocol` library and the Noise text) and fails unless they agree.
`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds the challenge and
RFC 6455 framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the C++ Noise vector replay walk it. The TypeScript client
of the WebSocket carrier replays it
([`noise-vectors.test.mjs`](../../../../../typescript/packages/transport-ws/test/noise-vectors.test.mjs),
[#2297](https://github.com/avatarsd-llc/libtracer/issues/2297)).
