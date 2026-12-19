# bindings/typescript/CHANGELOG.md: the 0.7.0 and 0.9.0 sections, as released

A frozen copy for tools/tests/test_release_tools.py; the live file is bindings/typescript/CHANGELOG.md.

## [0.9.0] — 2026-08-10

### Added

- **`firstChild(tlv, type)`** (`@avatarsd-llc/libtracer-client`, `src/tlv.ts`) — the package's one
  child-by-type accessor, and the mirror of the Rust binding's `Tlv::first_child`: the first
  **direct** child with the given type code, or `null`. Both cores now answer "the X child of this
  structured TLV" the same way, so the open-coded `children[0]?.type === TYPE.X` that produced the
  divergence above has a named replacement.

### Fixed

- **`encode` no longer mints a `PATH_REF` frame this core's own `decode` rejects (#1004)**
  (`@avatarsd-llc/libtracer`, `src/codec.mjs`). The grammar has exactly one per-type structural
  rule — a `PATH_REF` body is a fixed-stride 8-byte record array, so `opt.PL` and `opt.LL` are
  both forbidden and the length is a bounded multiple of 8 (RFC-0024 §4.2/§4.3) — and `parseOne`
  has always enforced it. The generic `encode` did not: it serialized any `Tlv` verbatim, so a
  `PATH_REF` built with `opt.pl` even took the children branch and emitted per-child TLV
  framing. All four ill-formed shapes produced bytes this core answers with `FRAME_INVALID`.
  This package exports no `PATH_REF` builder, so a caller composes the object literal directly
  and `encode` is the only door. The four clauses now live in one module-private predicate that
  `parseOne` and `encode` share, rather than the encoder gaining a copy.

  The C++ core closed the same asymmetry in #886 and this core did not, so the three cores
  diverged on one input tree; that divergence is now closed on this side. No wire change, and no
  well-formed tree encodes differently.

  **API note — the failure mode is a new `encode` postcondition.** `encode` returns a
  `Uint8Array` and has no error channel, so refusal is spelled **emits nothing**: an ill-formed
  `PATH_REF` anywhere in the tree makes the whole call return an EMPTY array, and a refused TLV
  refuses its ancestors rather than being dropped into a frame that DOES decode, one component
  short. Empty is unambiguous — an accepted TLV always carries at least its 4-byte header, so no
  well-formed tree encodes to nothing. This matches the C++ core's `wire::encode` exactly. The
  client package's byte-returning builders (`encodeFwd`, `encodeValue`, …) pass that empty
  result through unchanged: they return a `Uint8Array` and have no error channel either, so
  refusal reaches a caller in the same documented spelling.

- **A peer's error was invisible to this core whenever its STATUS carried anything before the
  ERROR** (`@avatarsd-llc/libtracer-client`, `src/fwd.ts`). `replyErrorTlv` required the ERROR
  to be the STATUS's `children[0]`; a `kind=ERROR` reply whose STATUS leads with its optional
  DESCRIPTION — a child type reference/05 §`0x09` names explicitly — read back as
  `FwdError` code `0`, the same answer given for a STATUS carrying no ERROR at all. The typed
  code and its `tr::…` path were lost, so a diagnosable failure surfaced as `UNKNOWN(0x0)`.

  The rule is now the one the Rust binding already applied: **the first `ERROR` child of the
  STATUS, at whatever position**. reference/05 §`0x09` pins no order over a STATUS's children,
  and RFC-0002 §C pins position only one level down, inside the ERROR ("its first child is the
  identity") — a doc that states a positional rule exactly where it means one, and states none
  here. Emitters are unchanged and still write the canonical order (ERROR first); this is an
  acceptance rule, not a licence to emit. No wire bytes change, and every first-position ERROR
  reads exactly as before.

  Pinned by the new shared vector `fwd/fwd-reply-error-after-description`, asserted from **both**
  bindings — a divergence in either core's reader now fails that core's own suite. A test private
  to one language could not have caught this, which is why the drift survived (#878).

## 0.7.0 — 2026-08-02

### Changed

- **The PATH segment cap is 255, not 32, and an encode-time 1024-byte check now exists**
  (`@avatarsd-llc/libtracer-client`, `src/tlv.ts`;
  [RFC-0023](../../docs/spec/rfcs/0023-path-segment-cap-repriced-32-to-255.md), accepted; #767).
  Two changes to `pathTlv` / `encodePath` (and every builder over them — `encodeSubscriber`,
  `./fwd.ts`):
  - `segments.length > 32` becomes `> 255` — a **widening**; a 33–255-segment path that used to
    throw `RangeError` now encodes.
  - **New reject:** the client validated the per-segment 64-byte rule but had **no total-length
    check at all**, so it could emit a PATH whose `length` exceeded the normative 1024-byte
    budget — bytes a conforming peer must refuse. `pathTlv` now throws `RangeError` when the
    encoded body (`4 + len` per NAME, i.e. exactly the PATH TLV's own `length` field) exceeds
    1024. Under this encoding that bound binds **before** the segment count, at 204 segments.

  `WalkOptions.maxDepth` documentation updated: a route is bounded by the byte budget in
  practice (≈ 30–50 hops at 3-segment mount runs), not by the segment count.

- **BREAKING — `walkTopology` composes routes from mount paths, not bare connection names**
  ([RFC-0014](../../docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
  §1, [ADR-0061](../../docs/adr/0061-per-transport-mount-routing-strip-k-l5-demux.md)).
  A connection's routing key **is** its vertex path, `/net/<module>/<name>`. Every entry in
  `TopologyNode.routes` therefore changes shape:

  ```
  before:  ['b']  →  ['b', 'c']
  after:   ['net', 'ws-client', 'b']  →  ['net', 'ws-client', 'b', 'net', 'ws-client', 'c']
  ```

  Any consumer that reads `routes`, joins them into a path, uses a route as a map key, or
  counts hops by array length sees different values. A hop is now three segments, not one.

  **A connection NAME is no longer a unique key.** Link discovery is two levels — `/net`
  enumerates the per-(transport, role) modules and each module enumerates its own connections —
  so the same NAME may legitimately appear under two modules (`ws-client/b` and `tcp-server/b`
  are different links). Code that indexed links by NAME alone must key on `(module, name)`.

  **A module that cannot be read no longer fails the walk.** It appends to `warnings` and the
  walk continues, so a partially reachable topology returns a partial graph instead of throwing.

  This also closes the `/net` routing-prefix contradiction: the reference docs described the
  prefixed form throughout, and the bare-NAME demux was the divergence — not the other way
  round.

### Fixed

- **`walkTopology` could report `authoritative: true` on a graph missing whole subtrees;
  `TopologyGraph` gains `complete` / `gaps` / `pruned`** (`@avatarsd-llc/libtracer-client`,
  `src/topology.ts`; #676).

  **If you check `authoritative` to decide whether to trust a topology, that check does not
  do what the docs said.** `authoritative` answers one question only — *did every node
  report an identity, so are these nodes really devices?* It says nothing about whether the
  walk read everything it meant to. Three sites dropped data without touching it, and the
  worst is silent: when a node's `/net` read failed, that node became a **leaf** and its
  **entire subtree disappeared** from `nodes` and `edges` — with `authoritative: true` and
  only an unstructured string in `warnings` to say so. Detecting the loss meant regexing
  warning text.

  Completeness is now its own property:

  - **`complete: boolean`** — true only if every intended read succeeded. Cleared by all
    three drop sites: the node's `/net` module listing (subtree lost), one module's
    `:children[]` (that module's links lost), and a link's peer listing (the link's shape
    was guessed, so a bus may be under-reported).
  - **`gaps: TopologyGap[]`** — each loss itemized: `site` (`"net"` / `"module"` /
    `"peers"`), the `route` and node `at` it happened on, the `module` / `name`, and the
    registered wire ERROR `code` + `codeName` when the peer answered with one. Empty
    exactly when `complete`. No string parsing.
  - **`pruned: string[][]`** — routes abandoned after a transport-class failure. A node
    that has stopped answering used to cost one `requestTimeoutMs` (default 10 s) **per
    module**; the walk now stops asking after the first such failure.

  **Migration:** replace `if (graph.authoritative)` with
  `if (graph.authoritative && graph.complete && !graph.truncated)`. The three flags are
  independent — identity, dropped reads, and the `maxDepth` bound are different failures.
  A structural type that spells out `TopologyGraph` will need the three new fields.

  Also: **`NOT_FOUND` is now treated as an answer, not a failure.** A node that genuinely
  has no `/net` is a legitimate leaf — it costs no warning and no completeness, where the
  old blanket `catch` could not tell it apart from a refused read. Expect *fewer* warnings
  from a healthy walk over leaf-bearing networks.
