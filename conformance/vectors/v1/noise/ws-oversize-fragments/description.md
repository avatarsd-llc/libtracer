# noise/ws-oversize-fragments

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0033 Amendment 2, A2.12, re-based on IKpsk2 by RFC-0038 §12, with RFC-0038 Amendment 2's challenge). After proof, a fragmented message passes max_frame + 25 at its third fragment.

After the proof (the handshake, the empty confirmation and acknowledgement) with `max_frame` 16, so the bound is 41 B, a 70-byte message arrives in four fragments of 20, 20, 20 and 10 bytes. Expected: refused at the third fragment, where the running total passes 41, counted once in `malformed_rx`; the fourth fragment is discarded through its FIN; the connection stays open, and the following `VALUE "ping"` is delivered.

The Noise bytes are derived from [`ikpsk2-link-up`](../ikpsk2-link-up/)'s inputs with the challenge in the
prologue (reference/23 §13.8), by `gen_identity_vectors.handshake`, which derives each byte twice
(the third-party `noiseprotocol` library and the Noise text) and fails unless they agree.
`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds the challenge and
RFC 6455 framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; `noise_ws_test`, the WebSocket
carrier's test ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)), replays it.
