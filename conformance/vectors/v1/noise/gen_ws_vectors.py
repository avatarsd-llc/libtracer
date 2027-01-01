#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Generate the WebSocket-carrier Noise vectors (reference/23 §13.12, RFC-0038 §12 and Amendment 2).

On this carrier the server's challenge follows the prologue bytes in the Noise prologue and begins
the first-message MAC's input (RFC-0038 Amendment 2), so the handshake tags and the MAC differ
from `ikpsk2-link-up`'s while its inputs (keys, ephemerals, payloads, counter) and its transport
keys are the same. They come
from `gen_identity_vectors.handshake`, which derives each byte twice, with the third-party
`noiseprotocol` library and from the Noise text, and must agree before anything is written. This
script adds the challenge and RFC 6455 framing: a FIN bit, an opcode, a length and, on a client
frame, a fixed masking key.

    python3 -m venv venv && venv/bin/pip install noiseprotocol==0.3.1 pynacl==1.6.2
    venv/bin/python -I conformance/vectors/v1/noise/gen_ws_vectors.py           # rewrite
    venv/bin/python -I conformance/vectors/v1/noise/gen_ws_vectors.py --check   # compare

Each case is `ws-<name>/ws.json`. A frame lists `dir` (`c2s` client to server, `s2c` server to
client), `fin`, `opcode`, `mask` (hex, empty on a server frame), `payload` (the unmasked payload)
and `bytes` (the frame on the wire). The script parses every frame it writes back with a decoder
of its own and checks the reassembled messages before it writes anything.
"""
from __future__ import annotations

import hashlib
import hmac
import json
import pathlib
import sys

from cryptography.exceptions import InvalidTag

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))  # `python -I` leaves the script's folder off the path
import gen_identity_vectors as gi  # noqa: E402  (the Noise derivations, shared)
SUBPROTOCOL = "tracer-noise-v2"
SOURCE = ("RFC-0033 Amendment 2 A2.12, re-based by RFC-0038 §12, with RFC-0038 Amendment 2's "
          "challenge; reference/23 §13.12")
CRED_CAP = 256  # the receive cap C of a NARROW build (RFC-0038 §6.5)
BOUND_BEFORE_PROOF = 122 + CRED_CAP  # the largest IKpsk2 first message accepted (RFC-0038 §7.5)
BINARY, TEXT, CONT, PING_OP, PONG_OP = 0x2, 0x1, 0x0, 0x9, 0xA
CHALLENGE_TYPE = 0x08  # reference/23 §3, the WebSocket carrier only


def challenge(first: int) -> bytes:
    """The 17-byte challenge datagram whose fixed nonce counts up from `first`."""
    return bytes([CHALLENGE_TYPE, *range(first, first + 16)])


CHAL = challenge(0x60)  # the challenge of every case's connection
CHAL_OTHER = challenge(0x70)  # the challenge-replay cases' second connection
XA = gi.device_keys(gi.SEED_A)["x25519_private"]
XB = gi.device_keys(gi.SEED_B)["x25519_private"]
# ikpsk2-link-up's inputs, on a connection whose challenge is CHAL
LINK_UP = gi.handshake("IKpsk2", XA, XB, [b"\x01" + gi.CRED_A, b"\x02"], gi.COUNTER + 1,
                       challenge=CHAL)
# ik-browser-session's inputs, on such a connection
IK = gi.handshake("IK", gi.BROWSER_S, XB, [b"\x01" + gi.GRANT, b"\x02"], 0, challenge=CHAL)
# xxpsk3-browser-claim's inputs, on such a connection
CLAIM = gi.handshake("XXpsk3", gi.BROWSER_S, XB, [b"", b"\x02" + gi.CRED_B, b"\x01"], gi.COUNTER,
                     psk=gi.CLAIM_PSK, challenge=CHAL)
O = LINK_UP["outputs"]
MSG1, MSG2 = O["msg1"], O["msg2"]
CONF, PING = O["confirmation"], O["datagram_i2r"]
ACK, PANG = O["acknowledgement"], O["datagram_r2i"]
UDP = gi.handshake("IKpsk2", XA, XB, [b"\x01" + gi.CRED_A, b"\x02"], gi.COUNTER + 1)["outputs"]
assert len(MSG1) == len(UDP["msg1"]) and MSG1[:33] == UDP["msg1"][:33] and MSG1 != UDP["msg1"]


def replay_verdict(pattern: str, msg1: bytes, chal: bytes) -> tuple[str, int]:
    """A responder on a connection whose challenge is `chal` reads `msg1`: reference/23 §13.8's
    order for a PSK pattern, §13.11's for IK. Returns the verdict and the X25519 operations run."""
    psk = "psk" in pattern
    key = gi.CLAIM_PSK if pattern == "XXpsk3" else gi.PSK
    if psk:
        body, ctr = msg1[:-24], int.from_bytes(msg1[-24:-16], "little")
        if gi.mac_trailer(body, ctr, key, chal) != msg1[-24:]:
            return "noise_handshake_failed", 0
    r = gi.Side(pattern, False, XB, gi.E_R, None, key, gi.PROLOGUE + chal)
    dh = 0
    real = gi.x_dh

    def counted(k, p):
        nonlocal dh
        dh += 1
        return real(k, p)
    gi.x_dh = counted
    try:
        r.read(gi.PATTERNS[pattern][1][0], msg1[1:len(msg1) - (24 if psk else 0)])
        verdict = "accept"
    except InvalidTag:
        verdict = "noise_handshake_failed"
    finally:
        gi.x_dh = real
    return verdict, dh


# Each first message is accepted under its own challenge and refused under another: an IKpsk2
# one at the MAC with no X25519, an IK one at the tag of its encrypted static key after `es`.
assert replay_verdict("IKpsk2", MSG1, CHAL)[0] == "accept"
assert replay_verdict("IKpsk2", MSG1, CHAL_OTHER) == ("noise_handshake_failed", 0)
assert replay_verdict("XXpsk3", CLAIM["outputs"]["msg1"], CHAL)[0] == "accept"
assert replay_verdict("XXpsk3", CLAIM["outputs"]["msg1"], CHAL_OTHER) == ("noise_handshake_failed", 0)
assert replay_verdict("IK", IK["outputs"]["msg1"], CHAL)[0] == "accept"
assert replay_verdict("IK", IK["outputs"]["msg1"], CHAL_OTHER) == \
    ("noise_handshake_failed", 1)


class framer:
    """Client frames take the next fixed masking key: frame k (from 1) masks with a?, b?, c?, d?."""

    def __init__(self) -> None:
        self.k = 0

    def frame(self, d: str, payload: bytes, opcode: int = BINARY, fin: bool = True) -> dict:
        mask = b""
        if d == "c2s":
            self.k += 1
            mask = bytes([0xA0 + self.k, 0xB0 + self.k, 0xC0 + self.k, 0xD0 + self.k])
        n = len(payload)
        head = bytes([(0x80 if fin else 0) | opcode])
        mbit = 0x80 if mask else 0
        if n < 126:
            head += bytes([mbit | n])
        elif n < 65536:
            head += bytes([mbit | 126]) + n.to_bytes(2, "big")
        else:
            head += bytes([mbit | 127]) + n.to_bytes(8, "big")
        body = bytes(b ^ mask[i % 4] for i, b in enumerate(payload)) if mask else payload
        return {"dir": d, "fin": fin, "opcode": opcode, "mask": mask.hex(), "payload": payload.hex(),
                "bytes": (head + mask + body).hex()}

    def split(self, d: str, msg: bytes, cuts: list[int], opcode: int = BINARY) -> list[dict]:
        """One message as continuation frames, cut at the given byte offsets."""
        edges = [0, *cuts, len(msg)]
        parts = [msg[a:b] for a, b in zip(edges, edges[1:])]
        return [self.frame(d, p, opcode if i == 0 else CONT, i == len(parts) - 1)
                for i, p in enumerate(parts)]


def parse(raw: bytes) -> dict:
    """An independent decode of one frame, for the self-check."""
    fin, op = bool(raw[0] & 0x80), raw[0] & 0x0F
    masked, n, i = bool(raw[1] & 0x80), raw[1] & 0x7F, 2
    if n == 126:
        n, i = int.from_bytes(raw[2:4], "big"), 4
    elif n == 127:
        n, i = int.from_bytes(raw[2:10], "big"), 10
    mask = raw[i:i + 4] if masked else b""
    i += len(mask)
    body = raw[i:]
    assert len(body) == n, "length field and payload disagree"
    payload = bytes(b ^ mask[j % 4] for j, b in enumerate(body)) if mask else body
    return {"fin": fin, "opcode": op, "masked": masked, "payload": payload}


def messages(frames: list[dict], d: str) -> list[bytes]:
    """Reassemble the data messages one direction carries; control frames pass between."""
    out, cur = [], None
    for f in frames:
        if f["dir"] != d:
            continue
        p = parse(bytes.fromhex(f["bytes"]))
        assert p["masked"] == (d == "c2s"), "a client masks every frame and a server none"
        assert p["payload"].hex() == f["payload"]
        if p["opcode"] >= 0x8:
            continue
        cur = p["payload"] if p["opcode"] != CONT else cur + p["payload"]
        if p["fin"]:
            out.append(cur)
            cur = None
    return out


def keys(o: dict = O) -> dict:
    return {"k_i2r": o["k_i2r"].hex(), "k_r2i": o["k_r2i"].hex(),
            "handshake_hash": o["handshake_hash"].hex()}


def case(name: str, summary: str, frames: list[dict], expected: dict, **inputs) -> dict:
    return {"case": f"noise/{name}", "source": SOURCE, "based_on": "noise/ikpsk2-link-up",
            "summary": summary, "subprotocol": SUBPROTOCOL, "inputs": inputs, "frames": frames,
            "expected": expected}


def prefix(f: framer) -> list[dict]:
    """The challenge, the handshake and the empty confirmation and acknowledgement: proof is past."""
    return [f.frame("s2c", CHAL), f.frame("c2s", MSG1), f.frame("s2c", MSG2), f.frame("c2s", CONF),
            f.frame("s2c", ACK)]


def build() -> dict[str, dict]:
    cases: dict[str, dict] = {}

    f = framer()
    fr = [f.frame("s2c", CHAL), f.frame("c2s", MSG1), f.frame("s2c", MSG2), f.frame("c2s", CONF),
          f.frame("c2s", PING), f.frame("s2c", ACK), f.frame("s2c", PANG)]
    assert fr[0]["bytes"].startswith("821108") and len(fr[0]["bytes"]) == 2 * 19
    assert fr[1]["bytes"].startswith("82fe0097") and len(fr[1]["bytes"]) == 2 * (151 + 8)
    assert fr[2]["bytes"].startswith("8232") and len(fr[2]["bytes"]) == 2 * 52
    assert messages(fr, "c2s") == [MSG1, CONF, PING]
    assert messages(fr, "s2c") == [CHAL, MSG2, ACK, PANG]
    cases["ws-handshake-transcript"] = case(
        "ws-handshake-transcript",
        "ikpsk2-link-up over WebSocket: the server's challenge, then each datagram as one binary "
        "frame, client frames masked",
        fr, {"c2s_messages": [MSG1.hex(), CONF.hex(), PING.hex()],
             "s2c_messages": [CHAL.hex(), MSG2.hex(), ACK.hex(), PANG.hex()], **keys()},
        challenge=CHAL.hex(), prologue=(gi.PROLOGUE + CHAL).hex())

    f = framer()
    fr = (f.split("s2c", CHAL, [1]) + f.split("c2s", MSG1, [1, 33]) + f.split("s2c", MSG2, [25])
          + f.split("c2s", CONF, [9]) + f.split("c2s", PING, [1, 9, 25]) + f.split("s2c", ACK, [12])
          + f.split("s2c", PANG, [16]))
    assert messages(fr, "c2s") == [MSG1, CONF, PING]
    assert messages(fr, "s2c") == [CHAL, MSG2, ACK, PANG]
    cases["ws-fragmented"] = case(
        "ws-fragmented",
        "the same transcript, every message split into continuation frames",
        fr, {"c2s_messages": [MSG1.hex(), CONF.hex(), PING.hex()],
             "s2c_messages": [CHAL.hex(), MSG2.hex(), ACK.hex(), PANG.hex()], **keys()},
        challenge=CHAL.hex(),
        cuts={"challenge": [1], "msg1": [1, 33], "msg2": [25], "confirmation": [9], "datagram_i2r": [1, 9, 25],
              "acknowledgement": [12], "datagram_r2i": [16]})

    f = framer()
    fr = [f.frame("s2c", CHAL), f.frame("c2s", MSG1, TEXT)]
    cases["ws-text-opcode"] = case(
        "ws-text-opcode", "a valid first message sent as a text message is refused",
        fr, {"responder": {"malformed_rx": 1, "noise_handshake_failed": 0, "sent": [CHAL.hex()],
                           "connection_open": True}},
        challenge=CHAL.hex())

    max_frame = 16  # the bound after proof is max_frame + 25 = 41
    junk = bytes([0x04]) + bytes(range(1, 70))
    f = framer()
    head = prefix(f)
    over = f.split("c2s", junk[:70], [20, 40, 60])  # running totals 20, 40, 60 (> 41), 70
    tail = [f.frame("c2s", PING)]
    fr = head + over + tail
    cases["ws-oversize-fragments"] = case(
        "ws-oversize-fragments",
        "after proof, a fragmented message passes max_frame + 25 at its third fragment",
        fr, {"responder": {"malformed_rx": 1, "refused_at_frame": len(head) + 2,
                           "discarded_frames": [len(head) + 3], "delivered": [PING.hex()],
                           "sent": [CHAL.hex(), MSG2.hex(), ACK.hex()], "connection_open": True}},
        max_frame=max_frame, bound_after_proof=max_frame + 25, challenge=CHAL.hex())

    f = framer()
    head = prefix(f)
    fr = head + [f.frame("c2s", junk[:max_frame + 26]), f.frame("c2s", PING)]
    cases["ws-oversize-single"] = case(
        "ws-oversize-single",
        "after proof, one unfragmented message one byte above max_frame + 25",
        fr, {"responder": {"malformed_rx": 1, "refused_at_frame": len(head),
                           "delivered": [PING.hex()], "sent": [CHAL.hex(), MSG2.hex(), ACK.hex()],
                           "connection_open": True}},
        max_frame=max_frame, bound_after_proof=max_frame + 25, challenge=CHAL.hex())

    long1 = MSG1 + bytes(BOUND_BEFORE_PROOF + 1 - len(MSG1))  # one byte past the bound
    f = framer()
    whole = [f.frame("s2c", CHAL), f.frame("c2s", long1), f.frame("c2s", MSG1)]
    f = framer()
    frag = [f.frame("s2c", CHAL)] + f.split("c2s", long1, [200]) + [f.frame("c2s", MSG1)]
    cases["ws-preproof-bound"] = case(
        "ws-preproof-bound",
        f"before proof, a {BOUND_BEFORE_PROOF + 1}-byte message is refused at byte "
        f"{BOUND_BEFORE_PROOF + 1}, whole or fragmented",
        whole + frag,
        {"variants": [
            {"frames": [0, 1, 2], "refused_at_frame": 1, "malformed_rx": 1,
             "sent": [CHAL.hex(), MSG2.hex()], "connection_open": True},
            {"frames": [3, 4, 5, 6], "refused_at_frame": 5, "malformed_rx": 1,
             "sent": [CHAL.hex(), MSG2.hex()], "connection_open": True}]},
        bound_before_proof=BOUND_BEFORE_PROOF, credential_cap=CRED_CAP, challenge=CHAL.hex(),
        note="each variant runs on a fresh connection; the valid first message after the "
             "refusal is answered, so the refusal did not close the connection")

    f = framer()
    a, b = f.split("c2s", MSG1, [29])
    fr = [f.frame("s2c", CHAL), a, f.frame("c2s", b"", PING_OP), b, f.frame("s2c", b"", PONG_OP),
          f.frame("s2c", MSG2)]
    assert messages(fr, "c2s") == [MSG1]
    cases["ws-ping-between-continuations"] = case(
        "ws-ping-between-continuations",
        "a Ping between the two frames of a first message does not disturb its reassembly",
        fr, {"c2s_messages": [MSG1.hex()], "s2c_messages": [CHAL.hex(), MSG2.hex()],
             "pong": fr[4]["bytes"]},
        challenge=CHAL.hex())

    c = CLAIM["outputs"]
    f = framer()
    fr = [f.frame("s2c", CHAL), f.frame("c2s", c["msg1"]), f.frame("s2c", c["msg2"]),
          f.frame("c2s", c["msg3"]), f.frame("c2s", c["confirmation"]),
          f.frame("s2c", c["acknowledgement"])]
    assert messages(fr, "c2s") == [c["msg1"], c["msg3"], c["confirmation"]]
    cases["ws-xxpsk3-claim-transcript"] = case(
        "ws-xxpsk3-claim-transcript",
        "xxpsk3-browser-claim's handshake over WebSocket: the challenge in the prologue and the MAC",
        fr, {"c2s_messages": [c["msg1"].hex(), c["msg3"].hex(), c["confirmation"].hex()],
             "s2c_messages": [CHAL.hex(), c["msg2"].hex(), c["acknowledgement"].hex()],
             **keys(c)},
        challenge=CHAL.hex(), prologue=(gi.PROLOGUE + CHAL).hex())
    cases["ws-xxpsk3-claim-transcript"]["based_on"] = "noise/xxpsk3-browser-claim"

    f = framer()
    ik1 = IK["outputs"]["msg1"]
    fr = [f.frame("s2c", CHAL), f.frame("c2s", ik1), f.frame("s2c", IK["outputs"]["msg2"])]
    assert messages(fr, "c2s") == [ik1]
    cases["ws-ik-transcript"] = case(
        "ws-ik-transcript",
        "ik-browser-session's handshake over WebSocket: the challenge in the prologue",
        fr, {"c2s_messages": [ik1.hex()],
             "s2c_messages": [CHAL.hex(), IK["outputs"]["msg2"].hex()], **keys(IK["outputs"])},
        challenge=CHAL.hex(), prologue=(gi.PROLOGUE + CHAL).hex())
    cases["ws-ik-transcript"]["based_on"] = "noise/ik-browser-session"

    f = framer()
    fr = [f.frame("s2c", CHAL_OTHER), f.frame("c2s", ik1)]
    cases["ws-challenge-replay-ik"] = case(
        "ws-challenge-replay-ik",
        "an IK first message made under one connection's challenge fails to decrypt on another",
        fr, {"c2s_messages": [ik1.hex()], "s2c_messages": [CHAL_OTHER.hex()],
             "responder": {"noise_handshake_failed": 1, "x25519": 1,
                           "handshake_slots_drawn": 0, "verifier_calls": 0,
                           "sent": [CHAL_OTHER.hex()], "connection_open": True}},
        challenge=CHAL_OTHER.hex(), recorded_under_challenge=CHAL.hex(),
        note="the first message is ws-ik-transcript's; the responder runs es, the one X25519 "
             "before the encrypted static key, whose tag fails because the prologue differs")
    cases["ws-challenge-replay-ik"]["based_on"] = "noise/ik-browser-session"

    f = framer()
    fr = [f.frame("s2c", CHAL_OTHER), f.frame("c2s", MSG1)]
    assert messages(fr, "c2s") == [MSG1] and messages(fr, "s2c") == [CHAL_OTHER]
    cases["ws-challenge-replay"] = case(
        "ws-challenge-replay",
        "a first message MAC'd under one connection's challenge is refused at the MAC on another",
        fr, {"c2s_messages": [MSG1.hex()], "s2c_messages": [CHAL_OTHER.hex()],
             "responder": {"noise_handshake_failed": 1, "noise_handshake_replayed": 0,
                           "x25519": 0, "handshake_slots_drawn": 0, "sent": [CHAL_OTHER.hex()],
                           "connection_open": True}},
        challenge=CHAL_OTHER.hex(), recorded_under_challenge=CHAL.hex(),
        note="the first message is ws-handshake-transcript's, recorded on a connection whose "
             "challenge was recorded_under_challenge; this connection's challenge differs")
    cases["ws-challenge-derivation"] = derivation_case()
    return cases


CHALLENGE_LABEL = b"Tracer over Noise v1 challenge"  # 30 ASCII bytes (reference/23 §13.8)


def derive_nonce(seed: bytes, slot: int, gen: int) -> bytes:
    """reference/23 §13.8: the first 16 bytes of HMAC-SHA-256 keyed by the endpoint seed over the
    label and the id, the slot index and its generation, each u32 LE."""
    ident = slot.to_bytes(4, "little") + gen.to_bytes(4, "little")
    return hmac.new(seed, CHALLENGE_LABEL + ident, hashlib.sha256).digest()[:16]


def derivation_case() -> dict:
    """Known answers for the challenge derivation: one seed across slots and generations, and a
    second seed for the same id."""
    assert len(CHALLENGE_LABEL) == 30
    seeds = [bytes(range(0x90, 0xB0)), bytes(range(0xB0, 0xD0))]
    rows = []
    for seed, slot, gen in [(seeds[0], 0, 1), (seeds[0], 0, 2), (seeds[0], 7, 1),
                            (seeds[0], 0xFFFFFFFF, 0xFFFFFFFF), (seeds[1], 0, 1)]:
        rows.append({"seed": seed.hex(), "slot_decimal": str(slot), "gen_decimal": str(gen),
                     "id": (slot.to_bytes(4, "little") + gen.to_bytes(4, "little")).hex(),
                     "nonce": derive_nonce(seed, slot, gen).hex(),
                     "challenge": bytes([CHALLENGE_TYPE, *derive_nonce(seed, slot, gen)]).hex()})
    assert len({r["nonce"] for r in rows}) == len(rows)
    return {"case": "noise/ws-challenge-derivation", "source": SOURCE,
            "summary": "the challenge nonce derived from the endpoint seed and the connection's id",
            "subprotocol": SUBPROTOCOL, "frames": [],
            "inputs": {"label": CHALLENGE_LABEL.hex(), "label_ascii": CHALLENGE_LABEL.decode()},
            "expected": {"rows": rows}}


def main() -> int:
    check = "--check" in sys.argv[1:]
    bad = 0
    for name, c in build().items():
        path = HERE / name / "ws.json"
        text = json.dumps(c, indent=2) + "\n"
        if check:
            if not path.exists() or path.read_text() != text:
                print(f"differs: {path.relative_to(HERE)}")
                bad = 1
            continue
        path.parent.mkdir(exist_ok=True)
        path.write_text(text)
        print(f"wrote {path.relative_to(HERE)}")
    return bad


if __name__ == "__main__":
    sys.exit(main())
