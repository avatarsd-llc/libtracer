# Noise links

## In one paragraph

A Noise link carries Tracer frames inside a Noise session over a datagram carrier, UDP on a
host. Each end proves its own static key, its `:identity` ed25519 key in X25519 form, and both
prove the fleet's 32-byte pre-shared key. Two devices meet with an `XXpsk3` first contact and link
up afterwards with `IKpsk2`, which is also every rekey. Every first message ends in a MAC keyed
from the PSK, checked before the responder does any public-key work, and the session is forward
secret, so a key that leaks later does not open a recorded session. The application's verifier
policy turns the proven key and the peer's opaque credential into a subject, or refuses it. Each
frame then travels as one encrypted transport message, 25 bytes larger than the frame, and the
frames the router sees are the same bytes it would see on a plain link. The link never sends a
frame in clear, never answers a failure, and reads no clock: every deadline runs on the `now` the
application passes it.

## The picture

```{mermaid}
:caption: "Legend: vermillion = peer, blue = frame."
flowchart LR
    accTitle: An IKpsk2 link-up from first message to the first reply
    accDescr: The initiator, the DIAL side, holds the responder's static key and sends a 122-byte first message plus its credential, ending in the PSK MAC. The responder checks the MAC before any Diffie-Hellman, proves the initiator's key, asks its verifier, and answers with a 50-byte second message. The initiator asks its own verifier and confirms the session at once; its request travels on the new session, and the responder's reply acknowledges it, after which the initiator reports up. Each later frame is one transport message, 25 bytes larger than the frame.
    I[[initiator, DIAL]]:::peer ==>|"UDP: first message, 122 B + credential, MAC"| R[[responder, LISTEN]]:::peer
    R ==>|"second message, 50 B"| I
    I ==>|"confirmation, then the request"| T[/"frame + 25 B"/]:::frame
    T ==> R
    R ==>|"reply: the acknowledgement, then up"| I
```

## When you need it

When frames cross a network you do not trust and the devices of one fleet must tell each other
apart: two boards on a shared Wi-Fi, a gateway and its devices, a host and a tool. A device that
leaks the fleet PSK holds only its own static key, so it cannot pose as another device, and a
policy can revoke one device without re-keying the rest. Use it where TLS would need
certificates the devices cannot manage.

## How it works

**The keys come from the application.** A `SPEC` that creates a Noise link names the PSK by
reference; the application's key store resolves it. The key never appears in a frame, a
`SETTINGS` record or a `:` field, and no read returns it. The node key is the application's too,
installed once per node, and so is the peer key for an IKpsk2 link-up: where it came from (a
first contact the policy accepted, a credential, provisioning) is the application's business. The
ephemeral keys come from a random source the application injects, fresh for every attempt and
every answer.

**The handshake.** The DIAL side starts an attempt when the link is demanded and has no session:
a send fails at once, counted in `dropped_tx`, and starts one. With the peer's key it links up
with IKpsk2, without it it makes an XXpsk3 first contact; it never falls back from one to the
other. The first message ends in a counter that must rise across attempts and the PSK MAC, and the
responder keeps the highest counter it has accepted, its mark, so a recorded first message is
refused once a newer counter has been accepted. A request and its reply take two round trips on
IKpsk2 and two and a half on a first contact, and the link reports `up` only after the reply.

**The verifier.** Each side asks the application's policy once per handshake, with the peer's
proven static key and its opaque credential. A refusal is counted in `noise_identity_refused` and
answered by nothing; a DIAL link whose policy refused is held refused, starting no attempt until
the application releases it. The library ships no policy: trust on first use, a credential check,
a peer list are all the application's.

**Transport messages.** Each carries its 64-bit nonce in clear and is opened in place in the
receive buffer. A 64-message replay window refuses a duplicate. A frame is never split and never
packed with another; one larger than `max_frame` is refused at send, counted in
`noise_oversize`.

**Silence on failure.** A wrong key, a tampered message, a replay, a stale message or a refused
peer is dropped and counted, and nothing is sent back, so a prober learns nothing. The eleven
`noise_*` counters are readable as the link's `:stats.link.<child>` record.

**Time.** `sweep(now, deadline)`, called directly or through the transport vertex's own
`sweep`, runs the retry, attempt, pending and rekey deadlines on the application's clock and
returns the next one. A deadline of 0 is never due. Without `sweep`, nothing expires and nothing
is retransmitted; a lost datagram waits for the next demand.

**Rekey.** Only the initiator starts one: when `now` passes `rekey_after`, when its send nonce
reaches 2^60, or when the application calls `rekey()`. It is an IKpsk2 handshake with the same
static keys and no credential, and the policy is not asked again. The link stays `up` throughout.
Once its confirmation is out the initiator sends on the new session, and the responder switches on
the first message of it. No previous session is kept, so a message under the old keys arriving
after the switch is stale; in order, nothing is lost.

**The subject and revoke.** The subject the policy answered is the link's per-peer subject for
every frame it delivers, judged by the ACL through the [subject lookup](identity.md), at the
terminus and at a relaying node's door alike. A policy that stops trusting a key makes its
verifier refuse it and then calls `revoke`, which ends every session bound to the key at once.

## Cost

### Wire bytes

25 bytes per frame: a type byte, the 8-byte nonce and a 16-byte tag. An IKpsk2 link-up is a
122-byte and a 50-byte datagram, plus the initiator's credential; an XXpsk3 first contact is 73,
98 and 66 bytes, plus each side's credential; then the confirmation and acknowledgement. A rekey
carries no credential. A 1 KiB frame becomes a 1,049-byte datagram; the largest frame over IPv4
UDP is 65,482 bytes.

### Allocations

A link holds one block from its `memory.state` at rest, drawn when it is built, and draws a
handshake slot for each handshake, returned when the session is promoted. A responder draws it
only after the first message's MAC and counter passed, so a first message under a wrong key costs
two HMACs, no public-key work and no memory. Each send draws one `frame + 25` block from
`memory.io`; when that is exhausted the frame is dropped and counted.

### Latency

`bench_noise_link` measures request and reply, streaming and setup against the plain UDP link at
64 B to 64 KiB, with a setup row for each handshake; on an ESP32-C6 the `delivery_bench` Noise
arm times both handshakes. This page quotes no figure.

### Flash and RAM per target

| Target | Shipped | Note |
| --- | --- | --- |
| NARROW | no | |
| MID | ESP-IDF, with `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` | the PSA backend over ESP-IDF's mbedTLS; the component README gives the `noise_link` example's flash and a trimmed mbedTLS |
| WIDE | host, over UDP | backend chosen at build time (`LIBTRACER_NOISE_CRYPTO`): OpenSSL, libsodium or PSA |

## What the library does not do

- It does not rekey on a clock of its own; a rekey runs on the `now` the application passes.
- It does not store the initiator's counter or the responder's mark across a reboot. The
  application persists them through its host seams: a `boot_counter_t` over a persisted boot
  count, and a host that provides `restore_mark` and `persist_mark`.
- It does not serve more than one peer on a link.
- It does not decide who to trust, keep a peer list or a deny list, or hold any out-of-band
  pairing state; the verifier policy and the application do.
- It does not protect a frame past the hop that decrypted it.
- It does not hold the key, the entropy or the clock; the application supplies each.

## Pitfalls

- **Symptom:** the DIAL side stays `dialing` and `noise_handshake_failed` rises on the responder.
  **Cause:** the two ends resolve different PSKs. **Fix:** provision the same 32-byte key.
- **Symptom:** the DIAL side is `dormant` and starts nothing; `noise_identity_refused` rose.
  **Cause:** a verifier refused the peer, or the peer was revoked, and the link is held refused.
  **Fix:** fix the policy or the peer key, then call `release_refused()`.
- **Symptom:** an IKpsk2 link-up never completes and nothing is counted as refused on the
  initiator. **Cause:** the peer changed its key; the stored key no longer matches. **Fix:** stop
  supplying the stored key so the next attempt is a first contact.
- **Symptom:** after the initiator reboots, its handshakes are refused and
  `noise_handshake_replayed` rises. **Cause:** its counter restarted below the responder's mark.
  **Fix:** derive the counter from a persisted boot count, or clear the mark with
  `clear_mark()`.
- **Symptom:** a lost handshake datagram is never resent. **Cause:** the application does not
  call `sweep`. **Fix:** call it with `now` by the deadline it returns.

## Where the rules live

**Normative source:** [reference 23](../../reference/23-noise-link-binding.md#1-what-the-binding-is-and-where-it-sits),
the annex [v1 §3](../../spec/v1.md#3-wire-format) incorporates for a link that uses the binding.

**Exercised by:** `xxpsk3-first-contact`, `ikpsk2-link-up`, `ikpsk2-rekey`,
`psk-first-message-mac`, `ed25519-to-x25519`, `noise_link_test`, `security_noise_test`.

## History

:::{dropdown} How the Noise link got here
- [RFC-0033](../../spec/rfcs/0033-noise-nnpsk0-datagram-link-binding.md) (accepted 2026-10-10)
  defined the binding; its Amendment 1 made the implementation hazards normative.
- Version 0.19.1 shipped the crypto backends, and 0.20.0 the host link, on NNpsk0.
- [RFC-0038](../../spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md) (accepted
  2026-12-25), RFC-0033's Amendment 3, replaced NNpsk0 with XXpsk3 and IKpsk2 on the node key,
  with the verifier seam and `revoke`.
:::

Next concept: [Concurrency](../concurrency.md). Go deeper:
[RFC-0038 §6, the patterns and the subject](../../spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md),
then [reference 23 §8, resources](../../reference/23-noise-link-binding.md#8-resources-the-receiver-pays-and-nothing-is-allocated-before-the-psk-is-proven),
then [§9, failure](../../reference/23-noise-link-binding.md#9-failure-counted-never-answered-in-clear),
then [datagram links](../transports/datagram.md).
