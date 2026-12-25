# Reference 23 — The Noise link binding

> **Normative annex of [Tracer v1](../spec/v1.md#3-wire-format), per v1 §3.** It applies to a link that uses the binding.

> **Status**: normative, v1, 2026-10-10. Incorporated by [docs/spec/v1.md](../spec/v1.md) §3 as an annex that applies **to a link that uses the binding**; a link that does not use it is unaffected. The authorising instrument is [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md), an **amendment**, accepted 2026-10-10 (maintainer ruling "all rec" on its §15; comment window waived by default and not invoked). Its §15 Q1 ruled that the binding's normative text lives on this page and not in the RFC, which stays the change record. §Terms is RFC-0033 §4, §1–§11 below are its §5.1–§5.11, §12 is its §6 and Appendix A is its Appendix A, carried over unchanged except for section cross-references. Appendix A.3 and A.4 carry the RFC's erratum of 2026-10-11: the responder answers the empty confirmation with an empty acknowledgement at n = 0, so `pang` goes at n = 1 (§4 responder step 7). §2 also carries [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md) Amendment 1 (accepted 2026-10-10), which made the implementation hazards of §12.8 normative. §13 carries [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md) Amendment 2 (accepted 2026-11-10, maintainer ruling), which adds a WebSocket carrier and moves no existing wire byte.
> **Numbering**: a bare section sign (§1–§13) on this page names a section of this page. A section of another document is always prefixed with its name (RFC-0014 §4, Noise §9, RFC-0033 §15 Q3).
> **See also**: [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md) for the motivation, the cost analysis across NARROW, MID and WIDE, the alternatives considered and the rulings; [ADR-0086](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0086-identity-is-app-level-key-plus-opaque-credential-anchored-names-are-a-policy.md) Decision 8 as amended 2026-10-10 (NNpsk0 when a link carries a PSK only; XX or IK when it carries identity, specified by [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993), which extends this page); [ADR-0045](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0045-in-graph-authentication-per-hop-ed25519-tofu-noise.md) Decisions 4 and 5; [19 — Transports are vertices](19-transports-are-vertices.md) for the connection vertex a Noise link has.

*Implementation status (informative):* the reference implementation ships this binding over UDP, on a host and on ESP-IDF: the `security_noise` module ([10 — Module catalog](10-module-catalog.md) §Security), with the `noise/` conformance category (RFC-0033 §12.2). On ESP-IDF, `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` turns it on, and the [noise_link example](../examples/esp-idf-noise-link.md) carries one request and its reply over two Noise links on an ESP32-C6. That example runs both links in one image over 127.0.0.1; a run between two ESP32-C6 boards, and the handshake and per-frame latency and throughput measured against the plain UDP link, are open in [#2064](https://github.com/avatarsd-llc/libtracer/issues/2064). The WebSocket carrier of §13 is not implemented yet ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)); its conformance vectors are in the `noise/` category, and no runner replays them yet.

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
- **Session.** The two transport keys, the send nonce and the replay window that one completed
  handshake yields.
- **Confirmation, acknowledgement.** The initiator's first transport message on a new session
  confirms it to the responder. The responder's first transport message on it acknowledges it to the
  initiator. A session is **confirmed** on the responder once the confirmation arrives, and
  **acknowledged** on the initiator once the acknowledgement arrives.
- **Counter, mark.** An application-supplied number in every first message that strictly increases
  across an initiator's attempts. The responder's **mark** is the highest counter it has accepted
  on a link.
- **Key phase.** One bit that tells a receiver which of its two sessions a transport message was
  sealed under. Each new session takes the other phase.

## The pattern (informative)

`NNpsk0` is the Noise pattern with no static keys in which the PSK is mixed in before the first
message:

```
NNpsk0:
  -> psk, e
  <- e, ee
```

It has three properties the binding relies on:

- **It needs nothing but the PSK.** No static key, no pinning, no credential.
- **The first message proves the PSK before any public-key work.** The responder checks the
  first message's tag with a key derived from the PSK. (It proves that a PSK holder made the
  message, not that the sender is live: §12.5.) A sender without the PSK costs the
  responder two key derivations and one 16-byte tag check, and never a Diffie-Hellman. That is
  what lets the responder pay nothing before the PSK is proven (§8).
- **The session is forward secret.** The `ee` exchange means a PSK that leaks later does not
  decrypt a recorded session (§12.3).

## What this page does not fix (informative)

RFC-0033 is silent on the following, and so is this page. None of them is a wire byte.

- **Config spellings.** The PSK reference, the deadlines of §7 and the retry cap are kind-private
  config (§2, §7). Their key names and default values are the kind's own, under the lean rule
  ([19](19-transports-are-vertices.md) §The lean rule), and are not fixed here.
- **Host seams.** The shape of the poll seam that takes `now` and reports the next deadline, the
  counter seam, the seam that clears the mark, the key-store seam that resolves the PSK reference,
  and the injected crypto and entropy seams are host API, not wire (§2, §4, §7).
- **Compile-time choices.** `W` MUST be at least 64 (§5). A larger `W`, and whether a build keeps a
  previous session (§6), are build-time policy with no default fixed here.
- **Later bindings.** The identity patterns (XX, IK, KK) are [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993)'s
  and extend this page (RFC-0033 §7), on both carriers (§13.11). Over UDP a multi-peer listener is
  left to a later amendment (§8, RFC-0033 §15 Q3); over a WebSocket, §13.8 defines one. A stream
  carrier can follow (RFC-0033 §2.3).
- **The WebSocket carrier's own choices.** The `first_message` deadline's key name and default
  (§13.8), the dial-out responder's retry deadline (§13.4), the close status used for every close
  (§13.8), the URL path a server serves the binding on, and how an intermediary pairs two
  connections (§13.4) are host or deployment choices, not wire. The subprotocol token
  `tracer-noise-v1` is fixed (§13.3).

## Conventions

The key words are those of [RFC 2119](https://www.rfc-editor.org/rfc/rfc2119). "Noise" means
*The Noise Protocol Framework*, revision 34 (2018-07-11). Byte strings are written in hex, and
multi-byte integers are little-endian, as everywhere in Tracer.

## 1. What the binding is, and where it sits

**Normative.** A link that carries Tracer frames inside a Noise session with this pattern MUST
follow §1–§11. A link that does not follow it is not a conforming Tracer Noise link
(ADR-0086 Decision 8).

- The binding sits **below the TLV layer**. The frames it carries are byte-identical to the frames
  the same link would carry without it, including any CRC trailer. The router, the codec and every
  conformance vector are unchanged.
- A Noise link **MUST NOT send any Tracer frame in clear**, and MUST NOT fall back to the plain
  carrier when it has no session. A send without a session fails as a send on a down link does
  (RFC-0014 §4: "ops on a down link fail fast").
- **An operation on a `dormant` Noise link fails at once.** RFC-0014 Amendment 5 makes this the
  rule for every `DIAL` link: an operation on a link that is not `up` fails at once with link-down,
  its frame is a counted drop, and on a `dormant` link it **starts** an attempt (it is a demand).
  Nothing waits for a dial. A caller that wants to send as soon as
  the session exists awaits the connection vertex's value reaching `up`, an ordinary `await` whose
  deadline the requester owns (RFC-0004 Amendment 3), and then sends. This is how the recovery
  case makes its first write. The §7 attempt deadline is the link's own attempt span, checked
  against the application's `now`; `connect_timeout` stays a config key, parsed and handed to the
  factory; binding it to the application's `now` is
  [#2304](https://github.com/avatarsd-llc/libtracer/issues/2304)'s.
  Nothing is queued in either case.
- The binding is **per hop**. A frame forwarded beyond the far node leaves this session there.
  Nothing here gives end-to-end protection, as ADR-0045 Decision 5 says.

## 2. Protocol name, prologue and PSK

**Normative.**

- **Protocol name:** the 36 ASCII bytes `Noise_NNpsk0_25519_ChaChaPoly_SHA256`. They are longer
  than `HASHLEN` (32), so the initial `h` is their SHA-256 (Noise §5.2).
- **Prologue:** the 20 ASCII bytes `Tracer over Noise v1`
  (`547261636572206f766572204e6f697365207631`). Both sides MUST use exactly these bytes. A future
  binding version changes the prologue, so two versions fail the first tag check instead of
  half-working.
- **PSK:** exactly 32 bytes (Noise §9). The application supplies it.
  - It MUST NOT appear in any frame, in any `SPEC` or `SETTINGS` record, or in any `:` field, and no
    read can return it. A `SPEC` that creates a Noise link names the PSK by **reference**, a
    key-store name that the application resolves locally. The key bytes come from a host seam,
    never from the wire. A creating `SPEC` can arrive over a link that is not protected, so a key
    carried in it would be exposed.
  - Each side of a link uses the same PSK. A PSK SHOULD be used by one link pair only (§12.4).
  - The PSK SHOULD be 32 bytes from a cryptographic random source. A PSK derived from a
    human-chosen secret MUST be derived by the application with a deliberately slow key-derivation
    function first (§12.2).
- **Handshake payloads:** each handshake payload starts with one **flags byte**.
  - First message: 9 bytes. The flags byte has bit 0 `fresh`, set when the initiator held no
    session as it began the attempt; bits 7–1 MUST be zero. Then the **initiator counter**, a u64
    little-endian (§4). The first message is larger than the second, so a responder never
    sends more than it received (§12.7).
  - Second message: 1 byte, the flags byte. Bit 0 is the key phase of the new session (§6). Bit 1
    is `fresh`, set when the responder held no current session as it answered. Bits 7–2 MUST be
    zero.
  - A receiver MUST treat any other payload as a failed handshake. The `fresh` bits drive the
    generation rule of §10.
  - No application data rides in a handshake message (§12.5). The counter is anti-replay
    metadata, not application data.
- **Crypto primitives:** X25519 (RFC 7748), ChaCha20-Poly1305 (RFC 8439) with Noise's nonce encoding
  (32 zero bits, then the 64-bit counter little-endian), and SHA-256 with Noise's HMAC-based HKDF.
  The **ephemeral keys** MUST come from a cryptographic random source that the application
  injects. The library has no entropy source of its own.
- **Implementation hazards** *(RFC-0033 Amendment 1, 2026-10-10)*. The primitives MUST be constant time where
  the host library offers it. Ephemeral keys MUST NOT be reused, in either role: an initiator draws a fresh one for
  every attempt, and a responder a fresh one for every second message it writes. Answering a
  byte-identical first message with the stored second message (§4) is not a reuse. If both sides
  reused theirs, the session keys would repeat.
- **An all-zero X25519 result is refused.** If `DH(e, re)` is 32 zero bytes (the peer sent a
  low-order point), the side computing it MUST abort the handshake. It sends nothing, keeps no
  state from that message and counts it in `noise_handshake_failed`. Implementations differ on this
  by default, so the binding fixes it.

## 3. Datagram framing and the size bound

**Normative.** One carrier datagram carries exactly one Noise message, preceded by a one-byte
**type**:

| type | message | layout after the type byte | datagram size |
| ---- | ---- | ---- | ---- |
| `0x01` | handshake, first message (`-> psk, e`) | `e.pub` (32) ‖ encrypted flags byte (1) and counter (8) ‖ tag (16) | exactly **58** B |
| `0x02` | handshake, second message (`<- e, ee`) | `e.pub` (32) ‖ encrypted flags byte (1) ‖ tag (16) | exactly **50** B |
| `0x04` | transport message, key phase 0 | `nonce` (u64 LE, 8) ‖ ciphertext (frame length) ‖ tag (16) | 25 B + frame |
| `0x05` | transport message, key phase 1 | as `0x04` | 25 B + frame |

Every other type value is reserved. A receiver MUST drop a datagram with a reserved type, or a
handshake datagram of any other length, and count it in `malformed_rx`. The type byte and the
nonce travel in clear and are not authenticated additional data. Changing either one makes the
tag check fail, so neither can steer a receiver into accepting anything (§12.6).

**A frame maps to exactly one transport message.**

- The plaintext of a transport message is either **empty** or **exactly one complete Tracer
  frame** (header, body and any trailer). An empty plaintext is a confirmation, an
  acknowledgement or an answer to one (§4), and is never delivered. A plaintext that does not parse as exactly one frame, with no byte left over,
  MUST be dropped after decryption and counted in `malformed_rx`.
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
- A receiver MUST drop a datagram above `max_frame + 25` bytes and count it in `malformed_rx`,
  under the same "refuse, never truncate" rule as the plain UDP link.
- A sender SHOULD keep `max_frame + 25` within the path MTU (1200 bytes is a safe default on an
  unknown path), because the binding does not fragment and a lost IP fragment loses the whole
  datagram.
- A carrier whose datagram bound is below 58 bytes cannot carry the first handshake message,
  and a Noise link MUST refuse to be built over it.

## 4. The handshake, the counter and the acknowledgement

**Normative.** The procedure follows Noise §5 for the NNpsk0 pattern (§The pattern), with the tokens processed
as Noise §9 requires for a PSK handshake: `psk` calls `MixKeyAndHash(psk)`, and every `e`
calls `MixKey(e.pub)` after `MixHash(e.pub)`. Appendix A traces every step.

A session is established in three steps: the two handshake messages, the **confirmation** (the
initiator's first transport message on the session) and the **acknowledgement** (the responder's
first transport message on it). One request and its reply take **two round trips**. The request
stands in for the confirmation and the reply for the acknowledgement. The initiator reports `up`
only after the acknowledgement.

**The initiator counter.** Every first message carries a u64 counter (§2). It MUST strictly
increase across all the attempts an initiator makes under one PSK. The retransmissions of one
attempt are byte-identical, so they carry the same counter. The counter comes from an application
seam, never from a library clock:

- an initiator that has a wall clock or a monotonic counter that survives its reboots uses it (for
  example, nanoseconds since an epoch);
- an initiator without one combines a **persisted boot counter** (a u32, incremented once per
  boot, so one flash write per boot) as the high half with an **attempt counter** kept in RAM as
  the low half;
- an initiator that can do neither must have its responder's mark cleared (below) after each of its
  reboots. Otherwise its counter is refused until it passes the old one.

**The responder's mark.** A responder keeps one u64 **mark** per link: the highest counter it has
accepted. It starts at 0, so the first counter must be at least 1.

- The mark **resets to 0 when the link's PSK is replaced**. A counter is only meaningful under the
  PSK it was accepted with.
- The application **can clear it** through a host seam, for example after replacing an initiator
  that lost its counter.
- It SHOULD be persisted across the responder's reboots, at one write each time it rises. If it is
  kept in RAM only, then after a responder reboot each recorded first message can be replayed at
  most once, in increasing counter order, until the live initiator's next attempt raises the mark
  past all of them (§12.5).

**Initiator (DIAL).**

1. A handshake **attempt** starts when the link is demanded and has no session, or when a rekey is
   due (§6). The initiator draws a fresh ephemeral key and the next counter, writes the first
   message (with `fresh` set if it holds no session), sends it, and keeps its 58 bytes and the
   handshake state in the link's handshake slot (§8).
2. While no valid second message has arrived, it **retransmits the same 58 bytes** each time the
   application's `now` passes the retry deadline (§7).
3. When a second message decrypts and its `ee` is not all zero (§2), the initiator splits the keys
   (Noise §5.2: the first key encrypts initiator→responder, the second responder→initiator), takes
   the key phase from the flags byte, and holds the result in its handshake slot as an
   **unacknowledged** session. It discards its previous session, whose phase the new one takes
   (§6). If the new phase equals its current session's phase, the responder has lost that
   session (its `fresh` bit says so), and the initiator discards its current session too.
4. It **confirms at once**: its first transport message on the new session is the confirmation. If
   the application sends a frame at that moment, such as a request, the frame is the confirmation.
   Otherwise the confirmation is empty.
5. On a **first handshake** there is no old session. Frames the application sends before the
   acknowledgement go out on the unacknowledged session: a send is admitted whenever the initiator
   holds a session, acknowledged or not. The link reports when it holds one (a host seam, §2), so
   an application that wants one request and reply in two round trips sends its request then. An
   application that waits for `up` takes three.
6. On a **rekey**, the initiator goes on sending frames on its old current session until the
   acknowledgement arrives, and sends only the confirmation (and the retries of step 7) on the new
   one. A new session that the responder does not hold therefore never carries a frame.
7. While the session is unacknowledged, each time `now` passes the retry deadline the initiator
   **resends an empty confirmation** on it (a new nonce each time) before it considers a new
   handshake. When `now` passes the attempt deadline, it abandons the unacknowledged session together
   with the attempt (§7).
8. The first authenticated transport message from the responder on the new session is the
   **acknowledgement**. The session becomes **current**, the old current one becomes **previous**,
   and the link reports `up` (§10).
9. A second message that fails its tag check, carries an invalid flags byte, or yields an all-zero
   `ee` is dropped and counted in `noise_handshake_failed`. A second message that arrives when no
   attempt is in flight is dropped and counted in `noise_stale`. Neither one is answered, and
   neither ends the attempt.

**Responder (LISTEN).** It processes a first message in this order. The order is normative,
because the checks are ordered by cost and the retransmit check must come before the counter
check.

1. **Retransmit.** A first message that is **byte-identical** to the one behind its pending session
   is answered with the stored second message, unchanged, and counted in `noise_retransmits`. It
   is checked before anything else: that message already passed the PSK and counter checks, and its
   counter is now equal to the mark, so it would fail the counter check. A fresh second message
   would split the two sides onto different keys.
2. **PSK proof.** The responder runs `MixKeyAndHash(psk)`, `MixHash(e.pub)` and `MixKey(e.pub)`,
   then checks the tag. If the tag fails, the datagram is dropped and counted in
   `noise_handshake_failed`. Nothing is sent, no state changes, and no Diffie-Hellman has run.
3. **Flags and counter.** An invalid flags byte is counted in `noise_handshake_failed`. A counter not
   above the mark is a **replay**: it is dropped and counted in `noise_handshake_replayed`. Nothing is
   sent and no Diffie-Hellman runs. Otherwise **the mark rises to the counter now**, whether or not
   the handshake later completes.
4. **Answer.** The responder draws a fresh ephemeral, computes `ee` (aborting on an all-zero result,
   §2), writes the second message with the key phase of §6 and its own `fresh` bit, sends it to
   the source address of the first message, and keeps the result as its **pending** session, with
   the stored second message. A pending session replaces an earlier pending one, which is counted in
   `noise_pending_superseded`. It never replaces the current session.
5. The responder MUST NOT send a transport message on a pending session. It goes on using its
   current session, if it has one, until the pending one is confirmed.
6. **Confirmation.** The first transport message in the pending session's phase that passes the
   tag and replay checks (§5) confirms it. The pending session becomes current, the old current
   one becomes previous, and the responder sends on the new session from then on.
7. **Acknowledgement.** The responder's first transport message on the new current session is the
   acknowledgement. It is the reply to a confirming request, when the application answers one. In
   any case, the responder **answers every empty transport message from the initiator with one
   empty transport message** on the same session. That acknowledges an empty confirmation, and it
   answers each resent confirmation of initiator step 7. The answer is no larger than the message
   it answers, and it goes only to an authenticated one.

**Roles do not swap.** A first message that reaches an initiator, or a second message that
reaches a responder, is dropped and counted in `noise_stale`. Two sides can never both initiate,
so the binding needs no tie-break.

**Peer address.** The initiator sends to its configured peer. The responder answers a first
message at that datagram's source address. It moves the address it sends its current session's
traffic to only on a transport message that passed the tag and replay checks. An unauthenticated
datagram never moves it, so a forged source address cannot redirect the session.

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

- **A rekey is a new handshake.** The initiator starts one under the limits of §5, when the
  application's `now` passes `rekey_after` (§7), or whenever the application asks. Noise's
  in-place `Rekey()` (Noise §11.3) is not used: a new handshake gives the new session fresh
  ephemeral keys, and so forward secrecy against the old session's keys, at the cost of one
  round trip.
- **Only the initiator starts one.** A responder whose send nonce reaches the limit stops sending
  on that session, and waits for the initiator.
- **The responder picks the key phase.** If it has a current session, the new phase is that
  session's phase flipped. If it has none, the phase is 0. It sends the phase in the second
  message's encrypted flags byte, so the phase is authenticated. The initiator takes the phase from
  that payload.
- **Two sessions overlap, never three.** When a session becomes current, the one it replaces
  becomes **previous**. The previous session receives only and never sends, so frames that were in
  flight under the old keys still land. A responder discards its previous session when it creates a
  pending one, because the pending session takes the previous session's phase. An initiator
  discards its previous session when it accepts a second message, for the same reason, and its
  current one too when the new phase equals it (§4 initiator step 3). These rules keep a phase
  from ever naming two sessions, so a receiver never tries more than one key.
- **Keeping a previous session is optional.** A build MAY keep none, which is a compile-time
  policy that suits the narrowest targets. Messages in the old phase are then counted in
  `noise_stale` rather than delivered.

## 7. Time: the application's `now`

**Normative.** A Noise link MUST NOT read a clock or arm a timer. Every deadline is checked only
when the application passes `now`, a monotonic value in the application's own units, through the
link's poll seam. The link reports its next deadline, so the application knows when to call
again. The deadlines are kind-private config, in the same units as `now`:

| deadline | side | what happens when `now` passes it |
| ---- | ---- | ---- |
| retry | initiator | before a second message: retransmit the first message (§4 initiator step 2). After it, while unacknowledged: resend an empty confirmation (step 7). The interval doubles on each retry, up to a kind-private cap |
| attempt | initiator | end the attempt, and any unacknowledged session with it. A held link MAY then start a new attempt, with a fresh ephemeral key and a new counter. An unheld link returns to `dormant` (below) |
| pending expiry | responder | discard the pending session, counted in `noise_pending_expired` |
| `rekey_after` (age of the current session) | initiator | start a rekey (§6) |
| `reject_after` (age of the current session) | both | discard the session: the link goes down (§10) |
| previous expiry | both | discard the previous session |

**An attempt on an unheld link stops at its attempt deadline.** An attempt that an operation
started, on a link that no standing binding holds (refcount 0), MAY retransmit on `now` until its
attempt deadline, and MUST then stop: the link returns to `dormant`, and no new attempt starts
without a new demand. That is RFC-0014 Amendment 1's "no background retry at refcount 0", applied
to a handshake. While a standing binding holds the link, attempts continue with no give-up bound
(RFC-0014 §4).

A deadline set to 0 is never due. **Without `now` calls, nothing expires by time**, and each
operation resolves on its other events: a handshake completes when its acknowledgement arrives, a
pending session ends when another first message replaces it, and a session ends on a completed
rekey, on the nonce limit of §5, or on teardown. An application that never calls with `now` still
gets a working link. It gets no retransmission, so a lost handshake datagram waits for the next
demand.

## 8. Resources: the receiver pays, and nothing is allocated before the PSK is proven

**Normative.**

- **All session state is part of the link.** A Noise link holds a fixed number of slots: the current
  session, the previous session (optional, §6) and one handshake slot, which holds the
  initiator's attempt or the responder's pending session together with its stored second message.
  They are drawn from the **link's own source** when the link is built, and sized at compile time.
  A handshake fills a slot that already exists. Nothing on the receive path allocates.
- **Before the PSK is proven, a datagram costs the responder a bounded amount of CPU and no memory.** A first
  message is checked in the carrier's receive buffer. The symmetric state after `MixHash(prologue)`
  and `MixKeyAndHash(psk)` is the same for every handshake on a link, so an implementation SHOULD
  compute it once when the link is built. What remains per datagram is one `MixHash`, one HKDF and
  one 16-byte tag check. Key generation and the Diffie-Hellman run only after the tag verifies. A
  first message that fails touches no state. A replayed first message passes the tag check and
  stops at the counter (§4), still before any Diffie-Hellman. The mark costs 8 bytes per link.
- **No library-internal buffers.** A transport message is decrypted **in place** in the receive
  segment the carrier drew from the link's source. Sealing a frame needs a destination: the link
  draws one segment of `frame + 25` bytes from its own transmit source, or seals in place when it
  owns the frame's bytes. When the source is exhausted, the frame is dropped and counted in
  `dropped_tx`: backpressure, never an out-of-memory failure.
- **The stored handshake messages** (the initiator's 58 bytes and the responder's 50) live in the
  handshake slot. They are part of the link's state, not a queue, and the binding queues no frame while a
  handshake runs: a send with no session, acknowledged or not, fails (§1).
- **One peer per link.** This binding is for a point-to-point connection, which is what the
  `udp` kind is: one link, one peer, one session. A multi-peer listener would draw a session per
  peer from its own source **only after** the first message's tag check, and refuse newcomers when
  the source is exhausted rather than evict anyone. It is left to a later amendment (RFC-0033 §15 Q3).

## 9. Failure: counted, never answered in clear

**Normative.** The binding has no error message, no reject, no cookie and no plaintext reply. The
only datagram a responder ever sends that is not a transport message is a second message, and it
sends one only to a first message whose PSK tag verified and whose counter was fresh (or to that
message's byte-identical retransmission). Every failure is a silent drop on the
wire and one counter step:

| what arrived | counted in |
| ---- | ---- |
| reserved type; a handshake datagram of the wrong length; a transport datagram under 25 B or over `max_frame + 25`; a nonce at or above 2^62; a decrypted plaintext that is not exactly one frame | `malformed_rx` |
| a handshake message whose tag fails (wrong PSK, or tampered), whose flags byte is invalid, or whose `ee` is all zero | `noise_handshake_failed` |
| a transport message whose tag fails | `noise_decrypt_failed` |
| a first message whose counter is not above the mark | `noise_handshake_replayed` |
| a transport message refused by the replay window | `noise_replayed` |
| a well-formed datagram for state this side does not hold: a phase with no session, a second message with no attempt in flight, a message for the other role | `noise_stale` |

Because nothing is answered, an initiator whose PSK is wrong learns nothing from the responder. It
sees only a handshake that never completes. That is deliberate: a reply would tell a prober that
it reached a Noise responder and that its guess was wrong.

## 10. What the link reports

**Normative.** The connection vertex's value stays the RFC-0014 liveness byte. No new state is
added.

| role | state | on a Noise link it means |
| ---- | ---- | ---- |
| DIAL | `dormant` | no session, and no attempt in flight |
| DIAL | `dialing` | the first attempt is in flight, or its session is not acknowledged yet |
| DIAL | `up` | an acknowledged current session exists |
| DIAL | `reconnecting` | the link had a session, has lost it (rejected by age, by the nonce limit, or because the responder answered `fresh` with the same phase), and a new attempt, or its unacknowledged session, is in flight |
| LISTEN | `listening` | the carrier socket is bound. As RFC-0014 says of every LISTEN link, this reports that the socket can be reached, not that a peer is attached |
| LISTEN | `bind-failed` | the carrier socket could not bind |

- A rekey does **not** pass through `dialing`. The old session stays current until the new one is
  acknowledged, so the link stays `up` across it.
- **A session boundary is a fresh peer, not a rekey.** The generation exists so that a pair
  issued by a far node that may have rebooted stops resolving (RFC-0029 §8.2). A side advances
  the connection vertex's generation, as a link going down with its tenancy kept does, when:
  - it discards its current session with no replacement (`reject_after`, or the nonce limit): the
    link goes down; or
  - a session whose peer set `fresh` (§2) becomes current (acknowledged on the initiator,
    confirmed on the responder) after an earlier session on this link: the far node started that
    handshake holding no session, so it may have rebooted. The link's first session ends nothing,
    since no pair can have been issued before it, so it advances nothing.

  A routine rekey, with `fresh` clear on both sides, advances nothing. It keeps every pair valid,
  including RFC-0027 labels while they last, so a rekey costs no fall-back to strings. Because a
  far node that rebooted can only reach this side through a fresh handshake, a Noise link always
  reports its session boundaries and needs no per-boot epoch (RFC-0029 §8.2 rule 4), even over UDP.
- **Subject.** The binding authenticates "a holder of this link's PSK" and nothing more. The frames
  a Noise link delivers carry the subject the application bound to that link through the subject
  seam (ADR-0018, ADR-0082). The binding grants no rights of its own. A frame is never delivered
  before the session exists, so no frame reaches the graph under an unauthenticated subject.

## 11. The `:stats.link.<child>` nouns

**Normative.** A Noise link adds these u64 nouns to its `:stats.link.<child>` block (reference/05
§The seam census record). Readers already MUST ignore unknown names, so the addition breaks no reader.
Every noun counts a failure or a loss symptom and is bumped off the success path only (cpp/core/STYLE.md
§Introspection, counting doctrine rule 1). Successes are not counted.

| noun | counts |
| ---- | ---- |
| `noise_handshake_failed` | handshake messages refused by the tag check, by the flags byte, or by an all-zero `ee` (§9) |
| `noise_handshake_replayed` | first messages refused because their counter was not above the mark (§4) |
| `noise_pending_superseded` | responder pending sessions discarded unconfirmed because a newer first message replaced them: the initiator restarted its attempt, which sizes the retry and attempt deadlines |
| `noise_pending_expired` | responder pending sessions discarded unconfirmed at their expiry: the initiator went away mid-handshake |
| `noise_retransmits` | first messages retransmitted (initiator), and stored second messages resent (responder) |
| `noise_decrypt_failed` | transport messages refused by the tag check |
| `noise_replayed` | transport messages refused by the replay window |
| `noise_stale` | well-formed datagrams for state this side does not hold (§9) |
| `noise_expired` | sessions discarded by `reject_after` or by the nonce limit |
| `noise_oversize` | frames refused at send for exceeding `max_frame` |

`dropped_rx`, `malformed_rx` and `dropped_tx` keep their meanings: receive-source exhaustion, a
peer's malformed datagram, and transmit-source exhaustion. A monitor reads an attack, a key mismatch or a
lossy path off the difference between two snapshots: a rising `noise_handshake_failed` is a wrong
PSK or a prober, a rising `noise_handshake_replayed` is a replayed first message (or an initiator
that lost its counter), a rising `noise_pending_superseded` is an initiator that restarts too soon,
a rising `noise_pending_expired` is one that vanishes mid-handshake, a rising `noise_replayed` is
duplication or replay, and a rising `noise_retransmits` is loss. The two pending causes are separate
counters because an operator sizes against them differently (cpp/core/STYLE.md §Introspection, counting
doctrine rule 4).

## 12. Security considerations (informative)

This section is informative, as RFC-0033 §10.1 directs.

### 12.1 What the binding gives, and what it does not

**It gives** confidentiality and integrity of every frame on the hop, against an attacker who does
not hold the PSK; mutual authentication of "a holder of the PSK"; forward secrecy of each session
(§12.3); and replay refusal for transport messages.

**It does not give** identity. Anyone who holds the PSK can play either role toward anyone else
who holds it. If one PSK is installed on many boards, every one of them can impersonate every
other. The binding is meant for a recovery or provisioning step between two parties that share a
secret. A standing deployment moves to the identity patterns of #1993 (RFC-0033 §7). The binding also does
not protect anything end to end (ADR-0045 Decision 5) and does not hide traffic sizes or timing.

### 12.2 The PSK is the whole secret

An attacker who records one handshake can test PSK guesses offline: each guess costs two HKDF
calls and one tag check against the first message. A PSK of 32 random bytes makes that hopeless.
A short or human-chosen secret does not. That is why §2 requires a deliberately slow
key-derivation function, applied by the application, for any PSK derived from a passphrase. The
library never derives one.

### 12.3 Forward secrecy and PSK compromise

The session keys depend on `DH(e_i, e_r)` and on the PSK. A PSK that leaks after a session has
ended does not decrypt that session, because its ephemeral keys are gone. A PSK that leaks while
an attacker is on the path lets the attacker run both handshakes and read everything after that
point. When a PSK is suspected leaked, the remedy is to replace it on both sides, and with
ephemeral keys that is enough for the future.

### 12.4 One PSK per link pair

Reusing one PSK across several link pairs lets a datagram recorded on one link be replayed to
another. On transport messages the replay window and the per-session keys defeat that. On a first
message the counter defeats it only on a link whose mark has already passed it, because each link
keeps its own mark (§4). The prologue binds the binding version, not the link. One PSK per link
pair keeps a replayed first message to the link it came from.

### 12.5 First-message replay

A first message is authenticated by the PSK, but the PSK alone gives it no freshness. There is no
library clock to put a timestamp in it, which is what WireGuard does. Without the counter, an
attacker who recorded **one** first message could inject it again from anywhere, at any time while
the PSK lives. That would buy two things:

- **a wedge:** injected during a handshake or a rekey, the replay would replace the responder's
  pending session, and the initiator would report `up` on a session the responder no longer held;
- **a Diffie-Hellman lever:** each replay would cost the responder a key generation and a
  Diffie-Hellman with no rate bound, enough to hold an MCU's core at a few dozen datagrams a
  second.

The binding closes both with two mechanisms, as ruled in RFC-0033 §15 Q7:

- **The counter** (§4) stops a replay after the tag check and before any Diffie-Hellman, at the
  cost of a wrong-PSK datagram. A replay therefore never reaches the pending session, so it cannot
  wedge a handshake, and it never draws a Diffie-Hellman. If the mark is kept in RAM only, a
  responder reboot reopens a bounded window: each recorded first message with a counter above zero
  can be replayed at most once, in increasing order. That bounds the Diffie-Hellmans by the number
  of recordings. It cannot wedge a live handshake either, because the live initiator's counter is
  always the highest, and the mark rises past every lower one as soon as the live first message
  passes its tag. Persisting the mark closes even that window.
- **The acknowledgement** (§4) makes `up` truthful whatever else puts the two sides out of step,
  such as a pending session that expired or a responder that rebooted mid-handshake. The initiator
  reports `up` only after the responder has proved, on the new session, that it holds it.

What a replay can still do is cost the responder a tag check and a counter compare, the same as a
datagram from a sender without the PSK.

**Why no application data rides in the first message.** Its payload is encrypted under a key
derived only from the PSK and the initiator's public ephemeral key, so it is not forward secret. A
request in it (a "0-RTT" recovery command) would also be readable by anyone who later learns the
PSK. Application data rides only in transport messages. The counter in the first message is
anti-replay metadata, not application data.

### 12.6 Unauthenticated header bytes

The type byte and the nonce are not additional data. A changed nonce selects a different
ChaCha20 nonce, and a changed key phase selects a different key, so the tag fails in both cases.
A transport type changed to a handshake type, or the reverse, changes the length class and fails
§3. No header change can make a receiver accept a message it would otherwise refuse. The cost of
leaving them out of the associated data is nothing, and keeping the associated data empty keeps
the transport message exactly a Noise transport message.

### 12.7 Denial of service

- **Without the PSK:** one `MixHash`, one HKDF and one tag check per datagram (§8), and no
  state. Nothing is answered.
- **With a replayed first message:** the same, plus one 8-byte compare against the mark. No
  Diffie-Hellman, no state, no answer (§12.5).
- **No amplification.** The first message is 58 bytes and the second 50 (§3), so a responder never
  sends more than it received, even to a spoofed source address. The empty-message answer of §4
  is 25 bytes for 25, and only to an authenticated message.
- **Flooding transport messages:** one tag check each, and at most one key per message (§6). The
  replay pre-check refuses a known nonce without decrypting.
- **No cookie is needed.** A cookie exchange exists to keep the Diffie-Hellman away from senders who
  have not proved anything. Here a sender without the PSK stops at the tag, and a replayer stops at
  the counter, both before any Diffie-Hellman. The only sender who can draw one is a holder of the
  PSK with a fresh counter, and a cookie would not stop that sender.

### 12.8 Implementation hazards

Constant-time primitives where the host library offers them, and a fresh ephemeral key for
every attempt and every second message, in both roles, are normative clauses of §2 since RFC-0033 Amendment 1; this
section only explains them. If both sides reused their ephemeral keys, the session keys would
repeat. A bad random source breaks every guarantee here, and the application injects it, so
the application owns it. Key material in released slots should be wiped.

## 13. The WebSocket carrier

This section is [RFC-0033](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md)
Amendment 2, accepted 2026-11-10 (maintainer ruling, every question of its A2.13 as
recommended). §13.1–§13.12 are its A2.1–A2.12, carried over with section cross-references
mapped to this page. It adds a carrier and moves no existing wire byte: §1–§12 and Appendix A
stand unchanged for UDP, a plain WebSocket link is unchanged, and a build that does not select
this carrier pays nothing for it.

### 13.1 What this adds

A browser cannot open a UDP socket, but it can open a WebSocket. This carrier lets a browser hold a
session with the node it connects to, and lets a node behind NAT dial out to a relay. A relay is a
Tracer node of its own, and the binding stays per hop through it (§1). The session ends at the
relay, which routes each frame as any forwarding hop does and sends it on over its own link. The
node behind the relay sees the relay's identity, not the browser's, and the rights each hop grants
narrow along the route ([05-protocol-tlvs.md](05-protocol-tlvs.md) §`0x0A`, "A mount narrows").
Nothing is claimed end to end through a relay (RFC-0033 §Erratum 2026-12-25). A page served
locally by the node keeps using the plain WebSocket link.

A WebSocket **message** preserves its boundaries, which is the one property this page asks of a
carrier (§Terms). So this is the same binding over a second carrier, and not a stream binding
(RFC-0033 §2.3): the datagram of §3 travels unchanged as the content of one message.

**Normative.** A Noise link whose carrier is a WebSocket connection MUST follow every clause of
§1–§11, except where §13.2–§13.9 say otherwise.

### 13.2 Framing

**Normative.**

- **One datagram, one binary message.** One WebSocket data message of opcode `0x2` (binary) carries
  exactly one §3 datagram, type byte first. Nothing is added before or after it. The type codes,
  layouts and sizes of §3 apply unchanged, and no type code is added.
- **The unit is the message, not the frame.** RFC 6455 §5.4 lets a sender or an intermediary split
  a message into continuation frames. A receiver MUST reassemble and apply every §3 rule to the
  whole message. A sender SHOULD send each message as one frame.
- **Refuse, never truncate.** A receiver MUST drop a message above its current bound and count it
  once in `malformed_rx`. A fragmented message states no total length, so the receiver MUST apply
  the bound to the running total and MUST NOT buffer past it. The rest of that message is discarded
  through its FIN frame, and the connection is not closed. A browser cannot see a message before it
  is complete and cannot set a size limit, so a browser peer applies the bound on delivery instead.
- **The bound depends on proof.** Until a first message on the connection has passed the PSK and
  counter checks (§13.8), a responder's bound is **58 bytes**, the only valid size of a message at
  that point (§3: 1 type + 32 `e.pub` + 9 payload + 16 tag). After the proof, the bound is
  `max_frame + 25` for the rest of the connection. An initiator's bound is `max_frame + 25`
  throughout.
- **The size bound.** The WebSocket length field does not bound a message, so the Noise limit does
  (§3): a frame is at most 65519 bytes, and `max_frame` MUST NOT exceed that on this carrier. The
  path-MTU advice of §3 does not apply, because TCP segments the bytes. A plain WebSocket link can
  carry a larger frame, and moving such a link to Noise lowers its bound.
- **Text messages.** A data message of opcode `0x1` is dropped and counted in `malformed_rx`, even
  when its bytes would parse.
- **Compression.** A Noise endpoint MUST NOT accept `permessage-deflate`: a server leaves it out of
  its response. An initiator or dial-out client MUST close the connection if the negotiated
  extensions are not empty (`WebSocket.extensions` in a browser). Browsers offer the extension by
  default, and neither endpoint controls a hop it is not on. Ciphertext does not compress, and an
  inflate context costs memory per connection.
- **Masking** follows RFC 6455 and is opaque to the binding. It is not a security property here.
- **Control frames and RFC 6455 errors.** Ping, Pong and Close carry no Noise message and are not
  authenticated. A violation of RFC 6455 itself is handled by the WebSocket layer as on a plain link.

The frame header adds to the 25 bytes of §3. A first message from a client is 2 + 4 + 58 = 64
bytes, beginning `82 BA`, then the four masking bytes. A second message from a server is
2 + 50 = 52 bytes, beginning `82 32`. A transport message adds 2 to 10 bytes of header, plus 4 of
mask from a client.

### 13.3 Telling a Noise link from a plain one

**Normative.**

- Whether a link uses Noise is **configuration on each side**. It is never negotiated. §1's rule
  holds: a Noise link MUST NOT fall back to the plain carrier.
- The client offers the subprotocol **`tracer-noise-v1`** in `Sec-WebSocket-Protocol`, which the
  browser `WebSocket` constructor can set, and the server selects it. A browser fails the
  connection if a subprotocol it offered is not selected, so the echo is required. A Noise link MUST
  close a connection on which the subprotocol was not agreed, and MUST NOT serve it. A plain link
  does not select this subprotocol. The header is not authenticated. It routes a connection to the
  right link and adds no protection.
- **What the echo discloses.** A server MUST select the subprotocol for every upgrade it accepts for
  a Noise link, before and regardless of any Noise message. The echo tells whoever completes an
  upgrade that the endpoint serves this binding and its version. It discloses nothing about a PSK,
  about whether any first message passed, or about whether a session exists. So on this carrier
  §9's silence protects the **verdict on a Noise message**, and not the existence of the responder.
- A secured profile can require this binding for a link at compile time, so that the plain path for
  that link is not built.
- Once the upgrade completes, every data message on a Noise link is a §3 datagram. The in-band
  credential frame of [16 — WebSocket session authentication](16-websocket-session-auth.md) is not
  used on such a link. A check at the upgrade (a token or a cookie) can still apply, but it binds
  only the hop that sees it, so it says nothing about the far end of a path through an
  intermediary.

### 13.4 Roles and the connection

**Normative.** One WebSocket connection carries one Noise link and one peer. The §4 **peer
address** rules do not apply: a connection has no source address, and a responder answers on the
connection the first message arrived on. Roles never swap (§4). An initiator sends its first
message as its first data message after the upgrade.

The Noise role comes from the link's connection role, as §Terms says, and a WebSocket client is
normally a DIAL link. A node that dials out to an intermediary and waits there for a peer is
configured as a **LISTEN link whose carrier is an outbound connection** (a **dial-out
responder**). How an intermediary pairs two connections is outside this binding.

| Socket | Noise role | Reports (§10, RFC-0014) | Who opens the connection |
| --- | --- | --- | --- |
| client | initiator (DIAL) | The DIAL rows. `dialing` covers the upgrade and the handshake, and a completed upgrade alone never reports `up`. | A demand or a standing binding, as on any DIAL link. |
| server | responder (accepted connection) | The listener keeps the LISTEN rows. The accepted connection has no state of its own (below). | The peer. |
| client | responder (dial-out) | `listening` while the upgraded connection is open; `bind-failed` while it is not. It never reports `up` (RFC-0033 §15 Q4). | The link, when built. After a close or a failed open, it re-opens only when the application's `now` passes a retry deadline, so with no `now` it does not re-open. An operation never starts it, and with no session an operation fails at once (§1). |
| server | initiator | Not defined. A link MUST refuse to be built this way. | |

**An accepted connection** is a synthesized child of the listener's connection vertex, as any
accepted peer is ([19 — Transports are vertices](19-transports-are-vertices.md) §Pitfalls). It has
no connection vertex of its own. This is the multi-peer listener that RFC-0033 §15 Q3 left to a
later amendment; §13.8 applies the terms RFC-0033 §15 Q3 set for it.

**An endpoint** is the set of connections that one configuration binds to one PSK reference: all
the connections of a listener, or the successive connections of one dial-out responder.

### 13.5 Ordering and reliability: what changes from UDP, and what does not

TCP orders and retransmits **between adjacent hops only**. Across an intermediary, the ends get no
authenticated ordering or delivery guarantee: an intermediary can drop, duplicate or reorder
messages. The binding therefore treats ordering as the common case and never as a guarantee.

**Normative.**

- **The nonce stays explicit and the replay window stays.** §5 applies byte for byte, with the
  same check order and `W` at least 64. A receiver MUST NOT tighten it to strict in-order delivery,
  because concurrent senders draw nonces and write them as separate steps. A nonce gap is not a
  failure, and a sender that sealed a frame and then dropped it at the carrier leaves one.
- **No retransmission at this layer.** On this carrier, an initiator MUST NOT retransmit a first
  message and MUST NOT resend an empty confirmation (§4 initiator steps 2 and 7). The retry deadline
  of §7 is never armed. Each attempt sends its first message once. No frame is acknowledged or
  retransmitted.
- **The confirmation and acknowledgement stay.** They establish the session (§4) and are not
  per-frame acknowledgements. The responder's answer to an empty transport message also stays.
- **The responder's retransmit check stays**, because an intermediary can duplicate a first message.
  It applies within one connection only.
- **A connection that ends an attempt.** If an attempt reaches its attempt deadline with no session
  on the connection, the initiator MUST close the connection. A new attempt uses a new connection,
  a fresh ephemeral key and a new counter. A message dropped silently on a path through an
  intermediary is recovered only by this deadline. An application that passes no `now` has no such
  recovery, and its attempt waits until the connection closes.
- **Liveness.** A Pong proves that the next hop is alive, and a browser cannot send a Ping at all.
  An initiator that wants peer liveness MAY send an empty transport message, which the responder
  answers (§4 responder step 7), on a deadline taken from the application's `now`. Nothing here
  adds a message or a timer.

### 13.6 Session boundaries

A session is scoped to the WebSocket connection that carried its handshake.

**Normative.**

- A session MUST NOT be used on any other connection. A reconnect is always a new handshake, with a
  fresh ephemeral key and a new counter.
- When the connection closes for any reason, each side discards every session and any handshake in
  flight on it. A Close frame is not authenticated, and it is read only as the fact that the
  carrier ended.
- **Where the boundary lands.** On a link with its own connection vertex (a DIAL link or a dial-out
  responder), a close is the §10 case of a current session discarded with no replacement: the link
  goes down, its tenancy is kept, and that vertex's generation advances. On an accepted connection
  the boundary ends that child only, as the close of a plain accepted connection does. It MUST NOT
  advance the generation of the listener's vertex, so one peer's close does not touch another's.
- Discarding a current session with no replacement (`reject_after`, or the nonce limit) MUST close
  the connection. So a connection never outlives its last session, and it carries one unbroken
  chain of sessions from its first handshake. A rekey is not affected.
- A new connection starts with no session on either side, so both `fresh` bits are set. On a link
  with its own connection vertex, the boundary rule of §10 holds unchanged, and a reconnect can
  advance the generation once at the close and once when the new session becomes current. Both
  advances are correct. On an accepted connection the `fresh` trigger, like the close, advances
  nothing: a new peer MUST NOT advance the generation of the listener's vertex.

### 13.7 Rekey

**Normative.** §6 applies unchanged, in-band on the same connection: the handshake messages of a
rekey are binary messages like any others.

- The old session keeps sending until the acknowledgement, as §4 initiator step 6 says. Those
  frames can reach the responder **after** the confirmation has made the new session current, even
  on an ordered path. A build without a previous session therefore still loses them, counted in
  `noise_stale`, exactly as on UDP. An ordered carrier does not make the previous session redundant.
- A rekey attempt that reaches its attempt deadline ends without closing the connection, because
  the current session is still good. The next attempt uses a fresh ephemeral key and a new counter.

### 13.8 Resources and admission (NNpsk0 only)

**Normative for NNpsk0.** This section depends on what NNpsk0's first message proves, and it does
not apply to any other pattern (§13.11). A WebSocket server admits peers. The terms below replace
§8's "drawn when the link is built" and §4's "one mark per link" on this carrier. The rest of §8
applies.

**Order of admission.** A first message passes the §4 responder steps in order: retransmit, PSK
proof, flags and counter. The mark rises at the counter check, as §4 says. Only then are the
connection's slots drawn, and the draw comes before the ephemeral key and the Diffie-Hellman.

- **No Noise state before the proof.** A connection's session and handshake slots MUST be drawn from
  the connection's own source only at that point. Before it, a connection costs what a plain
  WebSocket connection costs (the server's admission limit), reassembles at most 58 bytes (§13.2),
  and adds no bytes of Noise state beyond the mark per PSK.
- **Exhaustion refuses the newcomer.** When the source is exhausted, the responder sends no second
  message and closes the connection, with the status it uses for any other close. It does not evict
  an existing session. The mark has already risen, so the initiator's next attempt uses a new
  counter, as every attempt does. This answer goes only to a sender that passed the PSK check.

**Connection lifetime.** An accepted connection is **live** while it holds a current session or an
unexpired pending session. An accepted connection that is not live MUST be closed, at the first of:

| Event | Driven by |
| --- | --- |
| No first message passed the checks by `first_message` | the application's `now` |
| A pending session expired (§7) and no current session exists | the application's `now` |
| The newcomer was refused (above) | the event |
| The current session was discarded with no replacement (§13.6) | the event |

- **`first_message`** is a responder deadline, in the units of `now` (§7), and is kind-private
  config, not a wire byte. It counts from the `now` the link last received when the connection was
  accepted. A link that has received none takes the first one it gets.
- On an accepted connection, neither `first_message` nor the pending expiry may be 0. A value of 0
  (never due, §7) is for a dial-out responder only, which waits at an intermediary for a peer.
- **No timers.** Deadlines run only on `now`, and the link reports its next one. An application that
  never passes `now` has only the event-driven closes, so its connections stay until their peers
  leave. They remain bounded by the server's admission limit, which refuses newcomers. A listener
  reachable beyond its own administrative domain SHOULD pass `now`.
- **Failure stays silent.** §9 applies: a failed first message is dropped and counted, and is
  answered by nothing, including a Close frame. The connection stays open until `first_message`.
  Its close uses the same status as any other.

**The counter mark.**

- A responder keeps one mark per PSK across the connections of an endpoint (§13.4), and advances it
  atomically. It SHOULD persist it (§4). NNpsk0 has nothing else to scope it to.
- A PSK SHOULD have **one live initiator**. Two initiators on one PSK share one counter space: the
  one whose counter is lower has its first handshakes and rekeys refused, counted in
  `noise_handshake_replayed`, for as long as the other keeps raising the mark. A refused rekey ends
  at `reject_after`, which closes the connection (§13.6). Many peers on one node call for the
  identity patterns of [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993).
- A PSK SHOULD NOT be shared between a WebSocket endpoint and a UDP link (§2): the two hold separate
  marks.

**An initiator whose counter went lower** is refused silently and cannot tell why. The responder's
`noise_handshake_replayed` is the signal for the operator.

- **Replacing the PSK is the only recovery for that initiator.** The mark resets (§4), and every
  first message made under the old PSK stops passing the PSK check, so nothing is left behind.
- **Clearing the mark is not a recovery for that case.** It helps only an initiator whose new counter
  is at or above every counter used earlier under this PSK. After a clear the mark is 0, so a first
  message recorded earlier passes the counter check again, each at most once and in increasing
  counter order. One with a higher counter raises the mark above a lower-counter initiator, which is
  then refused again. Such a message earns a pending session that cannot be confirmed without the
  PSK, and costs one Diffie-Hellman and one connection slot until the pending expiry. When a clear
  does apply, the initiator SHOULD connect immediately after it.
- An initiator whose source is a clock is admitted again without action once the clock passes the
  mark.

**A far-future counter.** A counter above the mark is accepted however large it is: the binding has
no clock to compare it with, and a first message with one passes only if its sender holds the PSK.
Once accepted, the mark holds that value, and an initiator with an ordinary counter is refused until
the PSK is replaced. **This limit stands on NNpsk0:** the responder cannot bound a counter, and a clear cannot distinguish
earlier first messages from current ones.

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

- Ephemeral keys MUST come from `crypto.getRandomValues` or an equivalent cryptographic source (§2).
- The initiator counter (§4) MUST strictly increase across attempts under one PSK. A browser
  SHOULD use the larger of the wall clock in nanoseconds and the persisted value plus one. The u64
  needs `BigInt`, and `Date.now()` resolves only to the millisecond, so tabs that share a PSK MUST
  coordinate through the persisted value. Only persistence protects against a clock stepping back:
  a private window has none, so after such a step its first messages are refused until the clock
  passes the mark or the operator acts (§13.8).
- `now` is the application's own value. `performance.now()` suits it. A throttled background tab
  only delays a deadline.

### 13.10 Security considerations (informative)

- **What a relay sees.** A relay is a Tracer node, so the session ends there. It reads every frame
  it forwards and re-encrypts it on its own session toward the next node. A deployment trusts a
  relay as far as it trusts any forwarding node: the relay's gate judges the browser, and the node
  behind it judges the relay.
- **What the carrier path sees.** Anything between two Tracer nodes that is not one of them sees
  Noise ciphertext, the two message types, nonces, sizes and timing. It cannot read a frame or forge
  one. It can withhold traffic or close a connection, as any path can.
- **TLS** on any hop is optional defence for that hop. The binding does not depend on it.
- **The page is inside the trust boundary.** Script that runs the binding sees the keys, so the
  session is only as trustworthy as the origin the page came from.
- **The binding remains per hop in Tracer's sense** (§1). The Noise hop ends at the next Tracer
  node, relay or not. A frame forwarded onward leaves this session there.
- **The PSK** is still one per link pair (§12.4). A browser holds the PSK that the application gives
  it, and §13.8 states what sharing one means.

### 13.11 Identity patterns

**Only NNpsk0 is conforming on this carrier** until [#1993](https://github.com/avatarsd-llc/libtracer/issues/1993)
specifies the identity patterns (RFC-0033 Amendment 2, A2.13 Q1).

§13.2–§13.7 do not depend on the pattern, and the attachment rules of RFC-0033 §7 apply to them
unchanged. §13.8 does depend on it. XX's first message has no PSK and no tag, and IK and KK reach
their tag only after public-key work (RFC-0033 §7). #1993 MUST therefore supply its own admission
order, its slot-draw point, its pre-proof reassembly bound and its counter scope for this carrier.
The credential in the handshake payload and the verifier policy are also #1993's.

### 13.12 Conformance

**Conformance vectors** (the `noise/` category, RFC-0033 §12.2). A conforming WebSocket-carrier
Noise link MUST reproduce the following. The Noise bytes of every case are Appendix A's, so a
third-party Noise library gates them as it does Appendix A. Each case is a directory
`conformance/vectors/v1/noise/<case>/` holding `ws.json` and its `description.md`.

| Case | Inputs | Expected |
| --- | --- | --- |
| `ws-handshake-transcript` | Appendix A inputs and a fixed masking key per client frame | every WebSocket frame byte for byte, with Appendix A's datagrams as the payloads |
| `ws-fragmented` | the same transcript, each message split into continuation frames at given offsets | identical reassembled datagrams and session keys |
| `ws-text-opcode` | a valid first message sent as opcode `0x1` | refused, `malformed_rx` |
| `ws-oversize-fragments` | after proof, fragments whose running total passes `max_frame + 25` | refused at the crossing fragment, counted once, later fragments discarded through FIN |
| `ws-oversize-single` | after proof, one unfragmented message above `max_frame + 25` | refused, `malformed_rx`, connection open |
| `ws-preproof-bound` | before proof, a message of 59 bytes, whole and fragmented | refused at byte 59, `malformed_rx` |
| `ws-ping-between-continuations` | a Ping between the continuation frames of a first message | identical reassembled datagram |

**Behaviour** an implementation demonstrates (RFC-0033 §12.3 style, over an in-memory WebSocket
pair with a test intermediary):

- A first message recorded on one connection and replayed on another is refused and counted in
  `noise_handshake_replayed`.
- A transport message from an earlier connection is refused on a new one.
- A message duplicated or reordered inside the window is handled as §5 says. One outside it is
  counted in `noise_replayed`.
- No first message is retransmitted when `now` passes a retry interval.
- A rekey with frames in flight delivers old-phase frames that arrive after the confirmation.
- A connection close fires the session boundary before any frame of the next session.
- A first message that fails the tag check sends nothing, and the connection closes only at
  `first_message`.
- A link configured for Noise does not serve a connection with no agreed subprotocol, and a server
  selects the subprotocol before any Noise message.
- No slot is drawn before the PSK and counter checks. Exhaustion closes the newcomer and evicts no
  one.
- Deflate is declined, and an initiator closes on non-empty extensions.
- Discarding a session with no replacement closes the connection.
- An attempt deadline closes a first handshake's connection, and does not close a rekey's.
- An accepted connection is closed when a pending session expires with no current session.
- `max_frame` above 65519 is refused when the link is built.
- A dial-out responder reports `listening`, re-opens after a close, and never starts an attempt. A
  server initiator is refused when the link is built.
- `first_message` of 0 is never due on a dial-out responder and is refused on an accepted
  connection.
- Two connections racing one PSK's mark: exactly one counter wins.
- One accepted connection closing does not advance the generation of the listener's vertex.
- After a mark clear, a recorded first message earns only an unconfirmable pending session.

**Cost.** Per frame, 25 B as on UDP (§3), plus the WebSocket header the plain link already pays.
Per authenticated connection, the session state of §8, drawn after the PSK proof. The mark is 8 B
per PSK instead of per link.

---

## Appendix A — Test vectors (informative worked example)

Appendix A is the worked example of §2–§5: one complete handshake and four transport messages, byte for byte. A conforming Noise link reproduces every datagram from the inputs.

### A.1 How they were produced

No third-party Noise implementation was available offline when RFC-0033 was drafted. The vectors
were therefore computed by a short Python script (A.4), written from the Noise text (revision 34:
§5 processing rules, §9 PSK handshakes, §11.4 out-of-order transport messages, §12 crypto
functions), over the `cryptography` package's X25519, ChaCha20-Poly1305 and HMAC-SHA-256.
The script checks itself in three ways:

- the initiator and the responder are separate state objects, and the script asserts that they reach
  the same handshake hash and the same transport keys, and that each opens the other's messages;
- every HKDF output is checked against an independent RFC 5869 HKDF (Noise's HKDF is RFC 5869
  with `salt = ck` and empty `info`);
- the initiator's ephemeral public key equals the public key that widely used TLS 1.3 walk-through
  examples publish for the private key `20 21 … 3f`, an X25519 result checked independently.

None of these checks would catch a misreading of the Noise token rules shared by both sides. At
review, a second derivation written independently from the Noise text reproduced the first draft's
vectors byte for byte. The vectors below differ from that draft only in the handshake payloads of
§2 (the flags bytes and the counter). Those change the handshake hash chain from the first
payload on and leave the transport keys unchanged. As ruled (RFC-0033 §15 Q6), a third-party implementation
must reproduce them by #2064's first slice.

### A.2 Inputs

```
protocol name   Noise_NNpsk0_25519_ChaChaPoly_SHA256
prologue        547261636572206f766572204e6f697365207631      ("Tracer over Noise v1")
psk             000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f
initiator e     202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f   (private)
responder e     404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f   (private)
frame i->r      0100040070696e67      VALUE "ping" (type 0x01, opt 0x00, len 4)
frame r->i      0100040070616e67      VALUE "pang"
flags msg1      01   (fresh: the initiator held no session)
counter         0000000100000001   (boot 1, attempt 1; on the wire as u64 LE 0100000001000000)
msg1 payload    010100000001000000
flags msg2      02   (key phase 0, fresh: the responder held no current session)
```

### A.3 Outputs

Derived public values:

```
initiator e.pub 358072d6365880d1aeea329adf9121383851ed21a28e3b75e965d0d2cd166254
responder e.pub 79a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51a
DH(e_i, e_r)    04c304fb1ca83cee75e206344231f33797e07d9929db670994b7c6fbeb1dc255
```

The symmetric state after each step (`ck`, `h`, `k`; `k` is the cipher key the step leaves):

```
InitializeSymmetric
  ck f0b890826fb8e6584af6948d227169c381c9ed6a4c1c90df4b9ff454fa947f7b
  h  f0b890826fb8e6584af6948d227169c381c9ed6a4c1c90df4b9ff454fa947f7b
  k  (empty)
MixHash(prologue)
  ck f0b890826fb8e6584af6948d227169c381c9ed6a4c1c90df4b9ff454fa947f7b
  h  7e5554a8f4a6abb452fc4d771075d6beac9b01cb254da598ca336c0c59f6aa33
-> psk: MixKeyAndHash(psk)
  ck 9b4711ec9740e2ed66c6b7dd318498a099fb3af117ed91c3afe7be34409d7e10
  h  f17ba3006857f586a12770439732f0743e0a6828120276209ecc13c03a0f63a5
  k  a70be24398b39bb16173ac9e9915f5e476934de93c561f8706ecfb65d1d70192
-> e: MixHash(e.pub), MixKey(e.pub)
  ck 4bbe7fe7eab33e763d98f1fe9317d8897a7a9a04a88c24044826dbc2c6dc328d
  h  db820b8ecaf5fb8251d2c02ade5a068902ced283abd5a09a5a3b8fc81a4aca84
  k  9dd2bab4f776313d2482a17e73fdb37c763a50befe22035eed9d712ba42064f7
-> payload: EncryptAndHash(010100000001000000)
  h  0c32366b9eff6d8a91281c32e2215ef9d68bc7116d35d15ec6134af103232b13
<- e: MixHash(e.pub), MixKey(e.pub)
  ck b807d66b184d23acaf8f449ba584cfdd795dc30e9397383d32de3a5cace355f0
  h  ae34928f61fe43786b5a099ae01961de783df919b1de23dcaff20a106548ad9b
  k  8451c478b7eb0f6e2665d44af680e48923b413c2acc8f6568b8d5028c4ce897e
<- ee: MixKey(DH(e, re))
  ck 6b8a5bc652b3f9778cf22aa99918204288e05858977cd52ca474b347ac1e27c1
  k  fb638e73cc98b3390ce667b57f857412953104f938ffa43e949945f0dbcc6adc
<- payload: EncryptAndHash(02)
  h  37f20e686b103bcec0394595c60564fa5eebe6daab15de29ca2fc0c289802e80
```

The datagrams, type byte first:

```
msg1 (58 B)  01
             358072d6365880d1aeea329adf9121383851ed21a28e3b75e965d0d2cd166254
             305dfcc173612b6516 04ae630d4c171a9f19e1d41b12b973f2
msg2 (50 B)  02
             79a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51a
             94 5968a975a98d942d263ea658be0b1b91
```

(After the ephemeral key come the encrypted payload, which is 9 bytes in `msg1` and 1 byte in
`msg2`, and then its 16-byte tag.)

After `Split()`:

```
handshake hash  37f20e686b103bcec0394595c60564fa5eebe6daab15de29ca2fc0c289802e80
k_i2r           810cde8f99b1a2a5a863e41b93fd1c11b29ab8fee3f3edcb662e163b245164ca
k_r2i           f8ca9cf382ec15ac3609fa976595baafec96af6729b05edab8e41839ed09f6cd
```

Transport messages (type `04` = key phase 0, then the nonce, the ciphertext and the tag). In this
transcript the initiator confirms with an empty message and then sends its request. The responder
answers the empty confirmation with an empty message (§4 responder step 7; erratum
2026-10-11), which is its first message on the session and so the acknowledgement. Its reply to
the request follows at the next nonce:

```
confirmation, initiator -> responder, n = 0, empty plaintext (25 B)
  04 0000000000000000 b215c81b607068db3638292cc0825965

frame "ping", initiator -> responder, n = 1 (33 B)
  04 0100000000000000 843c7ef02f4b3184 8add30c2b08aa1eef0985b2201f08621

acknowledgement, responder -> initiator, n = 0, empty plaintext (25 B)
  04 0000000000000000 4a986111144b7702d0a867a37da80f23

frame "pang", responder -> initiator, n = 1 (33 B)
  04 0100000000000000 d4df8a687acd1ca4 14ed6223ec12519b15a8e6edc0328c18
```

### A.4 The generator

Run with Python 3 and the `cryptography` package. It prints the two handshake datagrams, the
handshake hash, the two transport keys and the four transport messages of A.3, each as one hex
line. It does not print the step-by-step symmetric states. It fails if the two sides disagree.

```python
import hashlib, hmac, struct
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

NAME, PROLOGUE = b"Noise_NNpsk0_25519_ChaChaPoly_SHA256", b"Tracer over Noise v1"
PSK, E_I, E_R = bytes(range(0, 32)), bytes(range(32, 64)), bytes(range(64, 96))
PING, PANG = bytes.fromhex("0100040070696e67"), bytes.fromhex("0100040070616e67")
P1 = b"\x01" + struct.pack("<Q", (1 << 32) | 1)  # msg1 payload: flags (fresh), counter (boot 1, attempt 1)

def sha(*p): return hashlib.sha256(b"".join(p)).digest()
def nonce(n): return b"\0" * 4 + struct.pack("<Q", n)
def pub(k): return X25519PrivateKey.from_private_bytes(k).public_key().public_bytes(
    serialization.Encoding.Raw, serialization.PublicFormat.Raw)
def dh(k, p):
    out = X25519PrivateKey.from_private_bytes(k).exchange(X25519PublicKey.from_public_bytes(p))
    assert out != bytes(32), "an all-zero X25519 result is refused (§2)"
    return out

def hkdf(ck, ikm, n):
    tk, out, prev = hmac.new(ck, ikm, hashlib.sha256).digest(), [], b""
    for i in range(1, n + 1):
        prev = hmac.new(tk, prev + bytes([i]), hashlib.sha256).digest()
        out.append(prev)
    assert b"".join(out) == HKDF(hashes.SHA256(), 32 * n, salt=ck, info=b"").derive(ikm)
    return out

class Sym:
    def __init__(s):
        s.h = NAME.ljust(32, b"\0") if len(NAME) <= 32 else sha(NAME)
        s.ck, s.k, s.n = s.h, None, 0
        s.mix_hash(PROLOGUE)
    def mix_hash(s, d): s.h = sha(s.h, d)
    def mix_key(s, ikm): s.ck, s.k = hkdf(s.ck, ikm, 2); s.n = 0
    def mix_key_and_hash(s, ikm):
        s.ck, th, s.k = hkdf(s.ck, ikm, 3); s.mix_hash(th); s.n = 0
    def e(s, p): s.mix_hash(p); s.mix_key(p)            # psk handshake: e also calls MixKey
    def enc(s, pt):
        ct = ChaCha20Poly1305(s.k).encrypt(nonce(s.n), pt, s.h); s.n += 1; s.mix_hash(ct); return ct
    def dec(s, ct):
        pt = ChaCha20Poly1305(s.k).decrypt(nonce(s.n), ct, s.h); s.n += 1; s.mix_hash(ct); return pt

def seal(k, n, pt): return b"\x04" + struct.pack("<Q", n) + ChaCha20Poly1305(k).encrypt(nonce(n), pt, b"")
def unseal(k, d):
    n = struct.unpack("<Q", d[1:9])[0]; return n, ChaCha20Poly1305(k).decrypt(nonce(n), d[9:], b"")

i, r = Sym(), Sym()
i.mix_key_and_hash(PSK); i.e(pub(E_I)); m1 = b"\x01" + pub(E_I) + i.enc(P1)
r.mix_key_and_hash(PSK); r.e(m1[1:33]); assert r.dec(m1[33:]) == P1
r.e(pub(E_R)); r.mix_key(dh(E_R, m1[1:33])); m2 = b"\x02" + pub(E_R) + r.enc(b"\x02")  # phase 0, fresh
i.e(m2[1:33]); i.mix_key(dh(E_I, m2[1:33])); assert i.dec(m2[33:]) == b"\x02"
(k1, k2), (r1, r2) = hkdf(i.ck, b"", 2), hkdf(r.ck, b"", 2)
assert (k1, k2, i.h) == (r1, r2, r.h) and (len(m1), len(m2)) == (58, 50)
c, f = seal(k1, 0, b""), seal(k1, 1, PING)
a, g = seal(k2, 0, b""), seal(k2, 1, PANG)  # the empty confirmation is answered first (§4 step 7)
assert unseal(r1, c) == (0, b"") and unseal(r1, f) == (1, PING)
assert unseal(r2, a) == (0, b"") and unseal(r2, g) == (1, PANG)
for name, v in (("msg1", m1), ("msg2", m2), ("hash", i.h), ("k_i2r", k1), ("k_r2i", k2),
                ("confirm", c), ("ping", f), ("ack", a), ("pang", g)):
    print(name, v.hex())
```
