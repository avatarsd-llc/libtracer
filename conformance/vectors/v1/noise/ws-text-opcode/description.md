# noise/ws-text-opcode

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0033 Amendment 2, A2.12, re-based on IKpsk2 by RFC-0038 §12, with RFC-0038 Amendment 2's challenge). A valid first message sent as a text message is refused.

A valid first message sent as a text message (opcode `0x1`). Expected: the responder drops it and counts it in `malformed_rx`, sends nothing after its challenge, counts no Noise failure, and keeps the connection open.

Every Noise byte is from [`ikpsk2-link-up`](../ikpsk2-link-up/), so the two derivations that
gate that case gate them. `ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds
the server's challenge, the first message's MAC over it (HMAC-SHA-256, stdlib) and RFC 6455
framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; the WebSocket carrier's
implementation ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)) replays it.
