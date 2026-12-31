# CWT verifier — an optional verifier policy

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone giving a Noise link's identity host a credential policy.

```{admonition} In one paragraph
:class: tip
The verifier seam ([RFC-0038](../spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md)
§6.9) hands a policy the peer's proven static key and its opaque credential, and takes back a
subject token or a refusal. This optional module, in `cpp/policies/cwt`, is one such policy. It
accepts a CWT (RFC 8392) signed with COSE_Sign1 (RFC 9052) under Ed25519, checks it against an
issuer set and a revocation list that are **graph data**, and answers the credential's role as the
subject. Rights stay in the device's ACL. Core links no crypto and no CBOR; a build that does not
select the module compiles none of it.
```

## What it checks

`tr::net::cwt::verifier_t<B, Cap>::verify(static_key, credential)` meets
`tr::net::noise::verifier_policy`. It accepts the credential only when all of these hold:

| Check | Rule | Refusal (`judge`) |
| --- | --- | --- |
| Size | at most `Cap` bytes: 256 by default (NARROW), at most 512 (RFC-0038 §6.5) | `OVERSIZE` |
| Revocation | the static key is not a record of the revocation list | `REVOKED` |
| Shape | a COSE_Sign1 (tag 61 and/or 18 optional) whose protected header is `alg` EdDSA with no `crit`, and whose payload holds `iss`, `sub` and `cnf` once each, and whose `cnf` key names each parameter once | `MALFORMED` |
| `cnf` | a COSE_Key (OKP, Ed25519 or X25519) equal to the static key in X25519 form; an Ed25519 key is mapped by RFC-0038 §6.2 first | `CNF_MISMATCH` |
| `nbf`, `exp` | `nbf`, when present, at or before the application's `now`; `exp`, when present, later than it; with either and no `now`, refused | `OUTSIDE_VALIDITY` |
| `iss` | names a record of the issuer set | `UNKNOWN_ISSUER` |
| Signature | verifies under that issuer's Ed25519 key | `BAD_SIGNATURE` |

The subject token is the RFC 8392 `sub` claim, 1 to 32 bytes, never the reserved wildcard. Reading
the role from `sub` is this module's choice: no CWT claim is registered for a role. `verify` answers
`std::nullopt` for every refusal, since a peer is never told why (RFC-0038 §9.3); `judge` is the
same check with the reason, for logs and tests. The checks run cheapest first and the signature
last.

## The policy data

The application registers two STORED_VALUE vertices and names them in `verifier_config_t`, with
its clock:

```cpp
const tr::net::cwt::verifier_t<> policy{{&graph, issuers, revoked, {&app_now, app_ctx}}};
```

- **The issuer set** is a flat array of 40-byte records: the issuer's `iss` name zero-padded to
  8 bytes, then its 32-byte Ed25519 public key. An `iss` longer than 8 bytes is
  refused as malformed. The 8-byte bound is this module's choice, not a CWT rule.
- **The revocation list** is a flat array of 32-byte static keys in X25519 form.

An ordinary write replaces either list, and the next `verify` reads it, so issuers are added and
removed, and keys revoked, at run time, by local code or by a peer over a link. Who may write the
two vertices is their ACL. A vertex never written is an empty list. A local write is the records
alone; a write over a link is stored with its `VALUE` header, which the scan skips. Any other value
refuses every credential (`BAD_POLICY_DATA`), so a damaged list never reads as a shorter one.

Ed25519 comes through the Noise link's crypto backend `B` (`tr::net::noise::ed25519_verify`, one
acceptance policy over `B::ed25519_verify`: RFC 8032 strict `S < L`, and `R` and `A` each a
canonical point of prime order, decided before any backend runs), and the `cnf` map is the Noise
module's `ed25519_to_x25519`. The module links no crypto library of its own, and the backend's
`init()` is the Noise link's to call.

`now` is seconds since the Unix epoch, the unit of `nbf` and `exp`. Both claims must be unsigned
integers; a negative or floating-point NumericDate, which RFC 8392 allows, is refused as
malformed, a choice of this module. The module reads no clock: it calls the
application's `now` once per `verify`.

One write to the revocation list both refuses the key's next handshake and ends its live
sessions, when the application wires the module's sink (RFC-0038 §6.10):

```cpp
tr::net::cwt::verifier_config_t config{&graph, issuers, revoked, {&app_now, app_ctx},
                                       &host.link_list()};
tr::net::cwt::verifier_t<tr::net::noise::default_crypto_t> policy{config};
graph.subscribe(revoked_path, &decltype(policy)::revoke_listed, &policy);
```

On each write the sink calls `link_list().revoke(key)` for every listed key, which ends every
session and handshake slot held for it and holds a refused dialer. The graph stores a write before
it delivers it, so `verify` already refuses the key when `revoke` runs, the order §6.10 requires.
A key revoked before costs one walk of the links and changes nothing.

## Cost

- **RAM**: nothing allocated and no state between calls. `verify` reads both lists through the
  graph's lock-free value path and uses one stack buffer, the COSE `Sig_structure`, of `Cap + 24`
  bytes, beside the backend's own verify frame.
- **CPU**: one Ed25519 verification per accepted handshake, and an X25519 map when `cnf` holds an
  Ed25519 key. A refusal before the signature costs a parse and two list scans.
- **Build**: `-DLIBTRACER_CWT_VERIFIER=ON` with a Noise crypto backend
  (`LIBTRACER_NOISE_CRYPTO=sodium|openssl|psa`) makes the header-only target `libtracer::cwt`.
  On psa, as on ESP-IDF, Ed25519 is the psa-crypto block's vendored Monocypher, since mbedTLS has
  none. The ESP-IDF `examples/concepts/noise_link` app runs the module with
  `CONFIG_EXAMPLE_CWT_VERIFIER=y`; off, it is Noise alone, for a size compare.

[A laptop enrols two boards](../examples/enrol-two-boards.md) issues these credentials and writes
both lists over a link.
