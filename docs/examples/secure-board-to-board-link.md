# A secure board-to-board link

This page turns [Two nodes, one value](two-nodes-one-value.md) into a link a stranger on the
network cannot read, forge or use. It is the whole procedure in order: the keys, the Noise link,
the mount, the subject each peer gets, the ACL that gates it, and the clock that drives it. Each
piece has its own concept page, linked where it comes up; this page is the order they go in.

Node A dials, node B listens, and A binds its sink to B's `/sensor/temp` as before. The code
fragments below are the calls in order; the complete CI-run program is #3420 (examples ladder
step 6, a secure link).

## 1. What you get, per hop

| You get | You do not get |
| --- | --- |
| Confidentiality and integrity for every frame on the link | Anything past the node that decrypted it: each hop is its own link |
| Each end proves its own static key, the node's `:identity` key | A device identity your policy did not establish: `verify` decides who a key is |
| Both ends prove the fleet pre-shared key (PSK) | Protection from a peer your policy accepted |
| Forward secrecy: a key that leaks later opens no recorded session | Enforcement of any ACL until `subject_lookup` is installed (step 6) |
| Replays refused: a 64-message window, and a counter on each first message | Replay refusal across a reboot, unless the app persists the counter and the mark |
| Silence on every failure: nothing answers a wrong key or a forged frame | A reason: a refused peer is never told why |

The mechanism is on [Noise links](../concepts/security/noise-link.md); the rules are
[reference 23](../reference/23-noise-link-binding.md) as RFC-0038 amends it.

## 2. What you need

- **A crypto backend**, chosen at build time: `LIBTRACER_NOISE_CRYPTO=sodium`, `openssl` or
  `psa` on a host; `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA=y` on ESP-IDF. Without one the module does
  not compile. A small image that needs PSA for nothing else is better off with libsodium
  ([choosing a backend](../modules/security-noise.md)).
- **The fleet PSK**: 32 bytes, the same on every device, in the application's own key store.
- **A node key per device**: the ed25519 `:identity` seed. The link uses it in X25519 form.
- **Optionally, the peer's key**, so a link-up skips the first contact (step 3).
- **Optionally, a credential and the issuer keys**, for the issued-credentials policy.

## 3. Choose a policy

Every Noise link asks the application's verifier policy who a proven key is. There is no default
policy, so a host without `verify` does not compile. The first two rows are a few lines of your
own code; the third is the optional [CWT verifier](../modules/cwt-verifier.md) module, built with
`LIBTRACER_CWT_VERIFIER=ON`; [A laptop enrols two boards](enrol-two-boards.md) shows the issuing
side of it. Pick one row:

| Policy | The app stores | A stolen board can | Revoke one device |
| --- | --- | --- | --- |
| Pinned keys | a list of peer keys and the subject of each | pose only as itself | drop its key from the list, then `revoke(key)` |
| First contact, then pinned | the key it saw on an `XXpsk3` first contact, kept and answered from `peer_key` after | pose only as itself, once it has been seen | as above |
| Issued credentials | the issuer keys and a revocation list, as two vertices (`cwt::verifier_t`) | pose only as itself, until its credential expires | write its key to the revocation vertex |

The pattern follows from what the host knows. A DIAL link whose host answers `peer_key` for the
peer's address links up with `IKpsk2`; otherwise it makes an `XXpsk3` first contact. There is no
automatic downgrade from one to the other. A rekey is always `IKpsk2` and asks the policy
nothing.

## 4. Write the host type

The host is a compile-time parameter of the link: the application's seams, called by value, with
no virtual call. Each seam has a failure that matters:

| Seam | Answers | If it is weak |
| --- | --- | --- |
| `psk(ref)` | the key store's `noise::psk_t` for a name, at a stable address | a wrong or shared-everywhere PSK lets any holder start handshakes |
| `node_key()` | the node's static key, `node_key_t::install_ed25519(seed, public_key)` | the link does not build without it |
| `peer_key(addr, key)` | the peer's key when the app holds one | `false` forever means every link-up is a first contact |
| `verify(key, credential)` | a `noise::subject_t`, or `std::nullopt` to refuse | accept-all is no access control at all |
| `link_list()` | the one `noise::link_list_t` that `revoke` walks | none: one list per module instance |
| `ephemeral(key)` | a fresh random private key per call | a predictable source breaks forward secrecy |
| `next_counter()` | a counter strictly increasing across attempts and reboots | a counter that restarts is refused as a replay |
| `timing()` | the one `noise::timing_t` of deadlines every link of this host runs on | a deadline left 0 is never due: nothing retries, expires or rekeys on it |
| `restore_mark`, `persist_mark` (optional) | the responder's mark across reboots | without them, a reboot admits each recorded first message once |

`noise::boot_counter_t` builds `next_counter()` from a boot count the app persists once per boot.

```cpp
struct host_t {
    using crypto_t = tr::net::noise::default_crypto_t;
    const tr::net::noise::psk_t* psk(std::string_view ref);       // the key store
    const tr::net::noise::node_key_t<crypto_t>& node_key() const;  // installed once at boot
    bool peer_key(std::uint64_t addr, tr::net::noise::key32_t& key);
    std::optional<tr::net::noise::subject_t> verify(const tr::net::noise::static_key_t& key,
                                                    std::span<const std::byte> credential);
    tr::net::noise::link_list_t& link_list();
    bool ephemeral(tr::net::noise::key32_t& out);                 // platform entropy
    std::uint64_t next_counter();                                 // boot_counter_t::next()
    const tr::net::noise::timing_t& timing() const {              // in the unit of step 8's now
        static constexpr tr::net::noise::timing_t kTiming{
            .retry = 20'000'000, .retry_cap = 200'000'000,
            .attempt = 2'000'000'000, .pending_expiry = 2'000'000'000};
        return kTiming;
    }
};
```

## 5. Build the link and mount it

The link is an ordinary `transport_t` to the router, over a datagram carrier, `udp_transport_t`
on a host. Its deadlines are the host's `timing()`, not the link's configuration.

```cpp
using link_t = tr::net::noise_link_t<tr::net::noise::default_crypto_t, host_t,
                                     tr::net::udp_transport_t>;
const tr::net::noise_config_t config{.psk_ref = "fleet-psk"};

// On B: listen.                           On A: dial B's address.
link_t link_b(tr::net::conn_role_t::LISTEN, host_b, config, std::uint16_t{47400},
              std::string_view{}, std::uint16_t{0});
link_t link_a(tr::net::conn_role_t::DIAL, host_a, config, std::uint16_t{0},
              std::string_view{"192.0.2.10"}, std::uint16_t{47400});

(void)router_b.attach_link("net/noise/a", link_b);  // check both: false registers nothing
(void)router_a.attach_link("net/noise/b", link_a);
```

`link.ok()` is false when the PSK name or the node key is missing. On a node with a
`transport_vertex_t`, register `noise_transport_factory<udp_transport_t>(host, carrier)` under a
kind name and write a connection SPEC with `psk=<name>` instead; the factory parses the Noise
keys, and the node key, peer key and verifier stay the host's
([a link created from a connection SPEC](../modules/security-noise.md)).

From here the paths are those of [Two nodes, one value](two-nodes-one-value.md), with
`net/noise/…` for the mount run.

## 6. Turn enforcement on

A node with no `subject_lookup` hook is open: it judges no subject, whatever its links prove.
Install the hook on every node that must refuse anything. Its `caller` is the subject the
verifier returned for the peer that sent the frame. A Noise link delivers no frame without one: a
frame with no verified subject is dropped and counted in `noise_stale`. On a link that proves no
key, the `caller` is this node's name for the link. The hook appends the token the ACL
matches, and may write the application's `now` for leased entries.

```cpp
std::expected<void, tr::wire::err_t> subject(void*, std::string_view caller,
                                             tr::mem::bytes_t& out, std::uint64_t& now_ns) {
    now_ns = app_now_ns();  // only needed while a leased ACE is out
    if (!out.append(reinterpret_cast<const std::byte*>(caller.data()), caller.size()))
        return std::unexpected(tr::wire::err_t::FLOW_BACKPRESSURE);
    return {};
}
graph_b.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&subject, nullptr});
```

A hook that cannot name the caller answers `ACCESS_DENIED`: that is a refusal, never a fallback.
The model is on [Access control lists](../concepts/security/acl.md).

## 7. The ACL at the mount

Every hop through a mount is judged at that mount's connection vertex, for the operation's own
right, under the subject of the link it arrived on. On B, where A's subscribe and reads arrive:

| Vertex on B | Entry | Why |
| --- | --- | --- |
| `/net` | inheritable `READ` for A's subject | A may see the connection plane |
| `/net/noise/a` | `READ` and `WRITE` for A's subject | the append is a write at the connection vertex it crosses |
| `/net/<module>/conn` | no `WRITE` for anyone remote | a peer cannot open or close connections |
| `/sensor/temp` | `READ` for A's subject | A may read and subscribe; it cannot write |

On A, if A enforces too, B's deliveries need `WRITE` on `/display/temp` for B's subject: a
delivery is a write at the node that holds the target. Under the default ALLOW-only policy an
entry cannot take back an inherited grant, so keep `WRITE` off `/net` and `/net/<module>`.

Only the owner writes `:acl`, from local code. Each entry is an `ace_t`, encoded with
`encode_acl` and written to the vertex's `:acl` field:

```cpp
const auto a = std::as_bytes(std::span(std::string_view{"board-a"}));
const tr::graph::ace_t read_net{.type = tr::graph::ace_type_t::ALLOW,
                                .flags = tr::graph::kAceInherit, .subject = a,
                                .access_mask = std::uint32_t(tr::graph::acl_right_t::READ)};
(void)graph_b.write(path_t("/net:acl"),
                    *tr::view::over_bytes(tr::graph::encode_acl({&read_net, 1})));
```

Two refusal shapes follow. A refused hop through a mount answers `NOT_FOUND`, so a peer cannot
probe what it may not see. A refused delivery is dropped with no answer. A subscription a peer
made is judged as that peer on every later delivery; an edge the owner wired locally is not
judged again.

## 8. Drive time

The link starts no timer and reads no clock. Call `sweep(now, 0)` on each link once before the
first demand, then again by the deadline it returns; 0 means nothing is armed now, so cap the
wait at about one retry window. On a node with a `transport_vertex_t`, its
`sweep(now, deadline)` sweeps every connection's link. Nothing retransmits, expires or
rekeys without it.

Three clocks meet here, each in the unit its owner chose:

- the link's deadlines, in the unit of the `now` you pass to `sweep`;
- an ACE's `expires_ns`, in nanoseconds on the clock the subject hook writes;
- a CWT's `nbf` and `exp`, in seconds since the Unix epoch, from the policy's `now`.

## 9. Bind a value across it

Steps 3 and 4 of [Two nodes, one value](two-nodes-one-value.md) run unchanged over
`/net/noise/b/sensor/temp`. The append now passes only because step 7 granted it, and a peer
outside the policy gets no session to send it on.

## 10. Check it

- The link's counters are in its `:stats.link.<child>` block. Any of these rising means something
  is refused: `noise_identity_refused` (the policy said no), `noise_handshake_failed`,
  `noise_handshake_replayed` (an initiator's counter restarted), `noise_decrypt_failed`,
  `noise_replayed`, `noise_stale`.
- Read `:acl` back from each vertex you wrote; a read serves the canonical form of what the gate
  evaluates.
- `graph.acl_enforced()` is true only once the subject hook is installed.

## 11. Revoke and rotate

| To | Call |
| --- | --- |
| end one device's sessions now | make `verify` refuse its key, then `link_list().revoke(key)`; never from inside `verify` |
| let a refused dialer try again | `link.release_refused()`, after the policy changes |
| admit a replacement initiator whose counter restarted | `link.clear_mark()` on the responder |
| replace the fleet PSK | `link.replace_psk(ref)` on each link; live sessions keep their keys until the next rekey |
| revoke with the CWT policy | write the key to its revocation vertex; the policy's sink calls `revoke` |

## 12. Cost

- **Per frame:** 25 bytes more than the frame, one ChaCha20-Poly1305 seal or open, no allocation.
- **Per handshake:** 4 X25519 operations on each side for a first contact, 4 or 5 for a link-up,
  plus two HMAC-SHA-256 for the first-message MAC; a first message refused at its MAC costs no
  X25519 at all. The CWT policy adds one Ed25519 verification per accepted handshake.
- **RAM per link:** a block at rest of one session, the remote key and the subject, plus a
  handshake slot drawn only while a handshake runs. Between handshakes that is
  252 B a link on a single-executor ESP32-C6 build with PSA, and 332 B on one with blocking
  locks ([memory](../modules/security-noise.md)).
- **Flash:** the backend's; see [choosing a backend](../modules/security-noise.md).

## 13. Platform notes

On ESP-IDF, `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` turns the module on, the PSA key-slot table must
be sized ([the rule](../modules/security-noise.md): one slot per node key, two per link, two per
handshake that may run at once), and the
[noise_link example](esp-idf-noise-link.md) runs a first contact and a link-up on one board. On
another platform, the carrier is any datagram link that meets `noise::datagram_carrier`.

## What the library does not do

- It picks no verifier policy for you and trusts no key on first use: the CWT module is opt-in,
  and the other two policies are application code.
- It holds no key, no entropy and no clock.
- It does not gate anything until the subject hook is installed.

See also: [Security](../concepts/security.md) · [Noise links](../concepts/security/noise-link.md) ·
[Access control lists](../concepts/security/acl.md) · [Subjects and identity](../concepts/security/identity.md) ·
[security-noise module](../modules/security-noise.md).
