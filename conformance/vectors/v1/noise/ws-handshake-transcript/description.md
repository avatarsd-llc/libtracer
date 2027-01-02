# noise/ws-handshake-transcript

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0033 Amendment 2, A2.12, re-based on IKpsk2 by RFC-0038 §12, with RFC-0038 Amendment 2's challenge). ikpsk2-link-up over WebSocket: each datagram is one binary frame, client frames masked.

The server's challenge (19 B, `82 11 08`, nonce `60 61 … 6F`), then the six datagrams of `ikpsk2-link-up`'s handshake made on this connection, each as one binary frame: the client's first message (159 B, `82 FE 00 97` then its mask), whose prologue ends in the challenge and whose MAC input begins with it (reference/23 §2), so its tags and MAC differ from that case's while its ephemeral key, ciphertext and counter are the same, the server's second message (52 B, `82 32`), the empty confirmation and `VALUE "ping"` from the client, then the empty acknowledgement and `VALUE "pang"` from the server. Client frame *k* is masked with `a<k> b<k> c<k> d<k>`. Expected: every frame byte for byte, the handshake hash, which differs from that case's because the prologue does, and the transport keys, which equal that case's, because Noise mixes the prologue into the handshake hash only.

The Noise bytes are derived from [`ikpsk2-link-up`](../ikpsk2-link-up/)'s inputs with the challenge in the
prologue (reference/23 §13.8), by `gen_identity_vectors.handshake`, which derives each byte twice
(the third-party `noiseprotocol` library and the Noise text) and fails unless they agree.
`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py), which adds the challenge and
RFC 6455 framing; `--check` fails if the file differs. Every frame is also parsed by the
third-party `websockets` library ([`independent_check_websockets.py`](../independent_check_websockets.py),
result in `independent_check_websockets.txt`). The case has no `identity.json` and no `input.bin`,
so neither the codec harnesses nor the Noise vector replay walk it; `noise_ws_test`, the WebSocket
carrier's test ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)), replays it.
