# noise/ws-handshake-transcript

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0033 Amendment 2, A2.12, re-based on IKpsk2 by RFC-0038 §12, with RFC-0038 Amendment 2's challenge). ikpsk2-link-up over WebSocket: each datagram is one binary frame, client frames masked.

The server's challenge (19 B, `82 11 08`, nonce `60 61 … 6F`), then `ikpsk2-link-up`'s six datagrams, each as one binary frame: the client's first message (159 B, `82 FE 00 97` then its mask), whose MAC is over the challenge (reference/23 §2) and so differs from that case's in its last 16 bytes, the server's second message (52 B, `82 32`), the empty confirmation and `VALUE "ping"` from the client, then the empty acknowledgement and `VALUE "pang"` from the server. Client frame *k* is masked with `a<k> b<k> c<k> d<k>`. Expected: every frame byte for byte, and that case's handshake hash and transport keys.

Every Noise byte is from [`ikpsk2-link-up`](../ikpsk2-link-up/), so the two derivations that
gate that case gate them. `ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds
the server's challenge, the first message's MAC over it (HMAC-SHA-256, stdlib) and RFC 6455
framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; the WebSocket carrier's
implementation ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)) replays it.
