<!--
SPDX-License-Identifier: CC-BY-4.0
SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
-->

# RFC 0038 — An opaque credential in `:identity`, and Tracer over Noise on the node's ed25519 key: XXpsk3 for every first contact, IKpsk2 between devices and IK for clients afterwards, NNpsk0 deleted

<!-- status: accepted -->

| Field | Value |
| ---- | ---- |
| **RFC** | 0038 |
| **Title** | An opaque credential in `:identity`, and Tracer over Noise on the node's ed25519 key: XXpsk3 for every first contact, IKpsk2 between devices and IK for clients afterwards, NNpsk0 deleted |
| **Status** | **accepted** (2026-12-25; proposed the same day). The maintainer ruled every question of the draft's §16 as recommended, with the specifics §16 now records (the acceptance ruling, maintainer ruling 2026-12-25, on [#3337](https://github.com/avatarsd-llc/libtracer/pull/3337)). The comment window was waived by default and not invoked. **Changed the same day** by the claim-and-relay ruling (maintainer ruling 2026-12-25, recorded on [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993)): a client's claim is XXpsk3 under an application-supplied PSK, relays are per hop, the custom envelope appendix is deleted, and ADR-0086's delegation amendment is withdrawn (§16). The normative pages change in slice S1 (§13.1). **Amended** 2026-12-27 (Amendment 1, §16; maintainer decision, comment window waived by default and not invoked): a send is admitted on the initiator's unacknowledged session on a first handshake too. **Amended** 2027-01-01 (Amendment 2, after §17; maintainer ruling recorded on [#3668](https://github.com/avatarsd-llc/libtracer/issues/3668), comment window waived by default and not invoked): on the WebSocket carrier a listener challenge, covered by the first-message MAC, replaces the counter mark. |
| **Author(s)** | AvatarSD (maintainer) |
| **Created** | 2026-12-25 |
| **Comment window** | Waived by default while the project is solo-maintained ([GOVERNANCE.md](../../../.github/GOVERNANCE.md) §"Errata, amendments, and the comment window"). `docs/implementations.md` lists no registered implementation, so the revert trigger has not fired. Not invoked (§16 Q15). |
| **Instrument** | **Amendment.** It adds an optional member to the `:identity` record of [reference/05](../../reference/05-protocol-tlvs.md), replaces the handshake of the Noise link binding of [reference/23](../../reference/23-noise-link-binding.md), and adds one `:stats.link.<child>` noun. Each is a normative annex of v1 §3. It deletes NNpsk0, so it moves wire bytes: §12. |
| **Tracking issue** | [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993). The NNpsk0 replacement is the maintainer ruling of 2026-12-25 recorded on #1993 and in #3336's body; its implementation is [#3336](https://github.com/avatarsd-llc/libtracer/issues/3336). |
| **Target spec version** | v1 itself. `docs/spec/v1.md` still reads "(DRAFT)". |
| **Amends** | [RFC-0011](0011-node-identity-facet.md): the `:identity` record gains an optional third member (§5). [RFC-0033](0033-noise-nnpsk0-datagram-link-binding.md): this is its **Amendment 3**, which deletes NNpsk0 and puts XXpsk3 and IKpsk2 in its place (§7, §11), and carries §7 and Amendment 2 A2.11 (the identity patterns). [ADR-0086](../../adr/0086-identity-is-app-level-key-plus-opaque-credential-anchored-names-are-a-policy.md) Decision 8's pattern list (§11.4). |
| **Builds on** | [ADR-0018](../../adr/0018-access-control-authorization-pluggable-subject-token.md) (the subject seam), [ADR-0045](../../adr/0045-in-graph-authentication-per-hop-ed25519-tofu-noise.md) Decisions 3–5, [ADR-0082](../../adr/0082-auth-subject-and-peer-named-are-decoupled-claims-default-stays-false.md) (a subject is not an address), ADR-0086 Decisions 1–9, RFC-0033 and its Amendments 1 and 2. |
| **Unblocks** | [#1994](https://github.com/avatarsd-llc/libtracer/issues/1994) (the verifier seam consumes §6.9 and §6.10), [#1995](https://github.com/avatarsd-llc/libtracer/issues/1995) (the CWT/COSE_Sign1 Ed25519 verifier policy module, optional, outside core), [#1996](https://github.com/avatarsd-llc/libtracer/issues/1996), [#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)'s identity half, [#2297](https://github.com/avatarsd-llc/libtracer/issues/2297) (the browser client) and [#3336](https://github.com/avatarsd-llc/libtracer/issues/3336). |

> **Numbering note.** Numbering gaps and why they are not reused are recorded in the
> [ADR and RFC index](../../adr-rfc-index.md#numbering-gaps).

---

## 1. Summary

ADR-0086 ruled that the node key is the only identity the protocol knows, that one optional opaque
credential may ride beside it, and that a Noise link carrying identity uses XX or IK over that key.
It left the wire part to one RFC before the v1.0 freeze (Decision 9). The device-family ruling of
2026-12-25 then moved device-to-device links onto the same key: XXpsk3 for first contact, IKpsk2 for
link-up and rekey, the credential in the handshake, and NNpsk0 deleted outright. This RFC is both.

1. **The credential member.** The `:identity` record gains an optional third member, `NAME "cred"`
   and a `VALUE` of 1 to 512 opaque bytes. The library stores and serves it and never parses it. A
   record without it is today's record, byte for byte (§5).
2. **The key.** The Noise static key of a node is its `:identity` ed25519 key in X25519 form, pinned
   byte for byte: RFC 7748 §4.1's map for the public key, the clamped first half of SHA-512 of the
   seed for the scalar. §6.3 records why one key may both sign and do Diffie-Hellman.
3. **Three patterns, two families.**
   - **Devices** prove fleet membership with the fleet PSK and identity with the key: `XXpsk3` for a
     first contact, `IKpsk2` for every link-up and every rekey.
   - **Clients** (a browser tab, an app) hold no fleet PSK: `XXpsk3` for a claim, under a PSK the
     application supplies, then `IK` for every later session and rekey.
   - A rekey always uses its family's IK pattern. NNpsk0 is deleted, its type codes retired.
4. **The credential in the handshake.** It is the rest of each static-bearing payload, after the
   flags byte: no length field, and nothing when absent (§6.5).
5. **The PSK still gates the Diffie-Hellman.** Every XXpsk3 and IKpsk2 first message ends in the
   initiator counter and a 16-byte MAC keyed from its PSK. The responder checks both before any
   public-key work, so the property RFC-0033 built NNpsk0 for survives its deletion, and a client's
   claim has it too (§7.2). Only a client's later IK sessions go without it (§8).
6. **The library surface is three things**: the opaque credential in the handshake payload,
   `verify(static_key, credential) → subject | refusal` at each handshake, and
   `revoke(static_key)`, which the policy calls to end every session bound to a key at once, with no
   timer (§6.9, §6.10). The subject is never sent, is not `peer_named`, and is never an addressing
   fact. Anchor sets, grants, peer lists and out-of-band checks are the policy's or the
   application's, never core's (the out-of-band ruling).
7. **Learning a peer's key for IK.** The application hands the link the peer's static key. Where it
   got it (a first contact, a credential, provisioning) is its own business. No automatic downgrade
   to a first contact (§7.6).
8. **Carriers.** Device patterns on UDP and WebSocket. Client patterns on WebSocket only. Every
   carrier is per hop: a relay is a Tracer node that terminates the session (§6.1, §9.4).
9. **Vectors.** Seven cases, generated offline by `noiseprotocol` and libsodium and derived a second
   time from the Noise text, with the generator recorded (Appendix A).

The core stays crypto-free. The binding is the `security_noise` module's, and the credential's
meaning is a verifier policy's, in an optional integration module outside core.

## 2. Motivation

### 2.1 What is missing

- **A browser cannot hold a fleet PSK.** A fleet PSK shipped to a browser tab is a fleet PSK
  published. RFC-0033 Amendment 2 carries Noise to a browser over a WebSocket, but NNpsk0 only
  (reference/23 §13.11). A client needs a static key of its own, and a claim PSK that the
  application supplies, never the fleet's.
- **NNpsk0 proves the fleet, not the device.** Every holder of the PSK is every other. A device that
  is lost leaks the fleet, and the receiver's ACL cannot tell two devices apart (reference/23 §10:
  the subject is fixed per link). The device-family ruling gives devices their own identity on the
  same key that `:identity` already serves.
- **A key alone does not say whose device this is.** Trust on first use answers "same key as last
  time", not "the key my deployment vouches for". ADR-0086 answers that with an opaque credential
  and a verifier policy, and no wire carries the credential yet.
- **Interop needs the binding fixed** (ADR-0086 Considered options, "Noise left to the
  implementation"), and **the freeze**: a member added to `:identity` after v1.0 would break
  readers. An empty optional member costs nothing now.

### 2.2 The shape one consumer asked for

A downstream consumer (a board family on ESP32-C6) gave this on #1993 and #2296. It is input, not a
ruling; the device-family ruling settled the device side.

- **A first contact and claim.** The client does not know the device's key and checks it against
  the device's credential and an out-of-band check, then stores it. (Ruled since: XXpsk3 under an
  application-supplied PSK.)
- **IK for every later session.** One round trip, the client's identity hidden from the path.
- **One ed25519 family.** No second key pair.
- **An opaque credential**, for a device credential, a client grant and revocation, with roots the
  application's. The library part is the bytes and the verifier seam (#1994); checking the
  credential is an optional policy module's (#1995).
- **A browser tab generates its own key**, approved by the owner out of band. No PAKE for now.
- **Traffic**: small control frames, occasional arrays of a few KiB.

### 2.3 Why the credential stays opaque

ADR-0086 Decision 2 rules it, and the consumer's unsettled owner model confirms it. A format change
in the policy never touches the wire, the core or a conformance vector, and a build without a policy
links no verifier. *Informative:* the credential is opaque to the library, and a CWT (RFC 8392)
signed with COSE_Sign1 (RFC 9052) is one suitable form.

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
5. A browser's claim stays XX then IK, with no fleet PSK in a browser (changed below: the claim is
   XXpsk3 under an application-supplied PSK).
6. The RFC-0033 amendment is written with #1993, with vectors in RFC-0033's format, generated
   reproducibly offline by a reference Noise implementation, the generator recorded; it covers
   rekey, how a device learns a peer's key for IK, and where the credential goes in each message.

**The out-of-band ruling** (maintainer ruling 2026-12-25, on #1993): out-of-band verification at
claim time (a code or key on the
device label, a QR code, owner approval in an app) is purely the application's concern. The library
carries the opaque credential, hands the peer's static key and credential to the verifier seam, and
does nothing else. No label, QR, pairing-code or out-of-band field, type or state appears in the
library or in this RFC's normative text.

**Downstream input on #1994** (input, not a ruling): the policy holds a small, updatable set of
trust anchors (co-owners, an offline recovery key, an enrolled cloud node), changed at run time by
signed credentials; its peer list is keyed by static key and revocable; and revoking a key, or
removing an anchor a peer's grant depended on, must end that peer's live sessions and refuse its
next handshake. The proposed seam is `verify(static_key, credential)` plus `revoke(static_key)`. The
anchor set and the peer list are the policy module's own state (#1995), from its own source.

**The claim-and-relay ruling** (maintainer ruling 2026-12-25, recorded on #1993), which changed this
RFC after its acceptance the same day:

1. A browser's or app's claim is **XXpsk3 with an application-supplied PSK**, then IK for later
   sessions. Plain XX is gone. Where the PSK comes from is the application's business.
2. Device to device is unchanged: XXpsk3, then IKpsk2.
3. **Relays are per hop, not end to end.** Through a mount, the device sees the relay node's
   identity, and rights narrow. #2296 is a per-hop WebSocket carrier: a board to a browser directly,
   and a board dialing a relay node.
4. The custom envelope appendix is deleted. The credential stays opaque; a CWT signed with
   COSE_Sign1 is one suitable form. #1995 is the CWT/COSE_Sign1 Ed25519 verifier policy module,
   optional and outside core.
5. ADR-0086's one-delegation amendment is withdrawn: roles from the credential map to the subject,
   and rights stay in the device's ACL.
6. The seam is unchanged: the opaque credential, `verify(static_key, credential)` and
   `revoke(static_key)`.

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
- **Family.** The device family (XXpsk3, IKpsk2) shares a fleet PSK. The client family (XXpsk3,
  IK) uses an application-supplied PSK for the claim and none afterwards. Both families have the
  **first-contact pattern** XXpsk3; their **IK patterns** are IKpsk2 and IK.
- **First-message MAC.** The 16-byte PSK-keyed MAC that ends every XXpsk3 and IKpsk2 first message
  (§7.2).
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
- **Size and form.** A credential is 1 to 512 bytes. Absence is absence: a `cred` member of length
  0, one above 512 bytes, or one that is not the third member is a malformed record, refused with
  `ERROR{tr::schema::type_mismatch}` at install time on the serving side and on decode at the
  reader, as RFC-0011's other malformations are (§16 Q4).
- **Who writes it.** The application, through the host API that installs the record (today
  `graph_t::set_identity`, which gains a credential argument). No frame writes `:identity`. A policy
  that enrols by an ordinary write to an ACL-gated vertex (ADR-0086 Decision 5) has the application
  install the result.
- **How it is read.** As today: `read <vertex>:identity` returns the whole record, above the READ
  gate, the same bytes at every vertex and on every transport. `:identity.cred` answers
  `SCHEMA_NOT_FOUND` caller-independently, as every member spelling does.
- **It is public.** The member is disclosed to every party that can reach the node, before any
  grant. A node that wants to show its credential only to authenticated peers leaves it out of the
  record and presents it in the handshake only (§6.5), where every pattern encrypts it.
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
| device | XXpsk3 under the fleet PSK (first contact), IKpsk2 (link-up, rekey) | UDP (§1–§12 of reference/23) and WebSocket (§13) | two devices; a device and a host tool that holds the fleet PSK; a device dialing a relay node |
| client | XXpsk3 under an application-supplied PSK (claim), IK (later sessions, rekey) | WebSocket only | a browser tab or an app, which must not hold the fleet PSK |

- **Per hop.** Each row is one Noise session between two Tracer nodes. A relay is a Tracer node: a
  client that reaches a device through one runs its session to the relay, and the relay runs its own
  to the device (§9.4).

- Every clause of reference/23 §1–§13 holds unless this RFC says otherwise: the transport types
  `0x04` and `0x05`, the nonce and replay window (§5), the key phase (§6), the `now` rule (§7), the
  slots drawn from the link's own source (§8), silent failure (§9), the reports and session
  boundaries (§10, §13.6), the WebSocket framing (§13.2–§13.4).
- The client family over UDP is not conforming: no client needs it, and it would need its own replay
  counter and amplification rule (§16 Q1).
- **Configuration, not negotiation.** Which family a link uses, and whether a responder accepts it,
  is configuration on each side. A responder MAY accept both patterns of its family on one link or
  endpoint: the datagram type picks the pattern, and the initiator chooses (§7.6). Both families'
  first contact is XXpsk3 (type `0x18`), and an endpoint binds one PSK (reference/23 §13.4), so a
  device that serves both families on WebSocket does so on two endpoints, one per PSK (§8). A
  handshake datagram of a pattern the responder does not accept is counted in `malformed_rx`.
  Nothing is retried in another pattern. The subprotocol stays `tracer-noise-v1` *(renamed
  `tracer-noise-v2` by Amendment 2)*.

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
   which libsodium also refuses, so two implementations agree on which keys are valid. X25519's
   clamp would clear the cofactor anyway; the check is for agreement and testability.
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
  `:identity`, an application source or a credential) maps it with this section and compares the
  result with the handshake's remote static key. It never maps the other way.
- **The seed must be reachable.** A key held in a secure element that offers only ed25519 signing
  cannot be used. A host that keeps the key opaque performs the X25519 operations with the derived
  scalar behind its crypto seam, so the library holds no static secret (§10.2).
- **A receiver cannot see the ed25519 origin** of a remote static key. reference/23 §2's all-zero
  rule applies to every Diffie-Hellman (`ee`, `es`, `se`, `ss`), so a low-order static key aborts
  the handshake.

### 6.3 One key for signing and Diffie-Hellman: the key-separation argument

ADR-0086 Decision 8, the device-family ruling and the downstream input all want one key. #1993 asks
that the RFC record why that is safe, or carry a second key. It records why.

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
  Lehmann, Paterson, Smart and Strefler's result for a generic elliptic-curve Schnorr signature and
  an ECDH-based KEM. A Noise static-key exchange is close to that KEM: the peer supplies a point,
  and the result goes through HKDF and only keys an AEAD. It is not the paper's exact construction,
  so the claim here is that the proof covers the closest analysed case, not this binding verbatim.
  (Citation checked against the paper's ePrint page, 2026-12-25.)
- **Related deployed practice, in the other direction.** Signal's XEdDSA signs with an X25519 key
  pair (with a randomized nonce), so it shows one key serving both uses at scale, but it is not the
  construction here: an ed25519 key with deterministic nonces, used for Diffie-Hellman.
- **Where the proof stops.** The paper analyses a KEM: the static key meets a fresh ephemeral point.
  XXpsk3's `es` and `se` and IK's `es` and `se` have that shape. IK's static-static `ss` does not,
  and is covered only by analogy with it.
- **What it costs.** The proof holds in the random-oracle model, and a future weakness of either
  use reaches both. A second static key, signed by the ed25519 key, would avoid that for 32 B of key
  and 64 B of signature in the record and in every first contact. §14 records why it is not proposed
  (§16 Q2).

### 6.4 Patterns, protocol names, prologue and primitives

```
XXpsk3:                               IK / IKpsk2:
  -> e                                  <- s
  <- e, ee, s, es                       ...
  -> s, se, psk                         -> e, es, s, ss
                                        <- e, ee, se       (IKpsk2: , psk)
```

- **Protocol names**: `Noise_IK_25519_ChaChaPoly_SHA256` (32 bytes, so the initial `h` is the name
  padded with zeros), `Noise_XXpsk3_25519_ChaChaPoly_SHA256` and
  `Noise_IKpsk2_25519_ChaChaPoly_SHA256` (36 bytes, so the initial `h` is their SHA-256), Noise
  §5.2. In the PSK patterns every `e` also calls `MixKey(e.pub)` (Noise §9).
- **Prologue**: reference/23 §2's 20 bytes, `Tracer over Noise v1`, for all three. The protocol name
  separates the patterns; a future binding version changes the prologue for all of them.
- **IK's pre-message**: both sides `MixHash` the responder's static key after the prologue (Noise
  §7). The initiator obtains it as §7.6 says.
- **The PSK**, the fleet PSK of the device family and the claim PSK of a client's claim alike:
  reference/23 §2's rules stand unchanged: 32 bytes from the application, named by reference, never
  in a frame, record or read. Where the application gets a claim PSK is its own business.
- **Primitives, ephemeral keys, constant time, the all-zero rule**: reference/23 §2, for every
  Diffie-Hellman of the pattern.
- **No application data in a handshake message** (reference/23 §2, §12.5). The confirmation, not the
  handshake, carries the first frame.

### 6.5 Datagram types, layouts and where the credential goes

One handshake message travels as one datagram behind reference/23 §3's type byte. `L` is the length
of the credential the message carries (0 when none). An encrypted payload of `n` bytes costs
`n + 16`. `T` is the 24-byte trailer of every XXpsk3 and IKpsk2 first message: the counter and the
first-message MAC (§7.2).

| type | message | layout after the type byte | credential | size |
| ---- | ---- | ---- | ---- | ---- |
| `0x18` | XXpsk3 first | `e.pub` (32) ‖ enc(empty) (16) ‖ `T` (24) | none | **73** |
| `0x19` | XXpsk3 second (`<- e, ee, s, es`) | `e.pub` (32) ‖ enc `s` (48) ‖ enc(flags ‖ cred) | the responder's | **98 + L** |
| `0x1A` | XXpsk3 third (`-> s, se, psk`) | enc `s` (48) ‖ enc(flags ‖ cred) | the initiator's | **66 + L** |
| `0x20` | IK first (`-> e, es, s, ss`) | `e.pub` (32) ‖ enc `s` (48) ‖ enc(flags ‖ cred) | the initiator's | **98 + L** |
| `0x21` | IK second (`<- e, ee, se`) | `e.pub` (32) ‖ enc(flags ‖ cred) | the responder's, optional | **50 + L** |
| `0x28` | IKpsk2 first | as `0x20`, then `T` (24) | the initiator's | **122 + L** |
| `0x29` | IKpsk2 second (`<- e, ee, se, psk`) | as `0x21` | the responder's, optional | **50 + L** |

- `0x01` and `0x02`, NNpsk0's, are **retired**: reserved, and never reissued, so a stale NNpsk0 peer
  fails at the type check instead of half-working. `0x10`–`0x12`, which plain XX held in a draft of
  this RFC, are reserved too. Every other unlisted value stays reserved.
- **Payloads.** Every payload except a first-contact first message's is one **flags byte**, then the
  credential, which is the rest of the payload: `payload[1..]`, with no length field. A
  first-contact first payload is empty: an empty ciphertext, its tag only.

| message | flags bits | MUST be zero |
| ---- | ---- | ---- |
| first-contact first | no payload | — |
| every second message | bit 0 the new session's key phase, bit 1 `fresh` (reference/23 §2, §6) | 7–2 |
| first-contact third, IK-pattern first | bit 0 `fresh` | 7–1 |

- **The credential is about the static key in the same message**, or, in an IK second message, the
  responder's pre-known key. It is encrypted wherever it rides, so the path never sees it. §5.2's
  "one credential per node" applies.
- **A rekey carries no credential** (§6.7).
- **Bounds.** `L` is at most 512 on the wire. A receiver has a compile-time receive cap `C ≤ 512`
  and refuses a credential above it. A NARROW build defaults to a small `C` (256 in the reference
  implementation, room for a signed credential with a few claims); a MID or WIDE build to 512. A
  handshake datagram whose size is outside `[fixed, fixed + C]` for its type is counted in
  `malformed_rx` before any decryption or MAC.
- A nonzero reserved flag bit, or a non-empty first-contact first payload, is a failed handshake,
  counted in `noise_handshake_failed`.
- **What moved from RFC-0033 §7**, which expected the flags byte and counter at the start of every
  first payload: a first-contact first payload is not authenticated by any secret, so `fresh` moves
  to the third message; and the counter moves to the clear trailer `T`, where the MAC covers it and
  the responder can check it before any Diffie-Hellman (§7.2). A client's XXpsk3 claim carries
  `T` and is checked against a mark like any other (§7.2, §8). IK, the one pattern with no PSK, has
  no counter (§8).

### 6.6 The handshake, the confirmation and the acknowledgement

The procedure is Noise §5 for the pattern. Around it, reference/23 §4 holds, changed as follows.

**Shared.**

- After the last handshake message the initiator **confirms at once** (reference/23 §4 initiator
  step 4): its first transport message on the new session, a frame or empty. The responder's session
  becomes current on the confirmation (step 6), and its first transport message on it is the
  acknowledgement (step 7). The initiator reports `up` only after the acknowledgement. *(Amendment
  1, 2026-12-27.)* From the moment its confirmation is out, the initiator sends on its
  unacknowledged session, on a first handshake as on a rekey (§6.7): a send is admitted once a
  sending session exists, which the link reports through its liveness query, while the connection
  vertex reports `dialing` until the acknowledgement. A request and its reply take two round trips
  on an IK pattern and two and a half on a first contact. In the PSK
  patterns the acknowledgement is also the initiator's proof that the responder holds the PSK.
- **The verifier is asked once per handshake on each side**, where the remote static key is proven
  (below), and before the next public-key operation. An acceptance is held in the **handshake slot**:
  the remote static key and the subject stay there, not in the link's state, until the session is
  **promoted** to current (the confirmation on the responder, the acknowledgement on the initiator,
  reference/23 §4). At promotion they become the link's verified identity. A handshake that never
  promotes leaves the link's identity as it was. A refusal aborts the handshake: the side sends
  nothing more for it, keeps no state from it (beyond the mark, which on a PSK pattern already rose
  at §7.2 step 4), and counts it in `noise_identity_refused`.
- **An initiator whose verifier refuses** ends the attempt and does not retry it: the link goes
  `dormant` and is **held refused**. While it is held refused, the link starts no attempt, neither
  on a retry deadline, nor for a standing binding, nor for an operation (which fails at once as on
  any dormant link, reference/23 §1). The application releases it through host API, typically after
  it has supplied a different peer key or decided to make a first contact. On a WebSocket the
  initiator also closes the connection, as an ended first attempt does (§13.5). The flag is one bit
  per link. Without it a link would re-dial a peer it refuses at every retry deadline, four X25519
  operations each time, forever.

**First contact (XXpsk3, both families).**

1. The initiator sends the first message (`0x18`, with the trailer).
2. The responder admits it (§7.2, §8), draws a fresh ephemeral key, computes `ee` and `es`, and
   sends the second message with its static key, flags and credential.
3. The initiator decrypts it. The responder's key is proven by `es`. The initiator asks its verifier
   with that key and the credential. On acceptance it computes `se`, mixes the PSK, sends the third
   message with its static key, flags and credential, and confirms at once.
4. The responder decrypts the third message. The initiator's key is proven by `se` (and, its PSK by
   the third message's tag). The responder asks its verifier. On acceptance the session is pending
   until the confirmation.

**IK pattern (IK, IKpsk2).**

1. The initiator, holding the responder's key (§7.6), sends the first message (`0x20`; or `0x28`
   with the trailer) with its static key, flags and credential.
2. The responder admits it (§7.2, §8), computes `es`, decrypts the initiator's key, computes `ss`,
   and checks the tag. The initiator's key is proven by `ss`. The responder asks its verifier. Only
   on acceptance does it draw a fresh ephemeral key, compute `ee` and `se` (and mix the PSK), and
   send the second message with its flags and optional credential.
3. The initiator decrypts it, asks its verifier with the responder's key and any credential, and on
   acceptance confirms at once.

### 6.7 Rekey

reference/23 §6 and §13.7 apply (only the initiator starts one; the responder picks the key phase;
two sessions overlap, never three), with these rules:

- **A rekey uses its family's IK pattern**: IKpsk2 on a device link, IK on a browser connection,
  also after a first contact. After any first contact the initiator holds the responder's key.
- **The same static keys.** Each side presents the static key it presented in the session's first
  handshake and checks that the remote key equals the one it holds. A mismatch aborts the rekey,
  counted in `noise_handshake_failed`, and the current session stands. A rekey cannot change who is
  on the link.
- **No credential and no verifier.** A rekey's payloads carry no credential (`L = 0`). A receiver
  treats one as a failed handshake. The verifier is not asked again, and the subject carries over
  (§6.9).
- **A rekey on UDP** takes the next counter and passes the responder's counter check like any first
  message (§7.2). Its `fresh` bits are clear.
- **The switch.** The new session waits in the handshake slot, unacknowledged on the initiator and
  pending on the responder. **The initiator sends on its unacknowledged session as soon as its
  confirmation is out**, which amends reference/23 §4 initiator step 6 (frames on the old session
  until the acknowledgement): the confirmation precedes every later frame, so the responder promotes
  the new session before any of them arrives, and in-order traffic loses nothing at the switch. No
  previous session is kept (§10.2); a frame sealed under the old keys that arrives after the switch
  is counted in `noise_stale`, which on an ordered carrier does not happen.
- **When the unacknowledged state begins.** The initiator enters it only after its last handshake
  message: on IK and IKpsk2, once the responder's second message has arrived and verified, which the
  responder sends only after its own verifier accepted the initiator; on XXpsk3, once its verifier
  has accepted the responder and the third message is out. So on a first contact nothing is sealed
  under the new session before then, and the link still reports `up` only after the acknowledgement
  (§6.6).
- **An abandoned rekey is a session boundary** for both roles *(erratum 2026-12-26, corrected by
  the erratum of 2026-12-27, §16)*: when the initiator abandons its unacknowledged session, it
  discards its current session too, the link goes down and re-handshakes with `fresh` set. A
  responder whose pending session is discarded unconfirmed keeps its current session, and the
  initiator's fresh handshake is a session boundary on the responder when it becomes current.
  Neither role falls back to a discarded session.

Each side therefore holds the remote static key (32 B) for as long as the link has a session.

### 6.8 Out-of-band checks (informative)

An application may verify a peer's static key out of band before it trusts it: a key or code printed
on the device's label, a QR code, an owner's approval in an app. That is the application's concern
(the out-of-band ruling). The binding carries no field for it, defines no type for it and keeps no
state for it.

### 6.9 The subject: `verify`

- **The call.** `verify(static_key, credential) → subject | refusal`, asked at the point §6.6 names
  in each handshake. `static_key` is the remote static key in X25519 form (32 B). `credential` is 0
  to `C` bytes, borrowed for the call. Nothing else crosses the seam. Its spelling is host API and
  #1994's.
- **What the policy checks**: that the credential, if it names a key, names this X25519 static key,
  the one the handshake proved. A credential that names an ed25519 key is mapped by §6.2 first.
- **What it returns**: a subject token, or a refusal. **The library ships no default verifier.** The
  application supplies one. A link configured for this binding MUST have a policy, so no frame is
  delivered under an unverified identity. Trust on first use is shown by the example of #1996, whose
  pin store is the example's own, not the library's.
- **What it holds is not the library's.** Anchor sets, peer lists, grants and revocation records are
  the policy's own state, drawn from the policy's own source (for example the CWT/COSE_Sign1 Ed25519
  verifier policy module, #1995, which is optional and outside core), or the application's. The
  library holds none of it, and does not know how a grant was obtained.
- **Where the subject lives**: in the handshake slot from acceptance until the session is promoted
  (§6.6), then in the link's state (a connection's, on a WebSocket listener), with the remote static
  key, until the link's last session ends, across every rekey. A rekey asks no verifier and leaves
  the identity in place (§6.7). The
  link answers it for every frame it delivers (`transport_t::peer_subject`), and the terminus hands
  it to `graph_hooks_t::subject_lookup` as the caller context, where the ACL judges it (ADR-0018).
  This replaces reference/23 §10's fixed per-link subject.
- **The door and the terminus judge the same subject** (maintainer decision 2026-12-25, recorded on
  #3347). On a node that relays an operation onward through a mount, the forward gate (the door) and
  the terminus both judge `subject_for(inbound)`: the verified per-peer subject from `verify` when the
  inbound link has one, and the inbound link's name otherwise. A forwarded operation therefore gets
  the same verdict at the door as it would at the terminus of that node, and no path through a mount
  judges a weaker subject than the one the link proved.
- **It is never sent.** No frame, record or read carries it.
- **It is not an address.** An identity derived from a credential, such as a role or a name, is a
  subject only: it is not `peer_named` and never an addressing fact (ADR-0082).

### 6.10 Revocation: `revoke`

`revoke(static_key)` is the policy's call into the binding. It ends, at once, every session bound to
`static_key` on every Noise link of the node. The policy decides when: a peer revoked, or an anchor
removed, in which case the policy computes which peers' grants depended on it and calls `revoke` for
each.

**What it does.** For each Noise link, and on a WebSocket listener each accepted connection, whose
held remote static key equals `static_key`, **or whose handshake slot holds a proven remote static
key equal to it** (a verified identity awaiting promotion, §6.6), each a 32-byte compare:

1. what is bound to `static_key` is discarded, its keys wiped, exactly as reference/23 §7's
   `reject_after` discards them: the current session when its remote static key matches, and the
   handshake slot, with the session it holds, when its key matches. A session or handshake bound
   to another key is untouched *(erratum 2026-12-27, §16)*;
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
4. a handshake in flight whose remote static key is already known (an IK first message, an XXpsk3
   third message, or any later step) is abandoned with the sessions, including a first handshake
   whose only record of the key is its handshake slot: a responder waiting for the confirmation is
   never promoted after `revoke` returns. One whose remote key is not
   known yet cannot be for this key until it proves one, and then meets `verify`.

**The next handshake is refused by `verify`, not by the binding.** The binding keeps no deny list. A
policy MUST make `verify(static_key, …)` refuse **before** it calls `revoke(static_key)`. In that
order no handshake can slip between the two: one verified before the policy changed is still in the
link's slots, and `revoke` discards it; one verified after is refused. A refused handshake is
counted in `noise_identity_refused` and answered with nothing (§9.3).

**Ordering against frames in flight.** `revoke` takes each link's lock, the same lock the receive
path holds while it decrypts a datagram, and the same one a send holds while it seals. The receive
path releases it before it hands the frame to the router: **no link lock is held across router
delivery**, so `revoke` never waits on a delivery and a delivery never waits on `revoke`.

- **No frame is decrypted after `revoke` returns.** Once a link's sessions are discarded, a datagram
  for them fails as reference/23 §5 says (`noise_stale`, or `noise_decrypt_failed`), and nothing is
  sealed to `static_key` on any link.
- **A frame already decrypted may still be delivered**, after `revoke` returns as well as before. It
  was judged, and is delivered, under the subject it arrived with. `revoke` does not reach into the
  router.
- A datagram already handed to the carrier before `revoke` is not recalled: it is ciphertext under
  keys that no longer exist.
- `revoke` is not atomic across links. Each link is cut under its own lock, and the guarantee is the
  one above: when it returns, no link decrypts or seals for that key.

**No timer.** `revoke` is an event. It runs on the policy's thread, synchronously, and arms nothing.
Nothing it does waits for `now`.

**How the binding finds the sessions: a walk, not an index.** The `security_noise` module, not core,
keeps every Noise link it builds on one intrusive list (a two-word hook per link, one head per module
instance). A WebSocket listener is on that list once, and `revoke` walks its accepted connections
through the listener's own slot table. `revoke` compares each held remote static key, and the
proven remote static key in each handshake slot.

**A revoked device still holds the fleet PSK.** On the device family, a revoked peer's first
messages still pass the MAC, so each of its IKpsk2 attempts costs the responder two Diffie-Hellmans
before `verify` refuses it. That is bounded by the peer's own retry schedule. Replacing the PSK on
the remaining devices restores the pre-DH refusal for it.

- **Cost**: one 32-byte compare per Noise link or connection, plus the lock, per call. Revocation is
  a control-plane event, rare, and the walk never touches a data path.
- **RAM in the library**: a two-word hook per Noise link (8 B on a 32-bit target) and one list head per
  `security_noise` instance, all in the module, none in core. Nothing per tracked key: the remote
  static key each link already holds for the rekey check (§6.7) is what is compared.
- **An index** (static key → sessions) would make `revoke` independent of the link count, at the
  cost of an entry per session and a structure to maintain on every handshake and close. Not
  proposed: the population of Noise links on a node is small, and the hot path stays
  population-independent either way (§16 Q17).
- **RAM per tracked key in the policy** is the policy's, from its own source: about 48 B per peer
  for a key, a revocation record and a role reference, and about 40 B per trust anchor. On a NARROW
  device with 8 peers and 4 anchors, about 550 B, outside the library's budget.

## 7. Part C: the PSK patterns, and the RFC-0033 amendment

**Normative**, at acceptance in reference/23 (§11.1). This is RFC-0033 **Amendment 3**: it deletes
NNpsk0 and puts XXpsk3 and IKpsk2 in its place, on both carriers.

### 7.1 What changes, and what does not

- **Deleted**: the NNpsk0 pattern, its protocol name, its two handshake messages (58 and 50 bytes),
  its payload layout, and its Appendix A vectors. No shim, no transition period: a link is either on
  this binding or not conforming (the device-family ruling).
- **Kept as they are**: the prologue, the PSK and every rule about it, the transport messages,
  nonces, replay window, key phase, the `now` deadlines and retransmission on UDP,
  the counter, the mark and its reset and clear rules, the slots, silent failure, the reports, the
  generation rule, the WebSocket carrier and its admission.
- **Changed**: where the PSK is proven before public-key work (the first-message MAC, §7.2,
  replacing NNpsk0's first tag), what the session authenticates (a verified device key as well as
  the fleet), and where the subject comes from (§6.9).

### 7.2 The first-message MAC and the counter: the PSK before any Diffie-Hellman

XXpsk3 mixes its PSK in the third message and IKpsk2 in the second. Neither lets a responder check
the PSK before public-key work (RFC-0033 §7). The binding therefore adds the gate RFC-0033 §15 Q5
noted:

```
T = counter (u64 LE, 8) ‖ mac (16)
K_mac = HMAC-SHA-256(key = PSK, message = "Tracer over Noise v1 first-message MAC")   (38 ASCII bytes)
mac   = first 16 bytes of HMAC-SHA-256(key = K_mac, message = type ‖ Noise message ‖ counter)
```

- Every XXpsk3 and IKpsk2 first message (`0x18`, `0x28`), a client's claim included, ends in `T`.
  No other message has it.
- `K_mac` depends only on the PSK, so it SHOULD be computed once per PSK, not per link or per
  message. The reference implementation keeps it with the PSK in a node-level `psk_t` (§10.2).
- The **counter** keeps reference/23 §4's meaning and rules unchanged: it strictly increases across
  an initiator's attempts under one PSK, rekeys included; retransmissions of one attempt are
  byte-identical; it comes from an application seam. It is in clear, authenticated by the MAC.
- **The responder's order**, which is normative, replacing reference/23 §4 responder steps 1–3 for
  first messages:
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
  bytes, and no public-key operation. A replayed first message stops at the counter. That is
  NNpsk0's property, kept.
- **The mark** is reference/23 §4's: one per link on UDP. It resets when the PSK is replaced and the
  application can clear it. On a WebSocket there is none: the first-message MAC covers the
  connection's challenge, and the counter is scoped to the connection *(Amendment 2, 2027-01-01)*.

### 7.3 Pattern and key lifetime on a device link

- A device link holds a session keyed by the device's static key and the PSK. The subject is the
  verifier's (§6.9).
- **Replacing the PSK** resets the mark (reference/23 §4) and does not change any static key. A
  session already up keeps running until its next rekey, whose IKpsk2 handshake needs the new PSK on
  both sides.
- **Replacing a device's key** is a new identity. Its peers' IK attempts with the stored old key
  fail silently (§9.3), and the peer's application clears the stored key to make a first contact
  (§7.6).

### 7.4 Retransmission and the peer address on UDP

reference/23 §4's retransmission rules hold, extended to three messages:

- **Initiator.** It retransmits its stored first message, byte for byte, on the retry deadline while
  no valid second message has arrived. On XXpsk3, after it has sent the third message, while the
  session is unacknowledged it resends the stored third message and then an empty confirmation on
  each retry deadline.
- **Responder.** A first message byte-identical to the one behind the handshake in flight **and from
  the same source address** is answered with the stored second message, counted in
  `noise_retransmits`, before the MAC and counter checks (the counter now equals the mark). From any
  other address it is dropped and counted in `noise_stale`. A third message identical to one already
  processed is dropped and counted in `noise_retransmits`; the confirmation that follows it does the
  work. To tell a byte-identical repeat from any other third message, the responder may keep a
  32-byte hash of the processed third message in the handshake slot, for the handshake only, not at
  rest *(erratum 2026-12-26, §16)*.
- **No amplification toward a stranger.** A second message is sent only to a first message whose MAC
  verified and whose counter was fresh, or to its byte-identical retransmission from the same
  address. A second message can be larger than the first (`98 + L` against 73, or `50 + L` against
  `122 + L`), but only toward a PSK holder at the address it used, so a spoofed source address
  reflects nothing. This replaces RFC-0033 §6.7's "never larger than what it received", which a
  credential breaks.
- **Peer address**: reference/23 §4's rule stands. Only an authenticated transport message moves it.

### 7.5 The WebSocket carrier

reference/23 §13 holds for every XXpsk3 and IKpsk2 first message, a client's claim included, with
"the PSK proof" read as "the first-message MAC and counter checks" (§7.2):

- The **pre-proof bound** (§13.2) is the largest first message the endpoint accepts: 73 bytes for
  XXpsk3, `122 + C` for IKpsk2, and `98 + C` where a client endpoint also accepts IK (§8).
- **§13.8** (admission, the connection lifetime) applies to XXpsk3 and IKpsk2 unchanged apart from
  that reading. It no longer says "NNpsk0 only". Its counter mark per PSK is replaced by the
  listener challenge *(Amendment 2, 2027-01-01)*.
- **No retransmission** on this carrier (§13.5): a duplicate first message is dropped and counted in
  `noise_retransmits`, and nothing is answered, because only the path can duplicate one.

### 7.6 How an initiator learns its peer's static key for IK

**Normative.** An IK-pattern initiator takes the responder's static key, in X25519 form, from the
application, through the link's host API, when it starts an attempt. The library keeps no store of
peer keys beyond the one a link holds while it has a session (§6.7).

**Pattern selection.** An initiator that the application has given a key for the peer uses its
family's IK pattern; one without uses the first-contact pattern. A responder accepts both (§6.1).

**No automatic downgrade.** An IK attempt that never completes is not retried as a first contact by
the binding. A peer that changed its key, or that does not hold the key the initiator was given,
looks exactly like an absent peer (§9.3). The application decides when to stop supplying the key and
make a first contact, which then meets `verify` again (§16 Q10).

*Informative.* Where the application gets the key is its own business and the policy's: from a first
contact whose `verify` it accepted, from a credential that names the key, or from provisioning, such
as an ed25519 key read from `:identity` over a path it trusts and mapped by §6.2.

## 8. Admission and resources for the client family on the WebSocket carrier

This section answers reference/23 §13.11's four demands for the client family. A client's claim is
XXpsk3, so it is admitted exactly as §7.5 admits the device family: the first-message MAC and the
counter before any public-key work, the slot draw after them, and, in place of a counter mark, the
connection's challenge under the MAC (§13.8; Amendment 2, 2027-01-01). An endpoint binds one PSK
(reference/23 §13.4), so a device that admits both claims and devices on WebSocket does so on two
endpoints. Where the application gets a claim PSK is its own business. The rest of this section is
about IK, the one pattern with no PSK. It replaces §13.8 for IK. The rest of reference/23 §8 holds.

**Nothing can be proven before public-key work on IK.** IK's first message proves the initiator's
key only after `es` and `ss`. A responder that accepts IK spends public-key work on any party that
can open a connection, and the bound on it is the server's admission limit and the order below, not
a secret (§9.2).

**IK order.**

1. Size and type, with a pre-proof bound of `98 + C`.
2. The duplicate check.
3. `es`, `ss` and the tag check, computed without drawing a slot. A failure is counted in
   `noise_handshake_failed` and touches no state.
4. The verifier (§6.6). A refusal touches no state.
5. The application's **admission hook**, when installed: host API that may refuse a newcomer on the
   application's own clock or count. A refusal closes the connection.
6. **The slot draw**, from the connection's own source. Exhaustion refuses the newcomer as §13.8
   says: no second message, the connection closed, no existing session evicted.
7. The ephemeral key, `ee`, `se` and the second message. The bound becomes `max_frame + 25`.

**Counter scope: none for IK.** IK carries no counter. A session is scoped to its connection
(§13.6). A first message replayed on another connection cannot be finished by the replayer and costs
what a fresh one from anyone costs. Within a connection only the path can replay, and the path can
already close it.

**Connection lifetime.** §13.8's table with one substitution: "no first message passed the checks by
`first_message`" reads "no handshake reached its proof by `first_message`", the proof being the MAC
and counter checks for XXpsk3 and IK's first message accepted by the verifier.

**Slots, for every pattern on a WebSocket connection.** The current session (and a previous one
where the build keeps it); a **handshake slot** while a handshake runs, drawn at the slot-draw point
and at each rekey and returned when the handshake ends (a rekey refused for exhaustion keeps the
current session until `reject_after`, §16 Q11); and the remote static key and the subject for the
life of the connection. No handshake message is stored on this carrier, and the credential is never
copied: it is read where it was decrypted in place, during the verifier call.

## 9. Security considerations (informative)

### 9.1 What the binding gives

- **Mutual authentication of static keys**, forward secrecy for the session (`ee`), and in the
  device family **proof of the fleet PSK** on top (in a client's claim, of the application's claim
  PSK). A device that leaks the PSK no longer impersonates other devices: it holds only its own
  static key.
- **Identity hiding.** A first contact encrypts both static keys and credentials, the initiator's
  against active attackers and the responder's against passive ones. An IK pattern encrypts the
  initiator's against anyone without the responder's static secret. The path sees types, sizes,
  timing and, in every XXpsk3 and IKpsk2 first message, the clear counter.
- **The counter is visible.** In NNpsk0 it was encrypted. An initiator that uses its wall clock as
  the counter discloses it to the path. One that uses a boot counter discloses its reboots.
- **A credential means what the policy says.** The binding proves possession of a key; a policy that
  ignores the credential, such as #1996's trust-on-first-use example, leaves it unread.

### 9.2 Denial of service

- **Every XXpsk3 and IKpsk2 first message keeps NNpsk0's property**, a client's claim included: no
  public-key work and no state for a sender without the PSK, nor for a replayed first message
  (§7.2).
- **A client's later IK sessions cannot.** IK costs a responder two Diffie-Hellmans before the
  verifier and three more after. On a software X25519 on a 160 MHz RISC-V part that is milliseconds
  to tens of milliseconds each (to be measured, §13). The bound is admission: one handshake per
  connection, the server's connection limit, `first_message`, the slot draw that refuses newcomers,
  and the optional admission hook on the application's clock. Nothing evicts a session.
- **No `mac1` for IK and no cookie.** WireGuard's `mac1` is keyed by the responder's public key,
  which `:identity` serves to anyone, so it would stop only scanners that never read it. A cookie
  needs a reply in clear and a rotating secret, so a clock.

### 9.3 A changed key looks like an absent peer

Every refusal is silent, including a verifier's. An initiator whose stored key is stale, or whose
credential the responder now refuses, sees only a handshake that never completes, and the
responder's `noise_identity_refused` and `noise_handshake_failed` are the operator's signal. This is
reference/23 §9's choice, kept: a reply would tell a prober what it reached.

### 9.4 Relays are per hop

A relay is a Tracer node, and every session of this binding ends at a Tracer node (ADR-0045 Decision
5; reference/23 §1). A client that reaches a device through a relay runs one Noise session to the
relay, and the relay runs its own, as a WebSocket dialer for example, to the device. The device
authenticates the relay node: the subject it sees is the relay's, not the client's. Through the
relay's mount, the client's reach narrows to what the device grants the relay node, intersected with
what the relay grants the client. Nothing in this binding is end to end through a relay, and a relay
can read and write what it forwards.

A claim through a relay is therefore a claim of the relay node, unless the application runs its own
end-to-end check above the link layer, which is outside this binding.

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
| IK (client session) | 98 + 50 = **148 B** | 148 + 2L |
| XXpsk3 (client claim) | 73 + 98 + 66 = **237 B** | 237 + 2L |
| NNpsk0, deleted, for comparison | 58 + 50 = 108 B | — |

A device link-up costs 64 bytes more than NNpsk0's, once per session. A rekey carries no credential,
so it stays 172 B. With a device credential of 380 B, a claim is about 620 B of handshake. On a
WebSocket each message adds its 2–10 byte header, plus 4 bytes of mask from a client. Transport
frames are unchanged at 25 B: +39% at 64 B, +2.4% at 1 KiB, +0.6% at 4 KiB, +0.15% at 16 KiB. No
credential ever travels per frame.

### 10.2 RAM per link or connection

Computed from #3336's implementation and asserted at compile time (commit a148bf604,
`bench_noise_arms.cpp`, under its PSA guard), for ESP32-C6 (rv32) with the PSA crypto backend. No C6
run has measured it yet. The block a link keeps at rest:

| item | contents | computed |
| ---- | ---- | ---- |
| current session | two 4-byte PSA key ids, the send nonce, the highest accepted nonce and the 64-bit replay window (three u64), three flag bytes: 35 B, padded to the u64's 8-byte alignment | 40 B |
| remote static key | for the rekey check (§6.7) and the `revoke` walk (§6.10) | 32 B |
| subject | the verifier's token and its length byte | 33 B |
| padding | to the block's 8-byte alignment | 7 B |
| **at rest** | | **112 B** |

- **The pin.** The ESP32-C6 build with the PSA backend carries
  `static_assert(link_t::state_bytes() <= 112)` on this block (a148bf604): 112 B, computed and
  asserted at compile time, with no headroom, against the NARROW budget of 256 B per link at rest. Any
  growth needs a ruling, not a re-pin.
- **Outside the block**, in the link object: the responder's mark on UDP (8 B; on a WebSocket
  endpoint the challenge seed in its place, Amendment 2), the hook of the Noise link list `revoke`
  walks (two words, 8 B on rv32, §6.10), and the held-refused bit (§6.6) in an existing flags byte.
  A UDP link therefore keeps 112 + 8 + 8 = 128 B at rest, block and link object together. The hook
  is two words rather than one pointer because one pointer would need a new virtual on core's
  `transport_t` for a key type core does not know, and the walk is control-plane only *(erratum
  2026-12-26, §16)*. The 112 B block and its pin do not include the hook and are unchanged.
- **A backend that holds raw keys** instead of PSA key ids stores two 32-byte keys in the session,
  56 B more.
- **No previous session**, on any profile: a session that a rekey replaces is discarded when the new
  one becomes current (§6.7). reference/23 §6 allows a build to keep none, and every profile does.
- **The PSK and its `K_mac`** live in one node-level `psk_t` in the application's key store, one per
  PSK and never per link. A link borrows it through the host seam `psk(ref) -> const psk_t*` and keeps
  no PSK or MAC key of its own (§7.2).

While a handshake runs (estimated, not yet measured):

| item | contents | about |
| ---- | ---- | ---- |
| handshake slot | ephemeral key, `ck`, `h`, `k`, remote `e` and `s`, then the unacknowledged or pending session and the verified subject awaiting promotion (§6.6); on a UDP responder, optionally the 32-byte hash of the processed third message (§7.4) | 290 B, plus 32 B with the hash |
| stored handshake messages, UDP only | initiator: first (73 or `122 + L`) and XXpsk3 third (`66 + L`); responder: second (`98 + L` or `50 + L`) | up to about 300 B at `C` = 256 |
| pre-proof reassembly, WebSocket | the largest first message accepted: 73 B (XXpsk3) up to `122 + C` (IKpsk2) | 73–634 B, transient |

- The static secret is per node, not per link, and a host that runs X25519 behind its crypto seam
  keeps it out of the library.
- The `:identity` record grows by `12 + L` bytes, once per node.
- **NARROW** (16 KB class): `C` lowered at build time (256 by default), the handshake slot and stored
  messages held only while a handshake runs. The 112 B block per link at rest (128 B per UDP link with
  mark and hook), and about 700 B per link at the
  peak of a UDP first contact. NNpsk0's link held about 300 B for its life. Holding the handshake
  slot for the link's life instead would cost about 400 B at rest and be over budget (§16 Q11).
- **MID / WIDE**: `C` of 512, and a larger `W` where reordering is deep. No previous session here
  either.

### 10.3 CPU

- **Per frame**: one ChaCha20-Poly1305 seal or open, unchanged.
- **Per handshake**, X25519 operations including key generation: a first contact, 4 on each side; an
  IK pattern, 5 on the responder (2 before the verifier) and 4 on the initiator. NNpsk0 took 2 on
  each side. Every XXpsk3 and IKpsk2 first message adds two HMAC-SHA-256 for the MAC. A policy adds
  its own, typically one or two ed25519 verifications per credential. Paid per session and per
  rekey, never per frame.
- **Code**: X25519, ChaCha20-Poly1305, SHA-256 (already built for NNpsk0, which this replaces), and
  SHA-512 for §6.2, which an ed25519 build already has.

## 11. Normative pages that change

### 11.1 reference/23 (normative annex)

The page is rewritten around three patterns. Section by section:

- **Header and §The pattern**: the three patterns and their families (§6.1, §6.4) replace NNpsk0.
- **§Terms**: gains the terms of §4. **§What this page does not fix**: the "later bindings" bullet
  goes; it gains the spelling of `verify` and `revoke`, how the application supplies a peer key, the
  admission hook, `C`, and the credential format, as host or policy choices.
- **§1**: "this pattern" reads "these patterns".
- **§2**: protocol names and payloads are §6.4–§6.5; the first-message MAC is §7.2; the PSK,
  prologue, primitives, hazards and the all-zero rule stay, the last applied to every
  Diffie-Hellman.
- **§3**: the type table is §6.5's; `0x01` and `0x02` are retired. "Below 58 bytes" reads "below its
  largest handshake message".
- **§4**: the procedure is §6.6, §7.2 and §7.4. The counter, mark, acknowledgement and roles stay.
- **§6**: a rekey uses the family's IK pattern with the same keys and no credential; the initiator
  sends on its unacknowledged session once its confirmation is out, and no previous session is kept
  (§6.7, §10.2). §4 initiator step 6 changes to match.
- **§8**: the handshake slot and stored messages are §10.2's; the PSK and `K_mac` are a node-level
  `psk_t` borrowed through `psk(ref)`, never per link; "before the PSK is proven" is §7.2's.
- **§10**: the Subject bullet is §6.9's, and a new paragraph carries `revoke` (§6.10).
- **§11**: `noise_identity_refused` (§11.2).
- **§12**: security considerations are §9's, merged.
- **§13**: §13.2's 58-byte bound and §13.8's "NNpsk0 only" read as §7.5 says; §13.11 is replaced by
  §8; §13.12's vectors are re-based on IKpsk2 (§13.2 below). §13.1, §13.4 and §13.10 are rewritten
  per hop: a board serves a browser directly, or dials a relay node, which terminates the session;
  the end-to-end-through-an-intermediary text and the pairing of two connections by an intermediary
  are removed (§9.4, §11.4).
- **Appendix A**: replaced by this RFC's Appendix A.

### 11.2 reference/05 (normative annex)

- **§The node-identity record**: §5.1's layout and worked bytes, and §5.2's rules.
- **§The seam census record**: the `:stats.link.<child>` noun list gains `noise_identity_refused`: a
  handshake whose remote static key and credential the verifier refused. Every other Noise noun
  stays.

### 11.3 v1 §3, the index, informative pages, the glossary and records

- **`docs/spec/v1.md` §3**: the reference/23 bullet's NNpsk0 description (pattern, 58 and 50 bytes,
  "PSK proof") is rewritten: "XXpsk3 for a first contact and IKpsk2 for link-up and rekey between
  devices, XXpsk3 for a client's claim under an application-supplied PSK and IK afterwards on the
  WebSocket carrier, every carrier per hop, all on the node's ed25519 key in X25519 form, with the
  credential in the handshake payload, the PSK proven by a first-message MAC before any
  Diffie-Hellman, and the subject from a verifier policy (RFC-0038)". `docs/spec/index.md` keeps its
  page list.
- **`CONTEXT.md`**: the **Node identity** line gains "and an optional opaque credential".
- **Informative**: `docs/concepts/security/identity.md`, reference/10 (`security_noise`),
  reference/19, the ESP-IDF noise example page.
- **RFC-0033**: status key `superseded-in-part-by: RFC-0038`, and a pointer section "Amendment 3,
  see RFC-0038 §7".
- **ADR-0086**: a dated note on Decision 8's pattern list only (in this RFC's pull request, §11.4).
  Its Decisions 4, 5 and 7 are unchanged (§16 Q13).
- **RFC-0011 and RFC-0033**: their status keys point to this RFC (in this RFC's pull request).

### 11.4 Records this RFC contradicts, said explicitly

- **ADR-0086 Decision 8 as amended** reads "NNpsk0 when it carries a PSK only". After the
  device-family ruling it reads: "XXpsk3 for every first contact, under the fleet PSK between
  devices and an application-supplied PSK for a client; then IKpsk2 between devices and IK for a
  client; all on one framing, on the node key". NNpsk0 and plain XX are gone.
- **RFC-0033 as a whole**: its pattern is deleted. Its §2.1 premise (a recovery contact before any
  identity exists) is now served by XXpsk3 under a policy the application supplies (trust on first
  use, as #1996's example shows, being one), which needs both devices to have keys; every device that
  runs this binding has one.
- **RFC-0033 §7**: the counter and flags leave the first payload (§6.5), KK is not specified, and
  §13.8 is replaced for the client family (§8).
- **RFC-0033 §6.7 and reference/23 §12.7**: "a responder never sends more than it received" does not
  hold with a credential; §7.4's address rule replaces it.
- **ADR-0086 Decision 3** says the default verifier policy is trust on first use, **Decision 5** that
  anchored names ship as a default verifier policy in an integration module, and its
  **Consequences** that the anchored-name policy is the shipped default on ESP-IDF and host. The
  library ships no default verifier (maintainer decision 2026-12-25, recorded on #1994 and #3336):
  the application supplies one, and #1996's example shows trust on first use. ADR-0086 carries
  dated notes under Decisions 3 and 5 and in its Consequences (in this RFC's pull request).
- **RFC-0033 Amendment 2 (reference/23 §13.1, §13.4, §13.10)** describes a browser reaching a node
  end to end through an intermediary that it does not trust, and a dial-out responder whose
  connection an intermediary pairs with another. Withdrawn: the WebSocket carrier is per hop. The
  far end of a connection is a Tracer node that terminates the session, a relay node included
  (§9.4).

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
- **Host API** (not wire): `graph_t::set_identity` gains a credential argument; the Noise link
  config gains the family, the accepted patterns, the static-key reference, the peer's static key
  for IK and `C`; the admission hook (§8); the held-refused release (§6.6); `verify` and `revoke`
  are #1994's seam; `security_noise` keeps its list of Noise links (§6.10). Each PR adds its
  changelog fragment.

## 13. Slices and conformance

### 13.1 Slices

| Slice | Contents | Gate |
| --- | --- | --- |
| S0 | This RFC, the §16 decisions, Appendix A's vectors, ADR-0086's dated Decision 8 note and the status keys of RFC-0011, RFC-0033 and ADR-0086 (in this PR). | maintainer approval (2026-12-25) |
| S1 | reference/05, the reference/23 rewrite, v1 §3, CONTEXT.md, informative pages, RFC-0033's and ADR-0086's notes (§11). | docs build |
| S2 | The `:identity` credential in core and every reader; the `tlv-types` vectors. | core-ci |
| S3 ([#1994](https://github.com/avatarsd-llc/libtracer/issues/1994)) | The verifier seam. The library ships no default verifier; trust on first use is shown by the example of [#1996](https://github.com/avatarsd-llc/libtracer/issues/1996). | core-ci; write-path bench unchanged with no policy |
| S4 ([#3336](https://github.com/avatarsd-llc/libtracer/issues/3336)) | XXpsk3 and IKpsk2 in `security_noise` on UDP and WebSocket, host and ESP-IDF; §6.2's map; `revoke` (§6.10); NNpsk0 deleted with its code, example and vectors; the runner replays Appendix A. **Acceptance includes: a revoked peer's live session ends, on UDP and on a WebSocket; its next IKpsk2 is refused; a forwarded operation through a mount gets the same verdict at the door as at the terminus (§6.9); no frame is decrypted after `revoke` returns, a frame already decrypted may still be delivered, and no link lock is held across router delivery (§6.10); a first handshake with a revoked key that awaits promotion is cut and never promoted (§6.10); a DIAL link to a revoked or refused key goes `dormant`, held refused, and does not re-dial until the application releases it.** | core-ci; ESP size and stack gates; RAM against §10.2; handshake time on silicon |
| S5 ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)) | The per-hop WebSocket carrier: a board to a browser directly, and a board dialing a relay node; XXpsk3 claims and IK on it; the `ws-*` cases re-based. | core-ci |
| S6 ([#2297](https://github.com/avatarsd-llc/libtracer/issues/2297)) | The browser client. | the browser-family vectors |
| S7 ([#1995](https://github.com/avatarsd-llc/libtracer/issues/1995)) | The CWT/COSE_Sign1 Ed25519 verifier policy module, optional and outside core. | its own tests |

### 13.2 Conformance vectors

**`noise/`**, in this PR (Appendix A): `ed25519-to-x25519`, `xxpsk3-first-contact`,
`ikpsk2-link-up`, `ikpsk2-rekey`, `xxpsk3-browser-claim`, `ik-browser-session`, and
`psk-first-message-mac` (for each of the three XXpsk3 and IKpsk2 first messages, a good one and six
refused before any Diffie-Hellman: a bad MAC, a bad counter or ephemeral byte under the MAC, another
PSK, a changed type, a replayed counter).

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
- A verifier refusal on each side and in each pattern: counted, nothing sent, no slot drawn before
  an IK responder's verifier, and a WebSocket initiator closes.
- The subject reaches `subject_lookup` for every frame across a rekey, and is gone when the link's
  sessions end.
- On a relaying node, an operation forwarded through a mount gets the same verdict at the door as the
  same operation gets at the terminus: both judge `subject_for(inbound)`, the verified subject when
  the link has one and the inbound link name otherwise.
- On UDP, a retransmitted first message from another address is not answered; a lost second or third
  message is recovered by retransmission.
- An IK attempt to a peer with a changed key never completes and never falls back to a first
  contact.
- Client-family exhaustion refuses the newcomer and evicts no one; pre-proof bounds hold at 73
  (an XXpsk3 claim) and `98 + C` (IK).
- `revoke` on UDP: the link goes down, its generation advances, the peer's subscriptions are
  evicted, nothing is sent to the peer, and its next IKpsk2 is refused by `verify`
  (`noise_identity_refused`).
- `revoke` on a WebSocket: the connection closes, other connections of the listener are untouched.
- `revoke` against frames in flight: after it returns, no datagram from the key is decrypted and
  none is sealed to it; a frame decrypted before it may still be delivered; no link lock is held
  across router delivery; a handshake verified just before the policy changed is discarded, not
  completed; a responder whose first handshake with the key waits for its confirmation (the key only
  in its handshake slot) is cut and never promoted.
- `revoke` of a key with no session changes nothing and costs one walk.
- A DIAL link whose verifier refuses the responder, or whose peer was revoked, goes `dormant` held
  refused: no attempt on a retry deadline, for a standing binding or for an operation, and no
  X25519, until the application releases it.
- The key map refuses a mixed-order key exactly as libsodium does (`ed25519-to-x25519`).

## 14. Alternatives considered

- **Keep NNpsk0 beside the identity patterns.** Ruled out by the device-family ruling: two
  device-to-device bindings, and a PSK-only one in which every device impersonates every other.
- **XXpsk3 and IKpsk2 without the first-message MAC.** Rejected: anyone, and any replay, would make
  a device do public-key work. RFC-0033 §15 Q5 noted the MAC as the only remedy.
- **The counter inside the encrypted payload, as NNpsk0 had it.** Impossible before a
  Diffie-Hellman in these patterns: the payload key needs one.
- **A different PSK position** (`XXpsk0`, `IKpsk1`). The device-family ruling names psk3 and psk2.
  Neither position gives a pre-DH check (RFC-0033 §7), which the MAC supplies anyway.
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
- **The client family over UDP now.** Not proposed (§16 Q1).
- **A normative credential format.** Rejected by ADR-0086 Decision 2. The credential is opaque to
  the library.

## 15. What would falsify this RFC

1. **A third Noise implementation disagrees with Appendix A.** Two derivations agree today, one of
   them third-party (`noiseprotocol`). A disagreement from `snow`, or from libsodium on the key map,
   is a defect here, fixed by erratum.
2. **A published attack on sharing one key between Ed25519 and X25519**, or a flaw in §6.3's cited
   proof. Then the second key of §14 is needed.
3. **A device that cannot afford** the 112 B block per link at rest (128 B per UDP link with mark and
   hook), or about 700 B at the peak of a UDP
   first contact, or a handshake time on silicon that makes a link-up unusable.
4. **A recovery case that needs a keyless device.** A device with no key is unreachable on this
   binding until it is provisioned (§16 Q16). If a real flow cannot provision first, the binding
   needs a remedy it does not have.
5. **A credential above 512 B** that the consumer's model needs.

## 16. Decisions

The draft asked eighteen questions. The maintainer ruled on 2026-12-25 (the acceptance ruling, on
#3337) that every one goes as the draft recommended, with the specifics noted below. The
device-family and out-of-band rulings of the same day had already settled the device patterns, the
key, the credential's place, NNpsk0's deletion and the library's surface.

1. **Client family over UDP.** Not specified: XXpsk3 claims and IK are conforming on the WebSocket
   carrier only (§6.1).
2. **One key or two.** One ed25519 key in X25519 form, on §6.3's argument. The citation was checked
   against the paper, and §6.3 states what the paper proves and how far it reaches.
3. **What the verifier sees.** The X25519 static key the handshake proved. The policy checks that
   the credential maps to that key (§6.9).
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
10. **The peer key and the pattern.** The application hands an IK initiator the peer's key; IK when
    it does, a first contact when it does not; no automatic downgrade (§7.6).
11. **The handshake slot.** Drawn per handshake and returned after it (§8, §10.2).
12. **Client-family denial of service.** A claim is MAC-gated like any XXpsk3 first message. For IK:
    no `mac1` and no cookie; admission, plus an optional application admission hook before the first
    Diffie-Hellman (§8, §9.2). *(As changed below.)*
13. **The credential model and ADR-0086.** Roles from the credential map to the subject, and rights
    stay in the device's ACL, so Decision 4 holds. ADR-0086 is otherwise unchanged. *(As changed
    below: the one-delegation amendment is withdrawn.)*
14. **The credential format.** Opaque to the library. *(As changed below: the custom envelope
    appendix is deleted; a CWT signed with COSE_Sign1 is one suitable form, and #1995 is the
    CWT/COSE_Sign1 Ed25519 verifier policy module, optional and outside core.)*
15. **Instrument and window.** One RFC, carrying the NNpsk0 deletion as RFC-0033 Amendment 3 (§7).
    The window is waived by default and not invoked.
16. **A keyless device.** It is unreachable on this binding until it is provisioned with a key, and
    provisioning is the application's concern. Generating an ed25519 key needs only the entropy seam
    the binding already requires.
17. **How `revoke` finds sessions.** A walk of the `security_noise` module's list of Noise links,
    not an index (§6.10).
18. **`revoke` ordering.** As §6.10 states: the policy makes `verify` refuse before it calls
    `revoke`; no frame is decrypted after `revoke` returns, a frame already decrypted may still be
    delivered, and no link lock is held across router delivery *(as corrected below)*; datagrams
    already given to the carrier are not recalled; no deny list in the binding.

None of them puts out-of-band, label or pairing state in the library.

Added at review, before acceptance: the prime-order subgroup check of §6.2, so that the map agrees
with libsodium on every key, and the held-refused rule of §6.6, so that a link never re-dials a key
its verifier refused or its policy revoked.

**Changed by the claim-and-relay ruling (2026-12-25), recorded on #1993.** After acceptance, the
maintainer ruled:

- **A client's claim is XXpsk3 under an application-supplied PSK**, then IK for later sessions.
  Plain XX is removed from the binding, and its draft type codes `0x10`–`0x12` are reserved. A claim
  therefore gets the first-message MAC and counter (§7.2), and only IK remains without a pre-DH gate
  (§8, §9.2). Where a claim PSK comes from is the application's business, and no provenance
  mechanism is normative. Device to device is unchanged.
- **Relays are per hop.** Every claim of end-to-end protection through a relay or intermediary is
  removed (§9.4, §11.4). Through a mount, the device sees the relay node's identity, and rights
  narrow. #2296 is a per-hop WebSocket carrier: a board to a browser directly, and a board dialing a
  relay node.
- **The custom envelope appendix is deleted**, with every reference to it. The credential is opaque
  to the library; a CWT (RFC 8392) signed with COSE_Sign1 (RFC 9052) is one suitable form (§2.3).
- **ADR-0086's one-delegation amendment is withdrawn.** Only the dated note on Decision 8's pattern
  list remains.
- **#1995** is the CWT/COSE_Sign1 Ed25519 verifier policy module, optional and outside core.
- The seam is unchanged: the opaque credential, `verify(static_key, credential)` and
  `revoke(static_key)`.

The vectors follow: `xx-browser-claim` is replaced by `xxpsk3-browser-claim`, and
`psk-first-message-mac` covers the claim's first message too.

**Maintainer decision 2026-12-25, recorded on #3347.** The verified subject governs both the door
gate on a relaying node and the terminus: both judge `subject_for(inbound)`, the subject from `verify`
when the link has one and the inbound link name otherwise (§6.9). A forwarded operation through a
mount gets the same verdict as at the terminus, and #3336's acceptance includes it (§13.1, §13.3).

**Maintainer decision 2026-12-25, recorded on #1994 and #3336.**

- **No default verifier in the library.** The trust-on-first-use verifier leaves the library and
  becomes the example of #1996. The application supplies a policy (§6.9, §11.4, §13.1).
- **`revoke` ordering, corrected.** No frame is decrypted after `revoke` returns; a frame already
  decrypted may still be delivered; no link lock is held across router delivery (§6.10). #3336
  implements and tests it (§13.1, §13.3). This corrects Q18 above.
- **The verified identity is stored at promotion.** `verify`'s result waits in the per-handshake slot
  and becomes the link's identity when the session is promoted to current (§6.6, §6.9); the handshake
  slot's RAM row grows by the subject it holds (§10.2).

**Maintainer decision 2026-12-25, recorded on #3336, from #3336's implementation**
(`sec/3336-noise-patterns`,
91a8e8c07).

- **§10.2 gives the implementation's figures.** A link at rest is 112 B on rv32 with the PSA backend,
  computed and asserted at compile time (a148bf604), not yet measured on a C6: a 40-byte
  session (key ids), the 32-byte remote static key and the 33-byte subject, padded. The ESP32-C6
  PSA build pins it with `static_assert(link_t::state_bytes() <= 112)`, with no headroom. This
  replaces the estimate of about 175 B.
- **The PSK and its `K_mac`** live in one node-level `psk_t` in the key store, one per PSK and never
  per link, behind the host seam `psk(ref) -> const psk_t*` (§7.2, §10.2).
- **No previous session on any profile.** The unacknowledged or pending session lives in the
  handshake slot, and the initiator sends on its unacknowledged session once its confirmation is
  out, so in-order traffic loses nothing at a rekey switch (§6.7).

**Erratum (2026-12-26).** Two corrections that bring the text in line with behaviour already
decided; the wire surface does not change.

- **An abandoned unacknowledged rekey is a session boundary for both roles** (§6.7; maintainer
  decision 2026-12-26, recorded on [#3336](https://github.com/avatarsd-llc/libtracer/issues/3336)).
  The text said nothing about abandoning an unacknowledged rekey, so a reader could infer a fallback
  to the old session. The behaviour is that the link goes down and re-handshakes, never falling back
  to the old session. The two diverged through the 2026-12-25 no-previous-session decision above,
  implemented in [#3391](https://github.com/avatarsd-llc/libtracer/issues/3391). The same decision
  lets a UDP responder keep a transient 32-byte hash of the processed third message in the handshake
  slot, not state at rest (§7.4, §10.2).
- **The per-link list hook is two words, 8 B on rv32** (§6.10, §10.2; maintainer decision
  2026-12-26, recorded on
  [#1994](https://github.com/avatarsd-llc/libtracer/issues/1994#issuecomment-8106569394)). The text
  said one pointer, 4 B. The behaviour is two words, 8 B: one pointer would need a new virtual on
  core's `transport_t` for a key type core does not know, and the walk is control-plane only. The
  two diverged through the verifier seam of
  [#3390](https://github.com/avatarsd-llc/libtracer/pull/3390). The hook sits outside the 112 B
  block, which stays as pinned; a UDP link totals 128 B at rest with its mark and hook.

**Amendment 1 (2026-12-27).** A maintainer decision of 2026-12-27, made on the review of slice
S1 ([#3497](https://github.com/avatarsd-llc/libtracer/pull/3497)), accepts #3336's implementation
([#3391](https://github.com/avatarsd-llc/libtracer/pull/3391)) as it is on one point the text above
did not cover. The comment window is waived by default and not invoked.

- **The early send extends to a first handshake** (§6.6, §6.7). §6.7 let the initiator send on its
  unacknowledged session once its confirmation is out, on a rekey, where the link is already up. It
  applies to a first handshake too: a send is admitted once a sending session exists, and the
  link's liveness query (`link_up()` in the reference core) is the seam that reports it. The
  connection vertex still reports `dialing` until the acknowledgement, and `up` after it (§6.6).
  Anything sent early is sealed only after the initiator's verifier accepted the responder, under
  keys that mix the PSK.
- **RFC-0014 Amendment 5 is scoped on a Noise link.** Its "an operation on a link that is not `up`
  fails at once" applies on a Noise link before any sending session exists. Once the initiator
  holds an unacknowledged session with its confirmation out, an operation on the `dialing` link is
  admitted on that session.

reference/23 §1, §4 and §10 carry it.

**Erratum (2026-12-27).** Two corrections, found while slice S1 rewrote reference/23 against
#3336's implementation ([#3391](https://github.com/avatarsd-llc/libtracer/pull/3391)); the wire
surface does not change.

- **What the responder does with an abandoned rekey** (§6.7). The text said that when "the
  responder [abandons] its pending one, the link goes down and re-handshakes". The behaviour is
  that only the initiator, which abandons an unacknowledged rekey, discards its current session and
  goes down; a responder whose pending session expires or is superseded keeps its current session,
  and the initiator's next handshake, with `fresh` set, is the session boundary on the responder
  when it becomes current. Nothing is lost by it: the initiator stops sealing under the old keys
  either way. The two diverged through the erratum of 2026-12-26 above, which read the maintainer
  decision of 2026-12-26 on #3336 ("an abandoned unacknowledged rekey is a session boundary for
  both roles") as a discard on each side, while #3391, which implements that decision and tests
  it on the initiator, keeps the responder's session.
- **What `revoke` discards** (§6.10). The text said every session a matched link holds and its
  handshake slot are discarded. The behaviour is that only what is bound to the revoked key ends:
  the current session when its remote static key matches, and the handshake in flight when its key
  matches; another key's session or handshake on the same link is untouched. That is the binding
  of identity at promotion (maintainer decision 2026-12-25, recorded on #3336), as #3391
  implements it. The two diverged when #3391 implemented `revoke` per key while the text kept the
  per-link wording of the draft.

**Amendment 2 (2027-01-01).** A maintainer ruling of 2027-01-01, recorded on
[#3668](https://github.com/avatarsd-llc/libtracer/issues/3668): on the WebSocket carrier the
responder sends a challenge first, the Noise prologue and the first-message MAC cover it, the
counter is scoped to the connection, the counter mark is deleted, and the subprotocol becomes
`tracer-noise-v2`, so several initiators can share one PSK. UDP is unchanged. The text, its security
considerations and its vectors are the Amendment 2 section after §17. The comment window is waived
by default and not invoked.

## 17. Discussion

Per [GOVERNANCE.md](../../../.github/GOVERNANCE.md), the comment window is waived by default while
the project is solo-maintained. Sustained objections and their resolution are recorded here as they
arrive.

---

## Amendment 2 (2027-01-01, ruled) — on the WebSocket carrier, a listener challenge replaces the counter mark

| Field | Value |
| ---- | ---- |
| **Status** | **accepted** 2027-01-01 (maintainer ruling, recorded on [#3668](https://github.com/avatarsd-llc/libtracer/issues/3668); the subprotocol, the prologue binding and the nonce derivation by maintainer rulings of the same day on the text's review). The comment window is waived by default and not invoked. |
| **Instrument** | **Amendment.** It changes the wire surface of the WebSocket carrier of [reference/23](../../reference/23-noise-link-binding.md) §13, a normative annex of v1 §3: a new datagram type and a new input to the first-message MAC. The UDP binding is unchanged. |
| **Tracking issue** | [#3668](https://github.com/avatarsd-llc/libtracer/issues/3668), implemented in the same pull request. |
| **Amends** | This RFC's §7.2 (the mark on a WebSocket), §7.5 and §8, and reference/23 §2, §3, §4, §12 and §13, including §13.3's subprotocol. |

### Am2.1 The problem

On a WebSocket the responder keeps one counter mark per PSK across every connection of an endpoint
(§7.2, reference/23 §13.8), and the counter strictly increases across an initiator's attempts. Two
initiators under one PSK therefore share one counter space. A board whose counter is lower than the
mark, because its boot count is lower, is refused as a replay on every first handshake and every
rekey until the PSK is replaced. reference/23 said a PSK SHOULD have one live initiator per
endpoint, but the device family shares a fleet PSK, and the carrier was added for several boards
dialing one relay node. No party without the PSK can raise the mark, because the MAC is checked
before the counter, so this is a correctness defect and not a vulnerability.

On UDP the mark is right: a UDP link is one peer, and a challenge would mean answering a sender
that has proven nothing, from any source address (reference/23 §9).

A WebSocket connection is what UDP lacks: a live, ordered exchange between two ends, opened before
any Noise message. The responder can speak first on it. A nonce it sends there, carried by
the handshake's prologue and the initiator's MAC, makes a first message valid on that connection
only, so no state has to outlive the connection to refuse a replay.

### Am2.2 The change

**Normative**, in reference/23 on acceptance (Am2.6). On the WebSocket carrier only:

1. **The responder speaks first.** On every connection, as its first data message after the
   upgrade, the responder sends one **challenge**: a datagram of type `0x08` carrying a 16-byte
   **challenge nonce** (17 bytes). On an accepted connection it goes after the server's 101; on a
   dial-out responder, once the upgrade completes. It sends one challenge per connection and never
   another.
2. **The nonce is unique.** A challenge nonce MUST NOT repeat for one responder identity: under one
   PSK, and, for IK, which has no PSK, under one responder static key, across connections, endpoints
   and the responder's reboots. Uniqueness is the requirement. The library has no clock and no
   entropy source of its own.
   - The nonce is derived with a PRF keyed by a secret **endpoint seed** that is independent of the
     PSK: `nonce = first 16 bytes of HMAC-SHA-256(key = seed, message = "Tracer over Noise v1
     challenge" ‖ id)`, where the label is 30 ASCII bytes and separates this use of HMAC-SHA-256
     from every other in the binding, and `id` is a value the responder never repeats for two
     connections under one seed (in the reference implementation, the connection's slot index and
     that slot's tenancy generation, each u32 LE).
   - The seed is at least 32 bytes (256 bits), drawn from the crypto seam's cryptographic random
     source each time the endpoint starts. It MUST NOT be stored, restored or taken from a counter,
     and MUST stay secret: no frame, record, read or report carries it.
   - The endpoint keeps two seeds, the current and the previous, and each connection carries a 1-bit
     **epoch** that names the seed its challenge was derived with. When `id` could repeat under the
     current seed, the responder makes the current seed the previous, draws a new current one, and
     derives later challenges with it; an open connection keeps its challenge, and its rekeys still
     verify. Dropping the previous seed closes, first, any connection whose epoch names it (§13.6).
     *Informative:* the reference implementation's `id` is the slot index and the slot's generation,
     and generations are drawn from one counter for the whole process. It records the first
     generation under a seed and admits each later one, taken when its connection is accepted and so
     in the order generations are drawn, only while its serial distance from it grows, reseeding
     when it does not; so every generation under one seed is distinct.
   - **Lifetime.** An open connection keeps its challenge until the seed it was derived with is
     dropped, at the second reseed after the connection opened. In the reference implementation a
     seed's period is bounded by the process's generation draws, at most 2^32 of them, which every
     connection and link of the process advances: at 1,000 accepts a second process-wide a reseed
     comes about every 50 days, and a connection lasting about 100 days or more is closed at worst
     once. A deployment with long-lived links should expect that close and dial again.
   - A seed draw that fails leaves the endpoint without a usable seed: it does not start, or, at a
     reseed, it sends no further challenge and accepts no new connection until a draw succeeds. It
     never falls back to another source, a stored value or a seed it has used.
   - The seed does not depend on the PSK, so replacing the PSK changes no challenge already sent: a
     handshake on an open connection after the replacement is made under the same challenge and the
     new PSK.
   - Under one seed no `id` repeats. The nonce is a 128-bit truncation, so the birthday bound
     applies to it: among `N` nonces issued under one PSK or one responder static key, under one
     seed or several, two are equal with probability at most `N(N − 1) / 2^129`, about 2^-49 for
     2^40 connections. Two seeds are equal with probability at most `n(n − 1) / 2^257` among `n`
     endpoint starts.
3. **The challenge is in the prologue, for every pattern.** On this carrier the Noise prologue is
   the 20 prologue bytes followed by the 17-byte challenge datagram as sent (`0x08` ‖ nonce), 37
   bytes, for every handshake on the connection, rekeys included, and for every pattern: XXpsk3,
   IKpsk2 and IK. So every handshake on a connection is bound to its challenge, and a first message
   made on one connection fails its first tag check on any other, whether or not it carries a MAC.
4. **The initiator waits for it, and the MAC covers it.** The initiator sends no first message
   before it has received the challenge on the connection. Its XXpsk3 and IKpsk2 first message of
   every handshake on that connection, first handshake and rekeys alike, is also MAC'd over it:

   ```
   mac = first 16 bytes of HMAC-SHA-256(key = K_mac, message = challenge ‖ type ‖ Noise message ‖ counter)
   ```

   where `challenge` is the 17-byte challenge datagram as received (`0x08` ‖ nonce). `K_mac`, the
   trailer and the first-message layouts are §7.2's, unchanged, so no first message changes size
   and no pre-proof bound moves. On UDP the MAC input is unchanged. Because the WebSocket input
   begins with `0x08` and a UDP input with a first-message type (`0x18` or `0x28`), no MAC computed
   on one carrier verifies on the other.
5. **The counter is scoped to its connection.** The initiator's counter MUST strictly increase
   across the first messages it sends on one connection; its value on a connection's first
   handshake is free, at least 1. The responder compares a first message's counter with the last
   counter it accepted on that connection (0 on a new one): equal is a duplicate, dropped and
   counted in `noise_retransmits` (§7.5); lower is a replay, dropped and counted in
   `noise_handshake_replayed`. Both happen after the MAC and before any Diffie-Hellman. A rekey uses
   this per-connection counter.
6. **The responder's order** for an XXpsk3 or IKpsk2 first message on this carrier, replacing §7.2's
   and reference/23 §13.8's: size and type with the pre-proof bound; the MAC over the connection's
   challenge; the counter against the connection's last; the slot draw; the Noise processing and the
   verifier. A MAC failure is counted in `noise_handshake_failed`, sends nothing, changes no state
   and runs no Diffie-Hellman.
7. **No mark.** On this carrier a responder keeps no counter mark, and there is nothing to restore,
   persist, clear or reset when the PSK is replaced. reference/23 §4's mark, its persistence and its
   clear seam are UDP's alone.
8. **Other messages.** A challenge that reaches a responder, a second challenge on a connection, and
   a challenge after the initiator's first message are dropped and counted in `noise_stale`. A
   challenge of another size is counted in `malformed_rx`. On UDP, `0x08` is a reserved type and is
   counted in `malformed_rx`. The challenge is not authenticated: a changed nonce makes the MAC or
   the first tag fail, so it can only end a handshake, which any party on the path can already do.
9. **IK.** The responder sends the challenge on every connection, because it learns the pattern
   only from the first message. An IK initiator waits for it too. Its first message (`0x20`) has no
   MAC; the prologue binds it (item 3). reference/23 §13.11's IK order is otherwise unchanged.
10. **The subprotocol is `tracer-noise-v2`** (reference/23 §13.3), replacing `tracer-noise-v1`, so a
    peer on the earlier form is refused at the upgrade (Am2.3).

Nothing else moves: the transport messages, their nonces and replay window, the patterns and their
tokens, the key schedule, the session boundaries, the slots and the connection lifetime. On this
carrier the handshake hash, and with it every handshake tag, differs from the UDP binding's for the
same inputs, and the first-message MAC differs because its input begins with the challenge. The
chaining key, and so the transport keys and every transport datagram, is the same: Noise mixes the
prologue into the handshake hash only, and the challenge binds each handshake through its tags.

### Am2.3 Security considerations (informative)

- **Replay across connections.** A first message recorded on one connection and sent on another
  meets a different challenge, so a different prologue.
  - An **XXpsk3 or IKpsk2** one fails at the MAC: one HMAC-SHA-256 pair, no Diffie-Hellman, no
    slot, nothing sent. This is as cheap as a datagram with the wrong PSK.
  - An **IK** one, which has no MAC, fails at the tag of its encrypted static key. To reach that
    tag the responder has read `e` and computed `es`, **one X25519**; `ss`, the verifier and the
    slot draw all come after it. So an IK replay costs one Diffie-Hellman, no slot and no state,
    and draws no answer. Before this amendment it cost what a fresh IK first message costs: `es`,
    `ss` and a verifier call. A fresh IK first message from anyone still costs two X25519 and a
    verifier call (reference/23 §13.11); the replay is now cheaper than that.
  - Neither needs state that survives the connection, so a responder reboot reopens no window (the
    RAM-only mark of reference/23 §12.5 had one). A first message can pass on another connection
    only if that connection's nonce equals the one it was made under, which Am2.2 item 2 rules
    out.
- **Replay within a connection.** Only the path can replay there, and the path can close the
  connection anyway. The per-connection counter still stops it after the MAC and before any
  Diffie-Hellman.
- **Pre-play.** A party on the path between an initiator and the responder can hand the initiator a
  nonce of its choosing and keep the first message the initiator makes under it. That message is
  useful only on a responder connection that issues the same nonce. Uniqueness makes each recording
  good for one connection at most, and the derivation of Am2.2 item 2, a PRF under a secret seed,
  makes the nonce unpredictable, so a recording is a guess of 128 bits and is worth nothing.
- **Sending to a connection that has proven nothing.** The responder now writes to every connection
  that completes an upgrade, before any proof. On TCP that costs one nonce, one 19-byte write (23
  bytes from a dial-out responder, which masks) and no
  state before the MAC. It is no amplification: the sender has completed a TCP handshake and an
  HTTP upgrade request, both larger than the challenge, from an address it can receive at, so it
  cannot reflect the challenge at a third party. The challenge discloses only what the subprotocol
  echo already does (reference/23 §13.3), that the endpoint serves this binding: it is sent before
  any Noise message, whatever arrives, and it says nothing about a PSK, a key or a verdict. So
  reference/23 §9's silence about verdicts is kept. This is the reason UDP keeps the mark: a UDP
  responder would have to answer a datagram from any source address, a spoofed one included.
- **Downgrade between the old and the new form.** There is none to make. The form is fixed by the
  carrier and its subprotocol, not negotiated, and there is no fallback: an endpoint offers or
  selects only `tracer-noise-v2`, an initiator always waits for the challenge and always binds it,
  and a responder always checks it. A party on the path that strips the challenge leaves the
  initiator silent until its attempt deadline. One that forwards a first message without the
  challenge in its MAC makes it fail at the MAC. A party that moves a first message between a UDP
  link and a WebSocket endpoint under one PSK makes it fail at the MAC (Am2.2 item 4), so
  reference/23 §13.8's advice against sharing a PSK between the two is withdrawn. This holds only
  for a PSK that no initiator on the earlier form (`tracer-noise-v1`) still holds, because that
  form's first messages are not separated by carrier.
- **The old form does not interoperate. This is a clean break.** A WebSocket peer that follows
  reference/23 §13 as it stood before this amendment, such as a v0.25.1 build of the reference
  implementation, offers or selects `tracer-noise-v1`. A peer on this amendment offers and selects
  only `tracer-noise-v2`, and a Noise link closes a connection on which its subprotocol was not
  agreed (reference/23 §13.3). So the pair fails at the upgrade, before any Noise message, with a
  refusal that names the cause: a server does not select the offered subprotocol, and a client,
  a browser included, fails the connection when its offer is not selected. Neither side reaches a
  handshake, so none can be half-completed. v1 is still a draft, and `docs/implementations.md`
  lists no implementation. A UDP peer is unaffected.

### Am2.4 Cost

- **Wire:** one 17-byte challenge per connection: 19 bytes with a server's WebSocket header, 23 from
  a dial-out responder, whose frames are masked. No handshake message changes size.
- **Latency:** none on an accepted connection: the server writes the challenge with its 101, and
  the initiator sent its first message after the 101 before. On a dial-out responder, whose peer
  initiates, the initiator now waits for the challenge after the upgrade: one one-way trip more.
- **RAM:** per connection, the 1-bit epoch and nothing else; the challenge is derived again when
  needed (Am2.5). Per endpoint, the current and the previous seed take the place of the 8-byte
  mark, 56 bytes more, and the reference implementation adds 8 bytes of id span. A dialer keeps
  the 17-byte challenge it received.
- **CPU:** one nonce per connection. The 17 more bytes add at most one SHA-256 compression to the
  prologue's hash (52 bytes fit one block with padding, 69 need two), once per handshake, and at
  most one to the first-message MAC.

### Am2.5 Implementation notes (informative)

The reference implementation keeps no byte per connection for the challenge beyond the epoch bit,
which it takes from the seal slot's 32-bit bound word (31 bits of bound, 1 of epoch). It derives a
connection's nonce by Am2.2 item 2 from the slot index and the slot's generation, and again when the
first message arrives and when it builds the prologue. Generations come from one counter for the
whole process, so the endpoint takes each connection's id when it is accepted, in the order
generations are drawn, records the first one under a seed and reseeds when a new one's serial
distance from it does not grow; that costs 8 bytes per endpoint, beside the two 32-byte seeds that
replace the 8-byte mark, 56 bytes more in all. It counts each reseed and each connection a dropped
seed closes. The per-connection counter is the one the connection's state already held for its
duplicate check. The mark's restore, persist and clear paths are deleted on the WebSocket carrier,
and UDP keeps them.

### Am2.6 Normative pages, vectors and tests

- **reference/05** (normative annex): the `:stats.link.<child>` row gains `noise_challenge_reseeds`
  and `noise_challenge_epoch_closed`, a WebSocket responder's seed rotations and the connections
  they closed.
- **reference/23** (normative annex): §11 (the two nouns), §2 (the MAC on this carrier), §3 (type `0x08`), §4 (the mark is
  UDP's), §12.4, §12.5 and §12.7 (the carrier's case), §13.2 and §13.4–§13.13, and the status note.
- **v1 §3** and its changelog, and the index's status line.
- **Vectors.** Every `ws-*` case is regenerated with the subprotocol `tracer-noise-v2`: each
  transcript begins with the server's challenge, with the fixed nonce `60 61 … 6F`, its handshake
  has the challenge in its prologue, and its first message carries the MAC over it. The Noise bytes
  come from `ikpsk2-link-up`'s inputs through the same two derivations; their tags and MACs differ
  from that case's, and their keys and transport datagrams equal them. New cases: `ws-xxpsk3-claim-transcript` (`xxpsk3-browser-claim`'s inputs on this
  carrier), `ws-ik-transcript` (`ik-browser-session`'s inputs on this carrier);
  `ws-challenge-replay`, an IKpsk2 first message made under one challenge and refused at the MAC,
  with no X25519, on a connection with another; and `ws-challenge-replay-ik`, the IK first message
  refused at its static key's tag after one X25519.
- **Behaviour tests**, replacing reference/23 §13.12's "replayed on another … counted in
  `noise_handshake_replayed`" and "two connections racing one PSK's mark": three initiators under
  one PSK, with unrelated counters, connect and rekey on one endpoint; a first message recorded on
  one connection and replayed on another fails at the MAC and runs no Diffie-Hellman, and an IK one
  fails at its first tag after exactly one; no first message is sent before the challenge; a
  reseed leaves an open connection's rekeys verifying; a
  connection offering only `tracer-noise-v1` is refused at the upgrade; a rekey with a counter not
  above the connection's last is refused before any Diffie-Hellman.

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
- The key map is derived twice: by libsodium (PyNaCl 1.6.2, `crypto_sign_ed25519_*_to_curve25519`)
  and by the script from RFC 8032 and RFC 7748, and `X25519(sk, 9)` is checked against the mapped
  public key. libsodium and the script both refuse the five refused keys, including a mixed-order
  one.
- The framing (type byte, trailer `T`, transport header) is this RFC's and is written by the script
  alone. The two derivations share the `cryptography` package's primitives.
- The files are `noise/<case>/identity.json`, in RFC-0033's transcript shape (`case`, `source`,
  `protocol_name`, `inputs`, `derived`, `outputs`), without the per-token states. They are not named
  `transcript.json`, which the conformance runner replays as NNpsk0 until S4.

### A.2 Inputs shared by the cases

```
prologue             547261636572206f766572204e6f697365207631     ("Tracer over Noise v1")
psk                  000102…1f      (the fleet PSK; the claim PSK of the client case is 1f1e…00)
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
| `xxpsk3-browser-claim` | XXpsk3 under a claim PSK, device credential in msg2, none in msg3 | 73, 159, 66 | `7c412849…9f961263` |
| `ik-browser-session` | IK, grant in msg1 | 130, 50 | `205da180…26df7153` |
| `psk-first-message-mac` | §7.2's check on the first messages of the three XXpsk3 and IKpsk2 cases: one good, six refused, each with its counter and zero X25519 operations | — | — |

Key-map anchors: device A's ed25519 key `174553b4…82993fd5` maps to X25519 `e240f142…f7bf754a`, and
its seed to the scalar `d837bddf…cfe9bc4c`. Device B's key `cd14b37f…3ee5f3aa` and its negation
`cd14b37f…3ee5f32a` (the sign bit flipped) both map to `3de70cb2…11c8d234`. The full values are in
the files.

