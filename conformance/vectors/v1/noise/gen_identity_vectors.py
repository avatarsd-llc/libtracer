#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Generate the Noise vectors of RFC-0038: XXpsk3, IKpsk2 and IK.

Every Noise byte comes from the third-party `noiseprotocol` library, and every one is derived a
second time by a from-the-text implementation in this file (Noise revision 34, §5 and §9), which
must agree byte for byte before anything is written. The ed25519 -> X25519 map comes from
libsodium (through PyNaCl) and is derived a second time here from RFC 7748 §4.1 and RFC 8032.
The framing around each Noise message (the type byte, the PSK patterns' counter and MAC, the
transport header) is RFC-0038's and is written by this file.

    python3 -m venv venv && venv/bin/pip install noiseprotocol==0.3.1 pynacl==1.6.2
    venv/bin/python -I conformance/vectors/v1/noise/gen_identity_vectors.py          # rewrite
    venv/bin/python -I conformance/vectors/v1/noise/gen_identity_vectors.py --check  # compare

The cases are `noise/<case>/identity.json`, in RFC-0033's transcript shape; the C++ conformance
runner replays every one of them on a build with a Noise crypto backend.
"""
from __future__ import annotations

import hashlib
import hmac
import json
import pathlib
import struct
import sys
import warnings

import nacl.bindings as sodium
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from noise.connection import Keypair, NoiseConnection

HERE = pathlib.Path(__file__).resolve().parent
warnings.filterwarnings("ignore", "One of ephemeral keypairs", UserWarning)  # fixed test keys
SOURCE = "RFC-0038 §6, §7, §8; docs/spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md"
PROLOGUE = b"Tracer over Noise v1"
MAC_LABEL = b"Tracer over Noise v1 first-message MAC"
PSK = bytes(range(0x00, 0x20))  # the fleet PSK (device family)
CLAIM_PSK = bytes(range(0x1F, -1, -1))  # an application-supplied claim PSK (client family)
E_I, E_R = bytes(range(0x20, 0x40)), bytes(range(0x40, 0x60))
E_I2, E_R2 = bytes(range(0xC0, 0xE0)), bytes(range(0xE0, 0x100))  # the rekey's ephemerals
SEED_A, SEED_B = bytes(range(0x60, 0x80)), bytes(range(0x80, 0xA0))  # device ed25519 seeds
BROWSER_S = bytes(range(0xA0, 0xC0))  # a browser's bare X25519 static private key
CRED_A = b"opaque credential of device A"
CRED_B = b"opaque credential of device B, which the library never parses"
GRANT = b"opaque grant held by the browser"
PING, PANG = bytes.fromhex("0100040070696e67"), bytes.fromhex("0100040070616e67")
COUNTER = (1 << 32) | 1  # boot 1, attempt 1, as RFC-0033 Appendix A

PATTERNS = {  # name: (pre-message: responder static known?, messages, type codes, psk)
    "XXpsk3": (False, [["e"], ["e", "ee", "s", "es"], ["s", "se", "psk"]], [0x18, 0x19, 0x1A]),
    "IK": (True, [["e", "es", "s", "ss"], ["e", "ee", "se"]], [0x20, 0x21]),
    "IKpsk2": (True, [["e", "es", "s", "ss"], ["e", "ee", "se", "psk"]], [0x28, 0x29]),
}

P = 2**255 - 19
D = (-121665 * pow(121666, P - 2, P)) % P


# ---- RFC 7748 / RFC 8032: the key map, derived independently of libsodium ----------------------

def x_pub(k: bytes) -> bytes:
    return X25519PrivateKey.from_private_bytes(k).public_key().public_bytes(
        serialization.Encoding.Raw, serialization.PublicFormat.Raw)


def x_dh(k: bytes, p: bytes) -> bytes:
    out = X25519PrivateKey.from_private_bytes(k).exchange(X25519PublicKey.from_public_bytes(p))
    assert out != bytes(32), "an all-zero X25519 result is refused"
    return out


def ed_decode(a: bytes):
    """RFC 8032 §5.1.3. None when decoding fails."""
    n = int.from_bytes(a, "little")
    sign, y = n >> 255, n & ((1 << 255) - 1)
    if y >= P:
        return None
    u, v = (y * y - 1) % P, (D * y * y + 1) % P
    x = (u * pow(v, 3, P) * pow(u * pow(v, 7, P), (P - 5) // 8, P)) % P
    if (v * x * x - u) % P != 0:
        x = x * pow(2, (P - 1) // 4, P) % P
        if (v * x * x - u) % P != 0:
            return None
    if x == 0 and sign:
        return None
    if x & 1 != sign:
        x = P - x
    return x, y


def ed_add(p1, p2):
    (x1, y1), (x2, y2) = p1, p2
    t = D * x1 * x2 * y1 * y2 % P
    return ((x1 * y2 + x2 * y1) * pow(1 + t, P - 2, P) % P,
            (y1 * y2 + x1 * x2) * pow(1 - t, P - 2, P) % P)


L_ORDER = 2**252 + 27742317777372353535851937790883648493


def ed_mul(n: int, pt):
    acc = (0, 1)
    while n:
        if n & 1:
            acc = ed_add(acc, pt)
        pt, n = ed_add(pt, pt), n >> 1
    return acc


def ed_encode(pt) -> bytes:
    x, y = pt
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def to_x25519_pub(a: bytes):
    """RFC-0038 §6.2: decode, refuse outside the prime-order subgroup, u = (1 + y) / (1 - y)."""
    pt = ed_decode(a)
    if pt is None:
        return None
    if ed_mul(8, pt) == (0, 1):  # small order, the neutral element included
        return None
    if ed_mul(L_ORDER, pt) != (0, 1):  # outside the prime-order subgroup: mixed order
        return None
    y = pt[1]
    return ((1 + y) * pow((1 - y) % P, P - 2, P) % P).to_bytes(32, "little")


def to_x25519_priv(seed: bytes) -> bytes:
    h = bytearray(hashlib.sha512(seed).digest()[:32])
    h[0] &= 0xF8
    h[31] &= 0x7F
    h[31] |= 0x40
    return bytes(h)


def device_keys(seed: bytes) -> dict:
    pk, sk64 = sodium.crypto_sign_seed_keypair(seed)
    xs, xp = to_x25519_priv(seed), to_x25519_pub(pk)
    assert xs == sodium.crypto_sign_ed25519_sk_to_curve25519(sk64)
    assert xp == sodium.crypto_sign_ed25519_pk_to_curve25519(pk) == x_pub(xs)
    return {"ed25519_seed": seed, "ed25519_public": pk, "x25519_private": xs, "x25519_public": xp}


def sodium_refuses(a: bytes) -> bool:
    try:
        sodium.crypto_sign_ed25519_pk_to_curve25519(a)
    except Exception:  # noqa: BLE001 (libsodium signals refusal by raising)
        return True
    return False


# ---- Noise, from the text (revision 34 §5, §9) ---------------------------------------------------

def hkdf(ck: bytes, ikm: bytes, n: int) -> list[bytes]:
    tk, out, prev = hmac.new(ck, ikm, hashlib.sha256).digest(), [], b""
    for i in range(1, n + 1):
        prev = hmac.new(tk, prev + bytes([i]), hashlib.sha256).digest()
        out.append(prev)
    return out


def nonce(n: int) -> bytes:
    return b"\0" * 4 + struct.pack("<Q", n)


class Side:
    def __init__(self, name: str, initiator: bool, s: bytes, e: bytes, rs: bytes | None,
                 psk: bytes = PSK, prologue: bytes = PROLOGUE):
        full = f"Noise_{name}_25519_ChaChaPoly_SHA256".encode()
        self.h = full.ljust(32, b"\0") if len(full) <= 32 else hashlib.sha256(full).digest()
        self.ck, self.k, self.n = self.h, None, 0
        self.psk, self.psk_bytes = "psk" in name, psk
        self.init, self.s, self.e, self.rs, self.re = initiator, s, e, rs, None
        self.mix_hash(prologue)
        if PATTERNS[name][0]:
            self.mix_hash(x_pub(s) if not initiator else rs)

    def mix_hash(self, d): self.h = hashlib.sha256(self.h + d).digest()
    def mix_key(self, ikm): self.ck, self.k = hkdf(self.ck, ikm, 2); self.n = 0

    def mix_key_and_hash(self, ikm):
        self.ck, th, self.k = hkdf(self.ck, ikm, 3)
        self.mix_hash(th)
        self.n = 0

    def enc(self, pt):
        if self.k is None:
            self.mix_hash(pt)
            return pt
        ct = ChaCha20Poly1305(self.k).encrypt(nonce(self.n), pt, self.h)
        self.n += 1
        self.mix_hash(ct)
        return ct

    def dec(self, ct):
        if self.k is None:
            self.mix_hash(ct)
            return ct
        pt = ChaCha20Poly1305(self.k).decrypt(nonce(self.n), ct, self.h)
        self.n += 1
        self.mix_hash(ct)
        return pt

    def dh_token(self, t):
        mine = {"ee": (self.e, self.re), "ss": (self.s, self.rs),
                "es": (self.e, self.rs) if self.init else (self.s, self.re),
                "se": (self.s, self.re) if self.init else (self.e, self.rs)}[t]
        self.mix_key(x_dh(*mine))

    def write(self, tokens, payload):
        out = b""
        for t in tokens:
            if t == "e":
                out += x_pub(self.e)
                self.mix_hash(x_pub(self.e))
                if self.psk:
                    self.mix_key(x_pub(self.e))
            elif t == "s":
                out += self.enc(x_pub(self.s))
            elif t == "psk":
                self.mix_key_and_hash(self.psk_bytes)
            else:
                self.dh_token(t)
        return out + self.enc(payload)

    def read(self, tokens, msg):
        for t in tokens:
            if t == "e":
                self.re, msg = msg[:32], msg[32:]
                self.mix_hash(self.re)
                if self.psk:
                    self.mix_key(self.re)
            elif t == "s":
                n = 48 if self.k is not None else 32
                self.rs, msg = self.dec(msg[:n]), msg[n:]
            elif t == "psk":
                self.mix_key_and_hash(self.psk_bytes)
            else:
                self.dh_token(t)
        return self.dec(msg)

    def split(self):
        return hkdf(self.ck, b"", 2)


# ---- noiseprotocol, the third-party derivation --------------------------------------------------

def lib_side(name, initiator, s, e, rs, psk=PSK, prologue=PROLOGUE):
    c = NoiseConnection.from_name(f"Noise_{name}_25519_ChaChaPoly_SHA256".encode())
    c.set_as_initiator() if initiator else c.set_as_responder()
    if "psk" in name:
        c.set_psks(psk=psk)
    c.set_prologue(prologue)
    c.set_keypair_from_private_bytes(Keypair.STATIC, s)
    c.set_keypair_from_private_bytes(Keypair.EPHEMERAL, e)
    if rs is not None:
        c.set_keypair_from_public_bytes(Keypair.REMOTE_STATIC, rs)
    c.start_handshake()
    return c


# ---- RFC-0038 framing ----------------------------------------------------------------------------

def mac_trailer(body: bytes, counter: int, psk: bytes = PSK, challenge: bytes = b"") -> bytes:
    """RFC-0038 §7.2: a PSK pattern's first message ends in the counter and a 16-byte MAC. On the
    WebSocket carrier the MAC input begins with the connection's challenge (Amendment 2)."""
    k = hmac.new(psk, MAC_LABEL, hashlib.sha256).digest()
    c = struct.pack("<Q", counter)
    return c + hmac.new(k, challenge + body + c, hashlib.sha256).digest()[:16]


def seal(key: bytes, phase: int, n: int, pt: bytes) -> bytes:
    return bytes([0x04 | phase]) + struct.pack("<Q", n) + ChaCha20Poly1305(key).encrypt(
        nonce(n), pt, b"")


def handshake(name, i_s, r_s, payloads, counter, e_i=E_I, e_r=E_R, phase=0, psk=PSK,
              challenge=b""):
    """Both derivations of one handshake and its four transport datagrams. Returns the case.

    A non-empty `challenge` is the WebSocket carrier's (RFC-0038 Amendment 2): it follows the
    prologue bytes in the prologue, and begins the first-message MAC's input."""
    pre, msgs, types = PATTERNS[name]
    r_pub = x_pub(r_s)
    prologue = PROLOGUE + challenge
    ours = (Side(name, True, i_s, e_i, r_pub if pre else None, psk, prologue),
            Side(name, False, r_s, e_r, None, psk, prologue))
    lib = (lib_side(name, True, i_s, e_i, r_pub if pre else None, psk, prologue),
           lib_side(name, False, r_s, e_r, None, psk, prologue))
    datagrams = []
    for idx, tokens in enumerate(msgs):
        w = idx % 2  # 0: the initiator writes
        m = ours[w].write(tokens, payloads[idx])
        assert bytes(lib[w].write_message(payloads[idx])) == m, (name, idx, "write")
        assert ours[1 - w].read(tokens, m) == payloads[idx]
        assert bytes(lib[1 - w].read_message(m)) == payloads[idx], (name, idx, "read")
        d = bytes([types[idx]]) + m
        if idx == 0 and "psk" in name:
            d += mac_trailer(d, counter, psk, challenge)
        datagrams.append(d)
    assert ours[0].h == ours[1].h == bytes(lib[0].get_handshake_hash())
    k1, k2 = ours[0].split()
    assert (k1, k2) == tuple(ours[1].split())
    assert lib[0].noise_protocol.cipher_state_encrypt.k == k1
    assert lib[0].noise_protocol.cipher_state_decrypt.k == k2
    t = [seal(k1, phase, 0, b""), seal(k1, phase, 1, PING), seal(k2, phase, 0, b""),
         seal(k2, phase, 1, PANG)]
    for key, d, pt in ((k1, t[0], b""), (k1, t[1], PING), (k2, t[2], b""), (k2, t[3], PANG)):
        c = lib[1].noise_protocol.cipher_state_decrypt if key == k1 else \
            lib[0].noise_protocol.cipher_state_decrypt
        c.set_nonce(struct.unpack("<Q", d[1:9])[0])
        assert c.decrypt_with_ad(b"", d[9:]) == pt
    outputs = {f"msg{i + 1}": d for i, d in enumerate(datagrams)}
    outputs.update({f"msg{i + 1}_bytes_decimal": str(len(d)) for i, d in enumerate(datagrams)})
    outputs.update({"handshake_hash": ours[0].h, "k_i2r": k1, "k_r2i": k2,
                    "confirmation": t[0], "datagram_i2r": t[1], "acknowledgement": t[2],
                    "datagram_r2i": t[3]})
    inputs = {"prologue": prologue, "initiator_static_private": i_s,
              "responder_static_private": r_s, "initiator_ephemeral_private": e_i,
              "responder_ephemeral_private": e_r}
    if "psk" in name:
        inputs.update({"psk": psk, "mac_label": MAC_LABEL, "msg1_counter_decimal": str(counter)})
    inputs.update({f"msg{i + 1}_payload": p for i, p in enumerate(payloads)})
    inputs.update({"frame_i2r": PING, "frame_r2i": PANG, "transport_phase_decimal": str(phase)})
    derived = {"initiator_static_public": x_pub(i_s), "responder_static_public": r_pub,
               "initiator_ephemeral_public": x_pub(e_i), "responder_ephemeral_public": x_pub(e_r)}
    return {"protocol_name": f"Noise_{name}_25519_ChaChaPoly_SHA256", "inputs": inputs,
            "derived": derived, "outputs": outputs}


def mac_case(name: str, d: bytes, mark: int, psk: bytes = PSK) -> list[dict]:
    """RFC-0038 §7.2 responder steps 1-4 on one first message and its mutations.

    Each mutation must stop at the MAC or the counter with no X25519 operation; the good message
    must pass both and then open under noiseprotocol (checked by the caller's handshake)."""
    fixed = {0x18: 73, 0x28: 122}[d[0]]

    def judge(dg: bytes, psk: bytes, mark_: int):
        dh_calls = 0  # nothing below may run a Diffie-Hellman; the counter proves it stays 0
        if dg[0] not in (0x18, 0x28) or not fixed <= len(dg) <= fixed + 512:
            return "malformed_rx", dh_calls
        body, ctr, mac = dg[:-24], dg[-24:-16], dg[-16:]
        k = hmac.new(psk, MAC_LABEL, hashlib.sha256).digest()
        if not hmac.compare_digest(hmac.new(k, body + ctr, hashlib.sha256).digest()[:16], mac):
            return "noise_handshake_failed", dh_calls
        if struct.unpack("<Q", ctr)[0] <= mark_:
            return "noise_handshake_replayed", dh_calls
        return "accept", dh_calls

    def flip(i):
        b = bytearray(d)
        b[i] ^= 0x01
        return bytes(b)

    variants = [
        ("good", d, psk, mark, "accept"),
        ("mac-bit-flipped", flip(len(d) - 1), psk, mark, "noise_handshake_failed"),
        ("counter-byte-flipped", flip(len(d) - 24), psk, mark, "noise_handshake_failed"),
        ("ephemeral-byte-flipped", flip(1), psk, mark, "noise_handshake_failed"),
        ("type-byte-changed", bytes([d[0] ^ 0x08]) + d[1:], psk, mark, "malformed_rx"),
        ("wrong-psk", d, bytes([0xEE]) * 32, mark, "noise_handshake_failed"),
        ("counter-equals-mark", d, psk, struct.unpack("<Q", d[-24:-16])[0],
         "noise_handshake_replayed"),
    ]
    out = []
    for label, dg, psk, mark_, want in variants:
        got, dh_calls = judge(dg, psk, mark_)
        assert (got, dh_calls) == (want, 0), (name, label, got)
        out.append({"variant": f"{name}/{label}", "datagram": dg, "responder_psk": psk,
                    "responder_mark_decimal": str(mark_), "expected": want,
                    "x25519_operations_before_verdict_decimal": "0"})
    return out


def hexed(v):
    if isinstance(v, dict):
        return {k: hexed(x) for k, x in v.items()}
    if isinstance(v, list):
        return [hexed(x) for x in v]
    return v.hex() if isinstance(v, (bytes, bytearray)) else v


def cases() -> dict[str, dict]:
    a, b = device_keys(SEED_A), device_keys(SEED_B)
    neg_b = bytearray(b["ed25519_public"])
    neg_b[31] ^= 0x80  # -B: the same y, the other x
    refused = {
        "neutral_element_y_1": bytes([1]) + bytes(31),
        "order_2_y_minus_1": (P - 1).to_bytes(32, "little"),
        "non_canonical_y_equals_p": P.to_bytes(32, "little"),
        "x_zero_with_sign_bit": (bytes([1]) + bytes(30) + b"\x80"),
        # device B's point plus the point of order 2, (0, -1): decodes, is not small order,
        # and lies outside the prime-order subgroup
        "mixed_order_b_plus_order_2": ed_encode(ed_add(ed_decode(b["ed25519_public"]), (0, P - 1))),
    }
    for k, v in refused.items():
        assert to_x25519_pub(v) is None, k
        assert sodium_refuses(v), f"libsodium accepts {k}"
    assert to_x25519_pub(bytes(neg_b)) == b["x25519_public"]
    keys = {"device_a": a, "device_b": b,
            "negated_device_b": {"ed25519_public": bytes(neg_b),
                                 "x25519_public": to_x25519_pub(bytes(neg_b))},
            "refused": refused,
            "browser": {"x25519_private": BROWSER_S, "x25519_public": x_pub(BROWSER_S)}}
    xa, xb = a["x25519_private"], b["x25519_private"]
    out = {"ed25519-to-x25519": {"keys": keys}}
    # Device to device, first contact: XXpsk3. msg2 flags 02 (phase 0, fresh), msg3 flags 01 (fresh).
    out["xxpsk3-first-contact"] = handshake(
        "XXpsk3", xa, xb, [b"", b"\x02" + CRED_B, b"\x01" + CRED_A], COUNTER)
    # Device to device, link-up when A already holds B's static key: IKpsk2, B sends no credential.
    out["ikpsk2-link-up"] = handshake("IKpsk2", xa, xb, [b"\x01" + CRED_A, b"\x02"], COUNTER + 1)
    # The rekey of that session: IKpsk2, no credentials, fresh clear, key phase 1.
    out["ikpsk2-rekey"] = handshake("IKpsk2", xa, xb, [b"\x00", b"\x01"], COUNTER + 2,
                                    E_I2, E_R2, phase=1)
    # A browser's claim: XXpsk3 under an application-supplied PSK; the device presents its
    # credential, the tab has none yet.
    out["xxpsk3-browser-claim"] = handshake(
        "XXpsk3", BROWSER_S, xb, [b"", b"\x02" + CRED_B, b"\x01"], COUNTER, psk=CLAIM_PSK)
    # The browser's later session: IK, the tab presents its grant.
    out["ik-browser-session"] = handshake("IK", BROWSER_S, xb, [b"\x01" + GRANT, b"\x02"], 0)
    mark = COUNTER - 1  # the responder's mark before each good first message
    out["psk-first-message-mac"] = {
        "label": MAC_LABEL,
        "k_mac": hmac.new(PSK, MAC_LABEL, hashlib.sha256).digest(),
        "k_mac_claim": hmac.new(CLAIM_PSK, MAC_LABEL, hashlib.sha256).digest(),
        "checks": mac_case("xxpsk3", bytes.fromhex(hexed(out["xxpsk3-first-contact"])["outputs"]["msg1"]), mark)
        + mac_case("ikpsk2", bytes.fromhex(hexed(out["ikpsk2-link-up"])["outputs"]["msg1"]), mark + 1)
        + mac_case("xxpsk3-claim",
                   bytes.fromhex(hexed(out["xxpsk3-browser-claim"])["outputs"]["msg1"]), mark,
                   CLAIM_PSK),
    }
    return {k: {"case": f"noise/{k}", "source": SOURCE, **hexed(v)} for k, v in out.items()}


def main(argv: list[str]) -> int:
    check, bad = "--check" in argv, 0
    for name, case in cases().items():
        path = HERE / name / "identity.json"
        text = json.dumps(case, indent=2) + "\n"
        if check:
            if not path.exists() or path.read_text() != text:
                print(f"differs: {path.relative_to(HERE)}")
                bad = 1
        else:
            path.parent.mkdir(exist_ok=True)
            path.write_text(text)
            print(f"wrote {path.relative_to(HERE)}")
    return bad


if __name__ == "__main__":
    sys.exit(main(sys.argv))
