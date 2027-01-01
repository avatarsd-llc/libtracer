# noise/ws-preproof-bound

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0033 Amendment 2, A2.12, re-based on IKpsk2 by RFC-0038 §12, with RFC-0038 Amendment 2's challenge). Before proof, a 379-byte message is refused at byte 379, whole or fragmented.

Before any proof, a 379-byte message (an IKpsk2 first message padded to one byte past the bound `122 + C`, with `C` = 256), whole and then split into 200 and 179 bytes, each variant on a fresh connection. Expected: refused at byte 379 and counted in `malformed_rx`; the valid first message that follows is answered, so the refusal did not close the connection.

The Noise bytes are derived from [`ikpsk2-link-up`](../ikpsk2-link-up/)'s inputs with the challenge in the
prologue (reference/23 §13.8), by `gen_identity_vectors.handshake`, which derives each byte twice
(the third-party `noiseprotocol` library and the Noise text) and fails unless they agree.
`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds the challenge and
RFC 6455 framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; `noise_ws_test`, the WebSocket
carrier's test ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)), replays it.
