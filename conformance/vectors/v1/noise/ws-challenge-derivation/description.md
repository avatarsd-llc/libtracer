# noise/ws-challenge-derivation

A WebSocket-carrier case of [reference/23](../../../../../docs/reference/23-noise-link-binding.md)
§13.12 (RFC-0038 Amendment 2). Known answers for the challenge nonce.

Each row gives an endpoint seed (32 bytes), a connection's id (its slot index and that slot's
generation, each u32 LE) and the nonce: the first 16 bytes of HMAC-SHA-256 keyed by the seed over
the 30-byte label `Tracer over Noise v1 challenge`
(`547261636572206f766572204e6f697365207631206368616c6c656e6765`, in `inputs.label`) followed by
the id, and the 17-byte challenge datagram `08` ‖ nonce. The rows cover one seed across two
generations of one slot, another slot, the largest id, and a second seed for the first id. Expected:
every nonce byte for byte.

`ws.json` is written by [`gen_ws_vectors.py`](../gen_ws_vectors.py) with the standard library's
HMAC; `--check` fails if the file differs. One row was checked again with `openssl dgst -hmac`. The
case has no frames; `noise_ws_test`, the WebSocket carrier's test
([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)), replays it against the link's
derivation.
