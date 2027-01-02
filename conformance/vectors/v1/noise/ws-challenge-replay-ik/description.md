# noise/ws-challenge-replay-ik

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0038 Amendment 2). An IK first message made under one connection's challenge fails to decrypt on another.

The IK first message of [`ws-ik-transcript`](../ws-ik-transcript/), made under that connection's challenge (`inputs.recorded_under_challenge`), is sent on a second connection whose challenge is `70 71 … 7F`. Expected: the responder computes `es`, the one X25519 before the encrypted static key, and the tag of that key fails because the prologue differs; it counts `noise_handshake_failed`, runs no second X25519, asks no verifier, draws no handshake slot, sends nothing after its own challenge, and keeps the connection open until `first_message` (reference/23 §13.11).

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
