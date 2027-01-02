# Reference 23 — The Noise link binding

> **Normative annex of [Tracer v1](../spec/v1.md#3-wire-format), per v1 §3.** It applies to a link that uses the binding.

> **Status**: normative, v1, 2027-01-01. Incorporated by [docs/spec/v1.md](../spec/v1.md) §3 as an annex that applies **to a link that uses the binding**; a link that does not use it is unaffected. Two instruments authorise it, both **amendments**. [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md) (accepted 2026-10-10, maintainer ruling "all rec" on its §15) created the binding, its framing, transport phase, deadlines, reports and its Amendment 2 WebSocket carrier (accepted 2026-11-10); its §15 Q1 ruled that the normative text lives on this page and not in the RFC. [RFC-0038](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md) (accepted 2026-12-25, maintainer ruling on its §16, recorded on [#3337](https://github.com/avatarsd-llc/libtracer/pull/3337), changed the same day by the claim-and-relay ruling recorded on [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993)) is RFC-0033's **Amendment 3**: it deletes NNpsk0 and puts the identity patterns in its place, XXpsk3 for a first contact and IKpsk2 between devices, IK for a client's later sessions, all on the node's ed25519 key in X25519 form, with the subject from a verifier policy. Its slice S1 ([#3483](https://github.com/avatarsd-llc/libtracer/issues/3483)) rewrote this page, and its Amendment 1 (2026-12-27, maintainer decision; window waived by default and not invoked) admits a send on the initiator's unacknowledged session on a first handshake too (§1, §4, §10). Its Amendment 2 (2027-01-01, maintainer ruling recorded on [#3668](https://github.com/avatarsd-llc/libtracer/issues/3668)) replaces the counter mark on the WebSocket carrier with a listener challenge that the first-message MAC covers (§2, §3, §13.8). Every comment window was waived by default and not invoked. §Terms is RFC-0033 §4 with RFC-0038 §4; §1–§13 carry RFC-0033 §5, §6 and Amendments 1 and 2 as RFC-0038 §6–§9 amend them; Appendix A is RFC-0038's Appendix A.
> **Numbering**: a bare section sign (§1–§13) on this page names a section of this page. A section of another document is always prefixed with its name (RFC-0038 §6.6, Noise §9, RFC 7748 §4.1).
> **See also**: [RFC-0038](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md) for the motivation, the key-separation argument (§6.3), the cost across NARROW, MID and WIDE (§10), the alternatives and the rulings; [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md) for the transport phase's history; [ADR-0086](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0086-identity-is-app-level-key-plus-opaque-credential-anchored-names-are-a-policy.md) Decisions 1–9 and their dated notes; [ADR-0045](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0045-in-graph-authentication-per-hop-ed25519-tofu-noise.md) Decisions 4 and 5; [19 — Transports are vertices](19-transports-are-vertices.md) for the connection vertex a Noise link has.

*Implementation status (informative):* the reference implementation ships the device family (XXpsk3 and IKpsk2) over UDP, on a host and on ESP-IDF: the `security_noise` module ([10 — Module catalog](10-module-catalog.md) §Security), with the `noise/` conformance category, whose identity cases `conformance_runner` replays byte for byte on every crypto backend. On ESP-IDF, `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` turns it on, and the [noise_link example](../examples/esp-idf-noise-link.md) carries one request and its reply over two Noise links on an ESP32-C6. The IK pattern exists in the handshake layer only, for the client family's carrier. The WebSocket carrier of §13 ships for the device family (XXpsk3 and IKpsk2) as `noise_ws_link_t` (`libtracer/noise/transport_noise_ws.hpp`), dialing and serving, on a host and in the same ESP-IDF example, whose request also travels over a WebSocket ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)); `noise_ws_test` replays the `ws-*` conformance vectors. The initiator of both families on that carrier, for a browser tab or a Node application, ships in the TypeScript package as `NoiseWsClient` (`@avatarsd-llc/libtracer-ws/noise`, [#2297](https://github.com/avatarsd-llc/libtracer/issues/2297)), whose tests replay the `ws-xxpsk3-claim-transcript`, `ws-ik-transcript` and `ws-handshake-transcript` cases and the two challenge-replay cases. A responder that accepts IK on that carrier, and the dial-out responder (§13.4), are not built yet.

---

## Terms

These terms are used throughout the page. They are defined here because the [glossary](../../CONTEXT.md) has no free line for them.

- **Noise link.** A link whose frames travel inside a Noise session, over an inner **carrier**
  link. The router sees an ordinary link.
- **Carrier.** The inner link that moves the Noise link's datagrams: UDP (§1–§12), or a
  WebSocket connection, whose messages are the datagrams (§13). It preserves datagram boundaries
  and may lose, duplicate or reorder them.
- **Initiator, responder.** The side that sends the first handshake message, and the side that
  answers it. The connection's role fixes them: a DIAL connection is the initiator, a LISTEN
  connection the responder. They never swap.
- **Static key.** A node's `:identity` ed25519 key in X25519 form (§2), or the key a browser
  generated. Every handshake of this binding proves each side's static key to the other.
- **Credential.** The optional opaque byte string a node presents beside its static key in a
  handshake payload. The binding never parses it.
- **Verifier policy.** The application's compile-time module that maps a proven remote static key
  and its credential to a **subject**, or refuses (§4, §10).
- **Family.** The **device family** (XXpsk3, IKpsk2) shares a fleet PSK. The **client family**
  (XXpsk3, IK) uses a PSK the application supplies for its claim, and none afterwards. Both
  families' **first-contact pattern** is XXpsk3; their **IK patterns** are IKpsk2 and IK.
- **First-message MAC.** The 16-byte PSK-keyed MAC, with the counter before it, that ends every
  XXpsk3 and IKpsk2 first message (§2).
- **Session.** The two transport keys, the send nonce and the replay window that one completed
  handshake yields.
- **Handshake slot.** The state one handshake draws while it runs: the handshake state, the
  session it makes until that session is promoted, and the verified identity (§8).
- **Confirmation, acknowledgement.** The initiator's first transport message on a new session
  confirms it to the responder. The responder's first transport message on it acknowledges it to the
  initiator. A session is **confirmed** on the responder once the confirmation arrives, and
  **acknowledged** on the initiator once the acknowledgement arrives. Either event **promotes** the
  session to current on that side.
- **Counter, mark.** An application-supplied number in every XXpsk3 and IKpsk2 first message that
  strictly increases across an initiator's attempts. The responder's **mark** is the highest counter
  it has accepted on a UDP link. On the WebSocket carrier the counter is scoped to one connection
  and there is no mark (§13.8).
- **Challenge.** The 16-byte nonce a WebSocket responder sends first on every connection, which
  every XXpsk3 and IKpsk2 first message on that connection is MAC'd over (§2, §13.8).
- **Key phase.** One bit that tells a receiver which of its sessions a transport message was
  sealed under. Each new session takes the other phase.
- **Held refused.** The state of a DIAL link whose verifier refused the responder, or whose peer
  was revoked: it starts no attempt until the application releases it (§4).
- **Revoke.** `revoke(static_key)`: the policy's call into the binding that ends every session and
  handshake bound to a static key (§10).

## The patterns (informative)

```
XXpsk3:                               IK / IKpsk2:
  -> e                                  <- s
  <- e, ee, s, es                       ...
  -> s, se, psk                         -> e, es, s, ss
                                        <- e, ee, se       (IKpsk2: , psk)
```

| family | patterns | carriers | who |
| ---- | ---- | ---- | ---- |
| device | XXpsk3 under the fleet PSK (first contact), IKpsk2 (link-up, rekey) | UDP (§1–§12) and WebSocket (§13) | two devices; a device and a host tool that holds the fleet PSK; a device and a relay node |
| client | XXpsk3 under an application-supplied PSK (claim), IK (later sessions, rekey) | WebSocket only (§13.11) | a browser tab or an app, which does not hold the fleet PSK |

The binding relies on these properties:

- **Each side proves its own static key.** A device that holds the fleet PSK holds only its own
  static key, so it cannot pass as another device, and a policy can tell peers apart and refuse or
  revoke one of them.
- **The PSK is proven before any public-key work.** XXpsk3 mixes its PSK into the third message
  and IKpsk2 into the second, so neither lets a responder check the PSK early. The binding adds
  the first-message MAC: a responder checks it, and the counter under it, before any
  Diffie-Hellman (§4). A sender without the PSK, or a replayed first message, costs the responder
  one HMAC-SHA-256 and no state.
- **The session is forward secret.** The `ee` exchange means a static key or a PSK that leaks
  later does not decrypt a recorded session (§12.3).
- **A rekey stays on the same keys.** Every rekey uses the family's IK pattern with the static keys
  of the session it replaces, so a rekey cannot change who is on the link (§6).

## What this page does not fix (informative)

RFC-0033 and RFC-0038 are silent on the following, and so is this page. None of them is a wire
byte.

- **Config spellings.** The PSK reference, the static-key reference and the accepted patterns
  are kind-private config (§2). Their key names and default values are the kind's own, under the
  lean rule ([19](19-transports-are-vertices.md) §The lean rule), and are not fixed here. The
  deadlines of §7 and the retry cap are provided by the host, in the units of `now`; their
  values and how the host supplies them are not fixed here.
- **Host seams.** The shape of the poll seam that takes `now` and reports the next deadline, the
  counter seam, the seam that clears a UDP link's mark, the key-store seam that resolves the PSK
  reference, the seam that installs the node's static key and credential, the seam that hands an
  initiator its peer's static key (§4), the spellings of `verify` and `revoke` (§4, §10), the
  release of a link held refused (§4), the client family's admission hook (§13.11), and the
  injected crypto and entropy seams are host API, not wire.
- **Compile-time choices.** `W` MUST be at least 64 (§5). The receive cap `C` MUST be at most
  512 (§3). A larger `W` and the value of `C` are build-time policy with no default fixed here.
- **The credential's format.** The credential is opaque to the binding and its meaning is the
  verifier policy's. A CWT (RFC 8392) signed with COSE_Sign1 (RFC 9052) is one suitable form.
- **Later bindings.** The client family over UDP, a multi-peer listener over UDP (§8) and a
  stream carrier are not specified.
- **The WebSocket carrier's own choices.** The `first_message` deadline's key name and default
  (§13.8), the dial-out responder's retry deadline (§13.4), the close status used for every close
  (§13.8) and the URL path a server serves the binding on are host or deployment choices, not
  wire. The subprotocol token `tracer-noise-v2` is fixed (§13.3).
- **Out-of-band checks.** An application may check a peer's static key out of band before it
  trusts it (a code on a device label, an owner's approval in an app). The binding carries no
  field for it, defines no type for it and keeps no state for it.

## Conventions

The key words are those of [RFC 2119](https://www.rfc-editor.org/rfc/rfc2119). "Noise" means
*The Noise Protocol Framework*, revision 34 (2018-07-11). Byte strings are written in hex, and
multi-byte integers are little-endian, as everywhere in Tracer.

## 1. What the binding is, and where it sits

**Normative.** A link that carries Tracer frames inside a Noise session with these patterns MUST
follow §1–§11. A link that does not follow it is not a conforming Tracer Noise link
(ADR-0086 Decision 8).

- The binding sits **below the TLV layer**. The frames it carries are byte-identical to the frames
  the same link would carry without it, including any CRC trailer. The router, the codec and every
  conformance vector are unchanged.
- A Noise link **MUST NOT send any Tracer frame in clear**, and MUST NOT fall back to the plain
  carrier when it has no session. A send without a session fails as a send on a down link does
  (RFC-0014 §4: "ops on a down link fail fast").
- **An operation on a Noise link with no sending session fails at once.** RFC-0014 Amendment 5
  makes this the rule for every `DIAL` link: an operation on a link that is not `up` fails at once
  with link-down, its frame is a counted drop, and on a `dormant` link it **starts** an attempt (it
  is a demand), unless the link is held refused (§4). On a Noise link that rule applies **before
  any sending session exists** *(RFC-0038 Amendment 1, 2026-12-27)*: once the initiator holds an
  unacknowledged session and its confirmation is out, an operation on the `dialing` link is
  admitted and goes out on that session (§4). Nothing waits for a dial. A caller that wants to send
  as soon as the session exists either watches the link's own report that it holds a sending
  session (a host seam, §4), or awaits the connection vertex's value reaching `up`, an ordinary
  `await` whose deadline the requester owns (RFC-0004 Amendment 3), and then sends. The §7 attempt
  deadline is the link's own attempt span, checked against the application's `now`;
  `connect_timeout` stays a config key, parsed and handed to the factory; binding it to the
  application's `now` is [#2304](https://github.com/avatarsd-llc/libtracer/issues/2304)'s.
  Nothing is queued in either case.
- The binding is **per hop**. Every session ends at a Tracer node, a relay node included. A frame
  forwarded beyond the far node leaves this session there. Nothing here gives end-to-end
  protection, as ADR-0045 Decision 5 says (§12.10).
- **Configuration, not negotiation.** Which family a link uses, and which patterns a responder
  accepts, is configuration on each side. The datagram type picks the pattern, and the initiator
  chooses (§4). A handshake datagram of a pattern the receiver does not accept is counted in
  `malformed_rx`. Nothing is retried in another pattern. The device family is conforming on UDP and
  on a WebSocket; the client family on a WebSocket only.

## 2. Protocol names, prologue, keys, payloads and the first-message MAC

**Normative.**

- **Protocol names:** `Noise_XXpsk3_25519_ChaChaPoly_SHA256` and
  `Noise_IKpsk2_25519_ChaChaPoly_SHA256` (36 ASCII bytes each, longer than `HASHLEN`, so the
  initial `h` is their SHA-256), and `Noise_IK_25519_ChaChaPoly_SHA256` (32 bytes, so the initial
  `h` is the name itself, padded with zeros to 32 bytes), Noise §5.2. In the PSK patterns `psk`
  calls `MixKeyAndHash(psk)` and every `e` calls `MixKey(e.pub)` after `MixHash(e.pub)` (Noise §9).
- **Prologue:** the 20 ASCII bytes `Tracer over Noise v1`
  (`547261636572206f766572204e6f697365207631`), for all three patterns. Both sides MUST use exactly
  these bytes. The protocol name separates the patterns; a future binding version changes the
  prologue for all of them, so two versions fail the handshake instead of half-working. **On the
  WebSocket carrier** the prologue is those 20 bytes followed by the connection's 17-byte challenge
  datagram (§13.8), 37 bytes, for every pattern and every handshake on the connection *(RFC-0038
  Amendment 2, 2027-01-01)*.
- **IK's pre-message:** both sides `MixHash` the responder's static public key after the prologue
  (Noise §7). The initiator obtains it as §4 says.
- **PSK:** exactly 32 bytes (Noise §9), the fleet PSK of the device family and the claim PSK of a
  client's claim alike. The application supplies it.
  - It MUST NOT appear in any frame, in any `SPEC` or `SETTINGS` record, or in any `:` field, and no
    read can return it. A `SPEC` that creates a Noise link names the PSK by **reference**, a
    key-store name that the application resolves locally. The key bytes come from a host seam,
    never from the wire. A creating `SPEC` can arrive over a link that is not protected, so a key
    carried in it would be exposed.
  - Each side of a link uses the same PSK. Where the application gets a claim PSK is its own
    business.
  - The PSK SHOULD be 32 bytes from a cryptographic random source. A PSK derived from a
    human-chosen secret MUST be derived by the application with a deliberately slow key-derivation
    function first (§12.2).
- **The static key.** A node that serves an ed25519 `:identity` record (kind `0x01`) MUST use that
  key, in the X25519 form below, as its Noise static key pair. A node that does not serve the
  record still uses an ed25519 key in that form. There is no second key pair. A browser's static
  key is the key the tab generates, and MAY be a bare X25519 key pair.
  - **Public key**, from the 32-byte ed25519 public key `A` (RFC 8032 §5.1.2):
    1. decode `A` per RFC 8032 §5.1.3 into `(x, y)`. Decoding fails, and the key MUST be refused,
       when the encoded `y` is at or above `p = 2^255 − 19`, when no `x` exists, or when `x = 0`
       and the sign bit is 1;
    2. refuse the point if it has small order (`[8](x, y)` is the neutral element);
    3. refuse the point unless `[L](x, y)` is the neutral element, where
       `L = 2^252 + 27742317777372353535851937790883648493` is the group order (RFC 8032 §5.1).
       This refuses every mixed-order point, as libsodium does;
    4. `u = (1 + y) · (1 − y)^(−1) mod p` (RFC 7748 §4.1);
    5. the X25519 public key is `u`, fully reduced, as 32 bytes little-endian (RFC 7748 §5).
  - **Private key**, from the 32-byte ed25519 seed `k` (RFC 8032 §5.1.5): `H = SHA-512(k)`, and
    the X25519 private key is `H[0..31]` with `H[0] &= 0xF8`, `H[31] &= 0x7F`, `H[31] |= 0x40`.
    `X25519(sk, 9)` MUST equal the public key from `A`; an implementation SHOULD check it once,
    when the key is installed.
  - This is libsodium's `crypto_sign_ed25519_pk_to_curve25519` and
    `crypto_sign_ed25519_sk_to_curve25519`. The `ed25519-to-x25519` vector pins both, and every
    refusal (Appendix A).
  - **Comparisons are made in X25519 form.** `A` and `−A` map to one `u`, so an X25519 key does
    not name one ed25519 key. A policy that holds an ed25519 key maps it with this section and
    compares the result with the handshake's remote static key, never the other way.
- **Handshake payloads.** Every payload except a first-contact first message's is one **flags
  byte**, then the credential, which is the rest of the payload: `payload[1..]`, with no length
  field, and nothing when there is no credential. A first-contact first payload is empty: an empty
  ciphertext, its tag only.

  | message | flags bits | MUST be zero |
  | ---- | ---- | ---- |
  | first-contact first | no payload | — |
  | every second message | bit 0 the new session's key phase (§6), bit 1 `fresh`: the responder held no current session as it answered | 7–2 |
  | first-contact third, IK-pattern first | bit 0 `fresh`: the initiator held no session as it began the attempt | 7–1 |

  - A nonzero reserved bit, or a non-empty first-contact first payload, is a failed handshake,
    counted in `noise_handshake_failed`. The `fresh` bits drive the generation rule of §10.
  - **The credential is about the static key in the same message**, or, in an IK second message,
    the responder's pre-known key. It is encrypted wherever it rides. A node that also serves a
    credential in `:identity` presents the same bytes in both (RFC-0038 §5.2). A rekey carries no
    credential (§6).
  - No application data rides in a handshake message (§12.5). The confirmation, not the
    handshake, carries the first frame.
- **The first-message MAC.** Every XXpsk3 and IKpsk2 first message (types `0x18` and `0x28`), a
  client's claim included, ends in a 24-byte trailer `T`. No other message has it.

  ```
  T     = counter (u64 LE, 8) ‖ mac (16)
  K_mac = HMAC-SHA-256(key = PSK, message = "Tracer over Noise v1 first-message MAC")   (38 ASCII bytes)
  mac   = first 16 bytes of HMAC-SHA-256(key = K_mac, message = type ‖ Noise message ‖ counter)
  ```

  `K_mac` depends only on the PSK, so it SHOULD be computed once per PSK, not per link or per
  message. The counter is in clear, authenticated by the MAC (§4). The MAC is compared in constant
  time.

  **On the WebSocket carrier** the MAC also covers the connection's **challenge** (§13.8), the
  17-byte `0x08` datagram as the initiator received it, placed first *(RFC-0038 Amendment 2,
  2027-01-01)*:

  ```
  mac   = first 16 bytes of HMAC-SHA-256(key = K_mac, message = challenge ‖ type ‖ Noise message ‖ counter)
  ```

  `K_mac` and `T` are the same, so no first message changes size. A WebSocket input begins with
  `0x08` and a UDP input with `0x18` or `0x28`, so a MAC made on one carrier never verifies on the
  other.
- **Crypto primitives:** X25519 (RFC 7748), ChaCha20-Poly1305 (RFC 8439) with Noise's nonce encoding
  (32 zero bits, then the 64-bit counter little-endian), SHA-256 with Noise's HMAC-based HKDF, and
  SHA-512 for the key map. The **ephemeral keys** MUST come from a cryptographic random source that
  the application injects. The library has no entropy source of its own.
- **Implementation hazards** *(RFC-0033 Amendment 1, 2026-10-10)*. The primitives MUST be constant
  time where the host library offers it. Ephemeral keys MUST NOT be reused, in either role: an
  initiator draws a fresh one for every attempt, and a responder a fresh one for every second
  message it writes. Answering a byte-identical first message with the stored second message (§4)
  is not a reuse. If both sides reused theirs, the session keys would repeat.
- **An all-zero X25519 result is refused**, for every Diffie-Hellman of the pattern (`ee`, `es`,
  `se`, `ss`). If one is 32 zero bytes (the peer sent a low-order point), the side computing it
  MUST abort the handshake. It sends nothing, keeps no state from that message and counts it in
  `noise_handshake_failed`. Implementations differ on this by default, so the binding fixes it.

## 3. Datagram framing and the size bound

**Normative.** One carrier datagram carries exactly one Noise message, preceded by a one-byte
**type**. `L` is the length of the credential the message carries (0 when none). An encrypted
payload of `n` bytes costs `n + 16`. `T` is the trailer of §2.

| type | message | layout after the type byte | credential | size |
| ---- | ---- | ---- | ---- | ---- |
| `0x04` | transport message, key phase 0 | `nonce` (u64 LE, 8) ‖ ciphertext (frame length) ‖ tag (16) | — | 25 B + frame |
| `0x05` | transport message, key phase 1 | as `0x04` | — | 25 B + frame |
| `0x08` | challenge, responder to initiator, WebSocket carrier only (§13.8) | `nonce` (16) | — | **17** |
| `0x18` | XXpsk3 first (`-> e`) | `e.pub` (32) ‖ enc(empty) (16) ‖ `T` (24) | none | **73** |
| `0x19` | XXpsk3 second (`<- e, ee, s, es`) | `e.pub` (32) ‖ enc `s` (48) ‖ enc(flags ‖ cred) | the responder's | **98 + L** |
| `0x1A` | XXpsk3 third (`-> s, se, psk`) | enc `s` (48) ‖ enc(flags ‖ cred) | the initiator's | **66 + L** |
| `0x20` | IK first (`-> e, es, s, ss`) | `e.pub` (32) ‖ enc `s` (48) ‖ enc(flags ‖ cred) | the initiator's | **98 + L** |
| `0x21` | IK second (`<- e, ee, se`) | `e.pub` (32) ‖ enc(flags ‖ cred) | the responder's, optional | **50 + L** |
| `0x28` | IKpsk2 first (`-> e, es, s, ss`) | as `0x20`, then `T` (24) | the initiator's | **122 + L** |
| `0x29` | IKpsk2 second (`<- e, ee, se, psk`) | as `0x21` | the responder's, optional | **50 + L** |

- `0x01` and `0x02`, NNpsk0's, are **retired**: reserved, and never reissued, so a peer still on
  NNpsk0 fails at the type check instead of half-working. `0x10`–`0x12` are reserved too. Every
  other unlisted value is reserved. `0x08` is reserved on UDP: it exists on the WebSocket carrier
  only.
- A receiver MUST drop a datagram with a reserved type, or with the type of a pattern it does not
  accept (§1), and count it in `malformed_rx`. The type byte and the nonce travel in clear and are
  not authenticated additional data. Changing either one makes a tag or MAC check fail, so neither
  can steer a receiver into accepting anything (§12.6).
- **The credential bound.** `L` is at most 512 on the wire. A receiver has a compile-time receive
  cap `C ≤ 512` and refuses a credential above it: a handshake datagram whose size is outside
  `[fixed, fixed + C]` for its type, where `fixed` is the size with `L = 0`, is dropped and counted
  in `malformed_rx` before any decryption or MAC. *Informative:* the reference implementation sets
  `C` with `LIBTRACER_NOISE_CREDENTIAL_CAP`, 256 by default, room for a signed credential with a
  few claims on a NARROW build; a MID or WIDE build sets 512.

**A frame maps to exactly one transport message.**

- The plaintext of a transport message is either **empty** or **exactly one complete Tracer
  frame** (header, body and any trailer). An empty plaintext is a confirmation, an
  acknowledgement or an answer to one (§4), and is never delivered. A plaintext that does not parse
  as exactly one frame, with no byte left over, MUST be dropped after decryption and counted in
  `malformed_rx`.
- Several frames are never packed into one message, and one frame is never split across messages.
  Batching is the application's decision (RFC-0025 Amendment 4) and arrives as one BATCH frame.
- The transport ciphertext is a Noise transport message. Its encryption is Noise's
  `EncryptWithAd` with **empty** associated data, under the nonce the datagram carries
  (Noise §11.4, "out-of-order transport messages").

**The size bound.**

- A Noise message is at most 65535 bytes (Noise §3), so a frame is at most **65519** bytes. The
  carrier bounds it further: a UDP datagram is at most 65507 bytes over IPv4, so a frame is at most
  65482 bytes there.
- The link's universal `max_frame` key keeps its meaning on a Noise link: **the largest Tracer
  frame**. The link's datagram bound is `max_frame + 25`, and its receive buffer is sized from
  that.
- A sender MUST refuse a frame above `max_frame`. It is dropped whole and counted in
  `noise_oversize`, never truncated (#1074).
- A receiver MUST drop a transport datagram above `max_frame + 25` bytes and count it in
  `malformed_rx`, under the same "refuse, never truncate" rule as the plain UDP link.
- A sender SHOULD keep `max_frame + 25` within the path MTU (1200 bytes is a safe default on an
  unknown path), because the binding does not fragment and a lost IP fragment loses the whole
  datagram.
- A carrier whose datagram bound is below the largest handshake datagram a Noise link sends or
  accepts cannot carry the handshake, and a Noise link MUST refuse to be built over it.

## 4. The handshake, the counter and the acknowledgement

**Normative.** The procedure follows Noise §5 for the pattern, with the tokens processed as §2
says. Appendix A traces each pattern.

**The session in three steps.** A session is established by the handshake messages, the
**confirmation** and the **acknowledgement**.

- After its last handshake message the initiator **confirms at once**: its first transport
  message on the new session, a frame if the application sends one at that moment, otherwise
  empty. The responder's session becomes current on the confirmation, and its first transport
  message on it is the acknowledgement. The initiator reports `up` only after the
  acknowledgement, which in the PSK patterns is also its proof that the responder holds the PSK.
- **A send is admitted once a sending session exists** *(RFC-0038 Amendment 1, 2026-12-27)*:
  from the moment its confirmation is out, the initiator sends on its unacknowledged session, on a
  first handshake as on a rekey (initiator step 5). The link reports that it holds a sending
  session through a host seam (`link_up()` in the reference core), and that report, not the
  connection vertex's value, is what admits a send; the vertex reports `dialing` until the
  acknowledgement (§10). A request and its reply take two round trips on an IK pattern and two and
  a half on a first contact when the request goes as soon as the sending session exists. An
  application that waits for `up` takes one round trip more.

**The verifier.** Each side asks its verifier policy **once per handshake**, where the remote
static key is proven (below), and before its next public-key operation:
`verify(static_key, credential) → subject | refusal`. `static_key` is the remote static key in
X25519 form, and `credential` is the 0 to `C` bytes the peer presented, borrowed for the call.
Nothing else crosses the seam.

- **A link configured for this binding MUST have a policy**, so no frame is delivered under an
  unverified identity. The library ships none; the application supplies it.
- **An acceptance is held in the handshake slot**: the remote static key and the subject stay
  there, not in the link's state, until the session is promoted (the confirmation on the
  responder, the acknowledgement on the initiator). At promotion they become the link's verified
  identity. A handshake that never promotes leaves the link's identity as it was.
- **A refusal aborts the handshake**: the side sends nothing more for it, keeps no state from it
  (beyond the mark, which already rose), and counts it in `noise_identity_refused`.
- **An initiator whose verifier refuses** ends the attempt and is **held refused**: the link goes
  `dormant` and starts no attempt, neither on a retry deadline, nor for a standing binding, nor
  for an operation, which fails at once as on any dormant link (§1). The application releases it
  through a host seam, typically after it has supplied a different peer key or decided to make a
  first contact. The release starts no attempt; the next demand does. On a WebSocket the initiator
  also closes the connection (§13.5).
- A rekey asks no verifier (§6).

**Pattern selection.** An IK-pattern initiator takes the responder's static key, in X25519 form,
from the application, through a host seam, when it starts an attempt that is not a rekey. With a
key it uses its family's IK pattern; without one, the first-contact pattern. A responder accepts
both patterns of its family. The library keeps no store of peer keys beyond the one a link holds
while it has a session (§6). **No automatic downgrade:** an IK attempt that never completes is not
retried as a first contact. A peer that changed its key, or that does not hold the key the
initiator was given, looks exactly like an absent peer (§12.9); the application decides when to
stop supplying the key and make a first contact, which then meets `verify` again.
*Informative:* where the application gets the key is its own business and the policy's: from a
first contact whose `verify` it accepted, from a credential that names the key, or from
provisioning, such as an ed25519 key read from `:identity` over a path it trusts and mapped by §2.

**The initiator counter.** Every XXpsk3 and IKpsk2 first message carries a u64 counter in its
trailer (§2). It MUST strictly increase across all the attempts an initiator makes under one PSK,
rekeys included. On the WebSocket carrier it is scoped to one connection instead, and the rest of
this paragraph and the mark below apply to UDP only (§13.8). The retransmissions of one attempt are
byte-identical, so they carry the same counter. The counter comes from an application seam, never
from a library clock:

- an initiator that has a wall clock or a monotonic counter that survives its reboots uses it (for
  example, nanoseconds since an epoch);
- an initiator without one combines a **persisted boot counter** (a u32, incremented once per
  boot, so one flash write per boot) as the high half with an **attempt counter** kept in RAM as
  the low half;
- an initiator that can do neither must have its responder's mark cleared (below) after each of its
  reboots. Otherwise its counter is refused until it passes the old one.

**The responder's mark.** A UDP responder keeps one u64 **mark** per link: the highest counter it
has accepted. A WebSocket responder keeps none (§13.8). It starts at 0, so the first counter must be
at least 1.

- The mark **resets to 0 when the link's PSK is replaced**. A counter is only meaningful under the
  PSK it was accepted with. Replacing the PSK changes no static key, and a session already up
  keeps running until its next rekey, whose handshake needs the new PSK on both sides.
- The application **can clear it** through a host seam, for example after replacing an initiator
  that lost its counter.
- It SHOULD be persisted across the responder's reboots, at one write each time it rises. If it is
  kept in RAM only, then after a responder reboot each recorded first message can be replayed at
  most once, in increasing counter order, until the live initiator's next attempt raises the mark
  past all of them (§12.5). *Informative:* in the reference implementation a persisting write that
  fails refuses the first message, counted in `noise_handshake_failed`.

**Responder: a first message.** It processes an XXpsk3 or IKpsk2 first message in this order. The
order is normative, because the checks are ordered by cost and the retransmit check must come
before the counter check. On the WebSocket carrier §13.8's order replaces it.

1. **Size and type** (§3).
2. **Retransmit.** A first message byte-identical to the one behind its handshake in flight
   **and from the same source address** is answered with the stored second message, unchanged,
   and counted in `noise_retransmits`. That message already passed the MAC and counter checks, and
   its counter now equals the mark, so it would fail the counter check; a fresh second message
   would split the two sides onto different keys. A byte-identical first message from any other
   address is dropped and counted in `noise_stale`.
3. **MAC** (§2). A failure is counted in `noise_handshake_failed`; nothing is sent, no state
   changes, and no Diffie-Hellman has run.
4. **Counter** against the mark. A counter not above it is a **replay**: it is dropped and counted
   in `noise_handshake_replayed`, with nothing sent and no Diffie-Hellman. Otherwise **the mark
   rises to the counter now**, whether or not the handshake later completes.
5. **The handshake slot.** A handshake in flight (one waiting for its third message or its
   confirmation) is discarded and counted in `noise_pending_superseded`; it never replaces the
   current session. The responder draws a handshake slot (§8). When none can be drawn, the message
   is counted in `noise_handshake_failed` and nothing is sent.
6. **The Noise processing** of the pattern, with the verifier where the steps below put it.

**First contact (XXpsk3, both families).**

1. The initiator draws a fresh ephemeral key and the next counter, and sends the first message
   (`0x18`) with its trailer.
2. The responder admits it as above. A non-empty payload is counted in `noise_handshake_failed`.
   Otherwise it draws a fresh ephemeral key, computes `ee` and `es`, and sends the second message
   (`0x19`) with its static key, its flags and its credential, to the first message's source
   address.
3. The initiator decrypts it. The responder's key is proven by `es`. The initiator asks its
   verifier with that key and the credential. On acceptance it computes `se`, mixes the PSK, sends
   the third message (`0x1A`) with its static key, `fresh` set, and its credential, and confirms at
   once.
4. The responder decrypts the third message. The initiator's key is proven by `se`, and its PSK by
   the third message's tag. The responder asks its verifier. On acceptance the session is
   **pending** until the confirmation.

**IK pattern (IKpsk2 on a device link; IK on a client connection, §13.11).**

1. The initiator, holding the responder's key, draws a fresh ephemeral key and sends the first
   message (`0x28` with the trailer, or `0x20`) with its static key, its flags and its credential.
2. The responder admits it as above, computes `es`, decrypts the initiator's key, computes `ss`,
   and checks the tag. The initiator's key is proven by `ss`. An IK-pattern first message (IKpsk2,
   or IK on a client connection) whose `fresh` bit is clear, reaching a responder that holds a
   current session, is a **rekey** and is checked as §6 says; any other is asked of the verifier. Only on acceptance does the responder draw a fresh
   ephemeral key, compute `ee` and `se` (and mix the PSK), send the second message with its flags
   and optional credential, and hold the session **pending**.
3. The initiator decrypts it and asks its verifier with the responder's key and any credential
   (a rekey asks none, §6). On acceptance it confirms at once. *Informative:* the reference
   implementation's IKpsk2 responder presents no credential in its second message.

**Initiator (DIAL).**

1. A handshake **attempt** starts when the link is demanded, has no session and is not held
   refused, or when a rekey is due (§6). The initiator draws a handshake slot (§8) and writes and
   sends the first message, which it keeps, byte for byte, with the handshake state in the slot.
   When no slot can be drawn, no attempt starts.
2. While no valid second message has arrived, it **retransmits the same first message** each time
   the application's `now` passes the retry deadline (§7).
3. A second message that decrypts, whose flags are valid, whose Diffie-Hellman results are not all
   zero and whose identity is accepted (above, or §6 on a rekey) ends the handshake on this side.
   The initiator splits the keys (Noise §5.2: the first key encrypts initiator→responder, the
   second responder→initiator), takes the key phase from the flags byte, and holds the result in
   its handshake slot as an **unacknowledged** session. If the new phase equals its current
   session's phase, the responder has lost that session (its `fresh` bit says so), and the
   initiator discards its current session.
4. It **confirms at once** (above). On a first contact the third message goes first.
5. From the moment its confirmation is out, the initiator **sends every frame on the
   unacknowledged session**, on a first handshake and on a rekey alike (RFC-0038 Amendment 1). The confirmation precedes
   every later frame, so on an ordered path the responder promotes the new session before any of
   them arrives.
6. While the session is unacknowledged, each time `now` passes the retry deadline the initiator
   resends the stored third message of a first contact, and then **an empty confirmation** on the
   session (a new nonce each time). When `now` passes the attempt deadline, it abandons the
   unacknowledged session together with the attempt (§6, §7).
7. The first authenticated transport message from the responder on the new session is the
   **acknowledgement**. The session is promoted: it becomes **current**, the one it replaces is
   discarded, the slot's verified identity becomes the link's, and the link reports `up` (§10).
8. A second message that fails its tag check, or yields an all-zero Diffie-Hellman result, is
   dropped and counted in `noise_handshake_failed`; it does not end the attempt. A second message
   with an invalid flags byte (counted in `noise_handshake_failed`), one whose identity is refused
   (counted in `noise_identity_refused`), and one whose rekey check fails (counted in
   `noise_handshake_failed`) end the attempt. A second message of another pattern than the attempt
   in flight, or one that arrives when no attempt is waiting for it, is dropped and counted in
   `noise_stale`. None of them is answered.

**Responder (LISTEN), after the first message.**

1. The responder MUST NOT send a transport message on a pending session. It goes on using its
   current session, if it has one, until the pending one is confirmed.
2. **XXpsk3 third message.** A third message byte-identical to the one it already processed is
   dropped and counted in `noise_retransmits`; the confirmation that follows it does the work. A
   third message with no first contact waiting for it is dropped and counted in `noise_stale`. A
   third message that fails its tag check or yields an all-zero Diffie-Hellman result is dropped
   and counted in `noise_handshake_failed`; it does not end the handshake. One with an invalid
   flags byte (counted in `noise_handshake_failed`), or whose identity is refused (counted in
   `noise_identity_refused`), ends the handshake.
3. **Confirmation.** The first transport message in the pending session's phase that passes the
   tag and replay checks (§5) confirms it. The session is promoted: it becomes current, the one it
   replaces is discarded, the slot's verified identity becomes the link's, and the responder sends
   on the new session from then on.
4. **Acknowledgement.** The responder's first transport message on the new current session is the
   acknowledgement. It is the reply to a confirming request, when the application answers one. In
   any case, the responder **answers every empty transport message from the initiator with one
   empty transport message** on the same session. That acknowledges an empty confirmation, and it
   answers each resent confirmation of initiator step 6. The answer is no larger than the message
   it answers, and it goes only to an authenticated one.

**Roles do not swap.** A first or third message that reaches an initiator, or a second message
that reaches a responder, is dropped and counted in `noise_stale`. Two sides can never both
initiate, so the binding needs no tie-break.

**Peer address.** The initiator sends to its configured peer. The responder answers a first
message at that datagram's source address. It moves the address it sends its current session's
traffic to only on a transport message that passed the tag and replay checks. An unauthenticated
datagram never moves it, so a forged source address cannot redirect the session.

**No amplification toward an unproven sender.** A second message is sent only to a first message
whose MAC verified and whose counter was fresh, or to its byte-identical retransmission from the
same address. A second message can be larger than the first (`98 + L` against 73), but only toward
a PSK holder at the address it used, so a forged source address draws nothing.

## 5. Transport messages: nonce and replay

**Normative.**

- **Nonce.** Each session keeps one 64-bit send counter per direction. It starts at 0 and goes up
  by one for each transport message sent, confirmations included. A nonce MUST NOT be used twice
  under one key. Concurrent senders on one link MUST draw nonces atomically.
- **Limits.** An initiator SHOULD start a rekey (§6) when its send nonce reaches 2^60. Neither
  side may send with a nonce at or above **2^62**: at that point the session is spent, the side
  stops sending on it, and the session is discarded as in §7. The bound sits far below Noise's
  reserved 2^64−1 and is never reached in practice.
- **Replay window.** Each receiving session keeps three things. `W` is a compile-time policy and
  MUST be at least 64.
  - `any`: whether any transport message has been accepted yet;
  - `highest`: the highest nonce accepted;
  - a `W`-bit bitmap in which bit `i` marks nonce `highest − i` as accepted, for `i` from 0 to `W − 1`.
    **Bit 0 is `highest` itself**, so the newest accepted nonce is marked like any other.

  A new session starts with `any` false and the bitmap clear, so nonce 0 (the confirmation) passes.
  A receiver processes a transport message with nonce `n` in this order:
  1. size and type (§3); a key phase with no session is counted in `noise_stale`;
  2. **nonce bound:** `n` at or above 2^62 is dropped and counted in `malformed_rx`, with no
     decryption, because no conforming sender uses it;
  3. **replay pre-check,** with no decryption: when `any` holds and `n ≤ highest`, the message is
     dropped and counted in `noise_replayed` if `highest − n ≥ W` (too old) or bit `highest − n` is
     set (already accepted, including `n == highest`). The difference cannot underflow, because
     `n ≤ highest`, so `highest < W` needs no rule of its own: every `n ≤ highest` is then inside
     the window. When `any` is false, or `n > highest`, the message passes;
  4. **tag check**, decrypting in place; a failure is dropped and counted in
     `noise_decrypt_failed`;
  5. **window update**, only now, so a forged datagram never moves the window. When `any` is false
     or `n > highest`, the bitmap shifts by `n − highest` (clearing it when the shift is `W` or more),
     bit 0 is set, `highest` becomes `n` and `any` becomes true. Otherwise bit `highest − n` is set;
  6. the plaintext rule of §3; an empty plaintext stops here, and a frame is delivered.
- Messages may arrive out of order inside the window. Their order is not restored: a Tracer
  frame is self-contained, and ordering above the link is the protocol's own concern, as on the
  plain UDP link.

## 6. Rekey and the key phase

**Normative.**

- **A rekey is a new handshake** in the family's IK pattern: IKpsk2 on a device link, IK on a
  client connection, also after a first contact, whose initiator holds the responder's key from
  then on. The initiator starts one under the limits of §5, when the application's `now` passes
  `rekey_after` (§7), or whenever the application asks. Noise's in-place `Rekey()` (Noise §11.3)
  is not used: a new handshake gives the new session fresh ephemeral keys, and so forward secrecy
  against the old session's keys, at the cost of one round trip.
- **Only the initiator starts one.** A responder whose send nonce reaches the limit stops sending
  on that session, and waits for the initiator.
- **The same static keys, no credential, no verifier.** Each side presents the static key of the
  session it replaces, and the initiator's first message has `fresh` clear. Each side checks that
  the remote static key equals the one it holds and that no credential came with it; a mismatch or
  a credential is a failed handshake, counted in `noise_handshake_failed`, and the current session
  stands. The verifier is not asked again, and the subject carries over. A rekey cannot change who
  is on the link. Each side therefore holds the remote static key (32 B) for as long as the link
  has a session. A rekey takes the next counter and passes the responder's MAC and counter checks
  like any first message (§4).
- **The responder picks the key phase.** If it has a current session, the new phase is that
  session's phase flipped. If it has none, the phase is 0. It sends the phase in the second
  message's encrypted flags byte, so the phase is authenticated. The initiator takes the phase from
  that payload.
- **No previous session is kept.** The new session waits in the handshake slot, unacknowledged on
  the initiator and pending on the responder, beside the current one, so a phase never names two
  sessions and a receiver never tries more than one key. When the new session is promoted, the one
  it replaces is discarded. The initiator sends on the new session once its confirmation is out
  (§4 initiator step 5), so in-order traffic loses nothing at the switch. A message sealed under the
  old keys that arrives after the switch is counted in `noise_stale`, which on an ordered carrier
  does not happen.
- **When the unacknowledged state begins.** The initiator enters it only after its last handshake
  message: on an IK pattern, once the responder's second message has arrived and passed, which the
  responder sends only after it accepted the initiator; on XXpsk3, once its verifier has accepted
  the responder and the third message is out. Nothing is sealed under the new session before then,
  and the link reports `up` only after the acknowledgement.
- **An abandoned unacknowledged rekey is a session boundary.** An initiator that abandons its
  unacknowledged session (at the attempt deadline, or when the application replaces the PSK while
  the handshake is in flight) discards its current session too: its confirmation is out, so the
  responder may already have switched. The link goes down (§10), and the next demand makes a fresh
  handshake, with `fresh` set. A responder whose pending session is discarded unconfirmed (at its
  expiry, or superseded by a newer first message) keeps its current session; the initiator's fresh
  handshake that follows is a session boundary on the responder when it becomes current (§10).
  Neither role falls back to a discarded session. A rekey attempt abandoned before its second
  message arrived leaves the current session standing on both sides.

## 7. Time: the application's `now`

**Normative.** A Noise link MUST NOT read a clock or arm a timer. Every deadline is checked only
when the application passes `now`, a monotonic value in the application's own units, through the
link's poll seam. The link reports its next deadline, so the application knows when to call
again. The deadlines are provided by the host, in the same units as `now`:

| deadline | side | what happens when `now` passes it |
| ---- | ---- | ---- |
| retry | initiator | before a second message: retransmit the first message (§4 initiator step 2). After it, while unacknowledged: resend a first contact's third message, then an empty confirmation (step 6). The interval doubles on each retry, up to a kind-private cap |
| attempt | initiator | end the attempt, and any unacknowledged session with it (§6). A held link MAY then start a new attempt, with a fresh ephemeral key and a new counter, unless it is held refused. An unheld link returns to `dormant` (below) |
| pending expiry | responder | discard the handshake in flight, waiting for its third message or its confirmation, counted from its first message, and count it in `noise_pending_expired` |
| `rekey_after` (age of the current session) | initiator | start a rekey (§6) |
| `reject_after` (age of the current session) | both | discard the session: the link goes down (§10) |

**An attempt on an unheld link stops at its attempt deadline.** An attempt that an operation
started, on a link that no standing binding holds (refcount 0), MAY retransmit on `now` until its
attempt deadline, and MUST then stop: the link returns to `dormant`, and no new attempt starts
without a new demand. That is RFC-0014 Amendment 1's "no background retry at refcount 0", applied
to a handshake. While a standing binding holds the link, attempts continue with no give-up bound
(RFC-0014 §4), unless the link is held refused (§4).

A deadline set to 0 is never due. **Without `now` calls, nothing expires by time**, and each
operation resolves on its other events: a handshake completes when its acknowledgement arrives, a
responder's handshake ends when another first message replaces it, and a session ends on a
completed rekey, on the nonce limit of §5, on `revoke` (§10), or on teardown. An application that
never calls with `now` still gets a working link. It gets no retransmission, so a lost handshake
datagram waits for the next demand.

## 8. Resources: the receiver pays, and nothing is allocated before the PSK is proven

**Normative.**

- **All session state is part of the link.** At rest a Noise link holds the current session, the
  remote static key and the subject, drawn from the **link's own source** when the link is built
  and sized at compile time. A handshake draws one **handshake slot** from the same source while it
  runs: the handshake state, the session it makes (with its keys) until that session is promoted,
  the verified identity awaiting promotion (§4), and the messages it resends or compares. The slot
  is returned when its session is promoted or the handshake ends otherwise. The initiator draws it
  when an attempt starts; the responder only after a first message passed the MAC and counter
  checks (§4).
- **The stored handshake messages** live in the handshake slot, on UDP only: the initiator's first
  message and, on a first contact, its third; the responder's first and second. To tell a
  byte-identical third message from any other, a responder MAY keep a 32-byte hash of the third
  message it processed in the slot. They are part of the link's state, not a queue, and the binding
  queues no frame while a handshake runs: a send with no session fails (§1).
- **The PSK and `K_mac`** are the application's key store's, one per PSK and never per link (§2).
  A link names its PSK by reference and holds no PSK or MAC key of its own. The node's static key
  pair is per node, not per link; a host that runs X25519 behind its crypto seam keeps the static
  secret out of the library.
- **Before the PSK is proven, a datagram costs the responder a bounded amount of CPU and no
  memory.** A first message is checked in the carrier's receive buffer: size and type, the
  byte-identical compare, and one HMAC-SHA-256 under `K_mac`. Key generation, the Diffie-Hellman
  and the slot draw run only after the MAC verifies and the counter is fresh. A first message that
  fails touches no state. A replayed first message passes the MAC and stops at the counter (§4),
  still before any Diffie-Hellman. The mark costs 8 bytes per UDP link; the WebSocket carrier keeps
  none (§13.8).
- **No library-internal buffers.** A transport message is decrypted **in place** in the receive
  segment the carrier drew from the link's source, and so is a handshake payload: the credential is
  read where it was decrypted, during the verifier call, and never copied. Sealing a frame needs a
  destination: the link draws one segment of `frame + 25` bytes from its own transmit source, or
  seals in place when it owns the frame's bytes. When the source is exhausted, the frame is dropped
  and counted in `dropped_tx`: backpressure, never an out-of-memory failure.
- **One peer per link.** On UDP this binding is for a point-to-point connection, which is what the
  `udp` kind is: one link, one peer, one session. A multi-peer listener over UDP is not specified;
  over a WebSocket, §13.8 defines one.

*Informative:* the reference implementation's block at rest is 104 B on an ESP32-C6 build with
the PSA backend (a 40-byte session holding key ids, whose tail padding holds the start of the
32-byte remote static key, the 33-byte subject, padding), asserted at compile time, plus the 8-byte mark and the two-word hook of the
list `revoke` walks in the link object (RFC-0038 §10.2).

## 9. Failure: counted, never answered in clear

**Normative.** The binding has no error message, no reject, no cookie and no plaintext reply. The
only handshake datagrams a responder ever sends are second messages, and it sends one only to a
first message whose MAC verified and whose counter was fresh (or to that message's byte-identical
retransmission from the same address), and on an IK pattern only after its verifier accepted the
initiator. Every failure is a silent drop on the wire and one counter step:

| what arrived | counted in |
| ---- | ---- |
| reserved type; the type of a pattern the receiver does not accept; a handshake datagram whose size is outside `[fixed, fixed + C]`; a transport datagram under 25 B or over `max_frame + 25`; a nonce at or above 2^62; a decrypted plaintext that is not exactly one frame | `malformed_rx` |
| a first message whose MAC fails; a handshake message whose tag fails, whose flags byte is invalid, whose first-contact first payload is not empty, or with an all-zero Diffie-Hellman result; a rekey whose remote static key changed or that carries a credential; a first message the responder could not take up (no handshake slot, or a mark it could not persist) | `noise_handshake_failed` |
| a handshake whose remote static key and credential the verifier refused | `noise_identity_refused` |
| a transport message whose tag fails | `noise_decrypt_failed` |
| a first message whose counter is not above the mark, or on the WebSocket carrier below the connection's last | `noise_handshake_replayed` |
| a transport message refused by the replay window | `noise_replayed` |
| a well-formed datagram for state this side does not hold: a phase with no session, a second message of another pattern or with no attempt waiting for it, a third message with no first contact waiting for it, a message for the other role, a byte-identical first message from another address, a challenge out of place on the WebSocket carrier (§13.8) | `noise_stale` |

Because nothing is answered, an initiator whose PSK is wrong, whose stored peer key is stale, or
whose credential the responder refuses learns nothing from the responder. It sees only a handshake
that never completes. That is deliberate: a reply would tell a prober that it reached a Noise
responder and what its attempt lacked.

## 10. What the link reports

**Normative.** The connection vertex's value stays the RFC-0014 liveness byte. No new state is
added.

| role | state | on a Noise link it means |
| ---- | ---- | ---- |
| DIAL | `dormant` | no session, and no attempt in flight; this includes a link held refused (§4) |
| DIAL | `dialing` | the first attempt is in flight, or its session is not acknowledged yet; once the confirmation is out, a send is admitted on that unacknowledged session (§1, §4) |
| DIAL | `up` | an acknowledged current session exists |
| DIAL | `reconnecting` | the link had a session, has lost it (rejected by age, by the nonce limit, or because the responder answered `fresh` with the same phase), and a new attempt, or its unacknowledged session, is in flight |
| LISTEN | `listening` | the carrier socket is bound. As RFC-0014 says of every LISTEN link, this reports that the socket can be reached, not that a peer is attached |
| LISTEN | `bind-failed` | the carrier socket could not bind |

- A rekey does **not** pass through `dialing`. The old session stays current until the new one is
  acknowledged, so the link stays `up` across it, unless the rekey is abandoned unacknowledged
  (§6).
- **A session boundary is a fresh peer, not a rekey.** The generation exists so that a pair
  issued by a far node that may have rebooted stops resolving (RFC-0029 §8.2). A side advances
  the connection vertex's generation, as a link going down with its tenancy kept does, when:
  - it discards its current session with no replacement (`reject_after`, the nonce limit,
    `revoke`, or an abandoned unacknowledged rekey, §6): the link goes down; or
  - a session whose peer set `fresh` (§2) becomes current (acknowledged on the initiator,
    confirmed on the responder) after an earlier session on this link: the far node started that
    handshake holding no session, so it may have rebooted. The link's first session ends nothing,
    since no pair can have been issued before it, so it advances nothing.

  A routine rekey, with `fresh` clear on both sides, advances nothing. It keeps every pair valid,
  so a rekey costs no fall-back to strings. Because a far node that rebooted can only reach this
  side through a fresh handshake, a Noise link always reports its session boundaries and needs no
  per-boot epoch (RFC-0029 §8.2 rule 4), even over UDP.
- **Subject.** The subject a link delivers frames under is the one its verifier returned for the
  remote static key the handshake proved (§4). It lives in the handshake slot from acceptance
  until the session is promoted, then in the link's state (a connection's, on a WebSocket
  listener) with the remote static key, until the link's last session ends, across every rekey.
  The link answers it for every frame it delivers, the one it held when it decrypted that frame,
  and the terminus hands it to the application's subject seam, where the ACL judges it (ADR-0018).
  On a node that relays an operation through a mount, the forward gate and the terminus judge the
  same subject: the link's verified subject when it has one, and the inbound link's name
  otherwise. The subject is **never sent**: no frame, record or read carries it. It is **not an
  address**: a subject derived from a credential, such as a role or a name, is not `peer_named`
  and never an addressing fact (ADR-0082). The binding grants no rights of its own. A frame is
  never delivered before a verified session exists, so no frame reaches the graph under an
  unverified identity.
- **Revoke.** `revoke(static_key)` is the policy's call into the binding. It ends, at once, what
  is bound to `static_key` on every Noise link of the node, and on a WebSocket listener on each
  accepted connection: the current session when the link's held remote static key equals it, and
  a handshake in flight whose remote static key, known or already verified, equals it (a verified
  identity awaiting promotion included), each a 32-byte compare. Sessions and handshakes bound to
  another key are untouched.
  1. What is bound is discarded and its keys wiped, as `reject_after` discards them (§7). A
     handshake whose remote key is not known yet cannot be for this key until it proves one, and
     then meets `verify`.
  2. A discarded current session is reported as a current session discarded with no replacement.
     **Over UDP**, the link goes down and the connection vertex's generation advances, and a
     LISTEN link keeps `listening`. Nothing is sent to the peer (§9). **Over a WebSocket**, the
     connection is closed (§13.6); an accepted connection's close ends that child only. A DIAL link
     that had a session or a handshake bound to the key goes `dormant` and is **held refused**
     (§4), so it does not re-dial the revoked key, whether or not a standing binding holds it,
     until the application releases it.
  3. The link-down notifier fires, so the peer's subscriptions are evicted as on any departure.
  4. **The next handshake is refused by `verify`, not by the binding.** The binding keeps no deny
     list. A policy MUST make `verify` refuse the key **before** it calls `revoke`. In that order no
     handshake can slip between the two: one verified before the policy changed is still in the
     link's state or slot, and `revoke` discards it; one verified after is refused.
  5. **Ordering against frames in flight.** `revoke` takes each link's lock, the lock the receive
     path holds while it decrypts a datagram and a send holds while it seals. The receive path
     releases it before it hands the frame to the router: no link lock is held across router
     delivery. No frame is decrypted, and none sealed, for that key on any link after `revoke`
     returns. A frame already decrypted may still be delivered, before or after `revoke` returns,
     under the subject it arrived with. A datagram already handed to the carrier is not recalled.
     `revoke` is not atomic across links; each link is cut under its own lock.
  6. **No timer.** `revoke` is an event. It runs on the policy's thread, synchronously, and arms
     nothing.

  *Informative:* the reference implementation finds the links by a walk of one intrusive list per
  `security_noise` instance, not an index: a two-word hook per link, a 32-byte compare per link or
  connection. A revoked device still holds the fleet PSK, so its first messages still pass the MAC
  and each of its IKpsk2 attempts costs the responder two Diffie-Hellmans before `verify` refuses
  it, bounded by that peer's own retry schedule. Replacing the PSK on the remaining devices
  restores the refusal before any Diffie-Hellman.

## 11. The `:stats.link.<child>` nouns

**Normative.** A Noise link adds these u64 nouns to its `:stats.link.<child>` block (reference/05
§The seam census record). Readers already MUST ignore unknown names, so the addition breaks no reader.
Every noun counts a failure or a loss symptom and is bumped off the success path only (cpp/core/STYLE.md
§Introspection, counting doctrine rule 1). Successes are not counted. The two challenge nouns of a
WebSocket responder are the exception: they count the seed rotations that bound a connection's
lifetime, and the connections each one closed (§13.8), so an operator can see both.

| noun | counts |
| ---- | ---- |
| `noise_handshake_failed` | handshake messages refused by the first-message MAC, a tag, the flags byte or payload, an all-zero Diffie-Hellman result or the rekey check, and first messages the responder could not take up (§9) |
| `noise_handshake_replayed` | first messages refused because their counter was not above the mark (§4), or on the WebSocket carrier below the connection's last (§13.8) |
| `noise_pending_superseded` | responder handshakes discarded unconfirmed, waiting for a third message or a confirmation, because a newer first message replaced them: the initiator restarted its attempt, which sizes the retry and attempt deadlines |
| `noise_pending_expired` | responder handshakes discarded unconfirmed at their expiry: the initiator went away mid-handshake |
| `noise_retransmits` | first messages and first-contact third messages retransmitted (initiator); stored second messages resent, and byte-identical third messages dropped (responder) |
| `noise_decrypt_failed` | transport messages refused by the tag check |
| `noise_replayed` | transport messages refused by the replay window |
| `noise_stale` | well-formed datagrams for state this side does not hold (§9) |
| `noise_expired` | sessions discarded by `reject_after` or by the nonce limit |
| `noise_oversize` | frames refused at send for exceeding `max_frame` |
| `noise_identity_refused` | handshakes whose remote static key and credential the verifier refused (§4) |
| `noise_challenge_reseeds` | WebSocket responder only: challenge seeds drawn after the first (§13.8) |
| `noise_challenge_epoch_closed` | WebSocket responder only: connections closed because the seed of their challenge was dropped (§13.8) |

`dropped_rx`, `malformed_rx` and `dropped_tx` keep their meanings: receive-source exhaustion, a
peer's malformed datagram, and transmit-source exhaustion. A monitor reads a key mismatch, a policy
refusal or a lossy path off the difference between two snapshots: a rising
`noise_handshake_failed` is a wrong PSK or a peer without one, a rising `noise_identity_refused` is
a peer the policy does not accept (a revoked one, or one whose credential it refuses), a rising
`noise_handshake_replayed` is a replayed first message (or an initiator that lost its counter), a
rising `noise_pending_superseded` is an initiator that restarts too soon, a rising
`noise_pending_expired` is one that vanishes mid-handshake, a rising `noise_replayed` is
duplication or replay, and a rising `noise_retransmits` is loss. The two pending causes are separate
counters because an operator sizes against them differently (cpp/core/STYLE.md §Introspection, counting
doctrine rule 4).

## 12. Security considerations (informative)

This section is informative, as RFC-0033 §10.1 directs.

### 12.1 What the binding gives, and what it does not

**It gives** confidentiality and integrity of every frame on the hop; mutual authentication of
static keys, each checked by the receiver's verifier policy; in the device family, proof of the
fleet PSK on top (in a client's claim, of the application's claim PSK); forward secrecy of each
session (§12.3); and replay refusal for transport messages.

- **Identity hiding.** A first contact encrypts both static keys and credentials, the initiator's
  against active and passive observers and the responder's against passive ones. An IK pattern
  encrypts the initiator's against anyone without the responder's static secret. The path sees
  types, sizes, timing and, in every XXpsk3 and IKpsk2 first message, the counter.
- **The counter is visible.** An initiator that uses its wall clock as the counter discloses it to
  the path. One that uses a boot counter discloses its reboots.
- **A credential means what the policy says.** The binding proves possession of a key. A policy
  that ignores the credential, such as a trust-on-first-use policy, leaves it unread.

**It does not give** end-to-end protection (ADR-0045 Decision 5; §12.10), and does not hide
traffic sizes or timing.

### 12.2 Guessing the PSK offline

A recorded first message lets a guess at the PSK be tested offline: each guess costs the
derivation of `K_mac` and one HMAC against the message's MAC. A PSK of 32 random bytes makes that
hopeless. A short or human-chosen secret does not. That is why §2 requires a deliberately slow
key-derivation function, applied by the application, for any PSK derived from a passphrase. The
library never derives one. A guessed PSK alone does not pass a handshake, which also needs a static
key the peer's verifier accepts.

### 12.3 Forward secrecy and key compromise

The session keys depend on `DH(e_i, e_r)`, on the static keys and, in the PSK patterns, on the
PSK. A static key or PSK that leaks after a session has ended does not decrypt that session,
because its ephemeral keys are gone. A compromise of a node's ed25519 seed compromises signing and
every future session its key authenticates, but not recorded past sessions. When a PSK is suspected
leaked, the remedy is to replace it on every device that shares it; a leaked static key is revoked
through the policy (§10).

### 12.4 One PSK, many links

Each UDP link keeps its own mark (§4), so a first message recorded on one link and replayed to
another link that shares its PSK passes the counter check there until that link's mark has passed
it. It costs that responder a handshake slot and Diffie-Hellman work until the handshake expires or
is superseded, and it cannot be completed without the original initiator's secrets. A PSK per
link pair keeps a replayed first message to the link it came from. On the WebSocket carrier a
first message is valid only under its connection's challenge, so a PSK shared by many initiators or
endpoints carries no replay between them (§13.8).

### 12.5 First-message replay

A first message is authenticated by the MAC under the PSK, but the PSK alone gives it no freshness.
There is no library clock to put a timestamp in it. Without the counter, one recorded first message
could be injected again at any time while the PSK lives: it would replace the responder's
handshake in flight, and it would cost the responder public-key work with no rate bound.

- **The counter** (§4) stops a replay after the MAC and before any Diffie-Hellman, at the cost of a
  wrong-PSK datagram. A replay therefore never reaches the handshake slot and never draws a
  Diffie-Hellman. If the mark is kept in RAM only, a responder reboot reopens a bounded window:
  each recorded first message with a counter above zero can be replayed at most once, in increasing
  order. That bounds the Diffie-Hellmans by the number of recordings. It cannot displace a live
  handshake either, because the live initiator's counter is always the highest, and the mark rises
  past every lower one as soon as the live first message passes its MAC. Persisting the mark closes
  even that window.
- **On the WebSocket carrier, the challenge** (§13.8) takes the counter's place across
  connections: a first message recorded on one connection fails the MAC on any other, with no
  state kept between connections, so a responder reboot opens no window.
- **The acknowledgement** (§4) makes `up` truthful whatever else puts the two sides out of step,
  such as a handshake that expired or a responder that rebooted mid-handshake.

**Why no application data rides in the first message.** A request in a handshake message would not
have the session's forward secrecy and could be replayed with it. Application data rides only in
transport messages.

### 12.6 Unauthenticated header bytes

The type byte and the nonce are not additional data. A changed nonce selects a different
ChaCha20 nonce, and a changed key phase selects a different key, so the tag fails in both cases.
The MAC covers a first message's type byte. A transport type changed to a handshake type, or the
reverse, changes the length class and fails §3. No header change can make a receiver accept a
message it would otherwise refuse. Keeping the associated data empty keeps the transport message
exactly a Noise transport message.

### 12.7 Denial of service

- **Without the PSK:** one HMAC-SHA-256 per datagram (§8), and no state. Nothing is answered.
- **With a replayed first message:** the same, plus one 8-byte compare against the mark. No
  Diffie-Hellman, no state, no answer (§12.5). On the WebSocket carrier a replay from another
  connection stops at the MAC itself (§13.8).
- **With the PSK and a fresh counter:** a responder spends public-key work and a handshake slot
  on any PSK holder before its verifier decides: two Diffie-Hellmans on an IKpsk2 first message,
  two on an XXpsk3 first message and one more on its third. A revoked device that still holds the
  fleet PSK is bounded by its own retry schedule (§10). No cookie is needed: a cookie exists to keep
  the Diffie-Hellman away from senders who have proved nothing, and here such a sender stops at the
  MAC and a replayer at the counter.
- **No amplification toward an unproven sender** (§4). The empty-message answer of §4 is 25 bytes
  for 25, and only to an authenticated message.
- **Flooding transport messages:** one tag check each, and at most one key per message (§6). The
  replay pre-check refuses a known nonce without decrypting.
- **Cost per handshake**, X25519 operations including key generation: a first contact, 4 on each
  side; IKpsk2, 5 on the responder (2 before the verifier) and 4 on the initiator. A policy adds
  its own, typically one or two signature verifications per credential.

### 12.8 Implementation hazards

Constant-time primitives where the host library offers them, and a fresh ephemeral key for
every attempt and every second message, in both roles, are normative clauses of §2 since RFC-0033
Amendment 1; this section only explains them. If both sides reused their ephemeral keys, the
session keys would repeat. A bad random source breaks every guarantee here, and the application
injects it, so the application owns it. Key material in released slots should be wiped.

### 12.9 A changed key looks like an absent peer

Every refusal is silent, a verifier's included. An initiator whose stored key is stale, or whose
credential the responder now refuses, sees only a handshake that never completes, and the
responder's `noise_identity_refused` and `noise_handshake_failed` are the operator's signal. This
is §9's choice: a reply would tell a prober what it reached.

### 12.10 Relays are per hop

A relay is a Tracer node, and every session of this binding ends at a Tracer node (§1). A client
that reaches a device through a relay runs one session to the relay, and the relay runs its own to
the device. The device authenticates the relay node: the subject it sees is the relay's, not the
client's. Through the relay's mount, an operation from the client is applied only if it passes the
relay's gate for the client and the device's gate for the relay node; no node computes an
intersection of the two (reference/05 §0x0A, "A mount narrows"). A relay can read and write what it
forwards. A claim through a relay is therefore a claim of the relay node, unless the application
runs its own end-to-end check above the link layer, which is outside this binding.

### 12.11 One key for two uses

The static key is the node's ed25519 signing key in X25519 form (§2). RFC-0038 §6.3 records why
that is sound: the two uses touch different secrets, every Diffie-Hellman result is hashed before
use, and a published proof covers the closest analysed construction. A future weakness of either
use would reach both.

## 13. The WebSocket carrier

This section is [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md)
Amendment 2, accepted 2026-11-10 (maintainer ruling, every question of its A2.13 as
recommended), as [RFC-0038](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md)
§7.5, §8 and §11.1 amend it: the carrier is per hop, its admission applies to every XXpsk3 and
IKpsk2 first message, and §13.11 gives the client family's IK its own admission. RFC-0038
Amendment 2 (2027-01-01) replaces the counter mark with a listener challenge (§13.8). A plain
WebSocket link is unchanged, and a build that does not select this carrier pays nothing for it.

### 13.1 What this adds

A browser cannot open a UDP socket, but it can open a WebSocket. This carrier lets a browser, an
app or a device reach a Tracer node over a WebSocket connection with this binding: a board serves
a browser directly, or a board dials a relay node. The far end of every connection is a Tracer node
that terminates the session, a relay node included (§12.10). A page served locally by the node can
keep using the plain WebSocket link.

A WebSocket **message** preserves its boundaries, which is the one property this page asks of a
carrier (§Terms). So this is the same binding over a second carrier, and not a stream binding:
the datagram of §3 travels unchanged as the content of one message.

**Normative.** A Noise link whose carrier is a WebSocket connection MUST follow every clause of
§1–§11, except where §13.2–§13.11 say otherwise.

### 13.2 Framing

**Normative.**

- **One datagram, one binary message.** One WebSocket data message of opcode `0x2` (binary) carries
  exactly one §3 datagram, type byte first. Nothing is added before or after it. The type codes,
  layouts and sizes of §3 apply unchanged, including `0x08`, the challenge (§13.8), which §3 lists
  for this carrier only.
- **The unit is the message, not the frame.** RFC 6455 §5.4 lets a sender or a proxy split
  a message into continuation frames. A receiver MUST reassemble and apply every §3 rule to the
  whole message. A sender SHOULD send each message as one frame.
- **Refuse, never truncate.** A receiver MUST drop a message above its current bound and count it
  once in `malformed_rx`. A fragmented message states no total length, so the receiver MUST apply
  the bound to the running total and MUST NOT buffer past it. The rest of that message is discarded
  through its FIN frame, and the connection is not closed. A browser cannot see a message before it
  is complete and cannot set a size limit, so a browser peer applies the bound on delivery instead.
- **The bound depends on proof.** Until a handshake on the connection has reached its proof
  (§13.8, §13.11), a responder's bound is the **largest first message it accepts**: 73 bytes for
  XXpsk3, `122 + C` for IKpsk2, and `98 + C` where a client endpoint also accepts IK. After the
  proof, the bound is `max_frame + 25` for the rest of the connection. An initiator's bound is
  `max_frame + 25` throughout, so §3's refusal applies to it per configuration: an initiator MUST
  refuse a `max_frame + 25` below the largest handshake datagram it sends or accepts with the
  patterns it can run, where `L` is its own credential. It sends a first message (73 for XXpsk3,
  `98 + L` for IK, `122 + L` for IKpsk2) and, on a first contact, a third (`66 + L`). It accepts a
  second message of `98 + C` (XXpsk3) or `50 + C` (IK and IKpsk2). So an initiator that can only
  run IK needs the larger of `98 + L` and `50 + C`, and one that can make a first contact the larger
  of those of XXpsk3 and of its family's IK pattern.
- **The size bound.** The WebSocket length field does not bound a message, so the Noise limit does
  (§3): a frame is at most 65519 bytes, and `max_frame` MUST NOT exceed that on this carrier. The
  path-MTU advice of §3 does not apply, because TCP segments the bytes. A plain WebSocket link can
  carry a larger frame, and moving such a link to Noise lowers its bound.
- **Text messages.** A data message of opcode `0x1` is dropped and counted in `malformed_rx`, even
  when its bytes would parse.
- **Compression.** A Noise endpoint MUST NOT accept `permessage-deflate`: a server leaves it out of
  its response. An initiator or dial-out client MUST close the connection if the negotiated
  extensions are not empty (`WebSocket.extensions` in a browser). Browsers offer the extension by
  default. Ciphertext does not compress, and an inflate context costs memory per connection.
- **Masking** follows RFC 6455 and is opaque to the binding. It is not a security property here.
- **Control frames and RFC 6455 errors.** Ping, Pong and Close carry no Noise message and are not
  authenticated. A violation of RFC 6455 itself is handled by the WebSocket layer as on a plain link.

The frame header adds to the 25 bytes of §3. In the `ws-handshake-transcript` case, the server's
17-byte challenge travels as 19 bytes, beginning `82 11 08`; the client's IKpsk2 first message of
151 bytes travels as 2 + 2 + 4 + 151 = 159 bytes, beginning `82 FE 00 97`, then the four masking
bytes; the server's 50-byte second message travels as 52 bytes, beginning `82 32`. A transport
message adds 2 to 10 bytes of header, plus 4 of mask from a client.

### 13.3 Telling a Noise link from a plain one

**Normative.**

- Whether a link uses Noise is **configuration on each side**. It is never negotiated. §1's rule
  holds: a Noise link MUST NOT fall back to the plain carrier.
- The client offers the subprotocol **`tracer-noise-v2`** in `Sec-WebSocket-Protocol`, which the
  browser `WebSocket` constructor can set, and the server selects it. A browser fails the
  connection if a subprotocol it offered is not selected, so the echo is required. A Noise link MUST
  close a connection on which the subprotocol was not agreed, and MUST NOT serve it. A plain link
  does not select this subprotocol. The header is not authenticated. It routes a connection to the
  right link and adds no protection. The subprotocol is the same for every pattern.
- **What the echo discloses.** A server MUST select the subprotocol for every upgrade it accepts for
  a Noise link, before and regardless of any Noise message. The echo tells whoever completes an
  upgrade that the endpoint serves this binding and its version. It discloses nothing about a PSK,
  a static key or a credential, about whether any first message passed, or about whether a session
  exists. So on this carrier §9's silence protects the **verdict on a Noise message**, and not the
  existence of the responder.
- A secured profile can require this binding for a link at compile time, so that the plain path for
  that link is not built.
- Once the upgrade completes, every data message on a Noise link is a §3 datagram. The in-band
  credential frame of [16 — WebSocket session authentication](16-websocket-session-auth.md) is not
  used on such a link. A check at the upgrade (a token or a cookie) can still apply, and binds only
  the connection that carried it.

### 13.4 Roles and the connection

**Normative.** One WebSocket connection carries one Noise link and one peer. The §4 **peer
address** rules do not apply: a connection has no source address, and a responder answers on the
connection the first message arrived on. Roles never swap (§4). The responder speaks first: its
first data message after the upgrade is the challenge (§13.8). The initiator's first data message
is its first message, sent only after the challenge has arrived.

The Noise role comes from the link's connection role, as §Terms says, and a WebSocket client is
normally a DIAL link. A node that opens the connection but answers the handshake on it, such as a
board that dials a relay node which then initiates, is configured as a **LISTEN link whose carrier
is an outbound connection** (a **dial-out responder**). The far end is a Tracer node that
terminates the session.

| Socket | Noise role | Reports (§10, RFC-0014) | Who opens the connection |
| --- | --- | --- | --- |
| client | initiator (DIAL) | The DIAL rows. `dialing` covers the upgrade and the handshake, and a completed upgrade alone never reports `up`. | A demand or a standing binding, as on any DIAL link. |
| server | responder (accepted connection) | The listener keeps the LISTEN rows. The accepted connection has no state of its own (below). | The peer. |
| client | responder (dial-out) | `listening` while the upgraded connection is open; `bind-failed` while it is not. It never reports `up` (RFC-0033 §15 Q4). | The link, when built. After a close or a failed open, it re-opens only when the application's `now` passes a retry deadline, so with no `now` it does not re-open. An operation never starts it, and with no session an operation fails at once (§1). |
| server | initiator | Not defined. A link MUST refuse to be built this way. | |

**An accepted connection** is a synthesized child of the listener's connection vertex, as any
accepted peer is ([19 — Transports are vertices](19-transports-are-vertices.md) §Pitfalls). It has
no connection vertex of its own. It holds its own sessions, remote static key and subject, and
`revoke` reaches it through the listener (§10).

**An endpoint** is the set of connections that one configuration binds to one PSK reference: all
the connections of a listener, or the successive connections of one dial-out responder. An endpoint
binds one PSK, so a device that serves both families on WebSocket does so on two endpoints, one per
PSK.

### 13.5 Ordering and reliability: what changes from UDP, and what does not

TCP orders and retransmits between the two ends of one TCP connection. A WebSocket connection can
pass through proxies that terminate TCP, and across them the ends get no authenticated ordering or
delivery guarantee. The binding therefore treats ordering as the common case and never as a
guarantee.

**Normative.**

- **The nonce stays explicit and the replay window stays.** §5 applies byte for byte, with the
  same check order and `W` at least 64. A receiver MUST NOT tighten it to strict in-order delivery,
  because concurrent senders draw nonces and write them as separate steps. A nonce gap is not a
  failure, and a sender that sealed a frame and then dropped it at the carrier leaves one.
- **No retransmission at this layer.** On this carrier, an initiator MUST NOT retransmit a first
  or third message and MUST NOT resend an empty confirmation (§4 initiator steps 2 and 6). The
  retry deadline of §7 is never armed. Each attempt sends each handshake message once. No frame is
  acknowledged or retransmitted. A duplicate first message is dropped and counted in
  `noise_retransmits`, and nothing is answered, because only the path can duplicate one. No
  handshake message is stored on this carrier.
- **The confirmation and acknowledgement stay.** They establish the session (§4) and are not
  per-frame acknowledgements. The responder's answer to an empty transport message also stays.
- **A connection that ends an attempt.** If a first handshake reaches its attempt deadline with no
  session on the connection, or the initiator's verifier refuses the responder, the initiator MUST
  close the connection. A new attempt uses a new connection, a new challenge and a fresh ephemeral
  key. A message dropped silently on the path is recovered only by this deadline. An
  application that passes no `now` has no such recovery, and its attempt waits until the
  connection closes.
- **Liveness.** A Pong proves that the next hop is alive, and a browser cannot send a Ping at all.
  An initiator that wants peer liveness MAY send an empty transport message, which the responder
  answers (§4 responder step 4), on a deadline taken from the application's `now`. Nothing here
  adds a message or a timer.

### 13.6 Session boundaries

A session is scoped to the WebSocket connection that carried its handshake.

**Normative.**

- A session MUST NOT be used on any other connection. A reconnect is always a new handshake, under
  the new connection's challenge and with a fresh ephemeral key.
- When the connection closes for any reason, each side discards every session and any handshake in
  flight on it. A Close frame is not authenticated, and it is read only as the fact that the
  carrier ended.
- **Where the boundary lands.** On a link with its own connection vertex (a DIAL link or a dial-out
  responder), a close is the §10 case of a current session discarded with no replacement: the link
  goes down, its tenancy is kept, and that vertex's generation advances. On an accepted connection
  the boundary ends that child only, as the close of a plain accepted connection does. It MUST NOT
  advance the generation of the listener's vertex, so one peer's close does not touch another's.
- Discarding a current session with no replacement (`reject_after`, the nonce limit, `revoke`, or
  an abandoned unacknowledged rekey) MUST close the connection. So a connection never outlives its
  last session, and it carries one unbroken chain of sessions from its first handshake. A
  completed rekey is not affected.
- A new connection starts with no session on either side, so both `fresh` bits are set. On a link
  with its own connection vertex, the boundary rule of §10 holds unchanged, and a reconnect can
  advance the generation once at the close and once when the new session becomes current. Both
  advances are correct. On an accepted connection the `fresh` trigger, like the close, advances
  nothing: a new peer MUST NOT advance the generation of the listener's vertex.

### 13.7 Rekey

**Normative.** §6 applies unchanged, in-band on the same connection: the handshake messages of a
rekey are binary messages like any others.

- The initiator sends on the new session once its confirmation is out (§6), and the connection is
  ordered between its two ends, so a rekey loses no frame at the switch. A frame under the old keys
  that a proxy delivers after the confirmation is counted in `noise_stale`.
- A rekey attempt that reaches its attempt deadline before its second message arrived ends without
  closing the connection, because the current session is still good. The next attempt uses a fresh
  ephemeral key and a counter above the connection's last. One abandoned unacknowledged discards the
  current session and so closes the connection (§13.6).
- A rekey whose handshake slot cannot be drawn is refused like a newcomer (§13.8) and keeps the
  current session until `reject_after`.

### 13.8 Resources and admission (XXpsk3 and IKpsk2)

**Normative.** A WebSocket server admits peers. The terms below replace §8's "drawn when the link
is built" and §4's counter mark on this carrier, for every XXpsk3 and IKpsk2 first message, a
client's claim included. The rest of §8 applies. §13.11 replaces this section for IK. This section
is [RFC-0038](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md)
Amendment 2 (2027-01-01) as it applies here.

**The challenge.** A connection is live and ordered before any Noise message, so the responder
speaks first on it, and a first message is valid only on the connection it was made for.

- **The responder sends one challenge per connection**, as its first data message after the
  upgrade: on an accepted connection after the server's 101, on a dial-out responder once the
  upgrade completes. It is a `0x08` datagram carrying a 16-byte **challenge nonce** (§3). It sends
  no other challenge on that connection.
- **The nonce MUST NOT repeat** for one responder identity: under one PSK, and, for IK, which has no
  PSK, under one responder static key, across connections, endpoints and the responder's reboots.
  Uniqueness is the requirement. The library has no clock and no entropy source of its own.
  - The nonce is derived with a PRF keyed by a secret **endpoint seed** that is independent of the
    PSK: `nonce = first 16 bytes of HMAC-SHA-256(key = seed, message = "Tracer over Noise v1
    challenge" ‖ id)`, where the label is 30 ASCII bytes and separates this use of HMAC-SHA-256 from
    every other in the binding, and `id` is a value the responder never repeats for two connections
    under one seed (in the reference implementation, the connection's slot index and that slot's
    tenancy generation, each u32 LE).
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
    in the order generations are drawn, only while its serial distance from it grows, reseeding when
    it does not; so every generation under one seed is distinct.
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
  - Under one seed no `id` repeats. The nonce is a 128-bit truncation, so the birthday bound applies
    to it: among `N` nonces issued under one PSK or one responder static key, under one seed or
    several, two are equal with probability at most `N(N − 1) / 2^129`, about 2^-49 for 2^40
    connections. Two seeds are equal with probability at most `n(n − 1) / 2^257` among `n` endpoint
    starts.
- **The challenge binds the handshake.** It is part of the Noise prologue of every handshake on the
  connection, in every pattern (§2), so a first message made on one connection fails its first tag
  check on any other.
- **The initiator waits for it.** It sends no first message on a connection before the challenge
  has arrived there. Every XXpsk3 and IKpsk2 first message it sends on the connection, first
  handshake and rekeys alike, is also MAC'd over that challenge (§2), so a replay of one stops
  before any Diffie-Hellman. Its attempt deadline (§7) covers
  the wait.
- **Other challenges.** A challenge that reaches a responder, a second challenge on one connection,
  and a challenge that arrives after the initiator's first message are dropped and counted in
  `noise_stale`. A `0x08` datagram of another size than 17 is counted in `malformed_rx`. The
  challenge is not authenticated: a changed nonce makes the first message fail the MAC or its first
  tag, which ends only that handshake, as closing the connection would.

**The counter, per connection.** The initiator's counter (§4) MUST strictly increase across the
first messages it sends on one connection. Its value on a connection's first handshake is free, at
least 1. The responder compares it with the last counter it accepted on the connection, 0 on a new
one. No boot counter, persisted value or shared clock is needed, and initiators that share a PSK do
not share a counter space.

**Order of admission.** A first message passes, in order:

1. size and type, with the pre-proof bound (§13.2);
2. the **MAC** over the connection's challenge (§2). A failure is counted in
   `noise_handshake_failed`, sends nothing, changes no state and runs no Diffie-Hellman;
3. the **counter** against the connection's last. An equal counter is a duplicate, dropped and
   counted in `noise_retransmits` (§13.5); a lower one is a replay, dropped and counted in
   `noise_handshake_replayed`. Neither runs a Diffie-Hellman. Otherwise the connection's last
   counter becomes this one;
4. only then the connection's **handshake slot** is drawn, before the ephemeral key and the
   Diffie-Hellman. The Noise processing and the verifier follow as §4 says.

- **No Noise state before the proof.** A connection's handshake slot MUST be drawn from the
  connection's own source only at that point. Before it, a connection costs what a plain
  WebSocket connection costs (the server's admission limit), reassembles at most the pre-proof
  bound (§13.2), and holds no Noise state. Its challenge is the only thing the responder sends it
  before the proof.
- **Exhaustion refuses the newcomer.** When the source is exhausted, the responder sends no second
  message and closes the connection, with the status it uses for any other close. It does not evict
  an existing session. The initiator's next attempt is on a new connection, under a new challenge.
  This answer goes only to a sender that passed the MAC and counter checks.

**No mark.** On this carrier a responder keeps no counter mark. There is nothing to restore at
start, persist when it rises, clear through a host seam, or reset when the PSK is replaced: §4's
mark and its seams are UDP's alone. Replacing the PSK still makes every first message made under
the old one fail the MAC. A PSK MAY be shared by any number of initiators on one endpoint, and by a
WebSocket endpoint and a UDP link: a first message made on one carrier fails the MAC on the other
(§2). Both hold only for a PSK that no initiator on the form before RFC-0038 Amendment 2
(`tracer-noise-v1`) still holds, because that form's first messages are not separated by carrier.

*Informative.* The reference implementation holds no byte per connection for the challenge beyond
the epoch bit: it derives the nonce again for the prologue and for the MAC check. The connection's
last counter lives in the connection state drawn at the proof.

**Connection lifetime.** An accepted connection is **live** while it holds a current session or an
unexpired handshake. An accepted connection that is not live MUST be closed, at the first of:

| Event | Driven by |
| --- | --- |
| No handshake reached its proof by `first_message`: for XXpsk3 and IKpsk2 the MAC and counter checks, for IK the verifier's acceptance of its first message (§13.11) | the application's `now` |
| A handshake expired (§7) and no current session exists | the application's `now` |
| The newcomer was refused (above, or §13.11) | the event |
| The current session was discarded with no replacement (§13.6) | the event |

- **`first_message`** is a responder deadline, in the units of `now` (§7), and is kind-private
  config, not a wire byte. It counts from the `now` the link last received when the connection was
  accepted. A link that has received none takes the first one it gets.
- On an accepted connection, neither `first_message` nor the pending expiry may be 0. A value of 0
  (never due, §7) is for a dial-out responder only, which waits at its relay node for a peer.
- **No timers.** Deadlines run only on `now`, and the link reports its next one. An application that
  never passes `now` has only the event-driven closes, so its connections stay until their peers
  leave. They remain bounded by the server's admission limit, which refuses newcomers. A listener
  reachable beyond its own administrative domain SHOULD pass `now`.
- **Failure stays silent.** §9 applies: a failed first message is dropped and counted, and is
  answered by nothing, including a Close frame. The connection stays open until `first_message`.
  Its close uses the same status as any other. The challenge is not an answer: it goes to every
  connection before any Noise message and says nothing about one (§13.10).

### 13.9 Browser constraints

The browser `WebSocket` API fixes what an initiator can do. These rules are the binding's response.

| Constraint | Consequence |
| --- | --- |
| No UDP; WebSocket only | This carrier. |
| No request headers, except the subprotocol | The subprotocol is the only upgrade-time signal (§13.3). |
| No Ping, no fragmentation control, whole messages only, no receive size limit | Liveness is an empty transport message (§13.5). A browser applies the size bound on delivery (§13.2). |
| An `https` page can only open `wss` | TLS on that hop is allowed and is **not relied on** (§13.10). |
| `send` does not block and does not report loss | A sender watches `bufferedAmount` and counts a refused frame in `dropped_tx`. Nothing is queued by the binding (§8). |
| Web Crypto has no ChaCha20-Poly1305, and not every browser offers X25519 in it | An implementation can use a WebAssembly build. §2's clause "constant time where the host library offers it" applies to whichever library it uses. |

**Normative.**

- A browser is in the client family: it holds a claim PSK the application gives it, never the
  fleet PSK, and its own static key.
- Ephemeral keys, and a static key the tab generates, MUST come from `crypto.getRandomValues` or an
  equivalent cryptographic source (§2).
- The initiator counter of a claim is scoped to its connection (§13.8): it strictly increases
  across the first messages of one connection, and the connection's first may be 1. A tab needs no
  clock, no persisted value and no coordination with other tabs that share its claim PSK. The u64
  still needs `BigInt`. IK carries no counter (§13.11).
- `now` is the application's own value. `performance.now()` suits it. A throttled background tab
  only delays a deadline.

### 13.10 Security considerations (informative)

- **What the path sees.** Between the two Tracer nodes of a connection, a proxy or observer sees
  Noise ciphertext, the message types, the challenge, the counter of every XXpsk3 and IKpsk2 first
  message, nonces, sizes and timing. It cannot read a frame or forge one. It can withhold traffic or
  close a connection, as any path can.
- **Replay.** A first message recorded on one connection fails on any other, because its prologue
  and MAC carry the first connection's challenge. An XXpsk3 or IKpsk2 one stops at the MAC, with no
  Diffie-Hellman. An IK one has no MAC and stops at the tag of its encrypted static key, after
  `es`: one X25519, no slot, no verifier call and no answer, where a fresh IK first message costs
  two and a verifier call (§13.11). Within a connection only the path can replay, and the
  per-connection counter stops a PSK pattern's replay before any Diffie-Hellman. None of this needs
  state that outlives the connection, so a responder reboot reopens nothing.
- **Pre-play.** A party on the initiator's path can hand it a challenge of its choosing and keep the
  first message made under it. The recording is useful only on a responder connection that issues
  the same nonce. The nonce is a PRF output under a secret seed, so such a party cannot predict one,
  and a recording is a 128-bit guess.
- **Sending before any proof.** The responder writes a challenge (19 bytes from a server, 23 from a
  dial-out responder, whose client frames are masked) to every connection that
  completes an upgrade, and keeps no state for it. This is no amplification: the peer has completed
  a TCP handshake and an upgrade request, both larger, from an address it receives at. The
  challenge tells the peer only what the subprotocol echo already does (§13.3). UDP keeps the mark
  because a UDP responder would have to answer any source address, a forged one included.
- **No downgrade.** The form is fixed by the carrier and its subprotocol and never negotiated: an
  endpoint offers or selects only `tracer-noise-v2`, an initiator always waits for the challenge
  and binds it, and a responder always checks it. Stripping the challenge leaves the initiator
  silent until its attempt deadline.
- **A clean break.** A peer on the form before RFC-0038 Amendment 2, such as a v0.25.1 build,
  offers or selects `tracer-noise-v1`. The two fail at the upgrade, before any Noise message,
  because the subprotocol is not agreed (§13.3): a server does not select it, and a client, a
  browser included, fails the connection.
- **TLS** on the connection is optional defence for it. Nothing here depends on it.
- **The page is inside the trust boundary.** Script that runs the binding sees the keys. A client's
  static key and claim PSK are as safe as the origin that serves the page.
- **The binding is per hop** (§1, §12.10). A relay node terminates the session and can read and
  write what it forwards.

### 13.11 The client family: IK on this carrier

**Normative.** A client's claim is XXpsk3 under an application-supplied PSK, admitted exactly as
§13.8 admits the device family. This section is about IK, the one pattern with no PSK. It replaces
§13.8 for IK; the rest of §8 holds.

**Nothing can be proven before public-key work on IK.** IK's first message proves the initiator's
key only after `es` and `ss`. A responder that accepts IK spends public-key work on any party that
can open a connection, and the bound on it is the server's admission limit and the order below, not
a secret (§12.7).

**IK order.**

1. Size and type, with a pre-proof bound of `98 + C`.
2. The duplicate check (§13.5).
3. `es`, `ss` and the tag check, computed without drawing a slot. A failure is counted in
   `noise_handshake_failed` and touches no state.
4. The verifier (§4). A refusal touches no state.
5. The application's **admission hook**, when installed: a host seam that may refuse a newcomer on
   the application's own clock or count. A refusal closes the connection.
6. **The slot draw**, from the connection's own source. Exhaustion refuses the newcomer as §13.8
   says: no second message, the connection closed, no existing session evicted.
7. The ephemeral key, `ee`, `se` and the second message. The bound becomes `max_frame + 25`.

**Counter scope: none for IK.** IK carries no counter and no MAC. The responder still sends the
challenge on every connection, because it learns the pattern only from the first message, and an IK
initiator waits for it like any other (§13.4); the challenge is in IK's prologue (§2). A session is
scoped to its connection (§13.6). A first message replayed on another connection fails at step 3,
at the tag of the encrypted static key, after `es`: one X25519, with `ss`, the verifier and the
slot draw never reached. Within a connection only the path can replay, and the path can already
close it.

**Connection lifetime.** §13.8's table applies, with the proof for IK being its first message
accepted by the verifier.

**Slots.** The current session; a handshake slot while a handshake runs, drawn at the slot-draw
point and at each rekey and returned when the handshake ends (a rekey refused for exhaustion keeps
the current session until `reject_after`); and the remote static key and the subject for the life
of the connection. No handshake message is stored on this carrier, and the credential is never
copied: it is read where it was decrypted in place, during the verifier call.

### 13.12 Conformance

**Conformance vectors** (the `noise/` category). A conforming WebSocket-carrier Noise link MUST
reproduce the following. The Noise bytes of every case are the `ikpsk2-link-up` case's
(Appendix A) made with the connection's challenge in the prologue, by the same two derivations
that gate that case; their tags and MACs differ from its bytes, and their keys and transport
datagrams equal them (§2). Each case is a directory
`conformance/vectors/v1/noise/<case>/` holding `ws.json` and its `description.md`.

| Case | Inputs | Expected |
| --- | --- | --- |
| `ws-handshake-transcript` | `ikpsk2-link-up`'s inputs, a fixed challenge nonce and a fixed masking key per client frame | every WebSocket frame byte for byte: the challenge, then the handshake made with it in the prologue, the first message's MAC over it; the handshake hash and keys |
| `ws-xxpsk3-claim-transcript` | `xxpsk3-browser-claim`'s inputs and the same challenge | the challenge, the three XXpsk3 messages made with it in the prologue, the first one MAC'd over it, then the confirmation and acknowledgement; the handshake hash and keys |
| `ws-ik-transcript` | `ik-browser-session`'s inputs and the same challenge | the challenge, the IK first and second messages made with it in the prologue; the handshake hash and keys |
| `ws-fragmented` | the same transcript, each message split into continuation frames at given offsets | identical reassembled datagrams and session keys |
| `ws-text-opcode` | a valid first message sent as opcode `0x1` | refused, `malformed_rx` |
| `ws-oversize-fragments` | after proof, fragments whose running total passes `max_frame + 25` | refused at the crossing fragment, counted once, later fragments discarded through FIN |
| `ws-oversize-single` | after proof, one unfragmented message above `max_frame + 25` | refused, `malformed_rx`, connection open |
| `ws-preproof-bound` | before proof, a message one byte past `122 + C` (379 bytes at `C` = 256), whole and fragmented | refused at byte 379, `malformed_rx` |
| `ws-ping-between-continuations` | a Ping between the continuation frames of a first message | identical reassembled datagram |
| `ws-challenge-replay` | the transcript's first message, made under its challenge, sent on a second connection whose challenge differs | refused at the MAC, `noise_handshake_failed`, no second message, no Diffie-Hellman |
| `ws-challenge-derivation` | endpoint seeds and connection ids, and the label in hex | each challenge nonce, known answers for the derivation above |
| `ws-challenge-replay-ik` | `ws-ik-transcript`'s first message on a second connection whose challenge differs | refused at the static key's tag after `es`, `noise_handshake_failed`, one X25519, no verifier call, no slot |

**Behaviour** an implementation demonstrates (over an in-memory WebSocket pair):

- A first message recorded on one connection and replayed on another fails, counted in
  `noise_handshake_failed`: an XXpsk3 or IKpsk2 one at the MAC with no Diffie-Hellman, an IK one at
  its first tag after exactly one.
- A connection that offers only `tracer-noise-v1` is refused at the upgrade, and a client whose
  offer of `tracer-noise-v2` is not selected closes.
- Three initiators under one PSK, whose counters are unrelated, all connect to one endpoint and
  rekey.
- The responder's first data message on every connection is its challenge, and an initiator sends
  no first message before it. A challenge at a responder, a second one, and one after the first
  message are counted in `noise_stale`.
- A rekey whose counter is not above the connection's last is refused before any Diffie-Hellman.
- A reseed leaves an open connection's challenge, and its rekeys, unchanged, and dropping a seed
  closes the connections whose epoch names it. Replacing the PSK changes no challenge already
  sent.
- A transport message from an earlier connection is refused on a new one.
- A message duplicated or reordered inside the window is handled as §5 says. One outside it is
  counted in `noise_replayed`.
- No handshake message is retransmitted when `now` passes a retry interval, and a duplicate first
  message is not answered.
- A rekey loses no in-order frame at the switch.
- A connection close fires the session boundary before any frame of the next session.
- A first message that fails the MAC sends nothing, and the connection closes only at
  `first_message`.
- A link configured for Noise does not serve a connection with no agreed subprotocol, and a server
  selects the subprotocol before any Noise message.
- No slot is drawn before the MAC and counter checks, nor before an IK responder's verifier.
  Exhaustion closes the newcomer and evicts no one. Pre-proof bounds hold at 73 (an XXpsk3 claim)
  and `98 + C` (IK).
- A verifier refusal on each side and in each pattern is counted and sends nothing, and a refused
  initiator closes the connection.
- Deflate is declined, and an initiator closes on non-empty extensions.
- Discarding a session with no replacement closes the connection.
- An attempt deadline closes a first handshake's connection, and does not close a rekey's whose
  second message has not arrived.
- An accepted connection is closed when its handshake expires with no current session.
- `max_frame` above 65519 is refused when the link is built.
- A dial-out responder reports `listening`, re-opens after a close, and never starts an attempt. A
  server initiator is refused when the link is built.
- `first_message` of 0 is never due on a dial-out responder and is refused on an accepted
  connection.
- One accepted connection closing does not advance the generation of the listener's vertex.
- `revoke` closes the connection bound to the key and leaves the listener's other connections
  untouched.

**Cost.** Per frame, 25 B as on UDP (§3), plus the WebSocket header the plain link already pays.
Per authenticated connection, the session state of §8, the handshake slot drawn after the proof.
The challenge adds 19 bytes on the wire per connection (23 from a dial-out
responder), a 1-bit epoch per connection and two seeds per endpoint, and this carrier keeps no
mark. It adds at most one SHA-256 compression to the prologue's hash and one to the MAC.

---

## Appendix A — Test vectors

A conforming Noise link reproduces every case below from its inputs. The cases are the files
`conformance/vectors/v1/noise/<case>/identity.json`, in RFC-0033's transcript shape (`case`,
`source`, `protocol_name`, `inputs`, `derived`, `outputs`), and the values here are anchors into
them.

### A.1 How they were produced

Offline, with no build of libtracer, by `conformance/vectors/v1/noise/gen_identity_vectors.py`:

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
- The framing (type byte, trailer `T`, transport header) is this page's and is written by the
  script alone. The two derivations share the `cryptography` package's primitives.

### A.2 Inputs shared by the cases

```
prologue             547261636572206f766572204e6f697365207631     ("Tracer over Noise v1")
psk                  000102…1f      (the fleet PSK; the claim PSK of the client case is 1f1e…00)
initiator e          202122…3f      responder e   404142…5f      (the rekey: c0…df and e0…ff)
device A seed        606162…7f      device B seed 808182…9f      browser X25519 static a0a1a2…bf
counter              4294967297 (boot 1, attempt 1), then +1 for each later first message
frames               0100040070696e67 ("ping"), 0100040070616e67 ("pang")
credentials          ASCII test strings (opaque to the binding), lengths 29, 61 and 32
```

### A.3 The cases and their anchor values

| case | protocol | datagram sizes | handshake hash |
| ---- | ---- | ---- | ---- |
| `ed25519-to-x25519` | the key map of §2, with five refused keys | — | — |
| `xxpsk3-first-contact` | XXpsk3, credentials in msg2 and msg3 | 73, 159, 95 | `e262bd80…d01d5606` |
| `ikpsk2-link-up` | IKpsk2, credential in msg1 | 151, 50 | `89505a7b…c7e2f1d5` |
| `ikpsk2-rekey` | IKpsk2, no credentials, key phase 1 | 122, 50 | `9dff18e1…016daac4` |
| `xxpsk3-browser-claim` | XXpsk3 under a claim PSK, device credential in msg2, none in msg3 | 73, 159, 66 | `7c412849…9f961263` |
| `ik-browser-session` | IK, grant in msg1 | 130, 50 | `205da180…26df7153` |
| `psk-first-message-mac` | §4's check on the first messages of the three XXpsk3 and IKpsk2 cases: one good, six refused, each with its counter and zero X25519 operations | — | — |

Key-map anchors: device A's ed25519 key `174553b4…82993fd5` maps to X25519 `e240f142…f7bf754a`, and
its seed to the scalar `d837bddf…cfe9bc4c`. Device B's key `cd14b37f…3ee5f3aa` and its negation
`cd14b37f…3ee5f32a` (the sign bit flipped) both map to `3de70cb2…11c8d234`.

### A.4 Worked example: an IKpsk2 link-up

The `ikpsk2-link-up` case: device A, holding device B's static key, links up with a 29-byte
credential in its first message, counter 4294967298. Its first message is 122 + 29 = 151 bytes:
the type, `e.pub`, the encrypted static key, the encrypted flags byte and credential, then `T`.

```
static A (X25519)  e240f142b821efa128c8a1b1ee98c5c2d0d6186429edeedd3cccde89f7bf754a
static B (X25519)  3de70cb2b9bb0bda3873d13e8a7cf4ea870dabeb296caa1dfce0a5f411c8d234
msg1 payload       016f70617175652063726564656e7469616c206f66206465766963652041
                   (flags 01, fresh; then the credential)

msg1 (151 B)  28
              358072d6365880d1aeea329adf9121383851ed21a28e3b75e965d0d2cd166254
              ffbc090dcb5604d435c941e9656551bb376c2933ba0138e6
              70b53fe0591764c79dece8a46608bef22af4f9a24798c599
              0229d65b68c365ac5537037188c3cc858ba9a83cc205
              29985da16bda1bbb44bf3f0ee34a8e2364aded00a5f690b0
              0200000001000000 2900002b89d43e106b7e23d94ce2ca92
msg2 (50 B)   29
              79a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51a
              91 2c7a2a029be0b616af2c9bf4dd280e8b
```

In `msg1`, after `e.pub` come the encrypted static key (48 bytes, two lines), the encrypted flags
byte and credential (30 bytes and the 16-byte tag, two lines), and the trailer `T`: the counter
`0200000001000000` and the 16-byte MAC. `msg2` carries the encrypted flags byte `02` (key phase 0,
`fresh`) and its tag, and no credential. After `Split()`:

```
handshake hash  89505a7bcc42d30994211c3f2bf35df168f5d88959b5479912ff6332c7e2f1d5
k_i2r           c9640642b3e530d1d5dd95f314ff3f7db0f948af77717d24a0690b8e795ade7d
k_r2i           82c026e025ae4e03f1dc9876580eae980a025d572b961bed9c91885e91a3bd7d
```

The initiator confirms with an empty message and then sends its request; the responder answers the
empty confirmation with an empty acknowledgement (§4 responder step 4), then its reply:

```
confirmation, initiator -> responder, n = 0 (25 B)
  04 0000000000000000 638fd091db4fc75645dc4f8cbe26943f
frame "ping", initiator -> responder, n = 1 (33 B)
  04 0100000000000000 e3326b350dd7340b d33ecc954513eddd85ca24182ce8eff6
acknowledgement, responder -> initiator, n = 0 (25 B)
  04 0000000000000000 8af8c49803308cfdf10417dc80b4a2df
frame "pang", responder -> initiator, n = 1 (33 B)
  04 0100000000000000 6412acf24101eb20 5afea645d598d428a54bd251dc169e10
```
