#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Produce the fixed CWT vector the cwt verifier test and the ESP-IDF example embed (#1995).

An implementation independent of the module's: Python's `cryptography` signs, this file encodes
the CBOR, and the Ed25519-to-X25519 map is RFC 7748 §4.1's, computed here. Ed25519 signatures
are deterministic, so the output is the same on every run. Prints C++ array initialisers.

    python3 cpp/policies/cwt/tests/gen_vector.py
"""

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

P = 2**255 - 19


def head(major, arg):
    if arg < 24:
        return bytes([major << 5 | arg])
    for ai, width in ((24, 1), (25, 2), (26, 4), (27, 8)):
        if arg < 1 << (8 * width):
            return bytes([major << 5 | ai]) + arg.to_bytes(width, "big")
    raise ValueError(arg)


def enc(v):
    if isinstance(v, bool):
        raise TypeError(v)
    if isinstance(v, int):
        return head(0, v) if v >= 0 else head(1, -1 - v)
    if isinstance(v, bytes):
        return head(2, len(v)) + v
    if isinstance(v, str):
        b = v.encode()
        return head(3, len(b)) + b
    if isinstance(v, list):
        return head(4, len(v)) + b"".join(enc(x) for x in v)
    if isinstance(v, dict):
        return head(5, len(v)) + b"".join(enc(k) + enc(x) for k, x in v.items())
    raise TypeError(v)


def raw_public(sk):
    return sk.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)


def ed25519_to_x25519(pk):
    y = int.from_bytes(pk, "little") & ((1 << 255) - 1)
    u = (1 + y) * pow(1 - y, P - 2, P) % P
    return u.to_bytes(32, "little")


def c_array(name, b):
    body = ", ".join(f"0x{x:02x}" for x in b)
    return f"/** @brief {name}. */\ninline constexpr std::array<std::uint8_t, {len(b)}> {name}{{{body}}};"


issuer = Ed25519PrivateKey.from_private_bytes(bytes(range(1, 33)))
device = Ed25519PrivateKey.from_private_bytes(bytes(range(33, 65)))
device_pk = raw_public(device)

protected = enc({1: -8})
claims = enc({1: "owner", 2: "sensor", 4: 2000000000, 8: {1: {1: 1, -1: 6, -2: device_pk}}})
sig = issuer.sign(enc(["Signature1", protected, b"", claims]))
token = head(6, 18) + enc([protected, {}, claims, sig])

print(c_array("kIssuerKey", raw_public(issuer)))
print(c_array("kStaticKey", ed25519_to_x25519(device_pk)))
print(c_array("kToken", token))
