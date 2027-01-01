# Changelog — libtracer (Rust binding)

All notable changes to the **public API** of the `libtracer` Rust crate are
recorded here, per [CONTRIBUTING](../.github/CONTRIBUTING.md) / [CLAUDE.md](../CLAUDE.md).
The crate is pre-1.0; the first cut release is `[0.3.0]`, below.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

## [0.25.1] — 2027-01-01

### Added

- **`DeliveryPolicy::PERMANENT` and `permanent()` (#3460, RFC-0021 Amendment 3).** `delivery_policy`
  bit 10 (`0x0400`) asks the producer to keep the entry when the connection its target routes
  through closes. A producer refuses it with `tr::path::invalid` for a target that is a peer with no
  name lasting beyond its connection.
- **`structured::subscriber_to_writer(policy)` builds a `SUBSCRIBER` with no target (#3517, RFC-0021
  Amendment 2).** A consumer that subscribes for itself sends it, and the producer composes the
  target from the request's return address. The `PATH` that `subscriber` and
  `subscriber_with_policy` write is now always a place on the producer, so a consumer that put its
  own endpoint there is refused `tr::path::not_found` and calls `subscriber_to_writer` instead.

### Changed (breaking)

- **`DeliveryPolicy::reserved()` is bits 11–15, `bits >> 11` (#3460, RFC-0021 Amendment 3).** It was
  bits 8–15. Bit 8 is `one_shot` (RFC-0030 §10.4), bit 9 is `suspended` (RFC-0035 §3) and bit 10 is
  `permanent`. `bits` still carries the whole word verbatim.

## [0.25.0] — 2026-12-30

The crate moved from `bindings/rust/` to `rust/` in the repository (#3250). No API or behaviour changes. The Rust crate is a native implementation and does not link the C++ core. Released in lockstep with core 0.25.0.

## [0.24.1] — 2026-12-21

No Rust-binding changes. The Rust crate is a native implementation and does not link the C++ core. Released in lockstep with core 0.24.1.

## [0.24.0] — 2026-12-19

### Fixed

- **An oversize TLV length is `FrameInvalid` (#2885).** This aligns `decode` with RFC-0001 §C.3 and RFC-0002. A declared `length` above the new `MAX_TLV_BYTES` (16 MiB, the C++ reference's default) is now `Error::FrameInvalid` on every header, whether or not the TLV's bytes are all present. A short TLV at or under it is still `Error::FrameTruncated`.

### Changed (breaking)

- **A subscriber entry's identity is decoded, and a `FIELD` level may name one entry
  (#3114, RFC-0030 §9.7).**
  - **Identity:** `subscriber_entry` reads an append's or a replace's result payload, one 8-byte
    `VALUE` holding the `u32` slot then the `u32` generation, little-endian, into the new
    `SubscriberEntry { slot, generation }`. `subscriber_entry_value` builds that payload.
  - **Generation on a level:** `FieldLevel` gains a public `generation: Option<u32>`, so a struct
    literal must now set it. `FieldLevel::entry(name, entry)` builds the `[slot]` level carrying
    the generation, and `field_tlv` emits it after the index.
  - **`parse_field_tlv` reads a level's `VALUE`s by position, as the C++ reference does.** One is
    the `index_mode`; two are the index and the mode; three are the index, the generation and the
    mode. A 1-byte index is no longer misread as a mode. The decoder now refuses:
    - with `BuildError::InvalidField`: an `index_mode` outside 0 to 2, a generation that is not
      4 bytes, one that does not follow an `Element` index, or a second one in a selector;
    - with the new `BuildError::NoEntry`, after that: an index above `MAX_FIELD_INDEX` (65535) or
      wider than 4 bytes. `BuildError` is not `#[non_exhaustive]`, so an exhaustive `match` on it
      needs the new arm.
  - **`parse_field_tlv` also refuses what the C++ reference refuses, with `InvalidField`:** a
    level that does not start with a `NAME` (a fourth `VALUE` included, which was
    `TypeMismatch`), a name over 64 bytes, and more than 8 levels. `field_tlv` refuses a
    generation anywhere but an `Element` level with an index, and encodes a `Scalar` level's
    index when it has one.

## [0.23.0] — 2026-11-27

### Removed (breaking)

- The `path_ref` builder and its crate-root re-export (#2435). The crate has built no `0x14 PATH_REF` for any frame since #2245 retired it as an address, so only tests called it. Decode is unchanged: `decode` and `encode` still apply the `PATH_REF` stride rule, and `PathRefElement`, `path_ref_element`, `type_code::PATH_REF`, `PATH_REF_ELEMENT_BYTES` and `MAX_PATH_REF_ELEMENTS` stay. A caller that must spell one builds the `Tlv` by struct literal.

## [0.22.0] — 2026-11-02

### Changed

- `is_path_ref_type` is true for `0x14 PATH_REF` only (#2245): a `0x15 PATH_REF_REVERSE` body is a `PATH` body of PAIR and NAME records (RFC-0029 §7.1) and decodes at any length; before, an 11-byte PAIR record was refused as `FrameInvalid`.

### Changed (breaking)

- The codec parses a learned PAIR chain (RFC-0029 §6.2 / §7.1, #2245): `parse_fwd_tlv` reads a trailing `0x15` on any `WRITE`, with no flag.

### Removed (breaking)

- `fwd_op::FLAG_MINT_REQUEST` and the `ParsedFwd::mint_request` / `ParsedFwd::dst_bound` fields (RFC-0024 bound-path mint, retired by #2245). `parse_fwd_tlv` refuses a `0x14 PATH_REF` as `dst` or `src` with `BuildError::TypeMismatch`. The crate never set bit 7.

## [0.21.0] — 2026-10-22

### Changed (breaking)

- `structured::acl_aces` refuses an ACE whose `access_mask` sets any bit outside `0x03` with `BuildError::TypeMismatch` (RFC-0036 §3.1, #2091). The rights registry is now two bits, READ (`0x01`) and WRITE (`0x02`); SUBSCRIBE, CREATE, DELETE, READ_ACL, WRITE_ACL and WRITE_OWNER are retired. The `Ace::access_mask` doc comment lists the two rights. A new shared vector, `acl/ace-retired-bit`, pins the refusal, and `acl/ace-duplicate-key` was repaired in place (its second mask is now `0x0003`). The builder `structured::acl` still encodes any mask it is given.

## [0.20.0] — 2026-10-20

No Rust-binding changes. The Rust crate is a native implementation and does not link the C++ core. Released in lockstep with core 0.20.0. A packed sample block (RFC-0025 Amendment 5) reaches this binding as an ordinary opaque value.

## [0.19.1] — 2026-10-11

No Rust-binding changes. The Rust crate is a native implementation and does not link the C++ core. Released in lockstep with core 0.19.1.

## [0.19.0] — 2026-10-09

No Rust-binding API changes. The `FwdRequest::await_timeout_ns` doc comment now says the AWAIT deadline is the requester's own and `await_timeout` is a hint (#1873); docs only. The Rust crate is a native implementation and does not link the C++ core. Released in lockstep with core.

## [0.18.1] — 2026-10-07

No Rust-binding changes. The Rust crate is a native implementation and does not link the C++ core. Released in lockstep with core.

## [0.18.0] — 2026-10-05

No Rust-binding API changes; five one-concept examples were added (#1785). The Rust crate is a native implementation and does not link the C++ core, so core's 0.18.0 breaking changes do not reach it. One behaviour to know: under RFC-0004 Amendment 3 the requester owns an AWAIT's deadline and a responder need not answer `TIMEOUT`, so an AWAIT sent to a 0.18.0 core responder should carry the caller's own deadline rather than rely on the responder default. Released in lockstep with core.

## [0.17.0] — 2026-10-01

No Rust-binding changes. The Rust crate is a native implementation and does not link the C++ core, so 0.17.0's breaking changes (RFC 0028's one-surface API, app-owned TLS profiles, opt-in link modules and instrumentation counters) do not reach it. It is released in lockstep with core, and its wire behaviour is unchanged.

## [0.16.1] — 2026-09-29

No changes to this package. Its version moves in lockstep with core; see the core section of these release notes.

## [0.16.0] — 2026-08-29

### Changed

- **Documentation only — the connection-creation SPEC is no longer built with
  `structured::spec`** ([#1492](https://github.com/avatarsd-llc/libtracer/issues/1492),
  RFC-0014 Amendment 4 / S7). No public item changes signature or behaviour, and no byte
  this crate emits moves.

  RFC-0014 S7 retired the global `write /net:children[] += SPEC{ type, name, config{ role, … } }`
  creation door together with its `spec/conn-client-ws` conformance vector. The surviving door
  is a whole-vertex `write /net/<module>/conn <- SPEC{ name, config{…} }`: it carries **no
  `type`** (the module segment of the path already selects the transport) and **no `role`**
  (RFC-0014 §1/§3 make the role positional — a `role` pair there is an ignored unknown pair).

  `structured::spec` remains the GENERIC `:children[]` creation builder and still emits a
  catalog `type`; its docs now say so, and say to assemble the connection payload from
  `libtracer::name` + `structured::settings_typed` instead. The `SettingValue` /
  `settings_typed` docs re-cite `conn/create-via-spec` as the vector that pins a config with
  values mixed by TYPE (`addr` textual `NAME`, `port` opaque `VALUE`), the claim
  `spec/conn-client-ws` used to carry.

## [0.15.1] — 2026-08-23

No changes. This package is an independent native implementation of the protocol — it does
not compile the C++ core — so neither 0.15.1's ESP-IDF boot fix (a C++-core thread-identity
primitive) nor its `compose_batch` addition reaches it. Released at 0.15.1 only because one
tag publishes every package in lockstep.

## [0.15.0] — 2026-08-23

### Added

- **`DeliveryPolicy::delivery_class()`** — bits 6–7 of the packed `delivery_policy` word
  (RFC-0025 §4.1): `0` conflate, `1` immediate, `2` batch, `3` stream. Total by construction;
  every two-bit pattern is an assigned class.

### Changed

- **`DeliveryPolicy::reserved()` now returns bits 8–15, not 6–15.** The two bits it lost are
  the delivery class above. No wire byte moves and no vector's bytes change — the
  `subscriber/policy-reserved-bits` vector's `0xFFC1` word always carried
  `delivery_class = 3` (RFC-0025 §4.1.2 clause 7, which repairs the vector in place). A
  caller comparing `reserved()` against a literal must shift its expectation by two bits.

## [0.14.0] — 2026-08-21

No crate change. Nothing under `rust/` moved between `v0.13.0` and
`v0.14.0`; the crate is republished only because one libtracer tag versions every
artifact in lockstep (see [`RELEASING.md`](../.github/RELEASING.md)).

**The wire surface this codec implements is unchanged.** 0.14.0's behaviour work is
graph- and transport-plane — RFC-0014 S4 hides a module's creator endpoint from
`:children[]`, S5 adds a link-liveness engine — and its spec work (the ADR-0079
composition rename, RFC-0025's amendments, the 01-data-format erratum) is normative
text, not encoding. A 0.13.0 encoder and a 0.14.0 encoder emit identical bytes, and
the conformance vectors are the same vectors.

## [0.13.0] — 2026-08-16

### Changed

- **A `PATH` (`0x06`) body is packed `[u8 len][utf8]` segment records
  ([RFC-0018](../docs/spec/rfcs/0018-packed-path-segments.md),
  [#680](https://github.com/avatarsd-llc/libtracer/issues/680)) — BREAKING.**
  `tlv_builders::path` emits `opt.PL = 0` with the records in `payload` and no children;
  `path::tlv_to_path` and `path::admit_path_tlv` walk that body instead of a child list.
  A `PATH` built by the previous version does not round-trip against the new vectors.
- **New `tlv_builders::packed_segments(body)`** — the canonical/key-context walk, returning
  each literal record. It REFUSES the RFC-0018 §5.4 `len == 0` escape and ragged framing with
  `BuildError::SegmentLength`: the escape is admissible in a frame path a node is only
  relaying, and never in a key. `PACKED_ESCAPE_LEN` / `PACKED_ESCAPE_OVERHEAD` are exported
  for callers that need to describe one.
- **`admit_path_tlv` and `tlv_to_path` refuse a structured (`opt.PL = 1`) `PATH`** with
  `BuildError::TypeMismatch` — that spelling is the retired encoding, not a variant.
- **`MAX_SEGMENTS` (255) is now the binding cap.** Packed, a one-byte segment costs 2 bytes,
  so `MAX_PATH_BYTES` (1024) admits 512 records; under the retired encoding the byte cap fired
  at 204 segments and the count clause could never trigger (RFC-0023 §4.2's note, now spent).
- `NAME` is untouched: it still spells SETTINGS keys and `:schema` labels. RFC-0018 removes it
  from `PATH` bodies only.

## [0.12.0] — 2026-08-14

### Added

- **`type_code::PATH_REF_REVERSE` (`0x15`) and `is_path_ref_type()`** ([#1260](https://github.com/avatarsd-llc/libtracer/issues/1260); RFC-0024 §7.1 **amendment 2**). **Wire change.** The reverse-direction bound-path list a mint-flagged request accumulates has its own type code, identified by that code rather than by its position. Its body grammar is `PATH_REF`'s exactly, so `decode`/`encode` apply the structural rule to both codes. `ParsedFwd` gained `reverse`, and a raw `PATH_REF` payload on a mint-flagged `WRITE` is no longer mistaken for the list. New conformance vectors `fwd/fwd-reverse-mint` and `path-ref/reverse-len-not-multiple-of-8`.

### Changed

- **BREAKING: `structured::Ace::access_mask` widens `u16` → `u32` (RFC-0026, #993).** u32 is
  the ACE mask's canonical wire width — what the C++ core's `encode_acl` always emitted and
  what the re-cut `acl/acl-aces` vector now spells. `Ace::to_tlv` emits four bytes
  (`value_u32`), and `structured::acl_aces` no longer narrows the parsed mask to 16 bits —
  a rights bit above the old ceiling now survives build → decode → read (new
  `ace_mask_u32_round_trip` test). Callers constructing `Ace` literals with an explicit
  `u16` mask need the type widened; the numeric values are unchanged.
- **The NAME-tagged field walk is now pair-consuming and in parity with the C++
  termini** (#995). `structured::named_fields` steps whole `(NAME key, value)` pairs
  and STOPS at a non-`NAME` key slot instead of resynchronising at every offset;
  `named_field` / `settings_get` / `settings_str` / `spec_type_name` now resolve a
  repeated key to the **last well-formed** occurrence (a wrong-typed occurrence is
  skipped, never destructive) instead of the first match; `subscriber_policy` applies
  the same rule and now **skips** a wrongly-typed `delivery_policy` value instead of
  returning `TypeMismatch`. Behaviour changes on malformed/duplicate-key input only:
  a SPEC opening with a stray non-`NAME` now reads both fields absent (the terminus
  refuses those bytes with `INVALID_PATH`), and `SETTINGS{ NAME "kind" VALUE …, NAME
  "kind" NAME "ws" }` now reads `"ws"`. Pinned by the new shared vectors
  `settings/duplicate-key-last-wins`, `spec/desync-stray-value` and
  `subscriber/policy-last-wins`.
- **`structured::acl_aces` is strict — the security-reader family** (#995,
  matching the C++ `parse_acl`, #906): per ACE it now rejects with `TypeMismatch` a
  repeated key (last-wins would widen a narrow-then-wide `access_mask` grant), an
  unknown key, a non-`NAME` child in a key slot, an odd child count, a numeric field
  whose value is not a `VALUE`, and an empty `subject`. Pinned by the new shared
  vector `acl/ace-duplicate-key`. The `access_mask` is read at its canonical u32
  width (RFC-0026, #993, above).

## [0.11.0] — 2026-08-13

No changes. This crate is an independent native implementation of the protocol — it does
not compile the C++ core — and nothing in this release touched it: the core's 0.11.0
changes (the `key_view_t` record accessors, the flatten error split, the transport drop
counters and the ESP link-liveness contract) are all C++ implementation surface, not
wire surface. Released at 0.11.0 because one tag publishes every package in lockstep.

## [0.10.0] — 2026-08-12

No API changes. This package is an independent native implementation of the protocol —
it does not compile the C++ core — so the core's 0.10.0 wire-behaviour changes do not
reach it. What does land here: #996 closed the cross-tier reserved-set drift the
`structured::name` doc note tracked — the C++ `valid_segment` now rejects `[` and `]`
too, so this crate's predicate is no longer *stricter* than the core, it *agrees* with
it on the full seven-character set `/ : . [ ] * ?`, pinned by the new
`path/path-reserved-brackets` conformance vector that `tests/conformance_vectors.rs`
now carries bit-for-bit. Doc note and test only; no Rust behaviour changed (this tier
already enforced the full set). Released at 0.10.0 because one tag publishes every
package in lockstep.

## [0.9.1] — 2026-08-10

No changes. This package is an independent native implementation of the protocol —
it does not compile the C++ core — so nothing in 0.9.1 (a core codec bound, a WebTransport
allocation scoping, and CI/bench gating) reaches it. Released at 0.9.1 only because one tag
publishes every package in lockstep.

## [0.9.0] — 2026-08-10

### Added

- **`BuildError::InvalidPathRef`** — a new variant, so `encode_fwd_bytes` can surface the
  refusal above instead of answering `Ok` over an empty `Vec`. `FwdRequest::payload` is a
  caller-supplied `Tlv` embedded verbatim, so an ill-formed `PATH_REF` reaches that
  `Result`-returning wrapper; a success carrying a frame that is silently nothing is the worst
  of the two answers. **Breaking for an exhaustive `match` on `BuildError`** (the enum is not
  `#[non_exhaustive]`); every existing variant keeps its meaning and no existing error changes.
  `encode` itself is unaffected — it still has no error channel (#1004).

- **`fwd/fwd-reply-error-after-description` conformance vector**, shared with the C++ and
  TypeScript cores and pinned here by `fwd_reply_error_after_description`. No behaviour change to
  this crate: `reply_error_tlv` already scanned the STATUS's children for the first `ERROR`, which
  is the ruled rule. What changed is that the rule is now **gated** rather than coincidental — the
  TypeScript binding required the ERROR at `children[0]` and read this frame as code `0`, so the
  two cores disagreed on which of a peer's errors were diagnosable at all (#878). Ablating this
  crate's reader to the positional rule reddens the new test with the same `0 != 32`, so the gate
  catches the drift whichever core drifts.

  The ruling, recorded on `reply_error_tlv` and in `conformance/HARNESS.md`: a reply's ERROR
  is the **first `ERROR` child of the STATUS, at whatever position**. reference/05 §`0x09` pins no
  order over a STATUS's children; RFC-0002 §C pins position only one level down, inside the ERROR.
  Emitters are unaffected and still write the canonical order.

- **`spec/create-child` and `spec/conn-client-ws` conformance vectors**, shared with the C++
  and TypeScript cores and pinned in `tests/conformance_vectors.rs`
  (`spec_create_child`, `spec_conn_client_ws`, `spec_value_typed_fields_are_not_the_vector`).
  The `spec/` category did not exist before, which is why the drift above went unnoticed.

- **`structured::SettingValue` and `structured::settings_typed`** — build a SETTINGS record
  whose values are typed per key: `SettingValue::Value(&[u8])` for an opaque `VALUE`
  (integers little-endian, flags, blobs) and `SettingValue::Name(&str)` for a textual `NAME`.
  A reader looks a key up BY type, so a string written as a `VALUE` is invisible where a
  string is expected; before this, the crate could emit only the `VALUE` form and a
  string-valued setting such as a connection's `kind` / `addr` was inexpressible.
  `settings` is unchanged and is now the all-`Value` case of `settings_typed`.

- **`structured::settings_str`** — read a SETTINGS key back as a string, present only when
  the value child really is a `NAME`, mirroring the terminus's typed lookup.

- **`text_name`** (re-exported at the crate root) — a `NAME` node for a KEY or a string field
  VALUE that is not an address segment. `NAME` is the wire's only string node and spells both
  things; `name` enforces the addressing grammar because an address segment must satisfy it,
  while a string value routinely may not (an `addr` dotted quad contains `.`, which `name`
  rejects).

### Changed

- **`structured::spec_type_name` now reads the value TYPE, not just the payload.** A `type` /
  `name` field whose value child is not a `NAME` reads as `None`, matching the terminus's
  typed lookup. Previously any payload was accepted, which is what let this crate round-trip
  its own malformed SPEC green.

- **`structured::spec` validates its two fields the way the terminus does:** `name` must be a
  legal address segment (it becomes a path component), `type` need only be non-empty and
  within the 64-byte budget (a catalog selector is never addressed). A `child_name` that no
  terminus would accept is now refused at build time instead of on the wire.

  Two divergences from the C++ terminus remain, both pre-existing and both disclosed in the
  rustdoc rather than papered over — this release closes the **type** half of the parity, not
  all of it. (1) The readers' **walk** differs: the terminus consumes strict `(NAME key,
  value)` pairs, breaks at the first non-`NAME` key slot, and lets a later well-formed pair
  win, while `named_fields` resynchronises at every offset and `named_field` takes the first
  match — so a stray leading `VALUE` in a SPEC is fatal there and survivable here, and a
  re-stated SETTINGS key resolves to opposite values. (2) `name`'s segment predicate rejects
  `[` and `]`, which `valid_segment` deliberately admits as the address-index suffix form, so
  the builder refuses a `child_name` a terminus would accept.

### Fixed

- **`encode` no longer mints a `PATH_REF` frame this crate's own `decode` rejects (#1004).** The
  grammar has exactly one per-type structural rule — a `PATH_REF` body is a fixed-stride 8-byte
  record array, so `opt.PL` and `opt.LL` are both forbidden and the length is a bounded multiple
  of 8 (RFC-0024 §4.2/§4.3) — and `parse_one` has always enforced it. The generic `encode` did
  not: it serialized any `Tlv` verbatim, so a `PATH_REF` built with `opt.pl` even took the
  children branch and emitted per-child TLV framing. All four ill-formed shapes produced bytes
  this crate answers with `Error::FrameInvalid`. The guarded `path_ref` builder satisfies the
  rule by construction, which left a `Tlv` STRUCT LITERAL as the door — `Tlv`'s fields are all
  public, so that is the ordinary way to build one here. The four clauses now live in one
  private predicate that `parse_one` and `encode` share, rather than the encoder gaining a copy.

  The C++ core closed the same asymmetry in #886 and this crate did not, so the three cores
  diverged on one input tree; that divergence is now closed on this side. No wire change, and no
  well-formed tree encodes differently.

  **API note — the failure mode is a new `encode` postcondition.** `encode` returns a `Vec<u8>`
  and has no error channel, so refusal is spelled **emits nothing**: an ill-formed `PATH_REF`
  anywhere in the tree makes the whole call return an EMPTY `Vec`, and a refused TLV refuses its
  ancestors rather than being dropped into a frame that DOES decode, one component short. Empty
  is unambiguous — an accepted TLV always carries at least its 4-byte header, so no well-formed
  tree encodes to nothing. This matches the C++ core's `wire::encode` exactly.

- **`structured::spec` emitted a SPEC no terminus accepts.** Both field values — `type` and
  `name` — were wrapped in a `VALUE` (`0x01`) node where the wire form is a `NAME` (`0x02`).
  The terminus matches each `(NAME key, value)` pair on the value's TYPE and skips any other,
  so both fields were dropped, the catalog selector came up empty, and every SPEC this crate
  built was refused with `INVALID_PATH` — a vertex could not be created from Rust at all.
  Nothing here caught it: the drifted bytes decode and re-encode to themselves, so the
  conformance harness scored them `ok`, and this crate's own reader accepted whatever payload
  it found. Both halves are fixed, and both are now byte-pinned against shared vectors.

## [0.8.0] — 2026-08-06

### Changed

- No Rust-binding-visible changes — version-lockstep release with `core` 0.8.0 (its new
  `for_each_vertex` / subscription-observer surface is C++ `core` API only).

## [0.7.1] — 2026-08-04

### Added

- **The RFC-0024 forwarding car's two vectors are pinned.** `fwd/fwd-bound-forward` and
  `fwd/fwd-bound-forwarded` — the same operation one bound hop apart — are round-tripped and
  byte-pinned by `fwd_bound_forward_is_one_hop_from_forwarded`, including the residual being
  the inbound element array minus its head and `src` growing canonically. No API change: this
  crate carries the shape and, having no router, never interprets an element.

- **`fwd::ParsedFwd` learns the RFC-0024 §5-§7 routing surface.** Two new fields —
  `mint_request` (the `op` byte's bit 7) and `dst_bound` (`dst` is a `PATH_REF`, not a `PATH`)
  — plus `fwd_op::OPCODE_MASK` (`0x3F`) and `fwd_op::FLAG_MINT_REQUEST` (`0x80`).
  **Behaviour change, and both halves matter for interop:** `parse_fwd_tlv` now masks the `op`
  byte before comparing it, so a mint-flagged operation parses as its plain opcode instead of
  falling through every arm; and it accepts a `PATH_REF` in the `dst` and `src` positions,
  which it previously rejected as `TypeMismatch`. An element is node-scoped, so this binding
  carries one and never interprets it.

- **`type_code::PATH_REF` (`0x14`) and the bound-path element codec
  ([RFC-0024](../docs/spec/rfcs/0024-bound-paths-node-scoped-vertex-ref-source-routing.md) §4).**
  New public items: `PathRefElement { index: u32, generation: u32 }`,
  `path_ref(&[PathRefElement]) -> Result<Tlv, BuildError>`,
  `path_ref_element(&[u8], usize) -> Option<PathRefElement>`, and the constants
  `PATH_REF_ELEMENT_BYTES` (8) and `MAX_PATH_REF_ELEMENTS` (255). `path_ref` answers
  `BuildError::TooManySegments` past the bound rather than truncating.
- **`decode` enforces the `PATH_REF` body shape.** For type `0x14`, `opt.pl` and `opt.ll` must
  be clear, the length must be a multiple of 8, and the element count must be ≤ 255; a
  violation is `Error::FrameInvalid`. **Behaviour change:** bytes that previously decoded as an
  opaque unknown-type TLV with type `0x14` now reject. `0x14` was unassigned, so no frame any
  libtracer version has emitted is affected.

## [0.7.0] — 2026-08-02

### Added

- **`path::admit_path_tlv(&Tlv) -> Result<(), BuildError>` (#773)** — the construction/admission
  gate for a *decoded* PATH: the encode-time MUST of `tlv_builders::path`
  (`children ≤ MAX_SEGMENTS` ∧ each child a valid NAME ∧ encoded body ≤ `MAX_PATH_BYTES`)
  evaluated over an already-parsed tree. Call it where a foreign PATH becomes an address a
  resolver will spell; do **not** call it on a `src` return route being forwarded on. The 255
  bound is unchanged and exact — the same inputs it accepted and rejected at the decode tier it
  accepts and rejects here.

- **`structured::DeliveryPolicy`, `structured::subscriber_policy`,
  `structured::subscriber_with_policy` and `structured::DELIVERY_POLICY_KEY`
  ([RFC-0022](../docs/spec/rfcs/0022-qos-restructure.md) §3.A; #758)** — read and write one
  subscription's packed 16-bit delivery-policy word, the `SETTINGS{ NAME "delivery_policy"
  VALUE u16 }` child of a SUBSCRIBER. Delivery policy describes a **producer→subscriber
  relationship**, not the producer, so it travels on the subscribe-write rather than on the
  vertex. The bit layout mirrors the C++ core's `delivery_policy_t` byte for byte — bits 0–1
  reliability, 2–4 priority, bit 5 `durability_request` (`DeliveryPolicy::DURABILITY_REQUEST`),
  6–15 reserved. Reserved bits are round-tripped **verbatim and never interpreted** (§3.A says
  ignore, not reject), so a future sender's bits survive a hop through this binding.
  `subscriber_policy` reads the word **by NAME**, never by position — a `SETTINGS` child naming
  a different key (e.g. `delivery_compact`) is not the policy and yields the default.
  `subscriber_with_policy` emits **no** `SETTINGS` child for an all-zero policy, so a caller
  that does not ask for a policy produces bytes identical to `tlv_builders::subscriber`'s and
  to a pre-RFC-0022 sender's. Pinned to the `subscriber/policy-{absent,durability,reserved-bits}`
  conformance vectors, with the two ablations that bite recorded in the commit that added them.

### Changed

- **SEMVER-VISIBLE — `MAX_SEGMENTS` repriced 32 → 255 (RFC-0023, accepted; #767).** The exported
  constant (`libtracer::MAX_SEGMENTS`) changes value, so any consumer that mirrors it in an array
  size or a message must be recompiled. `split_path` / `tlv_builders::path` / `tlv_to_path` accept
  33–255 segments where they previously answered `BuildError::TooManySegments`; the error variant
  itself is unchanged and still maps to `tr::path::invalid`. Under the current NAME-TLV body
  encoding the `MAX_PATH_BYTES` (1024) check binds first at 204 segments, so `path_to_tlv` answers
  `BuildError::PathTooLong` — not `TooManySegments` — for a 205-segment path.
  ~~**Known misplacement, repriced not relocated:**~~ relocated below (#773).

- **SEMVER-VISIBLE — the accumulative PATH bounds left the decode tier (RFC-0023 §5.6; #773,
  landed in #778).**
  `path::tlv_to_path` no longer answers `BuildError::TooManySegments` or
  `BuildError::PathTooLong`: `docs/reference/05-protocol-tlvs.md` §"Enforcement of the PATH
  constraints" places the segment-count and total-length limits where an address is
  **constructed or admitted**, and states that "the codec does not enforce these constraints,
  and is not expected to". A caller that relied on `tlv_to_path` (or `fwd::fwd_dst_path` /
  `fwd::fwd_src_path` / `structured::subscriber_target_path`, which route through it) to reject
  an over-limit PATH must call the new `path::admit_path_tlv` instead. This closes RFC-0019
  §10(b): an accumulated `src` return route is legal at any byte-reachable depth, and decoding
  one no longer fails. The per-segment rules (1..64 bytes, no reserved character, NAME child
  type, UTF-8) stay in `tlv_to_path` — they are not accumulative, and they are what makes the
  rendered string re-splittable.

- **The `:field` selector examples no longer name a knob that was deleted
  ([RFC-0022](../docs/spec/rfcs/0022-qos-restructure.md) §5 + amendment 1; #758).**
  `field::FieldLevel`'s module docs illustrated the two-scalar-level shape with
  `":settings.deadline_ns"`, then `":settings.history_keep_last"`; both names were removed from
  the protocol's `settings` container, and the example is now `":settings.app"` — the only
  two-level `settings` field that still resolves. **No API changed here**, and the FIELD grammar
  is untouched: `parse_field` still parses any syntactically valid selector. What changed is on
  the wire — a peer answers `tr::field::not_found` for the removed names, on read *and* on
  write, independently of the caller.

- **`path`'s module header names the byte bound's real string-side enforcer.** A doc-only
  correction following the accumulative-bounds relocation above; no behaviour change.

### Fixed

- **The three `subscriber/policy-*` conformance vectors were scored `ok` by a core that
  implemented none of them (#758).** The polyglot harness contract is
  `encode(decode(input.bin)) == input.bin`, which any well-formed TLV satisfies, so this
  binding — which contained no delivery-policy code at all — passed the policy vectors on
  structure alone. The behaviour is now claimed where it can be false: `DeliveryPolicy` above,
  plus three vector-bound tests and a bit-layout pin in `tests/conformance_vectors.rs`.

## [0.6.0] — 2026-07-23

## [0.5.0] — 2026-07-21

## [0.4.0] — 2026-07-09

### Removed

- **BREAKING — `MAX_DEPTH` is removed (RFC-0006).** Nesting depth is
  receiver-resource-bounded, never a constant: `decode`'s explicit work stack is
  a growable `Vec` (the host heap is this binding's decode resource), so the
  depth-cap reject is gone. `Error::TlvNestingTooDeep` remains registered
  ("exceeds the receiver's decode resources") for harness parity and peers'
  `ERROR` frames; `decode` itself no longer produces it.

## [0.3.0] — 2026-07-07

### Added

- **Typed protocol CODEC tier on top of the wire codec** — mirrors what the
  TypeScript client provides; every builder/parser reproduces and interprets the
  shared conformance vectors byte-for-byte with the C++ core.
  - `mod tlv_builders` — typed TLV builders (`value` / `value_opts` /
    `value_u8..u64`, `name`, `path`, `subscriber`, the `Opt::structured()` /
    `opt(..)` helpers), the `ValueOptions` selector, `BuildError`, and
    child-lookup accessors on `Tlv` (`first_child`, `children_of_type`,
    `child_at`, `payload_str`, `payload_uint`).
  - `mod path` — PATH string ⇄ TLV (`split_path`, `path_to_tlv`, `tlv_to_path`)
    with the addressing rules (1..64-byte segments, reserved chars `/ : . [ ] * ?`,
    ≤32 segments, ≤1024 total encoded bytes), cross-checked against
    `cpp/core/src/path.cpp`.
  - `mod error_registry` — the 15-entry RFC-0002 `tr::<concept>::<error>` registry
    (`ErrCode` with `code`/`path`/`from_code`/`from_path`/`severity`/`disposition`),
    ERROR-TLV parse/encode in both identity forms (`error_code`, `error_string`,
    `parse_error`), and STATUS helpers (`status_ok`, `status_with_errors`,
    `status_errors`). Kept separate from the codec-fault `Error` enum.
  - `mod field` — the `:field` selector: `parse_field` / `encode_field` /
    `field_tlv` / `parse_field_tlv`, `FieldLevel`, `FieldMode`.
  - `mod structured` — typed read/build for POINT, SETTINGS, ACL (NFSv4-style
    `Ace`), SUBSCRIBER, SPEC, and a generic NAME-tagged field reader
    (`named_fields`) covering the ROUTER envelope.
  - `mod fwd` — the FWD remote-operation envelope: `FwdRequest` / `encode_fwd` /
    `decode_fwd` / `parse_fwd_tlv`, `fwd_op` / `fwd_kind`, reply error
    code/path accessors, and the FWD error-path table (RFC-0004 §B/§D).
  - `tests/conformance_vectors.rs` — an in-crate structural conformance suite that
    loads each vector's `input.bin` **and** `expected.json` and asserts the decoded
    typed structure (closing the previous round-trip-only gap; 31 tests).

- **`type_code::FWD` (`0x0F`) and `type_code::FIELD` (`0x10`)** registered in the
  type-code registry (RFC-0004 / ADR-0035, slice 1). The two remote-operation
  frames are structured TLVs the generic codec already round-trips; no codec change.
  New cross-core conformance vectors under `conformance/vectors/v1/{fwd,field}/`
  match the C++ and TypeScript cores byte-for-byte and are exercised by `diff_fuzz.py`.

- **Native, pure-Rust wire codec — a third independent core**
  ([#57](https://github.com/avatarsd-llc/libtracer/issues/57),
  [ADR-0028](../docs/adr/0028-native-cores-kept-consistent-by-conformance-vectors.md)).
  A from-scratch `#![no_std]` (`alloc`-only, zero external dependencies) port of the
  protocol-v1 wire format — not an FFI shim over the C++ core. It cross-matches the
  C++ and TypeScript cores byte-for-byte on the shared conformance vectors
  (`conformance/run-all.py`) and on random differential-fuzz frames
  (`conformance/diff_fuzz.py`).
  - Public API: `decode(&[u8]) -> Result<Tlv, Error>`, `encode(&Tlv) -> Vec<u8>`,
    the CRC primitives `crc32c` / `crc16_ccitt`, and the owned model
    (`Tlv`, `Opt`, `Trailer`, `Timestamp`, `Crc`, `CrcWidth`, `Error`, `type_code::*`,
    `MAX_DEPTH`).
  - Decoder is bounds-/overflow-safe: an over-long length on a short buffer returns
    `Error::FrameTruncated` rather than reading out of bounds; nesting is parsed
    iteratively and capped at `MAX_DEPTH` (32).
  - `examples/conformance.rs` implements the shared harness contract (`--tap` /
    default TAP mode and `--roundtrip` differential-fuzz mode).
  - `examples/perf.rs` is the Rust core's codec perf bench — the **core-impl-lang**
    axis (Rust) of the cross-core perf matrix ([#96](https://github.com/avatarsd-llc/libtracer/issues/96),
    [ADR-0032](../docs/adr/0032-continuous-cross-core-perf-conformance-matrix.md)).
    It times decode→encode roundtrips over the shared conformance vectors and emits
    the same 12-field `RESULT` line per vector as the C++ (`cpp/bench/bench_libtracer.cpp`)
    and TypeScript (`perf.mjs`) benches, with `system="rust-core"`, `mode="codec"`.
    Run with `cargo run --release --example perf -- conformance/vectors/v1`.
