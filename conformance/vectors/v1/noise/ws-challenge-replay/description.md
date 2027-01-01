# noise/ws-challenge-replay

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0038 Amendment 2). A first message MAC'd under one connection's challenge is refused at the MAC on another.

The client's first message of [`ws-handshake-transcript`](../ws-handshake-transcript/), MAC'd over that connection's challenge (nonce `60 61 … 6F`, in `inputs.recorded_under_challenge`), is sent on a second connection whose challenge is `70 71 … 7F`. Expected: the responder refuses it at the MAC and counts it in `noise_handshake_failed`, not `noise_handshake_replayed`; it runs no X25519 (the MAC stops it before `es`), draws no handshake slot, sends nothing after its own challenge, and keeps the connection open until `first_message` (reference/23 §13.8).

The Noise bytes are derived from [`ikpsk2-link-up`](../ikpsk2-link-up/)'s inputs with the challenge in the
prologue (reference/23 §13.8), by `gen_identity_vectors.handshake`, which derives each byte twice
(the third-party `noiseprotocol` library and the Noise text) and fails unless they agree.
`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds the challenge and
RFC 6455 framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; `noise_ws_test`, the WebSocket
carrier's test ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)), replays it.
