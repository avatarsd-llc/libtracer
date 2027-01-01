# Changelog — core (libtracer reference implementation)

All notable changes to the **public API** of the `cpp/core/` reference implementation
(the headers under `include/libtracer/`) are recorded here, per
[CONTRIBUTING](../../.github/CONTRIBUTING.md) / [CLAUDE.md](../../CLAUDE.md). This tracks the
*implementation's* C++ API — which is implementation-defined per
[ADR-0013](../../docs/adr/0013-v1-scope-boundaries.md) and versioned independently of the
**protocol-v1** wire format it implements. (That format is still `DRAFT` — see
[`docs/spec/v1.md`](../../docs/spec/v1.md) — and becomes immutable on release, not before; the
two surfaces differ in which instrument a change needs, not in whether one is permitted.)

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). The
reference implementation is pre-1.0; the first cut release is `[0.3.0]`, in [CHANGELOG-0.3-0.6.md](CHANGELOG-0.3-0.6.md).

## [Unreleased]

## [0.25.1] — 2027-01-01

**A patch release with breaking changes.** The maintainer chose a patch number for this release,
as for 0.24.1, although it carries the breaking changes listed under "Changed (breaking)" and
"Removed (breaking)" below. In short:

- A subscription can outlive its connection: `delivery_policy` bit 10 (#3460).
- A subscription's `PATH` is always a place on the producer; a record without one means its
  writer (#3517).
- A transport factory returns `transport_result_t`, whose refusal names the SPEC key at fault
  (#3551).
- With the link I/O pool on, a WebSocket client's long send draws one block of the pool's largest
  class, not one as wide as the frame (#3505).
- `vertex_t::edge_sources()` returning a `std::vector` is removed (#3552).

Three entries under "Changed" and "Fixed" also change what a caller sees, though they are not
marked breaking: `ws::decode_status_t` gains `OVER_CAP` and an end adapter of `ws_framing_t` gains
`oversize(bytes)` (#3534); a vertex holds at most 65,536 subscriber slots on 64-bit targets too
(#3509); and a Noise DIAL link that did not come up answers `BIND_FAILED`, not `DORMANT` (#3533).

The TypeScript client and the Rust crate carry the matching changes to #3460 and #3517; see their
changelogs. This release does part of some issues that stay open for 0.26.0: #3288 (IRAM
placement ships opt-in; the defaults wait for board cycle counts), #3413 (per-link RAM), #3489
(more test suites on wait modules), #3505 (the pool stays off by default), #3170 and #3261.

**Speed against 0.25.0.** Counted in software (callgrind, x86-64), tag against this release, no
gated row costs more: of 81 rows, 27 take fewer instructions and 54 are within 0.5 %.

- Forwarding a frame one hop (`chain-forward`, 64 B and 16 KiB): 1,324 to 1,169 instructions,
  -11.7 %.
- A write fanning out to target vertices: -7.5 % (8 targets, software count), and up to -9 % at
  1,024 to 8,192 targets on the bench host's instruction counter. A single local write: about -5 % at 64 B and
  16 KiB. A forwarded value (`fwd-demux-value`, 16 KiB): -4.6 %.
- On the bench host's PMU, against the last point measured before the 0.25.0 tag, forwarding takes
  about 4 % to 6 % fewer cycles at 64 B, 1 KiB, 4 KiB and 16 KiB.
- One row is worse and not yet explained: the one-thread pool allocation row (`poolalloc-mt1`)
  counts about 3,280 instructions per operation, against 516 before the tag, while the two- and
  four-thread rows count under 200. The 0.25.0 code shows the same count, so it is not from this
  release's changes. #3675 tracks it, and #3674 will gate the row.
- Not claimed: wall-clock time, whose bench point for this release is marked contaminated.

### Added

- **An example and a recipe for enrolling boards from a laptop (#1996).**
  `cpp/policies/cwt/examples/enrol_two_boards.cpp` claims two boards by their label keys, issues each
  a CWT credential, lets them meet without the laptop, revokes one and replaces the issuer. The
  recipe, `docs/examples/enrol-two-boards.md`, says what each step trusts.
- **A WebSocket dialer can name its server (#2296).** `ws_client_config_t::server_name` goes into
  the opening request's `Host` header in place of the address, and `ws_client_config_t::path` is
  the path it asks for in place of `/`, so one address can serve several nodes. A connection SPEC
  sets them with the `ws` keys `server_name` and `path`. The library resolves no name: the
  address dialled stays the numeric one. A value that cannot go into a request
  (`ws_client_config_t::request_ok`) leaves the link with `ok()` false, and a SPEC that carries
  one answers `TYPE_MISMATCH`.
- **The Noise link runs over a WebSocket (#2296, reference/23 §13).**
  `noise_ws_link_t<B, Host, Ws>` over `ws_client_transport_t` dials and initiates, over
  `ws_server_transport_t` it answers every connection that offers the subprotocol
  `tracer-noise-v1`, both over the application's seams of the UDP Noise link (`noise::link_host`),
  in `libtracer/noise/transport_noise_ws.hpp`. A received message is decrypted in the segment it
  was read into and handed on in it; a frame is sealed, as it is written, in the block its socket
  is written from. A build binds `config_t::kWsSeal` for it; without that a WebSocket link carries
  no byte of the seam's state (`ws_seal_t`, `libtracer/common/ws_seal.hpp`), and an ESP32-C6
  image grows by 62 B (`full_node`) or 78 B (`transport_footprint`) with no static RAM. With it, every queued frame of every stream link is
  8 B larger on a 32-bit target. Not built yet:
  the IK pattern of the client family, the dial-out responder, and a connection SPEC kind.
- **The stm32-freertos platform, compile-only (#3262).** `LIBTRACER_PLATFORM=stm32-freertos` builds
  core, the socket links and the CAN link into an STM32CubeMX project with the `arm-none-eabi`
  toolchain, on the plain FreeRTOS 11 kernel and lwIP 2.2's sockets. It composes the `freertos`,
  `posix-sockets`, `lwip-sockets` and `psa-crypto` blocks, and adds
  `<libtracer/stm32_can/stm32_can_link.hpp>`, `tr::net::stm32_can_link_t`, a `can_link_t` on ST's
  HAL for an FDCAN or a bxCAN controller (`LIBTRACER_STM32_CAN`), and
  `<libtracer/platform/stm32_config.hpp>`, `tr::graph::stm32_config_t`, the configuration an
  application's fragment derives from. The project supplies the chip's random number generator as
  newlib's `_getentropy`. CI compiles and links an example project and the seam contract suite for
  an STM32H743 and an STM32F407. Nothing has run on a board.
- **A WebSocket server can refuse an upgrade past `max_sockets` with close code 1013 (#3414,
  close code for a busy refusal).** A browser's `WebSocket` hides the HTTP answer to a failed
  upgrade and reports 1006, so its page cannot tell a full server from a broken one. A build
  that binds the new `config_t::kWsBusyUpgrade = true` answers such an upgrade with its 101 and
  a CLOSE of 1013 (Try Again Later). The refusal is decided by the same limit, before the
  admission hook, and counted in `busy_refused`; a request that is not an upgrade still gets
  `busy_response`. Off by default, and a build without it carries none of the code.
- **`tr::random_fill`, the `random` platform seam (#3442, masking-key seed from a seam).**
  `libtracer/platform/random.hpp` fills a buffer from the platform's random number generator
  without blocking: `getrandom` on linux, `esp_fill_random` on an ESP-IDF chip. The WebSocket
  client seeds its masking keys from it and no longer calls `getrandom` itself, so the link
  builds on a platform that has no such call. A port that builds the WebSocket link provides
  this header; the seam contract suite checks it.
- **A device that dials in can have a lasting name (#3513, RFC-0031 Amendment 1).** With
  `config_t::kLastingNames` above 0 (`CONFIG_LIBTRACER_LASTING_NAMES`; default 0, closed out) a
  peer-named TCP or WebSocket listener keeps that many names for its sessions.
  `fwd_router_t::name_peer(listener, session, name)` gives a live session one, and
  `ws_auth_result_t::name` or `ws_admission_result_t::name` gives it before the session is served. The
  name takes the place of `p<slot>~<gen>` in every path the node spells: the `src` a forwarded
  request grows, a listed `PATH`, `:children[]`; `p<slot>~<gen>` goes on resolving, and stays the
  subject. A `permanent` subscription through a lasting name pauses when the device leaves and
  resumes when the name returns, in any slot. A name that a live session has refuses the newcomer
  (`PATH_IN_USE`). The owner may subscribe a name that no session has yet. `graph_hooks_t` gains
  `peer_names`, which the router installs, and a custom listener whose peers are sessions opts in
  by deriving from `session_bus_link_t`. The result fields are a `graph::lasting_name_t`: a
  `std::string_view`, or an empty type that takes one when the names are closed out. The wire field `:name` is not part of this.
- **`transport_vertex_t::transport_factory(kind)` answers the factory registered for a kind
  (#3551, factory refusal names the key).** An application wraps a built-in kind's factory with it
  and reads the key a refusal names. `refuse_key(status, key)` builds such a refusal and
  `missing_endpoint_key(settings)` names the `addr` or `port` a SPEC lacks for its role, for a
  factory written outside the library.

### Changed

- **A UDP link holds no receive segment between readiness turns (#2209).** An owning link
  already drew its segment after the wait module reported the socket readable, but kept it
  across a refused datagram. The segment now goes back to `memory.rx` at the end of the turn, so
  a datagram over `max_frame` costs one draw, as a delivered one does. `udp_transport_t` is one
  pointer smaller. Still one receive call per datagram.
- **A path resolves in fewer instructions (#2676).** The search over a parent's children stops on
  the child it was looking for instead of narrowing past it and comparing it again. Counted with
  callgrind on x86-64, one `find` takes 10 to 13% less with short names and 9 to 19% less with
  long ones that share a prefix, for 1 to 4,096 children. No RAM moves.
- **The WebSocket server gathers a retained delivery once (#3170).** Its `send(head, value, lane)`
  fills the socket's gather table straight from the head and the value's links, instead of laying
  the spans out in a second table on the stack first. A value too wide for the stack table is now
  kept by reference like any other, for one block from `memory.io` where it took two. On a
  sealed server a delivery of 9 to 16 spans now draws one block for its gather table, and a delivery
  whose table is refused is counted in `dropped_tx`. No API change.
- **A creator endpoint holds a call count, not a mutex and a condition variable (#3261, no
  condition variable per endpoint).** Each `<net_root>/<module>/conn` endpoint kept both so that
  `~transport_vertex_t` could wait out the writes already inside it. The count now carries a
  closed bit, and the destructor parks on it (`%tr::park_wait`), as the egress close and the
  self-heal sockets do. With the ESP32-C6's lock sizes (84 B mutex, 16 B condition variable) an
  endpoint's context goes from 148 B to 48 B in a 32-bit compile. A write that arrives after the
  destructor began still answers `NOT_FOUND`.
- **Core compiles with a standard library built without threads (#3262).** Where libstdc++ has no
  `std::mutex` and no `std::atomic_flag::wait`, core builds with `single_writer_slot_t` bound, and
  a build that binds `hazard_slot_t` there is refused at compile time, because the hazard domain's
  overflow lock blocks in `atomic_flag::wait`. The vertex stripe table is initialised on first
  use. A build that has both is unchanged. A platform names the targets core links in
  `LIBTRACER_PLATFORM_CORE_LIBRARIES`; the threads library is now the linux platform's.
- **A link's receiver slot is guarded by one word, and all slots share one `tr::mutex_t`
  (#3413).** On a build that binds `tr::static_sync_t` (the ESP-IDF default) that mutex is an 84 B
  semaphore, so the transport base falls from 116 to 36 B and a Noise-over-UDP link, which holds
  two of them, loses 160 B. On x86-64 the base falls from 104 to 72 B. Every session of a stream or
  WebSocket server loses the same bytes. The image keeps one mutex for all of them. A delivery
  takes no lock unless an install is running; then it waits on that mutex, whose holder inherits
  its priority. The setters, the tier select and the thread contract are unchanged: an install may
  race a delivery, and no frame is lost to it.
- **The link I/O pool is split between its size classes at build time (#3505, link I/O pool
  size classes).** With `config_t::kLinkIoBytes` set, `tr::mem::io_source()` used to carve
  blocks on demand, so one early burst could take the whole region for its class. Each class
  of 64 B to 4 KiB now owns a fixed number of blocks, `tr::mem::kLinkIoCounts`, derived from
  the pool's size (`tr::mem::link_io_split`) or named by a build in the new
  `config_t::kLinkIoCounts`; the counts add up to exactly the pool. A draw whose class has none
  free is refused and counted, and never takes a larger block. The pool type is the new
  `tr::mem::split_pool_t`. Nothing changes where `kLinkIoBytes` is 0, the default.
- **The generation check every handle door makes is always inlined (#3508, vertex handle at
  `-Os`).** `vertex_handle_t::get()` was a call of its own at `-Os`, and in
  `graph_t::dispatch_edge_target` at `-O3`, so a door wrote its two-word handle to the stack to pass
  its address. The control plane's `ctl_txn_t::publish` takes the handle by reference and needs
  no frame. No behaviour changes.
- **A subscriber entry is 48 B on 64-bit targets, from 56 B, and a vertex holds at most 65,536
  subscriber slots on every target (#3509).** The published entry (`pub_edge_t`) names its slot in
  16 bits on every width, as 32-bit targets already did, so the liveness flags, the slot and the
  entry generation fill one word. The entry stays 32 B on 32-bit targets. On a 64-bit target,
  `add_edge` and every subscribe door now refuse the 65,537th slot of one vertex as they refuse an
  exhausted source; no `:subscribers[N]` address could name it.
- **A WebSocket frame over the receive cap closes with 1009, a protocol breach with 1002, and
  each has its own count (#3534, over-cap close).** Both the server and the dial-out client
  used to close with no close code on either. `ws_server_transport_t::stats_t::rx_dropped_oversize`
  now counts every session closed for a frame, or a fragmented message, over the cap, served
  sessions as well as pending ones, and nothing else: a pending session's framing-rule breach
  now moves `drop_stats().malformed_rx` alone. Over-cap closes are classified as every framed
  transport classifies them (#932): over `max_frame` (or a pending session's
  `kWsPendingMaxMessage`) stays `malformed_rx`, and within it but over what the rx backend can
  hold moves from `malformed_rx` to `dropped_rx`. The connection still closes in both cases.
  `ws::decode_status_t` gains `OVER_CAP`, which `ws::decode_header` and
  `ws::decode_frame_checked` answer for an over-cap length in place of `PROTOCOL_ERROR`; an
  end adapter of `ws_framing_t` gains `oversize(bytes)`. No per-session state is added.
- **A `:subscribers[]` read allocates nothing under the stripe mutex (#3552).**
  `graph_t::read_subscribers`, which serves the wire read, drew its table from the caller's source
  while it held the producer's stripe mutex, so every edge mutation in that stripe waited on the
  allocator. It now reads the size in one short hold, reserves with the mutex released, and
  copies in a second hold. A table that concurrent subscribes outgrew is re-sized, at least
  doubling, so the read ends in a bounded number of rounds and the listing is never cut short.
  A caller that passes a table with room enough takes one hold; the wire read reserves its
  8-slot frame first, so a listing of up to 8 slots does.
- **A handle or a path element is checked once per operation, and an open graph's hop pays one load
  for the door gate (#3629, #2747).** Every refusal stays: a stale handle, a stale element and a
  peer without the right are answered as before. A PAIR hop checks its element's generation once
  instead of twice, a subscription's bound target is not checked again right after its lookup, and
  the door gate's work on a graph that enforces an ACL is out of line. A write is held to the
  registration its handle names, where it read the vertex's generation again after the check, and
  passes its rope by reference. Counted under callgrind on the host: a PAIR hop 1,327 to 1,220
  instructions, a write 1,412 to 1,352, a write with eight local targets 4,063 to 3,771.
  `graph_t::deref_vertex_slot` answers a handle under the generation it was asked for.

### Fixed

- **The CWT verifier reads a trust list written over a link (#1996).** The router stores a remote
  write as the `VALUE` TLV it arrived in, and the module took the four header bytes for a damaged
  list, so it refused every credential (`BAD_POLICY_DATA`) and `revoke_listed` ended no session. It
  now skips a header that names exactly the bytes behind it. Lists written by local code read as
  before, and a length that fits neither shape still refuses every credential.
- **Destroying a Noise link no longer reads a flag its receive thread may be writing (#1996).** The
  destructor looked at `listed_`, a bit in the same word as the link's state, before that thread was
  joined. The flag is gone: leaving a list the link never joined does nothing.
- **A one-peer QUIC or WebTransport listener's re-accept is pinned, and its bound is written down
  (#3031, re-accept after a peer leaves).** The stall, where a second dial was never answered, was
  the listener closing the previous connection's handles from the new connection's msquic callback:
  when both connections ran on one msquic worker, that worker waited for itself. #3062 (each handle
  closes on its own final event) removed that wait. `quic_test` and `webtransport_test` now follow
  each departed peer with the next one. The `quic_transport_t` LISTEN constructor states when a
  re-dial is refused and must be made again, and that a peer that vanishes without a close keeps
  the slot until a frame sent to it times out. No behaviour changes here.
- **A Noise DIAL link that did not come up reports `BIND_FAILED` (#3533, inert dialer state).**
  `noise_link_t::state()` answered `DORMANT` on a DIAL link that was inert (no node static key
  installed, an unknown PSK reference, a refused state block, a carrier that did not come up), so
  a failed link read as an idle one. It now answers `BIND_FAILED` in both roles whenever `ok()` is
  false. A link that came up reports what it did before.
- **The router counts the frames it cannot route and answers to nobody (#3587).** A frame rope
  holding a device-memory link was dropped with no trace. It now adds one to
  `router_stats_t::malformed_rx`, as do the other drops that were silent: a frame too short
  for a TLV header, an outer type that is neither `FWD`, a retired code nor a bare `ERROR`, and
  a frame from a removed child or from a bus peer its link does not name. An edge reclaim whose flatten the byte backend refuses adds one to
  `flatten_dropped`. Nothing new is routed, answered or refused, and a routed frame counts nothing.
- **The `quic`, `webtransport` and `noise` links set their base's egress store from `memory.io`
  (#3602, base egress store).** As the `udp`, `tcp` and `ws` links already do, their
  constructors call `transport_t::set_egress_source`, so the base class's own draws (the gather
  temporary of a wide send) come from the `io` the link was given, not from `mem::io_source()`.
- **The HTTP responder's close order (#3605).** A connection is closed by reading off what is
  left unread, then ending the sending side, then closing the socket. What the peer receives is
  unchanged.

### Changed (breaking)

- **A subscription says whether it outlives its connection (#3460, RFC-0021 Amendment 3).**
  `delivery_policy` bit 10 (`0x0400`, `delivery_policy_t::kPermanent`) keeps an entry when the
  connection in its target path closes: it delivers nothing while the connection is down, queues
  nothing, and delivers the next write once it is back. It keeps no reverse chain. A target that
  is a peer with no lasting name refuses it with `tr::path::invalid`. Without the bit the entry
  goes with that connection. An entry into a vertex of this node has no connection in its path,
  so none ends it, whoever wrote it. An append of a live target with another policy replaces the
  entry in its slot, under a new generation. **Migration:** a peer that wires two vertices of one
  node clears that entry when it is done, and an owner's subscription over a link that redials
  sets the bit to survive the redial. The session-admission seam offers a peer's entry into this
  node with an empty `session`, and sends `RELEASE` per entry instead of `END` when a departure
  leaves permanent entries in place.
- **With the link I/O pool on, a WebSocket client's long send no longer draws one block as wide as
  its frame (#3505, link I/O pool size classes).** A published value too long for the pool's largest
  class, the new `tr::mem::kLinkIoBlockBytes`, is kept by reference and masked through one block of
  that class as the socket takes it: the send costs one block whatever the value's length, masks
  each byte once however many write turns it takes, and never writes the value's bytes. A frame of
  borrowed bytes still needs one block as wide as the frame, and a draw over a quarter of the pool,
  at most 4 KiB, is now always refused. A stream link's write turn draws no gather table on any
  build: its stack table holds every frame a sender keeps, a value of at most 16 links, the stated
  precondition of the stream endpoint's `frame_of`, `broadcast` and `send_session`, and
  `retained_parts` now takes a table of exactly that many spans. A record of more than 16 spans
  keeps no value, as before: an idle peer is written straight from its gather, and one that has to
  wait gets a whole copy, so with the pool on a copy wider than the largest class is refused, one
  counted drop. A sealed WebSocket frame (`config_t::kWsSeal`) is always copied whole: its cipher
  covers the whole message. A build without the pool, the default, sends as before.
  `egress_frame_t::make` gains a `stage` argument. **Migration:** none without the pool. With it,
  size `kLinkIoBytes` to at least four times the widest copied frame, or name the classes in
  `config_t::kLinkIoCounts`.
- **A subscription's `PATH` is a place on the producer, whoever writes it (#3517, RFC-0021
  Amendment 2).** A `SUBSCRIBER` a peer writes to `:subscribers[]` or `:subscribers[N]` is read
  in the producer's frame, as the owner's always was: a vertex of this node, or a path through a
  mount. It no longer falls back to the writer. A path that names nothing answers
  `tr::path::not_found`, and one through a listener whose peers have no names
  `tr::path::invalid`. A record with **no** `PATH` means its writer: the node composes the target
  from its own name for the arrival link and the request's return address, and `:subscribers[]`
  lists it. `:subscribers[N]` takes such a record too. One target has one entry, so an append of
  a live target answers that entry, whoever made it. **Migration:** a client that sent its own
  reply endpoint as the `PATH` omits it (`SUBSCRIBER{}`). `graph_t::subscribe_wire` keeps its
  signature and follows the same rule. `graph_t::write` on a field takes a
  `const return_address_t*` where it took the session's pair, `write_ctx_t::session_link` is
  `write_ctx_t::back`, and `wire_target_split_t::peer_hop` is gone. A custom listener that
  carries several unnamed peers overrides the new `transport_t::unnamed_peers`.
- **A transport factory's refusal names the SPEC key that caused it (#3551, factory refusal names
  the key).** `tr::net::transport_factory_t` returns `transport_result_t`, whose error is a
  `factory_refusal_t`: the status and a `key`, static text, empty when no key is at fault. Every
  built-in factory (`udp`, `tcp`, `ws`, `can`, `noise`, `quic`, `webtransport`) fills it: a
  retired key, a missing one, or one whose value the kind cannot take. The refusal is the return
  value, so a link holds nothing for it. A factory that returns `result_t<transport_ptr_t>` still
  registers unchanged. Code that calls a factory directly and names the error's type changes it,
  or reads `error().status`; a comparison with a `status_t` compiles as before. The creating write
  still answers the status alone.

### Removed (breaking)

- **`vertex_t::edge_sources()` returning a `std::vector` is removed (#3552).** Nothing in the
  library called it, and it reserved its vector under the stripe mutex. Call
  `edge_sources(out)` with a `mem::block_array_t<view::view_t>`, or `graph_t::read_subscribers`,
  which also checks the caller's READ right.

## [0.25.0] — 2026-12-30

**Speed, counted in software.** The bench host that runs the performance gate was offline for this
release, so its hardware measurement did not run. Instead, instructions per operation were
counted under valgrind's callgrind on x86-64 and compared with 0.24.1. Some operations cost more.
Of the 32 single-threaded gated rows, 15 are higher, 3 lower and 14 within 0.5 %:

- **Higher:** forwarding a frame (`chain-forward`, 64 B and 16 KiB) +5.1 %; a write fanning out to
  8 local targets +3.5 % (stored) and +3.3 % (handler); a plain graph write +2.1 % (NARROW) and
  +1.6 % (WIDE); nine more rows between +0.6 % and +1.5 %.
- **Lower:** a write fanning out to 1024 local subscribers -3.4 %; a forwarded frame at its
  terminus -1.9 %; a plain graph read -0.6 % (NARROW).
- **Why:** most of the largest rises come from two correctness fixes: a stale vertex handle acts
  on nothing (#3428), and a forwarded operation is judged under its peer's own subject (#3347).
  #3629 tracks winning the cost back.
- **Not measured:** time, cycles, cache effects, contention, and the three multi-threaded rows.

### Added

- **Noise link: the verifier-policy seam (#1994, key plus credential become a subject token).**
  `libtracer/noise/verifier.hpp` declares the library surface of RFC-0038 §6.9 and §6.10:
  - an opaque credential;
  - `verify(static_key, credential)`, answering a `noise::subject_t` or a refusal;
  - `noise::link_list_t::revoke(static_key)`.

  A link host that answers `verify` and names its `link_list()` is a `noise::identity_host`. A
  link of such a host provides:
  - **a hand-off point** that asks the policy with a proven static key, counting a refusal in
    `noise_identity_refused`. The identity patterns call it (#3336); before them, no handshake in
    the library proves a static key, so nothing asks it;
  - **the subject captured with each decrypted frame**, answered through
    `transport_t::peer_subject` while that frame is delivered, so the terminus hands it to
    `subject_lookup` and the ACL judges it. A frame with no subject is not delivered and is counted
    in `noise_stale`;
  - **held refused**: a DIAL link whose policy refused its peer, or whose peer was revoked, stays
    `dormant` and makes no attempt until the application calls `release_refused()`;
  - **`revoke`**: it ends every session bound to the key.

  The library ships the seam and no policy; trust on first use, pins and anchors are the
  application's. A host that is not an identity host builds the link exactly as before: no
  subject, never held refused, the same ten `noise_*` nouns and the same size. A node with no
  `subject_lookup` hook stays open (`acl_enforced()` false), which is no access control, not trust
  on first use.
- **A CWT verifier policy module, optional and outside core (#1995, CWT/COSE_Sign1 Ed25519
  verifier).** `tr::net::cwt::verifier_t<B, Cap>`, in `cpp/policies/cwt`
  (`libtracer/cwt/cwt_verifier.hpp`, target `libtracer::cwt`, built with
  `-DLIBTRACER_CWT_VERIFIER=ON` over the Noise crypto backend `B`), meets the Noise link's `verifier_policy`
  (#1994). It accepts a CWT signed with COSE_Sign1 under Ed25519 whose `cnf` names the peer's
  proven static key, whose `iss` is in an issuer set and whose key is not on a revocation list
  (both graph data, changed by ordinary writes), and whose `nbf` and `exp` (unsigned integers)
  bracket the application's `now`; it answers the RFC 8392 `sub` claim as the subject token (a choice of this module; issuer
  names are at most 8 bytes, also its choice). Its `revoke_listed` sink, subscribed to the
  revocation list with `verifier_config_t::links` set, makes one write both refuse the key's next
  handshake and end its live sessions (`link_list_t::revoke`, RFC-0038 §6.10). `judge` gives the refusal's reason.
  `Cap` is the credential receive cap, 256 by default and at most 512. Core links no crypto and
  no CBOR, and the module no crypto library of its own.
- **Ed25519 verify in the Noise crypto seam (#1995, maintainer decision 2026-12-25).** A backend gains
  `B::ed25519_verify` (libsodium's and OpenSSL's own; on psa the vendored Monocypher 4.0.2, since
  mbedTLS has none), always called through `tr::net::noise::ed25519_verify<B>`
  (`libtracer/noise/ed25519.hpp`), which applies one acceptance policy first: `S < L`, canonical
  `R` and `A` that each decode canonically to a point of prime order. Every
  backend then accepts exactly the same signatures, checked against RFC 8032 and every Wycheproof
  Ed25519 vector. See docs/modules/cwt-verifier.md.
- **A Noise link over UDP can be created from a connection SPEC (#2064, Noise link factory on
  host and ESP-IDF).** `tr::net::noise_transport_factory<Carrier>(host, carrier_config)`, in
  `libtracer/noise/transport_noise.hpp`, is the transport factory of the RFC-0033 Noise link over
  a datagram carrier (`udp_transport_t` with its `udp_config_t`, whose memory and wait module
  every link it builds uses). Register it under a kind name of your choice with
  `transport_vertex_t::register_transport_type`. The link runs the RFC-0038 patterns: an XXpsk3
  first contact, then IKpsk2 (see the #3336 entry for the handshake and the host seams it needs).
  The factory reads one kind-private key, `psk` (NAME, required): the key-store name the host
  resolves, never the key. A SPEC without it answers `TYPE_MISMATCH`, and a name the store does
  not hold answers `TRANSPORT_DOWN`. The node key, the peer key and the verifier are the host's,
  never SPEC keys. The deadlines are not SPEC keys either: they come from the host's `timing()`
  seam, in the units of the `now` passed to `transport_vertex_t::sweep`, and a SPEC that carries
  a removed deadline key is refused with `SCHEMA_NOT_FOUND` (#3412). The universal `max_frame` is
  the largest Tracer frame, and the carrier admits `max_frame + 25` bytes. The shared connection
  settings gain no field. A `noise::mark_store` host is refused at compile time, because it would
  keep the PSK name longer than the raw config lives; build such a link directly. Builds without
  a Noise crypto backend compile none of this.
- **The lwip-raw block: the socket and wait seams over lwIP's raw pcbs, driven from the
  application's main loop with `NO_SYS` 1 (#2149, NO_SYS wait adapter).** A target with lwIP
  and no RTOS runs the socket links unchanged. Their BSD calls reach the block's descriptor
  table, whose size is the build setting `LIBTRACER_LWIP_RAW_SOCKETS` (default 8). The block's
  wait adapter is one pass on the application's loop: `wait_module_t::run_once` fires every
  ready socket and never waits, so it does not read its timeout, and libtracer runs no thread,
  keeps no timer and reads no clock. TCP bytes stay in lwIP's pbuf chain until a read takes
  them, so a reader that stops reading closes the peer's window. A datagram socket holds one
  datagram and drops and counts the next. A connection that finds no free record is reset and
  counted on its listener. A build binds `kListedWaitSources` and `tr::inline_sync_t`. On a
  Linux host, `-DLIBTRACER_LINUX_LWIP_RAW=ON` builds the linux platform on lwIP's Unix port
  with `NO_SYS` 1 and routes the process's IPv4 socket calls to the table, for tests.
- **`tr::inline_sync_t`, a compile-time sync policy for a single-executor build (#2596, inline sync
  policy, S2).** The new inline block's header, `<libtracer/platform/inline_sync.hpp>`, defines
  `tr::inline_sync_t` for the existing `config_t::sync_t` slot. It is for a build where one context
  runs all libtracer work. Its mutex and shared mutex are empty types whose lock and unlock do
  nothing. A condition wait whose predicate already holds returns at once. A wait whose predicate is
  false, or a wait with no predicate, asserts, and aborts where asserts are compiled out, because no
  other context exists to end it; core's drain and contention waits find their predicate true on one
  executor. On such a build `graph_t::await` does not wait: an unchanged vertex answers `TIMEOUT` at
  once, and so does the synchronous AWAIT of an `op_resolver_t` with no await-defer sink. Nothing in
  it allocates or reads a clock. Bind it in your override fragment with `using sync_t =
  ::tr::inline_sync_t;`. The linux platform puts the header on the include path. The policy declares
  `kSingleExecutor`, which core reads as `tr::kSingleExecutor`. A single-executor build may set
  `kParkStripes = 0`, which was refused before, and the park table then shrinks to one stripe of
  empty types. `kParkStripes = 0` with any other policy is refused at compile time. On a
  single-executor build, `tr::net::kLinkThreads` is false, so a socket link given no wait module is
  refused (`start` returns false), as on the lwIP adapter, instead of running a thread of its own.
  The footprint sentinels' configuration now binds the policy with `kParkStripes = 0`. On a
  single-executor build, the control plane's re-entry checks
  (`tr::net::transport_vertex_t::kReentryStops`) stop the program in every build type, not only
  where `assert` is compiled in: with no-op locks a re-entered transaction would otherwise run on
  over half-changed state instead of hanging.
- **`tr::net::more_follows_t`: a producer's "more follows" hint for stream links (#3225,
  coalesce back-to-back frames).** While one is alive on a thread, each write the TCP and
  WebSocket links make on that thread asks the socket to hold its bytes for the write that
  follows (`MSG_MORE`); the first write without it sends them. A burst sent with the hint on
  every frame but the last goes out in full segments on Linux, with Nagle's algorithm off; the
  burst must end with an unhinted write to the same sockets. Bytes a burst leaves held on Linux wait
  for the kernel's probe timer, at least 200 ms; lwIP sends them at once, since its
  `MSG_MORE` only leaves the PSH bit off, and it leaves PSH off on every write of more than
  one entry, such as a WebSocket data frame, hinted or not. The bytes wait in the socket's own
  send queue: no timer, no clock read and no library buffer. UDP and the HTTP responder do
  not read it.
- **The lwIP blocks run on a Linux host, against lwIP's Unix port (#3258).** The linux platform
  takes `-DLIBTRACER_LINUX_LWIP=ON`: its socket and wait seams then come from the lwip-sockets
  block (the lwIP wait adapter and the socket write a chip compiles), over lwIP's Unix port
  fetched at configure time from the commit ESP-IDF v6.0.3 pins and built as ESP-IDF runs lwIP
  (`NO_SYS` 0, the core lock taken by the calling thread). The build needs a fragment that binds
  `kListedWaitSources`, and it is a build-tree test configuration: it installs nothing. The same
  block builds lwIP with `NO_SYS` 1 (`lwip_unix_nosys`) for a raw-pcb block's tests. A platform
  that links a library of its own names it in `LIBTRACER_PLATFORM_LINK_LIBRARIES`.
- **`config_t::kHotPathIram`: build the hot path for placement by a linker fragment (#3283, one
  out-of-line definition of the QSBR read-side entry).** A linker fragment places a function by
  its symbol, so each function it names needs exactly one definition. With the knob on, the QSBR
  read-side entry is one out-of-line function, `detail_qsbr::enter_placed`, defined in
  `qsbr.cpp`, and CI checks that a build with the knob on holds exactly one definition of it.
  Off by default: the entry stays inline, which saves a call per bracket on a host.
- **`wire::plain_value_payload` reads a plain `VALUE` from a span (#3286).** It returns the
  payload of exactly one opaque `VALUE` TLV through the grammar's one header parse, with the same
  acceptance and refusals as `tlv_node_t::over` on opaque TLVs, and `SCHEMA_TYPE_MISMATCH` for a
  well-formed TLV that is not a plain `VALUE`. It skips the walk stack `over` sets up for children
  an opaque TLV cannot have.
- **A u64 config key can be read and written (#3336, Noise identity patterns).**
  `config_reader_t::u64(key)` reads an 8-byte `VALUE`, as `u32` reads a 4-byte one, and
  `conn_spec_t::u64(key, value)` appends one. The two widths do not alias: an 8-byte `VALUE` is no
  u32, and a 4-byte one no u64.
- **A stream link's direct write can take the shared frame's builder (#3353, lwIP send by
  reference).** `stream_endpoint_t::write_gather(fd, vec, frame)` is an overload of the existing
  `write_gather(fd, vec)`, taking the `egress_once_t` (or any callable returning
  `egress_frame_t*`) the send already builds its shared frame with; the TCP and WebSocket links
  pass it. With the policy off it is `write_gather(fd, vec)` itself (the direct write's new
  builder argument is in 3353.changed-breaking). Every write still copies, and nothing else changes, unless the platform sets
  `LIBTRACER_SEND_BY_REF_MIN`, the compile-time by-reference policy, off by default: a record at
  that size is then built once as one whole wire frame, header and payload, in the link's egress
  block, and every session's socket write holds it by reference until its peer acknowledges it.
  The lwip-raw block's TCP write (`cpp/platform/blocks/lwip-raw/src/tcp_send.hpp`) is the first
  such write: a frame larger than lwIP's free send buffer goes by reference in pieces as the
  window frees, a per-session count of pinned frames (`LIBTRACER_LWIP_PINS`, default 4) skips and
  counts a frame only when every pin is held, and a build that sets the policy with lwIP's
  `LWIP_NETIF_TX_SINGLE_PBUF=1` fails to compile. No platform turns it on yet; the block's wait
  side (#2149) wires it in.
- **`sub_event_t` carries `subject` and `generation` (#3459).** `subject` is the subject the
  subscribe gate approved, borrowed for the callback like `producer` and `target`, and empty for
  the trusted owner. `generation` is the entry's generation, the one a guarded
  `:subscribers[N]` clear accepts (RFC-0030 §9.7), never 0 since every edge carries one
  (#3429). Both are filled for every door.
- **`graph_t::retire_room_t`, a rollback room on `register_vertex_key`, and
  `graph_t::unseal` (#3486, a refused connection creation rolls back completely).**
  `register_vertex_key` takes an optional `retire_room_t*` as a new last argument. When one is
  given, it draws, under the lock that publishes the vertex, what a later `retire` of that
  vertex needs: room for its rendered key, one subscriber-table entry per vertex of the
  subtree already at the address (levels from an earlier life included), and one park entry
  per value seam registered below it, given back when the room goes if no retire took them. It also seals the
  vertex: every registration below it answers `BACKPRESSURE` until `unseal(vh)` or the
  vertex's retirement, so the subtree cannot outgrow the room. `retire` takes the room as a
  new optional third argument and then draws nothing. The transport vertex registers a
  connection's identity vertex this way and lifts the seal when the creation call returns. So
  when a later step of the creation is refused (the connection table, the router's registry,
  or the link's receive start), the rollback's retire always succeeds, and the address never
  outlives the refused creation. The room is held only for the creation call, and the seal
  is a state of the existing registration byte, so neither adds RAM at rest.

### Changed

- **A single-piece owning frame no longer pays the rope tier's stack (#2342).** A link that
  delivers ropes hands a one-link frame to the span tier from its receiver, so the rope tier's
  frame is no longer beneath it. On esp32c6 the WebSocket client's owning receive path for a
  single-piece frame needs 624 B less stack (7,024 to 6,400 B), within 32 B of borrowed
  delivery. A frame of several pieces needs 16 B more (7,648 to 7,664 B), for the receiver's
  own frame.
- **A self-healed link keeps its drop counts across a re-dial (#2816, #2788).**
  `self_heal_link_t` adds each socket's `dropped_rx`, `malformed_rx` and `dropped_tx` to its own
  tally when it retires the socket, so `drop_stats()` no longer resets at a reconnect.
  `ws_client_transport_t` builds for ESP-IDF chip targets, on lwIP's sockets: its per-frame
  masking key is drawn from 32-bit state, which a chip's atomics take without a library call.
- **Every WebSocket socket turns Nagle's algorithm off (#3225, TCP_NODELAY on WebSocket
  sockets).** `ws_server_transport_t` sets `TCP_NODELAY` on every session it accepts and
  `ws_client_transport_t` on the socket it dials, on POSIX and on lwIP, through the setter the
  TCP link and the HTTP responder use. A reply larger than one segment, or a frame sent right
  behind an unacknowledged one, leaves without waiting on the peer's delayed ACK (tens of
  milliseconds on Linux defaults). Each frame leaves as it is written, so a producer that
  bursts frames without `more_follows_t` sends one segment per small frame: on loopback, a
  blast to one subscriber takes 0.87 segments per 64 B frame and 0.52 per 1 KiB frame, where
  Nagle's algorithm took 0.027 and 0.041, at one send call per frame either way. Its
  wall-clock blast throughput falls with it (figures pending the quiet-host bench). A producer
  that holds every write but the last with `more_follows_t` gets full segments back: 0.006 and
  0.034 segments per frame.
- **A gated operation whose cached ACL merge is current takes no lock (#3281, lock-free read of
  the effective-ACE merge).** `vertex_t::with_effective_aces` pins the merge with the thread's
  edge pin and checks the cache word on both sides of the pointer load, so it no longer locks
  the vertex stripe mutex on every gated read, write and fan-in delivery. Where the process has
  `membarrier`, the pin is a plain store and a rebuild pays one `membarrier` instead. A rebuild publishes the
  merge by pointer (`acl_state_t::eff`, an `acl_merge_t` in its own block, where
  `acl_state_t::eff_aces` held the table inline) and frees the merge it displaced at once, unless
  another thread is evaluating it; that one is freed by the next gate or rebuild on the vertex.
  The ADR-0078 publish CAS is unchanged.
- **The HANDLER-target fast path for trusted edges is withdrawn before release (#3287).** It
  cost ESP32-C6 fan-out and target delivery more than it saved on handler delivery, measured on
  IRAM-placed builds. A trusted edge's delivery to a HANDLER target is unchanged from v0.24.1.
- **Seven core files no longer include `<chrono>`, which none of them used (#3437, dead includes
  deleted).** Among them are the installed headers `graph.hpp`, `vertex.hpp`, `lkv_slot.hpp`
  and `op_resolve.hpp`. Code that reached `std::chrono` only through one of them includes
  `<chrono>` itself.

### Fixed

- **A shut TCP or WebSocket link delivers nothing more (#2951, delivery after shut_down).**
  `shut_down` leaves the socket open for the destructor, so the frames a read had already
  pulled in behind the one whose receive callback shut the link down, or was in flight across
  the owner's `shut_down`, were still handed to the receiver once that callback returned. The
  TCP dialler and listener, the TCP stream server and both WebSocket ends now drop a frame
  framed after the link is shut.
- **A stream server session whose peer leaves while other threads send to it is torn down
  (#3270, teardown race under concurrent broadcast).** A frame a sender left in a session's lane
  while another thread held its writer role could wait with no writer and no request for
  writability, when the driving thread's flush had found nothing to write and withdrawn the
  request; the session's paused reads then never saw its peer leave. The stream endpoint now
  keeps write interest while the session's egress is busy (`egress_peer_t::busy`): while
  another thread holds the writer role, or a frame waits, held or in a lane.
- **A delivery over an owner-wired edge is no longer dropped while the subject lookup is being
  re-installed (#3285, delivery subject at every wire door).** The fan-in gate read the lookup's
  slot before it checked for the owner's empty caller context, so a delivery that overlapped a
  `set_hook` republish of `graph_hooks_t::subject_lookup` could be counted as denied although the owner's verdict never
  depends on the lookup. The gate now checks the caller first: a trusted delivery calls no lookup
  and walks no ACL.
- **Noise: a handshake's ephemeral key is released after its last message; a crypto backend's
  key pair gains `clear()` (#3336, Noise identity patterns).** `handshake_t` clears its ephemeral
  X25519 pair as the pattern's last message is written or read, so on the psa-crypto backend its
  key slot is free before the link keys the new session: a rekey holds at most four PSA keys per
  end. `noise::crypto_backend` now requires `B::dh_key_t::clear()`, which the three backends
  provide, with `aead_t::swap()`: a finished handshake's session is promoted by exchanging keys
  with the current one, not by importing them again, so promotion takes no key slot and cannot
  fail, and the handshake slot no longer keeps the raw transport keys (64 B less per
  handshake). A handshake whose side cannot take a key (a full PSA key-slot table) is refused and
  counted in `noise_handshake_failed` on either side, the dialer's included; a link whose rekey
  is refused keeps its current session, and the links already up keep working.
- **A forwarded operation is judged at the mount's door under the same subject the terminus
  uses (#3347, door gate judges the per-peer subject).** On a relaying node the door gate
  (`fwd_router_t::door_allows`) judged a hop by the inbound link's name, while the terminus judged
  the same operation by its subject (`op_resolver_t::subject_for`): the per-peer subject on a
  link that mints one (a shared link, or one whose verifier returned a subject), and the link
  name otherwise. On such a link one peer's operation could get one verdict applied locally and
  another forwarded through a mount. The door gate now derives its subject through the same
  `subject_for`, so both verdicts agree. Links with no per-peer subject are judged under their
  name, as before. `op_resolver_t::subject_for` is now public.
- **A stream link's driving thread no longer spins while another thread holds a session's writer
  role (#3396, write interest handed to the role's holder).** After a flush that found the role
  taken, the driver kept write interest armed, so a level-triggered wait (`epoll`, lwIP) reported
  the writable socket on every pass until the holder let go. On one core with priorities, a
  driver above the holder never let it run again. The driver now leaves the request to the
  holder: it disarms, then marks the held role, and the holder's release finds the mark in the
  same read-modify-write that lets the role go and asks for writability again. Nothing is left
  waiting with nobody asking for the socket, and the release path gains no load.
  `egress_t::condemn_held` takes the link's `arm` callback, as `egress_t::send` does.
- **An installed non-default package now ships its configuration fragment, and a consumer
  compiled against a different `config_t` fails to link (#3436, config fragment installed,
  mismatch is a link error).** As ADR-0068 says, the install step now puts the
  `libtracer/config_override.hpp` the build found (on its `CMAKE_CXX_FLAGS` include path) beside
  `config.hpp`. Before, it shipped only the defaults, so a library built with a fragment and a
  consumer built without it laid out `vertex_t`, the stripe tables and `graph_t` differently and
  ran anyway. `graph_t`'s constructor takes a trailing `config_stamp_t<config_t>`, defaulted and
  empty, so its symbol names the configuration. A consumer whose configuration differs from the
  library's, in either direction, fails at link time and the error names it. Existing calls
  compile unchanged.
- **A subscriber edge is the same whichever door made it (#3447, one door for subscriber
  edges).** The owner's own `:subscribers[]` write, and `graph_t::subscribe(src, target)`,
  now look a target up among the mounts as a network write does: a target under
  `/net/<link>/…` binds the mount and delivers the residual to the remote, where it used to
  bind a local edge to a path no vertex holds. A target a mount cannot deliver to, a mount
  named exactly with nothing below it or a bus listener's own name with a residual, answers
  `INVALID_PATH` at every door (RFC-0021 §4.B.3, §F; RFC-0020). A wire subscribe naming a mount
  exactly is now refused too; it used to keep its arrival session silently. A mount-routed edge reads back in
  `:subscribers[]` with its full target `PATH`, byte for byte what the other doors store, so it
  can be found and cleared by path like any other. An owner's mount-routed edge is gated as the
  trusted owner, not as the mount's name. It costs one stored `SUBSCRIBER{PATH <key>}` per
  mount-routed edge in place of a 4-byte bare record; an edge with a local target is
  unchanged. `subscribe_wire` and the field write share one tail, `graph_t::admit_record`.
- **A self-heal link carries the connection token through sends and departure (#3496, self-heal
  link connection token).** `self_heal_link_t` now draws an epoch for each connection it dials and
  answers it from `link_epoch` and `inbound_reply_to` while it delivers that connection's frames;
  elsewhere it answers the link itself. `send_on` and both `send_to` overloads take the token, and
  drop and count (`dropped_tx`) a send whose token names a gone connection; 0 is the connection
  now. Each connection's departure (a loss, or the last release) is reported through
  `set_session_down_notifier` with its epoch, so the router releases the edges and deferred
  `AWAIT`s made over that connection, while the edges bound on the link itself
  (`subscribe_toward`) stay across a redial. `graph_t::evict_link_edges` for one connection's
  epoch keeps the link's departure-index entry and returns each evicted edge's charge with a
  session `RELEASE`; it fires no `END`, which the link's own departure still fires. A deferred
  `AWAIT` on a link with an epoch is now filed under the delivering connection's epoch.
- **The producer's owner can subscribe toward an inbound peer's vertex over that peer's own
  session (#3512).** An owner subscription whose target is `/<listener>/<peer>/<vertex>` below
  a peer-named listener now binds that peer's session instead of answering `INVALID_PATH`: the
  push reaches that peer alone, and the edge leaves when the session ends. One connection then
  serves both ways, so the node that accepted it can subscribe toward the dialer's vertices. A
  bus-peer first hop binds only for the producer's owner: any other writer's subscribe or `[N]`
  replace naming one is refused with `INVALID_PATH`, as before. The listener's own name with a
  residual is still refused (RFC-0020). Only a link that answers a session for each peer takes
  such an edge (the TCP and WebSocket servers); on a bus that keeps the default
  `bus_link_t::peer_route`, CAN among them, the edge could only broadcast, so the subscribe still
  answers `INVALID_PATH`. `wire_target_split_t` gains `peer_hop`. No RAM change.

### Changed (breaking)

- **The wait module's lwIP adapter runs on lwIP's own socket callbacks, and a build that
  compiles it runs no link thread (#2148, wait adapter on lwIP callbacks).** `wait_lwip.cpp`
  (the `LIBTRACER_SOURCES_WAIT_LWIP` group) replaces `wait_poll.cpp` (`LIBTRACER_SOURCES_WAIT_POLL`,
  removed): each attached socket's netconn callback marks it pending and rings the driver once
  per burst, and graph code runs on the driver, never in lwIP's tcpip task. A build that binds
  `kListedWaitSources = true` (the lwIP adapter's) now also has `tr::net::kLinkThreads` false:
  a socket link given no `wait_module_t` is refused (`ok()` false), and `posix_endpoint_t`
  holds no fallback pointer there, 4 B less per socket link on a 32-bit chip. The `epoll`
  adapter of a host build is unchanged and keeps the thread-per-link fallback. The adapter
  needs lwIP's sockets and FreeRTOS: the PlatformIO package compiles it on `espressif32` only.
- **A built-in udp, tcp or ws factory on a node with no wait module now refuses with `TYPE_MISMATCH`
  on every build without link threads (#2596, inline sync policy).** That covers the lwIP adapter's
  build (every ESP-IDF chip build), whether or not it binds `tr::inline_sync_t`, and a
  single-executor build. Before, such a link came up inert and answered `TRANSPORT_DOWN`. Now the
  factory answers `TYPE_MISMATCH` before it opens a socket, naming the cause. Migration: give the
  node a wait module before creating socket links (the chip's lwIP wait adapter, or the
  application's), or treat `TYPE_MISMATCH` as that cause.
- **A link's I/O store defaults to `tr::mem::io_source()`, with an opt-in bounded pool (#3093,
  link I/O source).** `link_memory_t::io`, `io_or_default()` and
  `transport_t::egress_source()` default to the new `tr::mem::io_source()` instead of
  `tr::mem::net_source()`. With the new `config_t::kLinkIoBytes` at its default, 0, it *is*
  `net_source()`, so no build changes behaviour. On a static-arena build (`kSlabPool` `false`,
  `kArenaBytes` nonzero) a nonzero `kLinkIoBytes` (a multiple of 64) carves that many bytes off
  the front of the arena into a recycling pool of power-of-two classes from 64 B, with no
  static byte added. **What enabling it means today:** a frame needs one block, so the largest
  class is the per-frame ceiling, and a draw beyond it is refused, the frame dropped and
  counted in the link's `dropped_tx` and `io_source().stats().refused`. Blocks never merge
  across classes, so once the region is carved a draw of another class is refused even with
  every block free, and a WebSocket client's large sends drop.
  `transport_vertex_t`'s `egress_src` and the built-in `register_*_transport` factories'
  `egress_src` now default to `nullptr`: the vertex's own tables stay on the net sub-pool, and
  each built-in link keeps its own default, `io_source()`. **Migration:** none while
  `kLinkIoBytes` is 0. A caller that wants link egress on the net sub-pool whatever the build
  passes `&tr::mem::net_source()` as `egress_src`, or `.io = &tr::mem::net_source()`.
- **The repository is laid out by implementation (#3250, top-level folders per implementation).**
  The C++ implementation lives under `cpp/`: the library is `cpp/core/` (headers, sources, tests,
  examples), with `cpp/bench/`, `cpp/backends/`, `cpp/integrations/` (ESP-IDF, PlatformIO,
  ESPHome and the ROS 2 `rmw_tracer` package) and `cpp/tests/` (the packaging fixture and the
  mesh testbed) beside it. The native Rust and TypeScript implementations are `rust/` and
  `typescript/`, and the conformance vectors every implementation must pass, with their driver
  and differential fuzzers, are `conformance/`. `bindings/` and the top-level `tests/` are gone.
  Paths change, not contents: a build that names a path in the tree (`cmake -S core`,
  `add_subdirectory(.../core)`, an `EXTRA_COMPONENT_DIRS` entry for the ESP-IDF component) takes
  the new one, e.g. `cmake -S cpp/core`. Header names and the installed CMake package are
  unchanged.
- **The core is its own module and CMake target (#3251, graph, mem and wire as one module).**
  The graph, vertices, subscribers, the FWD router and op resolver, ACL, the memory sources and
  reclamation, and the wire codec build as `libtracer_core` (alias `libtracer::core`). Their
  77 public headers are included as `<libtracer/core/...>`, e.g. `#include
  <libtracer/core/graph.hpp>`; the old `<libtracer/graph.hpp>` spellings are gone, with no
  forwarding headers. `libtracer` (alias `libtracer::libtracer`) is the library around core,
  the connection vertex, the links and their platform adapters, and links `libtracer_core`
  PUBLIC, so a target that links `libtracer::libtracer` still gets the whole node. The
  umbrella `<libtracer/tracer.hpp>`, the link and platform headers, and the application's
  `<libtracer/config_override.hpp>` keep their spellings. The installed package exports both
  targets, and the core archive installs as `libtracer_core.a` beside `libtracer.a`.
- **What every link shares is its own module and CMake target (#3252, links/common: link vertex,
  self-heal, egress, ingress and framers).** The connection vertex, the self-heal engine, the
  egress and ingress modules, the length-prefix framer, the transport factory and the connection
  spec build as `libtracer_links_common` (alias `libtracer::links_common`) from
  `cpp/links/common/`, against core alone. Their 7 public headers are included as
  `<libtracer/common/...>`, e.g. `#include <libtracer/common/transport_vertex.hpp>`; the old
  `<libtracer/transport_vertex.hpp>` spellings are gone, with no forwarding headers.
  `libtracer` links `libtracer_links_common` PUBLIC, so `libtracer::libtracer` is still the
  whole node. The vertex's default constructor, which registers the built-in links, is defined
  with the generated built-in dispatcher in `libtracer`; a target that links only
  `libtracer::links_common` constructs the vertex with `tr::net::slim_net`. The installed
  package exports the new target and installs `libtracer_links_common.a`.
- **The platform is one setting, and core and the links build on its seams (#3253, seam
  contract, platform blocks and the linux platform).** `LIBTRACER_PLATFORM` (`linux`, the one
  platform so far) selects `cpp/platform/<platform>/platform.cmake`, which composes the seams
  every platform provides by the same header names under `libtracer/platform/`: `sync`,
  `thread_id`, `socket`, `wait`, and optionally `bus` and `crypto`. A link whose seam the platform
  lacks fails at configure time with a message naming the seam. Core and links/common include
  these seam headers and no platform or thread header of their own. The pieces the platforms
  compose live in `cpp/platform/blocks/` (std, freertos, posix-sockets, lwip-sockets, epoll,
  socketcan, openssl, sodium, psa-crypto), with the seam contract suite (ctest label
  `seam_contract`) beside them. The header spellings change, with no forwarding headers:
  `<libtracer/core/wait.hpp>` becomes `<libtracer/platform/wait.hpp>`,
  `<libtracer/posix_endpoint.hpp>` becomes `<libtracer/platform/posix_endpoint.hpp>`,
  `<libtracer/thread_id.hpp>` becomes `<libtracer/platform/thread_id.hpp>`, and the three
  `<libtracer/security_noise_{openssl,sodium,psa}.hpp>` backends become the `crypto` seam,
  `<libtracer/platform/crypto.hpp>`, from the block `LIBTRACER_NOISE_CRYPTO` names; an
  installed package carries the backend it was configured with.
  `tr::std_sync_t` moves to the `sync` seam, with the new `tr::yield_thread`,
  `tr::nap_thread`, `tr::process_single_threaded` (out of `tr::view::detail`) and the
  `membarrier` fence. The new target `libtracer_platform` (alias `libtracer::platform`, archive
  `libtracer_platform.a`) holds the platform's adapters that build against core alone, the
  `epoll` wait on linux; `libtracer` links it PUBLIC, and the installed package exports it.
- **Every link is a module of its own (#3254, link modules: tcp, udp, ws, http, can and noise).**
  Each link lives in its own folder, `cpp/links/<module>/` (headers, sources and tests), and
  builds as its own target: `libtracer_tcp`, `libtracer_udp`, `libtracer_http`, `libtracer_ws`,
  `libtracer_can` (aliases and installed names `libtracer::tcp` and so on, archives
  `libtracer_<module>.a`), and the header-only `libtracer_noise` (`libtracer::noise`) when
  `LIBTRACER_NOISE_CRYPTO` names a backend. Each links links/common, and the socket links the
  platform (and so core); ws links http, which stands alone, so an application serves HTTP with
  `core` + `http` and no WebSocket. noise wraps any byte link and takes its crypto from the
  platform's `crypto` seam. The new option `LIBTRACER_TRANSPORT_HTTP` (default `ON`) builds the
  http module; `LIBTRACER_TRANSPORT_WS` needs it and fails the configure without it.
  `libtracer` (the whole node) links every module the build makes and generates its config-string
  link factory from the factory kinds of exactly those link targets. The installed package
  exports every module target, and `libtracer::noise` with the crypto library it was configured
  with. The header spellings change, with no forwarding headers: `<libtracer/transport_tcp.hpp>`
  becomes `<libtracer/tcp/transport_tcp.hpp>`, `<libtracer/transport_udp.hpp>`
  `<libtracer/udp/transport_udp.hpp>`, `<libtracer/http_responder.hpp>` and
  `<libtracer/ws_http.hpp>` `<libtracer/http/...>`, `<libtracer/transport_ws.hpp>`, `ws.hpp`,
  `ws_assembler.hpp` and `ws_framing.hpp` `<libtracer/ws/...>`, `<libtracer/can.hpp>`,
  `can_framing.hpp`, `can_reassembly.hpp`, `can_tx_pool.hpp` and `transport_can.hpp`
  `<libtracer/can/...>`, `<libtracer/security_noise.hpp>`, `security_noise_crypto.hpp` and
  `transport_noise.hpp` `<libtracer/noise/...>`, and `<libtracer/builtin_transports.hpp>`
  `<libtracer/common/builtin_transports.hpp>`. `tr::net::ws_http_seam_t` is declared in
  `<libtracer/http/ws_http.hpp>`, so `http_responder.hpp` no longer includes the WebSocket link.
  The static thread compiles into `libtracer_platform` beside the socket endpoint that starts it.
- **The static thread is the `sync` seam's, and the CAN link includes no thread header (#3256,
  the esp-idf platform).** `tr::static_thread_t` leaves the flat `<libtracer/static_thread.hpp>`
  for the `sync` seam, `<libtracer/platform/sync.hpp>`, with no forwarding header: the std block
  declares the POSIX thread (compiled into `libtracer_platform` on linux) and the FreeRTOS block
  the static task an ESP-IDF chip spawns. `tr::net::socketcan_link_t` runs its receive loop on a
  `tr::static_thread_t`, whose boot record it draws from `tr::mem::stack_source()`, so
  `<libtracer/can/transport_can.hpp>` no longer includes `<pthread.h>`. The SocketCAN stub moves
  from `cpp/core/src` to its own block, `cpp/platform/blocks/socketcan-stub/`, which every
  platform without SocketCAN compiles (an ESP-IDF chip, every PlatformIO platform), and
  `libtracer_can` links `libtracer_platform`, where the static thread is compiled.
  `LIBTRACER_PLATFORM` also names `esp-idf`, which ESP-IDF builds through the component in
  `cpp/platform/esp-idf/libtracer`.
- **QUIC, WebTransport, ROS 2 and the GPU backend are modules of the linux platform (#3257,
  linux-only modules under platform/linux).** Each lives in its own folder under
  `cpp/platform/linux/`: `quic/`, `webtransport/`, `ros2/` and `cuda/` (headers, sources and
  tests). QUIC and WebTransport are now two targets, `libtracer_quic` (`libtracer::quic`) and
  `libtracer_webtransport` (`libtracer::webtransport`, built on quic); `LIBTRACER_WITH_QUIC`
  configures both, and each links the platform (and so core) instead of the whole `libtracer`. A
  program that uses WebTransport links `libtracer_webtransport`. The ROS 2 package (`rmw_tracer`)
  and the GPU backend (`libtracer_cuda`) stay their own CMake projects over core, configured from
  their new folders. None of the four is selectable for a platform that does not carry it: the
  option or project fails the configure, naming the module. The header spellings change, with no
  forwarding headers: `<libtracer/transport_quic.hpp>` becomes
  `<libtracer/quic/transport_quic.hpp>`, `<libtracer/tls_profile.hpp>`
  `<libtracer/quic/tls_profile.hpp>`, `<libtracer/transport_webtransport.hpp>`
  `<libtracer/webtransport/transport_webtransport.hpp>` and `<libtracer/mem_cuda.hpp>`
  `<libtracer/cuda/mem_cuda.hpp>`. The installed package no longer carries the QUIC,
  WebTransport and TLS-profile headers, as it never carried their libraries. `cpp/backends/` is
  gone.
- **A `:settings.app.<name>` field read copies the stored bytes once, straight into the value
  block it answers with (#3284, single-copy field read).** The read no longer stages the bytes
  in a table-source buffer first, so a read of an N-byte field holds one N-byte block fewer
  and does one N-byte copy fewer: a 16 KiB field written and then read holds two
  18 KiB-class blocks at most, not three. A refused value block still answers BACKPRESSURE.
  `vertex_t::app_field_get` takes the value backend and fills a `view::view_t`
  (`app_field_get(name, backend, out)`) instead of filling a `mem::bytes_t`.
- **A field write is lent its payload, not handed a stored-value copy (#3297, field write by
  reference).** The terminus passes a `:field` WRITE's trailer-less payload bytes to the field
  surface for the call, drawing no value block and copying nothing first; a payload with trailer
  bits still takes the copy that clears them. The value `handlers_t::on_app_field_admit` and
  `handlers_t::on_app_field_write` receive is therefore borrowed for the call, and its view may
  reference a segment on the writer's stack: copying the view no longer keeps it. A hook that
  keeps or later applies the value copies its bytes, e.g. `value_ref_t::copy(value.bytes(), src)`.
  A `:subscribers[]` or `:subscribers[N]` write keeps its own copy of the SUBSCRIBER record, drawn
  from the graph's value backend, instead of a reference to the value it was handed, so a
  `graph_t::write` caller's bytes need only outlive the call.
  `rope_t::subrope` takes an optional block source its link chain spills into; the terminus
  passes the receiving link's, so a field payload a peer split across many links is charged to
  that link.
- **Noise link: device to device is an XXpsk3 first contact, then IKpsk2; NNpsk0 is deleted
  (#3336, Noise identity patterns, RFC-0038).** A Noise link now authenticates each peer on its
  own static key, the node's `:identity` ed25519 key in X25519 form, behind the fleet PSK. A
  dialer whose host holds the responder's key links up with `Noise_IKpsk2_25519_ChaChaPoly_SHA256`;
  one that does not makes a `Noise_XXpsk3_25519_ChaChaPoly_SHA256` first contact, with no
  automatic downgrade from one to the other. Every rekey is IKpsk2 with the same static keys and
  no credential. Every first message ends in the initiator counter, now in clear, and a 16-byte
  HMAC-SHA-256 keyed from the PSK, which the responder checks before any Diffie-Hellman, so a
  sender without the PSK, or a replay, still costs no public-key work and no memory. Each side asks
  the verifier once per handshake; the opaque credential rides in the handshake payload.
  NNpsk0, its type codes `0x01` and `0x02`, its 58- and 50-byte messages and its conformance case
  `noise/nnpsk0-appendix-a` are gone, with no compatibility path: an NNpsk0 peer and a peer on
  this binding share no type code. Host API changes:
  - `noise::link_host<Host, B>` requires `node_key()` (a `noise::node_key_t<B>`, installed with
    `install_ed25519(seed, public_key)` or `install_x25519(priv)`, which also holds the credential
    the node presents), `peer_key(peer_address, key)`, and the verifier seam's `verify` and
    `link_list()`. Every Noise link carries identity: a host without `verify` does not compile,
    so there is no default policy and no open fallback.
  - `noise::ed25519_to_x25519(key)` maps a peer's ed25519 key the way RFC-0038 §6.2 pins it,
    refusing a key that does not decode, has small order or lies outside the prime-order subgroup.
  - `handshake_t<B>` is one side of any of the three patterns (`pattern_t`), token by token, with
    `write`, `read` and `split`; `first_mac_key`, `seal_first_mac` and `check_first_mac` are the
    first-message MAC. `psk_state`, `first_payload_t`, `encode_first_payload`, `kProtocolName`,
    `kFirstMessageBytes` and `kSecondMessageBytes` are removed.
  - `noise_link_t` draws a handshake slot from `memory.state` per handshake (after the MAC and
    counter on a responder) and returns it when the session is promoted, so a link holds only its
    rest block between handshakes. A credential above `LIBTRACER_NOISE_CREDENTIAL_CAP` (256 by
    default, at most 512) is refused at the size check. `remote_static()` answers the session's
    peer key; `release_refused()` releases a link held refused; the eleventh `:stats.link` noun is
    `noise_identity_refused`. `pending_expiry` now runs from the first message, covering an
    XXpsk3 handshake's wait for its third message. The initiator confirms every new session at
    once with an empty transport message.
  - The key store seam `resolve_psk(ref, key)` is replaced by `psk(ref)`, which answers a
    pointer to the application's `noise::psk_t` (the PSK and its first-message MAC key, filled
    once with `psk_t::set<B>(key)`), or null for an unknown name. The host holds it at a stable
    address for the link's life; the link borrows it and keeps no copy of the key.
  - A link keeps one session at rest. The new session of a handshake lives in the handshake slot
    until it is promoted, and no previous session is kept after a rekey switches: a frame still in
    flight under the old keys is lost, counted in `noise_stale`. `noise_config_t::previous_expiry`
    and the factory key `previous_expiry` are deleted. `session_t` carries no peer address (one
    per link), and `noise_link_t::state_bytes()` answers the size of the block at rest.
  - The crypto backend contract gains `hash(a, b, out)`, SHA-256 over two parts, in place of the
    one-part `hash`, and `hash512(in, out)`; `hmac_from_hash` is replaced by `hmac_sha256`, which
    takes any message length.
  The `ws-*` conformance cases are re-based on `ikpsk2-link-up`. The separate NNpsk0 crypto
  harness (`bench_noise_crypto`, `cpp/bench/esp_noise_crypto`) is deleted; `bench_noise_link` has
  an IKpsk2 arm and an XXpsk3 arm.
- **An egress direct write is handed the send's frame builder (#3353).** The direct callable of
  `egress_t::send` was `egress_step_t()` and is now
  `egress_step_t(function_ref_t<egress_frame_t*()> frame)`, and the `Direct` of
  `stream_endpoint_t::egress_send` was `egress_step_t(int fd)` and is now
  `egress_step_t(int fd, function_ref_t<egress_frame_t*()> frame)`. A link now writes its direct
  write as `[&](int fd, function_ref_t<egress_frame_t*()> frame) { return write_gather(fd, rec,
  frame); }`; `frame` is the builder the send was given, by value, and a write that sends by
  reference builds the shared frame through it. Migration: add the builder parameter to each
  direct lambda, `[&](function_ref_t<egress_frame_t*()>)` for `egress_t::send` and
  `[&](int fd, function_ref_t<egress_frame_t*()>)` for `egress_send`, unused where the write
  copies.
- **A built-in link wires its own egress store from `memory.io` (#3359, stream servers draw
  egress from memory.io).** A TCP or WebSocket server built directly drew a send's gather
  temporary and its `::iovec` overflow from the base default, `mem::io_source()`, whatever
  `memory.io` it was given, because only the factories called `set_egress_source`. Every
  built-in link (the TCP and WebSocket servers, the TCP dialler and listener, the WebSocket
  client and UDP) now sets its base's egress store to `memory.io` in its constructor, so one
  `io` bounds all of a link's egress. `tr::net::with_egress_source` is removed: a built-in
  factory now passes its egress store as the link's `memory.io` (`builtin_link_memory` always
  sets it), and an out-of-tree factory does the same, or calls
  `transport_t::set_egress_source` itself. On a `transport_vertex_t` given its own
  `egress_src` and no node-wide default, a built-in stream link's frames and rings now draw
  from that `egress_src` too, where they drew from `mem::io_source()`.
- **`sub_event_t::link` now carries the link name its doc promised, and a new
  `sub_event_t::session` names the admission session (#3376, subscription event link and
  session).** `link` used to carry the op's caller context, which since #1846 is the
  subscriber's bound subject when a link binds one, so several links could report one string.
  It now carries this node's name for the link the op arrived over; an op no link carried (an
  embedder's `graph_t::write` naming its inbound link as the caller) still reports that caller.
  `session` is the session the edge is charged to: the string the session-admission hook's
  `ADMIT` and `END` carry for it. On a `REMOVED` it is the removed edge's session, which after a
  `[N]` replace or clear by another party is not the caller's. It is empty for an edge the
  owner made locally, and in every event of a build without `config_t::kSessionAdmission`, which
  charges no session. Both are borrowed for the callback, like the other fields.
  Migration: an observer that read `link` as the caller's subject reads it from its own
  admission hook's `ADMIT` (`session_event_t::caller`); one that paired each event with the
  `ADMIT` before it, to learn the session, reads `session` instead and keys its per-session
  edge count by it, dropping that session's entries on its `END`.
- **A build bound to `reclaim_strict_t` runs no link thread (#3383, strict reclaim refuses
  own-thread links).** `reclaim_strict_t` requires that no second thread runs inside a dispatch
  frame, and the thread-per-link fallback of a TCP, WebSocket or UDP link given no wait module
  is such a thread: a plane torn down while it delivered freed the receiver under it. On such a
  build `tr::net::kLinkThreads` is now false, as on the lwIP adapter: the fallback is compiled
  out, `posix_endpoint_t` holds no fallback pointer (one pointer less per socket link), and a
  socket link given no `wait_module_t` is refused at start (`ok()` false, no thread started).
  Builds on the default `reclaim_qsbr_t` are unchanged. **Migration:** give every socket link
  the node's wait module (`tcp_config_t::wait`, `tcp_server_config_t::wait`,
  `ws_client_config_t::wait`, `ws_server_config_t::wait`, `udp_config_t::wait`, or the `wait`
  argument of `transport_vertex_t`) and drive it from the application's one thread with
  `wait_module_t::run_once` or `wait_module_t::run`.
- **A SocketCAN link can wait on the node's wait module, and a build bound to
  `reclaim_strict_t` requires it (#3384, CAN reads on the app's thread under strict reclaim).**
  `socketcan_link_t` takes a `wait_module_t*` as its third constructor argument, and
  `can_transport_factory` takes one as its third argument. Given one, the link puts its socket
  on it and owns no thread: every frame is read and delivered by the application's thread
  inside `wait_module_t::run_once`, one frame per readiness turn. Given none, it reads on a
  receive thread of its own as before, except on a build without link threads
  (`tr::net::kLinkThreads`, any build bound to `reclaim_strict_t`): that policy rules out a
  second thread inside a dispatch frame, and a CAN receive thread delivering while a plane was
  torn down could leave the router freeing the receiver's context under it. There a
  `socketcan_link_t` given no module is refused (`ok()` false, no socket, no thread), and a
  CAN connection whose factory has none fails with `TRANSPORT_DOWN`. The `can` link module now
  links the platform's wait adapter. Builds on the default `reclaim_qsbr_t` are unchanged.
  **Migration (strict-reclaim builds):** register
  `can_transport_factory(reasm_src, rx_backend, &wait)` with the node's wait module, or pass
  it to `socketcan_link_t(ifname, recv_stack, &wait)`, and drive it from the application's one
  thread with `wait_module_t::run_once`.
- **Noise link: the deadlines are the host's, one set per module, and a link at rest is smaller
  (#3412, Noise per-link RAM).** `tr::net::noise_config_t` loses `retry`, `retry_cap`,
  `attempt`, `pending_expiry`, `rekey_after` and `reject_after`. They move to the new
  `tr::net::noise::timing_t`, which a link host answers from a new required seam,
  `timing() const`. Every link of the host reads that one immutable set, so no link keeps a
  copy. A host that returns a `static constexpr` set lets the build fold the spans into the code.
  `noise_transport_factory` no longer takes the `retry`, `retry_cap`, `attempt`,
  `pending_expiry`, `rekey_after` and `reject_after` SPEC keys, and it refuses a SPEC that still
  carries any of them, under any value type, with `SCHEMA_NOT_FOUND`. To migrate, move the six
  values from each `noise_config_t` (or SPEC) into the host's `timing()`. A link also stops
  holding a copy of the retry interval and pointers to its two sessions: it derives them. Its
  attempt and pending deadlines share one word, because a link only ever holds one of them. Its
  block at rest shrinks from 112 to 104 B on esp32c6 with the psa backend. A link's
  Noise-attributable RAM at rest there goes from 428 to 332 B on a build with blocking locks,
  and to 252 B with `CONFIG_LIBTRACER_INLINE_SYNC=y`, where the lock takes no byte. The 84 B left
  over the budget on a blocking build is the link's mutex, needed because an application thread
  may send on the link while its receive executor decrypts. Behaviour on the wire is unchanged.
- **`quic` and `webtransport`: a retired `ca`, `cert` or `key` SPEC key is now refused with
  `SCHEMA_NOT_FOUND`, not `TYPE_MISMATCH` (#3412).** The three factories that refuse a
  retired key (`noise`, `quic`, `webtransport`) now answer it the same way: the key is not in
  the kind's schema. A `tls` name the app's profile table does not hold still answers
  `TYPE_MISMATCH`, because that key is known and only its value names nothing. A caller that
  matched `TYPE_MISMATCH` to detect a stale TLS path key must match `SCHEMA_NOT_FOUND`.
- **A `vertex_handle_t` names one registration: a handle kept across a retire acts on nothing
  (#3428, stale vertex handle).** `retire` empties a vertex in place and a later registration at
  the same path reuses it, so a handle kept from before the retire used to read, write, await
  and subscribe on the new owner's vertex. The handle now carries the retirement generation it
  was minted under, and every `graph_t` door that takes one (the wire subscribe door and the
  subtree read included, ahead of any gate) compares it with the vertex's own, with
  `retire_generation` and `key_of`, which read no state of the registration, the exceptions:
  a handle from an earlier registration
  answers `NOT_FOUND`, as an unregistered vertex does, and never touches the new tenant. `retire` through such a handle is the idempotent no-op a
  second retire always was. Two handles compare equal only for the same registration, so a
  handle from before a retire no longer equals the one a re-registration returns; the new
  `same_vertex(a, b)` answers whether two handles address the same vertex. The handle is
  two words instead of one (8 B instead of 4 B on a 32-bit target, 16 B instead of 8 B on a
  64-bit one) and stays trivially copyable (ADR-0056 amendment). Nothing has to compare
  `retire_generation` by hand any more; it stays as a diagnostic read of the vertex's current
  generation. To migrate, use the handle `register_vertex` returns for each registration.
- **A subscription handle names one entry by its slot and generation: a stale unsubscribe
  clears nothing (#3429, entry generation).** `subscription_t` named a subscription by its
  producer and slot alone, so a second or stale `unsubscribe` cleared whichever edge had since
  reused the slot, and with a release hook released that edge's context. Every admitted edge,
  an owner's local one included, now carries a generation minted at admission, and
  `subscription_t` holds the producer and the entry (`subscriber_entry_t`, slot and
  generation, read with `subscription_t::entry()`). `unsubscribe`, `set_suspended` and
  `is_suspended` act only on the edge of that generation and answer `NOT_FOUND` otherwise, and
  `subscription_at` names the edge the slot holds when it is called. The target-form
  `graph_t::subscribe(src, target)` returns `result_t<subscriber_entry_t>` instead of
  `result_t<void>`, so an owner's edge has a generation a guarded `:subscribers[N]` clear or
  replace can name. A `:subscribers[N]` clear or replace now compares the entry's generation,
  not its callback, target and cold half, to know it lands on the edge it checked.
  `target_key_t`'s `same_record` friend is removed with that comparison, and `target_key_t`
  is now one pointer: the key's length moved into the key block, so the generation takes the
  word it freed. Sizes: the published entry stays 56 B on a 64-bit target and 32 B on a 32-bit
  one; a target key block grows 4 B on a 32-bit target (+0 on a 64-bit one, where the length
  rides the head's padding); the cold half shrinks 4 B on a 32-bit target (56 to 52 B); and
  `subscription_t` grows 4 B on a 32-bit target (8 to 12 B). On a 32-bit target a local edge
  with a key block of its own is net +4 B and a remote edge +0. `subscriber_t` shrinks 80 to
  72 B and `edge_view_t` 48 to 40 B on a 64-bit target.
- **The subscription observer reports every door (#3447, ADR-0076 Amendment 1).**
  `graph_hooks_t::subscription_observer` now fires for the owner's own `:subscribers[]` writes,
  both `subscribe()` sugars, `unsubscribe()`, the owner's `[N]` clear and
  `graph_t::expire_subscriptions()`, which used to be silent. The expiry sweep now reports one
  `REMOVED` per edge it clears, under the owner's empty subject, so an app that mirrors the
  observer no longer re-reads `:subscribers[]` after it. `sub_event_t::link` is empty for an op no link carried. An app that wants only what
  others caused filters on the event's `subject`, which is empty for the owner. A link's
  departure is still reported once, as the admission hook's `END`.
- **A subscriber target naming a mount exactly is refused at every door (#3447, RFC-0021
  §4.B.3).** A `SUBSCRIBER{PATH}` whose target is a mount's own name, with nothing below it,
  answers `INVALID_PATH` from a wire subscribe, a `:subscribers[]` write and
  `graph_t::subscribe` alike; the wire door used to keep its arrival session for it silently.
  Migration: omit PATH, or name a path that is not a mount; a SUBSCRIBER{PATH} naming a mount exactly now answers INVALID_PATH (0x0021).
- **A router's unset planes take its graph's net plane (#3486, router planes default to the
  graph).** Every `router_planes_t` member now defaults to null, and `fwd_router_t` fills each
  null one from the graph it is bound to: `link_src` and `rx` from `graph_t::net_source()`,
  `flat` and `egress` from the new `graph_t::net_backend()`. On a default graph that is the
  process net sub-pool, as before. On a graph built over an injected root it is that root, so
  `graph_t g(root); fwd_router_t r(g);` keeps the router's link state, receive scratch,
  flattens and reply egress in `root`, where they used to go to the process net pool unless
  four planes were named. A node that wants a plane outside its root still names it. Code that
  read a default-constructed `router_planes_t` member as `&mem::net_source()` reads null now.
- **The WebSocket server's admission hook can bind a subject (#3501, admission subject).**
  `ws_admission_seam_t::fn_t` returns a `ws_admission_result_t { verdict, subject }` instead
  of a bare `ws_admission_t`; the verdict value-initialises to `REFUSE`, so a hook that
  forgets fails closed. On a verdict that admits, the subject is bound before the 101 and the
  session's frames reach the `:acl` gates and a handler's `write_ctx_t::subject` under it, so
  a peer admitted by a header credential (`ADMIT_AUTHENTICATED`) is judged under the identity
  it proved, not its per-connection `p<slot>~<gen>` name. The subject passes the same check an
  ACCEPT's does (at most `kMaxSubjectChars`, 127, bytes and no control character) through the
  same bind step; one that fails it refuses the handshake and is counted in `peers_refused`.
  It may be a slice of the request the hook was lent. A pending session's ACCEPT binds its
  own subject in its place. No per-session state is added: the subject lives in the buffer an
  ACCEPT's already uses.
  Migration: return `{.verdict = v}` where the hook returned `v`, and add `.subject` where a
  header credential names the peer.
- **Terminus rope growth refuses instead of aborting, and the receiving link pays for it (#3589, refusing rope growth).**
  `rope_t::subrope(off, len)` now returns `std::optional<rope_t>`: a window whose chain cannot
  be drawn answers `std::nullopt`, not a shorter rope and not the end of the process. The window
  draws from the rope's own source, and the `src` parameter is gone. `tlv_view_t::body()`
  returns `std::optional<rope_t>`, and a refused child ends `children()` with
  `FLOW_BACKPRESSURE`. New: `rope_t::try_append`, `rope_t::try_copy(src)`,
  `rope_t::subrope_at(li, intra, len)` and `tlv_view_t::try_copy(src)`. The rope-tier terminus
  copies the request onto the receiving link's source, so every subrope its walk carves is that
  link's. A refused one drops the request as `BACKPRESSURE`, counted as `assemble_dropped` and
  answered from the stack. Migration: unwrap the optional (`*r.subrope(off, len)` where the
  window fits inline, or handle `std::nullopt`), and drop any `src` argument.

### Removed (breaking)

- **`frame_ingress_t` has no read-ahead (#2816, one WebSocket dialer).** Its `ReadAhead`
  template parameter and `kIngressReadAheadBytes` are removed: a read between frames offers the
  header slot alone, so a body is never copied and the driving task's stack carries no 1,152 B
  scratch. The WebSocket client reads this way, as the WebSocket and TCP servers already did; a
  lone small frame costs two reads (its header, then its body). Spell `frame_ingress_t<N>` for
  `frame_ingress_t<N, 0>`. `frame_ingress_t::read_with`, the single-buffer read, is removed too:
  a link with a socket calls `read`, and one whose bytes were read elsewhere hands them to
  `feed`.
- **`fwd_router_t::subscribe_toward` is removed (#3447, one door for subscriber edges).**
  Migration: write SUBSCRIBER{PATH target} to the producer's :subscribers[] (the owner's local write resolves mounts now).
  `graph_t::subscribe(producer, target)` writes exactly that record. A target under a mount
  binds the mount, and a mount named exactly answers `INVALID_PATH`. Unlike
  `subscribe_toward`, a target that names no mount binds a local edge rather than answering
  `INVALID_PATH`. The router's `flat` plane no longer funds a subscription's records: they
  draw from the graph's value backend, as every other door's do.
- **`conn_spec_t::keepalive_ms` is gone, and a `keepalive` config key is an unknown key (#3485,
  ignored keepalive key deleted).** The key was accepted and ignored so that old configs kept
  parsing, a compatibility shim nothing read. A config that still carries a `keepalive` pair
  gets what any unknown key gets: today it is dropped. A caller of `keepalive_ms` deletes the
  call; a kind that needs a keepalive parses its own key from its own config.

## [0.24.1] — 2026-12-21

### Added

- **An HTTP/1.1 responder on the WebSocket server's raw-HTTP seam (#3194, a node's pages and calls
  on the WebSocket port).** `http_responder.hpp`: `http_conn_t` takes the socket and first request
  head the seam hands over, and serves the connection on the same `wait_module_t` with no thread
  of its own. Its one buffer, sized at compile time (`http_conn_storage_t<Bytes>`, 128 to 65535
  bytes), holds the request head, the response head and each pulled piece of the body. The
  application writes its header lines into `head_window()` and passes their length to `respond` or
  `respond_pulled`; every request leaves that window at least `http_handler_t::header_room` bytes
  (`http_server_t`'s `HeaderRoom`), since a request head that would leave less than it plus the
  rest of the response head (`kResponseRoom`, 74 bytes) is answered 431. `http_handler_t` also
  names the connections' `wait_module_t`. `http_handler_t::more` writes each pulled piece into a
  window of the same buffer, so the application stages nothing and the responder draws no memory;
  a whole body passed to `respond` is sent from the application's memory, uncopied. A malformed
  head (no target, a bare CR or LF, a line with no name or with space before its colon) is
  answered 400. Requests carry no body: one that declares a body (any Transfer-Encoding line, or
  any Content-Length but a single `0`) is answered 413 with `Connection: close` and the connection
  closes, the body unread. The method is the application's to judge. A 204 or 304 goes out with no
  framing header and no body; a HEAD is answered with its GET's call, and only the head is sent,
  framing unchanged, the body neither sent nor pulled. Connections are kept alive between requests
  unless a `Connection` list carries `close`. A callback may `close()` its own connection, to drop
  a request unanswered or stop a pulled body: the close runs once the callback returns. `fd()`
  names the connection's socket from `adopt` through its `closed` callback.
  `http_request_t::header` answers `std::nullopt` for a header not sent and an empty view for one
  sent empty. `http_server_t<Bytes, Conns, HeaderRoom>` is a fixed pool of connections and the
  seam that hands them out: a newcomer takes a closed connection, else an idle kept-alive one,
  else it is answered 503. The responder reads no clock: `http_server_t::sweep(now, idle_deadline,
  stall_deadline)`, called on the driving thread with the application's own clock, closes a
  connection that waited for a request head since before the idle deadline, or whose peer took no
  byte of a response since before the stall deadline, and answers when it is due next.
- **WebSocket server: a request window and a busy limit (#3199).** A connection that has not
  completed its opening request (request line and headers) is closed with no response at its
  own window, `config_t::kWsRequestWindow` (5 000 in the caller's clock units by default),
  judged by the same `sweep(now, deadline)` as the auth window and counted in the new
  `stats_t::request_expired`; a session past its request and owing its credential keeps the
  auth window and `auth_expired`. `ws_server_config_t::max_sockets` and `busy_response` set
  how many connections the server holds (served, pending, or still sending their request)
  before the newest whose request completes is sent the application's busy response and
  closed, counted in the new `stats_t::busy_refused`; no older connection or admitted session
  is touched. The response is copied into one frame from the link's `io` source per refused
  connection, so its limit is the smaller of 65,535 bytes and that source's largest block; a
  connection whose response the source cannot hold is closed with none. What the client sent
  past its request headers is read off before the close, a best effort against a stack that
  resets a close with unread bytes. `max_sockets` at or above `max_peers` never acts.
  `stats_t::peers_refused` counts only the admission hook's refusals. The library reads no
  clock for either window.
- **Stream servers count a connection refused at accept (#3207).** A socket the WebSocket or
  TCP server closes at accept because no slot is free (`max_peers` reached, or the slot store
  refused a new slot) is counted in `peers_refused`, beside the WebSocket server's admission
  hook refusals; a connection answered busy past `max_sockets` stays in `busy_refused` alone.
  `slot_server_t::peers_refused()` reads it on both servers;
  `ws_server_transport_t::stats().peers_refused` is the same count. No admitted peer is ever
  evicted for a newcomer. `peer_stats_t` documents that it carries no time: an application
  that wants a session's age stamps each `(slot, gen)` tenancy from its own clock.
- **`ws::has_token` matches a token in a comma-separated header list (#3224, header lookup tells
  absent from empty).** `ws_http.hpp`: whole tokens only, in any case and with any OWS, as RFC
  9110 lists are read; `ws::upgrade_accepted` and the HTTP responder's `Connection: close` test
  both use it.

### Changed

- **Self-heal's `stop()` is the same disarm as every link (#2815, self-heal stop disarm).**
  `self_heal_link_t::stop()`, and `shut_down()` through it, shuts every socket down on any
  thread and waits for nothing: the peer sees each connection close at once. It frees nothing.
  The shut-down sockets and their file descriptors are freed by the next `sweep` (those no send
  holds) or by the engine's destructor, which for a connection a `transport_vertex_t` owns runs
  at `graph_t::collect()`.
- **A peer's control lane holds 11 frames (#3197, AWAIT answers never displace a queued reply).**
  `kEgressControlDepth` is 11: the replies of the one read a stalled WebSocket session may
  leave waiting (3) plus an answer to every AWAIT it may park (`config_t::kMaxAwaitsPerLink`,
  8), checked at compile time, so an AWAIT answered from a writer's thread while the session is
  not reading never sheds the session's own read replies or AWAIT answers. A
  `kMaxAwaitsPerLink` override above 8 fails to compile the WebSocket server. Forwarded records,
  replies to requests from other links and link-wide sends share the lane with no such bound;
  a full lane still sheds its oldest frame, counted. The ring is drawn only while a frame
  waits, from the link's own source: a stalled peer's control lane holds up to 11 waiting
  frames, each a copy of its reply (about 1 KiB for a 1 KiB READ reply), and a 60 B ring on a
  32-bit target; a peer that keeps up holds none of it.
- **A TCP server session's own replies are never shed while its reader stalls (#3210, TCP
  server reply bound).** The TCP server takes the WebSocket server's shape: it reads a session
  only while its egress is idle, at most twice per pass of the driver, and with no read-ahead,
  so one read completes at most two records (each prefix is read alone, each body straight into
  its segment with the next prefix). The replies one read leaves waiting, beside an answer to
  each AWAIT the session has parked, always fit the control lane (`kEgressControlDepth`); a
  `static_assert` checks the sum, so a `kMaxAwaitsPerLink` override above 9 fails to compile the
  server. A lone small record costs two `recv` calls, one for its prefix and one for its body.
  With a 1,152-byte read-ahead, one read completes every record it holds, and with the socket
  nearly full the lane sheds the oldest replies, counted in `dropped_tx`; the read-ahead is
  gone. A full control lane still sheds its oldest frame (ADR-0087 §2).

- **`self_heal_link_t` documents that every send returns before the engine is destroyed
  (#3201, self-heal send lifetime).** Documentation only; no signature or behaviour change. A
  send the application makes directly on the engine, from any thread, must return before the
  engine is destroyed; a frame the router routes already has. The destructor waits out its
  sockets' receive threads and any dial they have in flight, not a call another thread is
  still making.

### Fixed

- **An HTTP connection turns Nagle's algorithm off (#3224, TCP_NODELAY on raw-HTTP sockets).**
  `http_conn_t::adopt` sets `TCP_NODELAY` on the socket the raw-HTTP seam hands over, on POSIX
  and on lwIP, and a pulled response body asks the socket to hold each write for the next piece
  (`MSG_MORE`), the response's last write going out unheld. Without it, a response written as a
  head and then a body piece waits on the client's delayed ACK: about 40 ms per pulled response
  on loopback. A WebSocket session keeps Nagle's algorithm, which merges a burst of small frames
  into full segments; the TCP link sets `TCP_NODELAY` through the same setter.
- **HTTP responder: a kept-alive connection stays open on lwIP (#3235).** A response with no
  body view (a `HEAD`, a `204` or `304`, a response with no body, the first write of a pulled
  one) closed its connection right after its head on an lwIP target, with no
  `Connection: close`: the write handed lwIP an empty entry with no base, which lwIP's TCP
  write refuses after queueing the head. The responder now passes only the entries that hold
  bytes, as every other stream write already did.
- **HTTP responder: closes without a reset (#3235).** A connection that closes once its
  response is out (a refused request body, either side's `Connection: close`) ends its sending
  side, then reads off and drops what the client still sends until the client's own end, or
  until `http_server_t::sweep`'s idle deadline, so the client receives the whole response
  instead of a reset. The busy `503`, an idle kept-alive connection taken for a newcomer, and
  every other close end the sending side and drop what was already received first, without
  waiting for more. `http_server_t` documents its sizing: give it at least as many
  connections as a client opens in parallel (about six for a browser), or idle ones are
  taken for each other's requests.
- **HTTP responder: the closed callback hears why (#3235).** `http_handler_t::closed_fn_t`
  takes a third argument, `tr::net::http_close_t`: `IDLE` or `STALL` (closed by
  `http_server_t::sweep`), `EVICTED` (an idle connection taken for a newcomer), `BUSY` (the wait
  module refused the socket), `PEER` (the client ended or broke the connection, or a write
  failed), `APP` (`http_conn_t::close`), or `RESPONSE_CLOSE` (closed once its response was out).
  The socket is still open in the callback, so the error behind a `PEER` can be read there.
- **HTTP responder: a begun head is judged by the stall deadline, and the connection idle
  longest goes first (#3239).** A connection whose next request head has begun is now judged by
  `http_server_t::sweep`'s stall deadline, from the head's first bytes, and closed as `STALL`
  (it was already never taken for a newcomer). When the pool is full, a newcomer takes the idle
  connection idle longest as of the last `sweep`, by the stamp it keeps, instead of whichever
  was found last; with none idle it is answered `503`. A flood of slow request heads therefore
  meets `503`s and stall closes, and never takes the record of a client being served.

### Changed (breaking)

- **The self-heal engine owns no thread (#2304, self-heal without a worker thread).**
  `self_heal_link_t` runs each transition on the thread that makes it: an op, a binding, the
  application's `sweep(now, deadline)`, or a socket's own report on the wait. A dial starts a
  connect and returns, so a dormant or backing-off link costs no wakeup at all.
  - `acquire()`, `release()` and `born()` answer `std::optional<link_state_t>`: the state the
    caller writes to the connection vertex once its own lock is down. The caller then calls
    `born()` for the next one, until it answers none. `transport_vertex_t` does this for every
    connection it owns.
  - `liveness_publish_fn_t` answers `bool`: false when the calling thread cannot write (it holds
    the owner's lock), and the engine keeps the state for its next publish.
  - `connect_timeout` bounds a dial in flight on the application's clock: `sweep` stamps
    `now + connect_timeout` for it, and a call at or past that abandons it as a failed attempt.
  - The engine destroys a dead socket in `sweep`, called off a callback thread, or at its
    teardown. A socket the last release closes is shut down at once.
  - The constructor takes no thread-stack source.
- **A stream server keeps one pointer per slot and no per-session name (#3208, a TCP server peer
  within the NARROW 256 B budget).** A TCP server peer reads 248 B on x86-64 and a WebSocket
  server peer 360 B; the link object is the same size. The slot table keeps one pointer per
  session, and how a session is made and unmade is recorded once per server: a server derived
  from `tr::net::slot_server_t` passes `slot_server_t::kind_of<session_t>()` to its constructor,
  and the `make_session()` variance point is gone; the session class is constructed as
  `session_t(slot_server_t&)`. A session keeps no name: `session_base_t::name` and `name_view()`
  are gone, and the `p<slot>~<gen>` name is the session's `handle` spelled out wherever it is
  needed (`peer_name`). A name given to `peer_link`, `peer_route` or `close_peer` is read back
  to its handle, so the lookup is one slot rather than a walk. A name `enumerate_peers` hands
  its visitor is valid during that call only, for every bus link, the TCP and WebSocket servers
  included: a visitor of either server that keeps the name past the call keeps a copy.
- **`ws::header_value` answers `std::optional<std::string_view>` (#3224, header lookup tells
  absent from empty).** A header not sent is `std::nullopt`, and one sent with no value is an
  empty view; no null-`data()` sentinel is part of the contract. A caller that only wants the
  value writes `.value_or("")`. `http_request_t::header` returns it unchanged.

### Removed (breaking)

- **`kSelfHealWorkerStackBytes` is removed (#2304, self-heal without a worker thread).** The
  self-heal engine has no thread to size. Nothing reads a binding of it in an override
  fragment: delete the line.

## [0.24.0] — 2026-12-19

### Added

- **The WebSocket server admits, authenticates and serves HTTP on its own port (#2152, own
  WebSocket server on lwIP).** `ws_server_config_t` gains three seams, set at construction:
  `http` (`ws_http_seam_t`): a request that is not an upgrade is handed to the application with
  its socket and its request line and headers (a body stays on the socket), so its pages share
  the WebSocket port; `admission`
  (`ws_admission_seam_t`): asked with the handshake's bytes before the 101, it answers `REFUSE`,
  `ADMIT`, `ADMIT_AUTHENTICATED` or `REFUSE_AFTER_UPGRADE` (the 101, then
  `refusal_close_code` and, when set, `refusal_close_reason`, at most `kMaxCloseReason` (123)
  bytes); `auth` (`ws_auth_seam_t`): every message of a pending session reaches
  it and nothing else until it answers `ACCEPT` (with an optional reply frame and a subject that
  `peer_subject` then answers), `CONTINUE` or `REJECT` (close `kCloseAuthFailed`, 4401). A
  pending session is not listed, broadcast to, resolved or announced, its messages are held to
  `config_t::kWsPendingMaxMessage` bytes off the frame header, and the application's
  `sweep(now, deadline)` closes it with `kCloseAuthTimeout` (4408) once the first check that saw
  it falls below the deadline, however much it sends. The same window covers the opening
  request: a connection is pending from accept, and one that has not completed its request
  within the window is closed with no response, also counted in `auth_expired`. `close_peer`
  sends `kCloseRevoked` (4403) first. `ws_server_transport_t::stats()` counts `peers_refused`,
  `auth_rejected`, `auth_expired` and `rx_dropped_oversize`. The auth window is the
  compile-time `config_t::kWsAuthWindow` (10 000 in the caller's clock units), judged apart
  from the frozen-peer deadline `sweep` is passed.
- **The WebSocket server counts what its sessions lose at close (#3154, a produced reply is
  never dropped silently).** `ws_server_transport_t::stats()` answers frames still held as sessions
  closed (`lost`), sessions closed by a cut frame (`cut_frame`) and sessions closed by a socket
  error with no frame cut (`socket_error`), each told by the read that ended it, not by `errno`.
  A session is read only while its egress is idle (no frame held for the socket, none waiting in
  a lane, no other sender writing), and one read completes at most as many requests as the
  control lane holds replies, so a reply it produced is never shed while it lives. Frames
  pipelined behind the opening handshake stay on the socket for that same bounded read.
- `slot_server_t::peer_stats_t` gains `endpoint_str` (the peer's `<ipv4>:<port>`), `subject`
  and this session's traffic, `rx_frames`, `rx_bytes`, `rx_drops`, `tx_frames`, `tx_bytes` and
  `tx_drops`, kept with no clock read in a WebSocket session's own record (24 B per session);
  a TCP session keeps none and reports them as 0. A kind whose sessions keep them names each
  session's counters to `broadcast` and `send_session` (their new `counters` argument), with no
  dispatch on the send path, and answers `counters_of` for the stats walk.
  `slot_server_t::tx_slots_busy()` counts the sessions whose egress holds a frame, of
  `tx_slot_capacity()`, the session cap.
- `wait_source_t::pauses_read`: a source whose write interest is armed is not read until it is
  disarmed. `wait_module_t::pause_reads` pauses a source's read interest whatever its write
  interest: the WebSocket server pauses a session whose egress another thread is writing, and
  that writer lifts the pause as it lets the egress go idle, so the wait never reports bytes
  nobody reads yet. That writer lifts it inside `egress_t::with_role`, which runs a function in
  a peer's writer role, where its socket is still its own, and lets the role go, leaving what
  waits to the socket's writability. On
  the lwIP wait, a change made on the driving thread rings no doorbell.
- **`wait_module_t::run_once(timeout_ms)` runs one pass and returns (#2152).** It waits at most
  `timeout_ms` for a ready source or a wake from another thread, dispatches what is ready, and
  answers false once `stop` was called, so an application loop of its own drives the node's
  module and its sockets' readiness. The module reads no clock: the caller derives the timeout
  from its own. `run()` is `run_once(kWaitForever)` in a loop. `wake()` ends a blocked pass's
  wait from any task (not an interrupt), so work posted from elsewhere is looked at at once.
- **READ-budget refusals are counted (#2890, RFC-0010 Amendment 7).** With
  `config_t::kReadBudget` non-zero, a READ refused over the budget is counted in the session
  that sent it. `read_tally_t` gains `refused` beside its word, read through `refused_count()`.
  Every link publishes `read_budget_refused` in `:stats.link.<child>`: the refusals it could not
  attribute to one of its sessions, which on a link that is one session is all of them. It counts
  per tenancy and is cleared when the link is attached again. A stream server's slot keeps its
  own count, reset with its tally at a new session. With the budget off, nothing is added:
  `no_read_tally_t` stays empty and the noun is not published.
  `read_census_t::over` now returns the tally a refused READ was counted in, or null.
- **`transport_t::set_session_down_notifier` (#2910).** A flat link that carries several
  sessions (a TCP or WS listener with `peer_named` false) reports each session's departure with
  the session's handle, from the thread that saw it and with no transport lock held. The default
  ignores the call, so a single-session link, a datagram link and a peer-named link are unchanged.
  `bus_link_t::store_peer_down` is the protected store behind it and behind
  `set_peer_down_notifier`.
- **The posix stream listeners publish per-session READ-budget refusals (#2997).**
  `slot_server_t::enumerate_peer_stats` visits every session `enumerate_peers` lists, with a
  `peer_stats_t` of its name, slot, generation and `read_budget_refused`: the READs that session
  was refused over the budget in its tenancy (0 with the budget off). It covers the TCP and
  WebSocket server transports and is read under the lock a new tenancy resets the count
  under.
- **The retire park gives capacity back in `graph_t::collect()`, and `graph_t::park_capacity()`
  reports it (#3059).** When the most the park held during a `collect()` call (parked entries
  plus the room `reserve_park` promised) is at most a quarter of its block, the park moves into
  a block of twice that, or returns the block when that is zero. So the call that drains a burst
  keeps the block and the call after it gives it back, and a park that fills to the same level
  between calls keeps its block. Best effort: a refused smaller block leaves the park as it is
  and `collect()` still frees every ripe entry. The new `tr::mem::block_array_t::shrink(keep)`
  is the one shrink path. `reserve_park` falls back to exact growth when the doubled request is
  refused, as `retire` does.
- **`config_t::kWsPendingMaxMessage` bounds what a WebSocket server session not yet admitted
  assembles (#3067).** Default 4096 bytes; `tr::net::kWsPendingMaxMessage` is its transport-plane
  spelling. Its consumer is `ws_server_transport_t`; the ESP-IDF component binds it from
  `CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE`.
- **`transport_t::link_epoch` and `link_epoch_t`.** A link whose connections can follow one another
  answers which one is the present one, as a `peer_handle_t`; the default, not valid, is a link
  that has none. `tcp_transport_t` and the TCP and WS servers answer it. `send_on` and the
  retained `send_to` take it as a token, and a send, reply or delivery for an epoch that has passed
  is dropped and counted in `drop_stats().dropped_tx`. On the TCP and WS servers the gathered
  `send_to(reply_to, iov)` takes a session's handle, never the epoch: a frame given the epoch there
  names no session and is dropped and counted the same way. `self_heal_link_t` answers the default,
  no epoch: its sockets come and go under one link, and a subscription made over it is delivered on
  the socket a heal brings up.
- **`transport_t::send_on` and `bus_link_t::peer_route`.** A forwarded frame leaves through
  `send_on(to, iov)`, where `to` is the session the hop resolved, or the link's epoch; the default
  ignores `to` and sends. `peer_route(name)` is `peer_link` with that session, as a `peer_route_t`;
  the default answers no session. A custom kind that overrides `link_epoch` overrides `send_on`
  too, and a link that wraps another one forwards both or neither.
- **`tr::net::draw_generation` and `tr::net::generation_for` (`peer_handle.hpp`).**
  `draw_generation()` draws a generation from the one process-wide counter that links' epochs and
  sessions' generations share; it is never 0. `generation_for(word, to)` is the generation a send
  is for: the one token `to` carries, or `word`'s present one for a token that carries none.
- **`graph_t::expire_subscriptions()` clears the subscription edges admitted under a subject
  that no longer has READ.** READ is tested when a subscription is admitted and on every read; an
  admitted edge delivers until it is cleared or its link departs. The application calls this from
  its own expiry or housekeeping tick, and after an `:acl` write that withdraws READ. Each edge is
  judged as a read by the subject the edge was admitted under would be, by the same gate and the
  `now` the subject hook supplies: the library reads no clock and runs no timer for it. A cleared
  edge is cleared as its owner clears it with `:subscribers[N]`; an edge the owner made itself is
  never cleared, and no ACE is removed. It returns the number of edges cleared, 0 when no subject
  hook is installed, and `BACKPRESSURE` when the table source refused the list of vertices to
  visit or a thread was waiting to take the map lock exclusively; a later call may succeed. It is
  one walk of the vertex tree and one READ judgement per held edge, paid when the application
  calls it; nothing is added to a write, a read or a delivery, and nothing is stored per edge or
  per vertex.
- **`vertex_t::edge_slots()`** answers how many `:subscribers[N]` slots a vertex has handed
  out, cleared ones included.

### Changed

- **Every connected transport now fires its link-state notifier with an up (#2835).** A
  one-peer TCP listener fires one at every accept, a QUIC link at every CONNECTED, a WebTransport
  link when its session comes up, a flat `tcp_server_transport_t` or `ws_server_transport_t` when
  its first session opens, and `noise_link_t` when its first session, or the one after a session
  boundary, is sending. Ups and downs alternate and agree with `link_up()` when they fire, except
  a Noise session boundary's down, which fires while the new session already sends. A flat
  server's `link_up()` is now false while it has no open session, and takes the server's session
  lock, so a visitor passed to `enumerate_peers` or `enumerate_peer_stats` must not call it on
  the same server. Noise's first session is an up, no longer a down.
  `stream_endpoint_t::accept_one` now returns `[[nodiscard]] bool`: whether the link came up. A
  notifier that only evicts ignores `up = true` and is unaffected.
- **Fault-injection seams are tag types, called through one helper (#2849).** Each test-only
  hook is now the static `hook` member of a tag type, called through
  `tr::detail::fire_fault_hook<Tag>(args...)`. That helper holds the `kFaultInjection` test
  and the null test, so no call site branches. A test arms `tr::detail::probe_fail_hook_t::hook`
  where it armed `tr::detail::probe_fail_hook`, and likewise for `write_fault_inject_hook`,
  `egress_open_close_hook`, `egress_flush_hook`, `tr::net::detail::slot_taken_hook`,
  `slot_teardown_hook`, `directed_send_hook`, `tcp_peer_publishing_hook` and
  `ws_peer_published_hook`. A default build still emits none of them, now also under clang at
  `-O0 -g`. The new seam `tr::detail::admit_count_raised_hook_t` is called by
  `graph_t::admit_subscriber` between the subscriber-count raise and the edge slot change,
  under the shared map hold; the graph tests run a racing write or assign there.
- **A subtree walk's tables draw from the receiving link's source (#2872).** The composed read
  and the `:children[]` listing build tables a peer sizes: the collect stack, the node table,
  the member chain and the reply chain. When a peer's request drives the walk, they now draw
  from the source of the link it arrived on, which the router passes as
  `tr::graph::inbound_ref_t::walk` (its `rx_for` source, the one the request was decoded into).
  A refusal there answers `BACKPRESSURE`, with no fallback to the graph's table source. A local
  read is unchanged. API: `graph_t::read` (both the value and the field form),
  `read_subtree_folded` and `read_children_folded` take a trailing `mem::block_source_t* walk`,
  defaulting to null, the graph's table source. `inbound_ref_t` gains the `walk` member and a
  fifth constructor argument for it.
- **`retire` reserves park room per detached value seam (#3059)**, found with the new
  `vertex_t::has_value_seam()`. A retirement that detaches no seam takes no park room.
- **A connection's removal retires its identity vertex first (#3059).**
  `transport_vertex_t::remove_connection`, and a `NAME` write to a module's `conn` endpoint,
  retire the vertex before the entry and the route go. When the retire is refused (a table
  cannot grow, or the park is at `kParkEntries`: a retire takes one slot per value seam in the
  subtree, and the plane reserves only its own), the removal answers `BACKPRESSURE` and the
  connection is left exactly as it was, so it can be removed again: retire the application's own
  vertices beneath the connection first, or call `collect()`, and repeat the removal.
- **A plane destroyed while a connection's retire is refused asks once more (#3059).**
  `transport_vertex_t`'s destructor calls `collect()` and repeats the removal. If the retire is
  refused again, the connection is taken down all the same, and so is a creation that is rolled
  back under a refused retire: the identity vertex stays registered, and its `:children[]`
  listing answers an empty listing that names no link.
- **A QUIC or WebTransport server link admits a new peer once the previous connection has
  closed.** A peer that reconnects at once may be refused and connects again.
- **A heap-rooted build bounds the receive segment its default rx backend draws (#3066).** A new
  compile-time `config_t::kRxMaxSegment` (default 16 MiB) is the receive-source capacity where
  `tr::mem::kHeapRoot` is `true`: `heap_backend_t::max_segment_size()` answers it there instead
  of an unbounded size, and on such a build `tr::view::alloc_rx` draws nothing for a frame above
  a backend's `max_segment_size()`. A frame above it is shed whole and counted, a resource
  refusal like an exhausted source, and the peer is not told: a TCP link reads it past, counts
  it in `dropped_rx` and stays up; a UDP link refuses the datagram whole and counts it in
  `malformed_rx`; a WebSocket link's cap is already the smaller of `max_frame` and the backend's
  capacity, so the frame is counted in `malformed_rx` and the connection fails. On a heap-rooted
  build whose bound is below a peer's frame (for example the 32 KiB ESP-IDF default), a WebSocket
  peer that sends a frame over the bound therefore has its connection closed; #3069 tracks
  shedding such a frame as TCP does. No frame is
  truncated, no counter or byte of RAM is added, and slab-pool and static-arena builds are
  unchanged, their receive path included.
- **A value delivered from the writer's stack and kept by several sinks costs one block (#3092).**
  `value_ref_t::keep` of a HANDLER vertex's write, a `retention_t::NONE` relay's value or a
  branch slice draws one block from the graph's value source on the first keep, and every later
  keep of the same delivery shares it with one refcount bump, from any thread during the call.
  `value_storage_t` carries one word for this, and its constructors take an optional
  `mem::block_source_t*` to draw from; storage given none draws a block per keep from `keep`'s
  `source` argument. A delivery that nothing keeps draws nothing.
- **What a subject hook (`subject_lookup_fn_t`) answers, and what each answer means for a held
  edge.** `ACCESS_DENIED` says the caller is not a subject: the operation is refused, and
  `graph_t::expire_subscriptions()` clears the edges that caller holds. Any other error code
  says the hook reached no answer this time: the operation is refused, and the edges stay and
  are judged again on the door's next call. A hook whose append to the token buffer is refused
  (the source is exhausted) returns `FLOW_BACKPRESSURE` or another code that is not a denial.
  One that answers `ACCESS_DENIED` there works, and its caller's edges are cleared by the door,
  because that is what the answer means. The examples' `put_subject` answers
  `FLOW_BACKPRESSURE`.
- **Docs: who evaluates the per-hop authorization (RFC-0029 erratum 2026-12-07).** A hop is a
  host that receives a `FWD`. A producer originating a delivery is not one: where the edge holds
  a chain it validates the chain's first element to choose between the chain and the canonical
  return route, a refused first element sends the same delivery by the canonical route, and the
  delivery is authorized by WRITE on the target. Reference 05, 03 and `docs/spec/v1.md` carry the
  scoping, and reference 05's note on the connection-vertex layout says it describes a host
  relaying a frame through a mount.
- **Docs: what an ACE's expiry bounds (RFC-0035 erratum 2026-12-07).** Reference 05 §`0x0A`
  states that READ is evaluated at admission and on every read, and that an admitted edge
  delivers until it is cleared or its link departs. `delivery_drops_t::denied` counts a WRITE
  refused by the target's `:acl`; the producer's choice of route counts nothing.
- **Removing a bus link's child departs its open sessions.** `fwd_router_t::remove_child` on a
  bus mount runs each seated session's departure, so its tenancy word is cleared and its anchor
  retired; a re-add of the same name finds no holder, and a departure the link announces after
  the removal changes nothing. The link-token seam is asked twice per remote subscribe or field
  write it answers with a pair: once to admit, and once to re-test the session after the write
  lands.
- **A `:subscribers` write that names its session with no pair is refused.**
  `graph_t::write` on a `:subscribers` field (an append or an `[N]` replace) with a non-empty
  `session` and no `session_link` pair answers `INVALID_PATH`, as `subscribe_wire` does for a
  subscribe with no pair. Only a write with an empty `session` falls back to the caller.

### Fixed

- **An attach and a disarm of one source are ordered (#2147).** `wait_module_t::attach` on the
  epoll adapter takes the module's lock, as the lwIP adapter's does. A disarm that comes second
  takes the source off the wait; one that comes first does nothing. `attach` and `disarm` lock on
  a stopped module too.
- **A disarm on the epoll adapter removes the descriptor its attach registered (#2147).**
  `wait_source_t` records it in `registered`, which replaces `attached` on an `epoll` build
  (-1 while detached; `want_write` modifies the same descriptor). The record grows 24 -> 32 B
  on x86-64 and `posix_endpoint_t` 48 -> 56 B; the lwIP adapter's record is unchanged. A delete
  refused for any reason but EBADF or ENOENT leaves the source attached.
- **No server session opens while its link is shutting down (#2147).** An accept or a WebSocket
  handshake that completes after the shut-down began leaves the slot closed and announces no
  arrival.
- **The size-class table's documentation matches the allocator.** `default_config_t`'s
  table comment states that the one-eighth waste bound holds above 128 B, and that a request
  above the last row is drawn from the root as one block at its own size. No class, size or
  behaviour changes.
- **A Noise dial before the first sweep keeps its whole handshake budget (#2736).** A
  `noise_link_t` measured its retry and attempt deadlines, and a responder its pending-session
  expiry, from a `now` of 0 when the handshake started before the link's first `sweep`, so the
  first real `now` could abandon the attempt at once. Those deadlines now count from the first
  `now` the application supplies. No clock is read.
- **An oversize TLV length is `FRAME_INVALID` (#2885).** This aligns the codec with RFC-0001 §C.3
  and RFC-0002's `tr::frame::invalid`. `parse_header` refuses a declared `length` above the new
  compile-time `config_t::kMaxTlvBytes` as `FRAME_INVALID` on every header, whether or not the
  TLV's bytes are all present. The default is 16 MiB; a NARROW build may lower it in its override
  fragment, never below `0xFFFF` (a `static_assert` holds that). A short TLV at or under the bound
  is still `FRAME_TRUNCATED`.
- **A flush with nothing waiting takes no writer role (#2888).** `egress_t::flush` returns before
  its claim when no lane and no held frame wait. A send that landed while an empty flush held the
  role took the waiting path, where a frame its builder could not keep (the ESP WebSocket
  client's frame sized to its TX budget) was shed instead of written. The ESP client's receive
  loop flushes on every poll turn, so this also drops a compare-and-swap per turn there.
  `tr::detail::egress_flush_hook` is a new fault-injection seam, called with the role held.
- **A session that leaves a flat TCP or WS listener releases its deferred AWAITs at once
  (#2910).** The router used to keep them until a write to the vertex, the next session in the
  same slot, the link going down or teardown. A departure now releases exactly the departed
  session's waiters; another session's, including a successor's in the same slot, stay parked.
- **A stream server's broadcast counts the sessions it skips, and a session closed by the
  liveness check is no longer listed (#2970).** A TCP or WS listener's broadcast reaches only
  open sessions. One accepted but not yet open (a WS peer before its 101) used to be skipped
  without a trace; each such skip is now one shed frame in `drop_stats().dropped_tx`. A session
  that `sweep` closed drops out of `enumerate_peers` at once, rather than when its teardown runs.
- **`heap_source_t` returns `nullptr` on exhaustion on runtimes built without exceptions (#3059).** A new
  compile-time `config_t::kCxxExceptions` (default `true`) says whether the build's C++ runtime
  can catch its own allocation throw; `tr::mem::kCxxExceptions` reads it back, and
  `tr::mem::kTuHasExceptions` says whether the translation unit itself has exceptions. Where it
  is `false`, `tr::mem::heap_source_t::acquire` / `reclaim` (and `tr::detail::probe_bytes`,
  which draws through them) take `std::malloc` / the C library's `aligned_alloc` / `std::free`
  instead of the global nothrow `operator new`, which a runtime built without exceptions
  implements by calling the throwing form. `false` is always safe; `true` in a translation unit
  built without exceptions fails a `static_assert`. Hosted builds keep `true` and behave as before. The
  PlatformIO package binds it from the compiler's `__cpp_exceptions`, the ESP-IDF component
  from `CONFIG_COMPILER_CXX_EXCEPTIONS`.
- **A write overlapped by a retire stores and delivers nothing (RFC-0009 §B.6.1).** The store now
  re-checks the vertex's retirement generation and registration inside the slot's own ordering
  against the retire's clear of the last-known value. When a retire completed after the write
  resolved its vertex, the value is dropped and the write delivers nothing; it still answers
  success and is counted in `delivery_drops().no_target`. Awaiters are still woken. Each LKV slot
  policy gains `store_if`, the predicate-guarded form of `store`.
- **An operation that overlaps a retire and a new registration at the same address answers
  `NOT_FOUND` (RFC-0009 §B.6.1).** An operation now reads the vertex's retirement generation when
  it resolves the vertex and re-tests it before it acts, so it is never applied to a later
  registration at that address. A handler write runs the `on_write` seam it loaded only while
  that registration holds, and uses that seam's `deliver_written`; a retention-`NONE` write
  delivers only while it holds; an app-field write stores and fires its apply seam only while it
  holds; a read serves its stored value, its `on_read` / `on_children` seam, a `:field` value or
  a live app-field reader only while it holds; a `:subscribers[N]` clear or replace lands nothing
  and answers `NOT_FOUND`. A value write refused this way answers `NOT_FOUND` and is counted in
  `delivery_drops().no_target`, as is a write to a handler with no `on_write`; a read refused this
  way answers `NOT_FOUND`.
- **A write to a handler vertex with no `on_write` is counted in `delivery_drops().no_target`.**
  It was counted under `denied` when it arrived over a subscription edge and not counted at all
  when written directly. What the writer receives is unchanged: `NOT_FOUND`.
- **An await is answered against the registration it was armed under (RFC-0009 §B.6.2).** An
  await whose vertex is retired after it was armed answers `NOT_FOUND` when it wakes, as a read
  of the retired address does, and the caller may await again. A `retire` wakes nothing; the
  waiter stays armed, and the first write after a new registration at the address wakes it.
  Local and remote awaits answer alike: `graph_t::await`, an armed waiter served by
  `graph_t::await_value`, and a remote `AWAIT`, whose reply is `tr::path::not_found`. An await
  begun on a vertex that is not registered, through a handle kept across a `retire`, answers
  `NOT_FOUND` at once and arms nothing. `await_waiter_t` records the vertex's retirement
  generation when it is armed: 4 more bytes per waiter on a 32-bit target, none on a 64-bit
  one.
- **A session that leaves while its subscribe is admitted leaves nothing behind.** A remote
  subscribe or `:subscribers` write whose session leaves while it is admitted leaves no edge,
  index entry or admission charge. The router's link-token supplier asks the link for the
  session the way a delivery does, and answers no pair for one the link does not resolve, so
  that admission is refused. The resolver re-tests the session once the write lands and evicts
  what a departed session holds. `graph_t::evict_link_edges` takes an optional vertex to evict
  at as well, for an edge that lands after the departure took the index entry naming it.
- **A delivery whose link or session does not resolve is counted.** It is dropped and counted
  in `router_stats_t::delivery_iov_dropped`.
- **A removed link's sessions are cleaned up.** Removing a bus link's child with
  `fwd_router_t::remove_child` runs the departure of every session it still seats: the edges,
  deferred AWAITs, index entries and anchors filed under each session's own name go with it.
  This holds for a link that does not announce its sessions' departures before removal.
- **The core WebSocket client and server answer a CLOSE with a CLOSE (#3126).** RFC 6455
  §5.5.1 requires it; both ends used to close the connection without a reply. The reply
  echoes the received status code (or carries none, when the peer sent none), goes through
  the connection's egress control lane like a PONG, and the connection then closes as
  before. Behind a frame the peer's window still holds, the reply is dropped with the
  connection: a peer that sends CLOSE and stops reading does not hold it open, and nothing is
  written into the middle of a frame. Neither end sends a CLOSE of its own, so none is
  answered twice. A peer that sends bytes after its CLOSE, which RFC 6455 forbids, may see the
  connection reset before it reads the reply.
- **Gathered socket writes reach the peer on lwIP (#3127).** A stream record or datagram of more
  than one span went out through `sendmsg(MSG_NOSIGNAL | MSG_DONTWAIT)`, and lwIP's `sendmsg`
  refuses every flag but `MSG_DONTWAIT` and `MSG_MORE`, so on a chip every such frame was
  counted as a malformed call and dropped: a tcp record, a kept value behind its head, a
  gathered udp datagram. The socket write is now one of two source files, picked by the build
  as the wait adapter is: `socket_send_posix.cpp` (the C library's sockets, with
  `MSG_NOSIGNAL`) or `socket_send_lwip.cpp` (`MSG_DONTWAIT` only), in the new source groups
  `LIBTRACER_SOURCES_SOCKET_SEND_POSIX` and `LIBTRACER_SOURCES_SOCKET_SEND_LWIP`. A write the
  socket refuses as malformed is no longer re-attempted with the same arguments: it is
  counted in `write_fault_stats()` and its record abandoned, as the second identical attempt
  always was.
- **A tcp link reads down after a teardown during `shut_down()` (#3137, tcp link_up after a
  shut_down teardown).** `tcp_transport_t::link_up()` answers false once its connection is torn
  down, until the link is destroyed, whether or not `shut_down()` ran first. It reads the peer's
  egress, which every teardown closes and only a new connection opens, so the descriptor a shut
  link keeps for its destructor never reads as a live connection.
- **Pool census reads are race-free (#3140).** `synchronized_pool_t::in_use()` reads the pool's
  count under the pool's guard, so sampling it while another thread allocates is defined
  behaviour. `pool_source_t`'s `stats()`, `used()`, `classes_used()`, `overflowed()`,
  `refused()` and `largest_refused()` read their counters under the pool's own `Sync` section.
  The allocation path is unchanged.
- **TCP dial links on ESP-IDF chip targets receive again (#3196).** Frame ingress offered
  lwIP's `recvmsg` an empty iovec entry, which lwIP refuses with `EINVAL`: a TCP dial link
  failed its first read of an incoming frame and shut the connection, and a TCP server
  session dropped its connection on a body its receive source refused instead of shedding
  it. Ingress now offers only the entries that hold room, so a dial link receives and the
  server sheds the refused body, counted in `dropped_rx`, and keeps the connection.

### Changed (breaking)

- **A subscriber append answers its entry's identity, appends are idempotent, and an address can
  name one entry (#1932, RFC-0030 §9.7 and its Amendment 1).** A remote `:subscribers[]` append now
  answers `RESULT` with one 8-byte `VALUE`: the `u32` slot, then the `u32` generation, little-endian.
  An append by the same party (the same arrival link, caller and return route) whose record names the
  same target and the same `delivery_policy` as a live entry installs no second edge and answers that
  entry, so a retry after a lost reply no longer doubles every delivery. The retry answers its
  entry even when the session's admission budget is spent, and is charged nothing. An owner's local
  subscribes, which return their own handles, are never merged. A `:subscribers[N]` address
  may carry the generation, on the wire after the `[N]` index of its `FIELD` level, or on the host
  through the new `path_t::set_generation`: it then reaches that entry only, and a read, a replace
  and a clear all answer `NOT_FOUND` once the entry was cleared or its slot reused. A generation on
  any other field, or a generation of 0, answers `NOT_FOUND`, and a second one in a selector, one
  that does not follow an `[N]` index, or one that is not exactly 4 bytes is `INVALID_PATH`. A
  replace that installs an edge answers its entry's identity too (the slot it named, the new
  generation), as an append does; a clear answers the empty result. An index outside the slot
  range, or wider than its `u32`, names no entry and answers `NOT_FOUND`.
  Every edge with a cold half (each edge a link or a caller admitted) is minted its generation from
  one counter per graph. It is never 0, and it wraps after 2^32 admissions on the graph rather than
  saturating, so an identity held across that many admissions could name a later entry in the same
  slot. An edge with no cold half (an owner's local edge) has generation 0.
  API: `graph_t::subscribe_wire`, `graph_t::write` (the field overload) and
  `graph_t::field_write` take an optional `subscriber_entry_t*` (the new `{slot, generation}`
  pair) that an installing `:subscribers` append or replace fills, and that an append duplicating
  a live entry fills with that entry's identity. `field_steps_t` carries the decoded
  generation (`generation()`, `set_generation()`), `subscriber_remote_t` gains `generation`,
  `edge_view_t` gains `generation()`, `vertex_t::add_edge` takes an optional duplicate test and match
  out-parameter, `vertex_t::duplicate_of` finds the live entry an append duplicates, and
  `vertex_t::edge_source` takes an optional generation.
  Cost: the cold half is 88 B on a 64-bit host as before and 52 -> 56 B on ILP32; `graph_t` and
  `field_path_t` keep their size on a 64-bit host, and `field_path_t` grows 4 B on ILP32.
  **Migration:** a caller of `subscribe_wire` that ignored its result is unchanged; one that tested it
  as `result_t<void>` reads `.has_value()` or the entry. A requester that cleared before every append
  to avoid a duplicate edge can drop the clear.
- **`wait_source_t::attached` is replaced by `registered` on an `epoll` build (#2147).** The new
  member holds the descriptor `wait_module_t::attach` registered, or -1 while the source is
  detached, so code that read `attached` reads `registered >= 0` instead. `attached` stays on
  a build with the lwIP adapter (`kListedWaitSources`), where `registered` is an empty member.
  **Migration:** replace `s.attached.load()` with `s.registered.load() >= 0` on an `epoll` build.
- **`transport_t::peer_link_of` is pure virtual (#2152, own WebSocket server on lwIP).** Its
  default, which formatted the peer's name and parsed it back, is deleted.
  **Migration:** a transport that serves peers by handle overrides it with a slot lookup; a test
  fake may forward to `peer_link(name)`.
- **`peer_down_fn_t` takes a fourth argument, `std::uint32_t lost` (#3154, a produced reply is
  never dropped silently):** the frames the departed session still held as it closed.
  `transport_t::notify_peer_down` takes it as an optional third argument. `session_down_fn_t`,
  which `set_session_down_notifier` takes on a flat listener, is the same type and changes with it.
  **Migration:** add the parameter to the notifier; ignore it if unused.
- **`egress_t::close` returns `egress_closed_t`** (the frames the session still held, whether
  a failed write cut one mid-way, and whether a write found the socket dead) in place of `void`.
  A write that finds the socket dead, between frames or mid-frame, shuts it, so the session's
  read ends and its close counts what still waits.
  **Migration:** ignore the result where it is not wanted.
- **`write_outcome_t` gains `GONE`** (the socket is dead), and `FAILED` now means only a call the
  socket refused; `egress_step_t` gains `gone`, and a drain stops only on it, so a refused call no
  longer strands the frames behind it. `egress_frame_t::spans_from` is a template: it also fills
  an `iovec` table directly.
  **Migration:** treat `GONE` where `FAILED` meant a dead socket.
- **`frame_ingress_t::read` and `slot_server_t::on_readable` answer `read_end_t`** in place of
  `bool`: `FAILED` (a read error) and `CLOSED` (the peer closed, or the framing refused) close the
  stream, `DRAINED` (the last read came up short) and `MORE` (it filled what it offered) keep it.
  The cause is the read's own, never read back from `errno`.
  `read_end_of(n)` maps a `recv` return that took no byte to `CLOSED`, `DRAINED` or `FAILED`
  the same way for any stream read on a nonblocking socket.
  **Migration:** test `read(...) >= read_end_t::DRAINED` where `read(...)` was tested.
- **`wait_source_t::write` is `wait_source_t::interest`**, a byte of `kWrite` and
  `kReadsPaused`.
  **Migration:** test `interest & wait_source_t::kWrite` where `write` was read.

- **One subscription gate for every party (#2253, RFC-0036 Amendment 1).** Creating, clearing,
  suspending, resuming or replacing a subscription A→B through `:subscribers[]` or
  `:subscribers[N]` now needs `READ` on A and `WRITE` on B, whoever made the edge: its subscriber,
  its publisher or a third party. The holder test is removed. `WRITE` on B is judged on this node:
  on B when it is a local vertex (not at all while B does not exist yet, so subscribing before B is
  registered still works), on the connection vertex the edge delivers through when B is remote, and
  only the owner may write an in-process callback edge. A replace needs `WRITE` on the target it
  displaces and on the one it installs. The owner (a local call with the empty caller) passes as
  before. With no resolver installed, every caller has both rights, so any peer may clear any edge
  except an in-process callback. A node that untrusted peers can reach installs a resolver. The
  per-delivery `WRITE` gate and `graph_t::expire_subscriptions()` are unchanged: both judge the
  subject the edge was admitted under. `vertex_t::edge_holder(slot)` is replaced by
  `vertex_t::edge_at(slot)`, which returns the slot's whole `edge_view_t`; its `remote` member is
  what `edge_holder` returned. The `expect` argument of `vertex_t::clear_edge` and
  `vertex_t::replace_edge` is that `edge_view_t`: a slot verb lands only on the edge it names,
  whole identity compared, or on a slot still cleared when it names none. `edge_view_t::empty()`
  and `same_record(target_key_t, target_key_t)` are added.
  **Migration:** a node with a resolver installed grants `WRITE` to its remote subscribers on the
  connection vertex they subscribe over. On a flat listener every peer arrives over the listener's
  one connection vertex, so the grant is per listener. A local target needs `WRITE` for the
  subscribing caller as well. For example, the owner writes this `:acl` on
  `/net/ws-listener/main`:

  ```cpp
  const tr::graph::ace_t aces[] = {
      {.subject = tr::graph::subject_of("guest"),
       .access_mask = std::to_underlying(tr::graph::acl_right_t::READ) |
                      std::to_underlying(tr::graph::acl_right_t::WRITE)},
  };
  ```

  A deployment that relied on a peer being unable to clear an edge it did not make withholds
  `WRITE` on that edge's target from the peer. Code that called `edge_holder(slot)` calls
  `edge_at(slot).remote`.
- **`child_registry_t::tombstoned` is deleted, and `entry_by_name` answers a tombstone (#2328).**
  `entry_by_name` returns the one slot a name holds for the registry's life, live or tombstoned,
  and nullptr only for a name the registry never held; `child_t::live()` tells the two states
  apart. `fwd_router_t::on_frame` and `on_frame_rope` make one registry lookup per frame: the
  ingress gate that drops a removed child's frames and the forward hop that grows `src` by the
  child's mount run read the same slot.
  **Migration:** replace `reg.tombstoned(name)` with
  `const auto* c = reg.entry_by_name(name); c != nullptr && !c->live()`, and test `live()` on an
  `entry_by_name` result that must name a live child.
- **A Noise link's session block is sized by its role, and a handshake keeps no copy of the
  peer's ephemeral key (#2762).** A DIAL link's block holds the handshake it keeps between its
  two messages, and a LISTEN link's holds the second message it retransmits. On an ESP32-C6 the
  block drops from 496 B to 416 B on DIAL and to 328 B on LISTEN. `handshake_t::write_second`
  now takes the first message `read_first` accepted as its first argument and reads the peer's
  ephemeral key from it, so `handshake_t` is 32 B smaller.
- **The built-in `ws` kind is a dial half and a listen half (#2816).** `register_ws_transport`
  is gone. `register_ws_dial_transport(vertex, rx_backend, egress_src, ws)` registers the `ws`
  kind with the core WebSocket client as its DIAL, and takes its LISTEN from `ws`, a
  `ws_halves_t` that `register_ws_listen_transport(ws)` fills with the core WebSocket server.
  Each half is its own source file (`builtin_transport_ws_dial.cpp`,
  `builtin_transport_ws_listen.cpp`, the CMake groups `LIBTRACER_SOURCES_BUILTIN_WS_DIAL` and
  `LIBTRACER_SOURCES_BUILTIN_WS_LISTEN`), and the generated `register_builtin_transports`
  calls both where both are compiled. A build without the listen half answers a `ws` LISTEN
  with `SCHEMA_NOT_FOUND` and links no `ws_server_transport_t`. The host build compiles both,
  so a host node behaves as before.

- **A tcp or ws dial no longer blocks its caller, and `ok()` on a dial means the dial started
  (#2857).** `tcp_transport_t(peer_host, peer_port)` and `ws_client_transport_t(host, port)`
  start a nonblocking connect and return. The dial completes on the wait once
  `start_receiving()` arms the link. For ws that covers the connect and the opening handshake:
  the Upgrade request goes out as the connection's first frame, and the `101` is read on the
  wait.
  - `link_up()` rises when the dial completes, and the link-state notifier reports an up.
  - A dial that fails reports a link-down, and so does one the application's
    `sweep(now, deadline)` abandons after a window with no progress. For ws, failing includes a
    reply that is not a valid `101`, a wrong `Sec-WebSocket-Accept`, a server that closes
    first, and a reply over the handshake budget (still counted in `malformed_rx`). A
    self-healed link dials again.
  - A send made before the dial completes is dropped and counted in `dropped_tx`, as is a send
    after an abandon or a failure. No frame waits for a dial, so a ws client never sends ahead
    of the `101`.

  With the self-heal engine compiled out, a dial link publishes `DIALING` at creation, `UP`
  once its dial completes, and `DORMANT` when the dial fails or the connection is lost. The
  engine keeps a dial `DIALING` (or `RECONNECTING`) until the socket reports up, and counts a
  dial that fails before then as a failed attempt. Traffic that arrives while a dial is in
  flight is remembered: if that dial fails, one retry starts at once, and a retry that fails in
  turn waits for the next event or the application's `now`.

  On lwIP a connect still in flight cannot be shut down. A connect the sweep abandons there is
  closed for libtracer at once: the link-down is reported and later sends are dropped. The
  socket itself ends when lwIP's own connect retries run out, and is closed then with no
  second report.

  **Migration:** code that read `ok()` as "connected" reads `link_up()`, or waits for the
  link-state notifier's up. A caller that sends on a tcp or ws dial it constructed directly
  waits for `link_up()` (or the notifier's up) before it sends: a send made earlier is dropped.
  Call `start_receiving()` on a dial before expecting anything from it: a dial that is never
  armed never connects.

  **Added:** `fwd_router_t::set_link_edge_observer(link_edge_fn_t, void*)`, one observer per
  router that receives each child link's up and down edges by name, a down after the router's
  own departure eviction. `transport_vertex_t` installs it to publish a dial link's state.
- **The Noise handshake keeps its cipher key only in the backend key slot (#3040).**
  `symmetric_state_t` no longer holds a copy of the handshake cipher key, so a Noise link's session
  block is 32 B smaller on LISTEN and 64 B smaller on DIAL: on an ESP32-C6, 352 B on DIAL (was
  416 B) and 296 B on LISTEN (was 328 B). `symmetric_state_t::mix_key` now takes the handshake
  cipher as its second argument and keys it directly; the same step's `encrypt_and_hash` or
  `decrypt_and_hash` clears it. `symmetric_state_t::cipher_key()` is removed, and `mix_key_and_hash`
  keys no cipher.
- **A build without C++ exceptions must bind `config_t::kCxxExceptions = false` (#3059).** The
  default stays `true`, and a translation unit built without exceptions under `true` fails a
  `static_assert`. **Migration:** bind `static constexpr bool kCxxExceptions = false;` in your
  config override when building without exceptions.
- **The retire park is bounded at compile time by `config_t::kParkEntries`, counted in slots
  (#3059).** The default is 1024 slots; a NARROW build binds 64 and a WIDE one 16384, through
  the override fragment. Every live owner holds its slots from creation, for the vertices it
  registers itself, so retiring those never meets the bound: a point-to-point connection 1, a
  bus connection 2, a declared module's creator endpoint 2. A retired value seam takes 1 until `collect()`. One slot is 12 B on a
  32-bit target and 24 B on a 64-bit one, drawn as the park fills and given back by `collect()`.
  Past the bound, `graph_t::reserve_park` (and so a connection create) and a seam-bearing
  `graph_t::retire` answer `BACKPRESSURE`, counted in `reclaim_refusals()` as `park_refused`
  and `retire_refused`. Nothing is evicted and nothing waits; `collect()` makes room. The bound
  therefore also caps live connections: a NARROW node with one declared module keeps at most 62
  point-to-point (31 bus) connections live. **Migration:** call `collect()` after removals and
  retirements, or bind a larger `kParkEntries` in the config override. A retirement can answer
  `BACKPRESSURE` while other threads are inside frames, even when the application calls
  `collect()` every cycle, because an entry is freed only once those frames have ended: retry
  after a later `collect()`, or bind a larger `kParkEntries`.
- **Park reservations name their slots (#3059).** `graph_t::make_parked<T>(slots, args...)` and
  `graph_t::drop_parked(made, slots)` take the number of park slots the context's teardown
  uses. `graph_t::reserve_park(n = 1)` and `graph_t::unreserve_park(n = 1)` reserve and give
  back `n` slots. `graph_t::retire(vh, reserved = 0)` takes the slots the caller reserved for
  the retirement's value seams; they are consumed on success and stay the caller's on failure.
  **Migration:** pass the slot count as the first argument of `make_parked` and the last of
  `drop_parked`; a context whose teardown parks only itself passes `1`. Callers of
  `reserve_park`, `unreserve_park` and `retire` compile unchanged.
- **`graph_t::await_value` takes the waiter that woke, and `vertex_t::arm_waiter` takes the
  generation to record.** `await_value(v)` becomes `await_value(v, w)`: it serves the value only
  while the registration `w` was armed under holds. `arm_waiter(w)` becomes
  `arm_waiter(w, gen)`, with `gen` the vertex's `retire_gen()` read when the await began.
  `await_waiter_t` gains `gen` before `armed`, which shifts a positional aggregate
  initialisation of it; designated initialisers are unaffected.
  **Migration:** a caller of `graph_t::arm_await` passes its waiter to `await_value` in its fire
  callback; a caller of `vertex_t::arm_waiter` passes `v.retire_gen()`.
- **A session's generation is not a stable identity: do not rely on its value; name a peer by
  identity, not `p0~1`.** The
  generation in a TCP or WS listener's session name `p<slot>~<gen>`, and in its `peer_handle_t`,
  is drawn from one counter for the whole process. It no longer starts at 1 in each slot or grows
  by one per session; a reused slot's is still different. Nothing changes on the wire.
  **Migration:** an `:acl` or a program that spells a session's name takes it from
  `enumerate_peers` or `peer_name`, and an ACE that must outlive a session names an identity (a
  bound subject) instead.
- **`child_registry_t::resolve_peer` by name takes the caller's `egress_t` and returns a
  `peer_route_t`: the directed link and the session it was resolved for.** A caller that passed
  the child passes `child.egress()` and reads `.link`. The overload by handle still returns the
  link; given a handle that holds a link's epoch it answers the child's own link.
- **`tr::graph::same_link` and `link_pair_t::has_peer` are removed; `link_pair_t::belongs_to` replaces
  `same_link`.** `edge.belongs_to(link)` asks one way: the same connection slot, and the same peer,
  or an edge that carries a flat link's epoch asked of the link itself. An edge made on a flat link
  that answers `link_epoch` now carries that epoch in `link_pair_t::peer`.
- **`egress_t::condemn_held` takes a fourth, required argument, `current`.** It is asked inside
  the role; when it answers false, the peer's connection is no longer the one the liveness check
  looked at, and nothing is condemned. A caller passes a callable that compares the connection it
  read with the present one, or one that answers true to keep the old behaviour.
- **`grammar::parse_header` writes the header into the caller's `header_t` (#3116).** It is now
  `parse_header(cur, h, crc_policy)` and returns `std::expected<void, err_t>`; `h` is untouched
  when the grammar rejects. On a 32-bit `-Os` build the by-value return was a `memcpy` per TLV,
  and an inbound field write now decodes with fewer copies: the arena keeps each node's `opt`
  without a `memcpy`, the resolver no longer zeroes its subject scratch or a field path's unused
  steps, and `load_le` of a `u64` gathers two 32-bit halves instead of calling the 64-bit shift
  helper per byte.

- **READ on a connection vertex is the right to receive over it (#3139, receive right over a
  connection vertex; RFC-0014 Amendment 6).** A subscription whose target is remote is created,
  cleared, suspended, resumed or replaced by a caller with `READ` on the source and `READ` on the
  connection vertex the edge delivers through. `WRITE` on a connection vertex stays the right to
  forward a write through it, and a local target still takes `WRITE`. A producer that checks an
  edge's chain against its own connection vertex tests `READ` there too. No ACL bit is added.
  **Migration:** a peer that holds only `WRITE` on a connection vertex no longer creates, clears
  or receives subscriptions over it; grant it `READ` there. A read-only client is granted `READ`
  on the connection vertex it subscribes over and nothing more; for example, the owner writes this
  `:acl` on `/net/ws-listener/main`:

  ```cpp
  const tr::graph::ace_t aces[] = {
      {.subject = tr::graph::subject_of("viewer"),
       .access_mask = std::to_underlying(tr::graph::acl_right_t::READ)},
  };
  ```

- **`pool_t::available()` and `synchronized_pool_t::available()` are removed (#3140).** Read
  `in_use()` and derive free slots as `capacity() - in_use()`.

### Removed (breaking)

- **`config_t::kRxDrainFrames` and `config_t::kRxDrainBytes` are removed (#2152, own WebSocket
  server on lwIP)**, with their transport-plane spellings `tr::net::kRxDrainFrames` and
  `tr::net::kRxDrainBytes`. Their one consumer, the ESP-IDF `httpd_ws_link_t`, is removed. Core's
  WebSocket server bounds what one session takes of its driving task by a per-pass read credit,
  and a session's reads pause while its egress holds a frame.
  **Migration:** delete an override fragment's `kRxDrainFrames` / `kRxDrainBytes` lines.
- **`libtracer/playout.hpp` is removed; playout is application policy (#2366, RFC-0025
  Amendment 6).** `tr::wire::playout_batch`, `playout_cursor_t`, `playout_clock_t`,
  `playout_sample_t`, `playout_report_t` and `playout_continuity_t` are gone, with no
  replacement in the library. A receiver takes each sample's time from the decoded batch
  (`tr::wire::batch_view_t::sample_time_ns`) and keeps its own clock-offset estimation,
  de-jitter and late flagging. Loss still surfaces as `tr::flow::address_shift_gap` from the
  STREAM ring. No wire byte changes.

Releases 0.16.0 to 0.23.0 are in [CHANGELOG-0.16-0.23.md](CHANGELOG-0.16-0.23.md), 0.7.0 to 0.15.1 in [CHANGELOG-0.7-0.15.md](CHANGELOG-0.7-0.15.md), and 0.3.0 to 0.6.0 in [CHANGELOG-0.3-0.6.md](CHANGELOG-0.3-0.6.md).
