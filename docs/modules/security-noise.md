# security & Noise — the Noise link and its crypto backend

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone building a Noise link or choosing its crypto backend.

```{admonition} In one paragraph
:class: tip
The Noise link binding ([reference/23](../reference/23-noise-link-binding.md) as
[RFC-0038](../spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md) amends it)
carries frames inside a Noise session between two devices that each prove their own static key:
an `XXpsk3` first contact, then `IKpsk2` for every later link-up and every rekey, both under the
fleet PSK, both on the node's `:identity` ed25519 key in X25519 form. This module is the
cryptographic half, the handshakes and transport steps written once over a **crypto backend
chosen at compile time** (OpenSSL, libsodium or mbedTLS through PSA), and the link built on
them, `noise_link_t`. The core stays crypto-free. A build that does not name a backend compiles
none of this and links no crypto library. Every first message ends in a MAC keyed from the PSK,
checked before any Diffie-Hellman, so a sender without the PSK, or a replay, costs two HMACs, no
public-key work and no memory. The verifier policy that turns a proven key into a subject is the
application's, behind the verifier seam. There is no default policy: the optional CWT verifier
module (`cpp/policies/cwt`) is one, and a link without a policy does not compile.
```

## What it does

`security_noise.hpp` holds the protocol, written once over a backend type `B`:

- `symmetric_state_t<B>` is Noise's SymmetricState (`ck`, `h`, the cipher key `k` and its
  nonce), a plain value that copies, so a handshake reads a message into a copy and keeps it only
  when the message is accepted. The key goes into the handshake's backend cipher for one seal or
  open and is cleared after it.
- `handshake_t<B>` is one side of one pattern, `XXPSK3`, `IKPSK2` or `IK`, over RFC-0038 §6.5's
  datagrams, token by token: `write` and `read` for each message, then `split`. A payload is
  decrypted in place where it arrived, so a credential is read where it lies and never copied.
  `remote_static()` is the peer's static key once a message has proven it. An all-zero X25519
  result is refused (`LOW_ORDER`) for every Diffie-Hellman, whatever the backend does.
- `first_mac_key`, `seal_first_mac` and `check_first_mac` are RFC-0038 §7.2's trailer: the
  counter (u64, in clear) and a 16-byte HMAC-SHA-256 under `K_mac = HMAC(psk, label)`, over the
  type byte, the Noise message and the counter. The check runs two HMACs and a constant-time
  compare, and nothing else.
- `node_key_t<B>` is the node's static key pair: `install_ed25519(seed, public_key)` puts the
  `:identity` key in X25519 form (the clamped first half of SHA-512 of the seed, and RFC 7748's
  map of the public key, checked to agree), or `install_x25519(priv)` takes a bare key pair. It
  also holds the credential the node presents in a handshake (`set_credential`, opaque, up to
  512 B). `ed25519_to_x25519(key)` maps a peer's ed25519 key the same way, refusing a key that
  does not decode, has small order or lies outside the prime-order subgroup, exactly as
  libsodium does, so a policy compares identities in X25519 form.
- `transport_cipher_t<B>` holds a session's two transport keys, keyed into the backend once
  at `split`. `seal` writes the type byte, the nonce, the ciphertext and the tag, in place
  when the frame already sits at its payload offset. `parse_transport_header` reads the type
  and the nonce before any decryption, which is where the replay pre-check goes, and `open`
  then decrypts in place. Nonces at or above 2^62 are refused on both sides. A cipher takes
  one call at a time: the link serialises each direction's senders.

Every refusal is a `refusal_t`, which the link maps onto reference/23 §11's counters.

## The link

`transport_noise.hpp` is the link half, built on these types: `noise_link_t<B, Host, Carrier>`
is an ordinary `transport_t` to the router, and the frames it carries are byte-identical to the
ones its carrier would carry without it (reference/23 §1). It owns its carrier, a
`udp_transport_t` on a host, and takes three compile-time choices:

| parameter | what | |
| --- | --- | --- |
| `B` | the crypto backend | `default_crypto_t` |
| `Host` | the application's seams (`noise::link_host`) | `psk(ref)`, the key store: a pointer to the application's `noise::psk_t` (the PSK and its first-message MAC key, filled once with `psk_t::set<B>(key)` and held at a stable address for the link's life), or null for an unknown name; `node_key()`, the node's static key; `peer_key(address, key)`, the responder's key when the application holds one; `verify(key, credential)` and `link_list()`, the verifier seam (`noise::identity_host`); `ephemeral(key)`, a fresh random private key per call; `next_counter()`, strictly increasing across attempts; `timing()`, the deadlines every link of the host runs on (`noise::timing_t`); optionally `restore_mark` and `persist_mark` (`noise::mark_store`, below) |
| `Carrier` | the datagram link underneath (`noise::datagram_carrier`) | `send_to(address, iov)`, `inbound_source()`, `peer_address()` |

Every Noise link carries identity, so a host without `verify` does not compile: there is no
default policy and no open fallback (RFC-0038 §6.9). The PSK is named by reference
(`noise_config_t::psk_ref`) and resolved when the link is built. The library holds no key, no
entropy, no clock and no peer store.

**Which pattern.** A DIAL link whose host answers `peer_key` for its peer address links up with
IKpsk2; one whose host does not makes an XXpsk3 first contact. A rekey is always IKpsk2, with the
static keys of the session it replaces and no credential. There is no automatic downgrade: an
IKpsk2 attempt that never completes is not retried as a first contact. A LISTEN link accepts
both.

**The verifier.** Each side asks `verify(remote_static, credential)` once per handshake, at the
point the handshake proves the remote key and before its next public-key step: the initiator
after the second message, the responder after an XXpsk3 third message or an IKpsk2 first one. A
refusal is counted in `noise_identity_refused` and answered by nothing. A DIAL link whose
verifier refuses is **held refused**: `DORMANT`, starting no attempt on a deadline, for a demand
or for a send, until the application calls `release_refused()`. An accepted subject waits in the
handshake slot and is carried into the session when it is promoted; the link then answers it as
`peer_subject` for every frame it delivers, and the terminus and a relaying node's door gate both
judge it. A rekey asks nothing, and the subject carries over.

**Revoke.** `link_list_t::revoke(key)`, called by the policy after it makes `verify` refuse the
key, ends at once every session bound to the key on every link of the list, and any handshake that
has already proven it (a verified key still waiting for its confirmation included). The link goes
down, its generation advances and the peer's temporary subscriptions are evicted; a DIAL link is
also held refused. Nothing is sent to the peer. The receive path decrypts under the same lock, so
no frame of the key is decrypted after `revoke` returns; a frame decrypted before may still be
delivered, since no lock is held across delivery.

**One request and its reply.** DIAL initiates and LISTEN answers. A send on a link with no
session fails at once, counted in `dropped_tx`, and on DIAL it starts a handshake (`dial()`
demands without a frame). After its last handshake message the initiator confirms the new
session at once and `link_up()` reports it: a request sent then goes on it, and the link reports
`UP` when the responder's first message on the session arrives:

```cpp
link.dial();                                  // or the first send, which fails and dials
while (!link.link_up()) {
    const std::uint64_t now = app_now();               // the app's clock
    const std::uint64_t due = link.sweep(now, 0);      // 0: no deadline armed
    wait_until(due != 0 ? due : now + window);         // the app's wait, capped at one window
}
link.send(request);
// ... the reply arrives on the receiver; link.state() == UP
```

**Time.** `sweep(now, deadline)`, the one seam every link takes the application's clock
through (a node's `transport_vertex_t::sweep` calls it on each connection's link), runs every
deadline `now` has passed and returns the next one, 0 when none is armed. Noise ignores
`deadline`, since its windows are its own configured spans, the host's `timing()`: one immutable
`noise::timing_t` that every link of the host shares, so no link keeps a copy. A host that returns
a `static constexpr` set lets the build fold the spans into the code. They are the initiator's
retry (the stored first message, or, while the session is unacknowledged, a first contact's
stored third message and an empty confirmation, the interval doubling to `retry_cap`) and attempt
deadlines, and the responder's handshake expiry (`pending_expiry`, from the first message). A
deadline of 0 is never due, and deadlines count from the last `now` the link was given, so an
application sweeps once before its first demand. A
return of 0 means nothing is armed *now*: a demand, or a peer that starts owing bytes after the
call, can arm something sooner, so an application caps its sleep at about one deadline window
(or wakes on its own events) rather than sleeping forever.

**Memory.** At rest a link holds one block from its `memory.state`, drawn when it is built: one
session, the remote static key and the subject (`noise_link_t::state_bytes()`). The PSK and
`K_mac` are the key store's `psk_t`, borrowed. A handshake draws a second block, the handshake
slot, sized to its own messages: the handshake state over its own copy of the PSK, the new
session until it is promoted, the verified identity, and the messages this side resends. A responder draws it only after a first
message's MAC and counter passed, and every slot is returned when its session is promoted or its
handshake ends, so a NARROW link holds only its rest block between handshakes (RFC-0038 §10.2).
On an ESP32-C6 with the PSA backend that block is 104 B, and the link object's own Noise fields
are 140 B with its revoke hook of 8 B: 252 B in all, on a build with blocking locks
(`tr::static_sync_t`) and on a single-executor build (`CONFIG_LIBTRACER_INLINE_SYNC=y`,
`tr::inline_sync_t`) alike. An application thread may send on the link while its receive
executor decrypts, so a blocking build locks the link. Its lock is one 4-byte word,
`tr::park_lock_t`: a contended locker sleeps on the park table the library already reserves,
and the link holds no RTOS semaphore of its own. On a single-executor build the lock is an
empty type, and the 4 bytes are padding. Unlike the FreeRTOS mutex it replaces, the lock has no
priority inheritance, so it is held only for bounded steps (see **Bounded hold** below).
A transport message, and a handshake payload with its credential, is decrypted in place in the
carrier's receive buffer, and a send seals into one block of `frame + 25` bytes from
`memory.io`, returned after the send. A credential above the compile-time receive cap
`LIBTRACER_NOISE_CREDENTIAL_CAP` (256 by default, at most 512) is refused at the size check. The
ESP32-C6 figures per pattern and role are the `delivery_bench` Noise arm's.

**Bounded hold.** No Diffie-Hellman, no ephemeral draw and no verifier call runs under the
link's lock (#3600). A handshake step is claimed under the lock: the responder's MAC, counter and
mark checks, the slot's draw, and the read of a first contact's first message, which carries
only an ephemeral key. The step's X25519 operations, the verifier's credential check and the
split then run with the lock released, on the thread that claimed it (the carrier's receive
thread, or the application thread whose send, `dial()`, `rekey()` or `sweep` started an
attempt). Its result is published under the lock in one place. While it runs, the slot is the
step's alone. A `revoke`, a `replace_psk` or an expired deadline that reaches the link meanwhile
ends the step, whatever its key: it publishes nothing, sends nothing, and returns its slot. The
module counts the steps a `revoke` ended this way, once for all its links, in
`link_list_t::steps_cancelled()`; a rising count is revokes racing handshakes, each of which
costs its peer a new attempt. A step a `revoke` ended does not hold a DIAL link refused, and
`revoke` leaves the ended session's public key and subject in place until a promotion replaces
them; nothing answers them without a live session. A
sender that arrives during a step does not wait for it. With no session its frame is dropped,
counted in `dropped_tx`, and counts as a demand, as it would between handshakes; during a rekey
it goes out on the current session. The longest hold is one AEAD over the largest frame,
`kMaxFrameBytes` (65,519 B), as a send's seal or a receive's open. A handshake message costs the
lock only its MAC or hash and the slot's bookkeeping. The host's mark store (`persist_mark`),
`psk`, `peer_key` and `timing`, the state source's `try_alloc` and `release`, and the carrier's
`send_to` also run under the lock, at their own cost. The ESP32-C6 cycle count of that
AEAD comes from the `delivery_bench` Noise arm's `noise-aead-seal-max` and `noise-aead-open-max`
rows: figure pending a board run.

**Counters.** Reference/23 §11's ten `noise_*` nouns, and RFC-0038's `noise_identity_refused`,
follow the universal three in the link's `:stats.link.<child>` block (`transport_t::kind_stats`).

**Rekey.** A rekey is a new handshake that only the initiator starts: at `rekey_after`, at a send
nonce of 2^60, or on `noise_link_t::rekey`. The link stays `up` throughout. The new session lives in
the handshake slot until it is promoted, and promotion moves its keys by exchange. Once its
confirmation is out the initiator sends on the new session, and the responder switches on the first
message of it, so in order nothing is lost. No previous session is kept after the switch (RFC-0038
§10.2; keeping one is optional in reference/23 §6), so a message under the old keys arriving after
the switch is counted in `noise_stale`. An initiator that abandons an unacknowledged rekey also
drops its current session, since the responder may already have switched. `reject_after` and the
2^62 nonce limit discard a session and take the link down. A session boundary (a session discarded
with no replacement, or a session whose peer started fresh becoming current) fires the link-state
notifier with a down, and then with an up when a new session is sending, before any frame of the new
session is delivered. The link's first session is an up alone: nothing was up before it. A routine
rekey fires nothing.

**The counter and the mark across reboots.** On UDP both survive a reboot only through the
application (reference/23 §4); a WebSocket link keeps no mark (below). The initiator's
`next_counter()` is a wall clock or a monotonic counter that survives reboots; a node with neither
returns `noise::boot_counter_t::next()`, a persisted boot counter (one write per boot) as the high
half and an attempt counter in RAM as the low half. If the boot counter's write fails, the node
makes no handshake attempt that boot. The responder's mark stays in RAM unless the host is a
`noise::mark_store`, which is a compile-time choice: a host that also has `restore_mark(ref)` and
`persist_mark(ref, mark)` gets the mark restored when a LISTEN link is built and persisted each time
it changes. That is one write per accepted first message, made after the first-message MAC verified
and before the answer, so a peer without the PSK causes none. `persist_mark` answers whether the
write succeeded, and a write that fails refuses the message: counted in `noise_handshake_failed` and
answered by nothing. A host without the two seams pays nothing. Such a link keeps its `psk_ref`, so
the string must outlive it.

| the application wants to | it calls | the mark |
| --- | --- | --- |
| admit a replacement initiator whose counter restarted | `clear_mark()` | 0, persisted; recorded first messages pass the counter check once more each |
| replace the PSK | `replace_psk(ref)` | 0, persisted under the new name; first messages under the old PSK fail the MAC |

With the mark in RAM only, a responder reboot lets each recorded first message through at most once,
in increasing counter order; with it persisted, none. Sessions, and a handshake in flight, keep the
keys they began with across `replace_psk`; a session's next rekey needs the new PSK on both sides.

**A link created from a connection SPEC.** `noise_transport_factory<Carrier>(host, carrier)` is
the link's transport factory, so a node can create Noise links the way it creates any other
kind: register the factory under a kind name it picks and declare a module per role. The
factory parses the link's kind-private key from the raw config, and the shared connection
settings carry none of it (reference/19, the lean rule):

| key | type | `noise_config_t` field |
| --- | --- | --- |
| `psk` | NAME, required | `psk_ref`: the key-store name the host resolves; never the key |

The deadlines are not SPEC keys: every link the factory builds runs on its host's `timing()`.
A SPEC that still carries one of the six deadline keys #3412 removed is refused with
`SCHEMA_NOT_FOUND`, never skipped, and the factory's refusal names the key.
They are in the units of the `now` the application passes to the node's
`transport_vertex_t::sweep`, whatever unit that clock counts in; the library never converts it.
A node with self-heal links passes milliseconds, because their `backoff` key is in milliseconds and
reads the same `now`. So does a node with a WebSocket link, whose own windows default to
milliseconds. A node with neither may pass nanoseconds and then writes these deadlines in
nanoseconds. The universal `max_frame` is the largest Tracer frame, and the carrier
admits `max_frame + 25` bytes. A SPEC without `psk` is refused with `TYPE_MISMATCH`, and a name the
key store does not hold, or a node key not installed, with `TRANSPORT_DOWN`. The node key, the
peer key and the verifier are the host's, never SPEC keys. The link runs its own attempts on
`now`, so a DIAL
connection is built when the SPEC is written and is not handed to the self-heal engine. A
`noise::mark_store` host is refused at compile time, because the link would keep the PSK name
longer than the raw config lives. Build such a link directly.

```cpp
// Every link the factory builds uses this config's memory and wait module.
static const tr::net::udp_config_t carrier{.wait = net.wait_module()};
net.register_transport_type(
    "noise", tr::net::noise_transport_factory<tr::net::udp_transport_t>(host, carrier));
(void)net.register_module("noise-server", "noise", tr::net::conn_role_t::LISTEN);
// SPEC: conn_spec_t("peer").port(47400).kind("noise").text("psk", "site-key")
```

On ESP-IDF, `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` turns the module on, and the
[noise_link example](../examples/esp-idf-noise-link.md) carries a request and its reply over two
links on an ESP32-C6, after a first contact and after a link-up.

## Over a WebSocket

`transport_noise_ws.hpp` is the same binding over a WebSocket (reference/23 §13): one datagram is
one binary message. `noise_ws_link_t<B, Host, Ws>` takes the WebSocket link it runs over: with
`ws_client_transport_t` it dials and initiates, with `ws_server_transport_t` it answers every
connection. Both run over the `Host` of the UDP link, unchanged, so one key store, one policy and
one `link_list()` serve both carriers. A build asks for them with `config_t::kWsSeal`, off by
default; a plain WebSocket link then carries no sealing code and no byte of its state.

```cpp
noise_ws_link_t<B, host_t, ws_server_transport_t> server(host, "fleet", 9000, {.peer_named = true});
noise_ws_link_t<B, host_t, ws_client_transport_t> client(
    host, "fleet", "192.0.2.7", 9000, {.server_name = "node-7.example", .path = "/tracer"});
client.set_rope_receiver(sink);
if (!client.ok() || !client.start_receiving()) give_up();
```

**One link object is one connection.** A session never outlives its connection, and a connection
never outlives its last session (§13.6). A dialer whose attempt runs out, whose peer is refused or
revoked, or whose session ends closes its connection and is done; to dial again, build another.
`held_refused()` says that the verifier refused the peer or that it was revoked: the application
then does not dial again until it has decided to (RFC-0038 §6.6). `link_up()` holds as soon as a
send is admitted, and the link-up notifier fires on the acknowledgement.

**One clock.** `sweep(now)` drives the host's `timing()` and the WebSocket link's own windows
(`config_t::kWsRequestWindow`, `config_t::kWsAuthWindow`) with the same `now`. Give both in one
unit. The windows' defaults are for milliseconds: with a `now` in nanoseconds the server closes
every connection at the next sweep, before its handshake ends.

**The subprotocol.** Both sides require `tracer-noise-v2`. The server refuses an upgrade that does
not offer it, so a peer on the earlier form (`tracer-noise-v1`) is refused there, and the dialer
closes on an answer that does not select it or that carries any extension. The configuration's
`auth` hook is not asked; its `admission` hook still is, on the request.

**The challenge, in place of a mark** (reference/23 §13.8, RFC-0038 Amendment 2). Once its 101 is
out, the server sends every connection a 17-byte challenge, and the dialer sends its first message
only after it. The challenge is in the prologue of every handshake on the connection and under the
first-message MAC, so a first message recorded on one connection fails the MAC on any other,
before any key is drawn. The counter is the connection's own, so any number of initiators can share
one PSK whatever `next_counter()` returns, and a WebSocket link keeps no mark: there is no
`clear_mark()` and no `noise::mark_store` on it. The nonce is an HMAC of the connection's slot
index and generation under a secret seed drawn from `ephemeral()` when the server is built, and
the server derives it again when it needs it, so a connection holds one bit for it, the epoch of
its seed, in its seal slot. A server that cannot draw a seed is not `ok()`.

| the application wants to | it calls | what happens |
| --- | --- | --- |
| rotate the challenge seed | `reseed()` | the next connection draws a new seed; the previous one is dropped, and the connections it made are closed, counted in `noise_challenge_epoch_closed` |
| see the rotations | `challenge_counts()`, or `:stats` | `noise_challenge_reseeds` and `noise_challenge_epoch_closed` |
| replace the PSK | `replace_psk(ref)` | no challenge changes; first messages under the old PSK fail the MAC |

The server also draws a new seed itself when a connection's generation does not lie past every
generation the current seed has served, taken when the connection is accepted, a serial distance
that grows with every connection the process makes. Generations are drawn process-wide, so the
period between two such reseeds is bounded by 2^32 draws of the whole process: at 1,000 accepts a
second, about 50 days. A connection is closed when its seed is dropped, at the second reseed after
it opened, so a connection that lasts longer than about 100 days under that load is closed once; a
long-lived link should expect it and dial again.

**Copies.** A received message is unmasked, decrypted and handed up in the one segment it was read
into, and a receiver that keeps the frame keeps that segment. A fragmented message is copied once,
into a segment of the largest size allowed at that point. A sent frame is one block
per receiver: with an idle socket a frame of one piece is encrypted into it straight from the
caller's bytes, and any other is gathered into it once and encrypted in place.

**Memory.** A connection that has proven nothing holds what a plain one does and a 16-byte slot
(64-bit), whose bound word also carries the epoch bit. The server holds two 32-byte seeds and 8
bytes of id span; a dialer holds the 17-byte challenge it received. The first message that passes
the MAC and the counter draws one block for the session and one for the handshake from the server's
`memory.state`; the second goes back when the session is confirmed. Until that proof a message above
378 bytes (`122 + C`, at the default `C` of 256) is refused off its header. No handshake message is
kept.

**Time.** `sweep` runs the deadlines, as on the other links: the host's `attempt` for the dialer,
its `pending_expiry` for the server (0 is refused when the server is built), `rekey_after` and
`reject_after`, and `config_t::kWsAuthWindow` for a connection that sends no valid first message.
Nothing is retransmitted, so `retry` and `retry_cap` are not read.

**Under congestion.** A frame is sealed when it is written, not when it is sent. So nonces and a
rekey's switch follow the order on the wire whatever the lanes do, a rekey loses no frame, and a
value that a newer one replaces while it waits is never encrypted.

Not built: IK, the client family's pattern (§13.11), a responder that dials out (§13.4), and a
connection SPEC kind.

## Choosing a backend

One CMake cache variable, `LIBTRACER_NOISE_CRYPTO`, picks the backend. Any value but `none`
makes the header-only target `libtracer_noise`, which carries the library and a
`LIBTRACER_NOISE_CRYPTO_<BACKEND>` define. `security_noise.hpp` turns that define into the
alias `tr::net::noise::default_crypto_t`. There is no runtime switch.

| value | backend | library | notes |
| --- | --- | --- | --- |
| `none` (default) | — | — | the module is not compiled |
| `openssl` | `openssl_crypto_t` | libcrypto 3 | the fastest AEAD on a host at 1 KiB and above; needs the deprecated `SHA256_*` calls (not a `no-deprecated` build) |
| `sodium` | `sodium_crypto_t` | libsodium | no allocation at all, handshake included |
| `psa` | `psa_crypto_t` | mbedTLS 3.6.1+ or 4.x through PSA | the ESP-IDF backend; needs a sized static key-slot table (below) |

A backend is a type that meets the `crypto_backend` concept (`security_noise_crypto.hpp`):
SHA-256 over two parts, SHA-512, Noise's HKDF, an X25519 key pair and a ChaCha20-Poly1305
cipher. `hash`, `hkdf` and the cipher's `set_key`, `seal` and `open` must not allocate; building
a cipher, `hash512` and the X25519 calls may. The HMAC of the first-message MAC is built once over
the two-part hash. A test can wrap a backend in another compile-time policy to count the X25519
calls a refused first message makes (none).

The PSA backend needs three things from the mbedTLS build:

- `MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS`, or every PSA call copies its buffers through the
  heap. ESP-IDF's port sets it.
- `MBEDTLS_PSA_STATIC_KEY_SLOTS` without `MBEDTLS_PSA_KEY_STORE_DYNAMIC` (mbedTLS 3.6.1 and
  later), or every key import allocates, on every session and every handshake.
  The psa-crypto backend (`libtracer/platform/crypto.hpp`) refuses to build without it.
- A slot table sized by the app, because every PSA user in the image shares it. The rule:

  | setting | at least |
  | --- | --- |
  | `MBEDTLS_PSA_KEY_SLOT_COUNT` | 1 per node static key, 2 per Noise link (its session's two keys), and 2 per handshake that may run at once (its ephemeral key and its cipher during one message, then the new session's two keys until promotion; the ephemeral key is released after the last message), plus the peak of the image's other PSA users |
  | `MBEDTLS_PSA_STATIC_KEY_SLOT_BUFFER_SIZE` | the largest key any of them imports; Noise's keys are all 32 B |

  One node key and two Noise links, with both links' handshakes allowed at once, need
  1 + 4 + 4 = 9 slots of 32 B: about 612 B of `.bss` on an ESP32-C6 with ESP-IDF 6.0's mbedTLS 4,
  about 68 B a slot. A rekey counts as a handshake. A handshake that finds no free slot, on
  either side, is refused and counted (`noise_handshake_failed`): a link whose rekey is refused
  keeps its current session, and the links already up keep working. A finished handshake's
  session becomes current by exchanging keys, with no new import, so promotion never needs a free
  slot. Rough figures for a mixed
  image at 16 slots: about 2 KB
  with TLS that verifies only ECDSA P-256 or X25519 peers, about 5 KB with RSA-2048 server
  certificates, about 20 KB if the image holds its own RSA-2048 private key. Left unsized,
  mbedTLS sizes 32 slots for the largest key type enabled: 76,616 B at ESP-IDF's defaults,
  which enable RSA-4096 key pairs. That figure is the unsized default, not the cost of Noise.
  A table that is too small fails at run time, when an import is refused, not at build.
  ESP-IDF has no option for any of this: the Kconfig help of
  `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` shows the header an app passes as
  `MBEDTLS_USER_CONFIG_FILE`.
- **A NARROW image that needs PSA for nothing else should use libsodium** (ESP-IDF's
  component registry has a port). It allocates nothing, has no global table, and needs no
  mbedTLS change. The backend is a compile-time choice, so the swap is one define.
- On ESP-IDF, `CONFIG_MBEDTLS_CHACHA20_C` and `CONFIG_MBEDTLS_CHACHAPOLY_C`, which are off by
  default, and `CONFIG_MBEDTLS_SHA512_C` for the node key. The Kconfig option selects them.

## What it costs

Per handshake, X25519 operations including key generation: an XXpsk3 first contact, 4 on each
side; an IKpsk2 link-up, 5 on the responder (2 before its verifier) and 4 on the initiator; a
first message refused at its MAC or counter, none. Every XXpsk3 and IKpsk2 first message adds two
HMAC-SHA-256 on each side. A policy adds its own. Nothing of it is paid per frame: a frame is one
ChaCha20-Poly1305 seal or open, and allocates nothing on any backend. On OpenSSL the X25519 calls
allocate `EVP_PKEY` objects, and on PSA mbedTLS's bignum arithmetic allocates, both only after the
first-message MAC is proven. `bench_noise_link` times both handshakes on a host and the
`delivery_bench` Noise arm on an ESP32-C6.

## Conformance

`conformance_runner` replays every `conformance/vectors/v1/noise/<case>/identity.json` on the
build's backend (RFC-0038 Appendix A): the key map and its refusals (`ed25519-to-x25519`), an
XXpsk3 first contact, an IKpsk2 link-up and rekey, a client's XXpsk3 claim and IK session, every
handshake datagram, handshake hash, transport key and transport datagram byte for byte, and the
first-message MAC's good and refused messages (`psk-first-message-mac`), each refused with no
X25519 operation. The vectors are generated by `gen_identity_vectors.py`, which derives every
Noise byte twice, once with the third-party `noiseprotocol` library, and the key map twice, once
with libsodium. The `ws-*` cases carry the WebSocket carrier's framing over `ikpsk2-link-up`.

## API reference

```{doxygenconcept} tr::net::noise::crypto_backend
:project: libtracer
```

```{doxygenfunction} tr::net::noise_transport_factory
:project: libtracer
```

```{doxygenclass} tr::net::noise::symmetric_state_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::noise::first_mac_key
:project: libtracer
```

```{doxygenfunction} tr::net::noise::seal_first_mac
:project: libtracer
```

```{doxygenfunction} tr::net::noise::check_first_mac
:project: libtracer
```

```{doxygenclass} tr::net::noise::node_key_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::noise::ed25519_to_x25519
:project: libtracer
```

```{doxygenconcept} tr::net::noise::ed25519_backend
:project: libtracer
```

```{doxygenfunction} tr::net::noise::ed25519_verify
:project: libtracer
```

```{doxygenfunction} tr::net::noise::ed25519_policy::admits
:project: libtracer
```

```{doxygenclass} tr::net::noise::handshake_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::noise::transport_cipher_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::noise::parse_transport_header
:project: libtracer
```

```{doxygenenum} tr::net::noise::refusal_t
:project: libtracer
```

```{doxygenenum} tr::net::noise::msg_type_t
:project: libtracer
```

```{doxygenenum} tr::net::noise::pattern_t
:project: libtracer
```

```{doxygenvariable} tr::net::noise::kTrailerBytes
:project: libtracer
```

```{doxygenvariable} tr::net::noise::kTransportHeaderBytes
:project: libtracer
```

```{doxygenvariable} tr::net::noise::kTransportOverhead
:project: libtracer
```

```{doxygenvariable} tr::net::noise::kMaxFrameBytes
:project: libtracer
```

```{doxygenvariable} tr::net::noise::kNonceLimit
:project: libtracer
```

```{doxygenstruct} tr::net::noise::transport_header_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::noise::openssl_crypto_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::noise::sodium_crypto_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::noise::psa_crypto_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::noise_link_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::noise_ws_link_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::noise_config_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::noise::timing_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::noise::psk_t
:project: libtracer
:members:
```

```{doxygenconcept} tr::net::noise::verifier_policy
:project: libtracer
```

```{doxygenvariable} tr::net::noise::kSubjectChars
:project: libtracer
```

```{doxygenconcept} tr::net::noise::link_host
:project: libtracer
```

```{doxygenconcept} tr::net::noise::identity_host
:project: libtracer
```

```{doxygenclass} tr::net::noise::link_list_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::noise::subject_t
:project: libtracer
:members:
```

```{doxygenvariable} tr::net::noise::kCredentialCap
:project: libtracer
```

```{doxygenconcept} tr::net::noise::datagram_carrier
:project: libtracer
```

```{doxygenconcept} tr::net::noise::mark_store
:project: libtracer
```

```{doxygenstruct} tr::net::noise::boot_counter_t
:project: libtracer
:members:
```

```{doxygenenum} tr::net::noise::counter_t
:project: libtracer
```

```{doxygenstruct} tr::net::noise::session_t
:project: libtracer
:members:
```
