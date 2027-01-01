# noise/ws-ping-between-continuations

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0033 Amendment 2, A2.12, re-based on IKpsk2 by RFC-0038 §12, with RFC-0038 Amendment 2's challenge). A Ping between the two frames of a first message does not disturb its reassembly.

A first message in two frames with an empty Ping between them. Expected: the first message reassembles unchanged and is answered, and the WebSocket layer answers the Ping with a Pong as on a plain link.

The Noise bytes are derived from [`ikpsk2-link-up`](../ikpsk2-link-up/)'s inputs with the challenge
in the prologue (reference/23 §13.8), by `gen_identity_vectors.handshake`, which derives each byte
twice (the third-party `noiseprotocol` library and the Noise text) and fails unless they agree.
`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds the challenge and
RFC 6455 framing; `--check` fails if the file differs. Every frame is also parsed by the third-party
`websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; `noise_ws_test` replays its
client frames against a server, whose own challenge differs from the vector's: it checks the Pong,
and that the reassembled first message reaches the MAC check and is refused there
([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)).
