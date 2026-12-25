<!--
SPDX-License-Identifier: CC-BY-4.0
SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
-->

# RFC 0038 — An opaque credential in `:identity`, and Tracer over Noise on the node's ed25519 key: XX and IK for browsers, XXpsk3 and IKpsk2 between devices, NNpsk0 deleted

<!-- status: accepted -->

| Field | Value |
| ---- | ---- |
| **RFC** | 0038 |
| **Title** | An opaque credential in `:identity`, and Tracer over Noise on the node's ed25519 key: XX and IK for browsers, XXpsk3 and IKpsk2 between devices, NNpsk0 deleted |
| **Status** | **accepted** (2026-12-25; proposed the same day). The maintainer ruled every question of the draft's §16 as recommended, with the specifics §16 now records (the acceptance ruling, maintainer ruling 2026-12-25, on [#3337](https://github.com/avatarsd-llc/libtracer/pull/3337)). The comment window was waived by default and not invoked. Appendix B is informative and goes to the downstream party separately; acceptance does not wait for it. The normative pages change in slice S1 (§13.1). |
| **Author(s)** | AvatarSD (maintainer) |
| **Created** | 2026-12-25 |
| **Comment window** | Waived by default while the project is solo-maintained ([GOVERNANCE.md](../../../.github/GOVERNANCE.md) §"Errata, amendments, and the comment window"). `docs/implementations.md` lists no registered implementation, so the revert trigger has not fired. Not invoked (§16 Q15). |
| **Instrument** | **Amendment.** It adds an optional member to the `:identity` record of [reference/05](../../reference/05-protocol-tlvs.md), replaces the handshake of the Noise link binding of [reference/23](../../reference/23-noise-link-binding.md), and adds one `:stats.link.<child>` noun. Each is a normative annex of v1 §3. It deletes NNpsk0, so it moves wire bytes: §12. |
| **Tracking issue** | [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993). The NNpsk0 replacement is the maintainer ruling of 2026-12-25 recorded on #1993 and in #3336's body; its implementation is [#3336](https://github.com/avatarsd-llc/libtracer/issues/3336). |
| **Target spec version** | v1 itself. `docs/spec/v1.md` still reads "(DRAFT)". |
| **Amends** | [RFC-0011](0011-node-identity-facet.md): the `:identity` record gains an optional third member (§5). [RFC-0033](0033-noise-nnpsk0-datagram-link-binding.md): this is its **Amendment 3**, which deletes NNpsk0 and puts XXpsk3 and IKpsk2 in its place (§7, §11), and carries §7 and Amendment 2 A2.11 (the identity patterns). [ADR-0086](../../adr/0086-identity-is-app-level-key-plus-opaque-credential-anchored-names-are-a-policy.md) Decision 8's pattern list (§11.4). |
| **Builds on** | [ADR-0018](../../adr/0018-access-control-authorization-pluggable-subject-token.md) (the subject seam), [ADR-0045](../../adr/0045-in-graph-authentication-per-hop-ed25519-tofu-noise.md) Decisions 3–5, [ADR-0082](../../adr/0082-auth-subject-and-peer-named-are-decoupled-claims-default-stays-false.md) (a subject is not an address), ADR-0086 Decisions 1–9, RFC-0033 and its Amendments 1 and 2. |
| **Unblocks** | [#1994](https://github.com/avatarsd-llc/libtracer/issues/1994) (the verifier seam consumes §6.9 and §6.10), [#1995](https://github.com/avatarsd-llc/libtracer/issues/1995) (the envelope verifier policy module; Appendix B proposes its credential format), [#1996](https://github.com/avatarsd-llc/libtracer/issues/1996), [#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)'s identity half, [#2297](https://github.com/avatarsd-llc/libtracer/issues/2297) (the browser client) and [#3336](https://github.com/avatarsd-llc/libtracer/issues/3336). |

> **Numbering note.** Numbering gaps and why they are not reused are recorded in the
> [ADR and RFC index](../../adr-rfc-index.md#numbering-gaps).

---

## 1. Summary

ADR-0086 ruled that the node key is the only identity the protocol knows, that one optional opaque
credential may ride beside it, and that a Noise link carrying identity uses XX or IK over that key.
It left the wire part to one RFC before the v1.0 freeze (Decision 9). The device-family ruling of 2026-12-25 then
moved device-to-device links onto the same key: XXpsk3 for first contact, IKpsk2 for link-up and
rekey, the credential in the handshake, and NNpsk0 deleted outright. This RFC is both.

1. **The credential member.** The `:identity` record gains an optional third member, `NAME "cred"`
   and a `VALUE` of 1 to 512 opaque bytes. The library stores and serves it and never parses it. A
   record without it is today's record, byte for byte (§5).
2. **The key.** The Noise static key of a node is its `:identity` ed25519 key in X25519 form, pinned
   byte for byte: RFC 7748 §4.1's map for the public key, the clamped first half of SHA-512 of the
   seed for the scalar. §6.3 records why one key may both sign and do Diffie-Hellman.
3. **Four patterns, two families.**
   - **Browsers** hold no fleet PSK: `XX` for a first contact (a claim), `IK` afterwards.
   - **Devices** prove fleet membership with the PSK and identity with the key: `XXpsk3` for a first
     contact, `IKpsk2` for every link-up and every rekey.
   - A rekey always uses its family's IK pattern. NNpsk0 is deleted, its type codes retired.
4. **The credential in the handshake.** It is the rest of each static-bearing payload, after the
   flags byte: no length field, and nothing when absent (§6.5).
5. **The PSK still gates the Diffie-Hellman.** A device pattern's first message ends in the
   initiator counter and a 16-byte MAC keyed from the PSK. The responder checks both before any
   public-key work, so the property RFC-0033 built NNpsk0 for survives its deletion (§7.2).
6. **The library surface is three things**: the opaque credential in the handshake payload,
   `verify(static_key, credential) → subject | refusal` at each handshake, and
   `revoke(static_key)`, which the policy calls to end every session bound to a key at once, with no
   timer (§6.9, §6.10). The subject is never sent, is not `peer_named`, and is never an addressing
   fact. Anchor sets, grants, peer lists and out-of-band checks are the policy's or the
   application's, never core's (the out-of-band ruling).
7. **Learning a peer's key for IK.** The application hands the link the peer's static key. Where it
   got it (a first contact, a credential, provisioning) is its own business. No automatic downgrade
   to XX (§7.6).
8. **Carriers.** Device patterns on UDP and WebSocket. Browser patterns on WebSocket only (§6.1).
9. **Vectors.** Seven cases, generated offline by `noiseprotocol` and libsodium and derived a second
   time from the Noise text, with the generator recorded (Appendix A).

The core stays crypto-free. The binding is the `security_noise` module's, and the credential's
meaning is a verifier policy's, in an integration module. Appendix B proposes a signed-envelope
credential format and its sequence rules, for downstream confirmation. It is not normative.

## 2. Motivation

### 2.1 What is missing

- **A browser cannot hold a fleet PSK.** A PSK shipped to a browser tab is a PSK published. RFC-0033
  Amendment 2 carries Noise to a browser over a WebSocket, through an intermediary it does not
  trust, but PSK-only (reference/23 §13.11).
- **NNpsk0 proves the fleet, not the device.** Every holder of the PSK is every other. A device that
  is lost leaks the fleet, and the receiver's ACL cannot tell two devices apart (reference/23 §10:
  the subject is fixed per link). The device-family ruling gives devices their own identity on the same key that
  `:identity` already serves.
- **A key alone does not say whose device this is.** Trust on first use answers "same key as last
  time", not "the key my deployment vouches for". ADR-0086 answers that with an opaque credential
  and a verifier policy, and no wire carries the credential yet.
- **Interop needs the binding fixed** (ADR-0086 Considered options, "Noise left to the
  implementation"), and **the freeze**: a member added to `:identity` after v1.0 would break
  readers. An empty optional member costs nothing now.

### 2.2 The shape one consumer asked for

A downstream consumer (a board family on ESP32-C6) gave this on #1993 and #2296. It is input, not a
ruling; the device-family ruling settled the device side.

- **XX for a first contact and claim.** The client does not know the device's key and checks it
  against the device's credential chain and an out-of-band code, then stores it.
- **IK for every later session.** One round trip, the client's identity hidden from the path.
- **One ed25519 family.** No second key pair.
- **An opaque credential**: one signed envelope `{type, target, seq, hash, sig}`, for a device
  credential chained to an offline root, a client grant signed by the owner, and revocation. Roots
  are the application's. The library part is the bytes and the verifier seam (#1994); envelope
  verification is the envelope verifier policy module (#1995).
- **A browser tab generates its own key**, approved by the owner out of band. No PAKE for now.
- **Traffic**: small control frames, occasional arrays of a few KiB.

### 2.3 Why the credential stays opaque

ADR-0086 Decision 2 rules it, and the consumer's unsettled owner model confirms it. A format change
in the policy never touches the wire, the core or a conformance vector, and a build without a policy
links no verifier.

## 3. The rulings and inputs this document encodes

**ADR-0086** (accepted 2026-10-07, amended 2026-10-10): identity is app level (Decision 1); one
optional opaque credential in `:identity` and in the handshake payload (2); a verifier policy maps
key and credential to a subject, trust on first use by default, crypto in an integration module
(3); rights stay in the receiver's ACL (4); nothing expires (6); XX or IK over the ed25519 key in
X25519 form (8); one RFC before the freeze (9).

**RFC-0033** (accepted 2026-10-10) and **Amendment 2** (2026-11-10): the identity patterns reuse the
framing with their own type codes (§7); PSK modifiers as options, with a binding-level MAC noted as
the only pre-DH gate for a static-key pattern (§15 Q5); on the WebSocket carrier, an identity
pattern supplies its own admission order, slot-draw point, pre-proof bound and counter scope
(reference/23 §13.11).

**The device-family ruling** (maintainer ruling 2026-12-25, on #1993 and #3336):

1. Device to device uses **IKpsk2 for link-up and rekey**, and **XXpsk3 for first contact**. The PSK
   proves fleet membership at first contact too.
2. The static key is the device's ed25519 identity in X25519 form.
3. The credential rides in the handshake payload.
4. **NNpsk0 is deleted outright**, with no shim.
5. A browser's claim stays XX then IK, with no PSK in a browser.
6. The RFC-0033 amendment is written with #1993, with vectors in RFC-0033's format, generated
   reproducibly offline by a reference Noise implementation, the generator recorded; it covers rekey,
   how a device learns a peer's key for IK, and where the credential goes in each message.

**The out-of-band ruling** (maintainer ruling 2026-12-25, on #1993): out-of-band verification at
claim time (a code or key on the
device label, a QR code, owner approval in an app) is purely the application's concern. The library
carries the opaque credential, hands the peer's static key and credential to the verifier seam, and
does nothing else. No label, QR, pairing-code or out-of-band field, type or state appears in the
library or in this RFC's normative text.

**Downstream input on #1994** (input, not a ruling): the policy holds a small, updatable set of trust
anchors (co-owners, an offline recovery key, an enrolled cloud node), changed at run time by signed
envelopes; its peer list is keyed by static key and revocable; and revoking a key, or removing an
anchor a peer's grant depended on, must end that peer's live sessions and refuse its next handshake.
The proposed seam is `verify(static_key, credential)` plus `revoke(static_key)`. The anchor set and
the peer list are the envelope verifier policy module's own state (#1995), from its own source.

**Issue #1993's acceptance criteria**: the map pinned, the key-separation argument, the ADR-0082
sentence, the vectors, the normative pages and the Breaking surface.

**Standing constraints** (`CLAUDE.md` §Design rules): no timers or clock reads; no library-internal
buffers; the receiver pays; compile-time policy by default; complexity lowered by deleting branches;
clean breaks. §10 checks each one.

## 4. Vocabulary

[CONTEXT.md](../../../CONTEXT.md) is at its line cap. At acceptance the existing **Node identity
(`:identity`)** line gains "and an optional opaque credential" (§11.3). The rest is defined here and
on reference/23 §Terms.

- **Credential.** The optional opaque byte string a node presents beside its key: in `:identity`, in
  a static-bearing handshake payload, or both (ADR-0086 §Terms). _Avoid_: "certificate".
- **Verifier policy.** The compile-time module behind the subject seam that maps a remote static key
  and a credential to a subject token, or refuses (ADR-0086 Decision 3; #1994).
- **Static key.** A node's `:identity` ed25519 key in X25519 form (§6.2), or the key a browser
  generated.
- **Family.** The browser family (XX, IK) has no PSK. The device family (XXpsk3, IKpsk2) has one.
  Each family has a **first-contact pattern** (XX, XXpsk3) and an **IK pattern** (IK, IKpsk2).
- **First-message MAC.** The 16-byte PSK-keyed MAC that ends a device-family first message (§7.2).
- **Claim.** A first contact after which the initiator's application decides to keep the
  responder's key for IK. How it decides is the application's. Not wire, not library state.
- **Revoke.** `revoke(static_key)`: the policy's call into the binding that ends every session bound
  to a static key (§6.10).

## 5. Part A: the credential member of `:identity`

**Normative**, at acceptance in [reference/05](../../reference/05-protocol-tlvs.md) §The
node-identity record.

### 5.1 The record

```
SETTINGS (PL=1) {
  NAME "kind"  VALUE <u8>          ; required, FIRST
  NAME "key"   VALUE <key bytes>   ; required, SECOND
  NAME "cred"  VALUE <1..512 B>    ; optional, THIRD when present: the opaque credential
  ...                              ; optional future members; readers MUST ignore unknown NAMEs
}
```

The ed25519 record with a credential of `L` bytes is `72 + L` bytes:

```
0B 40 <u16 LE 68+L>                        SETTINGS: type=0x0B opt=0x40(PL=1)
  02 00 04 00 6B 69 6E 64                  NAME "kind"                    (8 bytes)
  01 00 01 00 01                           VALUE u8 = 0x01 (ed25519)      (5 bytes)
  02 00 03 00 6B 65 79                     NAME "key"                     (7 bytes)
  01 00 20 00 <32 raw pubkey bytes>        VALUE = ed25519 public key    (36 bytes)
  02 00 04 00 63 72 65 64                  NAME "cred"                    (8 bytes)
  01 00 <u16 LE L> <L credential bytes>    VALUE = credential             (4 + L bytes)
```

`60 + 8 + 4 + L`. At the largest credential the record is 584 bytes, inside a 4-byte header's `u16`
length. A record without the member is RFC-0011's 60-byte record, unchanged.

### 5.2 Rules

- **Opaque.** The library MUST NOT parse, verify or interpret the credential. It stores the bytes,
  serves them, and hands them to the verifier policy (§6.9).
- **Size and form.** A credential is 1 to 512 bytes. Absence is absence: a `cred` member of length 0,
  one above 512 bytes, or one that is not the third member is a malformed record, refused with
  `ERROR{tr::schema::type_mismatch}` at install time on the serving side and on decode at the reader,
  as RFC-0011's other malformations are (§16 Q4).
- **Who writes it.** The application, through the host API that installs the record (today
  `graph_t::set_identity`, which gains a credential argument). No frame writes `:identity`. A policy
  that enrols by an ordinary write to an ACL-gated vertex (ADR-0086 Decision 5) has the application
  install the result.
- **How it is read.** As today: `read <vertex>:identity` returns the whole record, above the READ
  gate, the same bytes at every vertex and on every transport. `:identity.cred` answers
  `SCHEMA_NOT_FOUND` caller-independently, as every member spelling does.
- **It is public.** The member is disclosed to every party that can reach the node, before any grant.
  A node that wants to show its credential only to authenticated peers leaves it out of the record and
  presents it in the handshake only (§6.5), where every pattern encrypts it.
- **One credential per node.** A node that serves a `cred` member and presents a credential in a
  handshake MUST present the same bytes in both. Either may be absent (§16 Q5).
- **A key change is a new record.** The credential is about the key beside it. The library does not
  check that they agree; the policy will refuse a credential that names another key.

## 6. Part B: the patterns, the key, the payloads and the subject

**Normative**, at acceptance in [reference/23](../../reference/23-noise-link-binding.md), which this
section and §7 rewrite (§11.1). "Noise" is *The Noise Protocol Framework*, revision 34. Byte strings
are hex, integers little-endian.

### 6.1 Scope and carriers

| family | patterns | carriers | who |
| ---- | ---- | ---- | ---- |
| device | XXpsk3 (first contact), IKpsk2 (link-up, rekey) | UDP (§1–§12 of reference/23) and WebSocket (§13) | two devices; a device and a host tool that holds the fleet PSK; a device dialing out to a relay |
| browser | XX (first contact), IK (later sessions, rekey) | WebSocket only | a browser tab, or any client that must not hold the PSK |

- Every clause of reference/23 §1–§13 holds unless this RFC says otherwise: the transport types
  `0x04` and `0x05`, the nonce and replay window (§5), the key phase (§6), the `now` rule (§7), the
  slots drawn from the link's own source (§8), silent failure (§9), the reports and session
  boundaries (§10, §13.6), the WebSocket framing (§13.2–§13.4).
- The browser family over UDP is not conforming: no client needs it, and it would need its own replay
  counter and amplification rule (§16 Q1).
- **Configuration, not negotiation.** Which family a link uses, and whether a responder accepts it,
  is configuration on each side. A responder MAY accept both patterns of a family, and on a WebSocket
  endpoint both families, on one endpoint: the datagram type picks the pattern and the initiator
  chooses (§7.6). A handshake datagram of a pattern the responder does not accept is counted in
  `malformed_rx`. Nothing is retried in another pattern. The subprotocol stays `tracer-noise-v1`.

### 6.2 The key: ed25519 in its X25519 form

**A node's static key is its `:identity` key.** A node that serves an ed25519 `:identity` record
(kind `0x01`) MUST use that key, in the X25519 form below, as its Noise static key pair. A node that
does not serve the record still uses an ed25519 key in that form. There is no second key pair. A
browser's static key is the key the tab generates, and MAY be a bare X25519 key pair.

**Public key.** From the 32-byte ed25519 public key `A` (RFC 8032 §5.1.2):

1. Decode `A` per RFC 8032 §5.1.3 into `(x, y)`. Decoding fails, and the key MUST be refused, when
   the encoded `y` is at or above `p = 2^255 − 19`, when no `x` exists, or when `x = 0` and the sign
   bit is 1.
2. Refuse the point if it has small order (`[8](x, y)` is the neutral element). This refuses the
   neutral element itself and `y = −1`, so step 4 never divides by zero.
3. Refuse the point unless it lies in the prime-order subgroup: `[L](x, y)` MUST be the neutral
   element, where `L = 2^252 + 27742317777372353535851937790883648493` is the group order (RFC 8032
   §5.1). This refuses every mixed-order point (a prime-order key plus a small-order component),
   which libsodium also refuses, so two implementations agree on which keys are valid. X25519's clamp
   would clear the cofactor anyway; the check is for agreement and testability.
4. `u = (1 + y) · (1 − y)^(−1) mod p` (RFC 7748 §4.1).
5. The X25519 public key is `u`, fully reduced, as 32 bytes little-endian (RFC 7748 §5).

**Private key.** From the 32-byte ed25519 seed `k` (RFC 8032 §5.1.5):

1. `H = SHA-512(k)`.
2. The X25519 private key is `H[0..31]` with `H[0] &= 0xF8`, `H[31] &= 0x7F`, `H[31] |= 0x40`: the
   ed25519 secret scalar before reduction. X25519 clamps the same way (RFC 7748 §5), so the clamp is
   idempotent; it is pinned so that a stored key is canonical.
3. `X25519(sk, 9)` MUST equal the public key from `A`. An implementation SHOULD check it once, when
   the key is installed.

This is libsodium's `crypto_sign_ed25519_pk_to_curve25519` and
`crypto_sign_ed25519_sk_to_curve25519`.
The `ed25519-to-x25519` vector pins both (Appendix A).

**Caveats.**

- **The sign of `x` is lost.** `A` and `−A` map to one `u` (the vector shows it). Whoever holds one
  private key holds the other's, so nobody gains, but an X25519 key does not name one ed25519 key.
  Comparisons are therefore made in X25519 form: a policy that holds an ed25519 key (from
  `:identity`, an application source or a credential) maps it with this section and compares the result with
  the handshake's remote static key. It never maps the other way.
- **The seed must be reachable.** A key held in a secure element that offers only ed25519 signing
  cannot be used. A host that keeps the key opaque performs the X25519 operations with the derived
  scalar behind its crypto seam, so the library holds no static secret (§10.2).
- **A receiver cannot see the ed25519 origin** of a remote static key. reference/23 §2's all-zero rule
  applies to every Diffie-Hellman (`ee`, `es`, `se`, `ss`), so a low-order static key aborts the
  handshake.

### 6.3 One key for signing and Diffie-Hellman: the key-separation argument

ADR-0086 Decision 8, the device-family ruling and the downstream input all want one key. #1993 asks that the RFC
record why that is safe, or carry a second key. It records why.

- **The uses touch different secrets.** Ed25519 signing uses the scalar `s` and the nonce prefix
  `H[32..63]`. X25519 uses `s` only, so Diffie-Hellman never exposes the value that keeps signature
  nonces secret.
- **Outputs are hashed before use.** Every Diffie-Hellman result goes into Noise's HKDF, and a peer
  sees only ciphertext under keys derived from it. A peer that picks the other point obtains no raw
  `[s]P`, the oracle an attack on a shared scalar would want.
- **A proof exists for this pairing.** Erik Thormarker, *On using the same key pair for Ed25519 and
  an X25519 based KEM* (IACR Cryptology ePrint Archive, report 2021/509), proves "the joint security
  in the ROM of an X25519 based KEM with an HKDF-Extract-like KDF construction and Ed25519", with no
  assumption of domain separation between the two systems' random-oracle use. It extends Degabriele,
  Lehmann, Paterson, Smart and Strefler's result for a generic elliptic-curve Schnorr signature and an
  ECDH-based KEM. A Noise static-key exchange is close to that KEM: the peer supplies a point, and the
  result goes through HKDF and only keys an AEAD. It is not the paper's exact construction, so the
  claim here is that the proof covers the closest analysed case, not this binding verbatim.
  (Citation checked against the paper's ePrint page, 2026-12-25.)
- **Related deployed practice, in the other direction.** Signal's XEdDSA signs with an X25519 key
  pair (with a randomized nonce), so it shows one key serving both uses at scale, but it is not the
  construction here: an ed25519 key with deterministic nonces, used for Diffie-Hellman.
- **Where the proof stops.** The paper analyses a KEM: the static key meets a fresh ephemeral point.
  XX's `es` and `se` and IK's `es` and `se` have that shape. IK's static-static `ss` does not, and is
  covered only by analogy with it.
- **What it costs.** The proof holds in the random-oracle model, and a future weakness of either
  use reaches both. A second static key, signed by the ed25519 key, would avoid that for 32 B of key
  and 64 B of signature in the record and in every first contact. §14 records why it is not proposed
  (§16 Q2).

### 6.4 Patterns, protocol names, prologue and primitives

```
XX / XXpsk3:                          IK / IKpsk2:
  -> e                                  <- s
  <- e, ee, s, es                       ...
  -> s, se            (XXpsk3: , psk)   -> e, es, s, ss
                                        <- e, ee, se       (IKpsk2: , psk)
```

- **Protocol names**: `Noise_XX_25519_ChaChaPoly_SHA256`, `Noise_IK_25519_ChaChaPoly_SHA256` (32
  bytes, so the initial `h` is the name padded with zeros), `Noise_XXpsk3_25519_ChaChaPoly_SHA256`
  and `Noise_IKpsk2_25519_ChaChaPoly_SHA256` (36 bytes, so the initial `h` is their SHA-256), Noise
  §5.2. In the PSK patterns every `e` also calls `MixKey(e.pub)` (Noise §9).
- **Prologue**: reference/23 §2's 20 bytes, `Tracer over Noise v1`, for all four. The protocol name
  separates the patterns; a future binding version changes the prologue for all of them.
- **IK's pre-message**: both sides `MixHash` the responder's static key after the prologue (Noise
  §7). The initiator obtains it as §7.6 says.
- **The PSK** (device family): reference/23 §2's rules stand unchanged: 32 bytes from the
  application, by reference, never in a frame, record or read.
- **Primitives, ephemeral keys, constant time, the all-zero rule**: reference/23 §2, for every
  Diffie-Hellman of the pattern.
- **No application data in a handshake message** (reference/23 §2, §12.5). The confirmation, not the
  handshake, carries the first frame.

### 6.5 Datagram types, layouts and where the credential goes

One handshake message travels as one datagram behind reference/23 §3's type byte. `L` is the length of
the credential the message carries (0 when none). An encrypted payload of `n` bytes costs `n + 16`.
`T` is the device family's 24-byte trailer: the counter and the first-message MAC (§7.2).

| type | message | layout after the type byte | credential | size |
| ---- | ---- | ---- | ---- | ---- |
| `0x10` | XX first (`-> e`) | `e.pub` (32) ‖ empty payload in clear | none | **33** |
| `0x11` | XX second (`<- e, ee, s, es`) | `e.pub` (32) ‖ enc `s` (48) ‖ enc(flags ‖ cred) | the responder's | **98 + L** |
| `0x12` | XX third (`-> s, se`) | enc `s` (48) ‖ enc(flags ‖ cred) | the initiator's | **66 + L** |
| `0x18` | XXpsk3 first | `e.pub` (32) ‖ enc(empty) (16) ‖ `T` (24) | none | **73** |
| `0x19` | XXpsk3 second | as `0x11` | the responder's | **98 + L** |
| `0x1A` | XXpsk3 third (`-> s, se, psk`) | as `0x12` | the initiator's | **66 + L** |
| `0x20` | IK first (`-> e, es, s, ss`) | `e.pub` (32) ‖ enc `s` (48) ‖ enc(flags ‖ cred) | the initiator's | **98 + L** |
| `0x21` | IK second (`<- e, ee, se`) | `e.pub` (32) ‖ enc(flags ‖ cred) | the responder's, optional | **50 + L** |
| `0x28` | IKpsk2 first | as `0x20`, then `T` (24) | the initiator's | **122 + L** |
| `0x29` | IKpsk2 second (`<- e, ee, se, psk`) | as `0x21` | the responder's, optional | **50 + L** |

- `0x01` and `0x02`, NNpsk0's, are **retired**: reserved, and never reissued, so a stale NNpsk0 peer
  fails at the type check instead of half-working. Every other unlisted value stays reserved.
- **Payloads.** Every payload except a first-contact first message's is one **flags byte**, then the
  credential, which is the rest of the payload: `payload[1..]`, with no length field. A first-contact
  first payload is empty: in clear for XX, an empty ciphertext (its tag only) for XXpsk3.

| message | flags bits | MUST be zero |
| ---- | ---- | ---- |
| first-contact first | no payload | — |
| every second message | bit 0 the new session's key phase, bit 1 `fresh` (reference/23 §2, §6) | 7–2 |
| first-contact third, IK-pattern first | bit 0 `fresh` | 7–1 |

- **The credential is about the static key in the same message**, or, in an IK second message, the
  responder's pre-known key. It is encrypted wherever it rides, so the path never sees it. §5.2's
  "one credential per node" applies.
- **A rekey carries no credential** (§6.7).
- **Bounds.** `L` is at most 512 on the wire. A receiver has a compile-time receive cap `C ≤ 512` and
  refuses a credential above it. A NARROW build defaults to a small `C` (256 in the reference
  implementation, enough for Appendix B's device credential); a MID or WIDE build to 512. A handshake datagram whose size is outside `[fixed, fixed + C]` for its type is
  counted in `malformed_rx` before any decryption or MAC.
- A nonzero reserved flag bit, or a non-empty first-contact first payload, is a failed handshake,
  counted in `noise_handshake_failed`.
- **What moved from RFC-0033 §7**, which expected the flags byte and counter at the start of every
  first payload: a first-contact first payload is not authenticated by any secret, so `fresh` moves to
  the third message; and the counter moves to the clear trailer `T`, where the MAC covers it and the
  responder can check it before any Diffie-Hellman (§7.2). The browser family has no counter (§8.2).

### 6.6 The handshake, the confirmation and the acknowledgement

The procedure is Noise §5 for the pattern. Around it, reference/23 §4 holds, changed as follows.

**Shared.**

- After the last handshake message the initiator **confirms at once** (reference/23 §4 initiator step
  4): its first transport message on the new session, a frame or empty. The responder's session
  becomes current on the confirmation (step 6), and its first transport message on it is the
  acknowledgement (step 7). The initiator reports `up` only after the acknowledgement. A request and
  its reply take two round trips on an IK pattern and two and a half on a first contact. In the PSK
  patterns the acknowledgement is also the initiator's proof that the responder holds the PSK.
- **The verifier is asked once per handshake on each side**, where the remote static key is proven
  (below), and before the next public-key operation. A refusal aborts the handshake: the side sends
  nothing more for it, keeps no state from it (beyond the mark, which on a PSK pattern already rose
  at §7.2 step 4), and counts it in `noise_identity_refused`.
- **An initiator whose verifier refuses** ends the attempt and does not retry it: the link goes
  `dormant` and is **held refused**. While it is held refused, the link starts no attempt, neither on
  a retry deadline, nor for a standing binding, nor for an operation (which fails at once as on any
  dormant link, reference/23 §1). The application releases it through host API, typically after it
  has supplied a different peer key or decided to make a first contact. On a WebSocket the initiator
  also closes the connection, as an ended first attempt does (§13.5). The flag is one bit per link.
  Without it a link would re-dial a peer it refuses at every retry deadline, four X25519 operations
  each time, forever.

**First contact (XX, XXpsk3).**

1. The initiator sends the first message (`0x10`; or `0x18` with the trailer).
2. The responder admits it (§7.2, §8), draws a fresh ephemeral key, computes `ee` and `es`, and sends
   the second message with its static key, flags and credential.
3. The initiator decrypts it. The responder's key is proven by `es`. The initiator asks its verifier
   with that key and the credential. On acceptance it computes `se` (and,
   in XXpsk3, mixes the PSK), sends the third message with its static key, flags and credential, and
   confirms at once.
4. The responder decrypts the third message. The initiator's key is proven by `se` (and, in XXpsk3,
   its PSK by the third message's tag). The responder asks its verifier. On acceptance the session is
   pending until the confirmation.

**IK pattern (IK, IKpsk2).**

1. The initiator, holding the responder's key (§7.6), sends the first message (`0x20`; or `0x28` with
   the trailer) with its static key, flags and credential.
2. The responder admits it (§7.2, §8), computes `es`, decrypts the initiator's key, computes `ss`, and
   checks the tag. The initiator's key is proven by `ss`. The responder asks its verifier. Only on
   acceptance does it draw a fresh ephemeral key, compute `ee` and `se` (and mix the PSK), and send
   the second message with its flags and optional credential.
3. The initiator decrypts it, asks its verifier with the responder's key and any credential, and on
   acceptance confirms at once.

### 6.7 Rekey

reference/23 §6 and §13.7 apply (only the initiator starts one; the responder picks the key phase;
two sessions overlap, never three), with these rules:

- **A rekey uses its family's IK pattern**: IKpsk2 on a device link, IK on a browser connection, also
  after a first contact. After any first contact the initiator holds the responder's key.
- **The same static keys.** Each side presents the static key it presented in the session's first
  handshake and checks that the remote key equals the one it holds. A mismatch aborts the rekey,
  counted in `noise_handshake_failed`, and the current session stands. A rekey cannot change who is on
  the link.
- **No credential and no verifier.** A rekey's payloads carry no credential (`L = 0`). A receiver
  treats one as a failed handshake. The verifier is not asked again, and the subject carries over
  (§6.9).
- **A rekey on UDP** takes the next counter and passes the responder's counter check like any first
  message (§7.2). Its `fresh` bits are clear.

Each side therefore holds the remote static key (32 B) for as long as the link has a session.

### 6.8 Out-of-band checks (informative)

An application may verify a peer's static key out of band before it trusts it: a key or code printed
on the device's label, a QR code, an owner's approval in an app. That is the application's concern
(the out-of-band ruling). The binding carries no field for it, defines no type for it and keeps no
state for it.

### 6.9 The subject: `verify`

- **The call.** `verify(static_key, credential) → subject | refusal`, asked at the point §6.6 names in
  each handshake. `static_key` is the remote static key in X25519 form (32 B). `credential` is 0 to `C`
  bytes, borrowed for the call. Nothing else crosses the seam. Its spelling is host API and #1994's.
- **What the policy checks**: that the credential, if it names a key, names this X25519 static key,
  the one the handshake proved. A credential that names an ed25519 key is mapped by §6.2 first.
- **What it returns**: a subject token, or a refusal. The default policy #1994 ships is trust on first
  use. Its pin store (static key to subject) lives in that integration module, drawn from its own
  source, never in core: about 64 B per pinned peer (the 32-byte key and a subject of up to 32 B). A link configured for this binding MUST have a policy, so no frame is delivered under an
  unverified identity.
- **What it holds is not the library's.** Anchor sets, peer lists, grants and revocation records are
  the policy's own state, drawn from the policy's own source (the envelope verifier policy module,
  #1995), or the application's. The
  library holds none of it, and does not know how a grant was obtained.
- **Where the subject lives**: in the link's state (a connection's, on a WebSocket listener), with the
  remote static key, from acceptance until the link's last session ends, across every rekey. The link
  answers it for every frame it delivers (`transport_t::peer_subject`), and the terminus hands it to
  `graph_hooks_t::subject_lookup` as the caller context, where the ACL judges it (ADR-0018). This
  replaces reference/23 §10's fixed per-link subject.
- **It is never sent.** No frame, record or read carries it.
- **It is not an address.** An identity derived from a credential, such as an anchored name, is a
  subject only: it is not `peer_named` and never an addressing fact (ADR-0082).

### 6.10 Revocation: `revoke`

`revoke(static_key)` is the policy's call into the binding. It ends, at once, every session bound to
`static_key` on every Noise link of the node. The policy decides when: a peer revoked, or an anchor
removed, in which case the policy computes which peers' grants depended on it and calls `revoke` for
each.

**What it does.** For each Noise link, and on a WebSocket listener each accepted connection, whose
held remote static key equals `static_key` (a 32-byte compare):

1. every session the link holds (current, previous, pending, unacknowledged) and its handshake slot
   are discarded, their keys wiped, exactly as reference/23 §7's `reject_after` discards them;
2. the link reports that discard as reference/23 §10 says: a current session discarded with no
   replacement. So:
   - **over UDP**, the link goes down and the connection vertex's generation advances. A DIAL link
     goes `dormant` and is **held refused** (§6.6): it does not re-dial the revoked key, whether or
     not a standing binding holds it, until the application releases it. A LISTEN link keeps
     `listening`. Nothing is sent to the peer: §9's silence holds, and the peer learns only that its
     traffic is not answered;
   - **over a WebSocket**, the connection is closed (reference/23 §13.6: a connection never outlives
     its last session). An accepted connection's close ends that child only. A link with its own
     connection vertex goes down, and its generation advances;
3. the link-down notifier fires, so the peer's subscriptions are evicted as on any departure;
4. a handshake in flight whose remote static key is already known (an IK first message, an XX third
   message, or any later step) is abandoned with the sessions. One whose remote key is not known yet
   cannot be for this key until it proves one, and then meets `verify`.

**The next handshake is refused by `verify`, not by the binding.** The binding keeps no deny list. A
policy MUST make `verify(static_key, …)` refuse **before** it calls `revoke(static_key)`. In that
order no handshake can slip between the two: one verified before the policy changed is still in the
link's slots, and `revoke` discards it; one verified after is refused. A refused handshake is counted
in `noise_identity_refused` and answered with nothing (§9.3).

**Ordering against frames in flight.** `revoke` takes each link's lock, the same lock the receive path
holds from decryption until it hands a frame to the router, and the same one a send holds while it
seals.

- A frame handed to the router before `revoke` takes that link's lock stays delivered: it was judged
  under the subject it arrived with.
- A frame that has not been handed over when `revoke` takes the lock is never delivered. Its session is
  gone, so it fails as reference/23 §5 says (`noise_stale`, or `noise_decrypt_failed`).
- Once `revoke` returns, no frame from `static_key` is delivered and none is sealed to it on any link.
  A datagram already handed to the carrier before that is not recalled: it is ciphertext under keys
  that no longer exist.
- `revoke` is not atomic across links. Each link is cut under its own lock, and the guarantee is the
  one above: when it returns, all of them are cut.

**No timer.** `revoke` is an event. It runs on the policy's thread, synchronously, and arms nothing.
Nothing it does waits for `now`.

**How the binding finds the sessions: a walk, not an index.** The `security_noise` module, not core,
keeps every Noise link it builds on one intrusive list (one pointer per link, one head per module
instance). A WebSocket listener is on that list once, and `revoke` walks its accepted connections
through the listener's own slot table. `revoke` compares each held remote static key.

**A revoked device still holds the fleet PSK.** On the device family, a revoked peer's first messages
still pass the MAC, so each of its IKpsk2 attempts costs the responder two Diffie-Hellmans before
`verify` refuses it. That is bounded by the peer's own retry schedule. Replacing the PSK on the
remaining devices restores the pre-DH refusal for it.

- **Cost**: one 32-byte compare per Noise link or connection, plus the lock, per call. Revocation is a
  control-plane event, rare, and the walk never touches a data path.
- **RAM in the library**: one pointer per Noise link (4 B on a 32-bit target) and one list head per
  `security_noise` instance, all in the module, none in core. Nothing per tracked key: the remote static key each link already holds for the rekey check
  (§6.7) is what is compared.
- **An index** (static key → sessions) would make `revoke` independent of the link count, at the cost
  of an entry per session and a structure to maintain on every handshake and close. Not proposed: the
  population of Noise links on a node is small, and the hot path stays population-independent either
  way (§16 Q17).
- **RAM per tracked key in the policy** is the policy's, from its own source: for Appendix B's format,
  about 48 B per peer (the key, the highest `seq` and a role reference) and about 40 B per anchor. On a
  NARROW device with 8 peers and 4 anchors, about 550 B, outside the library's budget.

## 7. Part C: the device family, and the RFC-0033 amendment

**Normative**, at acceptance in reference/23 (§11.1). This is RFC-0033 **Amendment 3**: it deletes
NNpsk0 and puts XXpsk3 and IKpsk2 in its place, on both carriers.

### 7.1 What changes, and what does not

- **Deleted**: the NNpsk0 pattern, its protocol name, its two handshake messages (58 and 50 bytes),
  its payload layout, and its Appendix A vectors. No shim, no transition period: a link is either on
  this binding or not conforming (the device-family ruling).
- **Kept as they are**: the prologue, the PSK and every rule about it, the transport messages, nonces,
  replay window, key phase, rekey overlap, the `now` deadlines and retransmission on UDP, the
  counter, the mark and its reset and clear rules, the slots, silent failure, the reports, the
  generation rule, the WebSocket carrier and its admission.
- **Changed**: where the PSK is proven before public-key work (the first-message MAC, §7.2, replacing
  NNpsk0's first tag), what the session authenticates (a verified device key as well as the fleet),
  and where the subject comes from (§6.9).

### 7.2 The first-message MAC and the counter: the PSK before any Diffie-Hellman

XXpsk3 mixes its PSK in the third message and IKpsk2 in the second. Neither lets a responder check the
PSK before public-key work (RFC-0033 §7). The binding therefore adds the gate RFC-0033 §15 Q5 noted:

```
T = counter (u64 LE, 8) ‖ mac (16)
K_mac = HMAC-SHA-256(key = PSK, message = "Tracer over Noise v1 first-message MAC")   (38 ASCII bytes)
mac   = first 16 bytes of HMAC-SHA-256(key = K_mac, message = type ‖ Noise message ‖ counter)
```

- Every device-family first message (`0x18`, `0x28`) ends in `T`. No other message has it.
- `K_mac` depends only on the PSK, so a link SHOULD compute it once when it is built.
- The **counter** keeps reference/23 §4's meaning and rules unchanged: it strictly increases across an
  initiator's attempts under one PSK, rekeys included; retransmissions of one attempt are
  byte-identical; it comes from an application seam. It is in clear, authenticated by the MAC.
- **The responder's order**, which is normative, replacing reference/23 §4 responder steps 1–3 for first messages:
  1. **size and type** (§6.5);
  2. **retransmit** (§7.4);
  3. **MAC**: computed with a constant-time compare. A failure is counted in
     `noise_handshake_failed`; nothing is sent, no state changes, and no Diffie-Hellman has run;
  4. **counter** against the mark: a counter not above it is a replay, counted in
     `noise_handshake_replayed`, with nothing sent and no Diffie-Hellman. Otherwise the mark rises
     now;
  5. on a WebSocket, the slot draw (§8);
  6. the Noise processing of §6.6, with the verifier where §6.6 puts it.
- **What it costs a party without the PSK**: two HMAC-SHA-256 computations over at most `122 + C`
  bytes, and no public-key operation. A replayed first message stops at the counter. That is NNpsk0's
  property, kept.
- **The mark** is reference/23 §4's: one per link on UDP, one per PSK per endpoint on a WebSocket
  (§13.8). It resets when the PSK is replaced and the application can clear it.

### 7.3 Pattern and key lifetime on a device link

- A device link holds a session keyed by the device's static key and the PSK. The subject is the
  verifier's (§6.9).
- **Replacing the PSK** resets the mark (reference/23 §4) and does not change any static key. A
  session already up keeps running until its next rekey, whose IKpsk2 handshake needs the new PSK on
  both sides.
- **Replacing a device's key** is a new identity. Its peers' IK attempts with the stored old key fail
  silently (§9.3), and the peer's application clears the stored key to make a first contact (§7.6).

### 7.4 Retransmission and the peer address on UDP

reference/23 §4's retransmission rules hold, extended to three messages:

- **Initiator.** It retransmits its stored first message, byte for byte, on the retry deadline while
  no valid second message has arrived. On XXpsk3, after it has sent the third message, while the session
  is unacknowledged it resends the stored third message and then an empty confirmation on each retry
  deadline.
- **Responder.** A first message byte-identical to the one behind the handshake in flight **and from
  the same source address** is answered with the stored second message, counted in
  `noise_retransmits`, before the MAC and counter checks (the counter now equals the mark). From any
  other address it is dropped and counted in `noise_stale`. A third message identical to one already
  processed is dropped and counted in `noise_retransmits`; the confirmation that follows it does the
  work.
- **No amplification toward a stranger.** A second message is sent only to a first message whose MAC
  verified and whose counter was fresh, or to its byte-identical retransmission from the same address.
  A second message can be larger than the first (`98 + L` against 73, or `50 + L` against `122 + L`),
  but only toward a PSK holder at the address it used, so a spoofed source address reflects nothing.
  This replaces RFC-0033 §6.7's "never larger than what it received", which a credential breaks.
- **Peer address**: reference/23 §4's rule stands. Only an authenticated transport message moves it.

### 7.5 The WebSocket carrier

reference/23 §13 holds for the device family with "the PSK proof" read as "the first-message MAC and
counter checks" (§7.2):

- The **pre-proof bound** (§13.2) is the largest first message the endpoint accepts: 73 bytes for
  XXpsk3, `122 + C` for IKpsk2, and §8's bounds where the endpoint also accepts the browser family.
- **§13.8** (admission, the counter mark per PSK, the connection lifetime) applies to the device
  family unchanged apart from that reading. It no longer says "NNpsk0 only".
- **No retransmission** on this carrier (§13.5): a duplicate first message is dropped and counted in
  `noise_retransmits`, and nothing is answered, because only the path can duplicate one.

### 7.6 How an initiator learns its peer's static key for IK

**Normative.** An IK-pattern initiator takes the responder's static key, in X25519 form, from the
application, through the link's host API, when it starts an attempt. The library keeps no store of
peer keys beyond the one a link holds while it has a session (§6.7).

**Pattern selection.** An initiator that the application has given a key for the peer uses its
family's IK pattern; one without uses the first-contact pattern. A responder accepts both (§6.1).

**No automatic downgrade.** An IK attempt that never completes is not retried as a first contact by
the binding. A peer that changed its key, or that does not hold the key the initiator was given, looks
exactly like an absent peer (§9.3). The application decides when to stop supplying the key and make a
first contact, which then meets `verify` again (§16 Q10).

*Informative.* Where the application gets the key is its own business and the policy's: from a first
contact whose `verify` it accepted, from a credential that names the key (Appendix B's device
envelope has it as its `target`), or from provisioning, such as an ed25519 key read from `:identity`
over a path it trusts and mapped by §6.2.

## 8. Admission and resources for the browser family on the WebSocket carrier

This section answers reference/23 §13.11's four demands for XX and IK, which have no PSK. It replaces
§13.8 for them. The rest of reference/23 §8 holds.

**Nothing can be proven before public-key work.** XX's first message is a bare ephemeral key that
anyone can make. IK's first message proves the initiator's key only after `es` and `ss`. A responder
that accepts the browser family spends public-key work on any party that can open a connection, and
the bound on it is the server's admission limit and the order below, not a secret (§9.2).

**XX order.**

1. Size and type. Before the first message the reassembly bound is **33 bytes** on an endpoint that
   accepts XX alone, otherwise the largest first message it accepts.
2. The duplicate check: a first message whose `e.pub` equals the remote ephemeral key of the handshake
   in flight on this connection is dropped and counted in `noise_retransmits`.
3. The application's **admission hook**, when installed: host API that may refuse a newcomer on the
   application's own clock or count. A refusal closes the connection.
4. **The slot draw**, from the connection's own source, before the ephemeral key and the
   Diffie-Hellman. Exhaustion refuses the newcomer as §13.8 says: no second message, the connection
   closed, no existing session evicted.
5. The ephemeral key, `ee`, `es` and the second message.
6. Until the third message is proven and accepted, the bound is `66 + C`; after it, `max_frame +
   25`.

**IK order.**

1. Size and type, with a pre-proof bound of `98 + C`.
2. The duplicate check.
3. `es`, `ss` and the tag check, computed without drawing a slot. A failure is counted in
   `noise_handshake_failed` and touches no state.
4. The verifier (§6.6). A refusal touches no state.
5. The admission hook, then the slot draw, as XX steps 3 and 4.
6. The ephemeral key, `ee`, `se` and the second message. The bound becomes `max_frame + 25`.

**Counter scope: none.** The browser family carries no counter. A session is scoped to its connection
(§13.6). A first message replayed on another connection cannot be finished by the replayer and costs
what a fresh one from anyone costs. Within a connection only the path can replay, and the path can
already close it.

**Connection lifetime.** §13.8's table with one substitution: "no first message passed the checks by
`first_message`" reads "no handshake reached its proof by `first_message`", the proof being XX's third
message and IK's first, each accepted by the verifier.

**Slots, for every pattern on a WebSocket connection.** The current session (and a previous one where
the build keeps it); a **handshake slot** while a handshake runs, drawn at the slot-draw point and at
each rekey and returned when the handshake ends (a rekey refused for exhaustion keeps the current
session until `reject_after`, §16 Q11); and the remote static key and the subject for the life of the
connection. No handshake message is stored on this carrier, and the credential is never copied: it is
read where it was decrypted in place, during the verifier call.

## 9. Security considerations (informative)

### 9.1 What the binding gives

- **Mutual authentication of static keys**, forward secrecy for the session (`ee`), and in the device
  family **proof of the fleet PSK** on top. A device that leaks the PSK no longer impersonates other
  devices: it holds only its own static key.
- **Identity hiding.** A first contact encrypts both static keys and credentials, the initiator's
  against active attackers and the responder's against passive ones. An IK pattern encrypts the
  initiator's against anyone without the responder's static secret. The path sees types, sizes,
  timing and, in the device family, the clear counter.
- **The counter is visible.** In NNpsk0 it was encrypted. An initiator that uses its wall clock as
  the counter discloses it to the path. One that uses a boot counter discloses its reboots.
- **A credential means what the policy says.** The binding proves possession of a key; with the
  default policy the credential is unread.

### 9.2 Denial of service

- **The device family keeps NNpsk0's property**: no public-key work and no state for a sender without
  the PSK, nor for a replayed first message (§7.2).
- **The browser family cannot.** XX costs a responder a key generation and two Diffie-Hellmans per
  connection; IK costs two before the verifier and three more after. On a software X25519 on a
  160 MHz RISC-V part that is milliseconds to tens of milliseconds each (to be measured, §13). The
  bound is admission: one handshake per connection, the server's connection limit, `first_message`,
  the slot draw that refuses newcomers, and the optional admission hook on the application's clock.
  Nothing evicts a session.
- **No `mac1` for browsers and no cookie.** WireGuard's `mac1` is keyed by the responder's public key,
  which `:identity` serves to anyone, so it would stop only scanners that never read it. A cookie
  needs a reply in clear and a rotating secret, so a clock.

### 9.3 A changed key looks like an absent peer

Every refusal is silent, including a verifier's. An initiator whose stored key is stale, or whose
credential the responder now refuses, sees only a handshake that never completes, and the responder's
`noise_identity_refused` and `noise_handshake_failed` are the operator's signal. This is reference/23
§9's choice, kept: a reply would tell a prober what it reached.

### 9.4 Claims through an intermediary

An intermediary that runs XX with both ends can relay a claim if the initiator accepts any key. What
stops it is the initiator's policy and application: a credential that vouches for the responder's key,
or an out-of-band check of that key (§6.8). A claim that checks neither is trust on first use through
the intermediary.

### 9.5 One key for two uses

§6.3. A compromise of the ed25519 seed compromises signing and every future session the key
authenticates, but not recorded past sessions (`ee`).

## 10. Cost: bytes, RAM and CPU across NARROW, MID and WIDE

Analytic, from the layouts. Nothing is measured yet (§13).

### 10.1 Bytes on the wire

| handshake | no credentials | credential `L` each way |
| ---- | ---- | ---- |
| IKpsk2 (device link-up, rekey) | 122 + 50 = **172 B** | 172 + 2L |
| XXpsk3 (device first contact) | 73 + 98 + 66 = **237 B** | 237 + 2L |
| IK (browser session) | 98 + 50 = **148 B** | 148 + 2L |
| XX (browser claim) | 33 + 98 + 66 = **197 B** | 197 + 2L |
| NNpsk0, deleted, for comparison | 58 + 50 = 108 B | — |

A device link-up costs 64 bytes more than NNpsk0's, once per session. A rekey carries no credential,
so it stays 172 B. With Appendix B's device credential (about 380 B) and a grant (about 200 B), a
browser claim is about 780 B of handshake. On a WebSocket each message adds its 2–10 byte header, plus
4 bytes of mask from a client. Transport frames are unchanged at 25 B: +39% at 64 B, +2.4% at 1 KiB,
+0.6% at 4 KiB, +0.15% at 16 KiB. No credential ever travels per frame.

### 10.2 RAM per link or connection

| item | contents | about |
| ---- | ---- | ---- |
| current session | as reference/23 §8 | 96 B |
| remote static key | for the rekey check (§6.7) | 32 B |
| subject | the verifier's token, bounded by the host's peer-name size (32 B today) | 32 B |
| mark | device family on UDP, per link (per PSK on a WebSocket endpoint) | 8 B |
| Noise link list | the intrusive pointer `revoke` walks, in `security_noise` (§6.10) | 4 B on a 32-bit target |
| held refused | the bit that stops a DIAL link re-dialling a refused or revoked key (§6.6) | 1 bit, in an existing flags byte |
| **steady state** | | **about 175 B** |
| handshake slot, while a handshake runs | ephemeral key, `ck`, `h`, `k`, remote `e` and `s`, then the unconfirmed session | about 260 B |
| stored handshake messages, UDP only | initiator: first (73 or `122 + L`) and XXpsk3 third (`66 + L`); responder: second (`98 + L` or `50 + L`) | up to about 300 B at `C` = 256 |
| previous session (optional) | as reference/23 §8 | 96 B |
| pre-proof reassembly, WebSocket | the largest first message accepted | 33–634 B, transient |

- The static secret is per node, not per link, and a host that runs X25519 behind its crypto seam
  keeps it out of the library.
- The `:identity` record grows by `12 + L` bytes, once per node.
- **NARROW** (16 KB class): no previous session, `C` lowered at build time (256 covers Appendix B's
  device credential), the handshake slot and stored messages held only while a handshake runs. About
  175 B per link at rest, inside the 256 B per-peer budget, and about 730 B per link at the peak of a
  UDP first contact. NNpsk0's link held about 300 B for its life. Holding the handshake slot for the
  link's life instead costs about 430 B at rest and is over budget (§16 Q11).
- **MID / WIDE**: a previous session, `C` of 512, a larger `W` where reordering is deep.

### 10.3 CPU

- **Per frame**: one ChaCha20-Poly1305 seal or open, unchanged.
- **Per handshake**, X25519 operations including key generation: a first contact, 4 on each side; an
  IK pattern, 5 on the responder (2 before the verifier) and 4 on the initiator. NNpsk0 took 2 on each
  side. The device family adds two HMAC-SHA-256 for the MAC. A policy adds its own: Appendix B's
  device credential is two ed25519 verifications. Paid per session and per rekey, never per frame.
- **Code**: X25519, ChaCha20-Poly1305, SHA-256 (already built for NNpsk0, which this replaces), and
  SHA-512 for §6.2, which an ed25519 build already has.

## 11. Normative pages that change

### 11.1 reference/23 (normative annex)

The page is rewritten around four patterns. Section by section:

- **Header and §The pattern**: the four patterns and their families (§6.1, §6.4) replace NNpsk0.
- **§Terms**: gains the terms of §4. **§What this page does not fix**: the "later bindings" bullet
  goes; it gains the spelling of `verify` and `revoke`, how the application supplies a peer key, the
  admission hook, `C`, and the credential format, as host or policy choices.
- **§1**: "this pattern" reads "these patterns".
- **§2**: protocol names and payloads are §6.4–§6.5; the first-message MAC is §7.2; the PSK, prologue,
  primitives, hazards and the all-zero rule stay, the last applied to every Diffie-Hellman.
- **§3**: the type table is §6.5's; `0x01` and `0x02` are retired. "Below 58 bytes" reads "below its
  largest handshake message".
- **§4**: the procedure is §6.6, §7.2 and §7.4. The counter, mark, acknowledgement and roles stay.
- **§6**: a rekey uses the family's IK pattern with the same keys and no credential (§6.7).
- **§8**: the handshake slot and stored messages are §10.2's; "before the PSK is proven" is §7.2's.
- **§10**: the Subject bullet is §6.9's, and a new paragraph carries `revoke` (§6.10).
- **§11**: `noise_identity_refused` (§11.2).
- **§12**: security considerations are §9's, merged.
- **§13**: §13.2's 58-byte bound and §13.8's "NNpsk0 only" read as §7.5 says; §13.11 is replaced by
  §8; §13.12's vectors are re-based on IKpsk2 (§13.2 below).
- **Appendix A**: replaced by this RFC's Appendix A.

### 11.2 reference/05 (normative annex)

- **§The node-identity record**: §5.1's layout and worked bytes, and §5.2's rules.
- **§The seam census record**: the `:stats.link.<child>` noun list gains `noise_identity_refused`: a
  handshake whose remote static key and credential the verifier refused. Every other Noise noun
  stays.

### 11.3 v1 §3, the index, informative pages, the glossary and records

- **`docs/spec/v1.md` §3**: the reference/23 bullet's NNpsk0 description (pattern, 58 and 50 bytes,
  "PSK proof") is rewritten: "XXpsk3 for a first contact and IKpsk2 for link-up and rekey between
  devices, XX and IK for browsers on the WebSocket carrier, all on the node's ed25519 key in X25519
  form, with the credential in the handshake payload, the PSK proven by a first-message MAC before any
  Diffie-Hellman, and the subject from a verifier policy (RFC-0038)". `docs/spec/index.md` keeps its
  page list.
- **`CONTEXT.md`**: the **Node identity** line gains "and an optional opaque credential".
- **Informative**: `docs/concepts/security/identity.md`, reference/10 (`security_noise`),
  reference/19, the ESP-IDF noise example page.
- **RFC-0033**: status key `superseded-in-part-by: RFC-0038`, and a pointer section "Amendment 3, see
  RFC-0038 §7".
- **ADR-0086**: a dated amendment (in this RFC's pull request) on Decisions 4, 5, 7 and 8 (§11.4,
  §16 Q13).
- **RFC-0011 and RFC-0033**: their status keys point to this RFC (in this RFC's pull request).

### 11.4 Records this RFC contradicts, said explicitly

- **ADR-0086 Decision 8 as amended** reads "NNpsk0 when it carries a PSK only". After the device-family ruling it
  reads: "XX or IK for a client that holds no PSK; XXpsk3 or IKpsk2 for devices that share one; all on
  one framing, on the node key". NNpsk0 is gone.
- **RFC-0033 as a whole**: its pattern is deleted. Its §2.1 premise (a recovery contact before any
  identity exists) is now served by XXpsk3 with trust on first use, which needs both devices to have
  keys; every device that runs this binding has one.
- **RFC-0033 §7**: the counter and flags leave the first payload (§6.5), KK is not specified, and
  §13.8 is replaced for the browser family (§8).
- **RFC-0033 §6.7 and reference/23 §12.7**: "a responder never sends more than it received" does not
  hold with a credential; §7.4's address rule replaces it.
- **ADR-0086 Decisions 4, 5 and 7** describe the shipped policy as one signature by one anchor, with
  no chains and no rights in the credential. The downstream input asks for a chain to an offline root
  and a grant that carries rights. Both are policy, not wire. Appendix B proposes how to meet them and
  §16 Q13 records the outcome.

## 12. Breaking surface

- **NNpsk0 links stop working.** An NNpsk0 peer and a peer on this binding share no type code: each
  drops the other's handshake in `malformed_rx`. Every device and tool on NNpsk0 moves to the device
  family in one step, together with a static key, a verifier policy and, for an IK link-up, a stored
  peer key. Clean break, no shim (the device-family ruling). v1 is still a draft, so no frozen
  surface moves.
- **Deleted vectors**: `noise/nnpsk0-appendix-a` and its third-party checks. The `ws-*` cases are
  regenerated on `ikpsk2-link-up`.
- **Not breaking**: `:identity` (the member is optional and third, readers already ignore unknown
  NAMEs, and a record without it is unchanged), the transport messages, and every frame inside them.
- **Host API** (not wire): `graph_t::set_identity` gains a credential argument; the Noise link config
  gains the family, the accepted patterns, the static-key reference, the peer's static key for IK and
  `C`; the admission hook (§8); the held-refused release (§6.6); `verify` and `revoke` are #1994's
  seam; `security_noise` keeps its list of Noise links (§6.10).
  Each PR adds its changelog fragment.

## 13. Slices and conformance

### 13.1 Slices

| Slice | Contents | Gate |
| --- | --- | --- |
| S0 | This RFC, the §16 decisions, Appendix A's vectors, ADR-0086's dated amendment and the status keys of RFC-0011, RFC-0033 and ADR-0086 (in this PR). | maintainer approval (2026-12-25) |
| S1 | reference/05, the reference/23 rewrite, v1 §3, CONTEXT.md, informative pages, RFC-0033's and ADR-0086's notes (§11). | docs build |
| S2 | The `:identity` credential in core and every reader; the `tlv-types` vectors. | core-ci |
| S3 ([#1994](https://github.com/avatarsd-llc/libtracer/issues/1994)) | The verifier seam and its default trust-on-first-use policy. | core-ci; write-path bench unchanged with no policy |
| S4 ([#3336](https://github.com/avatarsd-llc/libtracer/issues/3336)) | XXpsk3 and IKpsk2 in `security_noise` on UDP and WebSocket, host and ESP-IDF; §6.2's map; `revoke` (§6.10); NNpsk0 deleted with its code, example and vectors; the runner replays Appendix A. **Acceptance includes: a revoked peer's live session ends, on UDP and on a WebSocket; its next IKpsk2 is refused; a DIAL link to a revoked or refused key goes `dormant`, held refused, and does not re-dial until the application releases it.** | core-ci; ESP size and stack gates; RAM against §10.2; handshake time on silicon |
| S5 ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)) | XX and IK on the WebSocket carrier; the `ws-*` cases re-based. | core-ci |
| S6 ([#2297](https://github.com/avatarsd-llc/libtracer/issues/2297)) | The browser client. | the browser-family vectors |
| S7 ([#1995](https://github.com/avatarsd-llc/libtracer/issues/1995)) | The envelope verifier policy module, for the credential format the downstream confirms (Appendix B). | its own tests |

### 13.2 Conformance vectors

**`noise/`**, in this PR (Appendix A): `ed25519-to-x25519`, `xxpsk3-first-contact`,
`ikpsk2-link-up`,
`ikpsk2-rekey`, `xx-browser-claim`, `ik-browser-session`, and `psk-first-message-mac` (a good first
message and six refused before any Diffie-Hellman: a bad MAC, a bad counter or ephemeral byte under
the MAC, another PSK, a changed type, a replayed counter).

**`noise/`**, to follow in S4 and S5 from the same generator: refusal cases (a nonzero reserved flag
bit, a non-empty first-contact first payload, a credential above `C`, a rekey with a changed static
key, a rekey carrying a credential) and the `ws-*` cases re-based on IKpsk2.

**`tlv-types`**, in S2: `identity-ed25519` (unchanged), `identity-ed25519-credential` (§5.1), and
`identity-credential-empty`, `-misordered`, `-oversize` (refused, `tr::schema::type_mismatch`).

### 13.3 Behaviour tests

Over an in-memory datagram link and an in-memory WebSocket pair, in RFC-0033 §12.3's style; every
RFC-0033 §12.3 test that does not name NNpsk0 carries over on IKpsk2. New ones:

- A first contact, then IK link-ups, on each family. A rekey after a first contact uses the IK
  pattern.
- A first message with a bad MAC, or a replayed counter, runs no X25519 (counted by the crypto seam)
  and touches no state.
- A verifier refusal on each side and in each pattern: counted, nothing sent, no slot drawn before an
  IK responder's verifier, and a WebSocket initiator closes.
- The subject reaches `subject_lookup` for every frame across a rekey, and is gone when the link's
  sessions end.
- On UDP, a retransmitted first message from another address is not answered; a lost second or third
  message is recovered by retransmission.
- An IK attempt to a peer with a changed key never completes and never falls back to a first
  contact.
- Browser-family exhaustion refuses the newcomer and evicts no one; pre-proof bounds hold at 33 and
  `98 + C`.
- `revoke` on UDP: the link goes down, its generation advances, the peer's subscriptions are evicted,
  nothing is sent to the peer, and its next IKpsk2 is refused by `verify`
  (`noise_identity_refused`).
- `revoke` on a WebSocket: the connection closes, other connections of the listener are untouched.
- `revoke` against frames in flight: a frame decrypted but not handed over when `revoke` takes the lock
  is not delivered; after it returns, nothing from the key is delivered or sealed; a handshake
  verified just before the policy changed is discarded, not completed.
- `revoke` of a key with no session changes nothing and costs one walk.
- A DIAL link whose verifier refuses the responder, or whose peer was revoked, goes `dormant` held
  refused: no attempt on a retry deadline, for a standing binding or for an operation, and no X25519,
  until the application releases it.
- The key map refuses a mixed-order key exactly as libsodium does (`ed25519-to-x25519`).

## 14. Alternatives considered

- **Keep NNpsk0 beside the identity patterns.** Ruled out by the device-family ruling: two device-to-device
  bindings, and a PSK-only one in which every device impersonates every other.
- **XXpsk3 and IKpsk2 without the first-message MAC.** Rejected: anyone, and any replay, would make
  a device do public-key work. RFC-0033 §15 Q5 noted the MAC as the only remedy.
- **The counter inside the encrypted payload, as NNpsk0 had it.** Impossible before a
  Diffie-Hellman in these patterns: the payload key needs one.
- **A different PSK position** (`XXpsk0`, `IKpsk1`). The device-family ruling names psk3 and psk2. Neither position
  gives a pre-DH check (RFC-0033 §7), which the MAC supplies anyway.
- **A second static key**, signed by the ed25519 key. Standard-model key separation for 96 B per
  record and first contact, and a second secret. Not proposed (§6.3, §16 Q2).
- **The ed25519 key in the payload**, so the verifier sees the signing key. +32 B per static message
  to save one map in the policy. Not proposed (§16 Q3).
- **A Noise DH function over ed25519 points.** Rejected: no third-party library implements such a
  name, so the vectors could not be checked.
- **KK.** Not specified: IKpsk2 covers a provisioned pair, with the peer key from the application
  (§16 Q7).
- **The same pattern for a rekey as for the first handshake.** Rejected by the device-family
  ruling's "IKpsk2 for rekey", and it would resend both credentials.
- **Re-verifying on every rekey.** Rejected: the key cannot change (§6.7), so a second call can only
  disagree, and a revocation has its own call (§6.10).
- **A credential length field.** Rejected: the credential is the rest of the payload.
- **Padding the first message to the size of the second**, to keep "never larger than received".
  Rejected: the initiator does not know the responder's credential size, and §7.4's address rule
  removes the reflection without bytes.
- **Automatic downgrade from IK to a first contact.** Rejected (§7.6, §16 Q10).
- **A deny list in the binding** for revoked keys. Rejected: it is per-key state in the library, and
  `verify` already refuses what the policy revoked (§6.10).
- **An index from static key to sessions** for `revoke`. Not proposed: a walk costs no RAM (§6.10,
  §16 Q17).
- **Out-of-band fields** (a pairing code, a label key) in the binding. Ruled out by the out-of-band
  ruling.
- **The browser family over UDP now.** Not proposed (§16 Q1).
- **A normative credential format.** Rejected by ADR-0086 Decision 2. Appendix B is a proposal for a
  policy.

## 15. What would falsify this RFC

1. **A third Noise implementation disagrees with Appendix A.** Two derivations agree today, one of
   them third-party (`noiseprotocol`). A disagreement from `snow`, or from libsodium on the key map,
   is a defect here, fixed by erratum.
2. **A published attack on sharing one key between Ed25519 and X25519**, or a flaw in §6.3's cited
   proof. Then the second key of §14 is needed.
3. **A device that cannot afford** about 175 B per link at rest, or about 730 B at the peak of a UDP
   first contact, or a handshake time on silicon that makes a link-up unusable.
4. **A recovery case that needs a keyless device.** A device with no key is unreachable on this
   binding until it is provisioned (§16 Q16). If a real flow cannot provision first, the binding needs
   a remedy it does not have.
5. **A credential above 512 B** that the consumer's model needs.

## 16. Decisions

The draft asked eighteen questions. The maintainer ruled on 2026-12-25 (the acceptance ruling, on
#3337) that every one goes as the draft recommended, with the specifics noted below. The
device-family and out-of-band rulings of the same day had already settled the device patterns, the
key, the credential's place, NNpsk0's deletion and the library's surface.

1. **Browser family over UDP.** Not specified: XX and IK are conforming on the WebSocket carrier
   only (§6.1).
2. **One key or two.** One ed25519 key in X25519 form, on §6.3's argument. The citation was checked
   against the paper, and §6.3 states what the paper proves and how far it reaches.
3. **What the verifier sees.** The X25519 static key the handshake proved. The policy checks that the
   credential maps to that key (§6.9).
4. **The credential bound.** 512 B on the wire, and a compile-time receive cap `C`, with a small
   default on NARROW (§6.5).
5. **The credential in `:identity`.** Optional and independent of the handshake, byte-identical when
   both are present, and public (§5.2).
6. **The first-message MAC.** Accepted as §7.2 states it, before any Diffie-Hellman on the PSK
   patterns. Vectors for a good MAC and for refusals before any Diffie-Hellman are
   `noise/psk-first-message-mac` (Appendix A).
7. **KK.** Not specified.
8. **The counter in clear**, authenticated by the MAC (§6.5, §9.1).
9. **Rekey.** The family's IK pattern, the same keys, no credential, no re-verification (§6.7).
10. **The peer key and the pattern.** The application hands an IK initiator the peer's key; IK when it
    does, a first contact when it does not; no automatic downgrade (§7.6).
11. **The handshake slot.** Drawn per handshake and returned after it (§8, §10.2).
12. **Browser-family denial of service.** No `mac1` and no cookie; admission, plus an optional
    application admission hook before the first Diffie-Hellman (§8, §9.2).
13. **The credential model and ADR-0086.** A grant carries a role, and rights stay in the device's ACL,
    so Decision 4 holds. The envelope verifier policy module (#1995) allows one delegation level
    (anchor, issuer, leaf), and its anchor store is a set changed at run time by signed envelopes.
    Both are recorded as a dated amendment of ADR-0086 in this RFC's pull request.
14. **Appendix B.** Informative. It goes to the downstream party separately as a proposal, and this RFC
    does not wait for the answer.
15. **Instrument and window.** One RFC, carrying the NNpsk0 deletion as RFC-0033 Amendment 3 (§7). The
    window is waived by default and not invoked.
16. **A keyless device.** It is unreachable on this binding until it is provisioned with a key, and
    provisioning is the application's concern. Generating an ed25519 key needs only the entropy seam
    the binding already requires.
17. **How `revoke` finds sessions.** A walk of the `security_noise` module's list of Noise links, not
    an index (§6.10).
18. **`revoke` ordering.** As §6.10 states: the policy makes `verify` refuse before it calls `revoke`;
    frames handed to the router before a link's lock is taken stay delivered; datagrams already given
    to the carrier are not recalled; no deny list in the binding.

None of them puts out-of-band, label or pairing state in the library.

Added at review, before acceptance: the prime-order subgroup check of §6.2, so that the map agrees
with libsodium on every key, and the held-refused rule of §6.6, so that a link never re-dials a key
its verifier refused or its policy revoked.

## 17. Discussion

Per [GOVERNANCE.md](../../../.github/GOVERNANCE.md), the comment window is waived by default while the
project is solo-maintained. Sustained objections and their resolution are recorded here as they
arrive.

---

## Appendix A — Test vectors

### A.1 How they were produced

Offline, with no build of libtracer, by
[`conformance/vectors/v1/noise/gen_identity_vectors.py`](https://github.com/avatarsd-llc/libtracer/blob/main/conformance/vectors/v1/noise/gen_identity_vectors.py):

```
python3 -m venv venv && venv/bin/pip install noiseprotocol==0.3.1 pynacl==1.6.2
venv/bin/python -I conformance/vectors/v1/noise/gen_identity_vectors.py          # rewrite
venv/bin/python -I conformance/vectors/v1/noise/gen_identity_vectors.py --check  # compare
```

- Every Noise byte is derived twice: by the third-party `noiseprotocol` 0.3.1 library (both sides,
  separately), and by a from-the-text implementation in the script (Noise §5 and §9). The script
  writes nothing unless both agree on every handshake message, the handshake hash and both transport
  keys, and unless each transport datagram opens under `noiseprotocol`'s cipher state at its nonce.
- The key map is derived twice: by libsodium (PyNaCl 1.6.2, `crypto_sign_ed25519_*_to_curve25519`) and
  by the script from RFC 8032 and RFC 7748, and `X25519(sk, 9)` is checked against the mapped public
  key. libsodium and the script both refuse the five refused keys, including a mixed-order one.
- The framing (type byte, trailer `T`, transport header) is this RFC's and is written by the script
  alone. The two derivations share the `cryptography` package's primitives.
- The files are `noise/<case>/identity.json`, in RFC-0033's transcript shape (`case`, `source`,
  `protocol_name`, `inputs`, `derived`, `outputs`), without the per-token states. They are not named
  `transcript.json`, which the conformance runner replays as NNpsk0 until S4.

### A.2 Inputs shared by the cases

```
prologue             547261636572206f766572204e6f697365207631     ("Tracer over Noise v1")
psk                  000102…1f
initiator e          202122…3f      responder e   404142…5f      (the rekey: c0…df and e0…ff)
device A seed        606162…7f      device B seed 808182…9f      browser X25519 static a0a1a2…bf
counter              4294967297 (boot 1, attempt 1), then +1 for each later first message
frames               0100040070696e67 ("ping"), 0100040070616e67 ("pang"), as RFC-0033 Appendix A
credentials          ASCII test strings (opaque to the binding), lengths 29, 61 and 32
```

### A.3 The cases and their anchor values

| case | protocol | datagram sizes | handshake hash |
| ---- | ---- | ---- | ---- |
| `ed25519-to-x25519` | the key map | — | — |
| `xxpsk3-first-contact` | XXpsk3, credentials in msg2 and msg3 | 73, 159, 95 | `e262bd80…d01d5606` |
| `ikpsk2-link-up` | IKpsk2, credential in msg1 | 151, 50 | `89505a7b…c7e2f1d5` |
| `ikpsk2-rekey` | IKpsk2, no credentials, key phase 1 | 122, 50 | `9dff18e1…016daac4` |
| `xx-browser-claim` | XX, device credential in msg2, none in msg3 | 33, 159, 66 | `7e953d2b…65469896` |
| `ik-browser-session` | IK, grant in msg1 | 130, 50 | `205da180…26df7153` |
| `psk-first-message-mac` | §7.2's check on the first messages of the two PSK cases: one good, six refused, each with its counter and zero X25519 operations | — | — |

Key-map anchors: device A's ed25519 key `174553b4…82993fd5` maps to X25519 `e240f142…f7bf754a`, and
its seed to the scalar `d837bddf…cfe9bc4c`. Device B's key `cd14b37f…3ee5f3aa` and its negation
`cd14b37f…3ee5f32a` (the sign bit flipped) both map to `3de70cb2…11c8d234`. The full values are in
the files.

---

## Appendix B — A signed-envelope credential and its sequence rules (informative, PROPOSAL)

> **Proposal for downstream confirmation, not normative.** The library never reads any of this. It is
> a proposed format for the envelope verifier policy module (#1995), written to §2.2's input (fields type, target,
> seq, hash and sig; application-defined roots; revocation in the same format). Every choice is open
> until the downstream party confirms it, and §16 Q13 records how it sits with ADR-0086. Acceptance of this RFC does not wait for that
> confirmation.

### B.1 Encoding

A fixed header, its signature, then a body. No ASN.1 and no TLV parser: fixed offsets.

| offset | size | field | meaning |
| ---- | ---- | ---- | ---- |
| 0 | 1 | `version` | `0x01` |
| 1 | 1 | `type` | B.2 |
| 2 | 2 | `body_len` | u16 LE |
| 4 | 32 | `issuer` | the signer's ed25519 public key |
| 36 | 32 | `target` | the key the envelope is about, in the form its type names (B.2) |
| 68 | 8 | `seq` | u64 LE, B.4 |
| 76 | 32 | `hash` | SHA-256 of the body |
| 108 | 64 | `sig` | ed25519 (RFC 8032, pure) by `issuer` over `"Tracer envelope v1"` (18 ASCII bytes) ‖ bytes 0–107 |
| 172 | `body_len` | body | type-specific, B.2 |

- **Size**: `172 + body_len`.
- **What `hash` covers, and why.** The signature covers the 108-byte header, which includes `hash`,
  and so the body through it. The signed part stays fixed in size: a verifier that needs only the
  header (a chain link, a revocation check, a stored grant) checks 108 bytes and can drop the body.
- **Domain separation**: the prefix keeps an envelope signature from being valid as any other
  signature the key makes, including the node's own `:identity` key's.
- **A credential** in `:identity` or a handshake is one or more envelopes, concatenated, leaf last.

### B.2 Types

| `type` | name | `target` | body |
| ---- | ---- | ---- | ---- |
| `0x01` | delegation | the delegate's ed25519 signing key | u8 mask of the types the delegate may issue (bit `t` for type `t`) |
| `0x02` | device | the device's static key, X25519 form (§6.2) | application attributes, may be empty |
| `0x03` | grant | the client's static key, X25519 form | a role: UTF-8, 1–32 bytes, used as the subject token (B.5) |
| `0x04` | revocation | the target whose envelopes from this issuer are revoked | u8: the type revoked |
| `0x05` | anchor | a new trust anchor's ed25519 key (a co-owner, a recovery key, a cloud node) | u8 mask of the types the anchor may issue |

Device and grant targets are in X25519 form because that is what a handshake proves, and a browser's
key may be X25519 only. A delegation's target signs, so it is ed25519.

### B.3 Verification

A policy holds an **anchor set**: ed25519 keys, each with the mask of types it may issue. It starts
from application-defined roots and changes at run time: an anchor envelope (`0x05`) from an anchor
whose mask allows it adds one, and a revocation of type `0x05` removes one. The anchor set and the
policy's **peer list** (keyed by static key: the accepted grant or device envelope and its `seq`) are
the policy module's own state, drawn from its own source, never the library's. It accepts a credential
for a remote static key `S` when:

1. every envelope parses, its signature verifies, and its body matches `hash`;
2. the leaf is a device envelope (checked by a client or a peer device) or a grant (checked by a
   device), and its `target` equals `S`;
3. the leaf's `issuer` is an anchor whose mask allows the leaf's type, or the target of one
   delegation, earlier in the credential, from such an anchor, whose mask allows it: **at most one
   delegation** (anchor, issuer, leaf), §16 Q13;
4. no envelope is void under B.4.

A grant's role becomes the subject.

### B.4 `seq`: replay, rollback and revocation

- **Scope: per (issuer, target).** One sequence for everything an issuer says about one target, every
  type, revocations included, so their order is total.
- **Issuer rule.** Each new envelope an issuer signs for a target takes a `seq` above every earlier one
  for that target. An offline root keeps a counter per target in its own records.
- **Verifier state.** For each (issuer, target) seen: the highest `seq` `H`, and whether the envelope
  at `H` is a revocation. Persisted. No time (ADR-0086 Decision 6).
- **Acceptance.** `seq` `s` is accepted only if `s > H`, or `s = H` and the envelope is byte-identical
  to the one recorded at `H` and that one is not a revocation. Acceptance raises `H` to `s`.
- **Rollback.** A grant replaced by a newer one cannot be presented again: its `seq` is below `H`.
- **Equivocation.** A second, different envelope with the same `seq` for the same (issuer, target) is
  refused.
- **Revocation.** A revocation at `r` sets `H = r` and voids every envelope of the revoked type from
  that issuer to that target with `seq ≤ r`, including ones never seen. A re-grant takes `seq > r`.
  Revoking a delegate (type `0x01` against its key) voids every leaf that depends on it at the next
  handshake.
- **Where revocations come from.** Not from a handshake. The owner writes them to a device through an
  ACL-gated vertex, which the application hands to the policy (ADR-0086 Decision 5's enrolment
  path).
- **Store exhaustion.** A full store refuses a new (issuer, target) and evicts nothing: evicting `H`
  would re-admit what it rolled back.
- **Live sessions.** When the policy accepts a revocation, or removes an anchor, it first makes
  `verify` refuse the affected keys, then calls `revoke(static_key)` for each peer whose envelope it
  voided (§6.10). For an anchor, those are the peers in its peer list whose leaf was issued by that
  anchor or by a delegate of it.

### B.5 Rights

A grant carries a **role**, not rights. The device's ACL holds the role's rights, so ADR-0086
Decision 4 holds. If the downstream party needs rights inside the grant, the policy can derive ACL
entries from them at enrolment, but that moves rights into the credential and needs an ADR-0086
amendment (§16 Q13).

### B.6 The claim

- **The device** presents its device credential (delegation and device envelope) in XX's second
  message.
- **A tab without a grant** presents no credential in the third message. The device's policy maps the
  unknown key to a claimant subject whose ACL allows only the claim, or refuses.
- **Any out-of-band check** of the device's key (a label, a QR code, approval in an app) is the
  application's (the out-of-band ruling), outside this format and outside the library.
- **After the claim** an anchor signs a grant for the tab's key and the tab presents it in IK's first
  message from then on, holding the device's key for IK.
