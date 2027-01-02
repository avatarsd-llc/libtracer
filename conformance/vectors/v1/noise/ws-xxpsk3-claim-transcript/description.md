# noise/ws-xxpsk3-claim-transcript

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0038 Amendment 2). `xxpsk3-browser-claim`'s handshake over WebSocket, with the challenge in the prologue and the MAC.

The server's challenge (nonce `60 61 … 6F`), then the XXpsk3 first (`0x18`), second (`0x19`) and third (`0x1A`) messages of `xxpsk3-browser-claim`'s inputs made on this connection, the empty confirmation and the empty acknowledgement. The first message's prologue ends in the challenge, and its MAC, keyed from the claim PSK, is over it. These are the bytes a browser claim sends on this carrier. Expected: every frame byte for byte, the handshake hash, which differs from that case's because the prologue does, and the transport keys, which equal that case's, because Noise mixes the prologue into the handshake hash only.

The Noise bytes are derived from [`xxpsk3-browser-claim`](../xxpsk3-browser-claim/)'s inputs with the challenge in the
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
