# core/CHANGELOG.md: the 0.7.0 and 0.9.0 sections, as released

A frozen copy for tools/tests/test_release_tools.py; the live file is core/CHANGELOG.md.

## [0.9.0] — 2026-08-10

### Added

- **`mem::kSpinWaitSafe` — a build-configuration constant that makes the wrong pool a compile
  error instead of a hang (#1158, #963.3).** New `inline constexpr bool` in
  `libtracer/config.hpp` (namespace `tr::mem`, so an L0 header can read it without naming an
  L4 type), defaulting to **`true`** — every existing build is unchanged and
  `mem::sync_pool_t` stays exactly as usable as before. CMake: `-DLIBTRACER_SPIN_WAIT_SAFE`,
  whose value is the C++ token, as with `LIBTRACER_LKV_SLOT`.

  `synchronized_pool_t` now carries a `static_assert` that rejects `Sync = spin_sync_t` when
  the constant is false, naming `tr::esp::critical_pool_t` as the answer. It fires on
  **instantiation**, not on the alias declaration, so `using sync_pool_t =
  synchronized_pool_t<spin_sync_t>;` still compiles everywhere and only declaring or
  constructing one trips it.

  Why a build knob and not a policy trait: only the BUILD knows the target's concurrency
  model, and `spin_sync_t::lock()` is a bare `test_and_set` loop with no yield. On a
  priority-preemptive scheduler a spinner that outranks the lock holder never yields the CPU
  the holder needs to release it, so the O(1) section becomes unbounded priority inversion and
  the target hangs in its watchdog rather than merely running slowly — the failure compiles
  cleanly, survives a smoke test, and only appears under load with a specific priority
  ordering. The ESP-IDF component derives the value from `IDF_TARGET` (false on every chip,
  true on `linux`) and does not ask the integrator, the same reasoning that derives
  `kCacheLineBytes` from `CONFIG_FREERTOS_UNICORE`.

  **Zero cost**: `libtracer.a` is byte-identical before and after at `MinSizeRel` — a
  `static_assert` and an `inline constexpr bool` emit no code, so there is no footprint,
  latency, or throughput change to trade against. Covered by the `spin_pool_guard` CTest,
  which compiles one probe TU against both renderings of the config header and asserts both
  arms: the allowed one compiles, the forbidden one fails *and* names `critical_pool_t`.

- **`tr::net::bus_link_t::peer_named()` — the multi-peer MODE AUTHORITY, asked once
  (#889).** A virtual query, default `true`, overridden by `tr::net::slot_server_t` to return
  the `peer_named` its listener was constructed with. Before it, "which mode is this link in"
  had two answers that only coincided by wiring accident: `peer_named_` gated `bus()` and
  nothing else, while every runtime decision — the tcp/ws servers' per-frame tier select and
  the shared departure branch — keyed off `peer_rx_.has_any()`, i.e. off whether a peer sink
  happened to be installed. A kind that is a bus by construction (the CAN binding) keeps the
  default and is unaffected. Cold path only: an implementation's own per-frame tier select
  reads its stored flag, never this virtual.

- **`tr::net::conn_spec_t` + `tr::net::conn_spec(...)` (`libtracer/conn_spec.hpp`) — the
  connection-creation SPEC finally has a public ENCODER (#902).** `transport_vertex_t` has
  always shipped the decoder for the `/net:children[]` grammar
  `SPEC{NAME type, NAME name, SETTINGS config{role, port[, kind][, addr] …}}`, but nothing
  emitted it: every consumer of the production first-wiring step hand-built the TLVs from
  `wire::emit_tlv` / `wire::emit_name` and reached into the INTERNAL `tr::detail::store_le`
  to encode the port. Sixteen private near-copies existed across `core/tests`, `bench`,
  `core/examples/tree_of_ropes.cpp` and the ESP-IDF `full_node` example, and they had already
  drifted — `tree_of_ropes`' copy could not spell `kind` or `addr`, i.e. the example for
  "mount a transport" could not express the field that decides which MODULE the connection
  mounts under. `conn_spec_t` is a fluent builder that appends `(NAME key, value)` pairs in
  call order (`role`/`port`/`kind`/`addr`/`keepalive_ms`/`max_frame`/`backoff_ms`/
  `connect_timeout_ms`, plus generic `text`/`u8`/`u16`/`u32`/`flag` for a kind's PRIVATE keys,
  named to mirror `config_reader_t`'s accessors); a builder on which no setter ran emits no
  `config` at all, which is the `provide_link` spelling. `conn_spec(type, name, role, port,
  kind = {}, addr = {})` is the one-call sugar over it. **No wire surface changes** — the
  bytes are pinned byte-for-byte against the pre-existing hand-emit in
  `transport_vertex_test`, and the TypeScript client's `encodeConnSpec` (#408) already shipped
  this same grammar, so the C++ core was the odd one out. There is no `module` key and the
  builder invents none: a SPEC names its module through `kind` + `role`, resolved by the
  application's `register_module` declaration before any staged link is consulted (#883).

- **`tr::wire::emit_value_le<T>(out, value, width = sizeof(T))` (`libtracer/tlv_emit.hpp`) —
  the public way to write an integer VALUE TLV (#902).** The decode half of the
  `(NAME key, VALUE u8/u16/u32)` config pair has been public since `config_reader_t`; the
  encode half was not, so a consumer sized its own buffer and called `detail::store_le` or
  hand-rolled a shift loop. It lives in `tr::wire` because it turns a wire type into wire
  bytes; the layer-free LE byte primitive it builds on (`detail::append_le`, `byteorder.hpp`)
  stays in `tr::detail`, per that header's own layering note.

- **`tr::net::detail::tcp_peer_publishing_hook` (`libtracer/transport_tcp.hpp`) — a TEST-ONLY
  seam, null in production (#891).** Run by the shared accept path
  (`slot_server_t::accept_peer`, through this server's `on_slot_publishing` override) at the instant
  a new peer's fd is published and its slot is one store from open, inside the `write_m_`
  hold. The window a racing test would have to hit is two instructions wide; the hook lets a
  test HOLD that instant open, broadcast into it, and check the frame arrives at the peer
  being accepted (`tcp_test`). Same shape and same rules as `ws_peer_published_hook`: install
  it before the peer that should trip it connects, clear it before the test returns. The
  production cost is one predictable null-check per accepted connection on the cold accept
  path.

- **`graph::status_t::TRANSPORT_DOWN` — a link that could not come up now has its own status
  (#929).** The L4 status set had eight members and no transport member, so every
  dial/bind/handshake failure was reported as `NOT_FOUND` and `error_code(status_t)` — the
  total L4→wire map — could never emit `wire::err_t::TRANSPORT_DOWN` (0x0060). The new member
  maps to it. **Source-compatible in the direction that matters** (a caller comparing against
  the existing members still compiles), but a `switch` over `status_t` with no `default:` —
  the shape this library uses on purpose — gains an unhandled enumerator and, under
  `-Werror=switch`, will name itself at compile time. `to_string(status_t)` answers
  `"transport_down"`.

- **`net::transport_t::start_receiving()` — the second half of a two-phase link bring-up
  (#1025).** A virtual whose default is a no-op, so every existing transport and every
  embedder's is unaffected and an owner may call it unconditionally. It exists because
  `set_receiver` / `set_rope_receiver` / `set_down_notifier` all document "must be set before
  frames flow", and for a DIAL transport that spawns its receive thread inside its own
  constructor that contract is unsatisfiable from the outside: the thread is already draining
  the socket while the owner is still installing its sinks. Outside the tests,
  `transport_ws_client` and (since #1045) `tcp_transport_t` are the overrides under
  `core/include` + `core/src` + `integrations/` + `bindings/` today
  (`grep -rn start_receiving`); each takes effect only when constructed with its trailing
  `defer_recv` flag, so a direct `transport_ws_client(host, port)` behaves exactly as before.

- **`net::tcp_transport_t` takes the two-phase bring-up: a trailing `defer_recv` DIAL
  constructor flag and a `start_receiving()` override (#1045).** The `transport_ws_client`
  shape (#1025) applied to the transport this issue is scoped to, and nothing else — quic,
  webtransport, the ESP-IDF-native WS client link and CAN are untouched, and each has its own
  follow-up issue. `defer_recv` defaults to `false`, so a direct
  `tcp_transport_t(host, port)` behaves exactly as before and no existing call site HAS to
  change to keep compiling; the one that does change is the built-in `tcp` DIAL factory
  (`core/src/builtin_transport_tcp.cpp`), deliberately, so a SPEC-created dialer gets the
  deferred form. The LISTEN constructor is untouched. With `true` the connect still happens in the
  constructor and `ok()` still answers for it, but no receive thread exists and no byte is
  read until the owner calls `start_receiving()`. The override is idempotent and inert
  wherever there is nothing to arm — a second call, a one-phase link, a LISTEN link, and a
  link whose dial failed — because `transport_vertex_t::make_connection` calls it
  unconditionally on every link it wires. The built-in `tcp` kind's DIAL factory
  (`core/src/builtin_transport_tcp.cpp`) now constructs the deferred form, so a connection
  created by the in-band creating write is armed only once its receiver is installed and a
  peer's push-on-connect frame is delivered instead of being decoded into an empty sink and
  dropped with no counter moving.

- **A SPEC-created `webtransport` dialer can name its extended CONNECT `:path` (#1023).**
  `webtransport_transport_t`'s DIAL constructor has always taken the CONNECT `:path`, but
  the catalog factory hard-coded `"/"` and `parse_wt_config` read four keys — `cert`, `key`,
  `ca`, `insecure` — none of which was it. So an in-band
  `write /net:children[] += SPEC{kind=webtransport, …}` could reach only a server that
  serves its session at the root; anything else had to abandon the creation SPEC for the
  direct constructor plus `provide_link`, and the difference was not reported — the dial
  simply went to the wrong resource and creation answered `NOT_FOUND`. A fifth
  kind-PRIVATE key, `path` (`NAME`, DIAL, default `/`, empty normalised to `/`), now carries
  it, parsed by `parse_wt_config` alongside the others so nothing lands on the shared
  `conn_settings_t` (the ADR-0043 §5 leanness ruling). It is the one key `webtransport` does
  not share with `quic`, which has no HTTP layer to carry a resource; it does **not** collide
  with the `can` kind's unrelated `path` (kind-private namespaces are disjoint), and
  `docs/modules/connection-config.md` now says so on both rows. Same *shape* of gap as #918,
  one parameter over. **New public API:** `webtransport_transport_t::session_path()` returns
  the session's CONNECT `:path` — on LISTEN, the path the ACCEPTED CONNECT named (empty until
  one is accepted); on DIAL, the path this endpoint requests. The listener still serves every
  path (it validates `:method`/`:protocol` only), so this is an observation, not an admission
  decision — and it is what makes the fix testable over the real wire rather than by reading
  a config value back out of the dialer. `core/tests/webtransport_test.cpp` drives three
  legs through the real `:children[]` SPEC path against a directly-held listener:
  `path = "/tracer"` arrives as `/tracer`, an absent key still dials `/`, and an empty path
  normalises to `/`.

- **The `can_link_t` seam owns its admission rule, so the two ports can no longer disagree
  about which frames are real (#931).** `twai_link_t` filtered remote-request and 11-bit
  standard frames on ingress and bounded classic length on egress; `socketcan_link_t` did
  neither. A `CAN_RAW` socket carries no filter by default, so an RTR frame reached
  `socketcan_link_t`'s receiver as a data slice whose DLC promised bytes it never carried —
  and on egress a classic frame declaring 9–64 bytes `memcpy`'d straight past the 8-byte
  kernel `struct can_frame` on the stack, held back only by the seam's precondition. Rather
  than copy the twai checks into the sibling, the rule now lives at the seam itself, in
  `transport_can.hpp`: `tr::net::can_rx_admissible(extended, remote, error)` and
  `tr::net::can_tx_admissible(frame)`, over `tr::net::can_max_len(fd)` — a thin adapter onto
  the L1 widths in `tr::view::can_max_data`, so the seam adds no second copy of the numbers
  (`can_frame_data_t::data` is likewise sized from `tr::view::kCanFdMaxData` now). Both
  *bus* ports call them; each still decodes the flags from its own driver's representation,
  but the verdict is reached in one place. (The in-memory test links are exempt by
  construction — their carrier cannot express RTR, an 11-bit identifier, or an error flag.)
  Behaviour change: a `socketcan_link_t` receiver no longer sees RTR or 11-bit standard
  frames, and an over-length classic frame is dropped rather than emitted. Error frames are
  covered by the same predicate but were never a behaviour that existed here: the socket
  requests no `CAN_RAW_ERR_FILTER`, so the kernel's default zero mask has always withheld
  them. The check is the seam's rule holding for a port that does ask, not a change.

- **`fwd_router_t::receiver_ctx_count()` (#884).** How many per-child receiver contexts the
  router holds — one per NAME ever registered, live or tombstoned. The twin of
  `child_registry_t::size()` and introduced for the same reason: it is the length of the chain
  every name-keyed and slot-keyed lookup walks, so "create/remove churn does not grow it" is
  assertable rather than merely intended. Takes the control lock; never a per-frame call.

- **`delivery_drops()` counts the three drop sites it was missing, and counts them by
  DELIVERY (#896).** `graph_t::delivery_drops()` promised drop observability while three
  paths shed deliveries invisibly, so a node under memory pressure reported zero drops
  while an arbitrary number were shed. The worst read success on a write that delivered
  nothing at all: `write_impl`'s handler branch skips the whole fan-out when its notify
  clone cannot be allocated — every subscriber of the vertex, not one edge — and
  incremented nothing. The other two live in the fan-out snapshot: an edge whose owning
  copies (link NAME / stored caller) cannot be allocated is skipped, and a wide fan-out
  whose overflow buffer cannot be reserved is truncated to the inline prefix.

  Three changes to the public surface:
  - `delivery_drops_t` gains **`fan_out_truncated`** — deliveries shed by the capacity
    degrade, kept apart from `out_of_memory` so an operator can tell a buffer that could
    not be widened from a delivery whose clone failed.
  - `vertex_t::snapshot_edges` takes a third argument, **`vertex_t::snapshot_drops_t&`**
    (new nested type), reporting what the snapshot shed; `graph_t::fan_out` folds it into
    the graph's counters. The parameter is a required reference, not an optional pointer:
    a caller that cannot see the shed count is the defect being fixed.
  - Every drop **on the fan-out / dispatch plane** now goes through one internal counting
    door, so a path there that abandons an admitted delivery without counting it is a
    visible omission. That scope is deliberate and not yet the whole vertex: a STREAM
    ring-append shed under allocation pressure still abandons the write's entire fan-out
    uncounted, and `mark_pending`'s OOM legs shed a deferred IF_NEWER delivery the same
    way. Both are pre-existing, outside this change's sites, and tracked separately.

  Counts are **deliveries, not events**: a shed fan-out of N counts N. Nothing is added to
  the delivering path — the fold is one predicted-not-taken test per snapshot and the
  counters are touched only on a drop. No wire change.

- **`transport_can` exposes the sibling drop counters, and its RX state is bounded and
  aged (#912).** The CAN ingress buffers grew on the receive thread with nothing expiring
  and nothing counting a drop, unlike every sibling transport. Three parts:
  - **The injected-bound seam is reachable at last.** `can_reassembly_t` was
    *default-constructed* inside the transport, so `max_groups` was `0` and its
    evict-oldest could never fire however a deployment was configured. It is now
    constructed from new `transport_can_config_t` fields — `reasm_mr` (a
    `std::pmr::memory_resource*`, default the process heap), `max_groups`, `max_pending`
    and `rx_ttl` — and the pending-slice queue draws from the same injected resource, so
    the RX thread no longer reaches the global heap. The `can` factory parses
    `max_groups`, `max_pending` and `rx_ttl_ms` from the connection's config SETTINGS
    TLV (`0` = unbounded, host-bounded per RFC-0006, matching `max_peers`), and
    `can_transport_factory` takes an optional `std::pmr::memory_resource*` — a resource
    is a pointer, not a wire value, so it is injected at registration time.
  - **`pending_` is bounded and aged.** A data frame with no matching binding was parked
    forever: the only drain is `learn_advertise`'s covered-range re-drive, so a peer that
    never advertises (or a bus that dropped the advertise — the exact failure CAN
    produces) grew it without limit. It is now capped by `max_pending` (evict-oldest and
    count) and swept of entries older than `rx_ttl`.
  - **An incomplete reassembly group no longer pins its slices forever.** `erase` is
    reached only after `is_complete`, so any lost data slice left a group buffered for the
    transport's life. `can_reassembly_t` gains `set_now(std::uint64_t)` and
    `sweep_stale(std::uint64_t max_age)` — the buffer stays clock-free, the caller stamps
    it — and `transport_can` sweeps on every inbound advertise.

  New public accessors on `transport_can`: `dropped_rx()` (inbound slices reclaimed by the
  cap or the age-out), `dropped_tx()` (a send that never reached the bus: allocation
  failure, an empty split, or an unencodable manifest), `dropped_groups()` (reassembly
  groups reclaimed before delivery — the accessor the buffer's own counter never had) and
  `pending_slices()`. `rx_ttl` left at `0` tracks the configured `peer_ttl` rather than
  introducing a second window: a peer already considered gone cannot complete RX state.
  Unlike the opt-in count caps the age-out is **always live**, so it is the bound that
  holds under the shipped default config. That "always" is now literal: a `peer_ttl` of
  `0` derives an `rx_ttl` of `0`, which the peer enumeration and the reassembly sweep both
  read as *instantly expired* — the pending age-out used to read the same `0` as *sweep
  disabled* and return early, so one degenerate config value silently re-opened the
  unbounded growth this entry closes. Zero now means the same thing to all three, and a
  negative window (previously cast to `std::uint64_t` and compared against ~1.8e19, so it
  reclaimed nothing at all) is normalized to zero at construction. No wire change.

- **`tr::net::write_fault_stats()` / `write_fault_stats_t` — the malformed-call write-fault
  tally (#948).** Process-wide (the full-write helpers are static and shared by every stream
  transport, and what it counts is a defect in libtracer's OWN syscall arguments, not a
  property of a connection): how many `send`/`sendmsg` attempts were rejected with an errno
  that means "this call was malformed" rather than "this socket is dead", and the errno of the
  most recent one. **Non-zero is always a bug** — on a supported host it stays 0 forever.
  `tr::detail::write_fault_inject_hook` accompanies it as the test seam that makes those arms
  reachable at all (a host kernel emits none of those errnos here); it is null in production,
  exactly like its neighbour `probe_fail_hook`.

- **`transport_can_config_t::rx_backend` and `kCanMaxGroupSlices` (#910/#911).**
  `rx_backend` (a `tr::mem::mem_backend_t*`, default `nullptr` = the process heap) is the
  byte seam an inbound CAN data slice is copied into before it enters the reassembly
  buffer — the companion to `reasm_mr`, which bounds the reassembly *structure* while this
  bounds the slice *bytes*. It is also the second, defaulted parameter of
  `can_transport_factory`, for the reason `reasm_mr` is: a backend is a pointer, not a wire
  value, so it cannot ride the config TLV and is injected at registration instead. A
  bounded backend (`mem::pool_t`) makes ingress exhaustion a by-value refusal on the RX
  thread rather than a reach into the global heap. `kCanMaxGroupSlices` is the largest
  address-shift group a node can place, DERIVED from the CAN-ID field widths
  (`can::kEndpointMax` minus the reserved control slot), not chosen.
  `can_reassembly_t::discard(key)` joins `erase` as its counted twin: `erase` is the
  post-delivery release (nothing lost, nothing counted), `discard` is the caller-side
  abandon of a group that will never complete, and it ticks `dropped_groups`. No wire
  change.

### Changed

- **An undefined FWD opcode now answers an addressed `ERROR` instead of being dropped (#904).**
  `kFwdOpcodeMask` admits `0x00`–`0x3F` and RFC-0004 §B defines four values, so opcodes 4–63
  fell through `apply_op`'s caseless switch and left by value — which `fwd_router_t` turns into
  a silent drop. Every other "your frame says something illegal" verdict (bad selector,
  malformed path, unknown vertex) already answered an addressed `ERROR`; only this one answered
  nothing, and nothing is the single reply an origin cannot act on, being indistinguishable from
  a dead link. A terminus with a captured return route now replies
  `ERROR{tr::schema::type_mismatch}` (`0x0030`) — the verdict
  `docs/reference/01-data-format.md` already prescribes for an unimplemented core-range type
  code one level up. **No new status code and no wire surface added**; behaviour-visible to a
  peer that was previously timing out. Flag bits 7–6 are unaffected: RFC-0024 §9.3 masking still
  degrades an unrecognised flag to the plain opcode, so `0x80 | READ` remains a `READ`. The
  reject sits at the terminus, not the forwarder — an intermediate hop routes on `dst` and stays
  opcode-agnostic.

- **`OWNER@` is withdrawn as a special subject (#1033).** Docs and comments only — no API, ABI,
  wire or behaviour change, and no conformance vector moves. `EVERYONE@` is now the one special
  subject everywhere. `OWNER@` was published as special by ADR-0020, reference-05 §`0x0A` and
  `CONTEXT.md`, but no evaluator ever special-cased it: `ace_applies` branches on exactly one
  string. So an operator writing `{subject: "OWNER@", access_mask: WRITE_ACL}` got an ACE that
  matched nobody — and because *any* present ACE closes an otherwise-open vertex, that write
  **locked** the vertex it was meant to delegate. The name was also impersonable, being an
  ordinary token a pass-through resolver could mint. Withdrawing removes both at once: with no
  document telling an operator to write that ACE, an impersonated `OWNER@` has nothing to match.
  Real owner semantics need a per-vertex owner identity the graph does not hold and would change
  how a *stored* ACE evaluates — an amendment, not this. `WRITE_OWNER` stays declared in the mask.

- **`[[nodiscard]]` on the fallible control-plane returns (#892).** `fwd_router_t::add_child`,
  `child_registry_t::add` and `graph_t::retire` now carry the attribute, as do six private
  `graph.hpp` `result_t` helpers. SOURCE-BREAKING only for a caller that discards one of these
  results: the fix is `(void)` and a note saying why, and no ABI, signature or behaviour
  changes.

  Two of the three had a doc block that explicitly **declined** the attribute, and both stated
  reasons turned out to be arguments *for* it. `add_child`'s said "every existing call site
  registers a name it composed itself, so it stays correct ignoring it" — true of the
  unaddressable-name half of the return and false of the other half, since
  `child_registry_t::add` also returns false when the table could not grow, which no composed
  name rules out. That is precisely what `make_connection` discarded when it minted a
  connection published UP and resolvable by no `dst` (#930).

  `result_t` itself **cannot** carry a type-level `[[nodiscard]]` — it is an alias template and
  C++ gives the attribute no such target — so the sweep is per-function, and `retire` was the
  only public fallible signature still missing it.

  In-tree call sites: 217 warned. 214 are tests that deliberately ignore a control-plane
  failure and now say so with `(void)`; the three that are not tests
  (`core/examples/two_node_fwd.cpp` ×2, `core/tests/fwd_node_server.cpp`) got a real check,
  because sample code that ignores a registration failure teaches the bug.

- **`view::view_can_frames_t` no longer stores its window table — `frames()` is replaced by
  `frame(i)` (#1110).** BREAKING for any caller of `frames()`: the accessor returned
  `const std::vector<view_t>&` and there is no longer a vector to return. `frame_count()`,
  `mode()`, `to_rope()` and `split()` are unchanged in name and meaning; `split()` is now
  `noexcept`.

  The window table was **derivable all along**: window `i` sits at `i * step` and runs to
  `min(step, total - i * step)`, so it is a pure function of the payload length and the mode.
  Storing it bought nothing and cost a `std::vector<view_t>` grown with a **THROWING**
  `push_back`, on a frame count that scales with a payload size the *sending peer* chooses —
  which on the `-fno-exceptions` MCU profile is `abort()`, not a dropped frame.

  **Why not the bounded-growth fix the issue asked for.** The established answer for exactly
  this shape is `net::iov_table_t`: an inline array overflowing into a `mem::block_source_t`
  whose exhaustion returns `nullptr` so the caller drops the frame. It cannot be used here —
  `mem::block_array_t` static-asserts a trivially copyable, trivially destructible element and
  `view_t` carries an intrusive refcounted `segment_ptr_t`. That dead end is the useful signal:
  machinery to make the residual affordable was the wrong half of the problem. With nothing
  stored there is no allocation to bound, no exhaustion path to signal, and `split` cannot fail.

  **Measured** (AMD EPYC 9115, fixed 2.6 GHz, pinned, 30 samples/arm trimmed, 3 rotations;
  A/A null +0.02% / +0.08% / +0.09%, so every figure below clears its null by two orders of
  magnitude):

  | payload | frames | allocations (was -> now) | split + full iteration |
  | ---: | ---: | ---: | ---: |
  | 24 B | 3 | 3 -> **0** | 50.97 -> 39.32 ns (**-22.9%**) |
  | 512 B | 64 | 7 -> **0** | 749.0 -> 638.6 ns (**-14.7%**) |
  | 4096 B | 512 | 10 -> **0** | 5795.2 -> 5044.4 ns (**-13.0%**) |

  The allocation count was `ceil(log2(frames)) + 1` — unbounded in the payload. The saving
  prices out: at 64 frames, 110.4 ns is ~287 cycles for 7 eliminated malloc/free pairs (~41
  cycles each); at 512 frames the remainder is the 511 element moves the reallocations did.

  **Footprint is neutral**: `transport_can.cpp.o` `.text` 26,695 -> 26,693 B at `-Os`.
  `send_impl` grows +60 B (the index arithmetic inlines into the emit loop) and the dropped
  `std::vector<view_t>` destructor instantiation (-132 B) more than pays for it.

  This closes ONE of the two allocating steps a CAN send owns; `view::over_bytes` still takes
  the owning payload block and still soft-fails to a drop. The end-to-end `send` gain is
  therefore smaller than the table above, and was not separately measured.


- **`config_t::kMaxVertexBytes64` 120 -> 96 and `kMaxVertexBytes32` 80 -> 72 — the RAM-diet
  bounds become RATCHETS pinned to the measured size (#361 §8).** Public constants, so the
  values are part of the API surface; nothing else moves and no runtime behaviour changes.
  `sizeof(vertex_t)` measured **96 B on 64-bit** and **72 B on rv32** (`-Os -fno-exceptions
  -fno-rtti`, `rv32imac_zicsr_zifencei`/`ilp32`), identical across all three configuration
  legs (`acl_full` OFF/ON, both `lkv_slot_t` bindings), so no supported build loses slack.

  The old numbers were ceilings held *above* the measurement, and a ceiling cannot express
  "keep this lean": both 112 B and 96 B satisfied the 120 B bound, so the 16 B the diet won
  after #380 §1 were invisible to every build and free for anyone to spend again. The 32-bit
  arm had drifted further — its own comment claimed rv32 "sits exactly on 80 with zero
  headroom" while the struct had already shrunk to 72, an assertion that stayed wrong because
  the `static_assert` beside it still passed. Pinning to the measurement keeps every reclaimed
  byte by construction and makes the prose re-derivable rather than remembered.

  The cost is one number to lower in whichever commit shrinks the struct; that is now stated
  in both `@brief` blocks and in both `static_assert` messages. Verified by ablation: adding
  one `std::uint64_t` member to `vertex_t` fails the build on the 64-bit assert, with the
  intended message.

- **`tr::graph::subscription_t` is OPAQUE — it no longer hands out the producer `vertex_t*`
  (#867).** The handle was a `struct` with two public members, `vertex_t* vertex` and
  `std::size_t slot`, so `sub.vertex->store(...)` and `sub.vertex->mark_unregistered()`
  compiled for any API user (`fill`, `refresh_registered_child` and `add_child` sit in the same
  public section of `vertex.hpp`). Those are lock-contract mutators — valid only under the
  graph's map/stripe locks, and not ACL-gated — so the handle was a documented-as-opaque door
  straight past the discipline `graph_t` exists to enforce.
  Aggregate initialization also let a caller FORGE `{any_pointer, any_index}` and feed it to
  `unsubscribe()`. It is now a `class` shaped exactly like `vertex_handle_t` (ADR-0056): both
  members private, `graph_t` the sole `friend` — the only code that can build one and the only
  code that can read the pair back. **Public surface kept:** default construction (still the
  `NOT_FOUND` no-op handle), copy/pass-by-value (`static_assert`ed trivially copyable, so
  privatizing costs no wrapper), and a new `operator==` — two handles compare equal iff they
  name the same slot on the same producer, which is how a caller now observes RFC-0009 §D.2
  slot reuse. **Public surface removed:** `.vertex` and `.slot`, and aggregate/2-arg
  construction. A caller that read either member (both in-tree readers were tests asserting
  slot reuse) migrates to `==`; there is no accessor to migrate to, by design. Doc-only
  entities and generated docs move with it (`doxygenstruct` → `doxygenclass`). Zero runtime
  cost: `graph.cpp.o`'s `.text` is byte-identical across the change.

- **BEHAVIOUR: `bus_link_t`'s peer-named wiring calls are REFUSED on a link that is not
  `peer_named()`, and a peer-named link no longer downgrades to flat delivery (#889).**
  `set_peer_receiver`, `set_peer_rope_receiver` and `set_peer_down_notifier` now return
  without installing when the link reports `peer_named() == false`. `bus_link_t` is a PUBLIC
  base, so those setters were reachable on a FLAT tcp/ws listener by an explicit upcast past
  the null `bus()` — and landing one silently flipped the server into peer-named delivery
  that the `bus() == nullptr` contract said did not exist. The refusal lives in `bus_link_t`
  itself, not in a derived shadow, so the upcast cannot dodge it. The mirror change: the
  tcp/ws servers' per-frame tier select now reads the constructed mode, so a **peer-named**
  server with only a flat `transport_t` receiver wired DROPS its inbound frames instead of
  delivering them untagged — an untagged frame off a many-peer link grows a return route that
  names the LINK, and a bus mount's own name is not a routable next-hop (RFC-0020 /
  ADR-0073 §3): its `send()` BROADCASTS, so the reply would go to every peer. In-tree nothing
  changes: `fwd_router_t::add_child` installs the peer receiver strictly inside
  `if (link.bus())`, so the two conditions already coincided everywhere the router wires.

- **The label control plane emits ADVERTISE and HANDLE_NACK by scatter-gather, not by
  building a frame (#885).** Four sites — `fwd_router_t::advertise` (the producer door),
  `on_advertise`'s forwarding-hop re-advertise, `on_compact`'s stale-label NACK and
  `on_nack`'s re-advertise — reached for the THROWING
  `encode_advertise` / `encode_handle_nack`. Three of them run on a transport receive thread
  and are entirely peer-provoked, so on the `-fno-exceptions` profile a peer could drive the
  node into `abort()` by exhausting the heap; which policy applied was decided by which
  spelling the author happened to reach for, since the same plane's COMPACT egress had
  already been zero-allocation since #862. **No frame changes on the wire** — the head
  arithmetic and the label child come from the same `label_tlv` / LL-widening loci the
  builders use, pinned across the u16→u32 widening boundary by `compact_cache_test` driving
  the real router doors. Public signatures are unchanged; the emitters are internal to
  `core/src/fwd_router.cpp`. What this does NOT close, and what #603 still owns: the label
  TABLES (`ensure_egress`, `bind_ingress*`) and `on_advertise`'s route deep-copy and
  `wire::encode` re-encode still allocate through throwing paths, so `on_advertise` remains
  a peer-reachable abort under `-fno-exceptions` for reasons this change does not touch.
- **`net::route_handle_t::release_egress(out_link, label, route)` — hand back a label taken
  from `ensure_egress` that never went on the wire (#833).** The unwind a refused forwarding
  bind needs: the egress entry is erased and, when the label is still the allocator's most
  recent, `next_label` walks back so the 16-bit space is returned too. It erases **only a
  MINT**, which is what makes it safe now that an egress entry is SHARED across every ingress
  flow with an identical stripped route (#913): an entry carries "the mint is still the only
  take of this label", set by `ensure_egress` when it creates the entry and cleared by the
  first reuse, and this call erases nothing once that is false. So an established flow — whose
  take was a reuse — is never unwound by a newcomer's refusal, and neither is an entry a
  second advertise took between this caller's mint and its refusal. A release for a link with
  no tables, a label that is not there, or a route the entry no longer holds is a no-op, and a
  release never CREATES a link shell. No wire surface moves: a refused bind advertises
  nothing, so a released label is one no peer has ever seen.

- **BREAKING: `net::child_registry_t::child_t` publishes its link and its SHAPE as ONE atomic
  word; the `link` and `multi_peer` data members are replaced by `egress()` / `link()`
  (#882).** The two were separate atomics — `add`'s rebind stored the shape, then the link —
  and the forward mount descent read them in the opposite order. A reconnect rebind that
  FLIPS a name's shape could therefore hand a forward a stale point-to-point shape paired
  with a fresh **bus** link, and the descent returned that link as a directed egress: its
  `send()` fans out to every open peer, which is the one-request/N-replies misroute (#409)
  the descent's own rejected-hit branch exists to prevent. `bound_egress` had the same shape.
  Reading the link first was measured **insufficient** — a second rebind landing between the
  two loads reproduces the same pairing — so the shape bit now lives in the link pointer's
  spare low bit (`child_registry_t::kBusShapeBit`) and the invalid pairing cannot be spelled.
  Migration: `c.link.load(order)` → `c.link()`; `c.multi_peer.load(order)` → shared with the
  link via `const auto eg = c.egress();` then `eg.link` / `eg.multi_peer`. `live()` is
  unchanged, `sizeof(child_t)` is unchanged at 80 bytes, and the forward path takes one
  acquire load where it took two. A tombstone now clears the pointer and KEEPS the shape bit,
  so a dead bus mount still rejects a residual segment instead of falling through to the
  local terminus (ADR-0073 §3). Recorded as ADR-0063 erratum 6.
- **`tr::net::slot_server_t` (`libtracer/posix_endpoint.hpp`) — the multi-peer slot/poll
  machinery is now ONE base class, and `transport_tcp_server` / `transport_ws_server` derive
  from it (#871).** Both servers used to restate the whole connection layer line-for-line
  (~230 lines, with byte-identical `run()` bodies): the slot struct and its threading rule,
  the bind/listen/getsockname bring-up, the free-slot-or-grow accept with its `max_peers`
  refusal and `p<slot>` naming, the poll loop, the two-phase `teardown_slot`, the
  `bus_link_t` query trio, the destructor slot sweep and the broadcast's
  pristine-iovec-copy-per-peer fan-out. All of that now lives once, in `slot_server_t`
  (the tier above `stream_endpoint_t`, the shape `msquic_endpoint_t` already uses for
  quic + webtransport), parameterised by two variance points — a per-accept setup/handshake
  hook and a per-readable-chunk framing hook. **No behaviour change on either wire**, and the
  ingress/egress surface of both servers is unchanged.

  **Source-compatible for callers**, but the class hierarchy is public API: the servers were
  `public transport_t, public bus_link_t, private stream_endpoint_t` and are now
  `public slot_server_t`, which is `public transport_t, public bus_link_t, protected
  stream_endpoint_t`. Every existing conversion (`transport_t*`, `bus_link_t*`, the
  `dynamic_cast` back to the concrete server) still compiles and still resolves; a
  `sizeof(transport_tcp_server)` or a member-offset assumption does not, since the shared
  members moved into the base. `ok()`, `local_port()`, `bus()`, `enumerate_peers()`,
  `peer_link()` and `close_peer()` are inherited rather than redeclared — same names, same
  signatures, same semantics, now with one implementation instead of two. The per-server
  `dropped_rx()` / `malformed_rx()` accessors, `transport_ws_server::effective_max_frame()`
  and both `kMaxFrame` constants stay where they were: they belong to the framing, which is
  what each server still owns.

- **A refused bus-NAME hop's error reply now carries TRAILER-LESS route bytes, like every
  other addressed error this library emits (#887).** `fwd_router_t`'s rejection built its
  `FWD{REPLY, kind=ERROR, STATUS{ERROR{tr::path::invalid}}}` with a hand-rolled encoder that
  re-serialized the request's two `PATH` nodes through `wire::encode` — which REBUILDS a
  trailer when the node carries one. The terminus resolver's error reply, from the same
  logical inputs, copies its routes trailer-sliced (ADR-0041 §4). A peer that timestamped or
  CRC'd its `src` therefore got those trailer bytes echoed back inside the reply's address
  from one path and not the other. Both paths now go through one assembler, so a refused hop
  answers with a route byte-identical to the terminus's: the trailer bytes are gone and the
  opt byte's TS/CR/CW/TF bits are clear. **Every frame this library emits is byte-identical to
  before**, because nothing here sets CW or TF on a route. A route that carries no trailer
  bytes but *does* set CW (`0x04`) or TF (`0x02`) is the one shape that changes: the retired
  encoder echoed those bits back, and the shared assembler clears them along with TS/CR, so
  such a reply's opt byte differs (measured: `06 44 …` before, `06 40 …` after, same 14-byte
  route). That is the intended correction — the reply's address must describe the bytes it
  actually carries — but it is a wire-visible difference and a conformance reader should not
  be told the trailer-less case is universally unchanged. No
  header signature changed; `assemble_reply` / `assemble_error_reply` live in `core/src`, not
  in `include/libtracer/`. The rejection reply's head segment is also now drawn from the
  router's injected `egress` backend (#795, ADR-0074) instead of the global heap, so a bounded
  node bounds this reply too — the same seam the terminus reply head already used. This
  does **not** make the rejection path nothrow: the owning `wire::decode` that opens it still
  allocates through a throwing `std::vector` (#885 owns the allocation policy).

- **The `webtransport` factory refuses a DIAL `path` that is not origin-form (#1039).** A
  config whose `path` key is non-empty and does not begin with `/` — `path = "tracer"` — used
  to construct a dialer and emit that string as the extended CONNECT `:path`; it now answers
  `graph::status_t::TYPE_MISMATCH` from `net::webtransport_transport_factory`'s DIAL branch,
  beside the existing empty-`addr` / zero-`port` preconditions, so no socket or TLS work
  happens. An `https` request's `:path` is non-empty and, in origin-form, `/`-prefixed (RFC
  9114 §4.3.1 / RFC 9113 §8.3.1), so such a value could only ever draw a `400` from a
  conformant server — which this side reports as a failed session, indistinguishable from a
  rejected certificate. Absent and empty still normalise to `/`, a `/`-prefixed value is
  passed through unchanged, and nothing beyond the leading `/` is judged (no percent-encoding,
  control-character or length rules). The `webtransport_transport_t` constructors, the CONNECT
  field-section encoder and the LISTEN-side accept arm are untouched — a direct
  `webtransport_transport_t(host, port, "tracer", …)` still dials as before, and this
  library's listener still serves every resource it is asked for.

- **`view::rope_t::try_reserve` keeps only its no-op arm in the inlinable body; the spilling
  arm moved to an out-of-line private member (#1065).** Signature, return values and
  observable effects are unchanged — the spilling arm is the previous body verbatim, and
  `try_reserve` now filters out only the inputs for which that body's `max_size` guard cannot
  fire. What changes is code shape: on `v0.8.0` gcc inlined the whole check into
  `graph_t::dispatch_edge_target`'s nothrow delivery clone, and on `main` it does not, so
  every path-target delivery paid a real `call` for a test that folds to one compare at a
  fresh 1-link rope. With the arms split, the no-op test inlines again (`nm -S`
  `dispatch_edge_target`: 0x19f → 0x2df, and the `call rope_t::try_reserve` is gone). Callers
  that actually reserve now pay one extra `call` on the arm that allocates.

- **`net::udp_transport_t` honours the universal `:settings max_frame` key (#926).** The
  constructor takes a new `max_frame` parameter **between `backend` and `recv_stack`** — a
  source-breaking change for any caller that passed `recv_stack` positionally as the fifth
  argument (in this tree, `bench/bench_conn_ram.cpp` was the only one). `0` keeps the
  previous behaviour exactly. A non-zero value is the largest datagram the connection
  accepts: a longer one is never delivered, the new `malformed_rx()` counter ticks, and the
  socket serves the next datagram normally — so long as the injected backend can furnish
  `max_frame + 1` bytes, since a segment bounded below that truncates the datagram before
  its length can be judged (#1074); the RX segment is drawn at the cap instead of at
  `kMaxDatagram`, so a tight cap is a RAM lever as well as an admission rule. Two new
  accessors, `malformed_rx()` and `effective_max_frame()`, mirror the names `tcp_transport_t`
  and the `ws` transports already carry. The `udp` factory threads `conn_settings_t::max_frame`
  into both the DIAL and the LISTEN shape, so the key now reaches the socket from a plain
  `/net:children[]` SPEC write — before this it was parsed, readable back from `:settings`,
  and ignored. Unlike the four framed kinds (see #1035), the key can only *tighten* here: a
  UDP payload cannot exceed `kMaxDatagram`, so a larger configured value is inert.

- **`view::rope_t::concat` no longer reserves on the cross-rope path — the self-concat
  guards are charged to the aliasing case alone (#1022).** The `r.concat(r)` safety added in
  #971 (an up-front `try_reserve` plus an indexed re-read of the source each step) was paid
  by *every* call, including the 1–2-link delivery clone on the path-target dispatch leg;
  that cost `inproc-target-handler` +3.5% and `inproc-target-stored` +10.1%. Source and
  destination storage can overlap in exactly one way — `&other == this` — so `concat` now
  branches on that: the aliasing arm keeps both guards verbatim, and the cross-rope arm
  walks the source span once, as it did before #971. The resulting chain is identical in
  both arms; what changes is that a *long* cross-rope `concat` takes the geometric
  `push_back` ladder again unless the caller reserves. Callers that know their final link
  count still call `try_reserve` themselves — the delivery clone and the composed-read reply
  builder already did, and `read_children_folded` now does at its own call site.

- **`ws::decode_frame_checked` fails the connection on a RESERVED opcode (RFC 6455 §5.2), and
  the new `ws::is_defined_opcode(opcode_t)` predicate names the six defined ones (#1060).**
  This changes what a WS peer observes: a frame whose opcode is outside
  `{CONT, TEXT, BINARY, CLOSE, PING, PONG}` was decoded and then silently dropped by both
  transports' `default:` arm; it is now `PROTOCOL_ERROR` off the first header byte, so both
  halves tick `malformed_rx()` and tear the connection down through the path they already
  used for a §5.5 breach. `0x3`–`0x7` are the half that met no OPCODE-SHAPE rule
  before — `is_control_opcode` is `& 0x08`, which sorts them with the DATA frames, so no
  rule a LEGAL-SHAPED one could fail applied to them; the #872 `max_payload` bound did
  still reject an over-cap reserved frame — and one of those
  arriving between two fragments was skipped without disturbing the assembler, so the
  continuations were stitched around it. `TEXT` and `PONG` are unaffected: they are DEFINED
  opcodes, they still decode, and each transport still ignores them. The UNCHECKED
  `ws::decode_frame` is unchanged and still decodes reserved opcodes — it owns no connection
  to fail, and `tests/conformance/ws_diff_fuzz.py` holds it against the TypeScript decoder.

- **`fwd_router_t::advertise` now REUSES the label already bound to an identical route
  instead of minting a fresh one per call (#913).** Both of the router's label-minting sites
  — this producer door and `on_advertise`'s mid-chain forwarding arm — called
  `route_handle_t::alloc_label` + `record_egress` unconditionally, with no reuse scan. Since
  re-advertising *is* the RFC-0004 §E.1 self-heal, a peer drives that path as often as its
  link flaps, and every cycle consumed one more of the link's 16-bit labels and appended one
  more egress entry. Neither is reclaimed individually: only a whole-link `clear_link` gives
  them back, so a reconnect loop walked a long-lived node to label exhaustion (permanent loss
  of compaction) and its egress table to `max_bindings_per_link`. Both sites now go through
  `route_handle_t::ensure_egress`, the primitive `deliver_remote` already used, which finds
  the label for an identical route under the egress table's own lock and mints only for a
  genuinely new route. The bound therefore comes from the route set the peer actually
  advertises, not from a cap on how often it may re-advertise. **Observable change:** repeated
  `advertise(link, route)` calls for the same route return the SAME label rather than
  successive ones; a new route still mints. The ADVERTISE frame still goes out on every call,
  so no peer sees a behaviour change and the wire is untouched. Minting and recording in one
  critical section also retires the old pair's split outcome — a label minted, then burned for
  nothing when the record was refused — and, because the reuse scan runs ahead of the table
  bound, a re-advertise of an ESTABLISHED flow now survives a full egress table.
  `core/tests/fwd_readvertise_reuse_test.cpp` counts the state: 51 identical re-advertise
  cycles left 51 distinct labels and 51 egress entries at every node of a two-hop chain, and
  now leave 1.

- **A vertex stores its `:acl` as ACEs and NOTHING else: `vertex_t::set_acl` takes only the
  parsed list, `vertex_t::acl_bytes` is REMOVED, and `vertex_t::with_acl` replaces it (#907).**
  The vertex used to keep the written TLV bytes *beside* the parsed ACEs, and `:acl` reads
  served those bytes verbatim while the gates walked the list — two artifacts that could
  describe different policies. They did: an outer `ACL` TLV whose `opt.PL` bit was clear
  carried its whole ACE collection as opaque **payload**, so it decoded with zero children,
  parsed as an **empty** ACE list, and was stored — clearing enforcement — while a read of
  `:acl` still returned the payload. An auditor saw ACEs present, which under the
  any-present-ACE-closes rule means *closed*, on a vertex that had just been thrown open.
  Two changes close it, and only the second is general:
  - The `:acl` write branch now requires a **structured** outer ACL; a primitive one is
    `TYPE_MISMATCH`, per the same rule #906 applied inside an ACE — a shape the builder never
    emits is refused, because leniency in an ACL widens a grant rather than losing a field.
    An **empty container** (`opt.PL=1`, zero children) remains the sanctioned clear.
  - `graph_t::read_acl` **re-encodes** the stored ACEs through `encode_acl`, so read-back is
    canonical by construction and there is no second copy left to disagree with the list
    `acl_allows` evaluates — for this shape or any future one. A read therefore returns the
    canonical spelling whichever accepted spelling was written (the two-byte `access_mask` of
    the `acl/acl-aces` vector comes back as four). Same cost class as the copy it replaces,
    on a control-plane-rare path.

  `vertex_ext_t::acl` (the byte copy) is gone, replaced by an `acl_present` bit that lands in
  existing padding: an ACL written **empty** still reads back as an empty container, distinct
  from the `NOT_FOUND` of a vertex that never had one. `with_acl(f)` hands `f` that bit and
  the ACE list together under one hold, since a clear landing between two accessors would
  otherwise be served as an ACL that no longer exists.

- **`vertex_ext_t::acl_cache_dirty` is REMOVED; ACL-cache validity is now the parity of
  `vertex_ext_t::acl_gen` (#880, [ADR-0078](../docs/adr/0078-acl-cache-coherence-is-a-published-generation-stamp-not-a-dirty-flag.md)).**
  The effective-ACE merge was guarded by a `{acl_gen, acl_cache_dirty}` pair: invalidators
  bumped the counter and stored the boolean **lock-free**, while the rebuilder cleared that
  same boolean under the stripe lock. A mark landing between the rebuilder's generation
  recheck and its clear was therefore **overwritten** — the cache stayed flagged clean over
  a pre-write ancestor chain, and every later `acl_allows` on that vertex evaluated the
  stale merge until the next `:acl` mutation anywhere in the chain. On the authorization
  path that is a revoked policy that keeps being enforced, in whichever direction the stale
  merge happens to point. Validity is now derived from the counter alone: `acl_gen` **odd**
  means the merge is stale, **even** means `eff_aces` is the merge published for exactly
  that value. Every invalidator advances it to the next odd value with one lock-free CAS,
  and the rebuilder publishes with `compare_exchange_strong(snapshot, snapshot + 1)` — so
  the recheck and the publish are the SAME atomic operation and there is no second store to
  lose. `acl_gen` starts at `1` (was `0`), a never-built cache being stale. The evaluation
  fast path stays at ONE atomic load plus a parity test, which is what the removed boolean
  cost — a separate stamp word measured ~1 % slower on the `acl-inherit-d4` gate bench and
  was rejected for it (ADR-0078 Erratum 1); the shipped form measures ~1 % *faster* than
  the pre-fix baseline, and `vertex_ext_t` loses 4 bytes. `vertex_t`'s verbs (`set_acl`,
  `mark_acl_cache_dirty`, `with_effective_aces`) keep their names and signatures; the
  removed `vertex_ext_t` field is the only source-visible change. The new
  `invalidate_acl_cache` helper that carries the counter advance is **private** — the
  adversarial pass caught it landing in `vertex_t`'s public section, which would have made
  that sentence false; nothing outside `vertex_t` calls it, and the build confirms it.
  Regression:
  `core/tests/acl_cache_race_test.cpp`, an ancestor `:acl` rewriter racing a descendant's
  gated evaluation.

- **SECURITY — a SPEC-created `quic` / `webtransport` dialer now VERIFIES the server
  certificate, and two new DIAL-side config keys say how (#918).** Every connection built
  through the `:children[]` SPEC path — `quic_transport_factory` and
  `webtransport_transport_factory`, i.e. every config-created dialer there is — hardcoded
  `insecure_no_verify = true` and passed an empty CA bundle, so the handshake accepted **any**
  server certificate, a MITM's included. The dial side already supported real verification
  (`quic_dial_tls_t` / `webtransport_dial_tls_t` both default secure, and the msquic
  credential honours both `ca_file` and the flag); a hand-constructed transport could reach it,
  the factory could not, and no config key existed to ask for it. Two things change:
  - **The default is verification.** Both factories now dial with the trust struct's declared
    defaults, so with no trust key present the handshake validates against the **system trust
    store** and a certificate that does not chain to it is refused — creation answers
    `TRANSPORT_DOWN`, the did-not-come-up status (this bullet said `NOT_FOUND` when #918
    landed; #929, later in this same unreleased cycle, gave the condition its own member).
    (Ruled over the issue's refuse-by-omission proposal: msquic with neither the flag nor a
    CA file performs default platform validation, which is the standard TLS-client convention
    and costs nothing for the dial-a-publicly-certified-endpoint case.)
  - **Two new kind-PRIVATE config keys, identical in both kinds**: `ca` (NAME, a PEM CA-bundle
    path) verifies against that bundle instead of the system store — the way to reach a
    self-signed or privately-issued peer while still authenticating it; and `insecure` (VALUE
    u8, default 0) set to `1` skips validation entirely, DEV ONLY and deliberately explicit.
    Both are read through `net::config_reader_t` (the pair-consuming #927 walk), and both
    factories now parse the config **before** the role split — the DIAL branch used to return
    before `parse_quic_config` / `parse_wt_config` ever ran, which is why the dial side had no
    reachable keys at all. `conn_settings_t` is untouched (ADR-0043 §5 leanness).

  **This is a behaviour break for anything that SPEC-dialed a self-signed peer** — the
  in-tree `quic_test` / `webtransport_test` e2e vectors did, and now pass `ca = <the dev
  cert>`; a dev or interop harness doing the same must add `ca` or `insecure = 1`. The
  breakage is the fix: a dialer that silently skipped validation because the test suite found
  it convenient is the defect. Hand-constructed transports (`quic_transport_t(host, port,
  tls)`) are unaffected — that constructor always took an explicit trust struct.
- **`graph::parse_acl` rejects the non-canonical width, pairing and key shapes that used to
  read leniently (#906).** Not *every* shape the builder never emits — a two-byte
  `access_mask` and a non-canonical key ordering are both unemitted and both still parse, on
  purpose. The `:acl` write gate read its fields leniently, and on a security surface
  leniency does not lose a field — it changes what the document grants. Four arms are closed, each with its
  own rejection vector in `core/tests/security_acl_test.cpp`:
  - **Width-tolerant numeric reads inverted a decision.** `detail::load_le` reads the low
    `min(size, sizeof(T))` bytes, so a `type` sent big-endian as `u16` `0x0001` (DENY)
    read as its low byte `0x00` — **ALLOW** — and passed the `t > 1` gate, while a `u64`
    `access_mask` was truncated to `u32` with its high bytes dropped and `has_mask` still
    set. A numeric field's payload must now be non-empty and no **wider** than the field
    (`type`/`flags` u8, `access_mask` u32, `expires_ns` u64); anything wider is
    `TYPE_MISMATCH`. A **narrower** payload is still accepted — little-endian
    zero-extension is exact, and it is the canonical spelling: reference/05 §`0x0A`
    declares `access_mask` as `u16` and the `acl/acl-aces` conformance vector (and the
    Rust core's builder) emit two bytes where `encode_acl` emits four.
  - **A known key carrying the wrong value TLV type was silently skipped**, so an
    `expires_ns` paired with a non-`VALUE` child left `expires_ns = 0` and a time-limited
    grant became permanent. It is now `TYPE_MISMATCH`.
  - **Unknown keys were ignored**, dropping whatever restriction a newer writer meant to
    add. They are now `TYPE_MISMATCH` — the deliberate OPPOSITE of `net::config_reader_t`
    (#927), which skips them: config is where a newer peer legitimately sends more than
    the receiver understands, an ACL is not.
  - **The field scan visited every offset**, so a `NAME`-typed value (the legal
    `OWNER@`/`EVERYONE@` subject spelling) was re-read as the next key and bound the
    *following* key's name as the subject. The walk is now **pair-consuming**, the
    mechanics of `config_reader_t`: a non-`NAME` in a key slot, an odd child count (a
    trailing key with no value), and a repeated key within one ACE are all
    `TYPE_MISMATCH`.

  Not a wire change: `encode_acl`'s output and the published `acl/acl-aces` vector both
  still parse. Callers that hand-built a non-canonical `:acl` blob now get `TYPE_MISMATCH`
  at write time instead of a grant that differs from what they wrote.

- **BREAKING — `subject_resolver_t` gains a DENY channel; an unresolvable caller is no
  longer trusted (#905).** The type in `graph.hpp` changes from
  `std::function<std::optional<subject_token_t>(std::string_view)>` to
  `std::function<std::expected<subject_token_t, wire::err_t>(std::string_view)>`. The
  error arm means **deny**: the operation fails `status_t::PERMISSION_DENIED`
  (`tr::access::denied`, 0x0050 on the wire).

  Before this, the resolver had exactly one non-token answer — `nullopt` — and the graph
  read it as *fully trusted*, skipping every ACE check. The natural reading of that value
  ("I cannot name this caller") therefore granted **every** right on the vertex, including
  `WRITE_ACL` and `CREATE`, at every gate: READ, WRITE, SUBSCRIBE, CREATE, WRITE_ACL,
  READ_ACL, and remote-edge fan-in delivery. A resolver bug, a revoked peer, or an unknown
  remote identity bypassed all ACLs on protected vertices. There was no way for a resolver
  to say *deny*.

  **The trusted channel moved out of the resolver.** `acl_allows` now settles the EMPTY
  caller context — the local-API convention — as trusted **before** invoking the resolver,
  so the resolver is never called with an empty caller and a remote op (which always
  carries its inbound link NAME) cannot reach the trusted arm.

  *Migration:* a resolver of the form
  `if (caller.empty()) return std::nullopt; return token;` becomes
  `return token;` — the empty case is now handled by the graph. Any *other* former
  `nullopt` return was silently granting everything and should become
  `return std::unexpected(wire::err_t::ACCESS_DENIED);`. The signature change is
  deliberately recompile-visible: keeping `std::optional` and inverting `nullopt`'s meaning
  would have flipped the semantics of every existing resolver in silence.

  No change to the enforcement-disabled path: the `!subject_resolver_` early-out remains
  the only check when no resolver is installed.

### Removed

- **`tr::net::try_encode_advertise` / `tr::net::try_encode_compact`
  (`libtracer/route_handle.hpp`) — deleted (#885).** They existed to make a per-frame
  allocation on the label plane *refusable* rather than fatal. That allocation no longer
  exists: since this change every ADVERTISE, COMPACT and HANDLE_NACK the router puts on a
  link is written as a 12-byte head on the stack with the route or payload referenced, so
  there is nothing left to refuse and machinery that made the residual affordable outlives
  the residual. Their two production call sites (`fwd_router_t::deliver_remote`'s
  auto-promote leg) now emit through the same gather locus the forwarding hop already used.
  A caller that genuinely wants a frame as a VALUE keeps
  `encode_advertise` / `encode_compact` / `encode_handle_nack`, which are unchanged in
  signature and in the bytes they produce and are now documented as builders for tests,
  tooling and conformance vectors rather than for an egress path.

### Fixed

- **WebTransport: a peer-opened stream is reclaimed when it finishes (#1163).** `impl_t::ctxs`
  had **no `erase` anywhere** in the TU: the only frees were two wholesale harvests (peer
  replacement, endpoint teardown), so every stream a peer opened and closed leaked its
  `stream_ctx_t`, its accumulator buffer and its unreleased msquic handle for the life of the
  *session* — and the peer chooses how many that is. `PeerBidiStreamCount`/`PeerUnidiStreamCount`
  do not bound it: they cap how many streams may be open **at once**, not how many may be opened
  over a session's life, so open/close cycling grows the list as fast as RTT allows. The refuse
  path made it worse, not better — the cheapest thing a peer could do was also a leak.

  `stream_cb` now handles `QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE`, the one point at which msquic
  guarantees no further callback for the stream. Exactly one side frees: whichever of the
  shutdown and a harvest reaches `conn_m` first takes the ctx, and the loser sees that decision
  through the existing `harvested` flag. Because a harvest releases `conn_m` before calling
  `StreamClose` — which blocks until in-flight callbacks return — there is no deadlock.

  **New public accessor:** `webtransport_transport_t::live_streams()`, the count of stream
  contexts the live session holds. A count that only ever rises is the signature of this bug
  class and a deployment could not see it otherwise, the same reason `dropped_rx()` and
  `malformed_rx()` are public. It is a gauge, not a monotonic counter.

  Measured: 40 open/close cycles hold the count at its baseline of 7 (peak 8). With the
  reclamation ablated the same vector reads **peak 47, after 47** — exactly baseline + one
  entry per stream ever opened. Clean under TSan and ASan/UBSan.

- **A FLAT multi-peer server no longer reports the WHOLE LINK down when one of its several
  sessions closes (#889).** `slot_server_t::teardown_slot` fired the RFC-0009 §D.5 departure
  seam on every session close, and in flat mode that seam is `transport_t::notify_down` —
  which `fwd_router_t::link_down` answers by evicting every subscriber edge and label binding
  registered under the link's NAME. A flat listener admits unbounded concurrent peers by
  default (`max_peers = 0`), so one client's hangup evicted the routing state the peers still
  connected were relying on, silently and with nothing on the wire to explain it. The whole-
  link seam now waits for the LAST open session to depart; a mid-life close notifies nothing
  and the survivors keep routing. Peer-named mode is unchanged — it evicts exactly the
  departed peer (`notify_peer_down(name)`), which is the finer seam and always was. The rule
  lives once, in the slot layer both stream servers share since #871. Admission was NOT
  clamped to one peer instead: a flat server's `send()` broadcast to every open peer is a
  used surface, not an accident.

- **A refused forwarding bind no longer strands the out-label and egress route it had to take
  first (#833).** `on_advertise`'s forwarding arm takes its downstream label before it can bind
  the inbound swap, because the binding names that label. When the bind refuses — a full
  ingress table, or the #827 epoch guard — the hop returns **without advertising**, so what it
  took stayed in the LIVE downstream table with no ingress binding aiming at it and no peer
  that had ever seen it, reclaimable only by that link's next `clear_link`. Per refused route
  that cost one label out of the saturating 16-bit space, the retained route bytes, and — on a
  node with `max_label_bindings_per_link` set — one of the downstream table's bounded slots,
  which is enough to make a later legitimate flow refuse for want of room. The arm now hands
  the take back (`route_handle_t::release_egress`). The established-flow reuse path is
  untouched by construction: only a MINT is reclaimable, and an established flow's take is a
  reuse. Nothing on the wire changes in either direction — the refusal still advertises
  nothing and the upstream's next `COMPACT` still draws the ordinary stale-label
  `HANDLE_NACK`.

- **A connection SPEC now resolves its MODULE before its link, so a `provide_link` staging can
  no longer be picked by leaf NAME alone (#883).** `provide_link` keys its staging
  `<module>/<name>`, but `make_connection` scanned the whole staged map comparing only the
  substring after the last `/`, took the first hit in the map's lexicographic order, and read
  the module half back **out of that hit** — the half was never compared against anything. Two
  consequences, both silent: with `mod-a/x` and `mod-b/x` staged, a SPEC meaning `mod-b`
  mounted at `/net/mod-a/x` wired to `mod-a`'s transport (wrong module *and* wrong link); and
  because the scan ran *before* the `(kind, role) → module` declaration, a SPEC naming a
  `kind` was captured by any staged link sharing its leaf NAME — the kind's factory never ran.
  Creation now resolves the module first (a `kind` names its declared module per ADR-0073 §4;
  a kind-less SPEC takes it from the staged set) and then looks the staging up **directly**,
  by the exact key the map is keyed with.

  **Contract change, three parts.** (1) `kind` is no longer "ignored when a link is staged": a
  staged link takes precedence over construction only **within the module the SPEC resolves
  to**. A SPEC whose `kind` is declared under a different module now builds that kind's socket
  there and leaves the staging untouched — previously the staging captured it. An application
  that relied on a leaf-NAME match across modules must stage under the module its `kind`
  declares (or omit the `kind`, which is the staged-link spelling). (2) A kind-less SPEC whose
  leaf NAME matches **two or more** stagings is refused with `status_t::TYPE_MISMATCH` (wire
  `SCHEMA_TYPE_MISMATCH`, PERMANENT) instead of binding one by map order; the SPEC must carry
  a `kind` whose declared module says which staging it meant. The refusal is total — neither
  staging is consumed. (3) A SPEC carrying a `kind` for which **no module is declared for that
  role** now fails `status_t::SCHEMA_NOT_FOUND`, even when a link is staged under the matching
  leaf NAME — module resolution runs first, so the leaf-NAME scan that used to rescue this shape
  is never reached. This is the one user-visible break that is a hard failure rather than a
  re-route, and it applies to single-module staging too. The migration is to call
  `register_module(<module>, <kind>, <role>)` once; a `kind` used purely to disambiguate needs
  only that declaration and **not** a `register_transport_type` factory, because a staged link
  at the resolved module short-circuits before the factory lookup.

- **`graph_t::evict_link_edges("")` / `vertex_t::evict_link_edges("")` now match nothing and
  return 0, instead of reclaiming local `delivery_compact` edges (#1056).** The predicate keys
  a slot on the link it was **admitted over** — `subscriber_remote_t::link` when the cold half
  carries one, the stored `caller` gate context otherwise (#943) — and did not exclude the
  EMPTY spelling. A local admission passes the empty caller context, so a local edge's
  admitting link is empty too, and an empty parameter compared equal to it. That is reachable
  because a local edge *can* carry a cold half: the shared SUBSCRIBER parse calls
  `ensure_remote()` for the `delivery_compact` opt-in at every door, local ones included
  (a local edge with no settings has no cold half at all and was never affected). The
  consequence was that one `evict_link_edges("")` silently reclaimed every local
  compact-opted-in edge on the node — SUBSCRIBER view, target key and cold block released,
  slot deactivated, RFC-0005 listener bookkeeping unwound to match — and reported it as an
  ordinary eviction count. The entry point returns a count and has **no error channel**, so
  the empty key is a no-op returning 0, not a new status. **No signature change**, and an
  eviction on a real link name is untouched: an empty `admitted_over` could never equal a
  non-empty key, so the guard only short-circuits the case that had no legitimate match. The
  reachable door was the public graph-level API, not a transport: `fwd_router_t::link_down` is
  the only non-test caller of `graph_t::evict_link_edges` in tree, the three non-test
  `notify_peer_down` call sites (`transport_tcp.cpp`, `transport_ws.cpp`, the ESP-IDF
  `httpd_ws_link.cpp`) each guard on a non-empty departed name, and `fwd_router_t::add_child`
  refuses an empty mount name outright (`routable_mount_name`), so the point-to-point notifier
  and `remove_child` cannot carry one either.

- **A FWD frame the router could classify but whose op VALUE it could not read is now
  resolved at the terminus on BOTH cursor tiers, instead of vanishing on the rope one
  (#870).** Router ingress classification was written twice — `on_frame_rope_impl` for the
  scatter-gather tier and `on_frame_impl` for the contiguous one — and the two copies had
  drifted at their tails. The span arm concluded "type byte says FWD ⇒ terminus"; the rope
  arm asked `peek_fwd_op` once more and, on `nullopt`, fell through to the control sink,
  where `peek_control` refuses a FWD and the frame was dropped with no reply and no
  diagnosable drop. Among the frames reaching that tail, the one with an OBSERVABLE reply is a
  bound (`PATH_REF`) `dst` that `peek_fwd_dst_any` accepts carrying an EMPTY op VALUE, which
  the terminus resolver reads as `fwd_op_t::READ` — so a resolvable bound READ was answered
  when it arrived contiguously and disappeared when the identical bytes arrived fragmented.
  That is the observable instance, not the whole set: any FWD with an unreadable op reached
  that tail, including ones whose `dst` the peek REFUSES, and the rope tier's disposition of
  all of them now matches the span arm's. The
  span arm's disposition is the one kept (a FWD-classified frame is data-plane, never
  control), and both tiers now run ONE templated classification driver over the grammar
  `Cursor` seam, parameterised on the four genuinely per-tier actions. The
  ADVERTISE / COMPACT / HANDLE_NACK control switch is likewise one function now, taking the
  make-contiguous seam as its parameter. **No public signature changes** — the new
  `route_fwd_ingress` / `dispatch_control` members are private. The wire-observable change is
  broader than the bound-READ case above: a FWD whose `dst` the peek refuses and whose op is
  empty was silently dropped on the rope tier and now draws the addressed terminus reply
  (measured: 0 of 35 interior splits answered before, 35 of 35 after).

- **`graph_t::set_delivery_mode` concurrent with an `assign` no longer double-delivers, and
  `vertex_t::delivery_mode_` is atomic (#895).** `graph_t::mark_pending` chose which RFC-0008
  sweep set a vertex belonged in by reading `vertex_t::delivery_mode()` with NO lock, then
  rendering the vertex's key (an O(depth) parent walk plus an allocation), and only then
  taking `sweep_mutex_` to insert into `pending_`. `set_delivery_mode` holds that same lock
  across the mode store and both set edits, so a flip to `UNCONDITIONAL` landing inside that
  window ran to completion first and the marker's insert then put the key into `pending_` as
  well — the vertex sat in BOTH sets, and the next covering `propagate` collected it from
  each and **delivered it twice in one sweep**. The same window could leave a now-`EXPLICIT`
  vertex in `pending_`, which an ancestor sweep must never include at all. `mark_pending` now
  re-reads the mode under `sweep_mutex_` before inserting, which makes the two sets mutually
  exclusive by construction; the unlocked read is kept only as the fast path it always was.
  Separately, that unlocked read against `set_delivery_mode`'s store was a **data race** on a
  plain `delivery_mode_t` byte — UB. (An earlier draft called it "the one member of its
  four-byte field group that was not atomic while `own_subs_`, `listeners_above_` and `flags_`
  were"; that is wrong twice over — `role_` and `registered_` are also plain members of that
  group, and `own_subs_` / `listeners_above_` are 4-byte atomics outside it.) The member is now
  `std::atomic<delivery_mode_t>` with relaxed accessors. `vertex_t::delivery_mode()` and
  `vertex_t::set_delivery_mode()` keep their signatures, `sizeof(vertex_t)` is unchanged (the
  atomic is byte-wide, and the `#361` ceilings still hold), and the sweep's delivery semantics
  across `IF_NEWER` / `UNCONDITIONAL` / `EXPLICIT` are unchanged.

- **`transport_tcp_server` publishes an accepted peer's `open`/`fd` under `write_m_`, fd
  first (#891).** The two halves of a slot's lifecycle used different disciplines on the same
  two fields: `teardown_slot` reset them under `write_m_` — so an in-flight send either
  finished against the still-open fd or observed the reset — while `accept_peer` stored them
  with no lock at all, and stored `open = true` *before* the fd. A broadcast holding
  `write_m_` mid-accept could therefore read `open == true` next to `fd == -1` and hand the
  record to `write_all_iov(-1)`, which drops it: the frame reached no peer, silently, and any
  future per-fd state would have been read in the same half-published instant. The publish is
  now one `write_m_` critical section with the fd stored first, so "open ⇒ fd valid" holds for
  every sender. Accept is cold — once per connection, off the delivery path — and the
  disassembly confirms the price: in both `transport_tcp.cpp` and `transport_ws.cpp` the
  functions a peer's traffic runs through carry identical INSTRUCTION STREAMS — both `send`
  overloads, `peer_endpoint_t::send`, `teardown_slot`, `service_peer`, `run`, `peer_link`,
  `close_peer`, `enumerate_peers` and the destructor — and `accept_peer` is the only body whose
  instructions changed. Not byte-identical, and the difference is worth stating precisely: an
  independent rebuild found three of those functions differ in alignment-padding NOPs and the
  intra-function jump offsets that follow from them, because `accept_peer` grew and moved what
  sits after it. No executed instruction changes, which is what carries the claim that
  `acq_rel → relaxed` on the exchange and `release → relaxed` on the stores cost nothing here. `transport_ws_server`
  had the safer order already (it publishes a slot NOT-open and flips `open` past the 101
  under the same lock) and now takes the same lock around its publish, so **one rule covers
  both servers**: `open`/`fd` are mutated only under `write_m_`, `name` only under `peers_m_`
  — the rule [#871](https://github.com/avatarsd-llc/libtracer/issues/871)'s shared slot server
  should lift rather than re-fork. With the lock doing the ordering, both fields drop to
  uniform `relaxed` on every access; the `release`/`acq_rel` they carried before paired only
  with relaxed loads and ordered nothing.

- **A transport that could not come up is no longer reported to a peer as a permanent
  wrong-address (#929).** `make_checked` (the shared `!ok()` check behind the built-in
  udp/tcp/ws factories) and the five hand-rolled `!ok()` sites in `transport_quic.cpp`,
  `transport_webtransport.cpp` and `transport_can.cpp` returned `status_t::NOT_FOUND`, which
  the terminus maps to `tr::path::not_found` (0x0020) — PERMANENT in the RFC-0002 registry,
  *don't retry*. A refused connect, a rejected TLS/WebTransport handshake, a listener that
  could not bind and a CAN interface the kernel would not open are all TRANSIENT, and they
  now answer `status_t::TRANSPORT_DOWN` ⇒ `tr::transport::down` (0x0060). Wire-visible: a
  `SPEC` create over the wire whose link fails now replies with 0x0060 in the ERROR TLV where
  it replied 0x0020 before. The graph address the create named is unaffected — it resolved,
  which is why `NOT_FOUND` was the wrong word for it. **The contract an embedder implements
  moved with it:** `transport_vertex_t::transport_factory_t` — the signature
  `register_transport_type` takes — documented `NOT_FOUND` as the did-not-come-up answer and now
  documents `TRANSPORT_DOWN`, so a factory written outside the library answers as the built-ins
  do; the `quic`, `webtransport` and `can` factory docs are corrected at each site.

- **`graph_t::evict_link_edges` / `vertex_t::evict_link_edges` now reclaim an edge admitted
  through the `:subscribers[N]` field-write door (#943).** They matched a slot on
  `subscriber_remote_t::link` alone. `graph_t::subscribe_wire` — the `SUBSCRIBE` op and the
  wire `:subscribers[]` append — stores that, but `graph_t::field_write`'s `:subscribers[]` /
  `:subscribers[N]` arms store the inbound link **only** as the gate context
  (`subscriber_remote_t::caller`), because such an edge re-dispatches to a *local* target and
  owns no return route to deliver over. The RFC-0009 §D.1 replace arm is reached from the
  wire (the resolver diverts only an *append* bearing a `SUBSCRIBER` to `subscribe_wire`), so
  a remote `FWD WRITE` to `/v:subscribers[N]` produced an edge no link teardown could ever
  match: permanently `active`, permanently counted in `own_subs`, holding its slot against
  `add_edge` reuse, and still writing into its target under a departed session's context —
  boot-lifetime, one per occurrence, and the reason RFC-0009 §D.5's "evicts every subscriber
  edge that named that link" was not true of every such edge. Eviction now matches the link
  an edge was **admitted over**: the delivery link when it carries one, the stored caller
  context otherwise (ADR-0018 defines that context as this node's NAME for the inbound link,
  i.e. the same name space). Edges with no cold half and edges under other links are
  unaffected, and the wire is untouched — this is entirely host-side, exactly as §D.5 says.
  The fix is deliberately *not* an `r.link.assign(caller)` at the admission door:
  `graph_t::dispatch_edge` gates its remote leg on a non-empty link, so that would have added
  a phantom `FWD{WRITE}` per publish carrying an empty return route.

- **A label-compacted (`COMPACT`) delivery is ACL-gated under the inbound link's name, like
  the full-route `FWD{WRITE}` it compacts (#974).** `graph_t::acl_allows` settles the EMPTY
  caller context as fully trusted before it invokes the subject resolver (#905) — that arm is
  the local API call. Both terminus write arms of `fwd_router_t::on_compact` reached the graph
  with the DEFAULT caller, so a peer whose flow was auto-promoted to `COMPACT` (RFC-0004 §E.1)
  wrote an ACL-protected vertex with no ACE evaluated at all, while the same peer's full-route
  `FWD{WRITE}` to the same vertex was denied — two forms of one delivery disagreeing about
  whether a policy applies. Both arms now pass `inbound_name`, which is the same string
  `op_resolver_t` presents as `inbound_link`, so RFC-0004 §F's "the target vertex's `:acl`
  authorizes the actual WRITE at the final hop" holds for either form. **No wire surface
  changes**: a denied `COMPACT` is dropped exactly as an unwritable one always was, and the
  authorization is re-evaluated per frame rather than memoized with the resolution — which is
  [ADR-0062](../docs/adr/0062-resolve-once-label-bindings-hold-resolutions-not-names.md)'s
  own rule, "a binding caches the address, never the authorization", restored rather than
  invented: an ACL written after a flow warmed applies to that flow's very next frame. The private
  `fwd_router_t::deliver_local` now takes its caller as a REQUIRED parameter — an omitted one
  is what inherited full trust here. Enforcement remains opt-in: with no subject resolver
  installed, `acl_allows` returns true on its first line and nothing is gated, whatever the
  caller — the added argument is the whole cost, and `bench_compact_delivery`'s
  `compact-terminus` rows do not move outside the noise its untouched `compact-forward`
  control shows on the same host. Guarded by
  `core/tests/fwd_compact_acl_test.cpp`, which proves the cold (`deliver_local`) and warm
  (memoized-handle) arms separately, each against a positive control.

- **A SPEC-created `ws` DIAL connection no longer drops a message the server pushes on
  connect (#1025).** `transport_ws_client`'s constructor dials, runs the opening handshake
  AND spawns the recv thread before it returns, so nothing the owner does can run first.
  `transport_vertex_t::make_connection` only wires the receiver several steps later
  (register the identity vertex, insert the connection, then `fwd_router_t::add_child`) —
  and for a DIAL link the peer's push is triggered by our own connect, so its first message
  is in flight through that whole window. Decoded before the sink exists, it hit
  `receiver_slot_t`'s empty-slot path and was dropped silently: no `dropped_rx()`, no
  `malformed_rx()`, a healthy connection. This is the door #1020's frame goes out of once
  the handshake stops eating it. The built-in `ws` factory now constructs its DIAL client
  with `defer_recv`, and creation arms the link with `start_receiving()` as its last wiring
  step, so the ordering the base class documents is the ordering that actually happens. A
  directly-constructed `transport_ws_client` keeps the historical one-phase shape unless it
  opts in. Guarded from both ends: `core/tests/ws_transport_test.cpp` has a peer write the
  `101`, a PING and a COMPLETE pushed message in ONE `send` and asserts the deferred client
  answers nothing at all until `start_receiving()`, then delivers the message; and
  `core/tests/transport_vertex_test.cpp` pins that creation arms the link only once its
  receiver is already installed.

- **A `net::fwd_router_t` sink can be installed or cleared while frames flow without
  handing the new callback the old context (#914).** The router's five observer/terminus
  sinks — `on_reply`, `on_inbound`, `on_raw`, `on_compact_delivery`, `on_stale_label` —
  were ten plain non-atomic members. Each setter stored `fn` and then `ctx` with no lock
  or atomics while the frame path read them with check-then-call on the transports'
  receive threads (`on_frame_impl`, `on_frame_rope_impl`, `on_compact`). That is a data
  race by the C++ memory model, and it has an observable failure beyond the formal one: a
  reader whose pointer load lands after the `fn` store and whose context load lands before
  the `ctx` store calls the NEW sink with the PREVIOUS sink's context, which every sink
  then casts. The documented runtime clear ("passing nullptr clears a sink") is the path
  that invites it. The five pairs now live in **`tr::net::sink_slot_t`** (new public header
  `libtracer/sink_slot.hpp`) — the observer-shaped sibling of `receiver_slot_t`, which owns
  the same publish-and-snapshot discipline for the transport delivery seam plus the tier
  select a plain observer has no use for. A slot is three words — a generation counter and
  the pair: it publishes through the counter and reads with plain atomic loads, so the frame
  path takes **no lock and never spins**. A reader that lands inside a publish reports *no
  sink* for that frame rather than waiting, which is also what keeps a single-core RTOS out
  of the unbounded-priority-inversion corner ADR-0063 erratum 1 rejected a spinlock over. An
  unset slot costs ONE load — exactly what the plain member it replaced cost — and
  `fwd_router_t` serializes the five setters against each other with one mutex that no
  reader ever takes. No signature changed: the five setters keep their `(fn, ctx)` shape and
  the sinks keep their fn-pointer types. Two behaviours are worth stating. Installing or
  clearing a sink leaves a window of a few instructions in which the slot reads as empty, so
  a frame landing exactly there is dispatched to neither the old sink nor the new one —
  deliberate, and strictly better than the wrong-context call it replaces. And a clear still
  does not stop a dispatch already in flight, so a context must outlive every possible
  dispatch exactly as it must for `receiver_slot_t`. `core/tests/fwd_sink_race_test.cpp`
  flips a sink between two self-identifying contexts on one thread while another pumps
  frames, and fails if any sink is ever handed the other's context — with the production
  change reverted it failed both of its two scenarios on all 10 runs. Costs `fwd_router_t`
  80 bytes of per-instance state on x86-64 (`sizeof` 440 → 520: five 24-byte slots and one
  mutex in place of ten pointers); the router is a per-node object, not a per-frame or
  per-link one.

- **A `net::transport_ws_client` no longer drops the frames a server pipelines behind its
  `101` (#1020).** `transport_ws_client::handshake` accumulated the HTTP response into a
  buffer of its own until `\r\n\r\n`, validated the `101`, and returned a bare `bool` — so
  everything the same `recv` returned *after* the header block died with that buffer. Those
  bytes are already off the socket, so the recv loop could never read them back: a server
  that pushes state the instant the handshake completes (legal, and what any push-on-connect
  server does) lost its first message with no counter moving and the connection looking
  healthy. Timing-dependent — it needs the `101` and the frame to coalesce into one `recv` —
  so it presented as flakiness rather than a clean failure. The handshake now hands the
  post-header remainder to `serve`, which seeds its receive buffer with it and drains before
  polling, so a complete pipelined frame is decoded even when nothing further arrives. This
  is the DIAL half of a rule the accept half already followed
  (`transport_ws_server::service_peer`'s carry-over). Two adjacent corrections come with it.
  The 16 KiB runaway-response guard now bounds the HEADER scan only: it used to be applied on
  the same pass that completed the header, so a response whose header block plus the bytes
  pipelined behind it crossed 16 KiB was refused as runaway even though its header had ended
  (a latent edge rather than the reported failure — the read chunk is 1 KiB, so reaching it
  needs a header block already near 16 KiB). And the `101` / `Sec-WebSocket-Accept` checks now
  scan the header block rather than the whole buffer, so neither can take a match out of the
  frame bytes behind it. No public signature changed — `handshake` and `serve` are private.
  `core/tests/ws_transport_test.cpp` writes the `101`, a PING, and the first fragment of a
  BINARY message in ONE `send`, and asserts both the PONG and the assembled message; the
  100 ms pause that masked this in `core/tests/ws_rx_bound_test.cpp` is removed.

- **The hazard domain's overflow spin lock no longer shares a cache line with `orphans`
  (#1027).** `detail_hp::registry_t` ended with two unpadded members, so `overflow_lock` landed
  eight bytes past `orphans` — one `kDomainAlign` line for both (offsets +8384 and +8392,
  measured on x86-64 with `kCacheLineBytes = 64` and `kHazardReaderSlots = 64`). A thread that
  could not claim an index takes and drops that flag once per load, store and clear — a
  `test_and_set` at one end of its `ticket_t` and a `clear` at the other, two unconditional
  read-modify-writes; `orphans` is LOADED by threads inside the budget — `detail_hp::scan` opens
  with one and `retire_and_flush` does too, so once per `~hazard_slot_t`. An over-capacity
  thread therefore took exclusive a line that in-capacity threads read: the same class as #899
  against a different pair of fields, and the residue that PR named rather than claimed away.
  The flag moves into `detail_hp::overflow_lock_t`, a `kDomainAlign`-aligned wrapper whose
  alignment is `static_assert`ed the way `cell_t`'s and `claims_t`'s are; `orphans` ends up
  alone on its line as a consequence, since the padded claim table precedes it. Cost is 64
  bytes of `.bss` in a registry that was already 8,448 (now 8,512), and none on a single-core
  profile, where `kCacheLineBytes` is 0. No public signature changed and no behaviour changed —
  this is storage, and `sp_atomic_slot_t`, the default binding, emits none of it.

- **An over-capacity `hazard_slot_t` thread no longer CAS-sweeps every reader's announcement
  line on every operation (#899).** `detail_hp::cell_t` packed the claim flag into the same
  `kDomainAlign`-aligned struct as `pinned`, the announcement a reader writes on every
  `load()`. A thread that found every index taken keeps `kNoIndex` forever, so each `ticket_t`
  — one per load, store and clear — re-ran `participant_t::claim()`, which
  `compare_exchange_strong`ed all `kHazardReaderSlots` flags with no prefilter; a failed CAS
  still takes its line exclusive, so one over-capacity thread invalidated the hot line of
  every in-capacity reader, which is precisely the false sharing `kDomainAlign` is spent to
  prevent. The claim state moves into `detail_hp::claims_t` — a packed bitmap on its own
  padded line, with `try_claim` / `release_claim` the one operation participants and the exit
  sweep share — and `claim()` prefilters each word with a relaxed load, so probing a full
  table is `kClaimWords` shared reads and **no** read-modify-write at all (measured through
  the guard: 32,000 claim RMWs over 500 reads before, 0 after). The prefilter is deliberately
  allowed to read stale: a slot freed a moment ago is picked up on the thread's next
  operation, where a permanent "claim failed" flag would strand it on the overflow index for
  life. `participant_t::claim_probes()` is new — a plain per-thread count of claim-table RMWs,
  which is the only thing that distinguishes one probe from sixty-four. No behaviour change
  for a thread that holds an index, and none at all for the default `sp_atomic_slot_t`
  binding, which emits none of this.

- **SECURITY — `EVERYONE@` is now a RESERVED subject token, enforced on the resolver's output
  (#908).** `detail_acl::ace_applies` special-cased an ACE whose subject bytes spell
  `"EVERYONE@"` to match every resolved subject, but nothing reserved that string: `parse_acl`
  accepts any non-empty subject bytes, and no check constrained what a `subject_resolver_t`
  returned. Since the wire has ONE spelling for a subject token — the `acl/acl-aces`
  conformance vector sends `peer-a` and `EVERYONE@` as the same opaque VALUE — a deployment
  whose resolver passes a caller-supplied identity through (a username, a certificate CN, a
  peer name) could mint a principal that IS the wildcard, and an ACE meant for that one
  principal would grant everyone. The reservation lived only in prose, so every integrator had
  to know to blacklist it. `graph_t::acl_allows` now refuses a resolved subject equal to the
  reserved token — at every gate, on a guarded vertex and on a bare one, the same fail-closed
  arm the resolver's own error return takes (#905) — and both policies' `allows` return
  `NO_MATCH` for such a subject, so the pure seam cannot be fooled either. **New public API:**
  `tr::graph::kEveryoneSubject` (the spelling) and `tr::graph::is_reserved_subject` (the
  predicate, so an integrator's resolver can refuse the token at its own door). No wire change:
  an ACE still names the wildcard exactly as the vector spells it. `OWNER@` is deliberately not
  reserved — no evaluator in this core special-cases it, so it stays an ordinary opaque token
  until one does. Moving the wildcard out of the value space entirely (a distinguished wire
  encoding plus an `ace_t` flag, the issue's other proposal) would change the wire surface and
  needs an RFC.

- **A STREAM whose ring append was SHED under pressure no longer re-delivers the previous
  entry (#925).** `vertex_t::drain_unflushed` derived "how many ring entries are new" from a
  `write_seq_` delta, but `vertex_t::store` bumps that sequence **unconditionally** — and it
  is right to: the sequence is the await/readiness cursor, the LKV publish above the append
  already landed, so a shed append must still wake `wait_for_change` and still move
  `current_seq()`. What it must not do is imply a ring entry. Because a drain removes nothing
  from the ring, the surplus delta re-took the newest **already-flushed** entry, and the
  subscriber observed the same stream element twice — a duplicate on machinery whose whole
  point is an in-order queue rather than a coalesce (RFC-0008 §E). The drain now counts ring
  APPENDS: `vertex_ext_t::last_flushed_seq` is replaced by `vertex_ext_t::appended_since_flush`,
  incremented only inside the probe-success append branch under the stripe lock both sides
  already hold, and reset by `drain_unflushed` / `mark_flushed` / retirement. No new lock, no
  new allocation, no field-width change, and `write_seq_` semantics are untouched everywhere
  else. `core/tests/graph_oom_softfail_test.cpp` drives a shed append through the real store
  path with an injected allocator failure and asserts each element is delivered exactly once.

  Not in scope: the shed write still answers `SUCCESS` and moves no `delivery_drops()`
  counter — the other half of the same shed, tracked as #1003.

- **SECURITY — a `net::webtransport_transport_t` LISTENER now pins WHICH `0x41` stream may
  become its frame channel (#919), and no longer dies on an unknown H3 frame (#920).** Both
  live in `classify_bidi` and they move strictness in OPPOSITE directions, which is the
  point: identity must be pinned, unknown extensions must be ignored.
  - **Adoption is strict (#919).** A bidirectional WEBTRANSPORT_STREAM was adopted as *the*
    frame channel on nothing but a not-yet-harvested check — the code's own comment said
    "any id is accepted". So a peer could (a) stream frames with the extended CONNECT never
    completed (a handshake bypass), (b) name any session id, and (c) open a SECOND `0x41`
    stream that silently overwrote `frame_stream` while the first context kept feeding the
    one shared `length_prefix_framer` — two independent streams interleaved into one
    length-prefix reassembly, i.e. garbled frames delivered upward or a spurious malformed
    teardown. `PeerBidiStreamCount = 4` made that reachable. Three guards now run under
    `conn_m`: the session must be established, the session-id varint must name THAT CONNECT
    stream, and no frame channel may be adopted yet (**first valid one wins**). A refusal
    aborts **only that stream** (`StreamShutdown(ABORT)`, context parked as `DRAIN`) — a
    nonconforming stream cannot take down a live session.
  - **Unknown frame types are ignored (#920).** Any first frame type other than `0x41` or
    HEADERS shut the whole connection down with `kAppErrBadRequest`. RFC 9114 §7.2.8 requires
    unknown/reserved types to be IGNORED, and §9 has conformant peers — Chrome included —
    emit reserved GREASE types (`0x1f * N + 0x21`) precisely to catch endpoints that don't:
    a **conformant browser could take the node down**. Classification is now a skip loop that
    reads the unknown frame's length varint, drops that many bytes and continues; a declared
    length beyond the existing `kMaxHandshakeBytes` handshake cap is still refused (ignoring
    the type is obligatory, buffering an arbitrary pre-auth payload is not), and skipped bytes
    leave the accumulator before every "need more" return, so an unbounded GREASE run is
    bounded memory.

  No wire change, no public API change, and no delivery-path cost: all of it is
  stream-open/handshake-time classification on the LISTEN side. A peer that opened a second
  frame stream, or that expected an unknown H3 frame to be fatal, will observe the new
  behaviour; the well-behaved DIAL client is unaffected.

- **`net::transport_ws_server` / `net::transport_ws_client` take the injected RX seam every
  other framed transport takes, and their ingress is bounded by it (#872).** Both
  constructors gained `mem::mem_backend_t* backend` + `std::size_t max_frame` in the
  **same positions** `tcp_transport_t` / `transport_tcp_server` use — a **source-breaking
  reorder** for the server, whose signature is now
  `(bind_port, backend, max_frame, max_peers, peer_named, recv_stack)`. A call that passed
  `max_peers`/`peer_named` positionally must be updated; `transport_ws_server(port)` and
  `transport_ws_client(host, port)` are unchanged.

  What it fixes: inbound bytes accumulated in a plain `std::vector` with no size check while
  `ws::decode_frame` decoded the full announced 64-bit length and simply waited for that many
  bytes. An unauthenticated peer therefore named the receiver's memory budget, and on the
  `-fno-exceptions` profile the failed growth is a peer-triggered `abort()`. The declared
  length is now checked against the effective cap — `min(max_frame,
  backend.max_segment_size())`, resolved through the shared
  `length_prefix_framer::effective_cap`, so the bound is the injected resources' and never a
  literal — **off the frame HEADER, before a body byte is buffered**; and against the
  **reassembled total** of a fragmented message, so the CONT route is not a way around it.
  Either breach fails the connection (RFC 6455 §7.1.7). Message fragments are now copied into
  segments drawn from `backend` (`view::over_bytes`'s seam-taking overload) instead of the
  global heap.

  New public API: `transport_ws_server::kMaxFrame` (the shared
  `length_prefix_framer::kDefaultMaxFrame`, 16 MiB), and on both roles `dropped_rx()` /
  `malformed_rx()` — the same two counter names tcp/quic/webtransport expose, with the
  same meanings (backend exhaustion sheds the message and keeps the link; a protocol or cap
  breach fails it) — plus `effective_max_frame()`. `:settings max_frame` now reaches `ws`:
  the built-in factory forwards `conn_settings_t::max_frame` and the process `rx_backend`,
  which it previously discarded.

  **`ws::decode_frame_checked` gained a required `std::size_t max_payload` parameter**
  (deliberately not defaulted — a transport that forgets to name its bound is the defect
  being closed). `ws::decode_frame`, the decoder held byte-for-byte against the TypeScript
  core by `tests/conformance/ws_diff_fuzz.py`, is **unchanged**: it applies neither the §5.5
  control rules nor a length cap (`ws::kNoPayloadCap`), because it never buffers on the
  caller's behalf. The RFC 6455 §5.5 control-frame limits shipped in #856 are untouched.

- **`net::transport_can` no longer attributes a group's slices to a stale binding when the
  endpoint space wraps (#909).** The endpoint sub-field is 12 bits and `alloc_base` resets
  to the first data slot when a reservation runs off the end, so a base **recurs** — routine,
  not exceptional. Two receive-side structures keyed on that base and both aliased once a run
  was re-issued, because `learned_` was written only via `operator[]` on the exact base id and
  never erased:
  - **The stale binding shadowed the live one.** `process_data` takes the FIRST `learned_`
    entry (ascending base order) whose `[base, base + slice_count)` contains a slice's
    endpoint, so a wider stale range with a lower base won the scan and filed the slice under
    the wrong group at the wrong index.
  - **The reassembly key collided.** The group key is `(node, base-endpoint)`, so a recurring
    base merged slices left over from an incomplete group into the fresh one. `is_complete`
    could then be satisfied by a MIX of old and new slices and a **byte-corrupted frame was
    delivered as valid** — silent cross-talk between two unrelated payloads, not a crash.
    `core/tests/transport_can_test.cpp` drives the real `send` path around a real wrap and,
    unfixed, receives one slice of one payload welded onto another.

  Both close on one invariant, enforced when an advertise is learned: **at most one binding
  may claim an endpoint slot of a node, and a reassembly group lives exactly as long as the
  binding that feeds it.** A fresh advertise now retires every same-node binding whose run it
  overlaps and discards the group each was feeding. No wire change and no new API: the
  overlap test is arithmetic on the CAN ID's own endpoint field, so the bound stays the
  wire's, and the reclamation counts on the existing `transport_can::dropped_groups()` —
  whose meaning widens from "a `max_groups` eviction or an `rx_ttl` age-out" to include a
  re-issued run, one counter for "a group's buffered slices were reclaimed before delivery".
  A caller that read `dropped_groups() == 0` as "no wraparound has occurred" will now see it
  tick. `learned_` is no longer insert-only; `learned_binding()` returns `nullopt` for a
  base whose run has been re-issued.

  Not implemented: the producer **generation** in the advertise framing that
  [ADR-0077](../docs/adr/0077-can-advertise-carries-a-producer-generation-keying-reassembly.md)
  also proposes. Its *Implementation status* section records why — redundant against the
  invariant above, and unable to reach the residues neither instrument closes: a slice
  parked before its advertise, and a stale binding that no re-issue overlapped being fed by
  frames whose own advertises were lost. Both are bounded by `rx_ttl`; a generation rides
  the advertise and a data frame carries none, so it is silent for both.

- **`fwd_router_t` resolves a re-added child NAME to its current tenancy, and connection
  churn no longer grows its receiver chain (#884).** `remove_child` left the child's
  `child_rx_ctx_t` on the published receiver chain and `add_child` of the same NAME appended
  a second one, while the name-keyed walk answers with the FIRST match. Name reuse is a
  supported flow — `remove_connection` retires the vertex so a later connection may take the
  name, and the registry rebinds its tombstone — so after one create/remove/create cycle every
  name-keyed consumer (`connection_ref`, `hop_mint`, and through them `adopt_binding` and the
  reply-mint contribution) resolved the DEAD context, whose `conn_slot` names the retired
  tenancy: a re-created child could be permanently unbindable on the bound path while its
  canonical spelling worked, and a NAME re-added as a bus mount kept answering with the
  point-to-point slot it no longer had. The chain also grew by one `child_rx_ctx_t` (plus its
  mount run) per cycle, unboundedly, lengthening the per-bound-frame `ctx_by_conn_slot` walk —
  on a bounded node, a reboot. A ctx is now TOMBSTONED in place on removal (it stays linked,
  because a lock-free reader may be standing on it, but every walk skips it) and a re-add of
  the same NAME REBINDS that ctx instead of appending, which is the one-slot-per-name rule
  `child_registry_t::add` has followed since #494/#521. `conn_slot` is re-resolved per
  registration rather than inherited. Not a use-after-free: every pointer involved stays live
  (the deque is never popped, registry chunks are never freed, and the graph's slot table is
  pinned and insert-only) — the defect was a live pointer naming the wrong tenancy, which is
  why ASan reports nothing on either side of the fix. Measured before: 52 contexts after 51
  remove/re-add rounds on one name; after: 1.

- **A CAN group too large for the endpoint window is refused whole instead of advertised
  and then truncated (#910).** `send_impl` emitted the advertise manifest — promising
  `slice_count` slices and `group_total_len` bytes — *before* the per-slice loop in which
  `can::slice_can_id` runs out of endpoint slots and `break`s. Any frame over
  `kCanMaxGroupSlices` windows (>32 760 B classic, >262 080 B FD) therefore told every
  listener on the bus to expect N slices and delivered N−1, so each of them created a
  reassembly group that could never complete and buffered the partial slices until the
  `rx_ttl` sweep reclaimed them — silent at the sender, with no error and no counter.
  `alloc_base` is now the RESERVATION: it computes the run of consecutive endpoint slots
  in `std::size_t` and refuses any group that fits at no base, so the manifest is emitted
  only for a group that will be delivered in full; a refusal drops the whole frame and
  ticks `dropped_tx`. The same guard closes the silent `std::uint16_t` narrowing beside
  it — a >65 535-slice group wrapped both the reservation span and `advertise_t::slice_count`
  to `0`, which put the HELLO/presence form on the wire and left every data slice that
  followed unbindable and parked at the receiver. Advertise-then-retract was declined as
  the alternative shape: a retraction is a second wire concern (a new control-frame
  semantic every peer must implement, itself lossy on the medium that lost the tail
  slices), where the capacity is a purely local fact the sender already holds. No wire
  change.

- **A CAN ingress allocation failure drops and counts instead of fabricating an empty
  slice (#911).** `process_data` inserted
  `tr::view::over_bytes(frame.bytes()).value_or(tr::view::view_t{})` into the reassembly
  buffer. `over_bytes` returns `nullopt` for exactly one reason — the backend refused;
  an empty input still returns an engaged empty view — so `value_or` converted a
  backpressure refusal into a fabricated engaged-EMPTY slice. The buffer counts entries
  without inspecting their length, so the placeholder satisfied `is_complete`, `assemble`
  chained it, and the `min(total, rope->total_length())` trim quietly shortened the
  result: a **byte-wrong, short frame was delivered upstream as valid data**, with no
  counter moving. UDP counts the same condition as a drop. The refusal is now handled as
  backpressure: the whole group is abandoned (`can_reassembly_t::discard`, ticking
  `dropped_groups`), the slice ticks `dropped_rx`, and nothing is delivered. The copy
  draws from the injected `rx_backend` rather than unconditionally from the global heap.
  No wire change.

- **`wire::encode` no longer mints a `PATH_REF` frame its own `decode` rejects (#886).** The
  grammar has exactly one per-type structural rule — a `PATH_REF` body is a fixed-stride
  8-byte record array, so `opt.PL` and `opt.LL` are both forbidden and the length is a
  bounded multiple of 8 (RFC-0024 §4.2/§4.3) — and `grammar::parse_header` has always
  enforced it. The generic `encode` did not: it serialized any `tlv_t` verbatim, so a
  `PATH_REF` built with `opt.pl` even took the children branch and emitted per-child TLV
  framing. All four ill-formed shapes produced bytes this library answers with
  `tr::frame::invalid` — the codec round-tripped into a frame it would not accept. `encode`
  now applies `wire::path_ref_body_valid`, the same single predicate the decoder and the
  lazy forward tier call, so the rule keeps one home rather than gaining an encoder copy.

  **Scope: this core only** — and the divergence it opened is now **closed**. The same
  asymmetry was alive in the Rust and TypeScript cores, whose generic `encode` serialized an
  ill-formed `PATH_REF` verbatim while their own decoders rejected those bytes, so the three
  cores diverged on the same input tree. #1004 applied the same rule and the same
  emits-nothing postcondition in both bindings; all three cores now refuse identically. See
  `bindings/rust/CHANGELOG.md` and `bindings/typescript/CHANGELOG.md`.

  **API note — the failure mode is a new `encode` postcondition.** `encode` has no error
  channel, and an assert was declined: `NDEBUG` is set in exactly the Release /
  RelWithDebInfo profiles that put bytes on a wire, so a debug-only check would leave the
  shipped defect intact. `encode` instead **emits nothing** — the contract
  `emit_path_ref` already carries — and returns an empty vector. Empty is unambiguous: an
  accepted TLV always carries at least its 4-byte header, so no well-formed `tlv_t` encodes
  to nothing. A refused TLV refuses its ancestors too, rather than being dropped into a
  frame that decodes one component short. Well-formed input is untouched and stays
  byte-identical to `emit_path_ref`'s output; the guard costs one predicted-not-taken
  compare per TLV and allocates nothing. The conformance suite gains the standing property
  that every `encode` success must `decode`, so a future decoder rule forgotten in the
  encoder fails there.

- **The hazard domain's exit sweep no longer frees lists a live thread still owns (#898).**
  Only builds that bind `hazard_slot_t` (`-DLIBTRACER_LKV_SLOT=hazard_slot_t`) reach this;
  the default `sp_atomic_slot_t` has no domain. `final_sweep_t::~final_sweep_t` ran at static
  destruction and unconditionally `delete`d every index's `retired` and `freelist` and then
  assigned `lists_t{}` over each — with no check of `cells[i].claimed`, the flag that exists
  precisely to mark live ownership, no scan of the `pinned` announcements, and no lock. The
  sweep is a function-local static of `registry()`, so it is ordered only against objects
  constructed *after* it: any static constructed earlier is destroyed after the sweep and may
  join a worker that ran during it, and no ordering at all covers a thread that has simply not
  exited. A still-claimed participant inside `store()`/`load()` therefore had its `freelist`
  and `retired` mutated and freed underneath it — a data race and a use-after-free, reachable
  without detached threads. The sweep now takes each index through the **same** operation a
  participant uses to take it (a `compare_exchange_strong` on `claimed`, a `test_and_set` on
  `overflow_lock`), which makes the check an interlock rather than a sample: either a live
  thread holds the index and the sweep never touches its lists, or the sweep holds it and no
  thread can claim it while they are being freed. Nothing blocks — an index the sweep cannot
  get is skipped, never waited for. It also mirrors `scan`'s `seq_cst` fence and announcement
  read, so a node a live reader has pinned is left allocated rather than freed. Skipped state
  leaks, which is the correct report for a thread that outlived the domain; normal teardown is
  unchanged, since a participant that has run its destructor has already released its index.

- **`transport_vertex_t::set_link_state` and `::module_for` are now thread-safe (#881).** Both
  are public, and both read `ctl_m_`-guarded state with no lock: `set_link_state` did
  `conns_.find` while `make_connection` inserted into and `remove_connection` erased from that
  same `std::map` under the mutex, and `module_for` walked the module-declaration vector while
  `register_module` `push_back`'d it. The deployment shape makes it reachable rather than
  theoretical — `set_link_state` is the documented liveness door for a *provided* link, so it is
  called from a transport thread, while connection create/remove is wire-driven on a receive
  thread. The unguarded `find` could walk the map mid-rebalance or be handed the very node the
  erase was destroying (its `vertex` handle then read after free); the unguarded walk could be
  invalidated outright by the vector's reallocation.
  The lock could not simply be added in place: `make_connection` holds the same **non-recursive**
  `std::mutex` when it calls both, so taking it again would self-deadlock. Each is therefore
  split into a private already-holding-the-lock body plus a public locking wrapper —
  `make_connection` calls the bodies, external callers get the locked surface, and every call
  still takes at most one acquisition. The vertex write stays inside the locked section, in the
  order the class declares (this → `fwd_router_t` → `graph_t` → the vertex stripe).
  **Contract change:** `module_for`'s documented "this read takes no lock, so declare every
  module before other threads touch this object" restriction is **withdrawn** — it is now safe
  concurrently with `register_module`. No signature changed. The lock is control-plane only
  (create / remove / liveness); nothing on the forward or delivery path takes it, so there is no
  hot-path cost. `net_control_plane_race_test` gained a section that drives both public readers
  against their writers through the production `:children[]` wiring; it is TSan-clean with the
  fix and reports on either wrapper reverted.

- **A connection whose link cannot be wired into the router is now rolled back instead of
  published as a live-looking dead connection (#930).** `transport_vertex_t::make_connection`
  called `fwd_router_t::add_child` as a plain statement and discarded its `bool`. That `bool`
  is `false` exactly when the child registry could not grow, and `add_child` is the only place
  that can report it — so on an exhausted heap the identity vertex stayed registered, the
  `conns_` entry stayed inserted, `UP`/`LISTENING` liveness was published, and the create
  returned success, while the link was in no registry entry: no `dst` could route to it, no
  inbound frame resolved to it, and `remove_child` did not know it existed. Peer-drivable on a
  bounded node by creating connections until the registry slab exhausts. `make_connection` now
  checks the return and unwinds the whole creation in the order `remove_connection` uses —
  retire the identity vertex, then erase the `conns_` entry (destroying the config-constructed
  socket) — publishes no liveness, and answers `status_t::BACKPRESSURE`. A `provide_link`
  staging is likewise consumed only once the wiring has succeeded, so a retry after the
  pressure clears still finds its link. Callers of a `/net:children[]` create see one new
  outcome: `BACKPRESSURE` where the call previously reported success. The success path is
  byte-identical, and no signature changed.

- **`net::config_reader_t` no longer lets a string VALUE be re-read as a key (#927).** The
  SETTINGS walk advanced one child at a time, so the `NAME` child that is the *value* of one
  pair was also tested as the *key* of the next position. Combined with the ignore-unknown-keys
  forward-compat rule, any pair whose string value textually equalled a known key silently bound
  the FOLLOWING child as that key's value — and last-match-wins then overrode a legitimate
  earlier occurrence: a newer peer's `link_hint = "addr"` made an older node parse an `addr` it
  was never sent, and it needed no unknown key at all (an ordinary `kind = "addr"` mis-bound the
  same way). The walk is now **pair-consuming** — it steps over `(NAME key, value)` pairs and
  advances past the value it consumed — so an unknown key is skipped as a WHOLE pair and a value
  can never be re-read as a key. Forward-compat tolerance is unchanged and deliberate (the
  opposite ruling from the ACL parse, where an unknown key is rejected because a dropped
  attribute widens access); so are wrong-type-ignored, empty-`VALUE`-ignored and repeat-key
  last-wins. Two behaviour differences beyond the fix: a child that is not a `NAME` where a key
  belongs now stops the walk instead of resynchronizing on the next offset, and a trailing
  unpaired key is still ignored. Well-formed configs parse identically. No signature change.

- **The same defect is closed on the webtransport cert/key parse and on two graph-layer pair
  walks (#927).** `parse_wt_config` (`transport_webtransport.cpp`) kept a hand-rolled
  every-offset copy of the walk, so the defect survived on the one shape that names a **private
  key file**: a forward-compat `hint = "key"` pair let the string `"key"` be re-read as a key,
  binding the following child as the private-key path and overriding the legitimate one under
  last-wins. It now goes through `net::config_reader_t` like the quic factory, leaving all six
  transport-side consumers on one walk. Two L4 parsers read the same positional grammar and
  cannot depend on `tr::net` (dependencies point up the layers only), so they carry the
  pair-consuming *rule* instead: `graph_t::create_child` — where a `hint = "name"` pair created
  the child at an address the sender never asked for, and the same shape re-bound `type` or
  `config` — and the SUBSCRIBER QoS `SETTINGS` parse, where it injected a `delivery_policy`
  (reliability, priority, the durability request) into a subscription that requested none. Both
  now step whole pairs and stop, rather than resynchronize, on a desynchronized stream.
  `graph::parse_acl` is the one every-offset scan left; #906 rewrites that walk whole under the
  opposite unknown-key ruling and owns it. Well-formed frames parse identically throughout.

- **The full-write helpers no longer mistake a malformed call for a dead socket (#948).**
  `write_all_iov` (and `write_all`) treated EVERY non-EINTR failure as peer-gone and dropped
  the rest of the frame in silence. `EOPNOTSUPP`/`EINVAL` do not mean the peer left — they mean
  libtracer handed the kernel arguments it rejected, on a socket that is still perfectly alive
  with the bytes still deliverable. That conflation is what let ONE unimplemented `sendmsg`
  flag on one platform become an invisible TOTAL data outage: the connection stayed up, the
  handshake and pings (single-buffer `send`, a different syscall) kept working, and every
  scatter-gather data frame vanished with nothing recorded anywhere. The shared policy is now
  three-way (`classify_write_fault` in `posix_endpoint.cpp`): EINTR resumes (#903, unchanged);
  a socket-dead errno — `EPIPE`, `ECONNRESET`, `ENOTCONN`, the unreachable/down family, and
  `EBADF`/`ENOTSOCK`, whose recycled-fd shape must not fabricate a defect report — drops the
  rest silently as before (link-down is #66 lifecycle); anything else is booked in
  `write_fault_stats()` with its errno and the write is re-attempted once, so a single spurious
  rejection can no longer truncate a framed stream. The re-attempt allowance is one per stretch
  of progress and is a proof rather than a tunable: a call malformed in its arguments is
  deterministic, so the second identical result establishes the defect is real (counted, then
  abandoned) — zero re-attempts would truncate silently, an unbounded retry would spin. No
  signature change; nothing on the success path changed (the classification lives entirely
  inside the pre-existing `n <= 0` arm).

- **A `status_t` gained without a wire mapping is now a build error, not a mislabelled error
  code on the wire (#876).** The L4→wire bridge `error_code(status_t)` ended in
  `return wire::err_t::PATH_NOT_FOUND;` after an already-exhaustive switch, so the first
  enumerator anyone added to `status_t` would have been reported to peers as
  `tr::path::not_found` (0x0020) — telling them their *address* was wrong, and inverting the
  retry disposition they read off the RFC-0002 registry. Both hand-written maps out of
  `status_t` (the bridge, and `to_string` in `status.hpp`) lose their fall-through tails, and
  the library compiles with `-Werror=switch` (MSVC `/we4062`), on the host build and in the
  ESP-IDF component alike, so the unmapped enumerator reddens the build at both sites. The
  two enums stay separate — `err_t` is the wire registry, `status_t` is L4 vocabulary — and
  every existing status maps to exactly the `err_t` it mapped to before; no wire change.
  `to_string` narrows its contract: its argument must be a `status_t` enumerator (every
  status the library produces is one), where before an out-of-range cast answered `"unknown"`.

- **`stream_endpoint_t::write_all` no longer truncates a frame when a signal interrupts the
  write (#903).** The two sibling full-write helpers disagreed on interrupted syscalls:
  `write_all_iov` retried EINTR, while `write_all` treated any `n <= 0` — EINTR included — as
  peer-gone and abandoned the rest of the buffer. EINTR is reachable (the stream sockets are
  blocking; `MSG_NOSIGNAL` suppresses SIGPIPE, not EINTR), and every `write_all` call site
  carries a COMPLETE pre-encoded frame on a persistent framed stream (tcp, and the ws control
  + data sends), so an interrupt after `off > 0` left a partial frame on a still-live
  connection and desynced the peer's framing permanently — every later byte parsing under the
  wrong length. Both helpers now share ONE interrupted-write policy (`retry_interrupted_write`
  in `posix_endpoint.cpp`): EINTR resumes the write where it stopped; every other `n <= 0`
  (including the `n == 0` that previously spun `write_all_iov`) is peer-gone and drops the
  rest silently. Behavior only — no signature change.

- **`wire::encode` no longer truncates the length field for a body over 65535 bytes (#924).**
  `encode` called `emit_header` directly, which writes the length at the width `opt.ll` names —
  so a `tlv_t` built programmatically with a default `opt` (`ll = false`) over an oversize
  payload or child list serialized a length silently truncated to `size & 0xFFFF`, a frame a
  peer mis-frames. `encode` now goes through `wire::emit_tlv`, the single home of the
  length-width policy, which widens to the u32 `LL` form when the body exceeds `0xFFFF`. No
  signature change and no wire-grammar change (`LL` was always permitted). Callers see one
  behaviour difference: `decode(encode(t))` on such a tree now returns a tree with `opt.ll`
  set, where before it returned a decode error or a mis-framed tree. Bodies at or under
  `0xFFFF` are byte-identical, and `opt.ll` is never cleared. A body over `0xFFFFFFFF` still
  truncates modulo 2^32 — the wire grammar has no length form wider than u32, so that residual
  is a grammar limit, not an `encode` bug, and it is unchanged here.

- **`tr::detail::try_reserve` / `try_push_back` / `try_assign` no longer probe-then-commit
  (#923, #850).** They performed a nothrow `operator new`/`delete` probe and then ran the
  THROWING `std::vector::reserve` behind it, on the argument that "the just-freed probe block
  satisfies it". That inference is single-threaded, and this library's own concurrency model
  is not: a segment self-routes its reclaim on whatever thread drops the last ref, and
  transport receive threads run concurrent with writers. A racer taking the block inside the
  window made `reserve` throw `bad_alloc` out of a `noexcept` function — `std::terminate`,
  measured (`exit=134`). A single-core FreeRTOS context switch between the `operator delete`
  and the `reserve` opens the same window without SMP.

  The growth now runs through a new `tr::detail::try_grow(bytes, grow)`: on any profile that
  has exceptions the container's OWN allocation is the one whose failure is reported (caught
  and returned as `false`), so there is no second allocation and no window. Under
  `-fno-exceptions` a `bad_alloc` has no representation at all — libstdc++ turns it into a
  bare `abort()` inside `reserve` that no wrapper can intercept — so the probe is retained
  there unchanged; a path on that profile that must genuinely survive exhaustion migrates to
  the ADR-0065 failable seam (`block_source_t` / `block_array_t`), as
  `transport_t::send(iov)` and `ws::try_encode_client_frame` already did.

  Behaviour is unchanged for callers (`false` still means "nothing changed"), the
  `probe_fail_hook` OOM-injection seam still gates every one of these paths, and the hosted
  profile gets **one fewer allocator round trip per growth** (measured on
  `bench_failable_census`: `try_encode_advertise_guarded` heap blocks/call 2.01 → 1.00;
  `probe` mode `try_reserve` median 18.90 → 7.52 ns/growth against an unchanged `try_alloc`
  control arm at 13.42 → 10.81). `try_push_back` now `static_assert`s that `T` is
  nothrow-move-constructible.

- **`LIBTRACER_BACKEND_SET_POOL_ONLY` `destroy_dispatch` honours the segment's `backend_tag`
  (#922).** The single-member (MCU) fold of the ADR-0047 §2 dispatch reinterpreted every
  segment's backend as `pool_t*` with no tag check — unlike the `transfer` beside it. A
  `synchronized_pool_t` is a `mem_backend_t` holding a `pool_t` **member** and re-points its
  segments to itself with an `UNKNOWN` tag precisely so reclaim takes the locked virtual
  `destroy`; reinterpreting it read `slab_`/`stride_` from the wrong offsets and skipped the
  critical section (measured on the new POOL_ONLY target: 1 lock acquisition instead of 2, and
  the inner pool's slot count overwritten with a wild index). The same cast fired for every
  `tr::view::borrow()`ed segment and for any user backend. The tag is a fast path again, never
  a correctness dependency.

- **`view::rope_t::concat` is self-aliasing-safe (#915).** `r.concat(r)` walked `other`'s
  links while `append` mutated that very storage. In INLINE mode the `kInline+1`-th append
  spills the chain, which zeroes `inline_n_` and overwrites every inline slot with `view_t{}`
  mid-walk — so a two-link `r.concat(r)` produced `[a, b, a, {}]` instead of `[a, b, a, b]`:
  **silent data corruption, wrong bytes on the wire**. In HEAP mode `push_back` could
  reallocate the vector the walk pointed into (a dangling span — undefined behaviour, now
  reproduced under ASan). `concat` now `try_reserve`s the joined link count before touching
  anything, so none of its appends spills or reallocates, and walks the source **by index**,
  re-reading it each step so a link is fetched from wherever the chain currently lives. The
  reservation is a no-op while the joined chain still fits inline, so the hot 1–2-link case
  still allocates nothing (ADR-0053 §6); for a long cross-rope concat it replaces the
  geometric `push_back` ladder with one sized growth. Cross-rope `concat` and `operator+`
  are otherwise unchanged.
- **`wire::grammar::rope_cursor` asserts its bounds preconditions instead of hiding a
  violation (#916).** `region(off, len)` clamped nothing, so a cursor could claim bytes the
  chain does not hold; `locate` answered any at/past-end offset with `{last_link, 0}`, so
  `byte_at` returned **byte 0 of the last link — a real but wrong byte** that no sanitizer
  could see (the sibling `span_cursor`'s out-of-range read is span UB that ASan/fuzz CI
  catches), and on an empty chain it was hard UB. `region`, `byte_at` and `locate` now carry
  the same debug-only preconditions `view::view_t::subview` has had — **zero release cost, no
  new branch on the hot read path** — and `locate` returns the one-past-the-end link index
  rather than fabricating a valid one, so a release-build violation is an out-of-range
  subscript a sanitizer reports. `for_each_span` — the one bulk reader — carries the same
  `off + n <= size()` containment precondition, and returns early on an empty feed, which the
  grammar's CRC path legitimately issues at the window end. Its own guards (chain-end, and
  `locate`'s past-chain assert) do not see a feed that overshoots a **narrowed** window while
  staying inside the chain, so without the precondition a two-link 3+2 rope narrowed to
  `region(0, 3)` fed `for_each_span(0, 5, …)` handed the caller chain bytes 3 and 4 and
  reported success — while the identical slip through `byte_at(3)` on that cursor aborts.
  Note the asymmetry: `byte_at`'s release-build violation still degrades to a sanitizer-visible
  out-of-range subscript, but an overshooting feed reads bytes the chain genuinely holds, so in
  a release (`NDEBUG`) build it stays silent and unsanitizable — **in release this contract is
  the caller's to keep.** No signature changed; every in-bounds caller is unaffected. Giving
  `byte_at` a **release** guarantee (an `optional` or a poisoned flag mapped to
  `FRAME_TRUNCATED`) is a separate design decision, not taken here.

## [0.7.0] — 2026-08-02

### Added

- **`view::over_bytes(bytes, mem::mem_backend_t&)` and `view::segment_alloc(backend, size)` —
  an ownership copy can name the seam it draws from (#793).**
  `core/include/libtracer/mem_heap.hpp`. Purely additive: the existing
  `over_bytes(std::span<const std::byte>)` and `heap_alloc(std::size_t)` are unchanged in
  spelling, semantics and generated code, so every call site outside this change is untouched
  (verified by object-file `cmp` — see below). The new overload exists for the last rope-tier
  heap site #766 left outside the router's injected `flat`: `view_node::own_wire`'s
  **single-link** branch, the ADR-0041 §2 ownership copy of a contiguous payload, which
  flattened through the injection when the peer's fragmentation split the payload and copied
  through the **global heap** when it did not. A refused copy answers `std::nullopt` → the empty
  view the resolve walk's existing empty-value guards already read as `BACKPRESSURE`, and the
  refusal is recorded on the per-resolve sticky `spans_intact()` flag so a later span read on the
  same walk is not believed either. Measured with a counting global `operator new`: a two-link
  `FWD{WRITE}` whose payload TLV is contiguous consulted an injected `flat` **zero** times before
  and once after, global-heap `new` 16 → 15. Covered by
  `core/tests/terminus_flatten_backend_test.cpp` (exact-size seam instrument, refusing-backend
  case, a mutation-aware refusal sweep); reverting the site reddens 7 checks and drops the seam
  count to zero. A separate overload rather than a defaulted parameter deliberately: defaulting
  `mem::mem_backend_t& = mem::heap_backend()` moves that call into every existing call site and
  changed 8 library object files, and the pre-#793 arm has to be provably untouched.

- **`mem::synchronized_pool_t<Sync>` — the pool's critical section is now a compile-time
  policy (#770, [ADR-0060](../docs/adr/0060-lkv-copy-store-injected-value-backend.md) §2
  erratum 2).** `core/include/libtracer/mem_pool.hpp`. New: the class template
  `synchronized_pool_t<Sync>`, the constraint `concept mem::pool_sync_policy` (a policy supplies
  `lock()`/`unlock()`, `is_isr_safe`, `name`) and the shipped host policy `mem::spin_sync_t`.
  The pool forwards its policy's `is_isr_safe` as its own ADR-0047 §2 module-set trait.
  **`mem::sync_pool_t` is unchanged in behavior and spelling** — it is now the alias
  `synchronized_pool_t<spin_sync_t>`, so every existing use compiles and runs as before. The
  point of the seam is the *other* pairing: a single-core, priority-preemptive MCU cannot use a
  spinlock (a high-priority task spins while the lower-priority holder cannot run), and gets the
  interrupt-disable policy `tr::esp::portmux_sync_t` / `tr::esp::critical_pool_t` from the
  ESP-IDF component instead (it needs FreeRTOS headers). Compile-time per
  [ADR-0068](../docs/adr/0068-build-configuration-is-plain-cpp-config-header.md): the target
  knows its concurrency model at build time, so there is no branch or vtable on a ~120 ns op.
  **Nothing defaults to it** — `heap_backend()` remains the default at `value_backend`, `flat`
  and `transport_vertex_t`'s `rx_backend`; injecting a pool is opt-in construction, and a *bare*
  `mem::pool_t` is still wrong at all three (unsynchronised free list). Covered by
  `core/tests/mem_sync_policy_test.cpp` (policy engaged on every alloc/destroy, no double
  hand-out under contention, free list intact) — sanitizer-independent, and RED when the
  critical section is ablated.

- **`graph_t::collect()` and `graph_t::parked_seam_count()` (#576, ADR-0072 §Supersession).**
  `retire()` detaches a vertex's value seam and parks it — the seam is read lock-free, so the
  retiring thread cannot free a block a reader may still hold. The park is keyed on **handler
  presence, not role**: `adopt_identity` allocates the seam iff `on_read`, `on_write` or
  `on_children` was installed, so a `role_t::STORED_VALUE` vertex with an `on_children` parks
  one and a `role_t::HANDLER` with an empty `handlers_t` parks none. Until now the park had one
  append site and **zero** release sites, and `transport_vertex_t::remove_connection` retires the
  `/net/<module>/<name>` identity vertex — which is `role_t::STORED_VALUE` and bears a seam only
  when its link exposes a bus facet (`link->bus() != nullptr`: CAN, or a tcp/ws server wired
  `peer_named = true`). So **a bus node leaked ~96 B of `std::function` per connection teardown**,
  permanently — peer-driven growth, not operator action — while a point-to-point deployment
  (dial links, UDP, loopback, a default-wired server) parks nothing and needs no collect point at
  all. `collect()` is the park's other end — it swaps the park into a local under the map lock and lets the local
  destruct **after** the lock is released, so the free runs on the **caller's thread, outside
  every graph lock** (a seam callback's destructor may re-enter the graph). `parked_seam_count()`
  makes an uncollected park observable rather than silent. **Caller obligation:** `collect()`
  MUST be called from a point where no lock-free reader holds a value seam — the library cannot
  know that moment, so it is published rather than hidden. That includes a reader that entered
  while the vertex was still LIVE: `read` / `write` / `:children[]` load the seam pointer once
  and hold it across the user callback, so a concurrent retire hands the park a block a live
  call is still using. An embedder that never calls it keeps
  today's behaviour. Nothing was added to the read or write path; no existing call site changes.
  This supersedes the ADR-0072 reclamation domain for this site — PR #750's hazard-domain design
  is not merged (three rounds, three blocking defects, +19/+29 % on the read path), and #635
  keeps the open reclamation question.

- **`tr::graph::delivery_policy_t` — the per-subscription delivery policy (RFC-0022 §3.A).** A
  packed `u16`: bits 0–1 `reliability`, 2–4 `priority`, 5 `durability_request`, 6–15 reserved
  (written 0, **ignored** on read — never rejected, and carried verbatim so they read back
  unchanged). It rides the `SUBSCRIBER` TLV's **already-existing `SETTINGS` child** under the key
  `delivery_policy` — the same child `delivery_compact` uses — so no new wire structure exists.
  Absent ⇒ all-zero ⇒ today's behaviour, byte-identically. Both `subscribe` sugars take it as a
  defaulted trailing argument (`subscribe(src, target, policy)`, `subscribe(src, fn, ctx, policy)`,
  `subscribe(src, callable, policy)`), so every existing call site compiles and behaves unchanged.
  Only `durability_request` is consumed today; `reliability` and `priority` are stored and read
  back, awaiting the transport work that honours them.

- **`graph_t::set_history_depth(vertex_handle_t, std::uint32_t)` — the STREAM ring depth, declared
  owner-side (RFC-0022 §3.C).** Shaped like `set_delivery_mode` / `set_app_fields`: a declaration
  the owner makes host-side after registration, with **no wire surface at all** — no peer can read
  it and none can write it. The depth is what the *application* wants retained, which no peer and
  no injected resource can supply, so it is not protocol QoS and does not belong on a remote write
  surface. Costs a STREAM vertex zero extra bytes (a STREAM identity already allocates the cold
  block). Default 1, as before.

- **`graph_t::set_store_ref_min_bytes(vertex_handle_t, std::uint32_t)` and
  `graph_t::store_ref_min_bytes(vertex_handle_t)`.** The ADR-0042 §3 store-by-reference threshold,
  rehomed the same way and for the same reason — it is a deployment copy/pin trade, not a
  quality-of-service property. Semantics are **unchanged**: an absolute byte threshold, `0` (the
  default) disables referencing, read on every view-delivered write as one inline load. RFC-0022
  §3.D replaces that predicate with an amplification ratio whose constant §6 gates on a
  dual-target measurement; that measurement has not been run, so the predicate is untouched here.

- **`vertex_t::has_extension_block()`.** The RAM-census observable that replaced comparing
  `settings()`'s returned address against `kDefaultSettings` — both of which RFC-0022 deleted.
  Used by `bench_qos_census` and the vertex-size gate; not a data-plane predicate.

- **`fwd_router_t::subscribe_toward(producer, target)` (#739).** Binds a local producer's
  subscription toward ONE ordinary mount-path target (`/net/<module>/<name>/<consumer...>`,
  arbitrarily nested), resolved through the SAME ADR-0061 strip-K cached descent the forward
  path uses — no caller-side `(link, return-route)` hand-split, no single-hop assumption, no
  `net/<module>/<name>` string knowledge in the application. Bind-time resolution,
  link-lifetime durability (teardown evicts the binding; re-binding is the application's job —
  re-establishment is #716). A target whose first hop is a bus PEER answers `INVALID_PATH`
  (no directed registry entry to store yet — the #741 work's territory).

- **`child_registry_t` slots carry a precomputed name digest** — the forward demux's mount scan
  no longer touches a candidate's string or its atomic link unless the digest matches. Measured
  on `bench/bench_forward_demux` (8 alternating rounds, two builds), the scan's marginal cost
  over a fixed-position hop drops **35 ns to ~0 at 8 links, 86 to 2 at 16, and 333 to 17 at 64
  (95% removed)**, with the fixed-position hop itself unchanged within +/-2 ns. The digest is a
  filter, never a decision: `live()` and the full compare still gate every answer. New public:
  `digest_name`, `digest_segments`, `fold_segment` — public only so a test can pin the first two
  in agreement, which a lookup cannot do.


- **`tr::graph::kCacheLineBytes` — false-sharing padding becomes a per-target knob.** New
  constant in `libtracer/config.hpp` (CMake: `-DLIBTRACER_CACHE_LINE_BYTES`, default 64), and
  **0 means "this target has no second core to false-share with"**. It governs every shared
  table libtracer pads: the vertex lock stripes and the hazard domain's cells and retire
  lists. Measured on rv32 (`-Os -fno-exceptions -fno-rtti`, GCC 15.2, real `core/src/graph.cpp`),
  16 stripes cost **1,024 B of `.bss` at 64 and 128 B at 0** — a 896 B static-RAM saving on a
  single-core node, with the hazard domain worth a further 6.5 KB when bound. The ESP-IDF
  component *derives* the value from `CONFIG_FREERTOS_UNICORE` rather than adding a Kconfig
  option: a unicore build has no second core by construction. Purely an optimization axis —
  the wrong value costs control-plane throughput and changes nothing observable. The host
  default is unchanged, byte for byte. New: `tr::graph::kStripeAlign`,
  `tr::graph::detail_hp::kDomainAlign` (both derived, both `static_assert`ed to have actually
  taken effect), and a `sizeof(vertex_stripe_t)` gate in `vertex_size_test`.

- **`tr::graph::hazard_slot_t` — the host LKV slot, reclaimed with hazard pointers** (#604,
  [ADR-0069](../docs/adr/0069-lkv-slot-is-a-compile-time-policy-hazard-reclamation.md) §2/§5/§6).
  A lock-free `std::atomic<node*>` over a 24-byte indirection node that owns the rope's
  `shared_ptr`; a read pins the node, copies the handle out, and unpins, so `read_stored()`
  keeps its owning signature and nothing in `graph.cpp` changed. Bind it per target with
  `-DLIBTRACER_LKV_SLOT=hazard_slot_t`; the new `tr::graph::kHazardReaderSlots` knob
  (`-DLIBTRACER_HAZARD_READER_SLOTS`, default 64) sizes the process-wide domain at
  `(N + 1) * 128` bytes — **zero** unless the slot is bound, since the default binding never
  references the registry. Measured against the default slot through `graph_t::read` on one
  shared LKV: **4.2× aggregate and 4.4× p50 at 24 readers** (1.7 → 7.4 M ops/s), decisive from
  8 readers up, and indistinguishable at one — the gain is a concurrency gain only. Three
  differences from `sp_atomic_slot_t` that are not performance and are documented in the
  header: reclamation is deferred (so an injected `pmr` resource must outlive the threads that
  wrote through it, not just the graph); a publish can fail under memory exhaustion, which it
  **reports** — `vertex_t::store` turns it into the same `nullptr` → `BACKPRESSURE` soft-fail an
  LKV allocation failure already produces, and the node comes from the global heap rather than
  from a graph's injected resource; and an undersized `kHazardReaderSlots` costs throughput
  rather than correctness.

- **`tr::graph::lkv_slot_t` — the LKV slot is now a per-target binding** (#604,
  [ADR-0069](../docs/adr/0069-lkv-slot-is-a-compile-time-policy-hazard-reclamation.md) §1). The
  slot type `vertex_t` holds is selected in `config.hpp` through the same forward-declare-plus-alias
  mechanism `acl_policy_t` already uses, set by the CMake cache variable `LIBTRACER_LKV_SLOT`
  (default `sp_atomic_slot_t`, so a stock build and the ESP-IDF component are unchanged). No
  templating is involved: `vertex_t` names the alias, and binding a different slot is a
  target-configuration change rather than an edit to any header. Verified that the generated
  header substitutes the requested type, that the configure-time drift gate is **not** fooled by a
  non-default cache value, and that `graph.cpp.o` is byte-for-byte the size it was before the
  alias was introduced — the indirection costs nothing.

- **`libtracer/lkv_slot.hpp` — the LKV slot is a named policy** (#604,
  [ADR-0069](../docs/adr/0069-lkv-slot-is-a-compile-time-policy-hazard-reclamation.md) §1). The
  new public header defines `tr::graph::sp_atomic_slot_t`, which is exactly the
  `std::atomic<std::shared_ptr<const rope_t>>` `vertex_t` has always held, behind the three
  operations the vertex actually performs — `[[nodiscard]] bool store(value_ptr_t, order)`,
  `void clear(order)`, `value_ptr_t load() const`. `store` reports rather than returns void
  because a slot that reclaims lazily must allocate to publish, and a policy that cannot say
  "I did not take this" would force the one thing [#477](https://github.com/avatarsd-llc/libtracer/issues/477)
  exists to prevent: a dropped write reported as a successful one. `sp_atomic_slot_t` allocates
  nothing and always returns `true`. **No behaviour change and no new configuration**: this
  slice only names the seam so a later one can bind a different reclamation strategy per target.
  The header also states the contract a replacement must satisfy — chiefly that `load()` returns
  an *owning* handle, because the composed branch read holds one per node across three passes.
  Verified neutral: `graph.cpp.o`'s symbol table is unchanged (423 symbols, none added or
  removed, so the policy inlines away), the `sizeof(vertex_t)` gate is unmoved, and
  `bench_compact_delivery`'s forward and terminus hops sit within ±1.1% p50 over eight
  alternating runs per side with no consistent sign.

- **`graph_t::delivery_drops()` — a dropped delivery is now countable** (#629). A path-target
  subscription edge (the form a wire `SUBSCRIBER` produces) delivers by re-dispatching into its
  target, and three conditions make that impossible: the target PATH resolves to no live vertex,
  the target's `:acl` denies the edge's stored caller (the #81 fan-in gate), or the nothrow
  delivery clone cannot be allocated (#477). All three are specified to drop that ONE leg while
  the write itself succeeds — correct, and previously **invisible**: a node whose target had been
  retired dropped every delivery for the rest of its life with nothing anywhere to say so. Note
  that an edge may name a target that does not exist and still be admitted, so this is reachable
  without anything being retired.

  Returns `delivery_drops_t{no_target, denied, out_of_memory}` — per cause, because "something
  dropped" is not actionable. Counted, never enforced: nothing in the library reads them, so a
  deployment decides whether to alarm. Relaxed monotonic and incremented only ON a drop, so the
  delivering path is unchanged while nothing drops — the same near-free-when-idle shape as
  `ancestor_walks()`. The three loads are not one coherent snapshot, deliberately: a lock on the
  drop path to serve a diagnostic would cost more than it tells.

- **`tr::mem::pool_source_t<Sync>` — a bounded, RECYCLING `block_source_t`** (#597,
  [ADR-0067](../docs/adr/0067-bounded-recycling-source-and-per-owner-topology.md)). Closes the
  gap between `heap_source_t` (recycles, unbounded) and `bump_source_t` (bounded, never
  recycles): a **long-lived** seam could not be bounded at all, so an 8 KiB bump source wired
  as a router's `rx` decoded six frames and rejected the next 194. Segregated free lists keyed
  on the exact `(bytes, align)` pair, with **no per-block header** — the seam's sized `release`
  makes one unnecessary. Both bounds are injected per RFC-0006: the caller supplies the slab and
  the `size_class_t` span, so neither the byte ceiling nor the class count is a constant in this
  library. `classes_used()` / `overflowed()` report what to size the span against.

  Shape chosen on a recorded trace of the seam (70,937 events): **12 distinct sizes, three
  covering 99.8 %**, so exact classes cost zero internal fragmentation and need 26,176 B where
  first-fit-with-coalescing needs 27,448 B and TLSF 28,440 B. Costs **322 B** of text on
  `riscv32-esp-elf-g++ -Os -fno-exceptions -fno-rtti`, plus a 24 B vtable.

  **Read ADR-0067 §3 before sharing one.** A `pool_source_t` is structurally the object
  ADR-0060 erratum 1 measured collapsing to ~1/15 of its single-thread rate on a 12-core host
  while the platform heap scaled. It is owned by one thread wherever it sits on a per-frame
  path; sharing behind a lock is admissible only at wiring frequency.

- **`tr::mem::sync_none_t`** (in `mem_source.hpp`) and **`tr::mem::sync_mutex_t`** (in the new
  `mem_source_sync.hpp`) — the synchronization policies for the above. The default is empty and
  compiles to nothing under `[[no_unique_address]]`; the hosted one is in its own header so
  `mem_source.hpp` stays freestanding-clean for the footprint sentinel. A policy is anything
  with `lock()`/`unlock()`, so a single-core target supplies its own interrupt-disable section.

- **`fwd_router_t::add_child` takes an optional per-child failable source**:
  `add_child(std::string name, transport_t& link, mem::block_source_t* rx = nullptr)`, stored on
  the child's `child_rx_ctx_t`. **Source-compatible** — the parameter is appended with a default,
  and a child that supplies none draws from the router's as before.

  This is what makes a bounded source *usable* on the RX path at all. The router previously held
  one `rx_` while its own class comment documented `on_frame` as firing on several transports'
  receive threads concurrently with no per-request locking — so a shared pool there would have
  put a contended lock on a deliberately lock-free path, at the 15x cost ADR-0060 erratum 1
  measured. Each transport has its own receive thread, so a source parked on the child is
  touched by exactly one. It also makes the bound **per-peer**: one noisy link can no longer
  starve another link's decode.

  Resolution is `rx_for(ctx)` — a branch on a pointer already in a register, with no lookup by
  name on the frame path.

- **`vertex_t::replace_edge(idx, subscriber_t, edge_latch_t*)` and `vertex_t::edge_replace_t`** —
  the §D.1 replace primitive. Takes the durability latch under the same single lock hold as
  `add_edge`, so a concurrent `clear_edge` cannot slip between the write and the snapshot, and
  reclaims the displaced edge's segment pin in place. It never grows `subs_`: an out-of-range
  index is refused rather than back-filled, because the index arrives off the wire.

- **BREAKING (routing addresses): a bus PEER is addressed `<mount>/<peer>/<residual>`, not
  `<peer>/<residual>` — RFC-0014 S2a (`9d038b9`).** Per-module mount routing made
  routing-address equal vertex-path, and a multi-peer child now resolves the next segment in
  **its own** peer table, eating one more segment. A dst that used to reach a CAN peer as
  `n21/a/b` must now say `can0/n21/a/b` (or the full `net/can/can0/n21/a/b` for a connection
  created through `/net`). Nothing rejects the old form — it simply stops resolving, so a peer
  goes quietly unreachable and a READ times out rather than erroring.

  This slice landed without a CHANGELOG entry, which is how it reached a downstream firmware as
  a mystery timeout (`"READ over vcan never resolved"`) and cost a 188-commit bisect to
  attribute. The commit message documented it thoroughly; the file an integrator actually reads
  did not.

- **BREAKING: `transport_vertex_t::provide_link` gains a leading `module` argument** — RFC-0014
  S2a. A staged link bypasses the connection factory, so there is no `kind` to derive the mount
  from and it must be named: `provide_link("can", "can0", tcan)`. Modules are **declared**, not
  derived (`register_module(module, kind, role)`) — a transport with both a dial and a listen
  shape is two modules (`ws-client` / `ws-server`), while a bus like CAN is one for both roles;
  an undeclared kind falls back to `<kind>-client` / `<kind>-server`, so an externally
  registered transport keeps working.

- **`graph_t::set_app_fields_static` / `vertex_t::set_app_fields_static` take a
  `tr::graph::borrowed_fields_t`** instead of a `std::span<const app_field_static_t>`
  (ADR-0058 erratum 2). **Source-compatible with every array-shaped caller**: the new type
  converts implicitly from `const app_field_static_t (&)[N]` and from `std::array`, which is
  what a `static`/`constexpr` table already is. It deliberately does **not** convert from a
  `std::vector` or a bare `std::span`.

  This closes a silent break. The previous release tightened this install's lifetime contract
  to cover the ARRAY, not just the bytes it points at — but a `std::span` binds implicitly to a
  `std::vector`, so a caller that built its table into a function-local vector kept compiling
  and began viewing freed memory. That reached a downstream firmware consumer and cost a
  188-commit bisect to find, because there was no compiler diagnostic anywhere.

  **If this stops compiling for you, you had the bug.** Give the table storage that outlives the
  vertex. A genuinely runtime-sized table — a language binding mapping a foreign POD array into
  slots, typically — opts out explicitly with `borrowed_fields_t::unchecked(span)`, which asserts
  the lifetime by hand. Note the guard rejects the container/temporary mistake, not every one: a
  block-scope array still binds, since static storage duration is not expressible as a constraint.

- **`tr::mem::block_array_t<T>::data()`** (both const and non-const), returning the contiguous
  block or `nullptr` when empty. For handing the array to a pointer/length API — the egress
  `iov` table below is the first caller. Invalidated by any growth, like every other
  contiguous container.

- **`tr::mem::bump_source_t`, `null_source()`, and `block_array_t<T>`** — the companions the
  migrated call sites need. `bump_source_t` is the nothrow twin of
  `std::pmr::monotonic_buffer_resource` over a caller buffer, with an upstream so it stays
  capability-preserving; `null_source()` is the upstream that makes the buffer a hard bound.
  `block_array_t<T>` is a nothrow growable array of trivially-copyable `T` whose growth
  returns `false`.

  `block_array_t::push_slot()` claims one uninitialized slot to fill **in place**. That is
  load-bearing, not sugar: `push_back(T{...})` on a 48-byte element materializes the
  aggregate on the stack field-by-field and reads it back as wide loads, and the
  store-forwarding stall cost **~45 % of a terminus decode while executing FEWER
  instructions** (IPC 5.0 → 2.6). It was the entire regression this change first showed, and
  five other hypotheses — modulo vs mask alignment, growth inlining, index vs pointer
  cursor, the sink's latch stores, `is_canonical_name` inlining — were each measured and
  refuted before the profile pointed here.


- **A nothrow failable-block seam: `tr::mem::block_source_t` (#551, slice 1).** New header
  `libtracer/mem_source.hpp` with `block_source_t` (`try_alloc` / `release`, both `noexcept`,
  `nullptr` on exhaustion), the default `heap_source_t`, and `tr::mem::heap_source()`.
  `graph_t` gained a THIRD, **appended** constructor parameter
  (`mem::block_source_t* ctl = &mem::heap_source()`) and a `control_source()` accessor.
  Appended, so every existing `graph_t{...}` call site — including the shipping
  `graph_t graph{&mr};` — compiles unchanged.

  Why a new type rather than reusing `std::pmr::memory_resource` with a documented
  may-return-null contract: `memory_resource::allocate` is annotated `returns_nonnull`, so
  the caller's null check is undefined behaviour and **is deleted at `-Os`/`-Oz`** —
  measured on `riscv32-esp-elf-g++ 15.2.0`, where the soft-fail branch survives at
  `-O0`/`-O1`/`-O2`/`-O3` and vanishes at the two size-optimized levels. `-Os` is what the
  reference ESP-IDF node ships, and no job executes an allocation-failure path at it (the
  one `-Os` binary CI runs, `full-node-host`, drives only the happy path).

  **As of slice 1 no call site drew from the seam**; the #588 entry above then made the
  branch-write decode its first consumer. The registration
  allocations that motivated #551 migrate next.

- **The LKV publish takes no lock when nobody is awaiting (ADR-0064 §1, #555).** A non-`STREAM`
  write now bumps `write_seq_` with one `fetch_add(seq_cst)`, reads the stripe's `waiters`
  count, and returns **without acquiring the stripe mutex** when it is zero. `#370` already
  skipped the condvar *call* on this path; the mutex itself was what remained, and measured it
  is not free — it sits immediately downstream of the `lkv_` atomic publish, so the two
  serializing regions land back-to-back on the critical dependency chain (~38 of the write's
  ~335 cycles). `inproc` measures **89.2 → 82.6 ns/op**, faster in 5 of 5 pinned interleaved
  rounds. `current_seq()` becomes lock-free as a consequence. `STREAM` roles are unchanged —
  their ring append is real state mutation and keeps the lock.

  **`write_seq_` and `vertex_stripe_t::waiters` are now atomic and part of a documented
  ordering contract**: the writer bumps the sequence *before* reading `waiters`, the waiter
  publishes `++waiters` *before* reading the sequence, both `seq_cst`. Reversing either order,
  or relaxing either access, silently reintroduces a lost-wakeup window. The argument is in
  ADR-0064 §1 and beside the code.

  Also corrects the "lock-free" language on `lkv_`: `std::atomic<std::shared_ptr<T>>` is
  lock-free *by contract* and **spin-locked in libstdc++** (`is_lock_free()` returns 0), which
  is ~77 of the remaining ~316 cycles and now the largest single term on the write path.
  ADR-0064 §2 records what a genuinely lock-free slot would take and why none was chosen yet.

- **Borrowed app-field installs now really cost zero declaration RAM (ADR-0058 erratum 1).**
  `set_app_fields_static` promised the slots would view caller flash, but the runtime still
  copied the caller's array into an owned `std::vector` — and `app_field_static_t` /
  `app_field_slot_t` were field-for-field identical, so the copy converted between a type and
  itself. Measured host-side, that vector was the **largest single resident block** on the
  borrowed path: 200 B of the 456 B a 5-field table added. **`app_field_static_t` is now an
  alias of `app_field_slot_t`**, and `app_field_table_t::slots` is a `std::span` the borrowed
  install points straight at the caller's array. Per-vertex live bytes for a 5-field borrowed
  table drop **592 → 392 B (11 → 10 allocations)**; the owning install is unchanged, and the
  struct does not grow (the owning copy moves to `unique_ptr<slot[]>`, which with the span is
  the size the vector was on host and rv32 alike). Gated by the `vertex_app5_static` row.

  **⚠ Stronger caller contract.** The runtime now views the **array**, not merely the
  `name`/`descriptor` bytes it points at — so a `set_app_fields_static` caller must keep the
  array itself alive for the vertex's lifetime. Pass a `static`/`constexpr` array; a stack
  array that previously worked by accident will now dangle. Wire-invariant (`:schema` serves
  identical bytes), so no RFC.

- **Control-plane serialization — `fwd_router_t` and `transport_vertex_t` each gain an internal
  mutex (ADR-0063 §3).** `transport_vertex_t` had **no synchronization at all**, yet the graph
  invokes its connection factory *outside* `map_mutex_`, on whichever transport's receive thread
  delivered the CREATE. With two transports that is two threads, so concurrent `make_connection`
  calls raced `conns_` / `pending_links_` (and the unlocked `settings_of` / `link_of` readers
  raced the insert's rebalance), while `fwd_router_t::add_child` raced on the registry's
  scan-then-append — two writers could be handed the **same empty slot**, silently losing a
  child — and on the `child_rx_` deque spine. Now serialized. **The forward and delivery paths
  take no lock and are unchanged** (ADR-0038 §3). Lock order, where more than one is held:
  `transport_vertex_t` → `fwd_router_t` → `graph_t::map_mutex_` → the vertex stripe. Cost is
  ~4 B static per lock plus a FreeRTOS mutex allocated on first lock — one-time, not per
  connection. ADR-0063 originally specified an arch-selected sync *trait* for this; its
  Erratum 1 records why that was withdrawn (it was never built, it cannot wrap a section that
  blocks on sockets and `map_mutex_`, and a spinlock there risks unbounded priority inversion
  on single-core FreeRTOS).

- **`child_registry_t::child_t::multi_peer` is now `std::atomic<bool>`.** `add` **rebinds** an
  existing slot on the tombstone-reuse path that create/remove churn takes constantly, and that
  rebind wrote this field while the lock-free mount descent read it — a genuine reader-vs-writer
  data race that the atomic `link` did not cover. Confirmed under TSan, independently of the
  locks above: with the locks in place and this field left plain, the race still reports.

- **Connection teardown — `child_registry_t::erase`, `fwd_router_t::remove_child`,
  `transport_vertex_t::remove_connection` (#494).** The FWD child registry was add-only, so a
  retired connection left a dangling `name → transport_t*` — latent while removal had no wire
  path, a use-after-free once RFC-0014's remove-half drives create/remove churn. `erase`
  **tombstones in place** (nulls the slot's link, keeps its NAME) rather than erasing from the
  vector, so a concurrent lock-free reader's iteration stays valid; a later `add` of the same
  NAME reuses the tombstone, so churn on a stable name set does not grow the table.
  `remove_connection` sequences un-route → `retire()` the vertex → destroy the owned socket. The
  eviction hook is **removal, not departure**: `link_down` alone remains correct for a link that
  merely dropped, since a DIAL connection's vertex outlives its socket and self-heals.
  `remove_connection` is owner-internal — the RFC-0014 `NAME`-write dispatch (S2b) is what will
  expose it to the wire. `child_registry_t::size()` now counts slots including tombstones;
  `live_size()` counts those that still resolve.

- **Link-liveness enum — RFC-0014 S1 (`tr::net::link_state_t`, #492).** A connection
  vertex's stored value is now the six-state liveness enum
  (`DORMANT`/`DIALING`/`RECONNECTING`/`UP`/`LISTENING`/`BIND_FAILED`, RFC-0014 §4) rather
  than a binary up/down byte. `conn_settings_t` gains `backoff_ms` and
  `connect_timeout_ms` (config keys `backoff` / `connect_timeout`), parsed now but
  consumed by the S5 liveness engine that lands later. The state remains manually driven
  in S1: a config-constructed socket self-reports `UP` (DIAL) / `LISTENING` (LISTEN) at
  creation; the engine becomes the sole writer of the DIAL transitions in S5. The 1-byte
  wire encoding (table order, `DORMANT = 0x00` preserving the old "down") is the reference
  encoding until the S7 conformance vectors make it normative (the RFC defers the byte
  clauses to #492).

- **`route_handle_t::link_count()` (#488).** A diagnostic accessor returning the number of
  live per-link table shells in the compaction registry — the observable that `clear_link`
  now returns to steady state (see Fixed).

### Changed

- **Conformance vector `fwd/fwd-routed-multihop` is renamed `fwd/fwd-routed-mount-residual`;
  a genuine two-mount vector `fwd/fwd-routed-two-mount` is added (#419).** No public C++ API
  moves, but the conformance corpus is normative-by-incorporation (ADR-0007), so the rename is
  recorded here. **The renamed vector's bytes are byte-for-byte unchanged** — the maintainer
  ruling (2026-08-02) is that they were always correct under strip-K mount routing
  (RFC-0014 §S2a / ADR-0061): `dst=/net/board/can0/ow/sensor` parses as ONE hop — the mount key
  `net/board/can0` consumed as a whole run, residual `ow/sensor`. Only the name and the
  `description.md` prose were stale artifacts of the pre-S2a two-hop reading. The new
  `fwd-routed-two-mount` carries `dst=/net/uplink/b/net/uplink/c/sensor/temp` — a `dst` crossing
  TWO mounts — and is bound behaviourally by the new `core/tests/fwd_two_mount_test.cpp`
  (`ctest -R fwd_two_mount`), the first FWD test in the tree with more than one forwarder: three
  in-process `fwd_router_t` nodes chained by loopback link pairs, wired through the production
  `transport_vertex_t` `:children[]` SPEC door, asserting `strip_k = 3` at each hop and the
  terminus delivery. Corpus: 50 → 51 vectors, all three cores green.

- **Conformance vector `fwd/fwd-src-accumulated`'s BYTES are rewritten (#419) — the first time
  any vector's bytes have changed.** The corpus is normative-by-incorporation
  (ADR-0007) and `v1.md` §conformance is explicit that *adding* a vector is free while
  *changing existing bytes* is a spec change, so this landed only under a second, explicit
  maintainer ruling (2026-08-02) on the still-`DRAFT` protocol — recorded here because any
  implementation pinned to the old bytes will now fail the harness. Old:
  `FWD{ op=READ, dst=/can0/ow/sensor, src=/via_board/via_net/reply-ep }`, 77 B, `0f4049…`.
  New: `FWD{ op=READ, dst=/net/uplink/d/sensor/temp,
  src=/net/downlink/a/net/downlink/cli/reply-ep }`, 119 B, `0f4073…`. The old frame was
  **pre-S2a and did not compose**: under the shipped mount routing a forwarder consumes and
  prepends a whole three-segment `net/<module>/<name>` run, so a `src` grown by two hops is six
  segments, never the two bare names `via_board`/`via_net` — neither of which is a mount key at
  all. The name is kept: the vector still shows exactly what it always claimed, `src`
  accumulating mid-route. Now bound behaviourally by `core/tests/fwd_two_mount_test.cpp`'s hop-2
  probe, which asserts that same `src` byte-exactly out of the production router. Corpus stays
  at 51 vectors; cpp/ts/rust green.

- **Conformance vectors `fwd/fwd-reply-result` and `fwd/fwd-reply-error`'s BYTES are rewritten
  (#419) — maintainer ruling (c), 2026-08-02, the same instrument and the same defect as the
  entry above.** These two were the residue that ruling (b) left: they carried
  `dst=/via_board/via_net/reply-ep`, the identical pre-S2a accumulated route, in the two vectors
  that show a REPLY retracing one. Recorded here because any implementation pinned to the old
  bytes will now fail the harness.
  - `fwd/fwd-reply-result`: old `FWD{ op=REPLY, dst=/via_board/via_net/reply-ep, src=/sensor,
    kind=RESULT, VALUE u32=1234 }`, 76 B, `0f4048…` → new
    `FWD{ op=REPLY, dst=/net/downlink/a/net/downlink/cli/reply-ep, src=/sensor/temp,
    kind=RESULT, VALUE u32=1234 }`, 110 B, `0f406a…`.
  - `fwd/fwd-reply-error`: old same route with `kind=ERROR, STATUS{ERROR{VALUE u16=0x0020}}`,
    82 B, `0f404e…` → new same corrected route, 116 B, `0f4070…`.

  Both now depict **one explicit point**: the reply exactly as the terminus C of
  `fwd/fwd-routed-two-mount`'s route emits it, before any forwarder has consumed a mount run —
  RESULT and ERROR being the two sides of the same frame. That is adjudicated from the code, not
  chosen: `op_resolve_walk.hpp`'s `assemble`/`assemble_error` splice the request's two routes
  **swapped and verbatim** (`reply dst = req.src`, `reply src = req.dst`), so the reply `dst` is
  necessarily the accumulated `src` `fwd/fwd-src-accumulated` carries, in whole
  `net/<module>/<name>` mount runs — which is exactly what lets `route_fwd_forward` walk it home
  by the same op-agnostic strip-K descent. `kind`, the VALUE payload and the RFC-0002 §C ERROR
  identity are untouched: only the route was wrong. Bound behaviourally by
  `core/tests/fwd_two_mount_test.cpp` (the hop-2 probe pins the request `src` these vectors'
  `dst` mirrors; the terminus leg asserts the REPLY arrives with `dst` consumed to `/reply-ep`)
  and `core/tests/op_resolve_test.cpp` (the swap and the `0x0020 tr::path::not_found` identity).
  Corpus stays at 51 vectors; cpp/ts/rust green. **With rulings (b) and (c) both executed, no
  route-bearing conformance vector carries the pre-S2a form any more.**

- **`op_resolver_t`'s `flat` now bounds the SPAN (arena) tier too (#801).**
  `core/include/libtracer/op_resolve.hpp`, `core/include/libtracer/fwd_router.hpp` — **no
  signature changes**; what changed is which allocation the already-public `flat` parameter
  covers, which is why it is documented here. `arena_node::own_wire` — the ADR-0041 §2 ownership
  copy of a borrowed arena span, and the *only* site the span tier allocates at — drew from
  `view::over_bytes`'s global heap. It now takes the `over_bytes(bytes, backend)` overload #793
  added, carried by the same per-resolve seam the rope tier uses. This was the tier that mattered
  most in practice: a synchronous CAN/UART child forwards a **contiguous span** inline on its
  receive (ADR-0038), so the MCU terminus took the unbounded copy on its *ordinary* WRITE, not on
  an exotic fragmented one — and which tier runs is decided by the delivering transport, so a
  stored value's provenance depended on the link it arrived over. A refusal answers
  `std::nullopt` → the empty view the walk's existing empty-value guards already read as
  `BACKPRESSURE`; `arena_node::spans_intact()` deliberately stays a constant `true`, because an
  arena span is borrowed from the frame and a refused allocation cannot shorten one. The backend
  travels as a `resolve_node` argument rather than as a node member, so `arena_node` — copied by
  value throughout the walk — stays two words wide. **Default unchanged** (the global heap), and
  25 of the library's 27 object files `cmp` byte-identical to `origin/main` — only
  `op_resolve.cpp.o` and `op_resolve_view.cpp.o`, the two TUs that instantiate the walk, differ.
  Covered by
  `core/tests/terminus_flatten_backend_test.cpp`: an exact-size seam instrument, a
  slab-containment *provenance* assertion on the stored value, a READ control that must draw
  nothing, a refusing-backend case and a mutation-aware sweep. Reverting the site reddens **8** of
  the new checks and takes the seam count to zero.

- **`op_resolver_t` takes the flatten backend, so the TERMINUS rope flattens are bounded too
  (#766).** `core/include/libtracer/op_resolve.hpp`.
  `explicit op_resolver_t(graph_t&)` gains a second, defaulted parameter:
  **`explicit op_resolver_t(graph_t& graph, mem::mem_backend_t* flat = &mem::heap_backend())`**.
  Every existing call site compiles unchanged and the default is the global heap, so an
  un-injected node is byte-identical to before. (At the time of #766 the span (arena) tier drew
  from this parameter not at all; #801, above, put its one allocating site on it.)
  `fwd_router_t` now passes its
  own `flat` down, which closes the #730 gap this issue was split out for: the resolver's rope-tier
  flattens — `view_node::ensure_cache` (the per-node contiguous span every `wire()`/`body()` read
  of a multi-link TLV materializes) and `view_node::own_wire` (the ADR-0053 ⑤ ownership flatten) —
  took `rope_t::materialize`'s default backend, so a bounded node that had injected `mr`, `rx`,
  `flat`, `ctl`, `value_backend` and the transport-receive backend at one slab **still allocated on
  the global heap** the moment a peer sent a fragmented terminus request. Peer-drivable, and on
  `-fno-exceptions` the `abort()` the seam programme exists to remove. The honest sentence is now
  **all rope flattens on the forward AND terminus paths draw from the injected seam**; `flat` still
  does not cover what is not a rope flatten (the arena is `rx`'s, the reply head segment is
  neither's).

  A refused terminus flatten is answered **by value**, never by reading a short span: the shared
  resolve walk carries a sticky per-call `spans_intact()` on its node-reader concept (a constant
  `true` on the span tier, so the checks fold away on the MCU terminus) and answers an addressed
  `kind=ERROR STATUS{BACKPRESSURE}` reply — or, when the refusal hit the reply's OWN route bytes
  and no trustworthy address remains, a `BACKPRESSURE` status the router drops. Never a `RESULT`
  reply built on an empty span, never a truncated route, never a stored value. Covered by
  `core/tests/terminus_flatten_backend_test.cpp`: the seam is proved consulted (`served() > 0` —
  zero before this change), the RAM claim is measured with a counting global `operator new`
  (18 vs 24 calls for the same 4-link `FWD{READ}` with `flat` on a static-slab pool vs the heap),
  and a sweep moves the refusal point across every flatten one request makes and requires each
  outcome to be a drop or an addressed `BACKPRESSURE`. Ablated both ways: re-pointing the two sites
  at the default heap reddens 8 checks, and deleting the walk's guards reddens the sweep with a
  `kind=RESULT` answer built on a short span.

- **The owner-declared pin knob is renamed to what its value became (#774).**
  `core/include/libtracer/graph.hpp`, `vertex.hpp`.
  `graph_t::set_store_ref_min_bytes(vertex_handle_t, std::uint32_t)` /
  `graph_t::store_ref_min_bytes(vertex_handle_t)` become
  **`graph_t::set_pin_payload_ratio(vertex_handle_t, std::uint32_t k)`** /
  **`graph_t::pin_payload_ratio(vertex_handle_t)`**; the extension-block member
  `vertex_ext_t::store_ref_min_bytes` becomes `pin_payload_ratio`. **The old names cease to
  exist** — no alias, no deprecation shim, so a stale call site is a compile error rather than
  a silent misconfiguration. The u32 layout, the storage class, the owner-side home, the
  absence of any wire surface, the `0` default and the non-inheritance (RFC-0022 §3.F) are all
  **unchanged**.

  The rename is not cosmetic: since §6's bench landed (#758, PR #771) this u32 has held the
  RFC-0022 §3.D amplification ratio `K` — the store pins iff `payload_bytes * K >=
  segment_bytes` — while the name still said *minimum bytes*, the absolute-threshold predicate
  the bench refuted. An owner writing `4096` expecting "pin only payloads ≥ 4 KB" was instead
  asking for "pin any payload whose 4096x amplification clears the segment", which at large
  segments is close to the opposite. Per RFC-0022 Amendment 2 the shipped default on both
  targets remains the sentinel `tr::graph::kPinNever` (0), so nothing pins unless a deployment
  declares a non-sentinel `K`; the per-vertex value overrides `config_t::kPinPayloadRatio` and
  exists so §6-style measurement arms rotate inside one process.

- **The mount WIDTH bound is lifted — one registry pass, any width (#523, #765).**
  `core/include/libtracer/child_registry.hpp`, `fwd_frame_view.hpp`, `fwd_router.hpp`,
  `route_handle.hpp`. A mount key of **any** number of segments now registers and resolves; the
  1..3 bound is gone and `tr::net::kMountPeekMax` is **deleted**, not raised. The descent is
  INVERTED to a single pass: `child_registry_t::longest_prefix` walks the table ONCE, matching
  each slot against the prefix of that slot's own `seg_count` (a new `child_t` field), so it is
  O(N) in the table and independent of width. The `k = W..1` retry loop and
  `child_registry_t::by_segments` are gone with it.

  **API changes, all source-compatible except where noted:**
  - `fwd_router_t::add_child` returns **`bool`** instead of `void` — `false` ⇔ the name is
    unaddressable and NOTHING was registered. Deliberately not `[[nodiscard]]`, so existing
    call sites compile and behave unchanged. The check is ALWAYS ON, replacing a debug-only
    `assert` that compiled out under `NDEBUG` and therefore left every release build with no
    bound at all. What it refuses is only what no address could ever name: an empty name, a
    name with an empty segment, or one wider than `graph::kMaxSegments` — the path-depth
    budget being the ONLY real bound on mount width. `false` ALSO covers the registry refusing
    to grow: `child_registry_t::add` now reports its soft allocation failure instead of
    swallowing it, and `add_child` refuses BEFORE it wires the link's receiver — so a node
    that cannot allocate a registry chunk gets no child rather than a GHOST one, audible on
    its transport and resolvable by no `dst` (`core/tests/mount_add_oom_test.cpp`).
  - `child_registry_t::add` returns **`bool`** instead of `void` — `false` ⇔ no slot could be
    appended and NOTHING was registered. Also not `[[nodiscard]]`, so control-plane call sites
    that ignore it are unchanged.
  - `tr::net::kMountPeekMax` — **removed.**
  - `tr::net::peek_fwd_dst_segs` — **removed**, replaced by `tr::net::peek_fwd_dst` (opens the
    `dst` window, materializes nothing) plus `tr::net::dst_seg_walk_t` (reads leading segments
    on demand). Nothing on the forward path is sized by mount width any more: the walk's state
    is a cache of `tr::net::kDstSegCacheSlots` offsets — one cache line, from the existing
    `kCacheLineBytes` config — and re-reads beyond it, so a 33-segment mount costs the router
    no more stack than a 1-segment one.
  - `child_registry_t::by_segments` — **removed** (it existed to serve the width loop). Use
    `longest_prefix`, which answers the routing question directly.
  - `handle_binding_t` / `resolved_binding_t` gain `mount_gen`; `child_registry_t` gains
    `mount_generation()`.

- **Label bindings are stamped with the mount shape (#765).** A binding records where an
  address SPLIT into "local mount" and "remote residual". Registering a deeper mount moves that
  split, and nothing noticed: a full `FWD` resolved against the new mount while a `COMPACT`
  riding the old label still used the old one — the two planes disagreeing about the same
  address, silently. Until this change that was unreachable only because NEITHER plane could
  reach a deeper mount, which the width lift ends. `child_registry_t::mount_generation()` is
  bumped on every registration and teardown; a binding carries the value it was resolved
  against and is validated on use, and a mismatch takes the SAME RFC-0004 §E.1 self-heal an
  unknown label takes (drop, fire `on_stale_label`, `HANDLE_NACK`, re-advertise). Third
  validate-on-use stamp, beside `graph_t::retire_generation` and the registry tombstone — no
  second invalidation mechanism, no new error code.

- **`kMaxSegments` repriced 32 → 255 (RFC-0023, accepted; #767).** `core/include/libtracer/path.hpp`
  — a **monotone widening** of `path_t::parse`: every path that parsed before still parses, and a
  33–255-segment address that used to answer `INVALID_PATH` is now legal. The 32 was inherited
  from the extraction (ADR-0001) as a string-parser guard and was never priced; 255 is chosen so
  every per-segment quantity (count, slot index, table dimension) stays `u8`-representable.
  **Nothing in `core/` is dimensioned by the constant** — `segments_` is already a `std::size_t`,
  the parse-time reserve is keyed to `kMaxPathBytes`, and the one cap-sized scratch
  (`core/src/fwd_router.cpp`) is keyed to `kMaxSegmentBytes` and a fixed slot count — so the
  static-RAM delta is **zero by construction** (RFC-0023 §4.4, re-verified on this tree).
  (RFC-0023 as accepted named that scratch `kMaxSegmentBytes × kMountPeekMax`, which was its
  shape at the time; the #523 lift in this same release deletes `kMountPeekMax` and shrinks the
  scratch to `kMaxSegmentBytes × 2` — two stitch slots, a transient and a retained. The RFC's
  own text is left as accepted; the conclusion it reaches — nothing is dimensioned by
  `kMaxSegments` — is only more true afterwards.) Under the current
  NAME-TLV body encoding each segment costs `4 + len`, so the **1024-byte `kMaxPathBytes` cap
  binds first at 204 segments** and the count clause cannot fire; it becomes binding only under
  RFC-0018's packed body. The observable widening today is therefore 32 → 204.
  `kMaxSegmentBytes`, `kMaxPathBytes` and `kMaxFieldDepth` are unchanged.

- **BREAKING: `fwd_router_t` takes a fourth injection — the `flat` byte backend every rope
  flatten it performs draws from (#730).** The constructor is now
  `fwd_router_t(graph, mr = get_default_resource(), rx = &heap_source(), flat = &heap_backend(),
  max_label_bindings_per_link = 0)`; `flat` is inserted BEFORE `max_label_bindings_per_link`, so a
  call site that passed that ceiling positionally must move it one place right (a type error, not a
  silent misbind). Every other call site is unchanged, and the default reproduces the previous
  global-heap behaviour byte for byte. The router's four `materialize()` sites — the ingress
  `ADVERTISE` route and `COMPACT` payload sub-rope flattens, the cold bus-name rejection flatten,
  and the per-delivery egress `COMPACT` flatten — all took `rope_t::materialize`'s DEFAULT
  heap backend, so a bounded node's memory bound did not cover any of them however much it
  injected.

  **The bound was the smaller half.** Two of those sites did not check their result, and an empty
  flatten is not a visibly failed one: `view::over_bytes` maps an empty span to an ENGAGED-empty
  optional by design, and `graph_t::write` stores it and reports success. So a heap exhaustion
  during the ingress `COMPACT` flatten REPLACED the subscriber's last-known value with nothing,
  fired the delivery callback, and reported success — silent corruption, indistinguishable
  downstream from a legitimate empty write. Both unguarded sites now answer a refused flatten by
  value: the `COMPACT` drops the delivery (the vertex keeps its last-known value) and the
  `ADVERTISE` binds no label (the peer's subsequent `COMPACT`s draw the ordinary `HANDLE_NACK`
  self-heal). The guard could not have shipped without the seam — with every site on the global
  heap there was no way to make a flatten fail, and `core/tests/fwd_flatten_backend_test.cpp` is
  what the seam bought: an injected backend that refuses on command, and an ablation proving each
  guard fails without it.

  **Contract corrections, filed against the merged change by an adversarial verify pass.** The code
  is unchanged; four claims written around it were wrong and are now narrowed.

  - **`flat` MUST be thread-safe** — the same obligation `graph_t`'s `value_backend` carries
    (ADR-0060 §2), and it was missing from `@param flat`, which said only "must outlive the router".
    Three of the four sites run on a transport child's receive thread (several children receive
    concurrently) and the fourth on the writer thread, and a `segment` self-routes its reclaim on
    whichever thread drops the last reference. A bare `mem::pool_t` is **not** thread-safe — plain
    `std::size_t` free-list head and count, no lock, no atomic — and the ESP32 recipe in
    `docs/interop/esp32-production-node.md` shipped exactly that. It now injects `heap_backend()`
    for both byte-buffer seams and says why: `sync_pool_t` is the only synchronised pool in the
    tree and it is a spinlock, wrong for a single-core target, and the interrupt-disable variant
    ADR-0060 §2 names is unbuilt.
  - **`flat` bounded the router's OWN four flattens, not "every flatten the router performs"** — the
    terminus resolver's rope-tier flattens never saw it and still drew from the global heap.
    Measured: with `flat` armed to refuse everything, a 4-link `FWD{READ}` consulted it zero times
    and made 20 global-heap `new` calls. Tracked as **#766** and **since closed** (see the
    `op_resolver_t` entry under Changed, above): the router hands `flat` to its resolver, and the
    header, the source comment, `docs/design/allocation-and-backpressure.md`, the fwd-router module
    page and the ESP32 recipe now say all rope flattens on the forward and terminus paths.
  - **The bus-name rejection flatten is now exercised.** It was listed as covered by
    `fwd_flatten_backend_test.cpp` and was not — reverting both halves of the site left the suite at
    72/72. It has its own case, which asserts `refusals() > 0` first, and reverting the site's seam
    fails it.
  - **The `ADVERTISE` `empty()` early-out is no longer claimed as a proven guard.** It is redundant
    with the `wire::decode` on the next line and its removal is unobservable — honestly reported at
    the time, then pinned as a citation anchor and cited as the line producing the drop. The anchors
    now pin the three flatten SEAMS (which the test does prove) plus the one guard that is
    independently observable, and both redundant early-outs say plainly in code that they are
    redundant early-outs.

- **BREAKING (RFC-0022 §3.B): `tr::graph::settings_t` and `kDefaultSettings` are DELETED, and
  `register_vertex` / `try_register_vertex` / `register_vertex_key` lose their fourth parameter.**
  The type is removed, not shrunk. Four of its seven knobs (`reliability`, `priority`,
  `deadline_ns`, `queue_max_bytes`) were inert — writable, readable, consumed by no code;
  `durability` describes a *delivery relationship* and moved to the subscription
  (`delivery_policy_t::kDurabilityRequest`); the two survivors are construction parameters, not
  QoS, and became owner-side declarations (above). Nothing is inherited (§3.F): there is no
  ancestor walk, no cached ancestor reference, and no propagation question when a parent's
  configuration changes after its children exist.

  `graph_t::settings(vertex_handle_t)` and `vertex_t::settings()` are removed with it. Code that
  passed a `settings_t` no longer compiles; that is deliberate — a silent behaviour change would
  be worse, since four of the fields never functioned and the other three moved.

  **A vertex-RAM win falls out of it.** `adopt_identity`'s extension-block gate loses its
  `settings == kDefaultSettings` term, so **strictly more vertices stay extension-less than
  before**: REGISTRATION can no longer force the cold block. The caller's `settings_t` was copied
  onto the new vertex at registration time and never consulted afterwards — so removing the
  parameter removes the whole mechanism. Where a non-default
  `settings_t` passed to `register_vertex` used to materialise a whole `vertex_ext_t` (120 B on
  x86-64) on the new vertex, a declaration now reaches exactly the vertex it names and costs
  nothing anywhere else.

- **BREAKING (RFC-0022 §4): the whole `:settings.<knob>` write surface is REMOVED.** All seven
  historical names — `reliability`, `priority`, `durability`, `deadline_ns`, `queue_max_bytes`,
  `history_keep_last`, `store_ref_min_bytes` — answer `SCHEMA_NOT_FOUND`, the honest answer and
  the one an unsupported field already gives. The answer is **caller-independent**: an unknown
  core-namespace NAME resolves to nothing before any ACL gate, so a denied caller sees
  `tr::schema::not_found` and never `tr::access::denied`. **There is no deprecation window:** the
  protocol is DRAFT, and of the seven only three ever drove behaviour — none of them as remotely
  writable QoS ([#756](https://github.com/avatarsd-llc/libtracer/issues/756)). `settings.app.*`
  writes (RFC-0010 §A) are untouched.

- **BREAKING (RFC-0022 §4): the `:schema` and bare-`:settings` reads keep their SHAPE and lose
  their KNOBS.** The bare `:settings` read becomes `SETTINGS{ [NAME "app" SETTINGS{…}] }` — the
  reserved `app` subkey and RFC-0010 §A.4's single-traversal renderer contract both survive, and a
  vertex with no declared app fields reads an **empty** `SETTINGS{}`, which is honest rather than
  absent. `:schema`'s synthesized protocol part becomes `SETTINGS{}` — an empty enumeration, and
  therefore for the first time a **complete** one. `:schema` previously advertised `deadline_ns`
  (u64), which nothing consumed, and omitted `store_ref_min_bytes`, which the write path reads on
  every write, so the reported set was not even a subset of the working set: that dissolves
  [#706](https://github.com/avatarsd-llc/libtracer/issues/706) rather than fixing it.
  `:settings.app` and `:settings.app.<name…>` are unchanged. The `tlv-types/point-schema-app` and
  `field/field-nested` conformance vectors were regenerated (the latter now spells the two-level
  field with the surviving `app` subkey); six new vectors were added under `subscriber/`,
  `settings/` and `stream/`.

- **BREAKING (RFC-0022): the transient-local durability latch is now the SUBSCRIBER's request.**
  It fires when *that* subscription set `durability_request`, not when the producer carries a
  flag. This changes which subscribers are latched: a producer's `durability = 1` used to replay
  its last value to **every** subscriber of that vertex, including ones that never asked, and
  there was no way to decline. A producer that relied on the flag must now let its consumers ask
  (they are the ones who know whether they want the replay). ADR-0049's one-door decision is
  unaffected — the latch still fires at the single admission step, for every door.

- **TypeScript client: `encodeSubscriber` / `LibtracerClient.subscribe` take an optional
  `deliveryPolicy`** (`SubscriberOptions.deliveryPolicy`, with the `DELIVERY_DURABILITY_REQUEST`
  constant exported). Omitted or `0` emits no `SETTINGS` child at all, so existing callers produce
  byte-identical frames.


- **BREAKING: the derived `"<kind>-client"` / `"<kind>-server"` module name is gone (#621,
  ADR-0073 §4).** `transport_vertex_t::module_for` no longer invents a module for an undeclared
  *(kind, role)* pair — it returns `result_t<std::string>` and answers `SCHEMA_NOT_FOUND`
  (previously `std::string`, always synthesizing), and creation with an unregistered kind now
  fails with `SCHEMA_NOT_FOUND` (the unknown-SPEC-`type` convention) instead of silently
  mounting under a path segment core picked. `register_module` now returns `result_t<void>` and
  gates the name with the shared ADR-0073 §1 segment predicate (`tr::graph::valid_segment`) —
  a reserved-character, empty, or oversized module name answers `INVALID_PATH`. The consumer
  fix is one explicit `register_module` call per module.

- **BREAKING: linking a built-in transport no longer registers its module names (#621,
  ADR-0073 §4).** `register_udp_transport` / `register_tcp_transport` / `register_ws_transport`
  (and therefore the default `transport_vertex_t` ctor) register only the transport *factory* —
  never a module name. The application declares each module under a name IT chooses via
  `register_module`; the built-ins now export *suggested*-name constants
  (`kUdpClientSuggestedModule`, `kUdpServerSuggestedModule`, `kTcpClientSuggestedModule`,
  `kTcpServerSuggestedModule`, `kWsClientSuggestedModule`, `kWsServerSuggestedModule` in their
  transport headers) an application may pass. `/net` remains only the constructor-default
  root — a documented recommendation, not a library rule.

- **A bus link's connection NAME is no longer a routable next-hop (#741, ADR-0073 §3,
  RFC-0020).** An inbound FWD whose `dst` routed THROUGH a multi-peer link's own
  `net/<module>/<name>` mount with a residual naming no current peer fell through to the bus
  transport's `send()` — a broadcast to every open peer, drawing N replies for one directed
  request and scrambling FIFO reply correlation (the #409 failure). The forward path now
  REJECTS that hop: a single directed `FWD{REPLY, kind=ERROR}` with
  `STATUS{ERROR{tr::path::invalid (0x0021)}}` back along the accumulated `src` (drop by value
  for a malformed frame or a REPLY, matching the terminus resolver's split), and `on_advertise`
  binds nothing for such a route (the peer's COMPACTs draw the ordinary HANDLE_NACK).
  Wire-visible behavior change; a `dst` naming the mount exactly (the connection vertex) and
  peer-directed hops (`/net/<module>/<name>/<peer>/...`) are unchanged. Fan-out remains the
  subscription plane's.

- **Bus-accepted peers are named `p<slot>` (#426, ADR-0073 §2).** The ws and tcp multi-peer
  listeners named an accepted session `<ip>:<port>` — two reserved characters, so a peer was
  enumerable in the synthesized `:children[]` but addressable by no conforming client, and the
  delivery tag tainted every accumulated return route. The routable NAME is now the slot index
  (`p0`, `p1`, …) — a pure function of the slot, stable across recycling; the `<ip>:<port>`
  string is transport-diagnostic only and no longer appears anywhere in the graph. Observable
  name change; `enumerate_peers` / `peer_link` / the peer-named delivery tag all carry the new
  spelling. A bus peer name identifies a session, not a device.

- **A rebind of a live connection name no longer touches the published mount run (#684, ADR-0072
  §4).** `child_registry_t::add`'s rebind branch move-assigned `mount_tlv` while the forward
  path may read it as a span on a transport receive thread — a use-after-free whose symptom is
  a corrupted mount prefix on an emitted frame. The bytes were identical anyway (the encoding is
  a pure function of the slot's key); the member is now documented immutable-after-publish, the
  rebind updates only `multi_peer`/`link`, and a debug assert pins the purity invariant. No
  signature change; the reconnect path drops one alloc+free.

- **A peer-supplied child name must pass the segment predicate (#688, ADR-0073 §1).** The wire
  creation path (`graph_t::create_child`) now rejects a SPEC `name` containing a reserved
  character (`/ : . * ?`) or exceeding `kMaxSegmentBytes` with `INVALID_PATH` — the same answer
  `path_t::parse` gives the same bytes. Previously the name was checked only for non-emptiness,
  so a peer could register a vertex that is enumerable but addressable by no conforming client.
  **New public `tr::graph::valid_segment(std::string_view)`** (path.hpp) is THE shared segment
  predicate; both tiers call it, so they cannot drift. Wire-visible: a create that used to
  "succeed" with an unaddressable name now errors.

- **A write to a vertex nobody subscribes to no longer takes the vertex lock stripe (#635).**
  `graph_t::fan_out` gated `snapshot_edges` on nothing, so every write acquired the stripe mutex
  whether or not an edge existed — and a stripe is shared by `kVertexLockStripes` vertices, so two
  unrelated vertices serialised against each other on a hash collision alone. RFC-0005's
  near-free-when-idle promise was already kept this way by `mark_pending` / `clear_pending`;
  `fan_out` was the write-path verb that did not keep it. **New `vertex_t::own_subs_ordered()`** —
  the same count as `own_subs()` under `seq_cst`, and the only read that may be used to SKIP a
  fan-out. **`vertex_t::bump_own_subs` is now `seq_cst`** rather than relaxed; it is the subscriber
  half of a Dekker pair with that read, and subscribe is control-plane-cold. Behaviour is
  unchanged: the count now rises *before* the slot it stands for, which is what keeps a write that
  races a subscribe from being lost by the new gate. Measured at **×10.5** aggregate write
  throughput at 24 threads on distinct vertices sharing a stripe (9.30 → 97.73 M writes/s,
  median of 11 interleaved pairs), with the fan-1 arm flat at ×0.99–1.14 as the control.

- **`wire::path_key` returns `std::optional<std::vector<std::byte>>`** and rejects a `PATH` whose
  children are not all `NAME`. Two callers updated. Returning `nullopt` rather than an empty vector
  is deliberate: `graph_t::find_ptr` walks segments from the root, so an **empty key resolves the
  ROOT vertex** — an empty-key rejection would have turned #681 into a misroute to `/`.

- **`tr::net::kFwdMaxIov` is now a structural `9`, counted from `fwd_rebuild_t::gather`'s emit
  sequence, rather than `6 + 2 * kMountPeekMax` (= 14).** The `2 * kMountPeekMax` term described a
  header-and-bytes pair per prepended mount segment; **that emission has not happened since #508**,
  which made the mount run one precomputed span. The constant was therefore over-provisioned by 5
  and — the part that mattered — tied to a mount width the region count had long been independent
  of. Callers reading it as a buffer size get a smaller, exactly-fitting bound; the contiguous
  forward hop's stack array shrinks by 5 spans (80 B on a 64-bit host). No behaviour change: the
  emitted region count is unchanged.

- **`route_handle_t` and `fwd_router_t` take an optional per-link binding bound (#603).**
  `route_handle_t(mr, max_bindings_per_link = 0)` and
  `fwd_router_t(graph, mr, rx, max_label_bindings_per_link = 0)`; `0` keeps the prior
  unbounded behaviour, so every existing call site is unchanged. `route_handle_t::bind_ingress`
  and `record_egress` now return `[[nodiscard]] bool` — `false` means the link's table was at
  its bound and nothing was recorded. New `route_handle_t::refused_bindings()` counts them.

- **`route_handle_t::alloc_label` and `ensure_egress` now report label-space exhaustion**
  instead of wrapping. `alloc_label` returns `0` (the reserved "none") once a link has issued
  1..65535; `ensure_egress` returns `{0, false}` and records nothing. Callers **must** treat
  `0` as "cannot compact" and never stamp it on a frame — `fwd_router_t::advertise` already
  documented `0` as its failure return, and now uses it for this case too.

- **Configuration is one named type: `tr::graph::default_config_t`, bound by `using config_t`**
  ([ADR-0070](../docs/adr/0070-configuration-is-a-named-traits-type.md)). Every compile-time knob
  is a member; the loose names (`kVertexLockStripes`, `lkv_slot_t`, …) remain and are **derived**
  from it, so no call site moved. An application declares its own by inheriting
  `default_config_t` and overriding what differs. **Verified byte-identical codegen** against the
  previous shape — same disassembly and same section sizes for `core/src/graph.cpp` on host
  x86-64 `-O2` and rv32 `-Os`.

  It is bound **once**, not threaded as a template parameter. ADR-0070 supersedes ADR-0068 §2's
  `basic_graph_t<config_t>` plan on measurement: a parameter is latency-neutral by construction,
  its one unique capability (two configs per binary) forks the process-global stripe and hazard
  tables and so costs RAM, and an app-declared traits type cannot reach the library's
  out-of-line TUs.

- **The `sizeof(vertex_t)` RAM-diet gate moved from `vertex_size_test.cpp` into `vertex.hpp`**,
  keyed on `config_t::kMaxVertexBytes{64,32}`. A `static_assert` in the header is evaluated by
  every TU that includes it, so **every target and every configuration now checks its own
  binding** — including the 32-bit arm, which was never checked before (no CI leg cross-compiled
  that test, while the ESP-IDF legs compile `vertex_t` on every PR). Note that the 32-bit ceiling
  has **zero headroom**: rv32 sits exactly on 80 B, so the next inlined 32-bit member is a build
  failure by design.

- **BREAKING: `graph_t::read` and `graph_t::await` return `result_t<value_ref_t>`** — a
  REFERENCE to the vertex's published value — instead of `result_t<rope_t>`, a copy of it. The
  value was already refcounted (`shared_ptr<const rope_t>` is the LKV slot's value type); the
  read then copied the rope out of it, cloning one `segment_ptr_t` per link, and each clone is
  a contended refcount RMW on the line every reader of that vertex shares. Measured on the real
  path with both binaries built once and alternated over 6 rounds: **median 1.48x aggregate,
  95/102 paired samples**, up to **3.07x** on distinct vertices at 8 readers, with p50 falling
  90 -> 60 ns on the uncontended shapes. New type: `tr::graph::value_ref_t` (dereferences to the
  rope; `value_ref_t::composed` wraps a freshly built one).

  **Migration:** `r->only()` becomes `(*r)->only()`, and `*r` becomes `**r` where a `rope_t` is
  wanted. The rule the surface now follows: **a read of a PUBLISHED value returns a reference to
  it; a read that COMPOSES a new value returns the value** — so `read(handle, field)`,
  `read_children_folded`, `read_children_materialized` and `read_subtree_folded` are unchanged
  and still rope-valued. The composed BRANCH read measured **1.00x** (30 paired samples), so the
  shape that cannot benefit does not pay for the change either.

- **BREAKING: build configuration is plain C++ — the config macros are gone**
  ([ADR-0068](../docs/adr/0068-build-configuration-is-plain-cpp-config-header.md)). The new
  public header `libtracer/config.hpp` carries every per-target compile-time knob as ordinary
  C++; a CMake build generates it from `config.hpp.in` (shadowing the checked-in default, with
  a configure-time drift gate keeping the two identical). Consequences:
  `LIBTRACER_VERTEX_LOCK_STRIPES` is now the constexpr `tr::graph::kVertexLockStripes`, set
  via the CMake cache variable (or ESP-IDF menuconfig) — a bare `-D` compile definition **no
  longer does anything**; `LIBTRACER_ACL_FULL` remains the CMake option name but no longer
  exists as a preprocessor symbol (it rebinds the `acl_policy_t` alias in the generated
  header). Pre-production, so no deprecation shims.

- **BREAKING: `fwd_router_t`'s five observability/terminus sinks are fn-ptr + context**
  (`on_reply` / `on_inbound` / `on_raw` / `on_compact_delivery` / `on_stale_label`), no longer
  `std::function`. They fire on the per-frame RX path — the seam
  [ADR-0047](../docs/adr/0047-build-time-closed-module-sets-compile-time-seams.md) already
  called "the largest avoidable embedded liability on the delivery path" when it rejected
  `std::function` receivers — and now take `(fn, ctx)` in the same shape as
  `graph_t::subscriber_fn_t`. Wiring-frequency `std::function`s elsewhere
  (`posix_endpoint_t::start`, `peer_visitor_t`) are deliberately kept. Pre-production, no
  deprecation shims ([ADR-0068](../docs/adr/0068-build-configuration-is-plain-cpp-config-header.md)
  records the survey).

- **`graph_t::read` no longer takes the graph map lock**
  ([#652](https://github.com/avatarsd-llc/libtracer/issues/652)). The leaf/branch fork — "does
  this vertex have a registered child?" — was computed by walking the child list under
  `map_mutex_` shared, on **every** read. Being process-wide, that lock capped the whole
  process at roughly 20 M reads/s no matter how many cores were reading or how disjoint the
  vertices, and a blocking lock plateaus rather than collapsing, so a flat aggregate read like
  "scales fine" until you notice flat across a 24× thread range means each thread is 24×
  slower. The predicate is now a bit on the vertex, set when a child is filled and recomputed
  when one is retired, both under the unique lock the graph already held. No API change.
  Measured, twenty-four readers on distinct vertices: **19.7 → 163.5 M ops/s (8.28×)**, which
  is 99% of what short-circuiting the call entirely achieves; 3.19× at eight readers.
  Shared-vertex reads and every write shape land inside their run-to-run spread, as expected —
  that lock was never what bound them. `sizeof(vertex_t)` is unchanged at 112 B: the bit
  shares a byte with the existing `OWN_ACES` flag rather than taking a word of its own.

- **`vertex_ext_t` no longer caches a second, projected ACE list.** `eff_aces_inherit` — a
  materialized copy of `eff_aces`'s `kAceInherit`-flagged elements — is removed;
  `effective_acl_t::allows` gained a `required_flags` parameter and filters the single cached
  merge in place. `vertex_ext_t` drops **104 → 96 B on rv32**, and each ACL-bearing vertex loses a
  heap block plus N x 32 B of `ace_t` copies rebuilt on every merge invalidation.

  The evaluator could already do this: both ACL policies' `allows` take `required_flags` ("ACEs
  lacking these flag bits are skipped"), so the projection duplicated a filter that existed.
  Filtering in place is **order-identical** to projecting — skipping elements cannot reorder the
  ones that remain — which matters because the full policy is first-match-per-bit in stored
  order. (Partitioning the vector by the flag, considered first, is **not** sound: it would move
  an own INHERIT-flagged ACE past ancestor ones.)

  **Only affects you if you call `vertex_t::with_effective_aces` directly**: the `eval` callable
  now takes one list, not `(merged, inherited)`. Select the inheritable subsequence by passing
  `kAceInherit` as `effective_acl_t::allows`'s `required_flags`.

- **`subscriber_t::target_key` and `edge_view_t::target_key` are now
  `std::shared_ptr<const std::vector<std::byte>>`, not `std::vector<std::byte>`** — the key is
  immutable and refcount-shared instead of deep-copied per delivery. A null pointer means "no
  local re-dispatch target", replacing the old `.empty()` test.

  **Why:** `snapshot_edges` copied the key into every `edge_view_t` so dispatch could run outside
  the vertex lock, and that snapshot is a fresh stack object per publish — so every edge with a
  local target allocated on the fan-out path. It cost **two** allocations, not one, because
  `try_reserve` is probe-then-commit (probe allocates and frees, then the real reserve allocates).
  Measured with a global operator-new counter: a delivery to a local target went from **2.00
  allocations to 0.00**, with the store's own LKV allocation unchanged at 1.00 on both sides as a
  control.

  Sizes on rv32 (`riscv32-esp-elf -Os`): `subscriber_t` 40 → 36 B, `edge_view_t` 84 → 80 B — so
  the 8-deep inline dispatch snapshot drops from 672 to 640 B of stack per publish.

  **Only affects you if you construct `subscriber_t` directly** (the in-process
  `graph_t::subscribe` sugar and every wire path are unchanged). Build the key with
  `tr::graph::try_make_target_key(std::move(bytes))`, which soft-fails to null on OOM rather than
  aborting under `-fno-exceptions`.

- **`settings_t`'s member order changed (widest-first), shrinking it 32 → 24 B.** Layout only —
  no field was added, removed, renamed or retyped, and the wire form is unaffected (it emits
  **named** children, so it never depended on declaration order). `vertex_ext_t` drops
  112 → 104 B on rv32 and 168 → 160 B on x86-64, so every ext-bearing vertex (ACL, handlers,
  app fields, STREAM ring, or non-default QoS) gets 8 bytes back on every target.

  `settings_t` is all fixed-width scalars, so it is the one runtime type that does **not** shrink
  with the pointer — it was 32 B on a 32-bit MCU exactly as on a 64-bit host, making it the
  largest non-ACL member of `vertex_ext_t` on device.

  **Only affects you if you positionally aggregate-initialize it** (`settings_t{1, 0, 8, …}`),
  which would now bind values to different fields. Use designated initializers
  (`settings_t{.deadline_ns = …}`) or assign members; every construction site in this tree
  value-initializes with `settings_t{}` and needed no change.

- **BREAKING (wire behaviour): an indexed `:subscribers[N]` write is now payload-discriminating,
  per RFC-0009 §D.1 — and `:subscribers[*]` on a write is rejected (#598, #579).** The
  implementation cleared slot `N` payload-blind, so a `SUBSCRIBER`, a junk `VALUE` and the
  empty-`STATUS` sentinel all produced the identical clear and the identical `RESULT`. Now:
  an empty `STATUS` (`09 00 00 00`) clears; a `SUBSCRIBER` **replaces** slot `N`'s edge; anything
  else is `TYPE_MISMATCH`; an index no slot answers to is `INVALID_PATH`.

  Three consequences an integrator must read:

  1. **A replace passes the `SUBSCRIBE` gate, not merely `WRITE`.** It enters the same admission
     door as an append (ADR-0049), so a caller holding `WRITE` but not `SUBSCRIBE` can still
     clear a slot but can no longer install one.
  2. **Writes that used to succeed now fail.** A client clearing a slot with an arbitrary payload
     was already non-conforming (§D.1 calls this a conformance *repair*), but it was succeeding;
     it now gets `TYPE_MISMATCH`. Clear with the sentinel.
  3. **`:subscribers[*]` was silent data loss.** The wildcard sets `indexed` and leaves `index`
     at 0, so a wildcard write cleared **slot 0** and answered `RESULT`. It is now
     `INVALID_PATH`; the `WRITE` grammar has no wildcard axis.

- **BREAKING: `transport_vertex_t::set_link_state(std::string_view, bool)` →
  `set_link_state(std::string_view, tr::net::link_state_t)` (#492).** The manual
  link-state seam now takes the liveness enum instead of a bool. Migrate `set_link_state(n,
  true)` → `set_link_state(n, tr::net::link_state_t::UP)` (or `LISTENING` for a listen
  socket) and `set_link_state(n, false)` → `…::DORMANT`.

- **Per-transport recv-thread stack sizing (#486).** Every socket transport constructor
  (`udp_transport_t`, `tcp_transport_t` dial+listen, `transport_tcp_server`,
  `transport_ws_server`, `transport_ws_client`) and `socketcan_link_t` gain a trailing
  `recv_stack` parameter, and `twai_link_config_t` gains a `stack_size` field — all
  defaulting to `0` (the platform default, i.e. the prior behavior). A non-zero value
  right-sizes that one thread's stack instead of forcing an integrator to inflate the
  **global** `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT` (which pays for every pthread in the
  system) to cover the stack-heaviest recv loop. Socket transports apply it via
  `pthread_attr_setstacksize` (honored by glibc and the ESP-IDF pthread layer alike); the
  ESP TWAI link applies it via `esp_pthread_set_cfg`. Size to the measured high-water mark.

- **The shared recv-thread scaffold (`posix_endpoint_t::start`) and `socketcan_link_t` now
  spawn via `pthread_create`, not `std::thread`.** `std::thread`'s constructor *throws* on a
  spawn failure, which under the MCU profile's `-fno-exceptions` becomes `std::abort` — a
  thread-spawn OOM on a starved node would bring the whole process down. `pthread_create`
  returns an error code; a failed spawn now leaves the endpoint simply not receiving (a soft
  fail in keeping with the 0.6.0 OOM→`BACKPRESSURE` hardening), never an abort. At the
  default stack size the observable behavior is otherwise unchanged.

### Fixed

- **An `AWAIT` carrying a `:field` selector is rejected instead of silently awaiting the whole
  vertex (#585).** ⚠️ **Wire-visible behaviour change**: the reply status for such a frame moves
  from `tr::flow::timeout` (`0x0041`, after the full await deadline) to `tr::schema::not_found`
  (`0x0031`, immediately). The selector was decoded and validated and then **discarded**, so
  `await <v>:<anything>` was byte-identical to `await <v>` — a peer asking to be woken on one
  facet was woken on the whole vertex, or told `timeout`, which it cannot tell from a quiet link.
  RFC-0010 §C settles the direction (*"`await` on a single field is deliberately unsupported"*),
  and `reference/02` already carried the MUST NOT (*"Consumers … MUST NOT expect per-field
  wakeups"*) — this enforces it. It applies to **every** selector, including `:subscribers` and
  `:acl`, which read and write normally: the field is real, the await surface is not.
  `graph_t::await` takes no field parameter, so the local API is unaffected.

- **The per-link label allocator no longer wraps onto live labels (#603).** `next_label` was a
  bare `std::uint16_t` incremented unchecked, so allocation 65536 handed out the **reserved 0**
  and 65537 handed out **1** — while label 1's egress entry still aliased the first flow's route.
  A COMPACT on the reused label resolved the **wrong route**: a silent misroute, not a drop. The
  allocator now saturates. On exhaustion `deliver_remote` falls through to the full-route
  `FWD{WRITE}` form, which carries its own route and needs no label — the degrade
  [ADR-0038](../docs/adr/0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md)
  §3 already specified (*"exhaustion falls back to full-route `FWD{WRITE}`"*) and nothing
  implemented. Labels are still not reclaimed individually; `clear_link` (the (re)connect
  self-heal) restores a link's whole space.

- **The per-link label tables are no longer unbounded (#603).** `ingress` was push_back-only and
  peer-driven, bounded only by the 16-bit label space — 65535 `handle_binding_t` (each carrying a
  `std::string` and a `std::vector`) is megabytes per link on a node whose whole budget is 16 KB.
  Both tables now honour an **injected** ceiling, and a full table **refuses** rather than evicts:
  evict-oldest is right for `can_reassembly_t`, whose groups are short-lived so oldest ≈ stalest,
  but a label binding exists precisely *because* a flow is long-running, so evicting the oldest
  would preferentially kill the longest-lived stream and make it re-advertise forever. True LRU
  would need a write on `resolved()` — the per-delivery hot path — to solve a flow-setup problem.
  A refused flow delivers over the full-route `FWD{WRITE}` form; established flows are untouched.
  The remaining half of #603 — the throwing pmr allocation under `-fno-exceptions` — is unfixed.

- **An ADVERTISE route with a non-`NAME` child no longer binds a label (#681).** `wire::path_key`
  re-emitted **every** child's payload through `wire::emit_name` with no type check, so a peer's
  `PATH{VALUE "sensor"}` composed byte-identical key bytes to the legal `PATH{NAME "sensor"}` and
  resolved `/sensor` on the wire-facing ADVERTISE path — while the arena tier
  (`path_lookup_key`), given the same bytes, answered `INVALID_PATH`. The two tiers disagreed:
  #436's shape, one layer up, and the fix landed only in the arena tier at the time. Gated by a
  new `compact_cache_test` case that drives the malformed route through `on_frame`, i.e. the
  production wiring — the RFC-0014 lesson was that two silent misroutes shipped because no test
  used it.

- **The contiguous forward arm now DROPS an over-wide gather instead of truncating it.** Its iov
  guard filled what fitted and sent the partial span list, putting a **truncated frame on the
  wire** — the exact outcome the rope arm's own comment two branches down calls *"worse than
  none"*. Two arms of one hop disagreeing on a drop policy is the shape of the CRC divergence
  fixed above and of #516. Unreachable today (`gather` emits at most `kFwdMaxIov` regions for a
  contiguous source by construction); it is a guard against a future region being added without
  the count moving, and there a counted drop is recoverable where a corrupt frame is not.

- **A fragmented control frame now gets the same CRC check as a contiguous one.**
  `fwd_router_t::on_control_rope` called `peek_control` without a `crc_check_t`, so it took the
  `DEFER` default: a multi-link `ADVERTISE` / `COMPACT` / `HANDLE_NACK` carrying the `CR` bit had
  its trailer read as structure and never verified, while the **byte-identical unfragmented
  frame** was dropped by the span arm's explicit `VERIFY`. Whether a control frame mutated
  routing state therefore depended on how a peer chose to fragment it.

  Not a regression: before the `crc_check_t` parameter existed, `read_fwd_header` hard-coded
  `DEFER`, so `peek_control` never verified on either arm. The commit that introduced the
  parameter added `VERIFY` to the span arm and left the rope arm on the default — a gap that was
  half-closed, not one that opened. ADR-0041 §1's 2026-07-26 amendment already states the intended
  rule ("`crc_check_t::VERIFY` passed explicitly so verify-before-apply is preserved"); the code
  now matches it on both arms, so the ADR needs no erratum.

  The `DEFER` default is deliberate and stays: a forward hop relays bytes it never interprets, and
  making it verify would put a CRC pass on the hot path. The policy travels with the explicit
  argument at the two call sites that apply a frame, not with the default.

  Regression guard added in `fwd_rope_forward_test` — it corrupts a body byte under a valid
  trailer and splits the frame so the corruption and the trailer land in **different links**, the
  shape a contiguous arm cannot produce. Verified to fail before the change and pass after.

- **The rope FORWARD hop can no longer abort (#596).** `fwd_router_t::route_fwd_forward`'s
  multi-link instantiation gathered its scatter-gather entries into a
  `std::pmr::vector<std::span<const std::byte>>` drawn from the injected `mr_`. The entry
  count is `~6 + link_count` — **chosen by the sending peer**, on the **forward** path, which
  sits behind no ACL and is not even the terminus. Growth went through `std::pmr`, so a
  fragmented heap threw `std::bad_alloc`, which on `-fno-exceptions` ESP-IDF is the
  link-wrapped `abort()` stub: the same peer-reachable reboot #588 removed from the decode
  path, still live on egress. The reply path immediately below it had already been guarded
  (`rope_t::try_to_iovec`), so this was an asymmetry, not an oversight of the whole file.
  The table is now a `mem::block_array_t` over the router's injected `rx_`
  ([ADR-0065](../docs/adr/0065-failable-allocation-gets-its-own-seam-block-source.md)) and
  exhaustion **drops the hop**. Dropping rather than sending the entries that fit is the
  point: a partial iov is a *truncated FWD on the wire*, and FWD is not delivery-guaranteed,
  so the sender retries. No API change for callers that do not inject a source — `rx_`
  already defaulted to `mem::heap_source()`.
  Pinned by `core/tests/fwd_rope_forward_test.cpp`: one maximally fragmented rope through
  three seams — `null_source()` emits **nothing** (asserted as nothing, not as something
  short), a bounded `bump_source_t` and the default heap source both emit bytes identical to
  the contiguous oracle. Reverting the fix fails the first two.
- **The wire RX decode path can no longer abort (#588).** `wire::decode_into` — the terminus
  arena decoder, reached from a peer's frame **behind no ACL** — made three unguarded
  `std::pmr` allocations: the node array's `reserve`/growth, the sink's open-node stack, and
  `walk_stack_t::grow`'s spill past its 8 inline slots (the only direct `->allocate(` in
  `core/`). A peer picks the nesting depth and the node count, so on a fragmented heap any
  of the three threw `std::bad_alloc`, which on `-fno-exceptions` ESP-IDF is the
  link-wrapped `__cxa_throw` → `abort()` stub. Measured on the host, same 24-deep frame and
  a 64 B budget: **exit 134 (SIGABRT) before, `TLV_NESTING_TOO_DEEP` after.**

  All three now draw from a `tr::mem::block_source_t`. No new status was invented —
  `TLV_NESTING_TOO_DEEP` is what RFC-0006 already specifies for "exceeds this receiver's
  decode resources", and `walk_stack_t::push` already returned `false` for the no-spill
  case; only the allocation was dishonest.

  **Also closes the `#477` residual** at the branch-write decode (`graph.cpp`), which used a
  `monotonic_buffer_resource` whose overflow leg drew from the *throwing* default upstream.
  A `bump_source_t` over the same stack buffer falls back to the graph's injected
  `ctl` block source instead (which defaults to the nothrow heap source), so capability
  is unchanged, exhaustion is a value, and a bounded node's seam covers that leg too. The node-counting pre-pass
  that residual called for turned out to be unnecessary.

  Signature change: `decode_into(input, std::pmr::memory_resource&)` →
  `decode_into(input, tr::mem::block_source_t&)`; `tlv_arena_t`'s constructor likewise.
  `fwd_router_t` gained a third **appended** parameter (`rx`, defaulted) for the arena
  source, so existing call sites are unchanged. `grammar::walk_stack_t`'s constructor
  also changed its spill parameter from `std::pmr::memory_resource*` to
  `mem::block_source_t*` — source-breaking for anyone driving the grammar walk directly.

  **Faster, not slower**: the terminus decode measures **236 ns vs 241–251 ns** on `main`
  (interleaved, best of 3), and **97 ns vs 114 ns** on an isolated decode loop. Getting
  there required `push_slot()` — see below.

- **A PATH whose child is not a NAME answers `INVALID_PATH` instead of being silently
  rewritten (#436).** `op_resolve`'s lookup-key builder accepted any child TLV and emitted
  it as if it were a NAME, so a malformed address resolved to *some* vertex rather than
  being rejected — and a WRITE could `mkdir -p` a path the spec does not permit. The
  rejection now happens before the RFC-0005 write-creates branch. Conformance vector
  `path/path-value-children-illegal` pins it.

- **`:subscribers` and `:children` are addressed WHOLE — a trailing step no longer acts
  (#580, #581).** `field_write` gated both branches on the FIRST step alone, so every
  deeper selector fell through to the branch's action and answered `RESULT`:
  - `:subscribers[0].liveness.last_seen_ns` (or any tail, any depth) reached the
    unconditional `clear_edge` and **destroyed the slot** — a caller aiming at a member
    unbound a live subscriber and was told it succeeded, with a reply byte-identical to a
    legitimate `[0]` clear.
  - `:children[].bogus` created the child exactly as the sanctioned `:children[]` does,
    silently discarding the tail. On `/net` that spelling built a live connection vertex
    and wired it into the router.

  Both now answer `SCHEMA_NOT_FOUND`, resolved before the ACL gate exactly as `:acl`
  already was. This makes WRITE agree with READ, which already required
  `steps.size() == 1` on both surfaces — no new rule is invented. The legal shapes are
  untouched: `:subscribers[]`, `:subscribers[N]` and `:children[]` behave exactly as
  before (the guard deliberately does NOT use `plain_step`, since an append is
  `append == true` and a clear is `indexed == true`).

- **FWD FIELD selector: a malformed `index_mode` byte now rejects with `INVALID_PATH` (#437).**
  `selector_to_field` (`op_resolve_walk.hpp`) switched on the decoded `index_mode` (RFC-0004 §C:
  `SCALAR`/`ELEMENT`/`WILDCARD`) with no `default` case, so a wire byte outside `{0,1,2}` fell
  through and **silently dropped the decoded index** (the step resolved as a plain non-indexed
  scalar) instead of erroring. It now returns `INVALID_PATH`, matching the sibling `kMaxFieldDepth`
  guard and the wildcard-reject path. (Bracket handling in `path::has_reserved_char` — the other
  half of #437 — is intentionally deferred, coupled to address-index parsing; left as-is.)

- **`route_handle_t::clear_link` reclaims a departed link's table shell (#488).** The
  per-link compaction registry (`links_`) was insert-only: `clear_link` emptied a link's
  tables but retained the empty `link_tables_t` shell for the object's lifetime, so a
  `delivery_compact` workload cycling through many distinct link names (e.g. a bus link that
  names peers `<ip>:<port>` and never reuses a name) accumulated one shell per distinct name.
  The registry now owns each link's tables through a `std::shared_ptr`, so the accessors hand
  out a pinning copy and `clear_link` can *erase* the map entry — the node is destroyed only
  once the last outstanding reference drops, preserving the reference-stability invariant that
  made the map insert-only (no use-after-free of a table a concurrent `ensure_egress`/
  `bind_ingress` is mid-write on) while bounding `links_` to live link names. The public label
  API is behavior-unchanged; a churn-of-distinct-names case plus a concurrent
  writer×`clear_link` case (TSan) were added.

Releases 0.3.0 to 0.6.0 are in [CHANGELOG-0.3-0.6.md](CHANGELOG-0.3-0.6.md).
