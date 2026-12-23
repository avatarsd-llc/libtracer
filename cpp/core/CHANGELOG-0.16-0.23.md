# libtracer core changelog: 0.16.0 to 0.23.0

Releases 0.24.0 and later are in [CHANGELOG.md](CHANGELOG.md), and 0.7.0 to 0.15.1 in [CHANGELOG-0.7-0.15.md](CHANGELOG-0.7-0.15.md).

## [0.23.0] — 2026-11-27

### Added

- **`config_t::sync_t` and `%sync.hpp`: the build's blocking primitives, bound at compile time
  (#2454).** Every mutex, shared mutex and condition variable core holds or waits on is now
  `tr::mutex_t`, `tr::shared_mutex_t` or `tr::condvar_t`, the members of `config_t::sync_t`.
  The default, `tr::std_sync_t`, names `std::mutex`, `std::shared_mutex` and
  `std::condition_variable`, so a host build is unchanged. A target whose standard primitives
  allocate binds its own: the ESP-IDF component binds `tr::esp::static_sync_t` on every chip.
  A member or parameter that was spelled `std::unique_lock<std::mutex>` is now
  `std::unique_lock<tr::mutex_t>` (the same type on a host).
- **`default_config_t::kParkStripes` (#2454)**: the stripe count of the park table
  `tr::park_wait` / `tr::park_wake` sleep on, a compile-time knob (default 8, as before). The
  ESP-IDF component sets it from `CONFIG_LIBTRACER_PARK_STRIPES`.
- **`config_t::frame_observer_t`, a compile-time per-frame observer on the router (#2580).**
  `fwd_router_t` calls `frame_observer_t::on_frame(std::string_view inbound_link_name)` once per
  inbound frame, on every link and both receive tiers, before dispatch, on the receiving task,
  including a frame that dispatch then refuses or drops, but not a frame the node originates
  itself. It is given only the link name (a bus peer's name for a frame from a bus peer), valid
  for the call, and it is observe-only: `void` and `noexcept`, checked by the
  `tr::net::frame_observer` concept. It runs on the receiving task and must not block. The
  default, `tr::net::no_frame_observer_t`, does nothing and compiles away, so a build that names no
  observer is unchanged. The router holds no state for it. Bind one in
  `libtracer/config_override.hpp` with `using frame_observer_t = my_link_tally_t;` for
  per-link liveness or traffic accounting kept in the application. This is the production
  shape of the runtime `on_raw` observer #2277 deleted, with no function pointer.
- **`tr::net::drop_tally_t` and `tr::net::drop_classes_t` (#2482).** The three shed-frame
  counters of `transport_drop_stats_t` as one embeddable value: `count_dropped_rx(n)`,
  `count_malformed_rx(n)`, `count_dropped_tx(n)` and `snapshot()`. Every counting link keeps
  its counters in one and answers `drop_stats()` with its snapshot; a per-peer facade still
  reports its owner's. `drop_classes_t` leaves out at build time a class a link never drops
  (CAN has no `malformed_rx` word), so the tally costs no more than the counters it replaces.
- **`ws_assembler_t` is a public header, `libtracer/ws_assembler.hpp` (#2483).** The RFC 6455
  fragmented-message assembler that core's WS server and dial-out client use moves out of
  `transport_ws.cpp` unchanged, so every WebSocket link shares one reassembly: each fragment is
  an owning rope link, chained without a copy, and charged its bytes plus `kFragmentCost` (its
  segment and chain slot) against the receive cap. Its outcome types are nested
  (`ws_assembler_t::status_t`, `ws_assembler_t::result_t`). The ESP-IDF httpd link is its
  first user outside core.
- **`ws_framing_t` is a public header, `libtracer/ws_framing.hpp` (#2484).** The RFC 6455
  receive rules (header judgement against the cap, unmasking, fragment chaining, the opcode's
  answer) move out of `transport_ws.cpp`, so a link that frames its own byte stream shares
  them. The end adapter gains `closing(bytes)`, its answer to a CLOSE (core's ends answer none,
  as before). Also added: `ws::header_value` (the case-insensitive, trimmed header lookup),
  `ws::upgrade_accepted` (the client's `101` + `Sec-WebSocket-Accept` check), and
  `frame_ingress_t::read_with`, which drives the ingress from a single-buffer read such as
  `esp_transport_read`. The ESP-IDF WebSocket client link is the first user outside core.
- **`tr::park_wait` / `tr::park_wake`, `libtracer/core/park.hpp` (#2507).** `std::atomic::wait` and
  `notify_all` over an 8-stripe table of mutex + condition-variable pairs. libstdc++ builds
  `std::atomic::wait` on a shared 2,048 B waiter table on every target; on esp32c6 that table
  was the whole of v0.22.0's +2 KB `.bss`. `egress_t` (its lane lock and `close`) and the
  ESP-IDF WS client's teardown drain now park here, so no MCU image links the libstdc++
  table. Same contract, no clock; only contended and teardown paths reach the table. The stripe
  table behind them (`park_stripe_t`, `park_stripe_of`, `kParkStripes`) is `tr::detail` (#2510).
- **Noise link: rekey and session boundaries (#2074).** A `noise_link_t` now rekeys as reference/23
  §6 specifies: at `noise_config_t::rekey_after`, at a send nonce of 2^60, or on
  `noise_link_t::rekey()`. The old and new sessions overlap, so no frame in flight is lost, and the
  replaced session keeps receiving until `noise_config_t::previous_expiry`. `reject_after` and the
  2^62 nonce limit discard a session, counted in `noise_expired`. A DIAL link that lost its session
  reports `RECONNECTING` while it re-establishes one. A session boundary fires the link-down
  notifier; a routine rekey does not.
- **Noise link: the counter and the mark across reboots (#2075).** A `noise_link_t` host can now
  keep the responder's mark across reboots: a host that also has `restore_mark(ref)` and
  `persist_mark(ref, mark)` (the `noise::mark_store` concept, detected at compile time) has the mark
  restored when a LISTEN link is built and persisted each time it changes, once per accepted first
  message. `persist_mark` returns whether the write succeeded, and a write that fails refuses the
  message. A host without them keeps the mark in RAM, as before, at no cost. `noise_link_t::clear_mark()`
  clears the mark, and `noise_link_t::replace_psk(ref)` replaces the link's PSK and resets the mark to
  0. `noise::boot_counter_t` builds an initiator counter from a persisted boot counter and an attempt
  counter, for a node with no clock that survives its reboots.
- **`:schema` serves a borrowed intent document (RFC-0010 Amendment 5, #2107).** New
  `graph_t::set_intent_document(v, doc)` installs or replaces a vertex's intent document, the
  device maker's UTF-8 statement of what the vertex is, and `graph_t::clear_intent_document(v)`
  (or an empty `doc`) removes it. `read <v>:schema` then serves it verbatim as
  `NAME "doc"` → `VALUE <doc>` at the `POINT` level, after the protocol part and before the owner
  part, which stays present iff a field table is installed. The document is a borrowed view: the
  runtime holds no copy and never parses or validates it, and the caller keeps the bytes alive
  while they are installed (typically a constant in flash, which many vertices may share). Each
  `:schema` read copies the bytes into its reply under the vertex lock, so once a clear or a
  replacement returns, the caller may reuse them. It never appears
  in a `:settings` read, and no wire operation installs it. The view is held off the vertex, in one
  graph-side node per vertex address that ever installed a document, so a vertex without one
  pays no byte: `sizeof(vertex_t)`, `sizeof(vertex_ext_t)` and the app-field group are
  unchanged, and a vertex without a document serves the same `:schema` bytes as before.
- **`tr::net::wait_module_t` and `tr::net::wait_source_t` (#2147), and a `wait` member on
  `tcp_config_t`, `tcp_server_config_t`, `udp_config_t`, `ws_server_config_t` and
  `ws_client_config_t`.** A link given the node's module puts its sockets on it and spawns no
  thread; the application drives it with `wait_module_t::run` on the thread it chooses, and
  every delivery runs there to completion. A link given none keeps a thread of its own, which
  drives a private module (the thread-per-link fallback adapter). `wait_module_test` holds both
  adapters to one conformance suite, and checks 0 idle wakeups at 32 TCP dialers and 32 UDP
  peers on one module, with no thread spawned.
- **A `wait` argument on both `transport_vertex_t` constructors, read back through
  `transport_vertex_t::wait_module()` (#2147).** Every link the built-in udp, tcp and ws
  factories build from a SPEC puts its sockets on that module and spawns no receive thread:
  a listener or an eagerly built link owns no thread at all, and a self-healing dial keeps
  only its engine's worker. `nullptr` (the default) changes nothing. A factory registered
  through `register_transport_type` reads the same module off the vertex.
- **A node-wide link memory default on `transport_vertex_t` (#2574).** Both constructors take a
  trailing `const link_memory_t* link_memory = nullptr`, read back through
  `transport_vertex_t::link_memory()`. The built-in `udp`, `tcp` and `ws` factories build every link
  from it: its `io` becomes the link's egress store (a null `io` keeps the ctor's `egress_src`).
  `io` is not null by default: its initialiser is the net pool, so a default that leaves it out,
  such as `link_memory_t{.state = &s, .stack = &k}`, moves every such link's egress store from
  `egress_src` to the net pool; write `.io = nullptr` to keep `egress_src` (#2612). Its `state` and
  `stack` take a connected peer's session and the receive thread. Its `rx` is not read; the ctor's
  `rx_backend` stays the receive plane. A deployer can now bound or account the per-peer memory of
  SPEC-created links without writing a factory of its own. With no default, nothing changes: those
  links draw from the net pool, as before. A factory that names its own memory keeps it. New helpers
  in `%builtin_transports.hpp`: `builtin_link_memory` and `builtin_egress`. The default and its
  sources must outlive the vertex and the `graph_t::collect()` that frees a removed link.
  `transport_vertex_t` grows by one pointer (8 B on a 64-bit host).
- **A borrowed value can draw its control block from a graph's injected source (#2660).**
  `tr::mem::borrowed_backend_t` is public (it was `tr::mem::detail::borrowed_backend_t`), and
  `tr::view::borrow_const(bytes, backend)` wraps caller-owned bytes with the control block
  drawn from `backend`'s source. Build the backend over `graph_t::value_source()` and a
  `borrow_const` write to a graph over an injected source draws from that source, not from the
  default value source. A refusal is a null segment, which the caller answers as
  BACKPRESSURE. The single-argument `borrow_const` is unchanged.
- **A writable borrow can draw its control block from a graph's injected source (#2665).**
  `tr::view::borrow(bytes, backend)` is the writable twin of #2660's
  `borrow_const(bytes, backend)`: it wraps caller-owned writable bytes with the control block
  drawn from `backend`'s source. Build the backend over `graph_t::value_source()` and a
  `borrow` write to a graph over an injected source draws from that source, not from the
  default value source. A refusal is a null segment, which the caller answers as
  BACKPRESSURE. The single-argument `borrow` is unchanged.
- **A per-session READ budget under contention (#2774), off by default.** A build that sets
  `static constexpr std::uint8_t kReadBudget = N;` in its `config_override.hpp` answers a READ
  this node terminates with the existing `tr::flow::backpressure` reply when it is beyond the
  sending session's N-th in the current run and at least two sessions have READ in that run. A
  session alone in a run is never refused, and neither is a WRITE, a subscribe, an AWAIT, a REPLY,
  or a frame this node forwards. The application closes a run with the new
  `fwd_router_t::close_read_run()` from any task or timer on its own clock, e.g. every 100 ms (a
  starved idle task stretches the run). A close is a compare-and-swap on one atomic word that
  moves the run stamp forward by exactly one, safe from any thread and from several closers; the
  library reads no clock, and the call is a no-op when the budget is off. A session is one slot of the TCP or WS listener or the ESP-IDF WS link (each slot keeps
  its own count), or a whole link otherwise. The router finds the delivering session's count
  through the new virtual `transport_t::inbound_tally()`, which answers null by default (the link
  is one session) and which a custom multi-session link may override, as it does `inbound_peer()`.
  Off (the default, `kReadBudget = 0`), every member the budget adds is an empty
  `[[no_unique_address]]` type and the check is not compiled: no byte in any object, no branch. On
  (x86_64, measured), a stream-server session slot grows 8 B (a 4-byte tally plus padding) and the
  router 8 B (a 4-byte census word plus padding); no link object grows, and a registered link's
  receive context keeps its tally in existing padding. A connected WS peer draws 8 B more. New
  public names: `tr::net::read_tally_t`, `no_read_tally_t`, `session_read_tally_t`, `tally_of`,
  `read_census_t`, `kReadBudgetOn`.
- **A link can name why it last dropped an outbound frame (#2788).** `tr::net::drop_cause_t`
  (`NONE`, `OVERSIZE`, `LINK_DOWN`, `SHED`, `TRANSPORT_ERROR`) is one byte a `drop_tally_t` keeps
  when its `drop_classes_t` sets `dropped_tx_cause`: the link counts each outbound drop with
  `count_dropped_tx(n, cause)`, and the tally's `dropped_tx_cause()` reads the last one. A tally
  that does not set it pays nothing, and the shared `transport_drop_stats_t` snapshot is
  unchanged. A link that keeps a cause publishes it from its own `kind_stats()` as the fourth noun
  of `:stats.link.<child>`, `dropped_tx_cause`, right after `dropped_tx` (RFC-0010 Amendment 6).
  The ESP-IDF WebSocket client link is the first to keep it.
- **A per-link bound on parked waiters (#2902).** `config_t::kMaxAwaitsPerLink` (default 8)
  caps how many deferred remote AWAITs one link may hold at once, per session on a listener
  that carries several (the waiter is keyed by its link name and session handle). One more is
  answered `BACKPRESSURE` and counted in the new `fwd_router_t::await_refusals()`, which also
  counts an AWAIT whose waiter block the link plane refused. Other links and sessions still
  park. When a session takes a slot a departed session held, that session's parked waiters are
  released without a reply and counted in the new `fwd_router_t::await_reclaims()`. The bound
  costs no byte per link; each waiter block grows by one session handle (8 B).
- **`transport_t::send_to(reply_to, iov)` and `transport_t::inbound_reply_to()` (#2911).** The
  reply path of a link that carries several sessions: `inbound_reply_to()` answers, inside a
  receive callback, a token naming the session that sent the frame, and `send_to` sends to that
  session alone. The defaults keep a single-session link as it was: the token is
  `inbound_peer().bits()` and `send_to` calls `send`. `peer_handle_t::from_bits` is the inverse of
  `peer_handle_t::bits`.
- **`transport_t::send_to(to, head, value, lane)` (#2923).** The retained send to the session
  `to` names (a `peer_handle_t::bits()`, 0 for whichever session holds the slot). The default
  calls the retained `send`, so a single-session link is unchanged; the TCP and WebSocket
  listeners' per-session endpoints check it.
- **`link_count()` on both grammar cursors, and `tr::net::kFwdStackRopeLinks` (#2471).**
  `rope_cursor_t::link_count()` answers the links in the chain it walks and
  `span_cursor_t::link_count()` answers 1, so one cursor-generic caller can size by it. The
  forward hop uses it: a rope over at most `kFwdStackRopeLinks` (4) links gathers into the
  stack table first, as before; a wider rope gathers once, straight into one block from the
  receiving link's source, sized twice the stack table.

### Changed

- **`fwd_router_t`'s terminus refusal reply is built by the one addressed-error builder (#2480).**
  The `STATUS{BACKPRESSURE}` answer to a request the terminus could not serve for want of memory
  is now `assemble_error_reply` over a 384 B stack store that never overflows into an allocator,
  the same builder the bus-NAME-hop refusal uses; the frames are byte-identical to before. A
  request whose two routes are longer than that store can hold (on a 64-bit host, 316 B of route
  for an unstamped request and 308 B for a stamped one) is no longer answered: the arm's drop counter still moves, and nothing goes on the wire. A
  stamped request whose stamp straddles a rope link now gets its stamp back. Every error reply and
  acknowledgement is one link, its echo stamp at the end of the head segment.
- **Errors and acks draw their echo stamp in the same allocation as the reply (#2480).** A
  backend with room for the reply but not for 8 more bytes now refuses the reply, where it used
  to send it unstamped. A reply with a payload still drops only the stamp.
- **`wait_module_t::detach` waits for its own source only (#2147).** The driver no longer
  holds the module's lock across a batch of callbacks. A detach from another thread waits
  only while the detached source's own callback runs, never for the rest of the batch. So
  tearing a link down while holding a lock that some other link's callback takes no longer
  deadlocks with the driver. Holding a lock that the same link's callback takes still does,
  as it did with a link's own receive thread. The wait blocks, never spins. On the lwIP
  adapter an attach no longer waits out a running callback either.
- **`can_transport_t`'s destructor states its precondition and checks it (#2403).** The
  destructor's `@pre` now says what the `transport_t::shut_down()` contract already required:
  no send into the transport remains when it is destroyed. A build with asserts on (debug
  builds, and ESP-IDF's default) now trips an `assert` if a send group is still in flight; a
  release build compiles the check out. The destructor still never waits.
- **A point-to-point mount's per-child router context is 8 B smaller (#2413).** The atomic
  tenancy pointer #2282 added to every child context moves into the bus token cache, which only
  bus mounts allocate: `fwd_router_t`'s per-child context is back to 104 B on a 64-bit host, and
  the NARROW T=24 graph store drops from 29,128 to 28,744 B. A bus mount's slot-holder lookup
  takes one more dependent load. A name that was a bus mount and is re-added as a point-to-point
  child now reports no session-slot holder, as the bus token cache already did; a peer departure
  that arrives in between still retires its anchor.
- **CAN and loopback send a gathered frame natively (#2679, ADR-0089 step 1).**
  `can_transport_t` and its directed per-peer endpoint now override `send(iov)`: one cursor cuts
  every CAN slice straight from the caller's spans, a slice free to straddle two of them, so a
  routed frame (the router's `send(iov)`, or a retained send lowered onto it) no longer takes the
  base gather from the link's egress store. A routed CAN frame goes from 1 payload copy and 1
  allocation to 0 (2 and 2 before #2661); the wire bytes are unchanged. `loopback_endpoint_t`
  gathers a `send(iov)` straight into the block it draws from the receiver's source: 2 copies
  and 2 blocks become 1 and 1. `udp_transport_t`'s span send is now a one-entry `sendmsg`
  through the gather body, and its separate `sendto` body is gone (same datagram).
  `can_frame_at` keeps no production caller; it stays public as the definition the tests hold
  the transport's cut to. Not breaking: every call site and override compiles as before.
- **`tr::mem::pool_source_t` keeps its hot shapes at the front of its class table (#2709).**
  A lookup that finds a shape moves its class one slot toward the front, so the shapes a node
  draws every frame are found in the first one or two slots instead of in claim order. A
  borrowed value's control block, drawn from a graph's injected pool since #2660, no longer
  scans every wiring-time class on each draw and return. The class span's order is not part
  of the contract; `classes_used()`, `overflowed()` and the free lists are unchanged.
- **A one-span UDP send goes out through `sendto` again (#2723).** `udp_transport_t` keeps one
  send body, but a datagram of one span (every `send(span)`, and a `send(iov)` of one span) now
  calls `sendto` instead of a one-entry `sendmsg`, which measured 35-45 ns slower per send on
  Linux after #2679. A gather of two or more spans still leaves in one `sendmsg` with no
  per-frame allocation. The no-socket and no-peer drops are one check, so the esp32c6 UDP flash
  row shrinks by 6 B (2,608 to 2,602). Not breaking.
- **`tr::mem::pool_source_t` no longer swaps a front-slot hit with itself (#2747).** A lookup
  that finds its shape in the first class slot returns at once; one further back still moves
  one slot forward, as #2709 made it. The shape a node draws on every frame sits in that first
  slot, so each draw and return skips six loads and stores: the forward hop runs 6 fewer
  instructions per frame on the WIDE and MID bench arms. `find` is 78 B on riscv32 (84 B before).
- **A stream server's shut-down walks its sessions once (#2801).** `slot_server_t` detaches
  and tears each session down in one walk of its table instead of a detach walk followed by
  a teardown walk; the destructor's `stop_and_join` takes the same walk without the
  teardown. A flat server's "is any session still open" question is asked in the teardown's
  existing critical section, together with clearing the departing session's `open`, so of
  concurrent teardowns exactly one reports the link down. The protected
  `slot_server_t::stop_for_shut_down` and `any_open_session` are gone, `shut_down_slots`
  takes a `tear_down` flag, and `tcp_server_transport_t` and `ws_server_transport_t` inherit
  `shut_down` from `slot_server_t` instead of each forwarding to it. Behaviour of
  `shut_down` is unchanged for callers.
- **A subscriber edge's admission charges are one record, given back by one release
  (#2814).** The admission step takes the session's ADMIT, the link hold, the departure index
  entry and the listener count in that order, the count with the slot change under one map
  hold, and from the ADMIT on every refusal gives the whole record back: the count inside that
  hold, and the hold and the session charge through `graph_t::release_admission`, the same
  release a replace's displaced edge, a clear and a retirement use. A replace gives the
  displaced edge's record back right behind the slot change, as a clear does, so the count
  never reads one high across its observer calls or its latched replay. A refused index entry is now answered as
  the slot verb's REFUSED (`BACKPRESSURE`, as before). The record stores nothing: the release
  names the session from the edge's cold half through the link-name seam, so a refused
  admission's `RELEASE` follows the contract `graph_hooks_t::link_name` already states for a
  clear or a replace. A local edge has no session: `link_index_t::index_vertex` and the
  session-event step answer the empty one inline, so a local subscribe makes no call for
  either, and a local `:subscribers[]` edge whose write carried a link is handed no session at
  its door, so it is still never offered nor indexed. Not breaking: no public signature
  changes.
- **A one-peer TCP listener opens its peer exactly once, at accept (#2824).** The constructor
  of a listening `tr::net::tcp_transport_t` now leaves its peer closed, and each accept opens
  it once, paired with one close at the peer's teardown or in the destructor. A send before
  the first accept is shed and counted in `drop_stats().dropped_tx`, as before. A dialer still
  opens its peer in its constructor. `tr::net::stream_endpoint_t`'s constructor flag
  `one_peer` is now `dials`: a class deriving from it passes false when it listens, and its
  peer then opens at each accept. A build that binds `kFaultInjection` can count the opens and
  closes through `tr::detail::egress_open_close_hook`.
- A subtree walk now yields to a thread waiting to take the graph's map lock exclusively (vertex registration, `retire`, `collect`, ...). The composed branch read and the `:children` listing answer `BACKPRESSURE` when a writer is waiting, and `graph_t::for_each_vertex` returns `false`; a retry completes once no writer waits. An exclusive operation now waits about one node visit, not every overlapping walk (#2846).
- **The in-call delivery path takes less stack (#2871).** From v0.21.0 the receive path of the
  ESP-IDF WebSocket client grew by about 1 KiB of static stack, enough to overflow a 6,144 B
  receive task on esp32c6. Three cuts take about 830 B back on borrowed delivery and about 350 B
  on owning delivery, measured from the receive loop through the in-call write and the replies
  it sends. A terminus over a contiguous frame no longer copies a request's field
  names into a 512 B stack buffer, because the names already view the decoded frame, which
  outlives the resolve. A reply's scatter-gather table keeps 4 entries on the stack instead of
  16; a wider reply draws its table from the receiving link's source, as one wider than 16 did
  before. `ws_assembler_t::on_piece` now returns an unfragmented `BINARY` message as `COMPLETE`
  at once, uncharged, and `ws_framing_t` sends every data frame through it, so the framing
  frames on that path merge into one. CI now pins the worst static stack of both delivery arms
  on esp32c6 (`tools/esp_stack_gate.py`), so a raise needs a maintainer ruling.
- **A remote subscription keeps one segment, drawn from the router's link plane (#2875).** What a
  peer's `:subscribers[]` append keeps for the life of the subscription (the `SUBSCRIBER` TLV, the
  return route and the completed reverse chain) is now ONE segment that the edge holds three
  windows into, where it was two or three. A router that is not given `router_planes_t::retained`
  draws it from `router_planes_t::link_src`, the long-lived link plane, instead of `flat`, so a
  node that bounds and counts its link plane bounds and counts its subscriptions. `link_src` must
  therefore outlive the router's subscriptions, which live in the graph. A refused segment answers
  the subscribe `BACKPRESSURE` and binds nothing; a refused reverse chain no longer degrades on its
  own, because it is the same segment. The router draws through the new
  `mem::detached_source_backend_t`, whose segments name their source in their own block and so
  may outlive the adapter; they are reclaimed by `mem::detached_reclaimer()`.
- **Branch writes draw their scratch from the injected source instead of a 4 KiB stack array
  (#2879).** `graph_t::write_branch` decoded a branch POINT into a 4 KiB array on the caller's
  stack, so every task that could deliver a write budgeted that frame, though most writes never
  take the branch path. The decode arena, the root key, the plan and the landing sites now draw
  from the graph's table source. A refused draw for the decode, the root key, the plan or the
  sites (`write` or `assign`) answers `BACKPRESSURE` and is counted once in
  `delivery_drops().out_of_memory`; an exhausted decode used to answer `TYPE_MISMATCH`, which
  reads as a malformed value. The value flatten and vertex creation are not counted there. A
  value refused for its shape is still `TYPE_MISMATCH` and counts nothing.
- A subtree walk (the composed branch read, both `:children` listings and `graph_t::for_each_vertex`) that starts while a thread waits to take the graph's map lock exclusively now answers `BACKPRESSURE` (`for_each_vertex`: `false`) without taking its shared hold. Walks that retry back to back no longer keep the lock's read phase open, so the waiting exclusive operation runs after about one node visit per walk already inside, independent of the number of walkers (#2900).
- **Deferred AWAIT waiter lifetime no longer tied to per-frame receive scratch (#2902).** A
  remote AWAIT's waiter outlives the frame that parked it, so `fwd_router_t` now draws it from
  the router's long-lived link plane (`router_planes_t::link_src`) and returns it there when
  the reply is sent, on `link_down` / `remove_child` and at router destruction. The child's rx
  source holds only per-frame scratch. An embedder that bounds AWAITs sizes the link plane for
  them; a refused draw is still answered `BACKPRESSURE`.

### Removed

- **`wire::path_ref_store_element` (`path_ref.hpp`, #2557).** It was a one-line wrapper around
  `pair_store_le` and the last public function that wrote a `PATH_REF` element; only tests
  called it. Write an element with `pair_store_le`, which has the same byte layout. The decode
  side (`path_ref_element_count`, `path_ref_element_at`, `path_ref_body_valid`) is unchanged
  and no wire byte moves.
- **`vertex_t::set_app_fields` and `vertex_t::set_app_fields_static` (#2547).** Neither had a
  caller. Install an app-field table with `graph_t::set_policy` (a `vertex_policy_t` naming
  `app_fields`) or at `graph_t::register_vertex`; both normalize an empty borrowed table to the
  null span (#2546), which `set_app_fields_static` skipped.

### Fixed

- **An empty borrowed app-field table is the empty table, whatever its pointer (#2453).**
  `app_fields_decl_t` now holds an empty borrowed view as the null span once copied or moved,
  which every `register_vertex` and `set_policy` does. Before, a
  `borrowed_fields_t::unchecked` span with a non-null pointer and no entries compared unequal to
  the vertex's own empty table, so declaring it on a vertex with none drew an extension block
  for nothing. `borrowed_fields_t::unchecked` itself is unchanged.
- **`fwd_router_t::attach_link` refuses a name it cannot encode (#2147).**
- **A self-heal connection no longer hides its first state change (#2353).** A frame routed to a
  new connection before its `DORMANT` birth state was written started the engine's worker, whose
  `DIALING` or `UP` report was then lost or overwritten, so the vertex read `DORMANT` until the
  next transition. The worker now starts only after the birth write; the early frame is still a
  counted drop and its dial still happens. `self_heal_link_t` gains `born()`, which a directly
  constructed engine must call before it can dial.
- **`batch_view_t::sample_time_ns` no longer trips GCC 13's `-Wmaybe-uninitialized` (#2393).**
  A caller that tested the `std::optional` view from `read_batch` or `read_packed_batch` and
  then dereferenced it behind the same short-circuit (`if (v && v->size() > 2)
  v->sample_time_ns(2)`) got a false-positive warning at `-O2`, which failed a `-Werror`
  build. The uniform and non-uniform arms now share one unsigned sum and one overflow test,
  with two fewer branches; the answers are unchanged, including `nullopt` for a time past
  either end of the epoch. A new `-Werror` compile test, `batch_caller_warnings_test`, keeps
  the caller shape building.
- **`can_transport_t::send` no longer copies the payload (#2661).** The copy drew from the wrong
  source: the process value pool rather than a store the deployer injects. The data slices are
  now carved straight out of the caller's span, which every slice is written from inside the
  call, so a CAN send draws no memory at all and the drop it counted when that copy was refused
  is gone. The wire bytes are unchanged.
- **A folded read's member names draw from the graph's injected source (#2665).** The
  `:children` listing, the composed subtree read and the FOLD sweep framed each member's name
  by borrowing it through the one-argument `view::borrow_const`, whose control block came from
  the process value pool, so on a graph over an injected source they drew from the wrong
  source. The name text is now copied into the member's header segment, which already comes
  from the graph's value backend: a named member is one draw and one link instead of two of
  each. The bytes on the wire are unchanged. A refused draw still answers `BACKPRESSURE`.
- **`graph_t::set_policy` and `graph_t::set_intent_document` refuse a vertex that is no longer
  registered (#2669).** The check runs under the map lock, the hold registration and retirement
  take, and both calls answer `NOT_FOUND`, as `set_creation_hook` and `hide_from_enumeration` do.
  A policy or an intent document installed through a handle held across a `retire` no longer
  reaches the next registration at the same path.

- **Teardown no longer waits on a callback; joins happen at `collect()` (#2751).** Removing a
  connection used to wait for the link's callbacks while holding the transport vertex's
  control lock, and a callback inside a control-plane operation needs that lock. The waits now
  run after the lock is released. Lifetime rules:
  - A teardown on a thread that runs link callbacks is deferred, and only shuts down; it
    doesn't close. A link's descriptors stay owned and open until its destructor runs.
  - Destructors always join, and run off callback threads.
  - `graph_t::collect()` called on a callback thread returns at once and frees nothing. Links
    removed from a callback are joined and freed at the next `collect()` or at graph
    destruction.
  - A shut stream server accepts no new session, and its session buffers live until its
    destructor. A session's egress close and departure seam run once.
  - The last hold on a self-heal socket is the engine's, never a send's. A direct send on a
    self-heal engine must be quiesced before the engine is destroyed.
  - An application liveness subscriber must not create or remove any connection from inside
    the liveness callback.
  - A self-healing link's liveness publish resolves its connection first, so a publish after
    the removal writes nothing.

  New `tr::net::on_callback_thread()` reports whether the calling thread runs link callbacks,
  and `tr::net::callback_thread_scope_t` marks one. Every thread that delivers a link's
  callbacks holds it: a wait module's `run`, a CAN receive thread, and the self-heal worker's
  liveness publish.
  QUIC and WebTransport follow the same rules: every msquic callback counts as a callback
  thread, a `shut_down` made on one only shuts the connection down and closes no handle, and
  the destructor closes every handle. A stream server's accept that took its slot before a
  deferred teardown walked the table tears that session down after its attach.
- **A frame cut short by a full socket is no longer stranded (#2775).** A TCP or WebSocket
  sender armed write interest as soon as its write was cut short, but reported the frame as
  held (`egress_peer_t::wants_write`) only as it let the writer role go. A driving thread
  that disarmed in between saw nothing held, so nothing resumed the frame and the link to that
  peer stalled for good. `egress_t::send` now takes an `arm` callback that it runs inside the
  role after the frame is reported held, and the endpoints arm through it.
- **A server session's first frame cut short by the socket is no longer stranded (#2781).**
  A stream server writes a session's first frame (a WebSocket `101` response) by flushing
  its egress before any writability event, and that flush armed no write interest, so a first
  frame the socket took only part of waited for the next send to that peer. After a flush,
  write interest now follows the held frame: armed while one is held, disarmed once none is.
- **`can_transport_t`'s destructor no longer asserts on its own receive thread's reply
  (#2783).** It checked that no group was still being sent before it released the link, but a
  delivery on the link's receive thread (a router answering the frame it had just received)
  could still be sending then, and no owner can quiesce that thread. The check now runs after
  the link is released, which waits that delivery out.
- **TCP and WebSocket dialers: the liveness check closes a server frozen mid-frame (#2812).**
  `transport_t::sweep` on a `tcp_transport_t` or `ws_client_transport_t` (and a one-peer TCP
  listener) now applies the server's rule to the read side too: the peer owes RX while it has begun
  a frame and not finished it, and one that sent no byte of it since the last check is shut down,
  counted in `frozen_closed`, and its link goes down, so a self-healing link over it redials.
  Before, a dialer owed TX only, and a server that stopped mid-frame with its socket open wedged
  the downlink for good. An idle dialer is still never closed. `egress_t::condemn_held` takes a
  third argument, `rx_stuck`, which condemns the peer with no frame on its wire. No dialer object
  grows: the two progress flags sit in the padding beside the TX flag.
- **A POSIX link no longer pays 8 B for its deferred-teardown flag (#2827).** #2751 added the
  flag after the link's last pointer, which grew every UDP, TCP and WebSocket link object by
  8 B on x86-64 (4 B on a 32-bit target). It now sits in the tail padding of the link's wait
  registration, so a link costs what it did before #2751: the RAM ledger reads 232 B for a
  UDP link and 504 B for a WebSocket server link at rest again. `wait_source_t` declares its
  list link ahead of the socket, so the padding is there with either wait adapter; its size
  is unchanged.
- **Clear and admit change the subscriber count and the slot under one lock (#2836).** An
  unsubscribe (or a `:subscribers[N]` clear) and a subscribe now change a vertex's delivering-edge
  count and its subscriber slot under one lock, the one suspend/resume and link eviction already
  take, so a retire always sees a count that equals the live edges and leaves the vertex and its
  descendants at zero. An admission lands only on the registration it was decided against: a
  vertex retired since, registered again or not, takes no edge, so a retired vertex carries no
  edges into a later registration. A vertex whose retire generation is saturated takes no edge
  either, as every other generation check refuses the ceiling. A refused admission answers
  `NOT_FOUND`, as an unsubscribe and the owner-side setters (#2669) do for a vertex that is no
  longer registered. No public signature, wire byte or `sizeof` changes.
- **Destroying the transport plane joins its links even when the reclaim table is full
  (#2840).** `~transport_vertex_t` waits for the router frames and dispatches open at that
  point through a notice in the shared reclaim table. When every slot was taken, the notice
  was refused, the destructor returned at once, and the links it had removed stayed parked
  until the embedder's next `collect()`. The notice now takes any slot not mid-step
  (`detail_qsbr::retire_onto`): an empty one, or one another pair holds, whose pair it
  releases first. So the destructor always waits, and its `collect()` destroys and joins
  those links before it returns.
- **`graph_t::retire` grows the park geometrically (#2845).** Since v0.19.0 (#1778), each
  retire not followed by a `collect()` grew the park to exactly the entries it needed, so it
  copied the whole park: N such retires cost O(N²). A park that must grow now takes at least
  twice its capacity, as `reserve_park` already did, so a run of retires copies it a
  logarithmic number of times. Retire falls back to exact growth when the doubled request is
  refused, so it is refused only where exact growth would be. A retire/revive loop with no
  `collect()` holds about 3.6M cycles/s with 50,000 entries parked, where it fell to about
  41k.
- **A send burst could close a healthy stream link (#2899).** A TCP or WebSocket link whose
  producer sent faster than a still-reading peer drained counted each send that found the
  socket full, and closed the connection after 64 lane depths of them in a row. The count
  was of calls, not time, so a send loop reached it in microseconds and the link went down
  while its reader was keeping up. Such a send now only sheds what its lane cannot hold,
  counted in `drop_stats().dropped_tx` and `stalled_tx()`, and the link stays up. A peer that
  has stopped reading is closed by the application's liveness check (`transport_t::sweep`,
  #2198) and counted in `frozen_closed()`; an application that never runs the check sees
  counted drops. A socket error still closes the link at once.
- **Replies on a multi-session listener go to the session that asked (#2911).** On a FLAT TCP or
  WebSocket listener, a reply to a request, including a deferred `AWAIT` answered later, now goes
  to the session that sent the request instead of to every session on the listener. An `AWAIT`
  whose session has gone is answered to nobody and counted in `dropped_tx`, including when a new
  session has taken the departed one's slot by the time the answer is sent; this holds on a
  peer-named listener too. A UDP listener answers each request at the datagram's source, not at
  the most recent source.
- **A subscription push to a peer-named session reaches that session and no other (#2923).** On a
  peer-named TCP or WebSocket listener, a push carries the subscriber session's handle from the
  push edge and is checked where it enters that session's egress. If the session has gone and
  a new connection has taken its slot by then, the push is dropped and counted in `dropped_tx`.
  On a WebSocket listener, a directed push whose value is too wide for the stack table now draws
  its overflow table from the listener's injected egress source, so the receiving link pays.
- **`ws::upgrade_accepted` checks the status line and both upgrade headers (#2515).** It
  parses the status line's code as `101` instead of finding "101" anywhere in the block, and
  requires `Upgrade: websocket` and a `Connection` header carrying the `Upgrade` token, both
  case-insensitive (RFC 6455 §4.1, client steps 1–3), before the Sec-WebSocket-Accept check.
  Core's dial-out client and the ESP-IDF client link both refuse an answer that lacks them.
  The status line must be `HTTP/1.1 101`. A `Connection` list split over two header lines is
  refused (only the first line is read). `ws::equals_lower` (in-place ASCII case-insensitive
  compare) and `ws::trim_ows` (strip HTTP whitespace) are added; `ws::header_value` now uses
  them.
- **Every POSIX stream link object is 8 B smaller again (#2512).** Since #2351 (static thread
  spawn, #2288) the receive thread is a `static_thread_t` member, and declared after `stop_`
  it closed `posix_endpoint_t`'s tail padding to the derived link's first members:
  `stream_endpoint_t` grew 136 -> 144 B on x86-64. `stop_` is now declared last, which gives the
  padding back. No signature changes.

### Changed (breaking)

- **`path_t` drops its learned-chain slot: 40 → 24 B on a 64-bit host, 24 → 16 B on rv32
  (#2436).** Removed: `path_binding_t`, `path_t::binding`, `path_t::bind`,
  `path_t::clear_binding`, and the router calls that only tests reached through it,
  `fwd_router_t::connection_ref`, `fwd_router_t::adopt_binding`, `fwd_router_t::bound_send` and
  `fwd_router_t::egress_fn_t` (retired by RFC-0030 B12 with #1943). A learned chain lives in the
  graph-owned path object (`path_object.hpp`), which caches it beside the canonical bytes, so no
  in-tree caller held one on a `path_t`. A copy of a `path_t` is now one block, never two. Code
  that sent over a hand-held binding sends the canonical path, or holds a path object.
- **`graph_t::read_children_materialized` is removed from the public API (#2437).** It was the
  flat `:children` serialize kept only as the independent oracle the folded listing is diffed
  against, and only tests called it. The tests now reach the same flat serialize through a
  test-only friend door (`cpp/core/tests/graph_children_test_door.hpp`). The `:children` field read
  is unchanged: it always served `read_children_folded`, byte-identical on the wire.
- **`receiver_slot_t::deliver_rope` returns `[[nodiscard]] bool` (#2504)**: true iff a sink
  received the frame, false for an empty slot or a span-only sink whose materialize the backend
  refused. The slot still keeps no counter; the calling link counts a `false` on its own drop
  counter. A caller that ignored the old `void` result must now consume it (a test fixture
  writes `(void)`). `bus_slot_server_t::deliver_to_peer_rope` forwards the same answer.
  Before, that refusal dropped the frame and moved no counter on any link: `ws_server_transport_t`,
  `ws_client_transport_t` and `can_transport_t` now count it on their tally's `dropped_rx`, and
  `self_heal_link_t`'s engine tally now carries `dropped_rx` too (the class was off), added to
  `drop_stats().dropped_rx`.
- **One FWD envelope reader: `peek_fwd_dst`, `peek_fwd_first_dst_seg` and `peek_fwd_op` are
  removed (#2479).** Only tests and a bench called them. `peek_fwd_dst_any` is the one routing
  peek: compare its answer with `fwd_dst_kind_t::PATH` for the old gate, read
  `fwd_pre_t::seg0_off` / `seg0_len` for the first segment, and mask the byte at
  `fwd_pre_t::op_body_off` (when `op_body_len != 0`) for the opcode. On a `NONE` answer whose
  `dst` header was read as a `PATH`, `fwd_pre_t` now also carries that `dst` window (`after_dst`
  non-zero; `valid` stays false). A `dst` that is not a `PATH` container carries none, so no
  refusal locates a `src` behind it.
- **New: `tr::net::locate_fwd_src` and `fwd_src_t`,** the one `src` locator, by the spec grammar
  `FWD{op, PATH dst, FIELD? selector, PATH src, ...}`. The forward rebuild, the bus-NAME-hop
  refusal, the terminus refusal and the refusal correlation all read `src` through it, so they
  can no longer disagree. Two visible effects: a child other than a `FIELD` between `dst` and
  `src` now means "no `src`" at every arm (the refusals used to skip ahead to the next `PATH`),
  and the bus-NAME-hop refusal no longer validates the whole frame, so a frame malformed past
  `src` is answered instead of dropped. `rebuild_fwd_forward` also refuses a `src` that runs past
  the FWD body.

- **One node-level door for the application's clock (#2481).** `transport_vertex_t::sweep(now,
  deadline)` hands the application's `now` and its one deadline to every connection's owned
  link, inside one router frame bracket, and returns the earliest next-due time over all of them
  (0 = none), so the application sleeps exactly until then with no idle wakeup. libtracer still
  reads no clock. Each link learns time through one cold virtual, `transport_t::sweep(now,
  deadline)`, which returns that link's next-due time; a link staged with `provide_link`, or
  wired by hand to the router, is called by the application directly.
- **`transport_t::close_frozen_peers` is replaced by `transport_t::sweep`.** The frozen-peer
  rule is unchanged; the return value is now the next-due time (an owing peer is due one window,
  `now - deadline`, after its record) instead of a close count. Closes are read from each kind's
  counter (`frozen_closed()`, `httpd_ws_link_t::stats_t::peers_frozen` / `auth_expired`).
  `tcp_transport_t`, `tcp_server_transport_t`, `ws_client_transport_t`, `ws_server_transport_t`
  and `self_heal_link_t` override it.
- **`tr::net::judge_frozen` is replaced by `tr::net::sweep_t`**, the kind-neutral value a
  `sweep` override builds: `frozen(owing, stuck, since)` is the same verdict, and also records
  when a kept owing peer is next due; `due(at)` folds in any other deadline.
- **`noise_link_t::poll(now)` and `noise_poll_t` are removed.** `noise_link_t` overrides
  `sweep(now, deadline)` (it ignores `deadline`; its windows are its own configured spans) and
  returns the next armed deadline. The session and the liveness `poll` reported are
  `link_up()` and `state()`.
- **A self-heal link's retries run on the application's `now`, not a timer (#2304).** The
  `self_heal_link_t` worker no longer waits `backoff` with a timed wait. A loss starts the
  heal's first attempt; each later attempt waits until the `now` passed to `sweep` (directly or
  through `transport_vertex_t::sweep`) reaches `backoff` after the first call that saw the wait,
  and `sweep` answers that time, never 0, while a reconnect is pending. `backoff` is therefore
  read in `now`'s units (milliseconds, the key's unit). A link whose application never calls
  `sweep` retries on events instead: each op or `acquire_link` on a `reconnecting` link starts
  one attempt, and nothing else does, so absent traffic it never retries. Attempts are spaced
  start to start, so a dial that blocks longer than `backoff` is followed by the next at once.
  After the first `sweep` call, ops and acquires no longer start retries. The worker thread stays, as the one dialer, until the dial
  can run without blocking (#2147); `connect_timeout` is still handed to the factory and not
  yet compared against `now`.
- **The per-kind drop accessors are removed; read `drop_stats()` (#2482).** `dropped_rx()`,
  `malformed_rx()` and `dropped_tx()` are gone from `tcp_transport_t`,
  `tcp_server_transport_t`, `ws_client_transport_t`, `ws_server_transport_t`,
  `udp_transport_t`, `quic_transport_t` and `webtransport_transport_t`, and `dropped_rx()` /
  `dropped_tx()` from `can_transport_t`. Read the same numbers as `drop_stats().dropped_rx`,
  `.malformed_rx` and `.dropped_tx`, which every link already answered through the
  `transport_t` interface. The counters behind them are unchanged, except that the QUIC and
  WebTransport ones are now word-wide like every other link's (cpp/core/STYLE.md §Introspection
  clause 5).
- **`noise::counter_t::MALFORMED_RX` and `DROPPED_TX` are removed (#2482).** `noise_link_t`
  now keeps its own `malformed_rx` and `dropped_tx` in a `drop_tally_t`; read them through
  `drop_stats()`, which adds them to the carrier's, as before.
- **Two retired encoders are removed (#2435): `wire::emit_path_ref` (both the `std::vector`
  and the `mem::bytes_t` overloads), `wire::emit_path_ref_into` and its size helper
  `wire::path_ref_wire_bytes` (`tlv_emit.hpp`), and `net::can::encode_advertise` (`can.hpp`).**
  Only tests and a bench called them: the library has emitted no `0x14 PATH_REF` since #2245,
  and the CAN transport sends an advertise as `encode_advertise_header`'s stack header followed
  by the path bytes in place, allocating nothing. No wire byte moves and no receiver changes:
  `type_t::PATH_REF`, `is_path_ref_type`, `path_ref_body_valid`, the element accessors
  (`path_ref_element_count`, `path_ref_element_at`),
  `kAdvertiseFormatVersion`, `encode_advertise_header` and `decode_advertise` stay, and every
  `path-ref/*` conformance vector still passes. A caller that must spell a `PATH_REF` writes
  each element with `pair_store_le` and frames the body with `emit_tlv`; a caller that wants a
  contiguous advertise appends the path after `encode_advertise_header`'s 18 bytes.
  `tlv_emit.hpp` no longer includes `path_ref.hpp`, and `can.hpp` no longer includes
  `mem_source.hpp`.
- **The POSIX socket links wait with no timeout, on one wait module (#2147).** Every
  receive wait is now a registration with `tr::net::wait_module_t` (`wait.hpp`, ADR-0087 §3):
  an `epoll` set on a Linux host, `poll(2)` over lwIP sockets on a chip. The 100 ms receive
  quanta are deleted: the `SO_RCVTIMEO` on the UDP and TCP sockets and the `poll(..., 100)`
  in the TCP and WS dialers, the one-peer listener and the multi-peer server loop, so a quiet
  link wakes 0 times a second. Shutdown wakes the wait instead. The protected
  `posix_endpoint_t` scaffold changes with it: `start` takes a stack size and a source, no
  body, and `set_rcv_timeout`, `poll_readable`, `poll_accept`, `stream_endpoint_t::poll_io`,
  `stream_endpoint_t::run_accept_loop` and `slot_server_t::run` are removed (a server calls
  `slot_server_t::serve`). A server session is now a `wait_source_t` (its `fd` is the
  source's). The WS client's opening handshake reads with plain blocking reads. An idle
  stream server now draws 0 B from its own seam (was 64 B: its poll set), and a connected WS
  peer 56 B less; a fallback link draws its private module from `link_memory_t::stack`
  alongside its thread.
- **The receiving link pays for its place on the lwIP wait adapter, and the module draws no
  memory (#2147).** On a build that compiles that adapter, `wait_source_t` gains `next`, its
  link in the adapter's list (4 B on a 32-bit chip, in the record the link owns), and the
  adapter waits with `select(2)` over fixed `fd_set`s instead of `poll(2)` over sets it grew.
  The module's table and both descriptor sets are gone, 28 B per attached socket on a 32-bit
  chip, so an attach is never refused for memory; a socket numbered past `FD_SETSIZE` is
  refused instead, which an lwIP socket never is. The link is the new compile-time member
  `config_t::kListedWaitSources`: the ESP-IDF component binds it for chip targets, the
  PlatformIO package binds it to `true` on every platform (it always compiles the lwIP
  adapter), a non-Linux host build binds it in its override fragment, and each adapter refuses
  to compile under the other binding. A `config_override.hpp` of your own that the PlatformIO
  package's generated fragment yields to must bind `kListedWaitSources = true` too. An `epoll`
  build carries no link, so a Linux host's records are unchanged.
  `wait_module_t(mem::block_source_t&)` is removed: construct it with no argument.
- **One link-state notifier replaces the link-down notifier (#2147).**
  `transport_t::set_down_notifier(down_fn_t, void*)` is now
  `transport_t::set_link_state_notifier(link_state_fn_t, void*)`, and the notifier takes the
  new state: `void (*)(void* ctx, bool up)`. A transport fires it with `up = false` exactly
  where it fired the down notifier, on the same thread, with the same rules. The return value
  is unchanged: true when the link went down before the install. A custom transport still
  fires a loss with the protected `notify_down()`, and the new protected `notify_up()` fires
  `up = true` when its connection comes up after construction; no built-in transport fires an
  up yet. A notifier that only cares about a loss returns at once on `up = true`, as the
  router's does. To migrate, rename the install and add a `bool up` parameter to the notifier.
- **`child_registry_t::encode_mount_name` refuses a name wider than a path (#2147).** It returns
  0 for a name of more than `graph::kMaxSegments` segments, and the registry refuses such a
  name. `add_child` and `attach_link` give the same verdicts as before.
- **No stream write waits; the send bound and the `liveness_window` key are deleted (#2147,
  #2252).** A dialer's and a one-peer listener's writes are nonblocking (`MSG_DONTWAIT`), as a
  server's already were (#2144): what the socket does not take stays held in the peer's egress
  and the link's driving thread resumes it on writability, so no producer blocks on a peer that
  stopped reading. A peer that stays frozen is closed by the application's liveness check
  (`transport_t::sweep`, #2198); a stalled write is counted, never a verdict (#2899). With
  nothing left to bound, these go: the
  `steady_clock` record deadline (no clock read remains on the send path), `SO_SNDTIMEO` and
  `posix_endpoint_t::set_snd_timeout`, `kBoundedWaitMs`, `kDefaultLivenessWindowMs`,
  `kMaxConsecutiveStalls`, `derive_send_bound_ms`, `slot_server_t::directed_send_bound_ms`, the
  `liveness_window_ms` field of `tcp_config_t`, `tcp_server_config_t`, `ws_server_config_t` and
  `ws_client_config_t`, the `liveness_window_ms()` accessors, the `tcp`/`ws` factory key
  `liveness_window`, and the `bound_ms`/`nonblock` parameters of the protected
  `stream_endpoint_t` write helpers. `slot_server_t`'s constructor loses its window argument. A
  write that a signal interrupts is no longer resumed: a nonblocking write never sleeps, so
  `EINTR` is an ordinary malformed call. The WS client's handshake request and its PONG are
  nonblocking too, so a server that stops reading no longer holds the driving thread. UDP
  sends are nonblocking: a full send buffer is a counted drop. A dialer drops 8 B (the window
  and its padding).
- **`register_builtin_transports` has one source, `cpp/core/src/builtin_transports.cpp.in`
  (#2439).** Every build generates the dispatcher from it, calling only the transports it compiles:
  core CMake and the ESP-IDF component through `libtracer_generate_builtin_transports` in
  `cpp/core/cmake/libtracer_sources.cmake`, PlatformIO in its build script. The hand-written
  `cpp/core/src/builtin_transports.cpp` and the PlatformIO udp+tcp copy are gone. A build that compiles
  `cpp/core/src` by its own glob instead of these build files must now generate the dispatcher too.
  `tools/check_builtin_transports.py` fails when the generators disagree or a build spells the calls
  itself. The transports each build registers are unchanged.
- **`graph_t::await` runs its deadline on the application's `now`, not a timed wait (#2579).**
  `await(vertex_handle_t, std::chrono::nanoseconds, caller)` becomes `await(vertex_handle_t,
  std::uint64_t now, std::uint64_t deadline, caller)`, and the path overload `await(const path_t&,
  std::chrono::nanoseconds)` becomes `await(const path_t&, now, deadline)`. Both values are the
  application's, in the monotonic unit it picks; libtracer reads no clock. A `deadline` at or
  before `now` answers `TIMEOUT` at once (after the READ gate). Otherwise the wait ends on the
  next change, or when the application calls the new `graph_t::expire_awaits(now)`, which ends
  every blocking await on that graph whose deadline `now` has reached and returns the earliest
  deadline still pending (0 when none). An application that never calls it gets the change only;
  `tr::graph::kNoDeadline` asks for that, and `expire_awaits(kNoDeadline)` ends every blocking
  await, the call to make before teardown. `vertex_t::wait_for_change(seq0, timeout)` becomes
  `wait_for_change(seq0, await_deadline_t&)`: a blocking await is now an armed `await_waiter_t`
  with no `fire` (its `ctx` points at the new `await_deadline_t`), so it rides the stripe's armed
  list like the deferred form, and an expiry unlinks it the way a change does. The synchronous wire `AWAIT`
  arm (an `op_resolver_t` with no deferral sink) no longer runs the request's `await_timeout`
  hint, which RFC-0004 Amendment 3 lets a terminus ignore: it waits with `kNoDeadline`. With it
  go `deferred_await_t::timeout` (the router already ignored it) and `kDefaultAwaitTimeout`.
  `graph_t::arm_await` now answers `TYPE_MISMATCH` for a waiter with no `fire`, the blocking
  form's shape, and arms nothing.
- **`fwd_router_t::link_down(link_name, peer)` returns `std::size_t`, was `bool` (#2591).** It
  returns the number of subscriber edges the call reclaimed, the count the eviction itself
  reports, so a ghost-session sweep (a downstream ESP32-C6 consumer retires bus peers that went
  quiet) learns what each departure freed without walking the edges again. It returns 0 for an
  unknown mount, a flat link, a handle the bus does not mint, or a peer with nothing left to
  reclaim; the old `true` for a recognised peer with no edges is now 0 as well. A caller that
  tested the `bool` tests the count instead. `link_down(link_name)` is unchanged.
- **A vertex no longer carries a write sequence (#2655, ruled under #1621).** `await` wakes
  because a write unlinks its waiter. It no longer compares a per-vertex counter, so every
  write drops one `seq_cst` read-modify-write. `sizeof(vertex_t)` falls from 88 to
  80 B on x86-64 and from 64 to 60 B on rv32, and `kMaxVertexBytes64` / `kMaxVertexBytes32` are
  lowered to match. `await` behaves as before: it is edge-triggered and sees a write ordered
  after it arms.
  **Removed:** `tr::graph::write_seq_t`, `tr::graph::write_seq_counter_t`,
  `tr::graph::bound_rmw_counter_t`, `vertex_t::current_seq()`, `vertex_t::note_write()`, the
  `kForceGuardedRmw` configuration knob, the fused publish `basic_single_writer_slot_t::store(v,
  in_section)`, its `guard_type` alias and the `publishes_under` concept (#1715), and
  `rmw_counter_t::bump(anchor)` / `bump_in_section()`, and the test-only door
  `tr::graph::vertex_seq_test_door_t`.
  **Migration:** call `vertex_t::wake_waiters()` where `note_write()` was called.
  `vertex_t::wait_for_change` is now static and takes the caller's ARMED blocking waiter
  (`arm_waiter` first, `disarm_waiter` on exit). It returns `false` when
  `graph_t::expire_awaits` ended the wait, which that call now records in the new
  `await_deadline_t::expired`. `graph_t::await(vertex_handle_t, …)` arms before its ACL gate, so
  a write that lands after the call begins wakes it. The path overload resolves the path first,
  then calls it. A configuration fragment that still sets `kForceGuardedRmw`
  compiles, but nothing reads the value.
- **A vertex references its name in the graph's name block, and `path_key_t` is gone (#2672).**
  `vertex_t` held its own NAME record as a 24 B `path_key_t` (16 inline bytes, a length, the #1486
  slot memo). It now holds a pointer to the record, which the graph carves into a block of chunks
  drawn from its table source and keeps until the graph is destroyed, plus one word packing the
  length and the slot memo. `sizeof(vertex_t)` drops 60 → **44 B** on rv32 and 80 → **72 B** on
  x86-64; `config_t::kMaxVertexBytes32` and `kMaxVertexBytes64` are lowered to match. `graph_t`
  grows by three words for the block. Each entry of a parent's child list carries a pointer-wide
  prefix of the child's name beside the child pointer, so a lookup compares in the list: +4 B per
  child on rv32 (an entry is 8 B), +8 B on x86-64 (16 B). The bytes are the same canonical record, and a refused
  chunk makes registration answer `BACKPRESSURE`, as every other refused registration draw does.
  - `vertex_t::name()` returns `std::span<const std::byte>` instead of `const path_key_t&`: drop
    the `.bytes()` call.
  - The `vertex_t` constructor takes the name as `std::span<const std::byte>` and copies nothing:
    the bytes must outlive the vertex. A record longer than `vertex_t::kMaxNameBytes` (511) stops
    the node.
  - `path_key_t`, `path_key_hash_t` and `path_key_eq_t` are deleted. Nothing outside the vertex
    name used them; a caller that wants an owned copy of a key keeps its own bytes.
  - A parent's child list grows by 4 entries up to 16, then by a quarter (#2676, RAM cut 6),
    instead of doubling from 8. The name block's own saving is 8 B per leaf on x86-64 (main's 112 B
    at 512 children = 96 B of vertex and tables + an 8 B entry + 8 B of doubling slack; this change
    = 88 B + a 16 B entry + about 0.6 B of slack); the further drop below main, to 104 B, comes
    from removing doubling's slack at that worst-case point, not from the name block.
- **The own-subscriber count moves into the edge block (#2673).** `vertex_t` no longer holds
  its own delivering-slot count: it lives in `edge_block_t`, which a vertex has only once it was
  subscribed to. `vertex_t::own_subs()` and `own_subs_ordered()` read zero for a vertex without a
  block, and the fan-out's zero-subscriber gate is now a null block pointer first (ADR-0075 note).
  `vertex_t::bump_own_subs` requires the block; the new `vertex_t::reserve_edges(src)` reserves
  it and `vertex_t::has_edges()` tests for it. `graph_t` subscribe refuses `BACKPRESSURE` before
  any other admission step when the table source cannot fund the block. `sizeof(vertex_t)` drops
  44 → **40 B** on rv32 and 72 → **64 B** on x86-64, and `config_t::kMaxVertexBytes32` and
  `kMaxVertexBytes64` are lowered to match. `edge_block_t` grows 24 → 28 B (rv32) and 48 → 56 B
  (x86-64), so a subscribed vertex costs the same as before.
- **A remote subscription takes three blocks, not five (#2737).** The `:subscribers[N]` slot table is
  gone: `subscriber_slot_t` and `edge_block_t::slots` are removed, the published edge array
  (`edge_pub_t`) holds each slot's retained SUBSCRIBER view in a tail after its entries
  (`edge_pub_t::views()`, sized by `edge_pub_bytes(n)`), `pub_edge_t::cleared` marks a cleared
  slot's dead entry, and `edge_block_t::slot_count` is the table's length (indices stay stable,
  RFC-0009 §D.2). The cold half carries its caller in its own block:
  `subscriber_t::ensure_remote(src)` is replaced by `make_remote(src, caller)`,
  `subscriber_remote_t::caller` is now a `caller()` accessor returning `std::string_view`, and
  `sizeof(subscriber_remote_t)` drops 104 → 88 B (x86-64) plus the caller bytes.
  `detached_edges_t` is default-constructed. A remote subscription on a vertex with no
  subscriber falls from 542 B / 5 blocks to 238 B / 3 blocks (x86-64, `bench_conn_ram`).
  An append refused with `BACKPRESSURE` no longer lengthens the table: `slot_count` grows only
  when the publish succeeds, so a later `vertex_t::replace_edge` at that index answers
  `OUT_OF_RANGE` where it used to answer `FILLED_EMPTY`. A rebuild that leaves no live edge
  publishes no array.
- **`transport_t::shut_down` never waits; the destructor is the one join (#2813, closes #2786).**
  A `shut_down` now behaves the same on every thread: it stops delivery, shuts the link's
  descriptors down and stops its driver, then returns, joining no thread and waiting out no
  callback. Before, a `shut_down` made off a callback thread joined the link's threads and closed
  its descriptors in place. Now the destructor alone joins, closes and frees, off every callback
  thread. For a link a `transport_vertex_t` owns, that happens at the graph's next `collect()`.
  Destroying the `transport_vertex_t` is such a point: it waits until every router frame and
  dispatch open at that point has left, then runs `collect()`, so the links it removes are joined
  before it returns, while the router, the graph and the sinks their callbacks reach still live
  (on a link-callback thread, or inside a frame, it does not wait, and the next `collect()` frees
  what is not yet ripe). So destroy it where `collect()` may run: no direct graph read or write
  in flight on another thread. A removed link keeps its thread stack, its record and its (shut-down)
  descriptors until it is destroyed: what it held while live, for longer. Peak RAM is unchanged for a node that calls `collect()`
  after it removes a link, before it creates the next. A TCP listener's port is freed when the
  link is destroyed, not at `shut_down`. A callback already in flight when `shut_down` returns may
  still finish, and the link is not put back on the wait after it. A self-heal link's destructor
  waits for a direct send still holding its socket (one non-blocking write), so the socket goes
  before the link does. New
  `wait_module_t::disarm` takes a source off the wait without waiting for its callback; `detach`
  is `disarm` plus that wait. A self-heal link still joins its worker off a callback thread until
  #2815.
- **The egress stall verdict is deleted (#2899).** `tr::net::kEgressStallStrikes` and the
  `strike_cap` parameter of `tr::net::egress_t`'s constructor are removed: no stalled write
  condemns a peer. `egress_result_t::stalled` stays, as a counter; `egress_result_t::condemn`
  is now set only by a failed write that cut a frame mid-way.

### Removed (breaking)

- **The ten pre-v0.18.0 type aliases are gone
  ([#2434](https://github.com/avatarsd-llc/libtracer/issues/2434)).** The
  [#1723](https://github.com/avatarsd-llc/libtracer/issues/1723) rename kept the old spellings as
  plain aliases and announced their removal; code that still names one must use the new name.
  No layout, symbol size or behaviour changes.

  | Removed alias | Use instead |
  | --- | --- |
  | `tr::net::transport_ws_server` | `tr::net::ws_server_transport_t` |
  | `tr::net::transport_ws_client` | `tr::net::ws_client_transport_t` |
  | `tr::net::transport_tcp_server` | `tr::net::tcp_server_transport_t` |
  | `tr::net::transport_can` | `tr::net::can_transport_t` |
  | `tr::net::length_prefix_framer` | `tr::net::length_prefix_framer_t` |
  | `tr::net::stack_writer<N>` | `tr::net::stack_writer_t<N>` |
  | `tr::wire::grammar::span_cursor` | `tr::wire::grammar::span_cursor_t` |
  | `tr::wire::grammar::rope_cursor` | `tr::wire::grammar::rope_cursor_t` |
  | `tr::crc::crc32c_state` | `tr::crc::crc32c_state_t` |
  | `tr::crc::crc16_ccitt_state` | `tr::crc::crc16_ccitt_state_t` |

### Performance

- **A rope wider than four links forwards from one gather into one block (#2471).** On
  `bench_forward_rope` (p50, best of rounds against main): 8 and 16 links at 1 KiB–16 KiB are
  about 15% faster, 4 links at 1 KiB and up 3–5% faster; 4 links at 4 B is 7.9% slower and 8
  links at 4–64 B about 2% slower, the cost of the one block draw. Every row is at or better
  than 0.21.0.
- **Erratum to 0.22.0's "Rope forwarding changes cost by link count" (#2471).** Those figures
  were taken on a `bench_forward_rope` that built its `PATH` in the form RFC-0018 replaced, so
  the router refused every frame and the bench measured the refusal path. With the bench fixed
  (it now fails a point that forwards nothing), main just after 0.22.0, whose forward path is
  0.22.0's, was 4–16% faster than 0.21.0 at 1–4 links and slower only at 8 links from 1 KiB
  and at 16 links, which this release restores.

## [0.22.0] — 2026-11-02

### Added

- **`fwd_router_t::link_down(link_name, peer)`**: evicts one bus peer's subscriber edges by its
  handle (#2237). Since #2103, `link_down(name)` reaches only a registered child's edges, and a
  bus peer's left only through the bus's own peer-down seam. An announce-census CAN bus never
  fires that seam. With this overload the application can name the mount and the peer's handle
  (`{node id, transport_can::kAnnouncedPeerGeneration}` on CAN), and the router runs the same
  departure the seam runs. It returns false, and evicts nothing, for an unknown mount, a flat
  link or an invalid handle.
- **`transport_can::peer_link_of`** resolves a peer handle by its node id, so a remote delivery
  to a CAN peer no longer formats the peer's name and parses it back (#2237).
- **The path object (RFC-0030 §5, #1943).** `tr::graph::path_object_t` (`path_object.hpp`) is
  made by `graph_t::make_path` from a canonical string, or from a canonical `PATH` payload it
  borrows without copying (v1 §3.1.2, read-only memory). It holds the canonical bytes, the local
  pair they last resolved to (`element0()`), and an inline chain cache (`learn`, `chain`,
  `clear_chain`) sized at compile time by the new `default_config_t::kPathChainBytes` (default
  40). `graph_t::read`, `write` (each also with a `field_path_t`), `subscribe` (callback form),
  `retire` and `resolve` take one. A door dereferences the pair and, when the target was retired,
  resolves the canonical bytes again with the same answer. The object is one block drawn from
  the graph's table source, and `make_path` answers `BACKPRESSURE` when the source refuses. The
  `vertex_handle_t` doors are unchanged in this release step.

- **`tr::net::session_slot_index(name)`** (`pair.hpp`) — the slot index a `p<slot>[~<gen>]`
  session name spells, nullopt for any other name: the inverse of the one spelling both slot
  servers write, which the router uses to find a slot's tenancy (#2234).

- **`view::rope_t` draws its spilled link table from a block source, not the process heap
  (#2284).** Past two links the chain lived in a `std::vector<view_t>`; it now lives in a block
  from a `mem::block_source_t`: the one passed to the new `explicit rope_t(mem::block_source_t&)`,
  else `mem::table_source()` (the static arena on an MCU build, the host table pool otherwise).
  A receive path that builds a multi-link rope can pass the receiving link's own source, so the
  receiver pays for the chain. `try_reserve` now refuses exactly on every profile: the block
  comes from `try_alloc`, so there is no probe window for another task to take it (#850).
  `append` and the copy constructor keep their old failure behaviour (`std::bad_alloc`, or
  `std::abort()` without exceptions), and `sizeof(rope_t)` shrinks by one word on 64-bit
  targets and is unchanged on 32-bit ones. A fragmented WebSocket message is delivered as a rope
  whose chain is drawn from the link's `memory.rx` source; a refusal there sheds the message as
  `dropped_rx`, as a refused fragment chain already did. On esp32c6 the no-heap census drops from
  1834 to 1598 references and from 593 to 556 functions; the Cortex-M0 required-module flash
  drops from 15,544 B to 15,220 B.

### Changed

- **The MCU `libtracer.a` reaches no heap at all, and the link check is a hard zero gate
  (#2288, #2022).** On Cortex-M0 and ESP32-C6 the archive references no heap entry point:
  no `malloc`/`free`, no `operator new`/`delete`, no `heap_caps_*`, no heap-allocating thread
  or queue creator. `tools/check_no_heap.py` now fails on any such reference, and
  `tools/no_heap_baseline.json` with its `--repin`, `--rebaseline`, `--seed` and `--strict`
  modes is gone: there is no list a reference could be pinned in. The heap-rooted build
  (#2090) stays outside the gate by design. `static_thread_t`'s ESP-IDF branch now has a host
  test, `static_thread_freertos` (#2416): the spawn is a static task on one block from the
  source, a refused block or task is a failed spawn, and join returns the block.
- **Library threads draw from a block source, never the platform heap (#2288).** New
  `tr::static_thread_t` (`libtracer/static_thread.hpp`) is the one thread spawn the library uses.
  On ESP-IDF it is a static FreeRTOS task whose control block and stack are ONE block drawn from
  the caller's source; on a POSIX host it is `pthread_create` and the source pays only a small
  boot record. A refused draw is a failed spawn, never an abort. The source rules:
  - New `link_memory_t::stack`, a fourth plane beside `rx`, `io` and `state`, default
    `&mem::stack_source()` (`stack_or_default()` for a null). The tcp, udp and ws links draw
    every receive thread from it, and `twai_link_t` its dispatch thread. It is its own plane
    because a stack is the largest single block a link draws: from `io` (often a fixed-slot frame
    pool) or `state` it would compete with frames or peers. It must outlive the link.
  - New `mem::stack_source()`: on an MCU arena build with
    `config_t::kThreadStackArenaBytes` set (new knob, default 0), a static `.bss` region of its
    own, apart from the `kArenaBytes` arena, so a spawn never starves the value and table pools.
    With the knob at 0 it is `mem::default_root()`; on a host it is the net sub-pool (a host
    thread draws only its boot record). It lives for the process.
  - **BREAKING:** `posix_endpoint_t::start` takes the source with no default and returns a
    `[[nodiscard]] bool`; a caller must report a refusal. `transport_t::start_receiving()` now
    returns `bool`: false means the receive could not start, the link is closed and `ok()` is
    false. It fires no link-down from that call, because the owner may hold its locks there.
    `transport_vertex_t` takes such a connection down and answers `BACKPRESSURE`;
    `self_heal_link_t` counts it as a failed attempt and retries on its backoff. A listener or
    udp link whose receive thread is refused is not `ok()`. Overrides of `start_receiving()`
    must change their return type.
  - `self_heal_link_t` takes a trailing `stack` source (default `mem::stack_source()`) for its
    worker; a refused spawn is retried at the next transition and counted in that source's
    census.
  - `loopback_channel_t` takes an optional source (default `mem::net_source()`) that must
    outlive the channel. Each queued frame is one block from it, on an intrusive FIFO, and both
    receive threads come from it. A frame whose block is refused, or sent to a stopped peer, is
    dropped and counted in the new `loopback_endpoint_t::drop_stats()` (`dropped_tx`).
  - A thread that may be DETACHED (`static_thread_t::detach`) must draw from a source that
    outlives the process (`mem::stack_source()` or `mem::default_root()`): on ESP-IDF its block is parked on an intrusive
    list and released only after its body returns, at the next spawn, join or detach.
- **A QUIC or WebTransport dial no longer waits for its handshake (#2306).** The DIAL
  constructors of `quic_transport_t` and `webtransport_transport_t` return as soon as the
  connection is started; `ok()` now means the dial started, not that the link is up. The link
  comes up on msquic's CONNECTED callback (`link_up()`, and for WebTransport `session_up()` once
  the extended CONNECT's 200 arrives), and a handshake that fails ends in one down-notifier
  fire. A send before the link is up is dropped and counted in `dropped_tx`, never queued or
  waited on. A SPEC dial whose peer certificate does not validate is therefore no longer
  refused at creation with `TRANSPORT_DOWN`: the endpoint is created and never comes up. The
  internal 10 s handshake wait is gone; msquic's own handshake idle timeout ends a dial that
  never answers.
- **A link-down fire is no longer lost when it comes before the notifier (#2306).**
  `transport_t::set_down_notifier` now returns `bool`: true when the link went down before
  this install, so the installer runs its notifier once itself after letting its own locks go.
  `fwd_router_t::add_child` and the self-heal engine do. New `dial_ended()` on
  `quic_transport_t` and `webtransport_transport_t` tells a failed dial from a pending one.
  `webtransport_transport_t::link_up()` is now true only while the session is up, so a link
  seen up has its frame channel.
- **The arena-rooted MCU archive names no platform heap outside the rope and app-field paths
  ([#2288](https://github.com/avatarsd-llc/libtracer/issues/2288), part A).** On cortex-m0 the
  required-module `libtracer.a` now reaches no heap at all, and esp32c6 loses its five
  pins that were not rope or app-field rows.
  - `tr::mem::heap_source()` and the vector-returning `tr::wire::encode(const tlv_t&)` are now
    inline in their headers. They keep their signatures and behaviour, but are emitted only in
    a translation unit that names them, so an application that hands the heap to a graph pays
    for it in its own code.
  - The defaults that named the platform heap now name the build's default root
    (`tr::mem::default_root()`, declared in `mem_source.hpp` as well): the `spill` parameter
    of `tr::wire::tlv_node_t::over` and `tr::wire::validate_rope`, and the `upstream` of
    `tr::mem::bump_source_t`. On the host that is the slab-pooled root and on an MCU the static
    arena, so a deep frame's walk stack or a spent bump buffer no longer reaches the heap of
    an arena build. Pass `tr::mem::heap_source()` explicitly to keep the old draw.
  - On a build without the slab pool, the hazard domain's node class draws its slabs from the
    build's value draw (the arena), not the platform heap.
- **An app field holds no standard container (#2288, part B, ADR-0083) — BREAKING.**
  `app_field_t` is view-shaped: `name` is a `std::string_view`, and `descriptor` and `value` are
  `std::span<const std::byte>`. An owning `app_fields_decl_t` copies every field's bytes, when it
  is constructed, into one block drawn from the source it is given (the new
  `app_fields_decl_t(std::span<const app_field_t>, block_source_t*)`), else the build's default
  root; `owned()` returns a `std::span<const app_field_t>` into that block, and a refused copy
  reads `failed()` and makes the install it carries refused. `vertex_t::app_fields_snapshot`
  takes the source its copy is drawn from and returns an `app_fields_decl_t`;
  `vertex_t::app_field_get` writes into a `mem::bytes_t` and answers the new
  `app_read_t::REFUSED` when that buffer's source refuses; `vertex_t::set_app_fields` and
  `build_owning_table` take a span. The `:settings.app.<name>` key is joined in place, bounded by
  the field grammar, so the archive names no platform heap for any of it. Migration: keep the
  bytes a field views alive until the declaration is constructed — name a `std::string` or a
  `std::vector<std::byte>` a function returns rather than viewing the temporary
  (`.descriptor = dtype_desc("f32")` dangles; `const auto d = dtype_desc("f32"); … .descriptor =
  d` does not) — and read a snapshot through `.owned()`.
  Code size: `graph_t::dispatch_edge_remote` grows 398 → 454 B (waived): GCC now
  inlines the segment release there; measured faster at every row from 1 KiB up and at fan-out
  1024, one 10 ns tick slower at 64 B fan-out 8. Follow-up: #2236.
- **A PAIR chain is learned with no flag (RFC-0029 §6.2/§7.1, #2245) — BREAKING (wire).** A
  successful terminus reply seeds its `src` with `PATH{<target PAIR>}`, and every relaying hop
  prepends its PAIR (else its NAME run), so the origin receives its whole chain in `src`. Every
  forwarding hop of a subscribe prepends its element to the `PATH_REF_REVERSE` (`0x15`)
  child, creating it seeded with the origin's `src` when absent; the producer stores the
  chain behind its own PAIR, and deliveries ride it. The `0x15` body is now a `PATH` body
  (PAIR and NAME records), so `wire::is_path_ref_type` is true for `0x14` only.
- `path_binding_t` holds the learned chain as bytes (`chain`, a `PATH` body) in place of
  `elements`, and `path_t::bind` takes `std::span<const std::byte>` (refusing an empty chain,
  one past a 16-bit body, or one the table source cannot serve). The chain lives in one block
  drawn from `tr::mem::table_source()`, not a `std::vector`: `path_t::binding()` now returns
  `path_binding_t` by value, and its `chain` is a `std::span` view into the path, valid until
  that path is rebound, cleared, assigned or destroyed. Migration: hold the `path_t`, not the
  binding, across any of those. `sizeof(path_t)` is nine pointer-widths (was eleven). `fwd_router_t::adopt_binding` adopts a RESULT reply's `src`.
- **`path_t` holds no standard container (#2286, ADR-0083) — BREAKING.** The canonical key,
  the field steps and their names live in one exact block, and a learned chain in a second,
  both drawn from a `tr::mem::block_source_t`: the one passed to the new
  `path_t::parse(text, src)`, else `tr::mem::table_source()` (the literal constructor and
  `parse(text)`). The root path with no field tail draws nothing. `parse` answers
  `BACKPRESSURE` when the source refuses; a copy aborts with a sizing message when the source
  cannot serve the path block (as `path_key_t`'s does) and is left unbound when it cannot serve
  the chain. `field_step_t::name` is a `std::string_view` (it views the path's block, the
  request frame, or a literal; assigning a temporary `std::string` to it dangles), and
  `field_path_t::steps` is `field_steps_t`, at most `kMaxFieldDepth` steps in place, whose
  `push_back` returns false past the bound instead of growing. `sizeof(path_t)` is 40 B on a
  64-bit host and 24 B on rv32 (was nine pointer-widths). Migration: build a step's name from
  storage that outlives the field path; pass the graph's `table_source()` to `parse` where a
  path must not draw on the default root.
- A set op-byte bit 7 or 6 is an undefined opcode at a terminus (`TYPE_MISMATCH`); a
  forwarder still masks it.
- `fwd_dst_kind_t::PATH_REF` is renamed `RETIRED`: a `0x14` `dst` is refused by type code.
- **A send on a self-heal `DIAL` link that is not `UP` never waits (RFC-0014 Amendment 5,
  #2303) — BEHAVIOUR.** `self_heal_link_t::send` on a `DORMANT`, `DIALING` or `RECONNECTING`
  link drops the frame at once and counts it in `drop_stats().dropped_tx`; on `DORMANT` it also
  kicks one dial on the engine's worker. It used to block the calling thread for up to
  `connect_timeout` and then deliver. The first frame sent into a dormant link is therefore no
  longer delivered: a caller that needs it delivered awaits `up` on `/net/<module>/<name>`, then
  sends. `connect_timeout` is still handed to the kind's factory; no op waits on it.

- **`ws_client_transport_t` keeps no send buffer, and masks each frame once (#2267).** Its
  `tx_buf_` member, a masked-frame buffer reused across sends, kept its high water for the
  link's life: about 16 KiB stayed drawn after one 16 KiB send. A send now masks its payload
  once, into one frame drawn from the link's `memory.io` source, and returns that frame when it
  is written; a write the socket holds keeps the same frame on the wire instead of masking a
  second copy. `sizeof(ws_client_transport_t)` shrinks by 32 B on a 64-bit host. The trade is
  one block drawn and returned per send. An exhausted source still drops the frame and counts
  it. No signature changes.
- **`webtransport_config_t::defer_rx` is removed; every `webtransport` DIAL link holds inbound
  frames until `start_receiving()`
  ([#2249](https://github.com/avatarsd-llc/libtracer/issues/2249)).** The default (`false`)
  delivered from the constructor on, so a frame the server pushed the instant the session came
  up could be decoded into an empty sink and dropped with no counter moving. The factory
  already passed `true`. **Migration:** drop `.defer_rx = ...` from the config; a directly
  constructed DIAL link installs its receivers and then calls `start_receiving()`. Sending
  needs no arming. The LISTEN constructor is unchanged.

- **A TCP or WS server's broadcast holds no lock across its writes (#2263).**
  `slot_server_t::broadcast` walked the slot table under `peers_m_`, one write per peer, so at
  N peers accept, teardown, name resolution, directed replies and every other broadcast waited
  out N syscalls. The walk now follows a lock-free chain of slots
  (`slot_server_t::session_base_t::next`, 8 B per slot); `peers_m_` guards only names and the
  table's growth, and the poll thread rebuilds its poll set without it. A session leaving
  mid-walk is refused by its closed egress; one admitted mid-walk may take the record. No
  signature changes.

### Removed

- **The RFC-0024 mint mechanism (#2245):** `graph::kFwdOpFlagMintRequest`,
  `deferred_await_t::mint`, the trailing reply `PATH_REF` and its `assemble_reply` parameter,
  `peek_fwd_dst_ref`, `read_path_ref_element`, `peek_trailing_mint` / `trailing_mint_t`, the
  `ref_count` parameter of `peek_fwd_dst_any`, and `wire::emit_path_ref_head`. The library
  emits no `0x14` frame. Retired vectors: `fwd/fwd-mint-request`, `fwd/fwd-mint-reply`,
  `fwd/fwd-reverse-mint`, `fwd/fwd-bound-forward`, `fwd/fwd-bound-forwarded`,
  `path-ref/reverse-len-not-multiple-of-8`, `acl/bound-vs-canonical-allow` and `-deny`.

- **The Arduino packaging stub (`cpp/integrations/arduino/`, #2311).** Its `library.properties` was
  never submitted to the Arduino Library Manager and is no longer version-stamped or CI-checked.
  Arduino users take the PlatformIO package or the ESP-IDF managed component.
- **The RFC-0027 path-label plane is deleted (RFC-0029 slice S3, #2244).** RFC-0029 §1 and
  §5.3 retired it; a node's only address-compression element is now the PAIR. Gone from the
  public headers: `path_label.hpp` (`path_label_t`, `kPathLabel*`, `emit_path_label`,
  `path_label_record`, `path_label_at`) and `path_label_table.hpp` (`path_label_table_t`);
  `path_element_kind_t::LABEL`, `path_element_t::label`, `path_element_census_t::labels` and
  the run splice `emit_path_labelled`; the origin's `path_t::path_label` /
  `cache_path_label` / `clear_path_label` and `path_label_cache_t`; and the resolver's
  terminus mint seam `op_resolver_t::on_path_label` / `path_label_fn_t`. The label tests, the
  `bench_path_label` bench and the RFC-0027 conformance vectors (`path-label/*`,
  `fwd/fwd-label-*`, `acl/label-vs-string-*`) go with it.
- `deferred_await_t::ok_src`: with no terminus label mint it always equalled `src`, so a
  deferred AWAIT stores its reply `src` once.
- **The router's test-only frame observers (#2277):** `fwd_router_t::on_raw` and
  `fwd_router_t::on_inbound`, with their `raw_fn_t` and `inbound_fn_t` types. No production
  adapter used either, and every received frame paid two sink reads for them. `on_reply` stays.
  *Migration:* observe frames at the link instead. A test that wants what a hop put on the wire
  wraps the sending link (the test suite's `send_tap_t` in `cpp/core/tests/send_tap.hpp`), or
  decodes the frame where it injects it, before calling `fwd_router_t::on_frame`.
- **`net::tx_handoff_t` and `libtracer/tx_handoff.hpp` (#2277).** Its last user, the ESP-IDF
  WebSocket client, now runs on `net::egress_t` like every stream link. The `egress-queued` and
  `egress-queued-copy` rows of `bench_lean_value_path` go with it.
  *Migration:* a link that must serialize its writes adapts `net::egress_t` (`libtracer/common/egress.hpp`):
  open the peer once, hand each send its `delivery_lane_t`, and write through the `direct` and
  `write` steps; a frame that meets a write in flight waits in its lane's ring instead of a slot.

### Fixed

- **`fwd_router_t` drops a frame from a removed child (#2302).** After `remove_child`, a FWD
  frame still delivered through the receiver `add_child` installed, or pushed through
  `on_frame` under the removed name, was forwarded (by name with `src` grown by the whole
  mount name as ONE segment, a route no reply resolves) or applied at the terminus. It is now
  dropped at the ingress, uncounted, the way the reply side already treats a removed child. A
  name the registry never held keeps the by-name fallback. New
  `child_registry_t::tombstoned(name)` tells the two apart.
- **A borrowed segment's control block comes from the default value source, not the heap**
  (#2283). `view::borrow`, `borrow_const` and `borrow_device` drew the `segment_t` with
  `new (std::nothrow)` and the borrowed backends returned it with `delete`, so every segment
  release reached the heap through `mem::destroy_dispatch`. The block is now drawn from and
  returned to `mem::value_source()`; a refused draw still yields a null handle. The two
  borrowed backends are one class, `borrowed_backend_t`, whose address space is a member. On
  ESP32-C6 the no-heap gate falls from 1765 references in 580 functions to 914 in 353.
- **`udp_transport_t::dropped_tx` counts a datagram the socket refuses (#2279).** A `sendto` or
  `sendmsg` that failed or sent short (a full socket buffer, `EMSGSIZE`, a shut socket) used
  to lose the frame without counting it, on all three send paths (`send(span)`, `send(iov)`,
  `send_to`). It is now counted in `dropped_tx`, and so in `drop_stats()`. It is not retried:
  the UDP link carries no acks, and the next value supersedes a lost frame.

- **WebSocket: the reassembly cap now counts each fragment's segment, not just its payload.**
  A fragmented message is charged, per fragment, its payload plus the segment it was received
  into and its chain slot, so `max_frame` (and the rx backend's capacity) bounds what the
  message holds while it is assembled, however small its fragments. A fragmented message whose
  payload sits just under the cap can now be refused as malformed; an unfragmented one is
  judged as before. The fragment chain is drawn from the link's `memory.rx` source instead of
  the process heap, and a refusal there sheds the message as `dropped_rx` and keeps the
  connection. A span-only sink materializes a fragmented message from the same source.
  `bus_slot_server_t::deliver_to_peer_rope` takes that source as a third argument.
- **A self-healing link keeps each delivery's lane and value** (#2238). `self_heal_link_t` did
  not override the retained send, `send(head, value, lane)`, so every delivery through it took
  the base lowering: flattened into an iov and handed to the inner link's control lane. All
  vertices then shared one 8-deep FIFO toward the peer (one vertex's flood shed another's
  frames), a SAMPLE vertex queued a backlog instead of keeping only its newest frame, and a
  waiting frame copied its payload. The engine now forwards the delivery to the inner link
  unchanged, so it behaves as the link it wraps. The link seam suite gains a SAMPLE case and a
  per-vertex STREAM case, run over the fake link and over a self-healing link that wraps it.
  The wait for one dial attempt on a `DORMANT` link is unchanged.
- **Each graph seam is installed on its own, and its installer clears it
  ([#2239](https://github.com/avatarsd-llc/libtracer/issues/2239)).** `graph_t::set_hooks` and
  `graph_t::hooks()` are removed. `graph_t::set_hook(&graph_hooks_t::<seam>, {fn, ctx})`
  installs one seam and leaves every other one as it was (a null `fn` clears it);
  `graph_t::hook(&graph_hooks_t::<seam>)` reads one back, and
  `graph_t::clear_hook(&graph_hooks_t::<seam>, owner)` clears a seam only if `owner` is its
  `ctx`. Before, `set_hooks` replaced every seam at once, so an application that installed
  its subject seam after building a router (`g.set_hooks({.subject_lookup = …})`) unplugged
  remote delivery without any report. `~fwd_router_t` now clears `remote_delivery`,
  `wire_target`, `stats_sampler` and `link_name`, and `~transport_vertex_t` clears `link_hold`, each only
  if it is still theirs: a write that reaches a remote edge after its router is destroyed finds
  no sink, where before it called into freed memory. The constructor still takes the whole
  `graph_hooks_t`. This partly reverses RFC-0028 §4.12 D12, which had folded the five
  `configure_*` verbs into the one aggregate verb.
- **`graph_t::set_policy` changes only the members the caller names (#2239).** Every
  `vertex_policy_t` member is now a `std::optional`: an unset member keeps what the vertex
  holds, where before it reset that property to its default. At registration an unset member
  still takes the default, so `register_vertex` behaves as it did. `retention_t::N` named
  without a `depth` keeps the current depth.
- **The returning-form subject resolver is deleted; `subject_lookup` is the one ACL subject
  seam (ADR-0083 Decision 11, #1781 step 3).** `subject_resolver_fn_t`, `subject_token_t` and
  `graph_hooks_t::subject_resolver` are removed, with the adapter that stood in for them and the
  rule that made `subject_lookup` win when both were installed. A gated operation no longer
  allocates a `std::vector` for its subject. The three owning-`std` twins go with it:
  `read_subscribers` returning `std::vector<view_t>` and `drain_unflushed(std::vector&)` (the
  `block_array_t` overloads stay), and `child_factory_t` now takes its child key as a
  `std::span<const std::byte>`, borrowed for the call. `graph.hpp` names no owning `std` type.

- **An unacknowledged delivery is no longer counted as a dropped reply (#2256).** The terminus
  resolver answered "nothing to send" (an empty-`src` WRITE, as every stream delivery is) and
  "the reply could not be assembled" with the same empty rope, so each delivered sample bumped
  `router_stats_t::assemble_dropped` and ran the stack refusal path. A refused reply assembly
  is now `BACKPRESSURE` by value, and only that counts. A refused flatten of the request's own
  `src` is answered `BACKPRESSURE` from the request's bytes and counted the same way, where it
  was a silent `malformed_rx` drop.

### Changed (breaking)

- **`subject_lookup_fn_t` takes the application's `now` (RFC-0037, #2308).** The seam gains a
  last parameter, `std::uint64_t& now_ns`. It arrives holding `tr::graph::kAceNowUnknown`, and
  the hook overwrites it with the application's clock in ns, on the epoch it writes `expires_ns`
  against. ACE expiry is judged against that value, and libtracer reads no clock:
  `graph.cpp`'s `system_clock::now()` is gone. A hook that leaves `now_ns` alone supplies no
  `now`, and every lease then fails closed: a leased ALLOW grants nothing and a leased DENY
  still refuses. Standing grants (`expires_ns == 0`) behave as before. **Migrate** each hook by
  adding the parameter. A deployment that issues leases writes its `now` into it; one that issues
  none can ignore it.
- **`can_link_t::write_raw` is called concurrently (#2262).** `can_transport_t` used to
  hold its TX lock across a whole group, so every `write_raw` on a link was serialized and a
  second sender waited out the first group's driver back-pressure. The lock now covers only
  the slot reservation and the advertise; data slices go out unlocked, on a run of slice ids
  no other group in flight shares. Ordering is per group: each advertise goes out whole,
  each group's slices in index order on its own run, and slices of concurrent sends may
  interleave on the bus. `socketcan_link_t` and `twai_link_t` already serialize internally.
  - **Migration:** an application-supplied `can_link_t` must make `write_raw` safe under
    concurrent calls, for example with a mutex around its driver submission. A link that
    blocks on back-pressure needs no change.
- **A session anchor resolves the exact tenancy that holds it, and `bus_link_t::slot_link` is
  removed (#2234).** An anchor is keyed by slot, and its route used to reach "whoever holds the
  slot now" through `slot_link`, so a frame routed through it while the slot changed hands could
  reach the next session. The arrival also reclaimed its predecessor as generation − 1, which
  names nobody when a slot consumed a generation without an arrival (a connection that never
  upgrades), so that predecessor's edges stayed. The router now keeps one tenancy word per
  session slot on each bus mount: the peer handle of the session that holds the slot's anchor,
  whose exact name `p<slot>~<gen>` the bus spells. It costs 8 B per slot from the link plane's
  source and allocates nothing on arrival or departure once the table covers the slot.
  - The anchor route reads the word and then re-checks that the anchor is still at the
    generation the element named; it resolves the handle (`bus_link_t::peer_link_of`). The
    reverse mint refuses a frame from any session but the one the word names.
  - An arrival reclaims exactly the predecessor the word names. A departure retires the anchor,
    clears the word and drops the cached token only when the word names that session, so a late
    departure leaves a successor's anchor alone, including one still pending authentication.
  - On ESP the handle is per resolution (#1013), so a delivery never reaches a successor. On
    POSIX `slot_server_t::peer_link_of` still answers with a slot-scoped endpoint, so the change
    narrows that window rather than closing it.
  - `bus_link_t::slot_link` has no caller left and is removed, with its `slot_server_t` and
    `httpd_ws_link_t` overrides and `child_registry_t::resolve_peer`'s `lookup` parameter. A
    kind that overrode `slot_link` deletes the override.

- **`transport_vertex_t::settings_of` returns a copy of the record, not a pointer into the
  connection table (#2241).** The table is one sorted block, and a connection created or
  removed on another thread (a peer's `SPEC` arrives on a receive thread) shifted it, so a
  returned pointer could dangle at any time. The record is now copied under the table lock and
  returned as `graph::result_t<conn_settings_t>`, `NOT_FOUND` for an unknown key. Its text keys
  (`addr`, `kind`) still view the connection's own config block, which no table shift moves;
  they stay valid until that connection is removed and a later `graph_t::collect()` frees it.
  - **Migration:** replace `const auto* s = net.settings_of(key)` with
    `const auto s = net.settings_of(key)`, and `s != nullptr` / `s == nullptr` with
    `s.has_value()` / `!s.has_value()`. `s->field` reads unchanged.
- **`fwd_router_t` loses the label plane's API.** `configure_path_labels`, `path_labels`,
  `label_not_found`, `label_resolves`, `adopt_path_label`, `label_send` and
  `fall_back_on_label_refusal` are removed, with the eight per-child label members of the
  router's receive context. A caller that injected a table or adopted a labelled reply drops
  the call: the canonical path it already held is the only spelling.
- **`router_planes_t::label_src` is renamed `link_src`**, and `fwd_router_t::label_source()`
  `link_source()`. The plane feeds the router's long-lived link state (the registry, receive
  contexts, bus token caches and bound-path scratch), which is what the name now says.
- **`:stats.labels.table` is no longer published.** The `labels` seam class answers
  `ERROR{tr::schema::not_found}` like any class a node does not publish (RFC-0010 erratum
  2026-10-22). `:stats.router.drops` and `:stats.link.<child>` are unchanged.
- **A `kind = 0x16`, `len = 4` path element is malformed.** `path_element_at` answers
  `MALFORMED` for it, and a `dst` carrying one is refused `tr::path::invalid`, as v1.md §3
  says of every length but 8. Before, a node with an injected label table resolved it.
- `fwd_dst_kind_t::PATH_LABEL` is renamed `PATH_ESCAPE`: it is the escape-headed `dst` the
  PAIR arm reads. `kPackedEscapeKindLabel` is renamed `kPackedEscapeKindPair`.
- `rebuild_fwd_forward` loses its trailing `reply_label` parameter; a forwarded REPLY's `src`
  grows by nothing.
- `sizeof(path_t)` falls from 15 to 11 pointer widths; the ratchet in `path.hpp` is re-pinned.
- **`can_reassembly_t` reassembles a group into ONE segment, drawn when the advertise admits it
  (#2258).** It drew one segment and one table entry per 8-byte slice and handed up a rope of
  one link per slice: 128 allocations for a 1 KiB classic message, 2048 at 16 KiB. The
  advertise names the group's total length, so the receiver now draws one segment of that
  size from the link's receive backend and copies each slice into place: one allocation and a
  one-link value per message at every size. A total the slice geometry cannot carry, or a
  segment the backend refuses, is refused at admission and counted on `dropped_groups`; a
  slice shorter than its place is refused and counted on `dropped_rx`.
  - **Migration:** `set_expected_count(key, count)` becomes `open_group(key, count, total,
    width, backend)`; `add_slice` takes the slice's bytes as a `std::span<const std::byte>`
    instead of a `view_t`; `assemble(key)` followed by `erase(key)` becomes `take(key)`, which
    returns the owning `view_t` trimmed to the total. A slice for a group that was never
    admitted is refused rather than starting one.
  - `transport_can_config_t::rx_backend` now serves one segment per group rather than one per
    slice, `total + ceil(count / 8)` bytes, and its refusal ticks `dropped_groups` (and each of
    the group's slices `dropped_rx`).
  - Admission is bounded per link by two new `transport_can_config_t` fields with compile-time
    defaults: `max_message` (`config_t::kCanMaxMessageBytes`, 65536) caps one group's total,
    and `rx_inflight_bytes` (`config_t::kCanRxInflightBytes`, 133120) caps the segment bytes
    all open groups hold. A claim over either, or one whose slice count runs past the endpoint
    window, is refused before any draw and counted on `dropped_groups`; no open group is
    evicted. `can_reassembly_t`'s constructor takes the two caps, and `open_group` takes the
    run's `max_count`.
- **The ACL types hold no `std::vector`; a vertex's ACEs draw from the graph's source
  ([#2287](https://github.com/avatarsd-llc/libtracer/issues/2287)).** `ace_t::subject` is a
  `subject_view_t` (a `std::span<const std::byte>` that cannot be built from a temporary
  container), so `ace_t` owns nothing and copies for free. A vertex stores its `:acl` and its
  cached effective merge in the new `ace_table_t`, one block holding the ACEs and copies of
  their subjects. The `std::vector<ace_t>` forms are gone:
  - `parse_acl(node)` returning `result_t<std::vector<ace_t>>` is removed; the
    `parse_acl(node, mem::block_array_t<ace_t>&)` form stays, and its ACEs view `node`'s bytes.
  - `effective_acl_t` takes a source (default `mem::default_root()`); `append_own` and
    `append_ancestor` return `[[nodiscard]] bool` (false: the source refused the table);
    `merged()` returns `std::span<const ace_t>` and `release()` an `ace_table_t`.
  - `vertex_t::set_acl` takes `std::span<const ace_t>` and copies it; `with_acl` and
    `with_aces` hand their callback `std::span<const ace_t>`; `with_effective_aces` takes a
    source, its rebuild is `bool(ace_table_t& merged)` (seeded with the vertex's own ACEs)
    and it returns `std::optional` of the evaluation, empty when the merge was refused. The
    graph's gate answers DENY then.
  - **Migration:** write `{.subject = tr::graph::subject_of("alice")}`, or point the view at
    bytes that outlive the ACE, where you wrote `{.subject = std::vector<std::byte>(...)}`. A
    temporary container is a compile error rather than a dangling view. Replace
    `auto aces = parse_acl(node)` with
    `mem::block_array_t<ace_t> aces(src); auto r = parse_acl(node, aces);`, and copy the ACEs
    into an `ace_table_t` (`table.append(aces)`) to keep them past `node`'s bytes. Check the
    `bool` from `append_own` / `append_ancestor`. Change `const std::vector<ace_t>&` callback
    parameters to `std::span<const ace_t>`. Compare subjects with `std::ranges::equal`.

### Breaking

- **The one-release shims of 0.18.0 and 0.19.0 are removed
  ([#2247](https://github.com/avatarsd-llc/libtracer/issues/2247)).** Their windows, promised in
  #1703 and #1725, closed three releases ago. Removed:
  - the headers `libtracer/reader_guard.hpp` (the `tr::graph::reader_guard` concept and
    `tr::graph::guard_scope_t`) and `libtracer/view_can.hpp` (the `tr::view::can_*` framing
    names);
  - the aliases `tr::graph::mutex_guard_t`, `tr::graph::no_guard_t`, `tr::graph::reader_guard_t`
    and `tr::mem::sync_none_t`;
  - the removal tripwires whose stale spelling now changes nothing: the `#error` on
    `LIBTRACER_NO_ATOMIC` (the refcount binding follows the target) and
    `LIBTRACER_PIN_INSTRUMENT` (counters only), and the `static_assert`s on a fragment that
    still defines `kWeaklyOrdered` or `kSingleWriter` (nothing read them). Those spellings are
    now ignored.

  Three refusals STAY, permanently, because the stale spelling would otherwise build a silently
  different choice: `-DLIBTRACER_ACL_FULL` (it would get the ALLOW-only policy, which refuses
  every DENY entry), `-DLIBTRACER_LKV_SLOT` (a different LKV slot) and a fragment that still
  defines `reader_guard_t` (the host mutex guard in place of the target's). The
  `reclaim_local_t` refusal (0.20.0) stays too.

  **Migration:** include `libtracer/core/guard.hpp` / `libtracer/core/guard_mutex.hpp` and name
  `tr::guard`, `tr::guard_scope_t`, `tr::mutex_guard_t` and `tr::no_guard_t`; name
  `tr::graph::guard_t` for the build's guard; include `libtracer/can_framing.hpp` and name
  `tr::net::can::can_*`. A fragment member is `guard_t`, not `reader_guard_t`.
- **A stream server's peer cap is the injected `max_peers` alone; the window-derived ceiling is
  removed ([#2247](https://github.com/avatarsd-llc/libtracer/issues/2247)).** #1295 clamped
  every tcp/ws server to `liveness_window / 100 ms` (100 peers on the default window), because
  each admitted peer could cost the node one blocking write. Since #2144 those writes never
  wait, so the clamp only refused deployments: a request for 4,096 peers silently got 100.
  `tr::net::max_admissible_peers` and `tr::net::derive_max_peers` are removed. A non-zero
  `max_peers` is enforced as given (a newcomer past it is refused, no admitted peer is
  evicted); `0` takes the new `tr::net::kDefaultMaxPeers` (100), whatever the window. The WS
  `101`, the one blocking write left, keeps its bound of `window / max_peers`, floored at
  100 ms. **Migration:** a deployment that widened `liveness_window` only to admit more peers
  sets `max_peers` instead. The other direction changes too: a short window with `max_peers`
  left at `0` (1 s gave 10 peers) now admits 100, and a non-zero cap above the old ceiling is
  admitted in full, each session with its own RAM. A deployment that relied on a short window
  to keep its peer count low sets `max_peers`.
- **`tcp_config_t::defer_recv` and `ws_client_config_t::defer_recv` are removed; every tcp and
  ws DIAL link defers its receive start
  ([#2247](https://github.com/avatarsd-llc/libtracer/issues/2247)).** The default (`false`)
  spawned the receive thread in the constructor, so a frame the peer pushed on connect could be
  decoded into an empty sink and dropped with no counter moving. Every production factory
  already passed `true`. **Migration:** drop `.defer_recv = ...` from the config; a directly
  constructed DIAL link installs its receivers and then calls `start_receiving()`, as
  `transport_vertex_t` and the self-heal engine already do. A link that is never armed never
  receives. LISTEN links are unchanged.

### Upgrading

- `auto h = g.hooks(); h.remote_delivery = {fn, ctx}; g.set_hooks(h);` becomes
  `g.set_hook(&tr::graph::graph_hooks_t::remote_delivery, {fn, ctx});`, one call per seam.
  Clear a seam with `g.set_hook(&graph_hooks_t::<seam>, {})`, or, from the destructor of the
  object that installed it, with `g.clear_hook(&graph_hooks_t::<seam>, this)`. Read one with
  `g.hook(&graph_hooks_t::<seam>)`.
- A `set_policy` call that relied on an unnamed member resetting it must now name that
  member's default: `.ring_source = nullptr`, `.ring_reliable = false`, `.depth = 1`,
  `.share_hint = share_hint_t::DEFAULT`, `.delivery_mode = delivery_mode_t::IF_NEWER`.
- `.app_fields = {}` is now the unset optional, which keeps the table. Uninstall a table with
  `.app_fields = tr::graph::app_fields_decl_t{}`. A braced field list is spelled
  `.app_fields = app_fields_decl_t{app_field_t{…}}` in a designated initializer; a vector, a
  borrowed table or a static array converts as before.
- A subject resolver must return the token through the out buffer: `std::expected<subject_token_t,
  err_t> f(void* ctx, std::string_view caller)` becomes `std::expected<void, err_t> f(void* ctx,
  std::string_view caller, tr::mem::bytes_t& out)`, which appends the token to `out` (answer
  `ACCESS_DENIED` if the append is refused) and is installed as `graph_hooks_t::subject_lookup`.
- `g.read_subscribers(v)` becomes `g.read_subscribers(v, out)` and `g.drain_unflushed(v, vec)`
  becomes `g.drain_unflushed(v, out)`, with `out` a `tr::mem::block_array_t` over a source of
  your choice. A child factory takes `std::span<const std::byte> child_key` and copies the key
  if it keeps it.

### Performance

- **Rope forwarding changes cost by link count (#2264, #2329).** Against 0.21.0 (indicative,
  measured across two bench sessions, every payload from 64 B to 16 KiB): a 1-link rope forward
  is about 10% faster, a terminus reply is 3–5% faster, and a 2- to 8-link rope forward is 2–8%
  slower. Restoring the multi-link cost without slowing small forwards is planned for 0.23.0.
- **Zero-heap costs nothing on the throughput and latency grid (#2288, #2022).** The grid is
  unchanged from 64 B to 64 KiB. A draw through the allocation seam's size classes costs 1–4 ns
  more than the platform heap did. On ESP32-C6 the thread stacks move from the heap into a static
  region, so `.bss` grows by about 51 KiB and the heap use it replaces is gone. The no-heap check
  counts 0 references on esp32c6 and cortex-m0.

### Known limitation

- **On ESP-IDF, a `std::mutex`'s first lock still allocates (#2454).** The FreeRTOS mutex
  behind it is created lazily, from the IDF heap, on first lock. `tools/check_no_heap.py` does
  not see this allocation, because it happens inside the IDF's own code and not in
  `libtracer.a`. Tracked in #2454 for v0.23.0.

## [0.21.0] — 2026-10-22

### Fixed

- **A reused session slot gets a fresh name, so a forwarded subscription made by the previous
  session is reaped.** A `slot_server_t` session (the tcp and ws listeners) was named
  `p<slot>`, a pure function of the slot's position, so a session landing in a reused slot
  answered to its predecessor's name. A node that had stored a return route ending in that name
  kept delivering along it to the new session, and its edge was never reaped. The name now
  carries the tenancy generation the slot's handle already held: `p<slot>~<gen>` (for example
  `p0~1`). A delivery along a route made for an earlier session names no live peer, is refused,
  and the existing refused-route reclaim removes the far node's edge.
  - `bus_link_t::peer_name` and `transport_t::peer_subject` answer the new spelling, and
    `bus_link_t::peer_link` resolves only the exact current name: a name with a departed
    session's generation, or with none, resolves nothing.
  - New `bus_link_t::slot_link(slot)`: the endpoint of whichever session holds a slot. A
    session anchor egresses through it; the default forwards to `peer_link`, which is right for
    every kind whose names carry no generation (`n<node>` on CAN, unchanged).
  - New `tr::net::kTenancySeparator` (`~`) and `tr::net::session_slot_of(name)` in `pair.hpp`.
    Session anchors are keyed by `session_slot_of`, so one slot still keeps one anchor however
    many sessions pass through it (ADR-0044 amendment); `fwd_router_t::session_anchor_id`
    applies it.
  - `child_registry_t::resolve_peer` takes the bus lookup to use, defaulting to `peer_link`.
  - An arrival in a reused slot also evicts the edges, labels and pending awaits still filed
    under the predecessor's name (`p<slot>~<gen-1>`) when that session's departure never
    reached the router (#1609). A departure that is reported only after a successor claimed
    the slot no longer retires the successor's anchor.
  - **Behaviour change:** the name is visible wherever a peer name is, in `:children[]`,
    `enumerate_peers` output, return routes and ACL subjects. An application that spelled a
    session's name by hand as `p<slot>` must take it from `enumerate_peers` or `peer_name`
    instead, and a client matching the old shape must accept `p<slot>~<gen>`.

### Changed (breaking)

- **Two ACL rights, and `:` fields are gated by their vertex (RFC-0036,
  [#2091](https://github.com/avatarsd-llc/libtracer/issues/2091)).** `acl_right_t` keeps
  `READ` (`0x01`) and `WRITE` (`0x02`); `SUBSCRIBE`, `CREATE`, `DELETE`, `READ_ACL`,
  `WRITE_ACL` and `WRITE_OWNER` are removed, and new `kAceRights` names the two-bit set.
  Installing an ACE whose mask sets any other bit is refused with `TYPE_MISMATCH`. A `:` field
  now answers its vertex's effective ACL: READ for reads, WRITE for writes. Subscribing needs
  READ on the producer; creating through `:children[]`, the creation hook and the creator
  endpoint needs WRITE, for both the create and the remove payload. `v:acl` is written by the
  owner (the empty caller) only, with or without a subject resolver. `v:subscribers[N]` is
  its holder's: a non-owner needs READ and must hold slot N, judged by the resolver's token when
  one is installed and by the stored caller bytes when none is; a slot nobody holds, cleared or
  past the end, is the owner's. The replace or clear lands only on the edge the check saw: a
  slot cleared and reused in between answers `PERMISSION_DENIED` to a replace and is left as
  it is by a clear. `vertex_t::edge_holder` now returns that edge's `remote_ptr_t`, and
  `replace_edge` takes it as `expect` and `clear_edge` as an optional one (a new
  `edge_replace_t::EDGE_CHANGED` outcome).
- **`payload_right_t` and every `rights` parameter are removed.** `register_vertex`,
  `try_register_vertex`, `register_vertex_key` and `register_vertex_key_span` lose the
  argument (RFC-0014 Amendment 2's payload-right table is retired); the Amendment 3 `:schema`
  catalog argument stays.
- **A link cannot exist without its connection vertex
  ([#1940](https://github.com/avatarsd-llc/libtracer/issues/1940), stage 2 of spec
  [#1938](https://github.com/avatarsd-llc/libtracer/issues/1938)).** `fwd_router_t::add_child`
  now refuses, by value and with nothing registered, a mount whose connection vertex (the vertex
  keyed by the mount name) is not registered in the router's graph, so "no connection vertex"
  always means "no route". The new `fwd_router_t::attach_link` registers a plain `STORED_VALUE`
  vertex at the mount name (or uses the one already there, for example one that carries an
  `:acl`) and then calls `add_child`; a refused `add_child` retires the vertex it registered.
  Every test, bench and example that wired a link by hand now uses it.
  `transport_vertex_t::make_connection` already registered its vertex first and is unchanged.
  What callers can observe:
  - A hand-wired `add_child` with no vertex now returns `false`. Call `attach_link`, or register
    the vertex first.
  - `child_registry_t::add` takes a third argument, the resolver asked once for the mount's
    connection-vertex slot (`std::optional<std::uint32_t>(std::span<const std::byte>)`); a
    `nullopt` refuses the registration. It also refuses a name with no packed spelling (an
    over-long segment), which keys no vertex; `add_child` used to accept such a name.
  - `child_registry_t::kNoConnSlot` is deleted, and `child_registry_t::child_t::conn_slot` is a
    plain `std::uint32_t`, written once before the entry is published. The late-registered
    vertex case of the #1939 entry below no longer exists.
  - A mount whose connection vertex has already saturated its generation (2^32 retirements)
    is refused, because the slot lookup `add_child` uses refuses a saturated vertex. A vertex
    that saturates after the link is attached keeps its door and keeps forwarding by NAME
    (RFC-0029 §4.2); only the PAIR mint is refused for it. The two cases differ on purpose: an
    index-only lookup to make them agree would add an accessor and branches for a case that
    takes 2^32 retirements to reach.
- **The router keeps only the binding to a link
  ([#1941](https://github.com/avatarsd-llc/libtracer/issues/1941), stage 3 of spec
  [#1938](https://github.com/avatarsd-llc/libtracer/issues/1938)).** `fwd_router_t`'s per-link
  receive context no longer copies the link pointer or its bus facet: a frame asks its bus facet
  and its writer's subject of the link it arrived in, reached through the registry slot's
  binding. The registration's decode source and catalog kind stay on that context, so
  `transport_t` gains nothing and a link no router registers (a bus peer's endpoint) pays
  nothing. The context shrinks by 16 B. `add_child`'s signature and behaviour are unchanged.
  - A registry tombstone is now a bit in the slot's egress word
    (`child_registry_t::kRetiredBit`) rather than a null pointer. Every public reader is
    unchanged: `child_t::egress()`, `link()` and `live()` answer a tombstoned slot exactly as
    before. The router alone reads the kept pointer, for a frame its receiver was handed.
  - A deferred AWAIT's reply gathers through the waiter's own block source rather than its
    link's, so a reply that fires after its link was removed reads nothing through the link.
- **BREAKING: a remote subscriber edge names its link by pair, not by name
  ([#1941](https://github.com/avatarsd-llc/libtracer/issues/1941), the link-identity half of
  [#1622](https://github.com/avatarsd-llc/libtracer/issues/1622)).** The new
  `graph::link_pair_t` holds the link's connection-vertex slot and, on a bus, the peer's
  handle; `same_link` compares two of them. The pair replaces the stored name, so
  `subscriber_remote_t` shrinks from 120 B to 104 B per edge. A delivery finds its link from
  the pair, so the registry's name scan is gone from every remote delivery, and on a
  `slot_server_t` bus the peer-table name scan is gone too. A delivery still walks the
  registry's published slots by connection slot (one integer compare each, bounded by the
  router's child count). A bus that does not override `peer_link_of`, the CAN bus among them,
  still formats the peer's name and scans by it. The session-admission seam (#1841) and the `:subscribers[N]` departure
  (#2135) still key by name: the name is asked of the link object when an edge leaves, off the
  delivery path. Source changes:
  - `remote_delivery_t::link`, `subscriber_remote_t::link` and `edge_view_t::link()` are a
    `link_pair_t`, not a string.
  - `graph_t::subscribe_wire` takes the pair after the link token. A remote subscribe
    without a valid pair is refused `INVALID_PATH`, and so is any remote subscribe a resolver
    admits without an `on_link_id` supplier.
  - `graph_t::write` takes the writer's link pair after its session name. A
    `:subscribers[N]` write without one stores no session, and its departure finds the edge by
    the caller, as for a write no link carried.
  - `link_id_fn_t` returns a `carried_link_t` (the token and the pair);
    `link_hold_fn_t` takes a `link_pair_t`. `graph_hooks_t` gains `link_name`, the seam the
    session seam names an edge's session through; `fwd_router_t` installs it, and a build
    without `config_t::kSessionAdmission` stores nothing for it. `fwd_router_t::link_name_of`
    answers this node's name for a pair.
  - `graph_t::evict_link_edges` and `evict_route_edges` take the pair after the name. The
    name still keys the eviction index and matches field-write edges that stored no pair; the
    pair matches every other edge. `fwd_router_t::link_down(name)` evicts the edges of the
    registered child of that name only: given a bus peer's name it no longer evicts that
    peer's edges, which leave through the bus's peer-down seam.
  - A remote SUBSCRIBE handed to the public `fwd_router_t::on_frame(name)` door under a bus
    peer's name is refused `INVALID_PATH`: that door resolves registered children, not peers.
  - Every field write over a link now interns that link's token, as a subscribe does,
    including `:settings` and `:acl` writes. A peer that only ever writes such a field holds
    one link-index slot (and, on a bus, one token-cache entry) until it departs; the
    departure releases both.
  - An embedder that installs `session_admission` without a router must also install
    `link_name`. Without it, ADMIT charges the admitting link's name and RELEASE the edge's
    caller.
  - `wire_target_split_t` gains `pair`.
  - `bus_link_t` gains `peer_link_of(peer_handle_t)`, which resolves a peer by its handle.
    The default formats the peer's name and calls `peer_link`; `slot_server_t` overrides it
    with a direct slot lookup.
  - `child_registry_t::resolve_peer` gains a by-handle overload. `by_name` and `erase` resolve
    through `entry_by_name`; a name has one live slot, so neither changes behaviour.

#### Upgrading

Rewrite each ACE the application installs:

| Old right | New |
| ---- | ---- |
| SUBSCRIBE | READ. Subscribing needs READ on the producer |
| CREATE | WRITE on the parent, or on the creator endpoint |
| READ_ACL | READ |
| WRITE_ACL | drop it. Administer through an owner-app vertex |
| DELETE, WRITE_OWNER | drop them. Neither gated anything |

Then check three things:

1. **Who clears subscriptions.** A remote tool that cleared or retargeted other parties'
   subscriptions with WRITE is now refused. Move that function into an owner-app vertex.
2. **The 0.18.1 connection-vertex layout** becomes: an inheritable READ on `/net`; READ and
   WRITE on each connection vertex, written once the connection exists; and no WRITE on
   `/net/<module>/conn`, which is what stops a remote peer from opening connections. Under the
   ALLOW-only profile WRITE stays off `/net` and `/net/<module>`. `mount_hop_acl_test` pins the
   layout.
3. **Remote formation.** An orchestrator that was granted WRITE_ACL now needs WRITE where it
   creates and binds, READ where it subscribes, and an owner-app vertex for any ACL it has to
   set.

## [0.20.0] — 2026-10-20

### Added

- **`config_t::kDefaultShareHint`, the build-wide copy-or-share default
  ([#2226](https://github.com/avatarsd-llc/libtracer/issues/2226)).** A vertex that declares
  no `vertex_policy_t::share_hint`, or declares `DEFAULT`, now answers the build's
  `kDefaultShareHint`, read back by `graph_t::share_hint(v)`. It defaults to
  `share_hint_t::DEFAULT` (follow the block source), so a build that does not bind it
  compiles to the same code. Binding `COPY` restores copy-by-default: every vertex copies
  unless it declares `SHARE`. `share_hint_t` moves from `app_fields.hpp` to `config.hpp`, which
  every header that named it already includes. The ESP-IDF component exposes it as the
  `LIBTRACER_DEFAULT_SHARE_HINT` Kconfig choice.
- **The Noise link: one request and its reply over a Noise session, on a host
  ([#2073](https://github.com/avatarsd-llc/libtracer/issues/2073)).** The link half of the
  RFC-0033 binding (reference/23), in the new header `transport_noise.hpp`.
  - `tr::net::noise_link_t<B, Host, Carrier>` is a `transport_t` whose frames travel inside a
    `Noise_NNpsk0_25519_ChaChaPoly_SHA256` session over a datagram carrier it owns
    (`udp_transport_t` on a host). DIAL initiates and LISTEN answers. `Host` is a compile-time
    policy (`noise::link_host`): the key store that resolves the PSK reference
    (`noise_config_t::psk_ref`), the random source of the ephemeral keys, and the initiator
    counter. The library holds no key, no entropy and no clock of its own.
  - A send with no session fails at once (`dropped_tx`) and, on DIAL, starts a handshake;
    `dial()` demands without a frame. An empty frame is refused at send (`dropped_tx`), since an
    empty plaintext is the protocol's own message. The request sent once `poll` reports a session is the
    confirmation, and the reply is the acknowledgement: two round trips, `UP` only after the
    reply. `poll(now)` runs the retry, attempt and pending deadlines on the application's clock
    and returns the next one (`noise_poll_t`); a deadline of 0 is never due.
  - A wrong PSK is refused at the tag check and counted, and nothing is sent back. All session
    state is one block from the link's `memory.state`, drawn when the link is built, so nothing
    is allocated before the PSK is proven; each send seals into one block from `memory.io`.
  - The ten `noise_*` nouns of reference/23 §11 are readable as `:stats.link.<child>`, through
    the new virtual `transport_t::kind_stats`. `graph::stats_block_t::kMaxMembers` is 16 (was
    12) to hold them.
  - `udp_transport_t` gains `send_to(address, iov)`, `inbound_source()` and `peer_address()`, so
    an owner decides where each datagram goes. `noise::transport_cipher_t::clear()` drops a
    discarded session's keys.
  - Not yet: rekey, `rekey_after` / `reject_after` and the generation rule
    ([#2074](https://github.com/avatarsd-llc/libtracer/issues/2074)), persisted counter and mark
    ([#2075](https://github.com/avatarsd-llc/libtracer/issues/2075)), ESP-IDF
    ([#2076](https://github.com/avatarsd-llc/libtracer/issues/2076)). This build keeps no
    previous session (optional, reference/23 §6).
  - `bench_noise_link`'s `noise` arm is on with `-DLIBTRACER_BENCH_NOISE_LINK=ON` and a backend.

- **A packed sample block for stream batches, RFC-0025 Amendment 5
  ([#2219](https://github.com/avatarsd-llc/libtracer/issues/2219)).** `batch.hpp` gains
  `wire::encode_packed_batch` (a packed batch written into the caller's span; `0` when the
  shape is refused), `wire::read_packed_batch` (the batch read back as a view, `count = n`,
  or nothing for a malformed length or offset count), `wire::store_packed_batch_head` (the
  head alone, for a caller that ropes its own block on behind it) and the size functions
  `wire::packed_block_child_bytes` / `wire::packed_batch_wire_bytes`. `wire::batch_view_t`
  gains `width`, `block` and `sample(i)`; a framed batch leaves them empty. None of it
  allocates.

- **`handlers_t::deliver_written` / `value_handlers_t::deliver_written`
  ([#2208](https://github.com/avatarsd-llc/libtracer/issues/2208), RFC-0008 Amendment 3).** A
  `HANDLER` registered with `deliver_written = false` does not deliver a write its local owner
  did not make (a peer write, or a `FWD{WRITE}` arriving at it as terminus) to its own or its
  ancestors' subscribers; `on_write` still runs and the writer is still acknowledged. Owner
  writes deliver as before. The vertex's `:schema` protocol part reports the flag read-only as
  `NAME "deliver_written" VALUE <u8 0>`. Default `true`: no behaviour change.
  `sizeof(value_handlers_t)` and `sizeof(handlers_t)` grow by 8 B on the host.

- **`ws_client_transport_t::send(std::span<const std::span<const std::byte>>)`
  ([#2145](https://github.com/avatarsd-llc/libtracer/issues/2145)).** The WebSocket dialer
  overrides the gathered send: the spans go out as one masked BINARY message, gathered and
  masked in one pass, instead of the base class flattening them into a temporary first.

- **A CAN link's learned-binding table is bounded by `config_t::kCanLearnedBindings`, and an
  advertise binds only its carrier's own slots
  ([#2203](https://github.com/avatarsd-llc/libtracer/issues/2203)).** A new binding past the
  cap binds nothing and is counted on the new `can_transport_t::dropped_binding_cap()`; no
  binding is evicted, and a re-issue that retires or rewrites its own slot is never refused.
  The default, 32,760 bindings (eight senders' whole endpoint windows, about 2.7 MB at most on a
  64-bit host), is lowered by a narrow build in its override fragment. An advertise whose id names
  another node or another protocol version than the control frame that carried it binds nothing
  and is counted on `dropped_rx()`.
- **An application-driven liveness check closes frozen peers
  ([#2198](https://github.com/avatarsd-llc/libtracer/issues/2198)).** New virtual
  `transport_t::close_frozen_peers(now, deadline)`: the application passes `now` from its own
  clock and the oldest progress it accepts, and the link closes every peer that owed bytes and
  moved none since then, the way a remote hangup closes it. A peer owes TX while a frame waits
  on its wire, and RX (servers) while it has begun a frame or its opening handshake and not
  finished it; an idle peer is never closed. libtracer reads no clock and runs no timer, and a
  link whose application never calls it behaves as before. Implemented by
  `tcp_transport_t`, `ws_client_transport_t`, `tcp_server_transport_t`,
  `ws_server_transport_t` and `self_heal_link_t` (which forwards to its current socket); the
  default returns 0, which is what the in-process, UDP and CAN links keep. Each close is
  counted by the new `frozen_closed()` accessor on the four stream links. Also new:
  `tr::net::judge_frozen` (the per-peer rule), `egress_t::condemn_held` and
  `frame_ingress_t::mid_frame()`.

- **`size_class_ladder_t::ceiling(bytes)` and `default_config_t::size_classes_t`
  ([#2143](https://github.com/avatarsd-llc/libtracer/issues/2143)).** The class a request of
  `bytes` lands in, computed from the ladder's parameters by arithmetic, with no table (the
  smallest row no smaller than `bytes`, or `bytes` itself above the last row), and the ladder
  type the default `kSizeClasses` is built from. `tr::mem::class_ceiling` uses it on the host
  slab build with the default table.

- **`config_t::kCrc32cSlices` picks the portable CRC-32C fold's tables
  ([#2116](https://github.com/avatarsd-llc/libtracer/issues/2116)).** 8, the default on every
  target, is slice-by-8 (8 KiB of `.rodata`); 1 is the byte-at-a-time loop over the 1 KiB base
  table, 7,168 B less flash and roughly 3–6x slower on the portable path. A NARROW node binds
  `static constexpr std::size_t kCrc32cSlices = 1;` in its `config_override.hpp`, as the
  Cortex-M0 footprint sentinel does. Every value gives the same CRC; a CPU with a CRC
  instruction reads neither.
- **`graph_t::reclaim_refusals()`
  ([#2117](https://github.com/avatarsd-llc/libtracer/issues/2117)).**
  Three per-graph counters, one per refusal on a reclaim path, each of which also answers its
  caller `BACKPRESSURE`: `release_refused` (an unsubscribe's release hook found no slot),
  `park_refused` (`park_release` or `reserve_park` could not grow the park) and
  `retire_refused` (a `retire` had no room for its key or its seam).
- **`graph_t::reserve_park()`, `unreserve_park()`, `park_reserved()`, `make_parked<T>()` and
  `drop_parked()` ([#2117](https://github.com/avatarsd-llc/libtracer/issues/2117)).** An owner
  reserves a context's park entry when it creates the context, while a refusal still changes
  nothing (`make_parked` makes the context in the table source and reserves its entry, both or
  neither), and parks it later with `park_reserved`, which cannot be refused. `transport_vertex_t` now
  reserves one for each connection and each creator endpoint, so a link teardown is never
  refused its park. Before, a refused `park_release` there kept the shut-down link for the
  graph's lifetime and counted it nowhere. A connection or a module declaration whose park
  entry cannot be reserved is refused `BACKPRESSURE`, with nothing created.
- **The WebSocket server receives each frame into a segment of its exact length
  ([#2140](https://github.com/avatarsd-llc/libtracer/issues/2140)).** A new header-only
  `frame_ingress_t` (`libtracer/common/frame_ingress.hpp`) reads between frames into a 14-byte header
  slot and a stack scratch of `kIngressReadAheadBytes` (1,152 B): every frame
  whole in it is copied into a segment drawn at its exact length from the link's `memory.rx`,
  and the rest moves into the slot or a freshly drawn segment before the read returns, so a
  lone small frame costs one read and the scratch holds nothing between reads. A body in
  progress is received straight into its segment, with the slot taking the next header in the
  same `recvmsg`. Per-peer RAM is unchanged, an idle peer holds no more after a large message
  than before it (it held its largest frame before), and an oversize length still closes the
  link before anything is drawn. `ws::decode_header`, `ws::header_t` and
  `ws::kMaxClientFrameHeader` expose the header rules the decoder applies.

- **`libtracer/common/egress.hpp`: the one egress module for stream links
  ([#2144](https://github.com/avatarsd-llc/libtracer/issues/2144)).** `egress_frame_t` (a
  refcounted frame: copied head bytes plus a kept value), `egress_peer_t` (24 B per peer on a
  64-bit host), `egress_t` (`send`, `flush`, `close`, `open`), `egress_step_t`,
  `egress_result_t`, and `graph::delivery_lane_t` (a lane's key, depth and arm). A peer holds
  a ring only for a vertex with frames waiting; the ring comes from the link's own source and
  goes back when it drains. A sender that finds the peer idle writes its own record directly,
  and one that finds a write in flight leaves a reference and returns. No timer, no clock read.

- **The TCP server, the TCP client and the WebSocket client receive on `frame_ingress_t` too
  ([#2141](https://github.com/avatarsd-llc/libtracer/issues/2141)).** A body larger than one
  read lands straight in its segment, so a 4 KiB or 16 KiB TCP frame costs 4 syscalls instead
  of 5 or 11 and copies at most the 1,152 B read-ahead, not the whole frame; a TCP server peer
  holds 290 B instead of 306 B. The TCP client (dial and one-peer LISTEN) reads with no
  read-ahead, header then body. The WebSocket client drops its growable stream buffer and so
  the self-healing link over it holds nothing between frames. A frame the receive source
  refuses is now skipped whole: before, a refused body larger than the read scratch on the
  WebSocket server could be read into the next header slot.
  `ws_server_transport_t::kReadAheadBytes` is replaced by the namespace-level
  `kIngressReadAheadBytes`, the default read-ahead of `frame_ingress_t`.

- **A borrowed-span UDP link can receive on its thread's stack and hold nothing at rest
  ([#2142](https://github.com/avatarsd-llc/libtracer/issues/2142)).** A UDP link with no rope
  receiver used to keep a `max_frame + 1` scratch drawn from its `memory.state`. A build that
  binds the new `config_t::kUdpStackScratchBytes` receives each datagram into a stack array of
  that size instead, still one `recvfrom` per datagram and no copy, whenever the link's cap
  fits it. It defaults to `0`, so a packaging that does not opt in (ESP-IDF, PlatformIO,
  Arduino, ESPHome) keeps the held segment and never puts the scratch on a task stack; this
  tree's host test and bench presets bind 16384. Without the stack path, an owning link and a
  borrowed one whose cap is above the bound hold one `max_frame + 1` segment from `memory.rx`,
  sized to `max_frame` ([#2132](https://github.com/avatarsd-llc/libtracer/issues/2132)).
  `udp_transport_t` no longer reads `memory.state`. At the default `max_frame`, a borrowed-span
  link with the stack path holds 216 B at rest instead of 1,768 B.
  - A nonzero `udp_config_t::recv_stack` below the new `udp_transport_t::kMinRecvStack` is
    refused at construction: `ok()` is false and `recv_stack_refused()` is true. It is never
    clamped. `kMinRecvStack` is the scratch plus `kRecvStackHeadroom` (8 KiB, or 64 KiB in an
    ASan, TSan or MSan build); in a build with no stack scratch it is `0`.
  - An oversize datagram is still refused whole and counted in `malformed_rx`.

- **`subscription_selector_t`: a vertex that switches among named options of subscription refs
  ([#2024](https://github.com/avatarsd-llc/libtracer/issues/2024)).** A header-only adapter
  beside the core (`libtracer/core/subscription_selector.hpp`): a build that does not include it
  carries none of it. The owner lists existing subscriptions under named options with `add`,
  drops one with `remove`, and switches with `select`, or with a write of `NAME <option>` to the
  instance's `:settings.app.active` field (an empty `STATUS` selects none);
  `:settings.app.options` reads back every option and ref as RFC-0034 spells it. A switch
  suspends the refs only the old option lists, then resumes the ones only the new option lists,
  through `graph_t::set_suspended`: no unsubscribe or re-subscribe, no frame, no draw, and no
  double delivery among the refs it lists. The selector owns the suspend bit of those refs and
  does not watch it: a peer's (re)subscribe is admitted delivering and delivers until the owner
  lists it and switches (a remote "admit suspended" is #2019's). A switch is never partly
  applied: a toggle answers only success or `NOT_FOUND` (#1622). A ref whose subscription is
  gone is listed `inert` and skipped until the owner removes it or adds the same address again,
  which re-reads it. Operations that meet on one instance never wait: the later one answers
  `BACKPRESSURE` and changes nothing. The selector never creates or deletes a subscription,
  persists nothing and copies no option name (names are borrowed; a temporary owning string
  does not compile, and a slot past 65,535 is refused with `INVALID_PATH`). A read of `active`
  never refuses. Its tables are
  fixed arrays sized by the template: `<8, 4>` by default, 176 B on LP64 and 100 B on ILP32; `<64, 16>` is
  1,064 B and 680 B. An `options` read renders at most `kRefs × kOptions` ref records, each with
  a key of up to 1 KiB, staged at about twice that on the graph's table source. An instance is
  created through a creation hook with `attach(child_key)`.
- **`graph_t::subscription_at` / `subscription_address` / `key_of`: a subscription by its wire
  address ([#2024](https://github.com/avatarsd-llc/libtracer/issues/2024)).** `subscription_at`
  pairs a producer handle with a `:subscribers[N]` slot into a `subscription_t`, however the
  edge was admitted (target-form, field write, a peer's subscribe), so `set_suspended` and a
  selector reach it; a slot holding no edge answers `NOT_FOUND` to every operation on it.
  `subscription_address` reads a handle back as a `subscription_address_t` (producer, slot),
  and `key_of` renders a vertex's canonical PATH key. None takes a lock or draws from the heap
  (`key_of` draws the key from the caller's own source); the slot-reuse caveat of
  `set_suspended` (#1932) applies.
- **`default_config_t::kSingleCore`: a single-hart build's frame bracket has no hardware fence
  ([#2126](https://github.com/avatarsd-llc/libtracer/issues/2126)).** A correctness fact, not a
  tuning knob, and false by default. Bound `true`, the QSBR fence flavour is `COMPILER`: the
  bracket's entry and exit are relaxed stores with a compiler barrier, and the reclaim side's
  fence is a compiler barrier too (ADR-0080 Amendment 1 §2; the single-hart argument is in
  `qsbr.hpp`). It wins over `kQsbrAsymmetricFence`. On the ESP32-C6 (`full_node`, `-Os`, IDF
  v6.0) the outermost bracket goes from 3 fences to 0 (entry `fence rw,rw` + `fence rw,w`, exit
  `fence rw,w`), and `.flash.text` shrinks by 32 B. Host builds are unchanged: the default,
  `reclaim_qsbr` and `kQsbrAsymmetricFence` builds of `graph.cpp` and `transport_vertex.cpp`
  disassemble identically. The edge pin's announce, validation, clear and scan follow it too
  ([#2122](https://github.com/avatarsd-llc/libtracer/issues/2122)): on the ESP32-C6
  `snapshot_edges` goes from 9 fences to 2, and `.flash.text` shrinks by a further 36 B.
  Binding it on a build that runs on more than one core is a
  use-after-free. The ESP-IDF component derives it from `CONFIG_FREERTOS_UNICORE`.
  Override fragment: `static constexpr bool kSingleCore = true;`
- **`default_config_t::kQsbrAsymmetricFence`: an opt-in frame bracket entry with no fence on a
  Linux host ([#2100](https://github.com/avatarsd-llc/libtracer/pull/2100)).** Off by default:
  every target keeps the fenced entry (a release store, then a `seq_cst` fence). Bound `true`
  where the process can register for `membarrier(2)`, the entry is the release store alone (a
  plain `mov` on x86) and the reclaim side issues
  `membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED)` before a scan that would conclude, so the
  barrier is paid once per freeing reclaim pass instead of once per frame. Drain passes then run
  single-flight: a drainer that finds another one fencing skips its pass, which only defers a
  free. The opt-in suits a read-mostly host node; under hooked-unsubscribe or link-removal churn
  every `membarrier` interrupts the running threads and costs far more than it saves. A Linux
  process whose registration is refused keeps the fenced entry; ESP-IDF, Cortex-M0 and non-Linux
  hosts compile the fenced entry whatever the knob says. The ordering argument is in `qsbr.hpp`.
  Override fragment: `static constexpr bool kQsbrAsymmetricFence = true;`

### Changed

- **A WebSocket client frame is gathered and masked in one pass
  ([#2145](https://github.com/avatarsd-llc/libtracer/issues/2145)).** The retained send and the
  gathered send write each payload byte once, straight from the caller's head spans and the
  value's links into the frame, masking as they copy (`ws::detail::mask_copy`); the flatten
  copy into the link's egress store is gone. `ws::try_encode_client_frame` and
  `ws::detail::put_client_frame` take the payload as a span of spans; the single-span forms
  remain. A retained record with more links than the inline gather holds falls back to the
  base class's flatten.
- **A send to an idle peer takes no mutex
  ([#2145](https://github.com/avatarsd-llc/libtracer/issues/2145)).** `egress_t::send` claims
  the writer role first and reads "nothing waits" from an atomic, so a dialer or server send
  that finds its peer idle takes no mutex at all, and one that has to queue takes the queue
  mutex once (it took three before). `egress_peer_t` keeps its size (24 B).

- **`delivery_lane_t::key` is documented as aligned to at least 4 bytes
  ([#2195](https://github.com/avatarsd-llc/libtracer/issues/2195)).** A link may keep a tag in
  its two low bits; the ESP-IDF WebSocket server link keeps its per-lane policy there. The
  graph static-asserts the alignment of the subscriber edge it hands as the key.
- **The QSBR participant count follows the config a build binds, and the retired table is
  linked only under `reclaim_qsbr_t` ([#2111](https://github.com/avatarsd-llc/libtracer/issues/2111)).**
  A fragment that sets `kEdgePinSlots` and does not declare `kQsbrParticipants` now gets
  `kEdgePinSlots` participants. Before, it inherited `default_config_t`'s 32, because the
  default's initializer could not see the derived value. The new
  `tr::graph::qsbr_participants_v<C>` makes the choice; a fragment that wants another count
  declares `kQsbrParticipants` as before. The ESP-IDF component (8 pin slots) therefore drops to
  8 participants. A host fragment that lowered `kEdgePinSlots` now gets fewer participants too.
  If more threads than that dispatch or receive frames at once, the ones without a cell block
  reclamation: frees are deferred, and once the retired table fills, each further release is
  refused and counted in `graph_t::reclaim_refusals()` (a counted leak, never a use-after-free).
  To keep the old count, declare `kQsbrParticipants = 32` in the fragment. The retired slots
  leave `detail_qsbr::registry_t` for their own `constinit` object, which only `retire` and the
  drain name. Under `reclaim_local_t` or `reclaim_strict_t` the linker drops it, while the
  router's frame bracket keeps the cells and the control words, which include the slots'
  occupancy count. A `reclaim_qsbr_t` build links both, at the same total size as before.

- **A graph keeps one park for every retired kind
  ([#2118](https://github.com/avatarsd-llc/libtracer/issues/2118)).** Value seams `retire`
  detaches and the releases `park_release` / `park_reserved` are handed (a removed link, a
  creator endpoint's context) now wait in one park and leave at the same `collect()`, in the
  order they were parked; before, a batch freed its seams before its releases. The park is
  drained first when the graph goes, so a seam still parked then goes back to a source that is
  still alive. `parked_seam_count()` still counts seams only, now by walking the park.
- **A QSBR reclaim pass takes one horizon, fenced once, before the map lock.** `graph_t::collect()`
  and `drain_ripe` read the epoch counter, fence and scan the cells once per pass, and compare
  each entry against that horizon. `collect()` no longer fences per entry under `map_mutex_`.
  An entry parked after the horizon was taken waits for the next pass.
- **The edge pin clears its cell once per fan-out.** `snapshot_edges` cleared the pin explicitly
  and the destructor cleared it again; `pin_t::release()` is gone and the destructor is the one
  clear.
- **One trivially destructible per-thread record for the QSBR and edge-pin cells
  ([#2124](https://github.com/avatarsd-llc/libtracer/issues/2124)).** `detail_qsbr::participant_t`,
  both `self()` accessors and `detail_ep::participant_t` are replaced by
  `detail_qsbr::thread_record_t {depth, cell, pin}`, a `constinit` `thread_local` with no guard
  and no destructor on the bracket path. A companion `thread_local`, built only on the cold
  claim, gives the cells back at thread exit and leaves the record at "no cell", so a bracket or
  pin opened from a later `thread_local` destructor takes the overflow (QSBR) or stripe-mutex
  (edge pin) path instead of announcing on a cell another thread may own. Under `reclaim_qsbr`
  the dispatch bracket's depth is the record's. Under the other policies `fan_out` opens one
  frame bracket at its first remote edge, and every later remote edge nests in it.

- **An idle TCP or WebSocket server link draws 64 B from its memory seam, not 1,992 B
  ([#2156](https://github.com/avatarsd-llc/libtracer/issues/2156)).** A multi-peer server no
  longer carries the single-peer send ring its base class built (8 slots, 384 B, never used: a
  server sends through its sessions), and its poll set grows to exactly fit the slot table
  instead of being sized to the whole admission cap when the poll thread starts (two 100-entry
  tables, 1,608 B). The set grows before a new peer is admitted; a refused growth closes that
  newcomer and evicts no one. The protected `stream_endpoint_t(tx_src)` constructor takes the
  ring depth as an optional second argument. `link_base_ram_test` pins the idle draw, so growth now fails a test.
- **CAN reassembly is linear in the slice count, and a small send no longer pays for the size
  of the binding table ([#2049](https://github.com/avatarsd-llc/libtracer/issues/2049)).**
  `can_reassembly_t` keeps each group's slice count and highest index, so `is_complete`,
  `has_interior_gap` and `slice_count` answer in O(1), and a group is dropped with one range
  erase. Before, each arriving slice walked its group's slices, which made a group quadratic in
  its slice count. On the receive side, `can_transport_t` finds the binding of a data frame by
  binary search, retires overlapping runs by walking only the entries around the fresh run, and
  rewrites a binding re-issued under the same id in place. It no longer erases and re-inserts
  it, which shifted every binding above it. No API changes. A group's metadata grows by 8 B.

### Fixed

- **A `:subscribers[N]` edge a link carried in is evicted with the session that wrote it
  ([#2135](https://github.com/avatarsd-llc/libtracer/issues/2135)).** The replace stored only the
  writer's ACL subject, and departure found the edge by it. Since #1846 an authenticated
  session's subject is its bound identity (`admin:alice`), not its session name (`p<slot>`), so
  the edge outlived its session, and two sessions of one subject shared a key. The replace now
  stores the arrival link as `subscriber_remote_t::link` with no route, and departure evicts by
  that; the subject stays the fan-in gate context. Unreleased since #1846, so no shipped
  behaviour changes. Additive API: `write_ctx_t::session` (the arrival link's name; set on a
  field write a link carried, empty on a value write) and a trailing `session` parameter on
  `graph_t::write`'s field overload, which the router fills. `edge_view_t::has_remote_leg` now
  tests the return route instead of the link; every routed edge has both, so routed delivery
  is unchanged, and `edge_view_t::link` names the admitting link even on an edge with no remote
  leg. `sizeof(subscriber_remote_t)` is unchanged (120 B). `graph_t::subscribe_wire` now refuses
  an empty `link` as `INVALID_PATH`, as it already refused an empty route, so a routed edge has
  both by construction; no in-tree caller passes one. Out-of-tree code that builds a
  `write_ctx_t` with designated initializers under `-Wmissing-field-initializers -Werror` must
  now name `.session` too.

### Breaking

- **Copy-or-share is a compile-time trait of the block source plus a per-vertex hint;
  `config_t::kShareThresholdBytes` and `vertex_policy_t::share_threshold_bytes` are gone
  ([#2143](https://github.com/avatarsd-llc/libtracer/issues/2143), RFC-0022 Amendment 3).**
  Whether a trailer-less written value keeps its inbound receive block (shared, zero copy) or
  is copied into the value's own block is now the build's answer, decided at compile time
  (`tr::mem::share_fits`): the static arena and the heap root always share, and the host slab
  pool shares when a copy would draw a block no smaller than the one the value already sits in:
  a class no smaller inside the size-class table, and no fewer bytes above its last row (64 KiB
  + 48 B), where the pool draws exact blocks. A vertex may declare `vertex_policy_t::share_hint` (`share_hint_t::DEFAULT`, `SHARE`
  or `COPY`), read back with `graph_t::share_hint(v)`. A borrowed span and a trailered TLV are
  copied whatever the hint, and a value spanning more than one receive link (a reassembled CAN
  group) is copied unless the vertex declares `SHARE`, so a default value is always one link. On the host this shares a 1 KiB value received in an exact-size
  block, which the 4,096 B threshold used to copy; on ESP-IDF the arena now shares by default
  where the component used to copy always. Also deleted: `graph_t::share_threshold_bytes(v)`,
  `tr::graph::kShareThresholdBytes` and `saturate_threshold`.
  **Migration:** drop `kShareThresholdBytes` from a `config_override.hpp`. Replace
  `{.share_threshold_bytes = SIZE_MAX}` with `{.share_hint = share_hint_t::COPY}`, `0` with
  `share_hint_t::SHARE`, and any other byte count with the default (or `COPY` for a long-held
  value on a small receive pool). A build that set `kShareThresholdBytes = SIZE_MAX` (copy by
  default) and gave the vertices that shared their own thresholds binds
  `static constexpr share_hint_t kDefaultShareHint = share_hint_t::COPY;` instead
  ([#2226](https://github.com/avatarsd-llc/libtracer/issues/2226)) and declares
  `share_hint_t::SHARE` on those vertices.
- **`view::alloc_rx(backend, len)` drops `loan_min`; the ingress-loan reserve is taken only
  where it is free ([#2143](https://github.com/avatarsd-llc/libtracer/issues/2143)).** The
  RFC-0028 §6.9 reserve now lands on a receive block only when the frame plus `kRxLoanBytes`
  stays in the frame's own size class (`tr::mem::rx_loan_free`), and never on the heap root,
  whose blocks are exact. `length_prefix_framer_t::on_prefix` takes `bool loan` in place of
  `std::size_t loan_min`. **Migration:** delete the third argument of `alloc_rx`; pass `true`
  for a threshold to `on_prefix`, or nothing for `SIZE_MAX`.

- **reclaim_local is withdrawn; `reclaim_qsbr_t` is the default on every target
  ([#2127](https://github.com/avatarsd-llc/libtracer/issues/2127), ADR-0080 Amendment 1).**
  `default_config_t::reclaim_policy_t` is now `reclaim_qsbr_t` on WIDE, MID and NARROW, and the
  tag set is closed at two: `reclaim_qsbr_t` and `reclaim_strict_t`. A `config_override.hpp` that still binds `reclaim_local_t` is refused at
  compile time with a message that points here. The policy traits `kReentrantUnsubscribe` and
  `kGraceSpansThreads` are removed; `kDefersToDispatchExit` is the one trait left, true for
  `reclaim_qsbr_t` and false for `reclaim_strict_t`. Under the default, a release hook passed
  to `unsubscribe(sub, release)` runs once, after every snapshot naming the pair is gone, on
  whichever dispatching thread completes the grace period, which may not be the caller.
  Per-thread TLS falls from 272 B to 16 B on the host and from 192 B to 56 B per FreeRTOS task
  (ESP32-C6 `full_node`).
  `kDeferredReleaseSlots` changes meaning: it bounded the pairs ONE THREAD parked in its own
  storage (256 B per dispatching thread on a 64-bit host at the default 16), and it now bounds
  ONE process-wide table every thread shares (512 B in `.bss` on a 64-bit host, 256 B on a
  32-bit MCU). A full table is drained and scanned again before a pair is refused. A build that
  raised it for deep re-entrant unsubscribes on one thread should size it for the largest burst
  of unsubscribes, on all threads together, that can overlap another thread's dispatch.
  The CI `build-test-reclaim-qsbr` and `tsan-reclaim-qsbr` legs, and the `reclaim-qsbr` and
  `reclaim-qsbr-hazard-slot` presets, duplicated the default and are deleted; the membarrier
  TSan leg is now `tsan (fence=membarrier)`.

  **Migration:**
  - Delete the `using reclaim_policy_t = reclaim_local_t;` line to take the default, or the
    `using reclaim_policy_t = reclaim_qsbr_t;` line, which is now redundant.
  - Make every release hook short, thread-safe, non-blocking and `noexcept`. Posting the
    context to an app-owned queue is the ideal shape.
  - A context that must be released on its own thread binds `reclaim_strict_t`. Then no
    dispatch may be live, on any thread, when it unsubscribes; strict does not detect a
    violation.
  - Replace `kReentrantUnsubscribe` and `kGraceSpansThreads` with `kDefersToDispatchExit`.

- **Every reclaim refusal is answered and counted; `graph_t::deferred_release_drops()` is
  gone ([#2117](https://github.com/avatarsd-llc/libtracer/issues/2117)).** An `unsubscribe`
  whose deferred release hook finds no parking slot now answers `BACKPRESSURE` instead of `{}`:
  the edge is removed all the same and the hook never runs, as before, but the caller is told.
  Do not retry it; a second call answers `NOT_FOUND`. The process-wide static
  `graph_t::deferred_release_drops()` and the QSBR domain's own drop tally it summed are deleted;
  the count is per graph now, `graph_t::reclaim_refusals().release_refused`.

- **Stream links write through one shared-frame egress, one ring per (peer, vertex)
  ([#2144](https://github.com/avatarsd-llc/libtracer/issues/2144)).** TCP and WebSocket links,
  dialers and servers, now send through `egress_t` (ADR-0087 §2). A remote delivery waits, when
  it has to, in its own vertex's ring toward that peer: depth 1 (a SAMPLE) keeps the latest,
  depth N (a STREAM) keeps order and a full ring takes the vertex's §4.4 arm. The lanes leave
  round-robin. API changes:
  - `transport_t::send(head, value)` gains a third parameter, `const graph::delivery_lane_t&`:
    the lane the value rides. An override adds it; a link that writes in-call ignores it.
    `graph::remote_delivery_t` carries the edge's lane in its new `lane` field, and
    `subscriber_remote_t` records the vertex's depth and arm at admission (`lane_depth`,
    `lane_reliable`, in its tail padding: still 120 B).
  - `write_result_t::partial` is replaced by `write_result_t::moved` (bytes written), and
    `slot_server_t::broadcast_iov` by `broadcast` and `send_to`.

  Behaviour changes:
  - A write the socket cuts short is kept and finished when the socket is writable again,
    on the link's own wait; it no longer abandons the record and condemns the peer.
  - Server writes never block, the WebSocket `101` included: it is the session's first egress
    frame. A strike is an offer that found its STREAM lane full and whose turn moved no byte; a peer
    is condemned after `kEgressStallStrikes` (`kMaxConsecutiveStalls` on a dialer) whole
    rings of strikes in a row, counted in the depth of the lane being offered. A burst that
    only fills rings strikes nothing, and a poll timeout is not an offer. A SAMPLE lane
    (depth 1) never strikes: its overwrite is bounded at one slot, so a fast publisher cannot
    condemn a briefly stalled peer, and a peer stuck behind SAMPLE lanes alone is left to
    the link's own down detection.
  - A full delivery ring now sheds its oldest frame by default, where the one link queue
    refused the newest. A vertex that wants the old arm declares it reliable
    (`vertex_policy_t::ring_reliable`). Frames from no vertex (replies, control) ride a
    best-effort control lane of `kEgressControlDepth` (8).

- **A UDP link with no `max_frame` accepts one MTU, not 64 KiB
  ([#2132](https://github.com/avatarsd-llc/libtracer/issues/2132)).** The unset receive cap of
  `udp_transport_t` is the new `udp_transport_t::kDefaultMaxFrame` (1,472 B, the payload of one
  1,500-byte Ethernet MTU) instead of `kMaxDatagram` (65,536 B). The cap also sizes the receive
  segment and scratch, so an idle UDP link on the default heap backend holds a 1,473-byte segment
  instead of a 65,536-byte one. A wider datagram is refused and counted in `malformed_rx`, never
  truncated, while the rx backend can furnish `max_frame + 1` bytes. This narrows
  [#1074](https://github.com/avatarsd-llc/libtracer/issues/1074) (a narrow backend truncates):
  a link on a 1,536-byte pool slot now refuses an oversize datagram by default, because the
  default cap plus its sentinel byte fits the slot. A link that carries wider datagrams sets `max_frame`, which on `udp` may now raise
  the cap above the default, up to `kMaxDatagram`.
- **`slot_server_t::on_readable` takes the socket, not bytes read from it
  ([#2140](https://github.com/avatarsd-llc/libtracer/issues/2140)).** The stream-server hook is
  now `on_readable(session_base_t&, int fd)`: each server reads its own socket, so a framing that
  knows a frame's length receives the body straight into its segment. The shared 4 KiB chunk
  read moved into `tcp_server_transport_t::on_readable`. The unused peer-tier seams
  `peer_tier_wants_rope` and `deliver_to_peer_borrowed` are deleted.
- **A local `subscribe` or `await` on a `:field` path is refused, and a field name is held to
  the segment rules ([#2113](https://github.com/avatarsd-llc/libtracer/issues/2113)).** Both
  `graph_t::subscribe` overloads and the path-taking `graph_t::await` now answer
  `SCHEMA_NOT_FOUND` when the source path has a field tail, the status a wire AWAIT with a FIELD
  selector already answered (docs/reference/02 §#585), and the edge form answers the same for a
  `:field` target. Every field is refused, `:subscribers` and `:acl` included. These calls used
  to succeed silently: the subscription bound the whole vertex (or delivered to the whole target
  vertex) and the await waited on the vertex until it timed out. `path_t::parse` now checks each
  field name with `valid_segment`, the predicate address segments already used, so a name with a
  reserved character (reference/03 §reserved characters) or over 64 bytes is `INVALID_PATH`. That
  includes a second `:`: `/x:schema:subscribers[]` used to parse as one field named
  `schema:subscribers` and answer `SCHEMA_NOT_FOUND`.

## [0.19.1] — 2026-10-11

This patch release also carries RFC-0032's deletion of COMPACT delivery, ADVERTISE, HANDLE_NACK and the route-handle tables, which was planned for 0.20.0. A 0.19.0 peer that still sends them gets a counted unknown-member error.

### Added

- **`kArenaBytes = 0`: a build with no static arena, whose default root is the platform heap
  ([#2090](https://github.com/avatarsd-llc/libtracer/issues/2090)).** Where `kSlabPool` is
  `false`, binding `kArenaBytes = 0` compiles no arena region, no free-list heads and no root
  object, so the default root costs no static byte. `tr::mem::default_root()`,
  `value_source()`, `table_source()` and `net_source()` are then `tr::mem::heap_source()`, and
  `heap_backend()` and `net_backend()` draw from the platform heap. The new constant
  `tr::mem::kHeapRoot` (`config.hpp`) says whether a build is heap-rooted. The trade-off:
  every default the application has not redirected draws from the heap, unbounded, and the
  ADR-0083 no-heap link check does not hold for that image, by design. It is meant for an
  application that injects its own sources everywhere. Measured on a downstream ESP32-C6
  consumer: about 5.2 KB of static RAM at a 4 KiB arena. Nothing changes for a build that does
  not bind 0; a nonzero `kArenaBytes` must now be at least the smallest size class (a
  `static_assert`).
- **The MCU arena's free-list heads are sized from the arena
  ([#2090](https://github.com/avatarsd-llc/libtracer/issues/2090)).** `mcu_root_t` keeps only
  the rows of `kSizeClasses` no larger than `kArenaBytes` (the new `tr::mem::kArenaClasses`),
  since a larger class could never be carved. With the default table on a 32-bit target the
  heads take 576 B at 4 KiB (was 972 B) and 864 B at 32 KiB. The 32 KiB (chip) and 256 KiB
  (`linux`) ESP-IDF defaults are otherwise unaffected, as is any arena whose size is itself a
  size class. Only an arena whose size is not a class sees one behaviour move, and only in the
  serving direction: a request above the last kept row and no larger than the arena is now
  carved as an oversize block at its own size, where it was refused before (its class was too
  big to carve). Nothing that was served before is refused.
- **The Noise link's crypto backend, chosen at compile time
  ([#2072](https://github.com/avatarsd-llc/libtracer/issues/2072)).** The first slice of the
  RFC-0033 Noise link ([#2064](https://github.com/avatarsd-llc/libtracer/issues/2064)): the
  `Noise_NNpsk0_25519_ChaChaPoly_SHA256` handshake and transport steps, in the new headers
  `security_noise.hpp` and `security_noise_crypto.hpp` (namespace `tr::net::noise`).
  - `symmetric_state_t`, `psk_state`, `handshake_t` and `transport_cipher_t` run the handshake
    and seal and open transport datagrams in RFC-0033 §5.3's layout, on caller memory. The
    responder checks a first message's PSK tag with no Diffie-Hellman. An all-zero X25519
    result is refused, as are nonces at or above 2^62. Every refusal is a `refusal_t`.
  - The backend is a compile-time policy that meets the `crypto_backend` concept. The new cache
    variable `LIBTRACER_NOISE_CRYPTO` selects `openssl` (`security_noise_openssl.hpp`), `sodium`
    (`security_noise_sodium.hpp`) or `psa` (`security_noise_psa.hpp`, mbedTLS, the ESP-IDF
    backend), aliased as `default_crypto_t` on the header-only target `libtracer_noise`. The
    default is `none`: such a build compiles none of the module and links no crypto library.
  - No backend allocates before a first message's PSK tag is proven, nor per frame
    (RFC-0033 §5.8), and `security_noise_test` asserts both. The tag is checked with the
    link's handshake cipher, passed to `handshake_t`. The PSA backend requires mbedTLS's
    static key slots and refuses to build without them; the app sizes the slot table, and
    the module page gives the rule. Handshake allocations are reported per backend.
  - A backend cipher takes one call at a time: `seal` and `open` are non-const. `clear()`
    drops its key, and the handshake cipher is cleared after every message.
  - `conformance_runner` replays the new `noise/` transcripts on the build's backend. The first
    is RFC-0033 Appendix A, which `noiseprotocol` and `snow` also reproduce.

- **`graph_t::set_suspended` / `graph_t::is_suspended`: a subscription is suspended and
  resumed in place, allocating nothing
  ([#1533](https://github.com/avatarsd-llc/libtracer/issues/1533)).** A suspended edge keeps
  its slot index, callback pair, binding, cold half and admission decision, and receives no
  delivery; a resume delivers from the next propagated value with no replay. A toggle flips the
  edge's published entry under the vertex's stripe lock: no republish, nothing drawn from any
  source, no frame. Neither a suspend nor a resume can fail, even after an edge republish on
  that vertex was refused for want of memory (#1622). It is not a grace point: a fan-out that
  took its
  snapshot before the flip still delivers once after the call returns.
  - The RFC-0005 counts are of delivering edges: `own_subs`, `has_subscribers` and the
    ancestors' bubbling count leave a suspended edge out, so a vertex whose every edge is
    suspended skips the fan-out as one with none does, and no drop tally counts one.
  - The published edge array now holds one entry per ACTIVE slot: a cleared slot has none (it
    used to keep a dead one the copy loop loaded and skipped), and a suspended slot keeps its
    entry with the liveness bit clear, so each suspended edge still costs a write one skipped
    entry while other edges deliver.
  - `pub_edge_t` gains `slot`, in the padding after `active`: 32 bits on LP64, 16 on ILP32, so
    the entry stays 56 B and 32 B, both pinned by `static_assert`. On ILP32 a vertex is capped
    at 65,536 subscriber slots (`add_edge` refuses past it). The suspended state is the
    entry's liveness bit and nothing else (#1622).
  - `vertex_t::set_edge_suspended` is the slot primitive; `vertex_t::published_edges()`
    reports the array's width; `vertex_t::clear_edge`, `evict_link_edges` and
    `evict_route_edges` report suspended edges so the counts are not unwound twice, and
    `replace_edge` answers the new `edge_replace_t::REPLACED_SUSPENDED`.
  - Cost, measured on the bench host: a suspend plus a resume takes about 50 ns at any fan
    (1 to 1024 edges), where an unsubscribe plus a re-subscribe takes 0.2 to 5 µs. The
    fan-out path's instruction count is unchanged (+0.2 % at 1024 edges).
  - In-process API only: the `:subscribers[N]` wire spelling is
    [#2019](https://github.com/avatarsd-llc/libtracer/issues/2019). A `subscription_t` carries
    no generation (#1932), so a stale handle whose slot was reused names the new edge.
- **`transport_t::shut_down()`: stop a link for good, short of destroying it.** No inbound
  frame is delivered after it returns and the link's threads are joined; the object stays
  valid until it is destroyed. Idempotent; the default is a no-op. Overridden by the UDP,
  TCP (client, listener and server), WebSocket (client and server), QUIC, WebTransport, CAN
  and self-healing links. The stream links close their connections, so a later send is shed.
  UDP on a POSIX host swaps a dead descriptor in over its socket with `dup2`, freeing the
  port at once; a later send fails. UDP over lwIP (no `dup2`, and no UDP `shutdown`) and CAN
  keep their socket or bus until destruction, so a later send still leaves. CAN drops its
  receivers here and joins its link thread at destruction. UDP sends now pass
  `MSG_NOSIGNAL`. A virtual added to `transport_t`, so a subclass compiled
  against the previous header must be rebuilt.
- **`graph_t::park_release`: free a retired seam's context once no reader can reach it.**
  Retiring a vertex stops new calls through its seam, but a call that loaded the seam just
  before the retire can still arrive. `park_release` takes the ADR-0080 `retired_callback_t`
  and runs it once, at the first `graph_t::collect()` that no router frame open when it was
  parked is still inside (or in the graph's teardown), after the seams that call frees. It
  answers `BACKPRESSURE` when the park cannot grow, and then
  the context must stay valid for the graph's lifetime.
- **`router_stats_t::retired_rx`, the `:stats.router.drops` noun `retired_rx`** (RFC-0032 §6.1,
  #1951). It counts every outer frame of a retired core type code (`0x11` `ADVERTISE`, `0x12`
  `COMPACT`, `0x13` `HANDLE_NACK`) that reaches the router. A rising count names a peer still
  running an older release.

### Changed

- **BREAKING: the seam bases have protected, non-virtual destructors
  ([#2022](https://github.com/avatarsd-llc/libtracer/issues/2022)).** `mem::block_source_t`,
  `mem::mem_backend_t`, `net::transport_t`, `net::can_link_t` and
  `net::slot_server_t::session_base_t` no longer have a virtual destructor, and theirs is
  protected; so is the destructor of the stream servers' base `net::stream_server_base_t`
  (`flat_slot_server_t` / `bus_slot_server_t`) and of `net::slot_server_t`. A class with a
  virtual destructor emits a deleting destructor that names `operator delete` in every object
  that emits its vtable, whether or not anything deletes one; that was the largest group of
  heap references in an MCU `libtracer.a` (9 of the 21 pinned functions on Cortex-M0, 104 of
  the 666 on ESP32-C6). Nothing in the library deletes these through a base: `mem::poly_ptr_t`
  was the one owner through a base, and it now records the destructor of the class
  `mem::make_poly` built, so its `T` needs no virtual destructor (it grows from four words to
  five, and its converting constructor no longer requires one). The concrete links
  (`udp_transport_t`, `tcp_transport_t`, `tcp_server_transport_t`, `ws_server_transport_t`,
  `ws_client_transport_t`, `quic_transport_t`, `webtransport_transport_t`, `can_transport_t`,
  `socketcan_link_t`) are now `final`. Migration:
  - own a link or a source as its concrete type, or through `mem::make_poly` /
    `mem::poly_ptr_t<transport_t>` (`mem::heap_source()` keeps it on the heap);
    `std::unique_ptr<transport_t>` (or of any base above) and `delete` through any of these
    bases no longer compile;
  - a subclass of `transport_t`, `can_link_t`, `block_source_t`, `mem_backend_t`,
    `slot_server_t::session_base_t` or `stream_server_base_t` drops `override` from its
    destructor;
  - a class that derived from one of the concrete links derives from `transport_t` instead.

- **The subscriber table is stored once
  ([#1622](https://github.com/avatarsd-llc/libtracer/issues/1622)).** A vertex kept every edge
  twice: the slot table held whole `subscriber_t` records, and the published edge array repeated
  their dispatch fields. The published array is now the only copy of those fields, and the slot
  table keeps the cold remainder as the new `subscriber_slot_t` (the retained SUBSCRIBER view,
  the delivery policy, the occupied flag). Per slot that is 32 B where it was 80 B on LP64, and
  16 B where it was 44 B on ILP32; `pub_edge_t` and the fan-out loop that reads it are
  unchanged (56 B and 32 B). A republish rebuilds the array from the one it displaces and is
  sized for its entries, so a cleared slot no longer costs a published entry's capacity either.
  - `subscriber_t` is the admission doors' stack record only. Its `active` and `suspended`
    members are gone (an occupied slot is `subscriber_slot_t::active`; suspension is the
    published entry's liveness bit). `edge_block_t::slots` holds `subscriber_slot_t`, and
    `edge_block_t::published()` returns the current array's entries.
  - A `:subscribers[N]` replace is all or nothing. A replace whose republish is refused used to
    stop the old edge and leave the new one undelivered while answering success; it now
    changes nothing and answers `BACKPRESSURE`, and `vertex_t::replace_edge` answers the new
    `edge_replace_t::REFUSED`.
  - `vertex_t::revert_to_placeholder` takes a `detached_edges_t`, which carries the slot table
    and the published array out of the retired vertex and retires the array when dropped.
  - New `mem::bitwise_relocatable`: a type that declares `using bitwise_relocatable_t = void;`
    is relocated by `mem::block_array_t` with `memcpy`, and the old bytes are not destroyed.
    `subscriber_slot_t` and `detached_edges_t` declare it, so growing the slot table or the
    retire batch runs no destructor and no longer reaches the heap.

- **Docs: `heap_backend()` and a null `memory.io` no longer promise "the heap"
  ([#2051](https://github.com/avatarsd-llc/libtracer/issues/2051)).** On a build with
  `kSlabPool = false` they draw from the static arena, not the platform heap. No behaviour
  change and no rename; the declaration, the allocation reference and the transport comments
  now say so, and show `source_backend_t` over `heap_source()` as the way to reach the real heap.
- **One walk, one gate: every address spelling reaches its link through the connection vertex
  ([#1939](https://github.com/avatarsd-llc/libtracer/issues/1939), RFC-0029 §13.2 S6).** The
  NAME descent, a PAIR hop and a PAIR naming a session anchor now end on the same door, the
  registry slot's new `child_registry_t::child_t::conn_slot` (the mount's connection vertex,
  recorded by `fwd_router_t::add_child` for point-to-point *and* bus mounts, `kNoConnSlot` when
  there is none), and are gated by one router function, `door_allows`, which is the router's
  only `graph_t::allows` call. A PAIR finds its door with the new
  `child_registry_t::by_conn_slot`. The registry's `longest_prefix` stays as the NAME
  spelling's accelerator, per RFC-0029 §15 clause 4: in `bench_mount_resolve`'s new lookup
  table even the floor of a tree walk (one keyed `graph_t::find` of the mount) loses to it at
  the S6 gate cell (W = 12, N = 64: 82 ns against 68 ns) and by 4–5× at N ≤ 8, and beats it
  only at W ≤ 3, N = 64.
  What callers can observe:
  - `fwd_router_t::bound_egress` takes `std::optional<graph::acl_right_t>`; existing calls
    with a right compile unchanged.
  - On a graph that enforces **no** ACL, a PAIR hop now forwards an opcode this build names no
    right for, as the NAME hop always did. On one that does, both spellings refuse it, and that
    now includes a NAME hop carrying an empty op value, which used to cross and be refused by
    the far terminus.
  - A mount whose connection vertex is registered *after* `add_child` has no door until it is
    re-added. Enforcing, neither spelling crosses it (the NAME hop used to find the vertex by
    a keyed lookup per frame and admit it). The shipped wiring
    (`transport_vertex_t::make_connection`) registers the vertex first.
  - A PAIR naming a session anchor is gated at its mount's door only; the anchor, which sits
    outside the path tree and has no `:acl` ancestry, is no longer asked separately.
- **A PAIR hop takes no graph lock
  ([#1939](https://github.com/avatarsd-llc/libtracer/issues/1939)).** The vertex index is
  append-only with an atomically published size (the ADR-0063 pattern): chunks never move and a
  grown directory is kept, not freed. So `graph_t::deref_vertex_slot` (the honouring side) and
  `vertex_slot_count` are a bounds check, a slot load and a generation compare with no
  `map_mutex_` hold, and the new `graph_t::registered_vertex_at` gives a door its connection
  vertex the same way. The generation is read on both sides of the registration test, so a
  stale element is still refused across a retire and revival. The **mint**,
  `graph_t::vertex_slot_at`, keeps its shared hold, so it sees a whole retire or none of it
  whichever order the retire clears the registration and bumps the generation in: a mint that
  read the bumped generation off a vertex still flagged registered would carry the successor
  tenant's number (#603).
- **BREAKING: `fwd_router_t::bound_dispatch` and `label_dispatch` become `bound_send` and
  `label_send`, and `bound_egress` is private.** The two dispatch calls returned the egress
  link for the app to send on later, outside any frame bracket, so a link removed in between
  could be freed under that send (next section). `bound_send(path, right, send, ctx)` and
  `label_send(path, send, ctx)` instead call `send(ctx, link, dst)` on the calling thread,
  inside the router's frame bracket, and return `false` without calling it where the old calls
  returned `nullopt`. The link and `dst` are valid only until the callback returns.
  `bound_dispatch_t` and `label_dispatch_t` are removed. `bound_egress` answered a raw link
  the same way, so it is now private; both send calls still run it.
- **BREAKING: `transport_vertex_t::link_of` becomes `with_link`.** `link_of(name)` returned
  an owned link with no frame bracket, so a link whose connection was removed could be freed by
  a later `collect()` while an app thread still held it (for example on the way to
  `bus()->close_peer()`). `with_link(name, fn, ctx)` instead calls `fn(ctx, link)` on the
  calling thread inside one frame bracket, and returns `false` without calling it for an unknown
  name. The link is valid only until `fn` returns, and `fn` runs with no plane lock held.
### Added

- **A per-session subscribe check and a per-session teardown event:
  `graph_hooks_t::session_admission` ([#1841](https://github.com/avatarsd-llc/libtracer/issues/1841)).**
  An embedder could not hold each session to a subscription budget: the subscription observer
  runs after the edge is admitted and is keyed by the caller context, which is the subject, so
  every session of one subject shared one key. The new seam (`session_admission_fn_t`, handed a
  `session_event_t`) is offered every subscription admitted for a session as `ADMIT`, after the
  SUBSCRIBE gate and before the edge or its departure-index entry exists, and its `false` refuses
  it with `BACKPRESSURE`. The session is the link name the departure evicts the edge by, so two
  sessions of one subject are two keys. Every admitted edge is given back exactly once: by one
  `RELEASE` when it ends on its own (it failed to land, was cleared, was displaced by a `[N]`
  replace, was reclaimed by a route refusal, or its producer retired), or by its session's `END`
  when `evict_link_edges` tears the session down. `END` fires at least once per departure and is
  safe to repeat; none fires at node teardown; a `RELEASE` may follow `END`, so an embedder floors
  the charge at zero. The library keeps no count. The seam is the compile-time policy
  `config_t::kSessionAdmission` (ESP-IDF: `CONFIG_LIBTRACER_SESSION_ADMISSION`), **off by
  default**: closed out, `graph_t` has no slot for it, the subscribe and teardown paths carry no
  load or branch for it, and `graph_hooks_t::session_admission` is an empty type, so installing a
  hook does not compile. `edge_view_t` is unchanged.

### Fixed

- **`reclaim_qsbr`: `drain_ripe` claims a slot before checking its epoch.** A drainer read a
  retired slot's epoch, judged it, and only then claimed the slot. It now claims the slot first
  and checks the epoch of the pair it claimed, returning the slot unchanged when that pair's
  grace period has not elapsed, so a release hook runs only for a pair whose own epoch every
  participant is past. Builds on `reclaim_local` or `reclaim_strict` are unaffected. A new
  stress test, `qsbr_drain_claim`, drains concurrently while slots are refilled.
- **`graph_t`: recheck vertex registration after the terminus access check.** An operation
  finds its terminus vertex registered and then runs the vertex's access check with no lock
  held, so a retire could land between the two. The check now tests the vertex's registration
  once more after reading its ACEs, and `retire` marks the whole subtree unregistered before it
  clears any vertex's ACEs, so an operation whose check overlaps a retire is refused
  (`PERMISSION_DENIED`) instead of running against the placeholder. This covers every data
  operation that takes a caller: read, write, assign, await, subscribe and the field surface,
  `:children[]` creation included. Only the root, which is never registered, is not
  rechecked, so top-level creation and the trusted local (empty) caller are unchanged. A vertex's copy-or-share threshold is now read and stored as a relaxed
  atomic, since a retire stores it under a concurrent write. No signature or wire byte changes.
- **A bus connection's `:children[]` listing and a connection's liveness value draw from the
  owning graph, not the default root
- **A bus connection's `:children[]` listing, a connection's liveness value and a composed
  read's value block draw from the owning graph, not the default root
  ([#2052](https://github.com/avatarsd-llc/libtracer/issues/2052)).** The listing a
  `transport_vertex_t` serves for a bus link staged its records on `mem::net_source()` and
  copied its answer through `mem::heap_backend()`, the 1-byte liveness value it publishes for
  every connection came from `mem::heap_backend()` too, and every composed field read wrapped
  its answer in a block from `mem::value_source()`, so a node that injected every source still
  carved them from the default root (the static arena on an MCU). The listing now stages on the
  graph's table source, the listing and the liveness value answer from the graph's value
  backend, as the graph's own `:children[]` door does, and the composed wrapper comes from the
  graph's value source. A bus connection created, published `UP` and listed with two peers
  carved 288 B from the arena on Cortex-M0 and ESP32-C6, and now carves 0 B. The `path_key_t`
  spill named in the same issue already drew from the graph's source since #1991.
  `value_ref_t::composed` gains a `source` parameter that defaults to `mem::value_source()`, so
  existing callers are unchanged.

- **`transport_vertex_t` retires its connection handler and drains in-flight calls on
  destruction.** The destructor now waits for the calls already inside each module's
  `<net_root>/<module>/conn` creator endpoint to return, retires the endpoint, and hands its
  context to `graph_t::park_release`; a write that arrives afterwards answers `NOT_FOUND`. It
  then detaches its connections from the router and graph before closing them, in the order
  `remove_connection` uses: un-routed, engine stopped, identity vertex retired, socket closed.
  The endpoint context is now drawn from the graph's table source rather than the transport
  vertex's egress source. Each destruction parks one value seam and one release per declared
  module, so an embedder that destroys and re-creates transport vertices over one graph calls
  `graph_t::collect()` at a quiescent point, as a bus node already does.
- **`transport_vertex_t` shuts a removed connection's link down and frees it at
  `graph_t::collect()`. Connection removal now needs a `collect()` point.** Removing a
  connection (or destroying the transport vertex) calls the link's `shut_down()` once it is
  un-routed and its vertex retired: no frame is delivered after that and its threads are
  joined. The link object is then parked with `graph_t::park_release` and destroyed by a
  later `collect()`, never while a router frame is inside it (next entry). If the retire or
  the park is refused (an exhausted table source), the shut-down link is kept for the
  graph's lifetime. Each connection reserves its park block from the graph's table source at
  creation.
  - **Action for embedders:** a node whose connections are removed, including by a peer
    through `<module>/conn`, must call `graph_t::collect()` from time to time. Without it
    every removed link, and on lwIP its socket, is kept until the graph is destroyed. The
    ESP-IDF `full_node` example now collects on its publish tick.
  - The injected `rx_backend` and `egress_src` must now outlive the `collect()` that frees a
    removed link (or the graph), not just the transport vertex. A link given through
    `provide_link` or wired with `fwd_router_t::add_child` must likewise stay valid while a
    router frame may still be inside it after its removal: hand its destruction to
    `graph_t::park_release`. `shut_down()` stops it at once.
- **A removed link is never freed while a frame is inside it.** `fwd_router_t` brackets
  every inbound frame (the child receivers, the bus notifiers, `on_frame`, `on_frame_rope`)
  and every origination that can reach a child link (`originate`, `deliver_remote`,
  `link_down`, `bound_send`, `label_send`, a fired AWAIT) with the read side of the ADR-0080
  QSBR domain, in every build and under every reclamation policy. `graph_t::retire` and
  `graph_t::park_release` close an epoch after their unpublish, and `graph_t::collect()`
  frees a parked seam or release only once every bracket open at that epoch has closed; what
  is not yet ripe stays parked for a later call. So `collect()` no longer needs a quiet point
  for the transport plane's threads; in-process `read` / `write` / `:children[]` calls on
  other application threads remain the caller's to settle. Cost: a thread's outermost
  bracket loads the global epoch, makes one release store to the thread's own
  cache-line-isolated cell and then one sequentially consistent fence on entry, and one
  release store on exit; a nested bracket is a
  thread-local counter increment and decrement. An inbound frame pays one outermost bracket,
  and the router's sends inside it nest. An application thread pays one per origination call
  (`originate`, `bound_send`, `label_send`, `link_down`) and, on
  a publish, one per remote subscriber edge: each `deliver_remote` opens its own unless the
  writer is already inside a bracket (under `reclaim_qsbr`, `fan_out`'s bracket covers the
  whole publish and the edges nest). All three accesses are 32-bit, so they are plain loads
  and stores on a target without 64-bit atomics such as ESP32-C6, not `libatomic` calls that
  mask interrupts (counted in the PR). The QSBR epoch is now 31 bits and wraps; it is
  compared as a serial number, and `detail_qsbr::advance` does not bump it while a bracket
  open 2^29 advances ago is still open. A bracket held open that long (one advance per
  retired seam or parked release, never per frame) only delays frees until it closes; it
  never lets one through early. `fan_out`'s `reclaim_qsbr` bracket now shares the frame
  bracket's nesting depth, so a dispatch inside a frame neither re-announces nor goes
  quiescent early. Each parked seam and release carries its 4 B epoch.
- **`udp_transport_t`: an ephemeral bind owns its port
  ([#2027](https://github.com/avatarsd-llc/libtracer/issues/2027)).** A `bind_port` of 0 also
  set `SO_REUSEADDR`, which lets the kernel give a UDP socket a port another reuse-enabled
  socket already holds. Datagrams for that port then went to whichever socket bound last, so a
  receiver could silently get nothing. The option is now set only for a non-zero `bind_port`;
  a named port keeps it. The API is unchanged.
- **A forwarded write's `RESULT` reaches an originator behind node 0's link
  ([#2042](https://github.com/avatarsd-llc/libtracer/issues/2042)).** No API change. A `REPLY`
  whose `dst` named a point-to-point mount exactly was taken as addressed to that connection
  vertex, so node 0 dropped the reply uncounted. It now egresses over that link with an empty
  `dst` (RFC-0004 erratum 2026-10-09). A request naming a mount exactly is unchanged. This holds
  only until [#1946](https://github.com/avatarsd-llc/libtracer/issues/1946) lands RFC-0030 §8.5, after which an empty `src` is never grown and this
  `RESULT` is never built.
- **Re-registering at one vertex address no longer grows the graph's declaration lists
  ([#2032](https://github.com/avatarsd-llc/libtracer/issues/2032)).** A registration that
  carries `handlers_t::on_admit`, `on_app_field_admit` or `on_app_field_read`, payload-right
  rows or a `:schema` catalog, and every `graph_t::set_creation_hook`, used to prepend a node
  that was never freed, so retiring and re-registering one path grew table-source memory, and
  the write gate's walk for every older declarer, with each cycle. Each address now keeps one
  node, so both are bounded by the addresses that ever declared. A re-registration rewrites the
  node in place behind one two-sided latch (the new `tr::seq_latch_t`), the same for the hooks
  and for the rows and catalog, so a concurrent writer or `:schema` read copies one
  registration's declarations whole, takes no lock and never waits on the registering thread.
  The rows and catalog live in grow-only blocks from the table source; a block outgrown by a
  larger declaration is kept until the graph is destroyed, so growth at least doubles and stays
  bounded by the largest declaration at each address. No API change.

### Breaking

- **COMPACT, ADVERTISE, HANDLE_NACK and the per-link handle tables are deleted
  ([#1951](https://github.com/avatarsd-llc/libtracer/issues/1951), RFC-0032).** Every stream
  delivery is now a `FWD{WRITE}` over the edge's PAIR chain (RFC-0024 §7.1) or its canonical
  route, with an empty `src`; no forwarding hop keeps per-flow state. Removed from the public
  API:
  - `libtracer/route_handle.hpp` whole: `tr::net::route_handle_t`, `handle_binding_t`,
    `encode_advertise`, `encode_compact`, `encode_handle_nack` and `label_tlv`;
  - `fwd_router_t::advertise`, `send_compact`, `clear_link`, `on_compact_delivery`,
    `on_stale_label` and `handles()`, with the `compact_delivery_fn_t` and `stale_label_fn_t`
    sink types; `link_down` no longer clears label state, because there is none;
  - `router_planes_t::max_label_bindings_per_link`. `router_planes_t::label_src` stays: the
    router's long-lived link state (receive contexts, bus token caches) still draws from it;
  - `wire::type_t::ADVERTISE`, `COMPACT` and `HANDLE_NACK` (`0x11`-`0x13`), and
    `net::control_head_t` / `net::peek_control`;
  - `graph::remote_delivery_t::delivery_compact`, `subscriber_remote_t::delivery_compact` and
    `child_registry_t::mount_generation()`;
  - `graph_t::count_external_drop` and `graph_t::external_drop_t`. Their only caller was the
    COMPACT terminus; the net plane counts what it loses in `router_stats_t`;
  - the `:stats` nouns `labels_exhausted` and `refused_bindings` (`:stats.labels.table`) and
    `labels_used` (`:stats.link.<child>`).

  **What an older peer meets.** Its `SUBSCRIBER{SETTINGS{NAME "delivery_compact"}}` member is
  an unknown member: skipped, and the subscription is served with ordinary `FWD{WRITE}`
  deliveries when this node is the producer. A path that mixes old and new nodes refuses an old
  consumer's `delivery_compact` flow at the first new node (RFC-0032 §7.2): an old producer
  still streams `COMPACT`, and the new node answers each frame as below and delivers nothing. Its `ADVERTISE`, `COMPACT` or `HANDLE_NACK` frame is answered on the link it came in
  on with one bare `ERROR{tr::schema::type_mismatch}` and counted in the new
  `:stats.router.drops` noun `retired_rx` (`router_stats_t::retired_rx`), even when the answer
  is refused (RFC-0032 §6.1); it is never dropped in silence. There is no fallback for an old
  peer. A bare outer `ERROR` is never answered, so two nodes cannot loop. The answer is built on
  the stack and allocates nothing. **Migration:** delete calls to the removed API and
  any `delivery_compact` opt-in; a link that set `max_label_bindings_per_link` sets nothing.
  To amortize framing on a high-rate stream, compose a BATCH value
  (`tr::wire::compose_batch`) and write it (RFC-0025 §4.1.3).
  `bench_compact_delivery` is replaced by `bench_chain_delivery` (`chain-forward`,
  `chain-terminus`), and `bench_route_handle_contention`, `bench_hop_chain` and
  `bench_originate`, which measured the label form against the path, are deleted.

### Upgrading to 0.20.0

COMPACT is gone (RFC-0032), and an older node on the same path cannot fall back to it.
Upgrade every node on a path together. Until then, have old consumers stop setting
`delivery_compact` before the first new node joins a path that an old producer serves;
otherwise that flow is refused at the new node (RFC-0032 §7.2). During a mixed-version
rollout, watch the `:stats.router.drops` noun `retired_rx` on the new nodes: a rising count
names a peer that still sends `ADVERTISE`, `COMPACT` or `HANDLE_NACK`, which is the peer to
upgrade.

## [0.19.0] — 2026-10-09

### Added

- **A public little-endian codec: `wire::load_le`, `wire::store_le` and `wire::append_le`
  ([#2025](https://github.com/avatarsd-llc/libtracer/issues/2025)).** The helpers the library
  encodes every LE wire field with (`byteorder.hpp`) were only in `tr::detail`, so an embedder
  encoding its own composite payload or wire field had to copy them or reach into `detail`. They
  are now documented in `tr::wire`: `load_le<T>` and `store_le` over a `std::span<std::byte>`
  (`constexpr`, `noexcept`), and `append_le` onto a `mem::bytes_t`, which returns `false` and
  leaves the array unchanged when its source refuses the grow. The wire widths are `u16`, `u32`
  and `u64`; an optional `width` writes only the low bytes, and `load_le` zero-extends a short
  span. The `tr::detail` names are the same functions (using-declarations), so no caller and no
  generated code changes.
- **The MCU link check: CI fails when `libtracer.a` gains a heap call
  ([#1783](https://github.com/avatarsd-llc/libtracer/issues/1783), ADR-0083 Decision 1).**
  `tools/check_no_heap.py` reads the archive's symbols and relocations with `objdump -r -t` and
  finds every function that reaches `malloc`, `calloc`, `realloc`, `free` (newlib's `_r` forms
  too), `heap_caps_*`, any `operator new` or `operator delete`, or a thread or RTOS-object
  creation: by naming one, or by calling, within the archive, a function that does, to a
  fixpoint. It fails on any such function, or any extra path or call in one, beyond the pins
  in `tools/no_heap_baseline.json`. It runs on the Cortex-M0 required-module archive
  (`footprint-cortexm0.yml`) and on the ESP32-C6 component archive (`esp-idf.yml`). The pins
  are what core still references today, mostly deleting destructors and std containers not
  yet on the seam; they can only be lowered, and an empty baseline is the plain no-heap gate.
- **`check_no_heap.py --rebaseline` re-seeds the pins after a pure rename
  ([#2028](https://github.com/avatarsd-llc/libtracer/issues/2028)).** It accepts only a change
  in which every vanished pinned function pairs, one to one, with a new function that reaches
  the heap the same way; a rename that also adds or drops a heap call is refused and nothing is
  written.
- **`op_resolver_t::resolve` takes a `reply_store`: an acknowledgement is built in caller
  storage ([#1658](https://github.com/avatarsd-llc/libtracer/issues/1658)).** A trailing
  `std::span<std::byte> reply_store = {}` on both overloads. The reply to a WRITE or a subscribe
  that succeeded (`kind=RESULT`, no payload) places its head segment, and a mint or echo segment
  beside it, in that storage while they fit, and draws the rest from `egress` as before; every
  other reply ignores it. A rope built there holds views into the storage, so the caller drops it
  first. `fwd_router_t` lends both of its termini 256 B of stack, so an acked remote write no
  longer allocates its reply head: the `ingress-pin` row (acked, 4 KiB and 64 KiB) goes from
  1 allocation / 89 B to **0 / 0 B**, and `ingress-copy` (16 B) from 2 / 189 B to 1 / 100 B, its
  value block (counted with `kSlabPool = false`, where every block is an `operator new`). The
  reply bytes do not change. Callers that pass nothing are unchanged.
- **`graph::path_key_t::try_make`: a name longer than the key's 16 inline bytes is drawn from
  an injected source ([#1991](https://github.com/avatarsd-llc/libtracer/issues/1991)).**
  `try_make(bytes, src)` copies the bytes into a key and draws the spill block from `src`,
  answering `BACKPRESSURE` when `src` refuses it. Registration names its vertices through it
  from the graph's table source, so a registration takes nothing from the global heap: the
  `reg_escape` probe reads 0 blocks and 0 B per registration (it read one 24 B block), and
  `perf_gate.py` pins it at zero. The spill block keeps its source's address in an 8 B prefix,
  so `sizeof(path_key_t)` stays 24 and `vertex_t` is unchanged. The span constructor and the
  copy now draw from `mem::table_source()` and from the original key's source, in place of
  `new[]`; a refusal there stops the node (`mem::exhausted_at_init`), as for `vertex_t`'s
  constructor.

- **`mem::chunked_map_t`: a failable sorted map in fixed-size leaves
  ([#1886](https://github.com/avatarsd-llc/libtracer/issues/1886)).** `mem_chunked_map.hpp`. The
  entries of `sorted_map_t`, kept in key order across leaves of at most `LeafEntries` (default 64)
  entries, indexed by a sorted array of leaves; every block comes from the injected source. A
  lookup is two binary searches, and an insert or erase moves at most one leaf plus, on a leaf
  split, one index slot. A key range is walked by `pos_t` (`lower_bound`, `next`, `at`,
  `end_pos`) and erased by `erase_if`, which gives emptied leaves back except the last one a
  drained map keeps. An insert the source refuses changes nothing. The graph's propagate-sweep
  sets (`pending_`, `unconditional_`) move onto it, so a marking `assign` no longer moves the
  whole set under the sweep lock.

- **`libtracer/core/path_pair.hpp` — the RFC-0029 PAIR element codec.** `path_pair_t` (the
  `(index, generation)` pair), `kPathPairRecordBytes` (11), `path_pair_record_valid`,
  `path_pair_store` / `emit_path_pair` (writer), `path_pair_load` / `path_pair_at` (reader).
  Constexpr and allocation-free; the emitter appends to a caller's core byte array (`mem::bytes_t`).
- **`libtracer/core/pair.hpp` — one shared PAIR type
  ([#1700](https://github.com/avatarsd-llc/libtracer/issues/1700)).** `tr::wire::pair_t` (the
  owner-issued `(u32 index, u32 generation)`), `kPairBytes` (8) and its little-endian
  `pair_load_le` / `pair_store_le`. `graph::vertex_slot_t`, `wire::path_ref_element_t` and
  `wire::path_pair_t` are now aliases of it, so a value moves between them without a
  conversion. `net::peer_handle_t` and `net::kPeerNameChars` are defined here too, the handle as
  a distinct type derived from the PAIR, so `op_resolve.hpp` no longer includes the net plane's
  `peer_handle.hpp` (which keeps `kSolePeerHandle` and includes this header).
- **`wire::emit_path_ref_head`: the head of a bound list that grows by one element at its
  front ([#1798](https://github.com/avatarsd-llc/libtracer/issues/1798)).** It writes the 4-byte
  `PATH_REF` / `PATH_REF_REVERSE` header and the leading element into exactly 12 bytes, with the
  length covering the elements the caller places after them, and returns nothing because it
  cannot fail. The terminus's mint answer and the reverse route it stores are both written
  through it, so the two `emit_path_ref_into` result checks there, which could never fail, are
  gone. No wire byte changes.
- **`tr::init_fault_t` and the `config_t::fault_sink_t` binding (`init_fault.hpp`)
  ([#1885](https://github.com/avatarsd-llc/libtracer/issues/1885)).** Core no longer writes the
  setup-time sizing message (a source or the vertex ceiling refusing `graph_t`, `register_vertex`
  or `register_child_type`) to `stderr` itself: it hands an `init_fault_t` to
  `config_t::fault_sink_t::report` and aborts when that returns. The default,
  `tr::stderr_fault_sink_t`, prints the same line as before; a target without stdio binds
  `tr::silent_fault_sink_t` or its own type in `libtracer/config_override.hpp`.
- **`mem::bytes_t` forms of `wire::emit_header`, `emit_tlv`, `emit_name` and `emit_value_le`
  ([#1885](https://github.com/avatarsd-llc/libtracer/issues/1885)).** Same bytes as the
  `std::vector` forms; each returns `false` and leaves the array unchanged when its source
  refuses.

- **`handlers_t::on_app_field_read`: an on-demand read seam for app fields
  ([#1878](https://github.com/avatarsd-llc/libtracer/issues/1878)).** A field read could answer
  only the bytes a field write stored, so an owner that keeps a field's state in its own struct
  (restored at startup, changed by another subsystem) had reads return the last client write.
  The seam takes the field's key and returns `std::optional<value_ref_t>`: a value (the field's
  TLV, minted with `value_ref_t::copy`) answers the read, and `std::nullopt` declines, so the read
  falls through to the stored bytes or `NOT_FOUND`. It serves the named
  `:settings.app.<name>` read, locally and over a link, and every field the `:settings` and
  `:settings.app` container reads list. It runs on the reader's thread with no vertex lock held,
  after the READ gate, never for a `wo` field, and nothing it returns is stored. New alias
  `app_field_read_hook_t`. The seam rides the graph's admission declaration node, so a vertex
  that installs none pays nothing; `sizeof(handlers_t)`, the registration input, grows 96 → 112 B.
  A client write the admission filter refuses was already never stored; a write the apply seam
  receives but does not adopt is stored, and with this seam installed a read answers the owner's
  value instead of it. The read semantics are RFC-0010 Amendment 4. A registration whose
  declaration node the table source refuses answers `BACKPRESSURE`, as for the admission filters.

- **Core-container spellings of the public `std` signatures: the expand step of "no owning std
  type crosses the core public API"
  ([#1781](https://github.com/avatarsd-llc/libtracer/issues/1781), ADR-0083 Decision 11).**
  Each sits beside the `std::vector` / `std::string` form it replaces, writes the same bytes,
  and reports a refused allocation by value instead of throwing. The `std` forms are listed
  under *Deprecated* below.
  - Wire emitters into `mem::bytes_t&`, each `[[nodiscard]] bool`, beside the #1885 forms of
    `wire::emit_header`, `emit_tlv`, `emit_name` and `emit_value_le`: `emit_trailer_ts`,
    `emit_path_ref`, `emit_path_escape`, `emit_path_label`, `emit_path_element`,
    `emit_path_labelled`, `emit_batch`, `emit_batch_time`, `emit_batch_offsets`, and
    `detail::append_le`.
  - `wire::encode(const tlv_t&, mem::bytes_t&)`: the whole frame is sized first, so a refusal
    appends nothing.
  - `rope_t::to_iovec(std::span<std::span<const std::byte>>)` and the same on `value_ref_t`:
    scatter-gather into caller storage. They fill what fits and return the link count.
  - `graph::encode_acl(aces, mem::bytes_t&)` and `graph::parse_acl(node,
    mem::block_array_t<ace_t>&)`, which answers `BACKPRESSURE` when the table is refused.
  - `net::conn_spec_t::bytes(mem::bytes_t&)`.
  - `graph_t::read_subscribers(v, mem::block_array_t<view_t>&, caller)` and
    `graph_t::drain_unflushed(v, mem::block_array_t<value_ref_t>&, gap)`. The table comes from
    the array's own source.
  - `vertex_t::edge_sources(mem::block_array_t<view::view_t>&)` and
    `vertex_t::drain_unflushed(mem::block_array_t<value_ref_t>&, gap)`: the vertex-level forms
    the two graph overloads above call.
  - **`graph_hooks_t::subject_lookup`** (`subject_lookup_fn_t`): the subject resolver writing
    the token into a `mem::bytes_t` the ACL gate owns, instead of returning a
    `std::vector`. The gate's buffer is a 64-byte stack frame that spills to the graph's table
    source, so a gated operation no longer allocates for its subject. It takes precedence over
    `subject_resolver` when both are installed. A `subject_resolver` alone still gates with the
    same decisions, through an adapter that copies its vector into the gate's frame: one extra
    slot read and copy per gated operation (about 8 ns on the `acl-inherit-d4` row) until the
    caller moves to `subject_lookup`. `graph_t::hooks()` hands back what was installed, never
    the adapter.
- **A public-std ratchet in CI ([#1781](https://github.com/avatarsd-llc/libtracer/issues/1781)).**
  `tools/check_public_std.py` counts every owning `std` type in the installed headers
  (comments and strings excluded) against `tools/public_std_baseline.json`, which names the
  step that removes each. A count may only go down, and #1781 closes at zero except for the
  `path.hpp` storage of `path_t` / `field_path_t`, which RFC-0029 S2 owns and which stays.

- **`slab_class_stats_t::rounding`: the bytes a size class's live blocks lose to rounding up
  ([#1646](https://github.com/avatarsd-llc/libtracer/issues/1646)).** The class size less what
  each request asked, summed over the blocks `slab_pool_t::try_alloc` handed out; compiled only
  with `kInstrumentCounters`, so a default build's pool and code are unchanged. The
  `pool_source_t` documentation no longer calls its demand "nearly degenerate" without
  qualification: that holds where the application chooses the sizes. Where a peer does, put a
  `slab_pool_t` in front of the `pool_source_t` (its root), which rounds into the one
  size-class table and keeps the bound; `pool_source_t` gets no rounding mode of its own.
- **`wire::path_label_record(label)` (`path_label.hpp`) and `wire::store_path_segment(out,
  seg)` (`packed_path.hpp`) ([#1779](https://github.com/avatarsd-llc/libtracer/issues/1779)).**
  These are fixed-buffer forms of `emit_path_label` and `emit_path_segment`, with the same
  bytes and no vector. `store_path_segment` measures when `out` is empty.

- **`graph_t::trim_tables()`
  ([#1778](https://github.com/avatarsd-llc/libtracer/issues/1778)).** Releases the free slabs
  of a default graph's own table sub-pool; a no-op on a graph with an injected root.

### Changed

- **One error-reply spelling: a `kind=ERROR` reply's payload is `STATUS{ERROR}`
  ([#1983](https://github.com/avatarsd-llc/libtracer/issues/1983)).** Spec erratum, no API or
  byte change. reference/05 §`0x08` also admitted a bare `ERROR` as that payload, which no core
  ever emitted or read; the RFC-0004 erratum of 2026-10-08 removes it. A reader MUST NOT read an
  error code or `tr::` path from a bare `ERROR` payload; the reply stays `kind=ERROR`. The new conformance vector
  `fwd/reply-error-bare-ignored` pins that in the C++, Rust and TypeScript suites.
- **A bus peer's arrival re-tenants its name: the router reclaims what the name's previous
  holder left before the new session can subscribe
  ([#1609](https://github.com/avatarsd-llc/libtracer/issues/1609)).** The notifier
  `fwd_router_t::add_child` installs behind `bus_link_t::set_peer_up_notifier` now runs the
  departure reclaim for the peer's name (anchor retire, `link_down`'s edge eviction, label and
  await release, the slot's cached link token) and then registers the anchor. A transport that
  recycles names (`p<slot>`) fires arrival once per new session and before delivering its first
  frame, so the edges under a peer name are always the current holder's, even when the
  predecessor's departure never reached the router. Before, those edges stayed filed under the
  live name, and an integration sweeping them by name could not tell them from the successor's.
  When the departure already ran, the extra work finds nothing. A duplicated arrival for a
  session that never left now re-tenants it (bumps its anchor and drops its edges) instead of
  keeping the anchor; no in-tree transport fires one. No signature changes, and `edge_view_t`
  is unchanged.
- **A UDP link's borrowed-path receive scratch is bounded by its rx backend (#1783).** The
  scratch drawn from `memory.state` for a span receiver was sized from `max_frame` alone, so a
  link with a 1,536 B pool as its rx backend still drew 64 KiB there, which a static arena of
  32 KiB refuses, dropping every datagram. It is now one byte past the smaller of `max_frame`
  and the backend's `max_segment_size()`, and a datagram longer than either is refused whole
  (`malformed_rx`), never truncated. The default rx backend reports no bound, so a link on it
  is unchanged.

- **The host size-class ladder has a class for a 64 KiB payload's segment
  ([#1990](https://github.com/avatarsd-llc/libtracer/issues/1990)).** The default
  `kSizeClasses` topped out at 65536 B, the largest payload, so a 64 KiB value's one-block
  segment (payload plus its 48 B header) fell past the last class to the root at about twice
  the cost of a classed draw. `size_class_ladder_t` takes an optional fourth parameter,
  `Header`, which appends one row of `Top + Header` bytes (default 0, no row: existing
  spellings are unchanged), and the default table is now `size_class_ladder_t<16, 8, 65536,
  48>`: 81 rows, the last 65584 B. Measured on bench-local (best of 5 interleaved rounds):
  `seam-values` 65552 B 17.8 -> 7.2 ns, `seam-tables` 65552 B 17.4 -> 16.0 ns, and a 64 KiB
  `lkv-alloc-heap` segment 18.7 -> 8.4 ns; 16 KiB and 64 KiB requests unchanged within noise.
  The host root's static storage grows by 192 B (one class row in each of the three
  sub-pools) and a thread's value cache by 8 B; startup RSS is unchanged, because a class
  draws its first slab on its first request. The ESP-IDF component binds `kSlabPool = false`
  and never reads the table, and the Cortex-M0 sentinel's footprint is byte-identical.

- **The intrusive refcount skips its locked RMW while the process is single-threaded
  ([#1912](https://github.com/avatarsd-llc/libtracer/issues/1912)).**
  `view::detail::ref_count_t`'s native binding tests glibc's `__libc_single_threaded` first,
  as `std::shared_ptr` does, and updates the count with a plain load and store while no second
  thread has ever started. Segments, the subscription cold half and the target key all use it.
  Where the C library publishes no such flag (newlib, musl) the count is always atomic.
- **A value-less `HANDLER` vertex costs 56 B less heap at registration
  ([#1640](https://github.com/avatarsd-llc/libtracer/issues/1640)).** The `:acl` state (the two
  ACE lists and the cache word) moved off `vertex_ext_t` into a lazily allocated `acl_state_t`,
  drawn on the first `:acl` write, and the STREAM drain cursor `appended_since_flush` moved into
  the ring block it counts. `sizeof(vertex_ext_t)` drops from 104 B to 48 B on a 64-bit host and
  from 72 B to 28 B on rv32, so every ext-bearing vertex that never carries an `:acl` is smaller:
  a `HANDLER` with only `on_read` / `on_write` now draws 96 B (two blocks) over a plain leaf,
  down from 152 B, and an app-field table adds the same saving. A describe table installed
  BORROWED (`vertex_policy_t::app_fields` from a `static` array) still adds only its 64 B group
  block and no declaration bytes. `sizeof(vertex_t)` and `sizeof(edge_view_t)` are unchanged.
  `vertex_ext_t`'s members are not API; no signature or wire byte changes.
- **A `STREAM` declared `retention_t::NONE` draws no extension block
  ([#2001](https://github.com/avatarsd-llc/libtracer/issues/2001)).** Registration drew
  `vertex_ext_t` for every `STREAM` by role, even one whose policy keeps no ring. The block now
  comes from the retention policy: `retention_t::N` (the `STREAM` default) draws it, as
  `set_policy` already did, and a `STREAM` registered with `{.retention = retention_t::NONE}`
  and no fields, ring source or threshold costs what a plain leaf costs: 48 B and one block
  less per vertex on a 64-bit host, 28 B (plus the allocator's header) on rv32. A
  `STORED_VALUE` declared `NONE`, at registration or through `set_policy`, already drew
  nothing, and `retention_only_vertex_heap_test` now pins both. A field table declared later
  draws the block then. A default `STREAM` is unchanged. `sizeof(vertex_t)` and
  `sizeof(vertex_ext_t)` are unchanged; no signature or wire byte changes.

- **The TCP and WS servers clear their delivering session after each frame
  ([#1915](https://github.com/avatarsd-llc/libtracer/issues/1915)).** `inbound_peer()` on a
  `slot_server_t` names a session only while that session's frame is being delivered; outside a
  delivery it answers the default (invalid) handle. The WS server also clears it on the paths
  that record a session and then do not deliver (a shed message, a fragment mid-message, an
  over-cap reassembly). No signature, frame handling or wire byte changes.

- **`hazard_slot_t` nodes come from their own node class, not the global heap
  ([#1782](https://github.com/avatarsd-llc/libtracer/issues/1782), ADR-0083 Decision 8).** A
  publish that finds its participant's free list empty draws a 16-byte node from one fixed-size
  class of 4 KiB slabs, process-wide like the hazard domain, instead of calling
  `new (std::nothrow)`; a node freed past the free list's bound goes back to it. The platform heap
  sees whole slabs only. No API changes, and a build that binds `single_writer_slot_t` (the
  default) links none of it. A test that starved the node draw by replacing the nothrow
  `operator new` now does it through the fault-injection probe (`tr::detail::probe_fail_hook`,
  refusing `sizeof(detail_hp::node_t)`).

- **The remaining record builders stage on core arrays
  ([#1781](https://github.com/avatarsd-llc/libtracer/issues/1781)).** The graph's other
  builders moved with #1885; this finishes the set. The wire `:subscribers[]` read lists into a
  `mem::block_array_t` and the `:acl` read encodes into a `mem::bytes_t`, each over a stack frame
  that spills to the graph's table source, so a short record allocates nothing and a refused
  spill answers `BACKPRESSURE`. The bytes are unchanged.
  - The vector `wire::encode`, `graph::encode_acl(aces)` and `net::conn_spec_t::bytes()` are
    now the core-array form plus one copy, so each encoding has one body.
    `conn_spec_t::view()` and `net::conn_remove` build on a core array.
  - The ESP `full_node` and `pin_bench` examples build their frames on core arrays.

- **Two graph inputs take views
  ([#1781](https://github.com/avatarsd-llc/libtracer/issues/1781)).** Both are
  source-compatible: an argument that compiled before still does.
  - `graph_t::subscribe_wire` takes `link` and `caller` as `std::string_view` (they were
    `std::string` by value). The net plane no longer builds a `std::string` per wire
    subscribe to call it.
  - `graph_t::register_vertex_key` takes `key` as `std::span<const std::byte>` (it was a
    `std::vector` by value). The descent never kept the argument.
  - `path_key_t`'s `const std::vector<std::byte>&` constructor is gone: the span constructor
    binds the same arguments.

- **The graph core draws its own state from the graph's table source
  ([#1778](https://github.com/avatarsd-llc/libtracer/issues/1778), ADR-0083).** The vertex
  tree, the vertex index, the link index, subscriber edge tables, the seam park, the creation
  catalog, the identity record, the payload-right and admission lists and the propagate-sweep
  sets now live in core containers over `graph_t::table_source()` (on a default graph, a
  table sub-pool of the graph's own, so independent graphs share no pool lock and no slab;
  the injected root otherwise), not in `std` containers on the global heap.
  Every growth site is failable: a refusal answers `BACKPRESSURE` and leaves nothing
  half-made. A refused `try_register_vertex` leaves an unregistered placeholder, and that
  includes a refusal at the UNCONDITIONAL sweep-set entry, which a registration used to drop
  and answer success with the vertex left IF_NEWER
  ([#1920](https://github.com/avatarsd-llc/libtracer/issues/1920)). A refused
  `retire` changes nothing. A refused `set_policy` changes no member: it draws every block
  first, then lands the delivery mode with its sweep-set entry, and only then applies the
  members ([#1883](https://github.com/avatarsd-llc/libtracer/issues/1883)). At setup,
  `register_vertex`, `register_child_type` and the constructor abort when the source runs
  dry, and print the call, the source name and the bytes it was refused to `stderr` first
  (ADR-0056 amendment). Migration:
  - `graph_t::register_child_type(std::string, child_factory_t)` →
    `register_child_type(std::string_view, child_factory_t)`. Source-compatible for every
    string argument.
  - `graph_t::for_each_vertex` returns `bool`: `false` when the table source refused the
    snapshot, in which case the callback ran for nothing. Callers that ignore the result are
    unchanged.
  - `vertex_t` setters take the source their blocks come from and return `[[nodiscard]] bool`
    (`false` = refused, nothing installed): `set_acl(aces, tables)`,
    `set_app_fields(table, tables)`, `set_app_fields_static(table, tables)`,
    `set_retention(r, depth, tables)`, `set_ring_source(src, reliable, tables)`,
    `set_share_threshold_bytes(bytes, tables)`. Pass `graph.table_source()`, or
    `tr::mem::table_source()` for a free-standing vertex.
  - `vertex_t::fill(role, handlers, src)` and `vertex_t::add_child(vertex_t*, src)` (which now
    adopts a raw block from `src`, not a `std::unique_ptr`) return a refusal by value
    (`false`, `nullptr`). The `vertex_t` constructor takes an optional trailing
    `block_source_t&` (default `tr::mem::table_source()`).
  - `vertex_t::app_field_store` returns `result_t<void>` (`SCHEMA_NOT_FOUND` when the field
    is undeclared, `BACKPRESSURE` when the table source refused the bytes), not `bool`.
  - `vertex_t::ring_admit` takes its drop report by reference (`store_drops_t&`), not a
    nullable pointer.
  - `vertex_t::add_edge(s, latch, tables)`, `vertex_t::ring_take_t(src)`, and
    `alloc_edge_pub(src, n)` / `destroy_edge_pub(src, p)` name the source their blocks come
    from.
  - `link_index_t` is built over a source (`link_index_t(block_source_t&)`). The
    `set_entry_resource` pmr door is gone, and `index_vertex` returns `[[nodiscard]] bool`.
  - `app_field_table_t` and `app_field_group_t` are built over a source, and the table is
    move-only. `owned_slots` and `backing` merge into one `owned` block (the slot array, then
    the name and descriptor bytes), and `values` is a lazily drawn `mem::bytes_t` array, one
    per slot (null until the first retained write).
  - New in `tr::mem`:
    - `block_array_t::append`, `block_array_t::resize_for_overwrite` and a ranged
      `block_array_t::erase_at(i, n)`.
    - `sorted_map_t::at`, `sorted_map_t::erase_at`, and a public `sorted_map_t::lower_bound`.
    - `bytes_t`, `assign_bytes`, `as_span`, `bytes_less_t`, `make_in` / `drop_in`,
      `block_ptr_t` / `make_block`, and `exhausted_at_init`.
  - `wire::emit_path_segment` gains `mem::bytes_t&` overloads.

### Deprecated

- **The `std` spellings the #1781 expand step replaced
  ([#1781](https://github.com/avatarsd-llc/libtracer/issues/1781)).** They are removed by the
  contract step; nothing is marked `[[deprecated]]` meanwhile, so no build warns. Migration:
  - `wire::emit_*(std::vector<std::byte>&, …)` and `detail::append_le(std::vector&, …)` →
    the same call on a `mem::bytes_t`, checking the `bool`. Reserve the record's size first
    and only a refused reservation can fail.
  - `std::vector<std::byte> wire::encode(tlv)` → `wire::encode(tlv, out)`; an empty vector
    meant "refused", the `false` return means the same.
  - `rope_t::to_iovec()` / `try_to_iovec(std::vector&)` (and on `value_ref_t`) →
    `to_iovec(span)` over a stack array or a `mem::block_array_t` sized to `link_count()`.
  - `encode_acl(aces)` → `encode_acl(aces, out)`; `parse_acl(node)` →
    `parse_acl(node, table)`.
  - `conn_spec_t::bytes()` → `bytes(out)`.
  - `graph_t::read_subscribers(v, caller)` and `drain_unflushed(v, std::vector&, gap)` → the
    `mem::block_array_t` overloads.
  - `vertex_t::edge_sources()` → `edge_sources(out)` over a `mem::block_array_t<view::view_t>`;
    it returns `false`, leaving `out` empty, when the array's source refuses the table.
  - `vertex_t::drain_unflushed(std::vector<value_ref_t>&, gap)` →
    `drain_unflushed(mem::block_array_t<value_ref_t>&, gap)`; the count it returns is unchanged.
  - `graph_hooks_t::subject_resolver` → `subject_lookup`: append the token to `out` and
    return `{}`, or return the same error as before.
  - `key_view_t::split_levels(std::vector&)` → `for_each_level(emit)`, which allocates nothing.

### Breaking

- **The MCU default root is a static arena, with no heap behind it
  ([#1783](https://github.com/avatarsd-llc/libtracer/issues/1783), ADR-0083 Decision 4).** On a
  build whose `config_t::kSlabPool` is `false` (the ESP-IDF component binds it), the root a
  `graph_t` takes when it is handed no source used to be the platform heap. It is now
  `tr::mem::mcu_root()`: one static array of the new trait `kArenaBytes` (default 32,768) in
  `.bss`, carved into the classes of `kSizeClasses`, with value, table and net sub-pools derived
  from it as on the host. `tr::mem::default_root()`, `value_source()`, `table_source()`,
  `net_source()`, `net_backend()` and the per-value `heap_backend()` all draw from it there.
  - **What changes for an MCU application.** The default RAM is reserved at link time and fixed:
    the arena never shrinks, and a block a class returns is reused by that class only. An
    exhausted arena refuses: a write answers `BACKPRESSURE`, and a registration at init aborts
    naming the sub-pool and the bytes it needed. A request larger than the last class is carved
    at its own size and reused only at that size. The `:stats.mem.values`, `.tables` and `.net`
    seams, which answered `SCHEMA_NOT_FOUND` there before, now report the sub-pools. The host
    default (`kSlabPool` `true`) is unchanged.
  - **Migration.** Size the arena: `static constexpr std::size_t kArenaBytes = …;` in the
    override fragment (on ESP-IDF, `CONFIG_LIBTRACER_ARENA_BYTES`), against the peak the
    `:stats.mem.*` seams report. A UDP link left on the default sources draws its receive
    scratch and each receive segment at the datagram cap, 64 KiB apiece unless its SPEC sets
    `max_frame`; give it its own receive backend or a `max_frame`, or size the arena for it. An
    application that wants the old heap default injects it: `graph_t g(tr::mem::heap_source());`.
  - New: `tr::mem::arena_t`, `arena_pool_t`, `arena_root_t`, `mcu_root_t` and `mcu_root()`
    (`libtracer/core/mem_arena.hpp`), and `default_config_t::kArenaBytes` /
    `tr::mem::kArenaBytes`.
- **`tr::mem::source_allocator_t` and `libtracer/mem_source_alloc.hpp` are removed
  ([#1783](https://github.com/avatarsd-llc/libtracer/issues/1783)).** The std-`Allocator`
  adapter over a block source threw on exhaustion, and nothing in core used it once the core
  containers replaced its sites (#1776, #1778). Migration: hold the elements in a
  `tr::mem::block_array_t` over the same source (failable growth, by value), or, in host-only
  code that keeps a std container, `std::pmr` over `tr::mem::source_resource_t`
  (`libtracer/core/mem_source_pmr.hpp`), which stays as host interop.
- **A write to a missing vertex is refused by default, and a parent opts in with a creation
  hook ([#1945](https://github.com/avatarsd-llc/libtracer/issues/1945), RFC-0030 §7).** A data
  write whose target, or an intermediate level, does not exist answers `NOT_FOUND` and creates
  nothing, whatever its origin: `graph_t::write(const path_t&, …)`, a remote `FWD{WRITE}`, or a
  branch write's landing site. The local `mkdir -p` walk is gone, and with it RFC-0005
  Amendment 1's local/remote asymmetry.
  - `graph_t::ensure_vertex` is removed. Register the vertex (`try_register_vertex`,
    `register_vertex_key`), or install a creation hook on its parent.
  - New `graph_t::set_creation_hook(parent, creation_hook_t)` and the `creation_hook_t` type.
    On a miss below a hooked parent, the parent's `CREATE` right is checked for the writer
    (`PERMISSION_DENIED`; neither the hook nor the payload is touched, so a denied writer draws
    nothing), then the hook is shown the missing child's key, the writer's subject and the
    payload, and registers the child itself or refuses (`NOT_FOUND`). Any other status the hook
    answers, such as `BACKPRESSURE`, passes through to the writer (RFC-0030 §7.2 erratum). A
    level the hook created is the parent of the next.
  - New `graph_t::find_or_create(key, caller, payload)`: the resolve-or-create step for a
    fieldless data write, the only request that may create; the remote terminus calls it. A
    read or a `:field` write to a missing vertex is a plain `NOT_FOUND`, and never reaches a
    hook or the `CREATE` gate.
  - New compile-time policy `config_t::kCreationHooks`, **`false` on every profile**. Off, no
    vertex has a hook slot, every miss refuses and draws nothing, and `set_creation_hook`
    answers `SCHEMA_NOT_FOUND`. Turn it on with `static constexpr bool kCreationHooks = true;`
    in `libtracer/config_override.hpp`. The core test preset turns it on.
  - The `graph_write_creates` example is now `graph_creation_hook`.
- **`target_key_t` is drawn from the graph's table source
  ([#1912](https://github.com/avatarsd-llc/libtracer/issues/1912)).** It was a
  `std::shared_ptr<const std::vector<std::byte>>`, two platform-heap draws per path-target
  admission outside the seam; it is now an intrusive handle over one block of the source (the
  count, the source and the key bytes). `*key` is a `std::span<const std::byte>` rather than a
  vector. `try_make_target_key(src, key)` takes the source and a span instead of a vector it
  moved from, and answers null when the source refuses, so the vector built outside the probe
  is gone. The handle keeps the `shared_ptr`'s width, so `sizeof` of `subscriber_t`,
  `edge_view_t` and `pub_edge_t` is unchanged.

- **The graph core's remaining global-heap draws move onto the table source
  ([#1885](https://github.com/avatarsd-llc/libtracer/issues/1885)).**
  - `subscriber_remote_t::link` and `caller` are `mem::string_t`, and the record is built over a
    source: `subscriber_remote_t(src)`. `subscriber_t::ensure_remote(src)` takes the source and
    returns a pointer, `nullptr` when it refuses.
  - `vertex_t::snapshot_edges` takes its overflow buffer as `mem::block_array_t<edge_view_t>&`.
    `graph_t::fan_out` builds it over a frame on the publishing call's stack first and the table
    source past it; the per-thread overflow vector is gone.
  - `wire::path_key` returns `std::optional<std::span<const std::byte>>`, borrowed from the PATH
    node, instead of copying the key into a `std::vector`.
  - A subscribe whose target key cannot be held, or whose cold half the table source refuses,
    answers `BACKPRESSURE` (it was refused as `TYPE_MISMATCH`, or admitted without its
    `delivery_compact` opt-in, before).
  - `:children`, `:schema`, `:settings`, `:settings.app`, `:stats` reads, `set_identity` and the
    local target `subscribe` stage their TLVs on the table source or a stack frame over it, and
    answer `BACKPRESSURE` when it refuses.

- **The bound spelling of a `dst` is a `PATH` of PAIR elements; a `PATH_REF` (`0x14`) is no
  longer an address ([RFC-0029](../../docs/spec/rfcs/0029-one-path-primitive.md) slice S1).**
  An owner-issued `(u32 index, u32 generation)` pair now rides INSIDE a canonical `PATH` as the
  escape record `00 16 08 <idx LE><gen LE>` (11 bytes), and every node runs RFC-0029 §6 on a
  PAIR head: dereference it (bounds, generation, registered), then a connection vertex with a
  tail is a HOP (the head is consumed, the tail forwarded, `src` grown canonically), a last
  element is the TERMINUS (the same `apply_op` the NAME spelling reaches; a connection vertex
  named last reads its own facets), and any other vertex with a tail is refused. Observable:
  - A `dst` spelled as a `PATH_REF` is refused `tr::path::invalid` at the router and at the
    terminus, and never applied. The RFC-0024 vectors `fwd/fwd-bound-forward`,
    `fwd/fwd-bound-forwarded` and `acl/bound-vs-canonical-{allow,deny}` remain codec vectors
    only (retired by S2).
  - A refused PAIR is **answered** `tr::path::not_found` (stale or saturated generation, index
    out of range, retired vertex, a hop with no egress or denied by its `:acl`); RFC-0024's
    bound hop dropped these silently. A tail below an ordinary vertex answers
    `tr::path::invalid`, below a bus mount `tr::path::not_found`.
  - `fwd_router_t::bound_dispatch` returns its `dst` spelled as PAIRs (`4 + 11 × (H − 1)`
    bytes), and the reverse-list delivery leg and `vertex_t::evict_route_edges` store and match
    the PAIR spelling.
  - A PAIR is authorized where the NAME spelling of the same hop is: a hop at the connection
    vertex it names, and a last element naming a bus session's anchor at that session's
    mount connection vertex as well as at the anchor (`fwd_router_t::name_hop_allows`, the
    gate the NAME hop runs). On a graph that enforces an ACL, a mount with no connection
    vertex refuses such a PAIR, as it refuses the NAME spelling.
  - `path_element_kind_t` gains `PAIR` (kind `0x16` at length 8; length 4 stays the RFC-0027
    `LABEL`, any other length is `MALFORMED`), and `path_element_census_t` gains `pairs`.
  - `net::peer_handle_t` derives from the shared `wire::pair_t` (above) instead of declaring
    its own two fields. Positional and copy initialisation are unchanged; a designated
    initialiser must now name the base: `peer_handle_t{wire::pair_t{.index = i, .generation = g}}`.

- **One FWD header parse per hop: `rebuild_fwd_forward` takes the peek's `fwd_pre_t`
  ([#1794](https://github.com/avatarsd-llc/libtracer/issues/1794)).** `fwd_frame_view.hpp`:
  `rebuild_fwd_forward(cur, pre, mount_tlv, extra_seg, mint_fn, reverse_mint_fn,
  reply_label)` reads the leading headers from `pre` and applies `pre.strip_at` as given,
  refusing a strip past the `dst`. The `strip_k` parameter, the `pre == nullptr` self-parsing
  arm and the single-NAME `rebuild_fwd_forward(cur, inbound_name)` overload are removed; call
  `peek_fwd_dst_any` (or `peek_fwd_dst`) first and set `strip_at` from the descent, as the
  router does. `fwd_pre_t::dst_ref` and `dst_to_path` are replaced by `dst_type`, the type the
  shrunk `dst` is headed with. `fwd_dst_kind_t::EMPTY` is new: a canonical `PATH` with no
  records, which the peek now fills `pre` for. On a `NONE` answer the peek still fills the op
  fields when the frame has an op VALUE. `stack_writer_t::header_bare` and `header_path` are
  merged into `header_route(type, body_len)`, and `stack_writer_t::header_bytes(body_len)`
  reports a header's width. `rebuild_reply_mint` and `rebuild_request_reverse_mint` return
  `void`; the caller sizes the body from `fwd_rebuild_t::mint` and `ref_body_len`. The bytes
  on the wire are unchanged.
- **`handlers_t::on_app_field_admit` receives the writer's `write_ctx_t`
  ([#1832](https://github.com/avatarsd-llc/libtracer/issues/1832)).** The app-field admission
  filter was handed the field key and the written TLV only, so it could not see who wrote or
  which link the write arrived on, while `on_admit` and `on_write` see both (#1650). It now
  takes the same context by `const&`: `write_ctx_t::subject` is the subject the ACL gate ran on,
  and `write_ctx_t::link` is the arrival link's `(kind, role)`, null for the owner's own write.
  `app_field_admit_hook_t` is now
  `hook_t<result_t<view_t>(std::string_view, const view_t&, const write_ctx_t&)>`; the hook stays
  a non-owning `{fn, ctx}` pair. A field write through
  `graph_t::write(vertex_handle_t, const field_path_t&, rope_t, caller, link)` now hands
  `caller` and `link` to the filter. Nothing else changes at run time. **Migration:** add a
  trailing `const write_ctx_t&` parameter to every `on_app_field_admit` callable; a filter that
  ignores it leaves the parameter unnamed.
- **`mem::poly_ptr_t<T>` and `mem::make_poly<T>(src, args...)`
  ([#1780](https://github.com/avatarsd-llc/libtracer/issues/1780)).** The failable
  `std::make_unique` for an object that is owned through a base type. It records the block's
  size and alignment, so a derived link is returned to its `block_source_t` at the shape it
  was drawn with. An empty owner means the source refused.

- **`link_memory_t::state`
  ([#1780](https://github.com/avatarsd-llc/libtracer/issues/1780)).** The link's
  connection-state store: a server's slot table and sessions, handshake and receive buffers,
  the UDP receive scratch, the QUIC endpoint object and the WebTransport stream-context table.
  Defaults to the net sub-pool. It is separate from `io` (the egress store), so a bound on
  in-flight egress never caps how many peers can connect.

- **`mem::block_array_t<T>::erase_front(n)`
  ([#1780](https://github.com/avatarsd-llc/libtracer/issues/1780)).** Drops the first `n`
  elements and keeps the rest at the front, in order, without allocating. A stream buffer or a
  FIFO table uses it to compact. For a trivially copyable `T` it is one `memmove`.

- **The transports allocate through the one allocation seam
  ([#1780](https://github.com/avatarsd-llc/libtracer/issues/1780), ADR-0083).** tcp, udp,
  ws, can, quic, webtransport and the self-heal engine no longer hold a `std::vector`,
  `std::string`, `std::unique_ptr`, `std::function` or a bare `new`. Every growth site draws
  from a `block_source_t`, and a runtime refusal sheds the frame or the peer and counts it.
  An init-time refusal is a sizing bug and aborts with the source's name (ADR-0083 Q7). The
  per-connection RAM census is unchanged or smaller.
  - `transport_factory_t` is now
    `inline_fn_t<result_t<transport_ptr_t>(const conn_settings_t&, const tlv_node_t*, block_source_t&)>`,
    and `transport_ptr_t` is `mem::poly_ptr_t<transport_t>`. **Migration:** a registered
    factory takes the third `block_source_t& src` argument and builds its link with
    `make_transport<T>(src, ...)` (or `mem::make_poly<T>(src, ...)`), answering
    `BACKPRESSURE` when it comes back empty. `make_checked<T>(src, args...)` takes the
    source first.
  - `can_transport_t` takes its link as `mem::poly_ptr_t<can_link_t>`.
    `transport_can_config_t::reasm_mr` is replaced by `reasm_src` (a `block_source_t*`; null
    means the net sub-pool), and `path` is a `std::string_view`.
    `can_transport_factory(reasm_src, rx_backend)` takes the source.
    `learned_binding(id, path_out)` copies the path into a caller buffer.
    **Migration:** build the link with `mem::make_poly<my_link_t>(src, ...)` in place of
    `std::make_unique`, and pass a `block_source_t` where a `memory_resource` was passed.
  - `can::encode_advertise(bytes_t& out, adv)` writes into a failable buffer and returns
    `bool`. `decode_advertise` returns a path that views the input buffer.
    `can_reassembly_t(src, max_groups)` takes a `block_source_t`. Its `add_slice` and
    `set_expected_count` are `[[nodiscard]] bool`, and false means the source refused.
    `can_tx_pool_t(capacity, src)` draws its slots from `src`. **Migration:** keep the
    encoded buffer alive while you read the decoded path, and handle the `false` returns.
  - `ws::encode_frame` (which returned a `std::vector`) is replaced by
    `ws::try_encode_frame(block_array_t<std::byte>& out, op, payload, fin)`, and the vector
    `ws::encode_client_frame` is removed (use `try_encode_client_frame`).
    `decode_frame` and `decode_frame_checked` take a mutable `std::span<std::byte>` and
    unmask in place; `frame_t::payload` is a view into that buffer.
    `ws::accept_key(key)` returns a fixed-size `accept_key_t` (`.view()` gives the text).
    **Migration:** decode from a buffer you own, compare payloads with
    `std::ranges::equal`, and call `.view()` where a string was used.
  - `webtransport_transport_t::session_path(std::span<char> out)` writes the `:path` into
    `out` and returns its full length. `wt_h3::huffman_decode` is replaced by
    `huffman_decode_into` sized with `huffman_max_decoded(n)`, and
    `encode_connect_field_section(out, authority, path)` appends to a caller sink.
    **Migration:** call `session_path({})` for the length, then read into a buffer of that size.
  - The transport constructors take `std::string_view` for host, path and certificate
    arguments in place of `const std::string&`. **Migration:** none for callers that pass
    strings or literals.
  - `self_heal_link_t` takes its raw config as a span plus the source it copies into.
    `liveness_publish_fn_t` is an `inline_fn_t`, and `bus_link_t::peer_visitor_t` is a
    `function_ref_t`. **Migration:** an oversized capture now fails to compile. Capture a
    pointer to the state instead.
  - The ESP-IDF links (`httpd_ws_link_t`, `esp_ws_client_link_t`, `twai_link_t`) are not
    migrated yet. A follow-up issue tracks them.
- **The net plane's own state comes from the seam
  ([#1779](https://github.com/avatarsd-llc/libtracer/issues/1779), ADR-0083).** The router's
  registry slots, receiver contexts, bus-mount token caches and interned link kinds, its
  origin-side scratch, and the `tx_handoff_t` ring no longer use `std::string`,
  `std::vector`, `std::deque` or `std::make_unique`. They draw from the router's label plane
  (`router_planes_t::label_src`, the net sub-pool by default), or from the source the
  `tx_handoff_t` is given. A refusal is the call's ordinary failure answer: `add_child`
  returns `false` with nothing registered, `bound_dispatch` / `label_dispatch` return
  `nullopt`, `adopt_binding` / `adopt_path_label` return `false`, and a refused handoff ring
  has no slots (`capacity() == 0`, so it drops and counts every overlapping record). Public
  API changes, with migration:
  - `fwd_router_t::add_child(std::string name, …)` and `child_registry_t::add(std::string
    name, …)` take `std::string_view`. Callers compile unchanged.
  - `child_registry_t::child_t::name` is a `std::string_view` and `mount_tlv` a
    `std::span<const std::byte>`, both views of the slot's own text block, valid for the
    registry's life. Compare with `==` or `std::ranges::equal`, not with a vector.
  - `child_registry_t::mount_run_for(name)` is removed. Use
    `child_registry_t::encode_mount_name(name, nullptr)` to measure a mount run and
    `encode_mount_name(name, out)` to write it.
  - `fwd_router_t::bound_dispatch_t::dst` and `label_dispatch_t::dst` are
    `mem::block_array_t<std::byte>`. They are contiguous ranges, so pass them where a
    `std::span<const std::byte>` is taken, and compare with `std::ranges::equal`.
  - `fwd_router_t::session_anchor_id(mount, peer)` returns a `session_anchor_id_t`, a fixed
    buffer that converts to `std::string_view`. An id longer than one packed segment record
    (`wire::kPackedSegMaxBytes`) comes back empty, and the router anchors nothing for it. Write
    `const auto id = fwd_router_t::session_anchor_id(m, p);` where a `std::string` was held.
  - `tr::net::encode_advertise`, `encode_compact`, `encode_handle_nack` (`route_handle.hpp`) and
    `encode_mount_tlv` (`fwd_frame_view.hpp`) are removed from the library. No production
    path called them since #885. They returned owning vectors from the throwing global heap.
    Tests and host tools can include `cpp/core/tests/route_frame_builder.hpp`, which keeps the
    same names and bytes. Production code uses the router's own doors (`advertise`,
    `send_compact`).

## [0.18.1] — 2026-10-07

### Security

The four fixes below close three published advisories:
[GHSA-j8p5-qwx8-fm7c](https://github.com/avatarsd-llc/libtracer/security/advisories/GHSA-j8p5-qwx8-fm7c),
[GHSA-6v3p-95f5-frmw](https://github.com/avatarsd-llc/libtracer/security/advisories/GHSA-6v3p-95f5-frmw) and
[GHSA-rjh7-42fv-fq8f](https://github.com/avatarsd-llc/libtracer/security/advisories/GHSA-rjh7-42fv-fq8f).

### Fixed

- **An ACL check that overlaps a `graph_t::set_hooks` republish now reads the settled hooks.**
  A gated operation that runs while the hooks are being republished waits the publish out
  (`sink_slot_t::get_settled`: a bounded re-read of the slot's generation, yielding every 64
  reads, with no clock and no sleep) and resolves with the settled hooks. A slot that does not
  settle within the bound refuses the caller.

- **Fixed an ACL check on the canonical-string forward hop.** A forwarded operation whose
  `dst` names the next hop as a NAME run is now authorized at that hop's connection vertex
  exactly as the bound and label spellings are (`graph_t::allows`, for the operation's own
  right), so the verdict no longer depends on how the hop is spelled. A refused hop answers
  `NOT_FOUND`. This holds on every mount hop, point-to-point and bus alike. A REPLY and a hop
  on a graph that enforces no ACL are unchanged.
  `graph_t` gains `acl_enforced()`, the one-load test the hop asks first.

- **Fixed an ACL check on the bound delivery into an accepted session.** A one-element bound
  `dst` that names a bus session's anchor is now authorized at the mount's connection vertex
  for WRITE, as the NAME spelling `<mount>/<peer>` is, in addition to the anchor itself. On a
  graph that enforces an ACL, a mount with no connection vertex refuses the delivery.

- **With ACL enforcement on, a link registered without a connection vertex no longer forwards;
  register its connection vertex.** A NAME-spelled hop through such a mount is refused, as the
  bound delivery through it already is.

### Upgrading to 0.18.1

This applies to a graph that enforces an ACL (a subject resolver is installed). From 0.18.1,
every hop through a mount asks that mount's connection vertex for the operation's own right: the
dial's vertex (`/net/<module>/<name>`) or, for an accepted session, the listener's. A subscribe
is a WRITE (an append to `:subscribers[]`), and a delivery into a session is a WRITE, so both
need **WRITE** at the connection vertex they cross. A deployment that granted only READ and
SUBSCRIBE through an inheritable entry on `/net` or `/net/<module>` worked on 0.18.0, and on
0.18.1 loses those subscriptions and deliveries: a refused subscribe answers `NOT_FOUND`, and a
refused delivery into a session is dropped without an answer.

The recommended layout:

- an inheritable READ and SUBSCRIBE grant on `/net`;
- READ, WRITE and SUBSCRIBE on each connection vertex, written after the connection is created;
- no CREATE on `/net/<module>/conn`. Creating a connection through the creator endpoint needs
  CREATE, and removing one needs WRITE, so withholding CREATE there is what stops a remote peer
  from opening connections. Under the default ALLOW-only policy, an entry on the endpoint
  cannot take back a right inherited from an ancestor, so keep WRITE off `/net` and
  `/net/<module>`. A host that binds the full policy (`full_acl_policy_t`) can use a DENY
  entry instead.

There is no graph-root `:acl`. A write to `/:acl` answers `NOT_FOUND` and installs nothing, so
a graph-wide default has to be written on `/net` (or on each top-level vertex) and its result
checked.

## [0.18.0] — 2026-10-05

### Added

- **`fwd_router_t::originate` lets a node issue a forwarded READ, WRITE or append itself
  ([#1645](https://github.com/avatarsd-llc/libtracer/issues/1645)).** Until now a node had to
  build `FWD` bytes and pass them to `on_frame` under a child name that nothing registered.
  `originate(slot, op, dst, payload, reply_to)` builds the frame from the `egress` plane and
  routes it through the same ingress. An append is a `WRITE` whose `dst` ends in `:field[]`.
  The reply goes to the caller-owned `fwd_router_t::origin_t` record, paired by the return
  route. `cancel(slot)` is how the caller's own deadline ends a request; the router reads no
  clock and keeps no per-request state. Replies that match no armed record still go to
  `on_reply`. `fwd_router_t` gains a user-declared destructor that disarms any record still
  armed.

- **`value_ref_t::copy(bytes, source = heap_source())`
  ([#1655](https://github.com/avatarsd-llc/libtracer/issues/1655)).** Mints an inline value
  over a copy of the bytes: one block from the source, through `value_t::make_copy`. It is the
  spelling an `on_read` hook uses for a value it computes. Returns an empty reference when the
  source refuses the block.

- **A transport module can declare its `conn:schema` creation catalog, and its creator endpoint
  validates a `SPEC` against it ([#1815](https://github.com/avatarsd-llc/libtracer/issues/1815),
  RFC-0014 §2 / Amendment 3).** `transport_vertex_t::register_module` takes an optional fourth
  argument, a `tr::net::conn_catalog_t`: a borrowed `static constexpr` table of
  `tr::net::conn_key_t{name, dtype, required, descriptor}`, with `tr::net::conn_dtype_t`
  (`UTF8`, `BOOL`, `U8`, `U16`, `U32`) naming the value shapes the shared config walk reads.
  `read <net_root>/<module>/conn:schema` then answers the catalog inside Amendment 3's envelope,
  `POINT{NAME "conn", SETTINGS{…}}`, one RFC-0013 §B per-key record per key
  (`NAME <key> SETTINGS{NAME "dtype" NAME <tag>, [NAME "required" VALUE 01], <descriptor>}`).
  A `SPEC` whose config omits a `required` key, or carries a catalogued key in another type or
  width, is refused `TYPE_MISMATCH` at the write, before any factory runs or socket is built.
  The spec names this code: RFC-0014 §2 maps a *malformed* config to
  `ERROR{tr::schema::type_mismatch}` (`0x0030`). `SCHEMA_NOT_FOUND` stays reserved for an
  unknown config type (an unregistered kind).
  Uncatalogued keys stay ignored. A module that declares nothing is unchanged: the empty
  `SETTINGS`, no validation. The catalog is fixed per endpoint, so a later `register_module`
  under the same module that names a different table answers `PATH_IN_USE`. Kind-private keys
  are described here, never on `conn_settings_t` (ADR-0043 §5). Alongside it,
  `graph_t::register_vertex_key` takes an optional trailing `schema_catalog` byte span, which is
  copied beside the payload-right rows and served as the vertex's `:schema` `SETTINGS` content.
  Both new parameters default to empty, so existing callers are source-compatible.
- **`wire::tlv_node_t` and `wire::tlv_children_t`: a non-owning TLV child walker in `frame.hpp`
  ([#1648](https://github.com/avatarsd-llc/libtracer/issues/1648)).** `tlv_node_t::over(span)`
  validates one frame with the same grammar walk as `decode` and returns its root as a borrowed
  span plus the header facts (32 bytes, against 96 for a `tlv_t`). `children()` is a forward range
  over the direct children that reads one header per step and allocates nothing. Every vector in
  the conformance corpus reads identically through the walker and through `decode`. `decode`
  remains for callers that keep a tree or pass one to a `tlv_t` API.
- **The core container set: failable growth over `block_source_t`
  ([#1776](https://github.com/avatarsd-llc/libtracer/issues/1776)).** ADR-0083 Decisions 2 and 9
  name the containers and callback shapes core moves onto; this adds them, and nothing migrates
  yet. `tr::mem::block_array_t` is the vector and now accepts any element with a `noexcept` move,
  not only trivially copyable ones; a trivially copyable element compiles to the same code as
  before. It gains `emplace_back`, `emplace_at`, `erase_at`, `clear`, `capacity`, iterators and
  (for an element that is not trivially copyable) a move `push_back`; `push_slot` is now offered only for trivially copyable elements, which were
  the only ones it accepted. The new `libtracer/core/mem_string.hpp` adds `tr::mem::string_t`, the
  name/string store: an owning, NUL-terminated string. The new `libtracer/core/mem_sorted_map.hpp`
  adds `tr::mem::sorted_map_t`, a sorted-vector map with heterogeneous lookup. Every growing call
  on the three reports a refusal by value (`false` or a null pointer), and leaves the container,
  and any argument passed by rvalue, unchanged when it does. The new
  `libtracer/core/function_ref.hpp` adds `tr::function_ref_t`, a two-word non-owning reference to a
  callable for synchronous callback parameters. Hooks stay `tr::graph::hook_t` (RFC-0028 D10).
  All four are header-only, build with `-fno-exceptions`, and reference no `malloc`, `new` or
  `free`.
- **An admission filter can now see what kind of link a write arrived on
  ([#1650](https://github.com/avatarsd-llc/libtracer/issues/1650)).** `write_ctx_t` gains
  `link`, a pointer to the new `tr::net::link_kind_t`: the transport-catalog `(kind, role)` of the
  connection that carried the write. `handlers_t::on_admit` and `handlers_t::on_write` both
  receive it. Before this, a filter decided on the value and the writer's subject only, so it
  could not admit a write from a dialled peer link and refuse the same write from a session a
  `ws` listener accepted, except by parsing link names. A filter tests
  `ctx.link->is("ws", tr::net::conn_role_t::LISTEN)`. `link` is null when no catalogued link
  carried the write: the owner's own API write, a delivery from a subscription edge, or a link
  added to the router without a catalog identity. The pair is fixed once per link:
  `fwd_router_t::add_child` takes it as a new defaulted `link_kind_t` argument and interns it,
  and `transport_vertex_t` passes each connection's declared pair. A frame then carries one
  pointer and does no lookup, and `edge_view_t` does not grow. `graph_t::write` (both handle
  overloads) and `graph::inbound_ref_t` gain a defaulted `link` / `link_kind` argument that
  carries it. `tr::net::conn_role_t` moves to the new `libtracer/core/link_kind.hpp`;
  `transport_vertex.hpp` includes it, so existing spellings compile unchanged.

- **`default_config_t::kRxDrainFrames` and `default_config_t::kRxDrainBytes` (with the derived
  `tr::net::kRxDrainFrames` / `tr::net::kRxDrainBytes`), the ingress drain budget
  ([ADR-0085](../../docs/adr/0085-ingress-drain-budget-waits-for-the-idle-task-not-a-clock.md)).**
  Defaults 32 frames and 32,768 bytes; `0` removes that budget. They bound how much a link's
  receive context reads back to back before it waits for its core to go idle. The one reader is
  the ESP-IDF `httpd_ws_link_t`; no core link reads them, so nothing changes on a host.
- **`default_config_t::kHeapSmallBlockBytes` (and its derived `tr::graph::kHeapSmallBlockBytes`),
  the largest block the process-default heap backend draws for one segment
  ([#1768](https://github.com/avatarsd-llc/libtracer/issues/1768)).** Default 1,032 B, glibc's
  64-bit tcache ceiling. `heap_backend_t` also publishes `kHeaderBytes`, `kSmallBlockBytes` and
  `is_one_block(size)`. See **Fixed** below for why it exists.

### Changed

- **A routed subscription now holds its link up through the RFC-0014 §4 refcount
  ([#1816](https://github.com/avatarsd-llc/libtracer/issues/1816)).** On a build with the
  liveness engine (`kSelfHealLinks = true`), every remote subscription edge that delivers over
  a connection calls `transport_vertex_t::acquire_link` when it is admitted and
  `release_link` when it is cleared, replaced or evicted. That covers an edge a peer made over
  the link and an edge bound toward a target through the link's mount (`subscribe_toward`, or
  a wire `SUBSCRIBER` whose `PATH` routes through a mount). So a subscription over a `DORMANT`
  engine link dials it, keeps it self-healing on loss, and its teardown is the last standing
  release. The engine's existing count is the only state: no timer, no clock read, and no
  per-subscription liveness. Reconnect and backoff stay the engine's and the application's,
  as before. A `:subscribers[]` field-write edge delivers to a local target and holds nothing,
  and an `await` takes no standing hold. **New public surface:** `graph::link_hold_fn_t` and
  `graph_hooks_t::link_hold`, the seam the `transport_vertex_t` constructor installs (it is
  not installed when `kSelfHealLinks = false`); `transport_vertex_t` gains a destructor that
  uninstalls it. `vertex_t::evict_link_edges` takes a second argument, a `std::size_t&` it
  adds the evicted routed-edge count to, so a direct caller of the one-argument form must
  pass one. Retiring a producer gives back the holds of the routed edges it drops.
  `fwd_router_t::remove_child` now runs its departure eviction after releasing the router's
  control lock, because that eviction gives the holds back through `transport_vertex_t`,
  whose lock sits above the router's. **Migration:** an embedder that
  drove `acquire_link` / `release_link` by hand for its own subscriptions should stop, or the
  link is held twice and stays up after its subscriptions are gone. A binding the graph does
  not see can still drive the seam directly.

- **`graph_t::default_ring_source()` is documented as the injected source itself
  ([#1581](https://github.com/avatarsd-llc/libtracer/issues/1581)).** Documentation only; no
  signature or behaviour changes. The graph-level default ring source has resolved to the one
  injected source since the one-source constructor, and that fold is now stated as deliberate:
  there is no graph-level ring seam, and a vertex that needs its own ring store declares it
  through `vertex_policy_t::ring_source`. The member doc no longer claims a separate
  platform-heap default.

- **`transport_ws_client`'s enqueue-then-write queue draws its slots from `memory.io`
  ([#1661](https://github.com/avatarsd-llc/libtracer/issues/1661)).** A client frame is masked
  in place, so every queued record is the link's own copy. Those slots used to come from the
  process heap whatever the application injected; they now come from the same egress store as
  the masked-frame scratch and the gather temporary (`ws_client_config_t::memory.io`, null
  meaning the process heap). A bounded store therefore bounds the queue too: a record the
  store cannot hold is refused and counted on `dropped_tx()`, never taken from the heap.
  `stream_endpoint_t` gains a constructor that takes the slot source. **Migration:** an
  application that injects a tight `memory.io` sizes it for the queue as well, up to eight
  records behind the one in flight.
- **Diagnostic drop counters are word-wide atomics, so a 32-bit target links no libatomic
  call for them ([#1697](https://github.com/avatarsd-llc/libtracer/issues/1697)).** On rv32,
  the ESP32-C6 included, a 64-bit atomic is an `__atomic_*_8` call, which masks interrupts on
  ESP-IDF. The storage behind `graph_t::delivery_drops`, `vertex_ceiling_refusals`,
  `deferred_release_drops`, the TCP, UDP, WebSocket and CAN `drop_stats`, the stalled-send
  count and the self-healing link's fail-fast drops is now `std::size_t`, per `cpp/core/STYLE.md`
  §Introspection clause 5. The accessors still return `std::uint64_t`, so callers compile
  unchanged. On a 64-bit host nothing changes. On a 32-bit target each counter wraps after
  2^32 events instead of 2^64. The ESP32-C6 `full_node` image loses 600 B of flash and 8 B of
  `.bss`, and its libtracer archive goes from 92 libatomic calls to 34; the 26 left in core are
  listed, with their reasons, at their declarations.
- **The router's labelled-hop count is the build's `rmw_counter_t`, relaxed
  ([#1697](https://github.com/avatarsd-llc/libtracer/issues/1697)).** It is the one counter the
  label plane bumps on a success arm. The new alias `tr::graph::bound_rmw_counter_t<T, kOrder>`
  spells the binding rule once: native where `T` is lock-free, otherwise guarded by `guard_t`,
  and forced to guarded by `kForceGuardedRmw`. `tr::rmw_counter_t` gains a fourth template
  parameter, `kOrder` (default `seq_cst`, so existing spellings keep their ordering).
  `write_seq_counter_t` is now `bound_rmw_counter_t<write_seq_t>`, which is the same type it
  was before. The labelled-hop count names `relaxed`, so its native bump is the plain AMO it
  was: `lock add` on x86-64, `amoadd.w` on rv32imac, `ldadd` on aarch64. On a core with no atomic RMW (ESP32-C3, Cortex-M0) it is one guard
  section in place of `__atomic_fetch_add_4`.
- **A remote AWAIT no longer occupies the receive context
  ([ADR-0084](../../docs/adr/0084-remote-await-completes-from-a-receiver-side-waiter.md)).** The
  router answers it later, from the writer's thread, when the awaited vertex changes. Its waiter
  is one block of the receiving link's rx source, released when the link goes down or the router
  is destroyed. The router adds no thread and reads no clock. The request's `await_timeout` is
  ignored on the receiver: the requester owns the deadline (RFC-0004 Amendment 3), so a
  requester that relied on a terminus `TIMEOUT` reply ends its wait at its own deadline. Replies on one link may now arrive in a
  different order than their requests, which `reference/04` already allows. New public API:
  `graph::await_waiter_t`, `graph_t::arm_await` / `disarm_await` / `await_value`,
  `vertex_t::arm_waiter` / `disarm_waiter`, `op_resolver_t::on_await_defer` with
  `deferred_await_t` and a trailing `bool* deferred` parameter on both `resolve` overloads
  (defaulted, so existing calls are unchanged), and `fwd_router_t::pending_awaits`.
  `fwd_router_t` now has a user-declared destructor that cancels pending AWAITs.

- **`vertex_handle_t`, `vertex_slot_t`, `kGenerationSaturated`, `saturating_next_generation` and
  `bound_generation_matches` move to the new leaf header `libtracer/core/vertex_handle.hpp`
  ([#1707](https://github.com/avatarsd-llc/libtracer/issues/1707)).** The leaf includes no graph
  or vertex header. `graph.hpp` and `vertex.hpp` include it, so existing code compiles unchanged.
  `route_handle.hpp` includes the leaf instead of `graph.hpp`, which cuts its standalone parse
  time from about 1.15 s to about 0.21 s.
- **`conn_role_t`, `link_state_t`, `conn_settings_t` and `transport_kind_traits_t` move to the
  new leaf header `libtracer/common/transport_factory.hpp`, which also adds the namespace-scope
  `tr::net::transport_factory_t`
  ([#1720](https://github.com/avatarsd-llc/libtracer/issues/1720)).** The leaf includes no
  graph or vertex header. `transport_vertex.hpp` includes it, and
  `transport_vertex_t::transport_factory_t` stays as an alias, so existing code that includes
  `transport_vertex.hpp` compiles unchanged. `transport_can.hpp`, `transport_quic.hpp`,
  `transport_webtransport.hpp` and `self_heal_link.hpp` include the leaf instead of
  `transport_vertex.hpp`, so they no longer bring in `graph.hpp`, `vertex.hpp` or
  `transport_vertex.hpp`. **Migration:** code that used `transport_vertex_t`, `graph_t` or
  another graph name while including only one of those four headers must include
  `libtracer/common/transport_vertex.hpp` (or `libtracer/core/graph.hpp`) itself.
- **CAN framing moves from the view layer to the net plane: `libtracer/view_can.hpp` →
  `libtracer/can_framing.hpp`, `tr::view::` → `tr::net::can::`
  ([#1725](https://github.com/avatarsd-llc/libtracer/issues/1725)).** Splitting a payload into
  CAN data-field windows is transport framing, so it now lives beside the CAN ID and advertise
  codecs, and the view layer holds no transport-specific code. The names and behaviour are
  unchanged: `can_frame_mode_t`, `can_frame_count`, `can_frame_at`, `can_max_data`,
  `can_fd_dlc_round_up`, `kCanClassicMaxData` and `kCanFdMaxData`. **Alias window (kept
  for one release):** `libtracer/view_can.hpp` still exists and re-exports all seven names into
  `tr::view`, and `transport_can.hpp` still includes it, so existing code compiles unchanged
  whichever of the two headers it reached the names through; both go in the next release. **Migration:** include `libtracer/can_framing.hpp` in place of
  `libtracer/view_can.hpp`, and spell `tr::view::can_frame_mode_t` as
  `tr::net::can::can_frame_mode_t` (and likewise for the other six names).
- **A terminus reply leaves through the link the request arrived on, with no by-name lookup
  ([#1709](https://github.com/avatarsd-llc/libtracer/issues/1709)).** `fwd_router_t` used to
  find a reply's egress link by scanning its child registry for the inbound name, although a
  frame from a registered child's receiver already carries that child's link. A point-to-point
  child's reply (and its memory-refusal answer) now goes back through that link directly. A bus
  child keeps its peer resolution by name (ADR-0044), and so does a frame pushed through the
  public by-name `on_frame` door. New API: `fwd_router_t::reply_name_lookups()` counts the
  replies that still resolved their link by name, so a deployment can confirm the scan is gone.
- **The inline fan-out width is a compile-time trait, `default_config_t::kInlineFanout`
  ([#1708](https://github.com/avatarsd-llc/libtracer/issues/1708)).** A publish snapshots up to
  this many subscribers into a stack buffer and delivers to wider fan-outs through the
  overflow vector, as before. The default stays 8, so a host build is unchanged (identical
  `graph.cpp` code). A NARROW target shrinks the buffer every publish frame carries:
  `kInlineFanout * sizeof(edge_view_t)`, 48 B a view on a 64-bit host and 28 B on rv32. At 2,
  `graph_t::fan_out`'s rv32 frame drops from 304 B to 128 B. `edge_snapshot_t::kCapacity` and
  `vertex_t::kInlineFanout` now mirror the trait; the derived spelling is
  `tr::graph::kInlineFanout`. The ESP-IDF component sets 2 on chip targets.

- **A STREAM write takes its vertex stripe lock once and allocates nothing for its drain
  ([#1713](https://github.com/avatarsd-llc/libtracer/issues/1713)).** The receiver ring's
  admission and the write's drain were two lock sections, and the drain snapshot was a heap
  `std::vector` per write. The admission now takes the unflushed window in the same section, into
  the new stack-first `tr::graph::vertex_t::ring_take_t` (four in-frame entries, one heap spill
  past that); `propagate` drains into the same buffer. Delivery order, the shed and gap accounting
  and the public `graph_t::drain_unflushed` are unchanged. The admission also resolves a vertex's
  own ring source under that lock now, which removes an unlocked read that raced the first
  admission on a vertex written from several threads.
- **`tr::rmw_counter_t::preset` is private**
  ([#1719](https://github.com/avatarsd-llc/libtracer/issues/1719)). A store that races every
  bump is a test tool, not API. A test reaches it through `tr::rmw_counter_test_door_t`, which
  `guard.hpp` declares and the library never defines, the same pattern as
  `tr::graph::vertex_seq_test_door_t`. The type is unreleased, so no shipped code is affected.
- **An observed eager write no longer takes the graph-wide sweep lock because some OTHER
  vertex holds an `assign` mark ([#1712](https://github.com/avatarsd-llc/libtracer/issues/1712)).**
  While any mark was pending, every observed write rendered its key (one heap block) and took
  the sweep lock to retire a mark it almost never had. A per-vertex hint bit in `vertex_t`'s
  existing flag byte now skips that path for unmarked vertices. No API change;
  `sizeof(vertex_t)` is unchanged. Covering sweeps deliver exactly as before.
- **On the guarded write-sequence binding, a publish opens one guard section, not two
  ([#1715](https://github.com/avatarsd-llc/libtracer/issues/1715)).** Where the 32-bit write
  sequence has no native atomic RMW (ESP32-C3, Cortex-M0), `vertex_t` now bumps it inside the
  LKV slot's section, after the swap, instead of taking a second section of its own. Both bump
  sites, the stored publish and the HANDLER `note_write`, take the guard anchored at the vertex's
  LKV slot, so they exclude each other. The native binding is unchanged; a host build's code is
  byte-identical. `hazard_slot_t` keeps the separate bump. New API this rests on:
  - `tr::rmw_counter_t::bump(anchor)` bumps under the guard for `anchor`, and
    `bump_in_section()` bumps when the caller already holds that guard (guarded binding only).
    Every guarded bump of one counter must take the same guard.
  - `basic_single_writer_slot_t::store(v, in_section)` publishes `v` and runs `in_section`
    inside the same guard section. The slot now names its guard as `guard_type`.
  - The concept `tr::graph::publishes_under<S, G>` holds when slot policy `S` takes its sections
    on guard `G`.
  - `tr::graph::write_seq_counter_t` names the counter type behind `write_seq_t`.
  - `default_config_t::kForceGuardedRmw` (default `false`) forces the guarded binding on a host
    whose atomics are native. It is a test knob: the core test build uses it to run the guarded
    path, and a shipped node leaves it off.
- **The host guard is sized by the target: `tr::basic_mutex_guard_t<LineBytes, Stripes>`
  ([#1716](https://github.com/avatarsd-llc/libtracer/issues/1716)).** The address-striped host
  guard hard-coded 64-byte alignment and 64 stripes, a 4 KB `.bss` table on every build. It is
  now a template, and `tr::mutex_guard_t` names its default sizing,
  `basic_mutex_guard_t<64, 64>`. A build that keeps the default `guard_t` gets the guard sized
  from its own `kCacheLineBytes` and the new `default_config_t::kGuardStripes` (default 64, a
  power of two). For example, `kCacheLineBytes = 0` with `kGuardStripes = 16` costs 16 bytes,
  not 4 KB. A fragment that names its guard itself gets exactly that guard. The default host
  build is unchanged: same type, same 4 KB table, same code. New: `tr::is_mutex_guard_v<G>`,
  the derived `tr::graph::kGuardStripes`. **Migration:** `tr::mutex_guard_t` is now an alias, so
  a forward declaration `struct tr::mutex_guard_t;` no longer compiles; include
  `libtracer/core/guard_mutex.hpp` instead.

- **The write sequence is 32-bit on every target: `vertex_t::current_seq()` returns
  `tr::graph::write_seq_t` and `wait_for_change` takes one
  ([#1621](https://github.com/avatarsd-llc/libtracer/issues/1621), RFC-0028 D6).**
  `write_seq_t` is `std::uint32_t` (was `std::uint64_t`); there is no configuration trait. The
  sequence wraps, and `await` compares it for equality only (`current != seq0`), so a wrap is
  still a change; the one alias is exactly 2^32 publishes to one vertex inside one await window,
  which the await's timeout bounds. The bump keeps its `seq_cst` ordering. On a core with
  atomic RMW (rv32imac such as the ESP32-C6, Cortex-M3/M4/M7, Xtensa, every host) a publish
  now bumps the sequence with one hardware add (`amoadd.w` on rv32) instead of calling
  `__atomic_fetch_add_8`, which masks interrupts on ESP-IDF; on a core without one (rv32imc
  such as the ESP32-C3, Cortex-M0/M0+) it is a load and a store inside one section of
  `config_t::guard_t`, the build's critical-section guard, with no call.
  `tr::rmw_counter_t<T, G>` (in `libtracer/core/guard.hpp`, see the guard move below) is that choice, made at
  compile time from `std::atomic<T>::is_always_lock_free`. `sizeof(vertex_t)` drops 72 → **64 B**
  (`config_t::kMaxVertexBytes32` lowered to match). On 64-bit hosts it stays 88 B: the tail
  padding absorbs the 4 bytes. **Migration:** spell a sequence snapshot `write_seq_t` (or
  `auto`) instead of `std::uint64_t`, and compare two snapshots with `==` / `!=` only, never
  `<` / `>`.

- **A warm COMPACT delivery stores its payload in ONE block, drawn from the graph's source
  ([#1714](https://github.com/avatarsd-llc/libtracer/issues/1714)).** The memoized terminus
  arm of `fwd_router_t` used to copy the payload into a segment from the router's `flat`
  backend and then publish a second `value_t` block linking to it; it now copies into one
  inline value from `graph_t::control_source()` that the store adopts, exactly as the
  full-route terminus's copy arm does. No signature changes. **Migration:** a deployer who
  sized `router_planes_t::flat` for warm COMPACT payloads can shrink it; that traffic is now
  charged to the graph's injected source (which already held the value block). The cold arm
  (first frame on a label) still draws its copy from `flat`. Exhaustion is still one counted
  `delivery_drops().out_of_memory` drop.
- **The per-link departure index moves out of `graph_t` into its own header,
  `libtracer/core/link_index.hpp` ([#1710](https://github.com/avatarsd-llc/libtracer/issues/1710)).**
  `tr::graph::link_index_t` is an implementation type that `graph.hpp` includes because
  `graph_t` holds it by value; applications keep using `graph_t`'s link doors
  (`intern_link`, `intern_link_hinted`, `release_link`, `link_edge_candidates`,
  `link_index_name_lookups`), whose signatures and answers are unchanged. No behaviour change:
  the slots, the token carry, the name scan and the lock are the same code, now compiled in
  `link_index.cpp`. `sizeof(graph_t)` grows by one pointer (8 B on a 64-bit host), the index's
  own record of the resource its per-link lists draw from.

### Deprecated

- **Ten public types take the `_t` suffix, and the transport classes use one word order
  ([#1723](https://github.com/avatarsd-llc/libtracer/issues/1723)).** Per `cpp/core/STYLE.md`
  §Type and value naming, every type is `snake_case_t`, and a transport class is
  `<kind>_transport_t`, as `tcp_transport_t` and `udp_transport_t` already were. The old
  names stay as plain aliases for one release and are removed in v0.19.0. No layout, symbol
  size or behaviour changes; demangled symbol names change with the class names.

  | Old name | New name |
  | --- | --- |
  | `tr::net::transport_ws_server` | `tr::net::ws_server_transport_t` |
  | `tr::net::transport_ws_client` | `tr::net::ws_client_transport_t` |
  | `tr::net::transport_tcp_server` | `tr::net::tcp_server_transport_t` |
  | `tr::net::transport_can` | `tr::net::can_transport_t` |
  | `tr::net::length_prefix_framer` | `tr::net::length_prefix_framer_t` |
  | `tr::net::stack_writer<N>` | `tr::net::stack_writer_t<N>` |
  | `tr::wire::grammar::span_cursor` | `tr::wire::grammar::span_cursor_t` |
  | `tr::wire::grammar::rope_cursor` | `tr::wire::grammar::rope_cursor_t` |
  | `tr::crc::crc32c_state` | `tr::crc::crc32c_state_t` |
  | `tr::crc::crc16_ccitt_state` | `tr::crc::crc16_ccitt_state_t` |

  **Migration:** rename the uses; code that keeps the old names compiles unchanged until
  v0.19.0. A new CI check, `tools/check_type_names.py`, refuses a public type declared without
  the suffix.

### Fixed

- **A heap value of about 1 KiB is back on the host allocator's fast path
  ([#1768](https://github.com/avatarsd-llc/libtracer/issues/1768)).** v0.17.0 regressed it.
  RFC-0028 slice 10 made `heap_backend_t` draw the segment header and the payload as one block,
  so a 1024 B value asked `malloc` for 1072 B, past glibc tcache's 1032 B ceiling:
  `lkv-store-heap 1024B` went from 27 to 54 ns, `lkv-alloc-heap 1024B` from 17.6 to 47 ns, and
  the 1 KiB / 8 KiB `inproc` rows were 16–20% slower. A segment whose padded header plus payload
  exceeds `kHeapSmallBlockBytes` is now drawn as two blocks: the payload, then the bare
  `segment_t`. A smaller one stays one block, so the 64 B gain is kept. `destroy` takes the
  layout from the payload size and returns each block sized as drawn. Only `heap_backend_t`
  changes; `source_backend_t`, the pools and the borrowed backends keep their one-block layout.
  No signature changes. The perf gate now also gates `lkv-store-heap` and `lkv-alloc-heap` at
  1024 B, and `mem_heap_request_size_test` pins the bytes requested on either side of the
  boundary. **Migration:** none; to keep one block always (an allocator with no small-block
  cliff), bind `kHeapSmallBlockBytes = SIZE_MAX` in your fragment, as the ESP-IDF component
  does.

### Breaking

- **The host default is a size-classed slab pool, with sub-pools for values, tables and net
  ([#1777](https://github.com/avatarsd-llc/libtracer/issues/1777), ADR-0083 Decision 6,
  RFC-0010 Amendment 3).** The new header `libtracer/core/mem_slab_pool.hpp` (`tr::mem`) holds
  `slab_pool_t<Sync, N, kCounters>`, a pool that asks its root only for whole slabs (a power of
  two, aligned to its size), carves blocks of the size class a request falls in, and serves a
  request past the last class, or aligned past 64 B, its own block from the root, at its own size and outside the census. Each
  class has one lock through `guard_t`, which compiles away under `no_guard_t`. A fully free slab
  above the class's high-water cap goes back to the root at once; `trim()` returns every fully
  free slab, on the application's schedule. A refused slab is a counted refusal, never an abort.
  - **The host default root.** `tr::mem::default_root()` is the root a defaulted `graph_t`
    takes. On a host build (`kSlabPool`, the default) it is `tr::mem::host_root()`, a process-wide
    `host_root_t` that is never destroyed, over the platform heap. It derives three sub-pools:
    `value_source()` (values, with a per-thread cache in front of the classes),
    `table_source()` (registration and branch-plan tables) and `net_source()` (the router and
    transport defaults), each with one lock per class. A build that binds `kSlabPool = false`
    keeps the platform heap there, as before.
  - **`graph_t` draws values and rings from `value_source()` and its tables from
    `table_source()`** when it was given the default root. A graph given any other root serves
    every purpose from that root, as before, and derives nothing. Passing
    `tr::mem::heap_source()` explicitly therefore means the raw platform heap, one request per
    segment. New accessors: `graph_t::value_source()`, `table_source()`, `net_source()` and
    `derives_sub_pools()`.
  - **The net defaults move to the net sub-pool.** Every router plane (`router_planes_t::
    label_src`, `rx`, `flat`, `egress`), `link_memory_t::rx` and `::io`, a transport's egress
    store, the transport vertex's `rx_backend` / `egress_src`, the CAN slice backend, the label
    tables and the child registry now default to `tr::mem::net_source()` /
    `tr::mem::net_backend()` in place of `heap_source()` / `heap_backend()`. Each stays
    separately injectable; a null argument still means the default.
  - **`heap_backend()` draws from the value sub-pool, always one block.** The #1768 split rule is
    deleted: `tr::mem::is_one_block`, `place_split`, `kSplitHeaderBytes` and
    `kSplitHeaderAlign` are removed, and the #1775 entry below describes a rule that no longer
    exists. A 1024 B value is one 1152 B class block, and the platform allocator never sees it.
  - **`default_config_t::kSizeClasses` is the pool's class table**, no longer a split point:
    16 to 128 B by 16, then eight classes per doubling up to 64 KiB (80 rows,
    `size_class_ladder_t<16, 8, 65536>`). Every row must be a multiple of `max_align_t`'s
    alignment (`slab_classes_valid`). New traits: `kSlabPool` (`true`), `kSlabBytes` (65536,
    the base slab) and `kSlabClassCap` (2 fully free slabs kept per class), with `tr::mem::` spellings.
  - **`:stats.mem.values`, `:stats.mem.tables` and `:stats.mem.net`** report `in_use` (slab bytes
    held), `peak` and `refused` per sub-pool; the root's own census sums them, its `peak` an
    upper bound. A block past the last class (over 64 KiB) passes straight through to the
    platform heap and is NOT in `in_use`; its refusals are counted. A node that derives no sub-pool answers
    `SCHEMA_NOT_FOUND` for each. Per-class detail (`slab_pool_t::class_stats`) is kept behind
    `kInstrumentCounters`.
  - **`graph_t`'s ring member is gone** (#1822, folded in): `default_ring_source()` returns the
    value source, so a ring of a default graph draws from the value sub-pool.

  **Migration:** a config fragment that bound `kSizeClasses[] = {SIZE_MAX}` to keep one heap
  block drops that line and binds `static constexpr bool kSlabPool = false;` instead. A caller
  of `is_one_block` or `place_split` uses `place_segment` (one block, always). A test that
  counts global `operator new` calls to see a path's blocks gives the graph
  `tr::mem::heap_source()` and the router raw-heap planes. Code that compared
  `default_ring_source()` or a defaulted plane with `heap_source()` / `heap_backend()` compares
  with `value_source()`, `net_source()` or `net_backend()`.

- **One placement module owns segment layout, against a `config_t` size-class table
  ([#1775](https://github.com/avatarsd-llc/libtracer/issues/1775), ADR-0083 Decision 5).** The
  new header `libtracer/core/placement.hpp` (`tr::mem`, reached through `segment.hpp` as before) is
  the one owner of the segment header's size, the padding rule, a pool slot's stride, the
  one-block-or-split choice, the inline value's layout and the receive-loan reserve. The heap,
  source and pool backends, `value_t::make_inline` and `view::alloc_rx` ask it, so the three
  spellings of the padding rule are one. No request size changes on any backend.
  - `default_config_t::kHeapSmallBlockBytes` and its alias `tr::graph::kHeapSmallBlockBytes`
    are replaced by the size-class table `default_config_t::kSizeClasses` (default `{1032}`,
    glibc's 64-bit tcache ceiling). `tr::mem::is_one_block(size, align, classes)` splits a heap
    segment whose padded header plus payload exceeds the table's last row, exactly where #1768
    split it. `heap_backend_t::kHeaderBytes`, `kSmallBlockBytes` and `is_one_block(size)` are
    removed in favour of the module's functions.
  - `tr::view::segment_block_align`, `segment_header_bytes`, `segment_block_bytes`,
    `place_segment`, `kRxLoanBytes` and `kRxLoanValueOffset` move to `tr::mem`, in the new
    header; the receive-loan fit test is `tr::mem::rx_loan_fits`.
  - `mem_heap_request_size_test` becomes `placement_request_size_test`. It sweeps payloads
    either side of every row of the build's table through both the heap backend (a counting
    global allocator) and the source backend (a counting source), and it carries the source
    backend's request-size check that `mem_source_backend_test` used to.

  **Migration:** in a config fragment, replace `static constexpr std::size_t
  kHeapSmallBlockBytes = N;` with `static constexpr std::size_t kSizeClasses[] = {N};`
  (`{SIZE_MAX}` keeps one block always). Replace `tr::view::kRxLoanBytes` and the other names
  above with their `tr::mem::` spellings. Replace `heap_backend_t::is_one_block(size)` with
  `tr::mem::is_one_block(size, heap_backend_t::kBlockAlign, tr::graph::config_t::kSizeClasses)`
  and `heap_backend_t::kHeaderBytes` with `tr::mem::segment_header_bytes(heap_backend_t::kBlockAlign)`.

- **`kWeaklyOrdered` is removed, the delivery-skip order assertion is unconditional, and a
  fragment that still sets the trait no longer compiles
  ([#1717](https://github.com/avatarsd-llc/libtracer/issues/1717)).** The trait's only effect
  was to let a build that declared itself TSO (`kWeaklyOrdered = false`) waive the
  `static_assert` that `kDeliverySkipOrder` is `seq_cst`. Nothing in-tree set it, and the order
  is `seq_cst` on every target, so the waiver bought nothing. `default_config_t::kWeaklyOrdered`
  and the derived `tr::graph::kWeaklyOrdered` are gone. `vertex.hpp` now asserts
  `kDeliverySkipOrder == std::memory_order_seq_cst` on every build. `config.hpp` carries a
  tripwire: a `config_t` that defines a member `kWeaklyOrdered` fails with a `static_assert`
  saying it was removed. Nothing changes at run time. **Migration:** delete
  `static constexpr bool kWeaklyOrdered = ...;` from your `libtracer/config_override.hpp`.
- **Second names created by namespace-scope re-exports are removed, so each concept has one
  public name ([#1724](https://github.com/avatarsd-llc/libtracer/issues/1724)).** Five
  using-declarations and aliases are gone:
  - `tr::graph::rope_t`, `tr::graph::view_t` and `tr::graph::segment_ptr_t`. The using-declarations
    in `vertex.hpp`, `value.hpp`, `subscriber.hpp` and `app_fields.hpp` exported them. The
    `tr::graph` headers and sources now spell `view::rope_t` / `view::view_t` /
    `view::segment_ptr_t`.
  - `tr::net::config_reader_t`, the historical alias of `tr::wire::config_reader_t` (#985). The
    transport sources now spell `wire::config_reader_t`.
  - `tr::net::sink_slot_t`, the historical alias of `tr::sink_slot_t` (#1049). Code inside
    `tr::net` that names `sink_slot_t` unqualified still compiles, because it finds
    `tr::sink_slot_t` through the enclosing namespace.

  The time-boxed `tr::graph` guard aliases from #1703 stay for their one release. **Migration:**
  `tr::graph::rope_t` → `tr::view::rope_t`; `tr::graph::view_t` → `tr::view::view_t`;
  `tr::graph::segment_ptr_t` → `tr::view::segment_ptr_t`; `tr::net::config_reader_t` →
  `tr::wire::config_reader_t`; `tr::net::sink_slot_t<Fn>` → `tr::sink_slot_t<Fn>`. Code inside
  `namespace tr::graph` that named the view types unqualified must now qualify them as `view::`
  or add a using-declaration in its own `.cpp`.
- **`tr::net::peer_id_t` and `child_registry_t::by_segment` are removed
  ([#1721](https://github.com/avatarsd-llc/libtracer/issues/1721)).** Both were dead surface:
  nothing in the core, bindings, integrations, examples or benches used them. `peer_id_t` was a
  16-byte alias with no generation rule and no v1 frame that carries it (ROUTER `0x0D` is
  reserved). `by_segment` only forwarded to `by_name`. Tests now cover `tr::wire::err_severity`
  (a new `error_registry` suite pins every registry row) and `tr::wire::emit_batch_offsets`.
  **Migration:** for `peer_id_t`, declare your own `std::array<std::byte, 16>`, or use the
  `:identity` facet for node identity. For `by_segment(seg)`, call
  `by_name(tr::detail::as_string_view(seg))`.
- **`fwd_router_t::inbound_fn_t` now receives a `const wire::tlv_node_t&` instead of a decoded
  `const wire::tlv_t&` ([#1648](https://github.com/avatarsd-llc/libtracer/issues/1648)).**
  Router ingress used to build an owning `tlv_t` tree for every inbound FWD while an observer was
  installed: 4 heap allocations and 768 bytes for a typical four-child FWD. The observer now gets
  the frame read in place, validated exactly as `wire::decode` would and with nothing built, so
  observing costs zero allocations. `bench_forward_heap` gates the observed hop at zero beside the
  bare one. The node borrows the inbound bytes and is valid only during the call.
  **Migration:** read `fwd.type()`, `fwd.opt()` and `fwd.trailer()` instead of the fields, and walk
  `for (const wire::tlv_node_t c : fwd.children())` instead of indexing `fwd.children[i]`. A
  child's `bytes()` is its wire encoding, so `wire::encode(fwd.children[i])` becomes
  `c.bytes()`. The owning `wire::decode` an observer could fall back on is gone too (#1829,
  next entry).
- **`wire::decode` is removed, and every core reader takes the in-place `wire::tlv_node_t`
  instead of an owning `wire::tlv_t` tree
  ([#1829](https://github.com/avatarsd-llc/libtracer/issues/1829)).** `decode` copied each
  frame into a `tlv_t` whose children were heap vectors; `tlv_node_t::over` validates the same
  frames with the same `err_t` and builds nothing. `tlv_t` stays as the encode-side model
  (`encode`, `equal`, `stamp_ts`). The changed signatures:
  - `wire::decode(std::span<const std::byte>, mem::block_source_t&)` and
    `wire::decode(const view::view_t&, mem::block_source_t&)`: removed. Use
    `wire::tlv_node_t::over` with the same arguments.
  - `wire::config_reader_t(const tlv_t*)` is now `config_reader_t(const tlv_node_t*)`, and
    `config_reader_t::settings(key)` returns `std::optional<tlv_node_t>` instead of
    `const tlv_t*` (`nullopt` where it returned `nullptr`).
  - `graph::parse_acl(const tlv_t&)` is now `parse_acl(const tlv_node_t&)`.
  - `wire::is_batch` and `wire::read_batch` take `const tlv_node_t&`. `batch_view_t::samples` is
    a `tlv_children_t` range instead of a `std::span<const tlv_t>`, and the new
    `batch_view_t::count` holds the sample count `size()` returns.
  - `wire::playout_sample_t::frame` is `const tlv_node_t*` instead of `const tlv_t*`. It is valid
    only during the callback.
  - `wire::path_key(const tlv_t&)` is now `path_key(const tlv_node_t&)`.
  - `graph::child_factory_t` and `net::transport_factory_t` receive the config as
    `const wire::tlv_node_t*` instead of `const wire::tlv_t*`.
  - `fwd_router_t::adopt_binding`, `adopt_path_label`, `fall_back_on_label_refusal` and
    `on_advertise` take `const wire::tlv_node_t&`.
  - `wire::tlv_view_t::materialized_t::root` is a `tlv_node_t` instead of a `tlv_t`.
  - `wire::tlv_children_t` gains a public default constructor (an empty range) and
    `tlv_children_t::from(iterator)`, the rest of a walk from one position.

  **Migration:** replace `wire::decode(bytes)` with `wire::tlv_node_t::over(bytes)` and pass the
  node (or its address) to the reader. Read `type()`, `opt()`, `payload()` and `trailer()`
  instead of the fields, and walk `children()` instead of indexing `children[i]`
  (`std::ranges::next(kids.begin(), i, kids.end())` reaches child `i`). A factory lambda's last
  parameter becomes `const tr::wire::tlv_node_t*`. Code that needs an owning tree builds one from
  the node; the node and everything read from it borrow the input bytes, which must outlive them.

- **`can_link_t::rx_fn_t` is a heap-free `tr::inline_fn_t`, not a `std::function`
  ([#1671](https://github.com/avatarsd-llc/libtracer/issues/1671)).** It was the last
  `std::function` on a per-frame receive path. The new freestanding `libtracer/core/inline_fn.hpp`
  adds `tr::inline_fn_t<R(Args...), Capacity>`, an owning stored callable whose storage is fixed
  at compile time (ADR-0083 §9, rulings Q10 and Q18); `rx_fn_t` holds two pointers inline. A
  callable that is larger, more strictly aligned, or not trivially copyable and destructible
  fails a `static_assert` at the `on_receive` call; nothing falls back to the heap. Measured on
  the receive seam: `sizeof(rx_fn_t)` drops from 32 to 24 B on x86-64 and from 16 to 12 B on
  Cortex-M0 and esp32c6; seam `.text` drops from 270 to 78 B on Cortex-M0 and from 254 to 134 B
  on esp32c6; a host copy-and-call per frame drops from about 6.5 to 2.0 ns.
  **Migration:** a custom `can_link_t` keeps its `on_receive(rx_fn_t)` override and its
  copy-then-call dispatch unchanged. A caller that registers its own callback with a lambda
  capturing more than two pointers, or an owning object such as a `std::shared_ptr`, captures
  one pointer to a struct (or to the owner) instead.
- **`kSingleWriter` is removed, and a fragment that still sets it no longer compiles
  ([#1718](https://github.com/avatarsd-llc/libtracer/issues/1718)).** It was an unchecked
  promise of one publisher per vertex that no code read: every LKV slot's guard serializes
  writers as well as readers, and after the fused guarded publish
  ([#1715](https://github.com/avatarsd-llc/libtracer/issues/1715)) it had no saving left to
  unlock. `default_config_t::kSingleWriter` and the derived `tr::graph::kSingleWriter` are gone.
  `config.hpp` carries a tripwire: a `config_t` that defines a member `kSingleWriter` fails with
  a `static_assert` saying it was removed, so the line is deleted rather than left to suggest a
  contract the library honours. The ESP-IDF component's generated fragment no longer sets it.
  Nothing changes at run time. **Migration:** delete
  `static constexpr bool kSingleWriter = ...;` from your `libtracer/config_override.hpp`.
- **The four build switches that duplicated a configuration trait are gone, and each is refused
  with a message naming the trait
  ([#1722](https://github.com/avatarsd-llc/libtracer/issues/1722), ADR-0068).** The
  configuration is one named type, set in `libtracer/config_override.hpp`.
  - `LIBTRACER_NO_ATOMIC` (compile definition). The segment refcount, and the ingress-loan claim
    word beside it, now pick their binding from the target, as `tr::rmw_counter_t` does. Where
    the 32-bit atomic is always lock-free, the count is one hardware RMW, as before. On a core
    without atomic RMW (Cortex-M0, rv32imc) it is a load and a store inside one section of
    `config_t::guard_t`. `tr::view::detail::ref_count_t` is now
    `basic_ref_count_t<config_t::guard_t, kNative>` and reports `is_native`. A test can name
    the guarded binding directly. The second substrate build (`substrate_no_atomic`) is gone. Defining the macro is a compile error. **Migration:** a
    single-threaded build that set `-DLIBTRACER_NO_ATOMIC` binds
    `using guard_t = tr::no_guard_t;` in its fragment. Its refcount then compiles to the same
    plain load and store. A multi-tasking build without atomic RMW binds an interrupt-masked
    guard instead.
  - `LIBTRACER_PIN_INSTRUMENT` (compile definition). The RFC-0022 §6 pin/copy counters in
    `pin_instrument.hpp` follow `kInstrumentCounters`. The `LIBTRACER_TICK_PIN()` /
    `LIBTRACER_TICK_COPY()` / `LIBTRACER_TICK_PIN_REFUSED()` macros are replaced by
    `tr::graph::instrument::tick_pin()` / `tick_copy()` / `tick_refused()`, which compile to
    nothing unless the trait is set. Defining the macro is a compile error. **Migration:** bind
    `static constexpr bool kInstrumentCounters = true;`. In `cpp/bench/`, configure with
    `-DLIBTRACER_INSTRUMENT_COUNTERS=ON`; the bench's own `LIBTRACER_PIN_INSTRUMENT` option is
    removed.
  - `-DLIBTRACER_ACL_FULL` and `-DLIBTRACER_LKV_SLOT` (CMake options, deprecated since #1142).
    The build no longer writes an override fragment for them. Configuring with a value that
    would have changed the build fails before `project()`, naming the trait. A cached default
    value (`OFF`, `single_writer_slot_t`) changed nothing, so it gets a warning and is dropped
    from the cache. **Migration:** bind `using acl_policy_t = full_acl_policy_t;` or
    `using lkv_slot_t = hazard_slot_t;` in your fragment. CI's matrix legs now use the
    checked-in presets under `cpp/core/tests/presets/`.
- **The config member `reader_guard_t` is renamed `guard_t`, and a fragment that still defines
  the old name no longer compiles
  ([#1703](https://github.com/avatarsd-llc/libtracer/issues/1703)).** The guard serializes
  writers, the pools and the write-sequence bump, not only readers, so the old name was wrong.
  `default_config_t::guard_t` replaces `default_config_t::reader_guard_t`. `config.hpp` now
  carries a tripwire: a `config_t` that defines a member `reader_guard_t` fails with a
  `static_assert` naming `guard_t`. Without it, a stale fragment's binding would be ignored and
  the build would silently keep the host `mutex_guard_t`, which on a dual-core chip with a
  lock-free bool no other assertion catches. The ESP-IDF component's generated fragment binds
  `guard_t`. **Migration:** in your `libtracer/config_override.hpp`, rename
  `using reader_guard_t = ...;` to `using guard_t = ...;`.
- **The guard vocabulary moves from `tr::graph` to the layer-neutral `tr` namespace
  ([#1703](https://github.com/avatarsd-llc/libtracer/issues/1703)).** The memory layer bound a
  graph-layer concept for its own pool lock; the vocabulary now has two layer-neutral leaves.
  The freestanding `libtracer/core/guard.hpp` (no `<thread>`, no `<chrono>`) holds the `tr::guard`
  concept (was `tr::graph::reader_guard`), a new `tr::lockable` concept (`lock()` / `unlock()`,
  both `noexcept`), `tr::no_guard_t`, `tr::guard_scope_t` and `tr::rmw_counter_t`. The hosted
  `libtracer/core/guard_mutex.hpp` holds `tr::mutex_guard_t`. `tr::mem::pool_source_t<Sync>` now
  requires a `tr::lockable` and defaults to `tr::no_guard_t`. `tr::mem::sync_mutex_t` stays a
  `std::mutex` policy and models `tr::lockable`. `libtracer/rmw_counter.hpp` is removed; it was
  unreleased. **Alias window (kept for one release):**
  `tr::graph::reader_guard` (concept), `tr::graph::guard_scope_t`, `tr::graph::mutex_guard_t`,
  `tr::graph::no_guard_t`, the namespace-scope `tr::graph::reader_guard_t` (now naming
  `tr::graph::guard_t`), `tr::mem::sync_none_t` (now naming `tr::no_guard_t`), and the
  `libtracer/reader_guard.hpp` header, which forwards to the two leaves. Code that only names
  these keeps compiling. Two things do break: an out-of-tree forward declaration such as
  `namespace tr::graph { struct no_guard_t; }` conflicts with the alias, and a `pool_source_t`
  policy whose `lock()` / `unlock()` are not `noexcept` no longer satisfies the constraint.
  **Migration:** include `libtracer/core/guard.hpp` (and `libtracer/core/guard_mutex.hpp` for the host
  guard) and spell `tr::guard`, `tr::guard_scope_t`, `tr::mutex_guard_t`, `tr::no_guard_t` and
  `tr::graph::guard_t`; drop a forward declaration of the guard types, or move it to
  `namespace tr`; mark a custom pool policy's `lock()` / `unlock()` `noexcept`.
- **The test-only fault-injection hooks are compiled in only when the build binds
  `config_t::kFaultInjection`, which defaults to `false`
  ([#1719](https://github.com/avatarsd-llc/libtracer/issues/1719)).** The four hooks are
  `tr::detail::probe_fail_hook` (and its gate `tr::detail::probe_hook_ok`),
  `tr::detail::write_fault_inject_hook`, `tr::net::detail::ws_peer_published_hook` and
  `tr::net::detail::tcp_peer_publishing_hook`. Before, a shipped node paid a load and a branch
  for them, and the `probe_fail_hook` check sat on every draw from the process-default block
  source and on every nothrow growth. Closed out, each check is an `if constexpr` that compiles
  to nothing, `probe_hook_ok` is the constant `true`, and no hook variable is emitted into
  `libtracer.a`. The declarations stay, so code that arms a hook still compiles; on a default
  build arming one does nothing. The core test build opts in through its preset fragment
  (`cpp/core/tests/instrumented`). `mem_source.hpp` now includes `config.hpp`. **Migration:** a
  build of your own that arms any of these hooks adds
  `static constexpr bool kFaultInjection = true;` to its `libtracer/config_override.hpp`.
- **`handlers_t::on_read` and the folded read oracles answer `value_ref_t`
  ([#1655](https://github.com/avatarsd-llc/libtracer/issues/1655), RFC-0028 D11: one read
  type).** `handlers_t::on_read` (and the internal `value_handlers_t::on_read`) is now
  `hook_t<result_t<value_ref_t>()>`, was `hook_t<result_t<rope_t>()>`. `graph_t::read` and
  `graph_t::await` hand the handler's reference back as it came, so a handler that holds a value
  already answers at no allocation, and one that computes a scalar pays one block (the bytes
  inline) where the rope it answered cost a segment and a wrapping block. An empty reference on
  success answers `BACKPRESSURE`. `graph_t::read_children_folded`,
  `graph_t::read_children_materialized` and `graph_t::read_subtree_folded` now return
  `result_t<value_ref_t>`, was `result_t<rope_t>`; the production reads that wrap them are
  unchanged in bytes and allocations. **Migration:** in an `on_read` hook, return
  `value_ref_t::copy(bytes)` for computed bytes, `value_ref_t::composed(std::move(rope))` for a
  rope you built, or a `value_ref_t` you hold; change the lambda's declared return type to
  `result_t<value_ref_t>`. At an oracle call site, dereference twice (`(*r)->flatten()`,
  `(*r)->link_count()`), or take `(*r)->rope()` where a `rope_t` is needed.

## [0.17.0] — 2026-10-01

### Changed

- **A subscription's target leg ADOPTS the published value (RFC 0028 slice 4, D2; part of
  [#1620](https://github.com/avatarsd-llc/libtracer/issues/1620)).** `subscribe(src, target)`
  used to clone the delivered links into a `rope_t` and mint the target a `value_t` of its own,
  so K stored targets cost K + 1 blocks per publish. The target's slot now takes one reference
  on the block the source published: `bench_lean_value_path local-target` at K=32 goes from 33
  allocations / 1,320 B to **1 / 40 B** per publish. Observable: `read(target)` and
  `read(src)` now answer the **same** `value_t` (identity, not only equal bytes), and a
  target's value is released to the source it was drawn from once the last slot moves off it.
  The target's admission filter, ring admission and ACL gate run as before, on the shared
  block; only a normalising filter mints the target a block. Two shapes still clone, inside
  the store: a HANDLER target (its `on_write` reads a `rope_t`) and a value in caller-owned
  storage (a HANDLER source's unstored delivery). No public signature changes. (Slice 7,
  under Breaking, removes the HANDLER clone.)

### Breaking

- **TLS trust material is app-owned; a creation SPEC no longer takes file paths
  (`quic`, `webtransport`).** The kind-private config keys `ca`, `cert` and `key` are
  gone: a SPEC can arrive from any writer, so no value it carries becomes a filesystem
  path. The application now owns the files: `quic_transport_factory(profiles, rx_backend)`
  and `webtransport_transport_factory(profiles, rx_backend)` take a
  `std::span<const tls_profile_t>` (new header `libtracer/tls_profile.hpp`: `name`,
  `ca_file`, `cert_file`, `key_file`, plus the `find_tls_profile` lookup), and a SPEC can
  at most name one of those profiles with the new `tls` key. An absent `tls` selects the
  profile named `""`; a name the table does not hold is refused with `TYPE_MISMATCH`
  before any file is opened. A LISTEN needs a profile with a credential; a DIAL with no
  profile anchor verifies against the system trust store, as before. The factory keeps
  the span, not a copy (no library-held buffer): the table must outlive the factory and
  its transports. `rx_backend` moves to the second parameter. No compatibility shim: a
  SPEC still carrying `ca`, `cert` or `key` (any value type) is now **refused** with
  `TYPE_MISMATCH`, the same code as an unknown profile and before any file is opened,
  so a stale config that pinned a private CA cannot silently fall back to the system
  trust store. New `config_reader_t::has(key)` is the type-blind presence test the
  refusal uses. `insecure` keeps the `kAllowInsecureTls` gate of the entry below, which
  this change composes with: that entry's "reach a self-signed peer with `ca`" now means
  a profile's `ca_file`. The direct `quic_transport_t` / `webtransport_transport_t` constructors
  still take paths, since only the application calls them.
  **Migration:** move `ca`/`cert`/`key` into the app's link config — build a
  `tls_profile_t` table, pass it to the factory, and name a non-default profile from
  the SPEC with `tls`.

- **The `insecure` key now requires `config_t::kAllowInsecureTls`.** The `quic` and
  `webtransport` kinds' connection-SPEC key `insecure` (skip server-certificate verification on
  the dial) is honoured only on a build that binds the new compile-time capability
  `default_config_t::kAllowInsecureTls` (default `false`, derived spelling
  `tr::net::kAllowInsecureTls`). On a default build a SPEC carrying `insecure` = non-zero is
  refused at creation with `graph::status_t::PERMISSION_DENIED`, on either role, and counted by
  the new `tr::net::quic_insecure_refusals()` / `tr::net::webtransport_insecure_refusals()`;
  `insecure = 0` is accepted as before. The key is never silently ignored. **Migration:** reach a
  self-signed peer with `ca` (verification stays on), or, in a development build only, add
  `static constexpr bool kAllowInsecureTls = true;` to its `config_override.hpp` — the checked-in
  preset `cpp/core/tests/insecure-tls/libtracer/config_override.hpp` does that. Direct construction
  with `quic_dial_tls_t` / `webtransport_dial_tls_t` `.insecure_no_verify` is unchanged.

- **The two link modules are opt-in: `kBusLinks` and `kSelfHealLinks` default to `false`
  ([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670); re-rules
  [#1548](https://github.com/avatarsd-llc/libtracer/issues/1548)'s default).** The lean choice
  is now the default. `default_config_t::kBusLinks` (the ADR-0044 peer-named tier, ~2,078 B of
  rv32 flash) and `default_config_t::kSelfHealLinks` (the RFC-0014 §4 S5 liveness engine,
  ~4,336 B on an ESP32-C6 image) are both `false`, and the CMake switches that compile their
  translation units follow: `LIBTRACER_TRANSPORT_CAN` (CAN is a bus by construction) and
  `LIBTRACER_SELF_HEAL_LINKS` now default **OFF**, except in this project's own top-level test
  build (`-DBUILD_TESTING=ON`), which compiles them and opts in through its preset fragment
  `cpp/core/tests/instrumented/libtracer/config_override.hpp`. `cpp/bench/` opts in through
  `cpp/bench/preset/`. **Observable on a stock build:** a `peer_named=true` tcp/ws listener SPEC is
  answered `TYPE_MISMATCH` and a directly constructed one reports `ok() == false`; the built-in
  `udp`/`tcp`/`ws` DIAL kinds dial eagerly at creation (no `DORMANT`, no redial or backoff —
  the pre-#1548 behaviour); a custom `self_heal_dial` kind is refused at
  `register_transport_type`. **Migration — opt in explicitly:** add
  `static constexpr bool kBusLinks = true;` and/or `static constexpr bool kSelfHealLinks = true;`
  to your `libtracer/config_override.hpp` fragment, and pass `-DLIBTRACER_TRANSPORT_CAN=ON` /
  `-DLIBTRACER_SELF_HEAL_LINKS=ON` for the TUs (ESP-IDF: `CONFIG_LIBTRACER_BUS_LINKS=y`, which
  the new `CONFIG_LIBTRACER_WS_SERVER` selects, / `CONFIG_LIBTRACER_SELF_HEAL_LINKS=y`; PlatformIO: `custom_libtracer_bus_links = yes` /
  `custom_libtracer_self_heal_links = yes`). A half opt-in is loud: `transport_can.cpp` and
  `self_heal_link.cpp` `static_assert` their member, and a member without its TU is a link error.

- **`graph_t`'s two instrumentation counters are compiled out by default:
  `config_t::kInstrumentCounters` ([#1664](https://github.com/avatarsd-llc/libtracer/issues/1664)).**
  `ancestor_walks()` (RFC-0005) and `target_canonical_resolves()` (#830) were a relaxed 64-bit
  `fetch_add` per ancestor-walking write and per unbound target-edge delivery, on node-wide
  counters nothing in the library reads — a libatomic call on rv32. The new
  `default_config_t::kInstrumentCounters` (default `false`, derived spelling
  `tr::graph::kInstrumentCounters`) decides whether they exist. Lean: `sizeof(graph_t)` −16 B
  (x86-64 968 → 952, rv32 416 → 400), `dispatch_edge_target` −16 B, both increment sites gone;
  both accessors stay and answer `0`. Opt in with an override fragment line
  `static constexpr bool kInstrumentCounters = true;` — the core test build does so through the
  preset `cpp/core/tests/instrumented/libtracer/config_override.hpp`, and the `cpp/bench/` build through
  `-DLIBTRACER_INSTRUMENT_COUNTERS=ON` (which also gates `bench_target_binding`). **Observable:**
  code that asserted on either counter against a stock build now reads `0`; gate such
  assertions on `tr::graph::kInstrumentCounters`.

- **`tr::net::conn_settings_t::keepalive_ms` is removed
  ([#1666](https://github.com/avatarsd-llc/libtracer/issues/1666)).** It was parsed from the
  `keepalive` config key and read by nothing, yet every transport vertex carried it (the
  ADR-0043 §5 leanness rule). `sizeof(conn_settings_t)` drops 88 → 80 B on x86-64 (68 → 64 B
  on ILP32). The `keepalive` key is still **accepted** — existing configs parse and create as
  before — and is ignored like any unknown pair; `conn_spec_t::keepalive_ms` still emits it.
  **Migration:** drop reads of `settings_of(...)->keepalive_ms`; a kind that needs a keepalive
  parses its own key from the raw config TLV its factory receives.

- **One surface for memory, per-vertex policy, graph-wide seams and link construction (RFC 0028
  slice 10; [#1593](https://github.com/avatarsd-llc/libtracer/issues/1593),
  [#1606](https://github.com/avatarsd-llc/libtracer/issues/1606) asks 1–2).** This is the
  v0.17.0 breaking bump. No compatibility shims are left behind. `graph_t`'s public surface goes
  from **91 to 82 members** (doxygen `memberdef`s; 80 → 72 distinct names): eleven setters are
  removed, and `set_policy`, `set_hooks` and `hooks` are added. Names used by earlier entries in
  this section (`set_share_threshold_bytes`, `set_retention`, `set_ring_source`) are the
  slice-10 spellings listed below. Producer-own at 16 B now costs **1 allocation** (was 2),
  and each allocation is 8 B larger because the header is padded to the block alignment.
  - **`mem::mem_backend_t` IS a `mem::block_source_t`.** It gains `try_alloc`/`release`/`name`
    from the substrate. `alloc(size, hint)` and `destroy(seg)` now have defaults that place the
    `segment_t` header and the payload in **one** block drawn through `try_alloc`. `destroy`
    is no longer pure virtual. `heap_backend_t` makes one `heap_source_t::acquire` per segment
    (was two). **Migration:** a backend that implements `alloc`/`destroy` itself keeps working.
    A new backend can implement only `try_alloc`/`release` and inherit the one-block layout. Code
    that passed a backend where a `block_source_t&` is wanted now compiles directly.
  - **`graph_t(mem::block_source_t& src = mem::heap_source(), graph_hooks_t hooks = {})` is the
    one constructor.** The pointer form `graph_t(block_source_t*)` is removed.
    **Migration:** `graph_t g{&pool};` → `graph_t g{pool};`, and
    `graph_t g{nullptr};` → `graph_t g;`.
  - **`graph_hooks_t` replaces the five `configure_*` verbs.** It has five
    `graph_hook_t<Fn>{fn, ctx}` members: `subject_resolver`, `subscription_observer`,
    `remote_delivery`, `wire_target` and `stats_sampler`. Pass them at construction or install
    them later with `set_hooks(const graph_hooks_t&)`; `hooks()` reads them back.
    `configure_subject_resolver`, `configure_subscription_observer`,
    `configure_remote_delivery_sink`, `configure_wire_target_resolver` and
    `configure_stats_sampler` are removed. `fwd_router_t` installs its three hooks by
    read-modify-write, so an application's resolver survives the router's construction.
    **Migration:** `g.configure_subject_resolver(fn, ctx);` →
    `graph_t g{src, {.subject_resolver = {fn, ctx}}};`. After construction, use
    `auto h = g.hooks(); h.subject_resolver = {fn, ctx}; g.set_hooks(h);`.
  - **`vertex_policy_t` replaces six per-vertex setters.** Its members are `retention`
    (optional), `depth`, `share_threshold_bytes`, `ring_source`, `ring_reliable`,
    `delivery_mode` and `app_fields` (an `app_fields_decl_t`, owning or borrowed).
    `register_vertex`, `try_register_vertex` and `register_vertex_key` take it by value, as
    the parameter before `rights`. `set_policy(v, vertex_policy_t)` re-declares it. The policy is
    applied **whole**: a member left at its default resets that property. An illegal policy
    returns `SCHEMA_NOT_FOUND` before anything registers, and an owning field table is moved
    in, not copied. `set_retention`, `set_ring_source`, `set_share_threshold_bytes`,
    `set_delivery_mode`, `set_app_fields` and `set_app_fields_static` are removed. The getters
    (`retention`, `share_threshold_bytes`, `ring_reserved_bytes`, `stream_gaps`) stay.
    **Migration:** `v = g.register_vertex(p, role_t::STREAM); g.set_retention(v, retention_t::N,
    8); g.set_ring_source(v, &pool, true);` → `v = g.register_vertex(p, role_t::STREAM, {},
    {.retention = retention_t::N, .depth = 8, .ring_source = &pool, .ring_reliable = true});`.
    `g.set_app_fields(v, std::move(tbl));` → `(void)g.set_policy(v, {.app_fields =
    std::move(tbl)});`. Rights passed positionally move one slot right:
    `register_vertex(p, role, h, rights)` → `register_vertex(p, role, h, {}, rights)`. Several
    sequential setters on one vertex become ONE policy. Two separate `set_policy` calls would
    reset each other.
  - **One reader-guard trait for the LKV slot and the synchronised pool (§5.6).** The new
    `libtracer/reader_guard.hpp` holds the `graph::reader_guard` concept: noexcept
    `lock`/`unlock`, `static G& for_address(const void*)`, and the `is_isr_safe`,
    `is_nonblocking`, `may_spin` and `name` traits. It also holds `guard_scope_t<G>`,
    `mutex_guard_t` and `no_guard_t`. `mem::synchronized_pool_t<Sync = graph::reader_guard_t>`
    takes any `reader_guard`, and it refuses a `may_spin` guard when `kSpinWaitSafe` is false.
    `lkv_slot` is now a concept, and `locked_slot_t<G>` requires a `reader_guard`.
    `mem::pool_sync_policy`, `mem::spin_sync_t`, the `mem::sync_pool_t` alias and
    `graph::guard_for_t` are removed. **Migration:** `mem::sync_pool_t pool{...};` →
    `mem::synchronized_pool_t<> pool{...};`. A custom policy with `lock()`/`unlock()` members
    becomes a `reader_guard`: add a `static G& for_address(const void*)` returning the shared
    instance, plus the four traits.
  - **`fwd_router_t(graph_t&, const router_planes_t& = {})`.** The six trailing positional
    parameters become one aggregate `router_planes_t{label_src, rx, flat,
    max_label_bindings_per_link, egress, retained}`, with the same defaults. **Migration:**
    `fwd_router_t r{g, &lbl, &rx, &flat};` → `fwd_router_t r{g, {.label_src = &lbl, .rx =
    &rx, .flat = &flat}};`.
  - **Link config aggregates.** Every built-in link takes `(address…, const X_config_t& = {})`
    in place of its positional tail. Link memory is one `link_memory_t{rx, io}`: `rx` is the
    receive backend and `io` is the egress store. The config types are:
    - `udp_config_t{memory, max_frame, recv_stack}`
    - `tcp_config_t{memory, max_frame, recv_stack, defer_recv, …}`
    - `tcp_server_config_t{memory, max_frame, max_peers, peer_named, recv_stack, …}`
    - `ws_client_config_t{memory, max_frame, recv_stack, defer_recv, liveness_window_ms,
      max_handshake}`
    - `ws_server_config_t{memory, max_frame, max_peers, peer_named, recv_stack,
      liveness_window_ms, max_handshake}`
    - `quic_config_t` and `webtransport_config_t`, whose TLS struct stays its own parameter.

    `socketcan_transport_t` keeps its signature. **Migration:** a positional argument moves to
    the member of the same name. `backend` → `.memory.rx`, and `egress_src` → `.memory.io`.
    Example: `transport_ws_server s(port, &pool, 0, 0, true);` → `transport_ws_server s(port,
    {.memory = {.rx = &pool}, .peer_named = true});`.

- **Scatter-gather egress and the ingress loan (RFC 0028 slice 9, L4 + L8; closes the egress
  half of [#1620](https://github.com/avatarsd-llc/libtracer/issues/1620) and
  [#1626](https://github.com/avatarsd-llc/libtracer/issues/1626)).** A link that queues a frame
  now keeps the value it carries (one reference) and copies only the frame's head, and a large
  receive block now carries the header of the value that will be stored from it.
  - **New virtual `transport_t::send(std::span<const std::span<const std::byte>> head, const
    graph::value_t& value)`.** The default lowers to `send(head ++ value.links())` through an
    8-entry inline table, so every existing link keeps working unchanged. `tcp_transport_t` and
    the ESP `httpd_ws_link_t` override it to queue a retained record. `fwd_router_t::deliver_remote`
    calls it for every full-route delivery and no longer draws an iov table from the graph's
    control source. As a result, `router_stats_t::delivery_iov_dropped` stays 0 in practice.
    **Migration:** a link that queues frames overrides the new virtual; a `using
    transport_t::send;` is needed wherever a link overrides only one `send` overload.
  - **`tx_handoff_t::next()` returns `tx_handoff_t::record_t`** (the copied `bytes` plus an
    optional retained `value`) instead of `std::span<std::byte>`, and `admit(fill)` gains an
    optional `const value_t* retain`. **Migration:** a drain loop writes `rec.bytes` followed by
    `rec.value->links()` when `rec.value` is set, and ends on `!rec` instead of `rec.empty()`.
  - **The ingress loan.** `view::alloc_rx(backend, len, loan_min)` returns an `rx_block_t`
    `{seg, off}`. At or above `loan_min` it is one block holding `kRxLoanBytes` of reserve (48 B
    on 64-bit, 32 B on 32-bit) in front of the frame, marked by the new `segment_t::rx_loan`
    byte (it fills padding, so `sizeof(segment_t)` is unchanged). `value_t::make(rope_t&&)`
    places a one-link value over such a block **in** the reserve, with no draw from the graph's
    source, and `value_t::is_loaned()` reports it. The TCP and host WebSocket receive paths
    reserve at the build's `kShareThresholdBytes`; ESP (`SIZE_MAX`) never reserves.
    `length_prefix_framer::on_prefix` gains `loan_min` (default `SIZE_MAX`), and
    `prefix_decision_t` gains `off`. **Migration:** a pull-loop transport reads into
    `seg->bytes.data() + dec.off` and delivers `view_t{seg, dec.off, len}`.
  - Bench (`bench_lean_value_path`, host): `egress-queued` 1 whole-frame copy → **0 copies, 0
    allocations**; `ingress-pin-noack` (a delivery-shaped `FWD{WRITE}`) 1 allocation / 40 B →
    **0 / 0 B**; `ingress-pin` (acked) 3 / 121 B → 2 / 81 B (the reply head remains).
    Symbol ratchet: `dispatch_edge_target` 427 → 384 B (slice 7's inline flip reversed), and
    every other pin is +0.

- **One callback idiom and one read type (RFC 0028 slice 7, D10 + D11; part of
  [#1624](https://github.com/avatarsd-llc/libtracer/issues/1624) and
  [#1620](https://github.com/avatarsd-llc/libtracer/issues/1620)).** Every graph seam is a
  `{fn, ctx}` pair and every value read answers a `value_ref_t`. No shims — every in-tree
  caller, test, example and bench moved.

  - **New: `tr::graph::hook_t<R(A...)>` and `tr::graph::thunk` (`hook.hpp`).** A hook is
    `{fn, ctx}` — 16 B, trivially copyable, owns nothing; `fn`'s first argument is `ctx`, which
    the caller keeps alive for as long as the vertex is registered. `thunk(f)` builds one over a
    callable you keep alive (`ctx = &f`); a captureless lambda may be passed as a temporary
    (its hook needs nothing alive), a capturing one may not (it does not compile).
  - **`handlers_t`: all six seams are `hook_t`s** (`on_read`, `on_write`, `on_children`,
    `on_admit`, `on_app_field_admit`, `on_app_field_write`): `sizeof(handlers_t)` 216 → **96 B**,
    the per-vertex seam block `value_handlers_t` 96 → **48 B**, and the app-field group's apply
    seam 32 → 16 B. A parked seam now frees without running user code.
  - **`on_write` and `on_admit` take `const value_t&`, not `const rope_t&`.** A HANDLER target of
    a subscription is handed the block the source published — no clone of its links, as a
    stored target adopts it (slice 4) — and an admission filter reads the same block.
    `bench_lean_value_path`'s new `local-handler` row: 1 block / 40 B per publish at K = 1, 8,
    32 (unchanged — the old per-handler clone fit the rope's inline links, so it was 2 refcount
    RMWs per link per handler, not a block; a ≥ 3-link value also spilled a 72 B reserve per
    handler, now gone), and K = 32 falls from ~1,760 to ~1,190 ns. **The value is borrowed for
    the call:** it may be storage on the writer's stack (a local write, a relay). A handler that
    keeps it takes **`value_ref_t::keep(value)`** (new) — a refcount share of a published block,
    one block of copied links out of stack storage — and never keeps the reference or its
    address. `value_t` has the whole read surface a handler used on the rope (`links()`,
    `only()`, `total_length()`, `flatten()`, `materialize()`, `walk()`); `value.rope()` makes a
    rope when a rope-typed API needs one.
  - **`handlers_t::payload_rights` removed** — the rows are not a seam. They are the new
    trailing `std::span<const payload_right_t> rights` argument of `register_vertex`,
    `try_register_vertex` and `register_vertex_key` (borrowed for the call, copied onto the
    graph under the registration lock, so the declaration is still in force before the first
    write).
  - **`graph_t::child_factory_t` is a `hook_t`** (`register_child_type(type, factory)`).
  - **`history(vertex_handle_t) -> result_t<std::vector<rope_t>>` removed** →
    `history(vertex_handle_t, std::span<value_ref_t> out) -> result_t<std::size_t>`: fills the
    newest `min(out.size(), retained)` entries oldest first, each a refcount share. **Allocates
    nothing** (was one vector per call). A span of the declared `retention_t::N` depth holds the
    whole ring.
  - **`read(vertex_handle_t, const field_path_t&, caller)` answers `result_t<value_ref_t>`**
    (was `result_t<rope_t>`). An empty field is now the published reference itself (no rope
    clone); a composed field is wrapped once, as `read(const path_t&)` already did.

  **Migration recipe** (the ~100 downstream handler lambdas):

  ```cpp
  // before
  h.on_write = [this](const rope_t& v, const write_ctx_t& w) -> result_t<void> { return apply(v, w); };
  h.on_read  = [this]() -> result_t<rope_t> { return current(); };
  h.payload_rights = {{type_t::SPEC, acl_right_t::CREATE}};
  g.register_vertex(p, role_t::HANDLER, std::move(h));
  auto ring = g.history(v);                 // std::vector<rope_t>
  auto f = g.read(v, field);  f->flatten(); // rope_t
  // after
  h.on_write = {[](void* self, const value_t& v, const write_ctx_t& w) -> result_t<void> {
                    return static_cast<device_t*>(self)->apply(v, w);  // apply takes const value_t&
                }, this};
  h.on_read  = {[](void* self) -> result_t<rope_t> { return static_cast<device_t*>(self)->current(); }, this};
  const payload_right_t rights[] = {{type_t::SPEC, acl_right_t::CREATE}};
  g.register_vertex(p, role_t::HANDLER, h, rights);
  std::array<value_ref_t, kDepth> ring;  auto n = g.history(v, ring);  // *n entries, 0 allocs
  auto f = g.read(v, field);  (*f)->flatten();                        // value_ref_t
  ```

  One line: `seam = [cap](args){…}` → `seam = {[](void* ctx, args){…}, ctx}` (or
  `seam = tr::graph::thunk(named_lambda)`), `const rope_t&` → `const value_t&`, and anything
  kept past the call → `value_ref_t::keep(value)`.

- **`retention_t` replaces `set_history_depth` and the role-encoded retention (RFC 0028
  slice 6, D4).** What a vertex keeps after a write is one owner-side policy,
  `retention_t { NONE, LAST, N }` (`app_fields.hpp`), on the vertex and on each app field. Each
  role keeps its default (HANDLER `NONE`, STORED_VALUE `LAST`, STREAM `N` at depth 1), so an
  unchanged caller sees no behaviour change. No shims — every in-tree caller, test, example and
  bench moved.

  - **`graph.hpp` — `set_history_depth(vertex_handle_t, std::uint32_t)` removed.** Rewrite
    `g.set_history_depth(v, n)` as `(void)g.set_retention(v, tr::graph::retention_t::N, n)`.
    `set_retention(vertex_handle_t, retention_t, std::uint32_t depth = 1) -> result_t<void>`
    and `retention(vertex_handle_t) -> retention_t` added. An illegal pairing (a HANDLER asked
    to retain, a STORED_VALUE asked for a ring, a STREAM asked for `LAST`) answers
    `SCHEMA_NOT_FOUND` and changes nothing — where `set_history_depth` on a non-STREAM stored
    the number silently.
  - **`NONE` on a value vertex is the pure relay** (§11 ruling 3: permitted, not a named role).
    A write is delivered to every subscriber and released; the write sequence still moves;
    `read` answers `NOT_FOUND`; `assign` and `propagate` refuse with `SCHEMA_NOT_FOUND`, as on a
    HANDLER. Switching to `NONE` drops the held value and every ring entry. A direct write whose
    subscribers are all callbacks delivers from the writer's stack: `bench_lean_value_path`'s
    new `local-none` row is **0 allocations / 0 B per publish** at K = 1, 8, 32 and every size,
    against `local-cb`'s 1 / 40 B. The bit lives in `vertex_t`'s flag byte: `sizeof(vertex_t)`
    does not move.
  - **`app_fields.hpp` — `app_field_t::retention` and `app_field_slot_t::retention` added**
    (one byte, in padding after `access`; both structs keep their size), defaulting from the
    access: `wo` is `NONE`, `ro` / `rw` are `LAST`. **A `wo` field now stores nothing**: its
    write reaches `on_app_field_write` and the lazy `values` store is never allocated on its
    account (it used to store bytes nobody could read); an install-time value on it is dropped.
    An `ro`/`rw` field declared `NONE` is applied and reads back `NOT_FOUND`. A positional
    `app_field_slot_t{name, access, descriptor}` initializer now spells the retention third.
  - **`vertex.hpp` — the STREAM ring's entries live in their own reservations.** The
    `std::deque<ring_entry_t>` is gone: `ring_state_t` is an intrusive doubly-linked list
    (`head`, `tail`, `count`, `push_back`, `pop_front`), and each `ring_entry_t` is placed at the
    front of the block its admission reserved from the receiver's injected `block_source_t` —
    so the ring draws nothing from the global heap (the deque took a chunk every 16 appends and
    a ~512 B map). `ring_entry_t::token` removed (the entry IS the reservation) and `prev` /
    `next` added; `kRingEntryOverhead` is now `sizeof(ring_entry_t)` (40 B on 64-bit, was 48);
    `release_reservation` takes the entry by pointer and destroys it.
    `vertex_ext_t::history_keep_last` is `retention_depth`; `vertex_t::set_history_depth` /
    `history_depth` are `set_retention` / `retention_depth`, and `retention()` /
    `retains_none()` are added.

- **The copy-or-share threshold replaces the pin ratio (RFC 0028 slice 5, D3).** A written
  value is now SHARED (the stored value links the inbound receive segment, zero copy) iff its
  TLV is **at least** the target vertex's `share_threshold_bytes` and trailer-less, and
  otherwise COPIED — and the copy lands **inline in the value's own block** (§5.1), so a
  below-threshold ingress publish costs ONE allocation of header + bytes where it cost three
  (the value's link block, the copied segment's header, its bytes). The absolute payload size
  is the variable RFC-0022 §6 actually measured; the ratio was the rig's rotation knob (#774).
  Host default 4,096 B (§11 ruling 2); the ESP-IDF component binds `SIZE_MAX` (copy always),
  exactly its previous never-pin posture. `bench_lean_value_path`: `ingress-copy` (16 B)
  5 → 3 allocations per publish, 181 → 181 B; `ingress-pin` unchanged at 3 / 121 B.
  No shims — every in-tree caller, test, example and bench moved.

  - **`config.hpp` — `kPinNever` and `default_config_t::kPinPayloadRatio` (and the derived
    `tr::graph::kPinPayloadRatio`) removed;** `default_config_t::kShareThresholdBytes`
    (`std::size_t`, 4096) and the derived `tr::graph::kShareThresholdBytes` added. `0` shares
    always, `SIZE_MAX` copies always.
  - **`graph.hpp` — `set_pin_payload_ratio(vertex_handle_t, std::uint32_t)` and
    `pin_payload_ratio(vertex_handle_t)` removed;** `set_share_threshold_bytes(vertex_handle_t,
    std::size_t)` and `share_threshold_bytes(vertex_handle_t) -> std::size_t` added. Owner-side,
    no wire surface, nothing inherited — the same contract the ratio had.
  - **`vertex.hpp` — `vertex_ext_t::pin_payload_ratio` is `share_threshold_bytes`** (still a
    32-bit word beside `history_keep_last` — `retention_depth` since slice 6 — saturating: `UINT32_MAX` reads back as `SIZE_MAX`),
    so `sizeof(vertex_ext_t)` does not move; `vertex_t::set_pin_payload_ratio` /
    `pin_payload_ratio` are `set_share_threshold_bytes` / `share_threshold_bytes`; new free
    function `saturate_threshold`.
  - **`value.hpp` — the inline arm.** `value_t::make_inline(len, source)` (one block of
    `inline_bytes_for(len)` = 80 + len on 64-bit, 44 + len on rv32: header, one `view_t` link,
    an embedded `segment_t`, the bytes), `make_copy(span, source)`, `inline_bytes()` (the
    maker's fill window), `is_inline()`, `inline_owner(link)`, `inline_bytes_for(len)`; the
    `inline_value_backend_t` reclaimer and `inline_value_backend()`. `make(rope_t&&, …)` now
    ADOPTS a rope that is exactly one live inline value's bytes (one reference, no draw).
    `block_bytes()` answers the inline size for an inline value.
  - **The terminus's ownership copy moved seams.** It used to draw from the router's `flat`
    `mem_backend_t` (#793, #801); it is now the value's own block, drawn from the graph's
    `block_source_t` (`graph_t::control_source()`) — the source every published value is
    drawn from (D9). A node that bounds its graph's source bounds the copy; a refusal is still
    BACKPRESSURE by value. A payload whose rope-tier links are not all host-resident still
    takes the old `flat` flatten.

- **`value_t` replaces the LKV wrapper (RFC 0028 slice 3, D1 + the first half of D9).** A
  publish now costs ONE block — an intrusive refcounted `value_t` (`value.hpp`, new: a 16 B
  header on 64-bit / 12 B on rv32, followed by its `view_t` link chain) drawn from the
  vertex's `block_source_t` — where it used to cost a `std::shared_ptr<const rope_t>` control
  block plus an 80 B `rope_t` through a `std::pmr` channel. `bench_lean_value_path local-cb`:
  1 alloc / 104 B → 1 alloc / 40 B per publish. `sizeof(vertex_t)` 96 → 88 on 64-bit
  (`config_t::kMaxVertexBytes64` re-pinned; rv32 stays 72). No shims and no deprecated
  aliases — every in-tree caller, test, example and bench moved.

  - **`value.hpp` — new.** `tr::graph::value_t` (`make(rope_t&&, block_source_t&)`,
    `make(std::span<const view_t>, block_source_t&)`, `retain`, static `release`, `use_count`,
    `links`, `only`, `walk`, `rope` / `try_rope`, `materialize`, `flatten`, `to_iovec` and
    their `try_` forms, `bytes_for`); `tr::graph::value_ref_t` moved here from `vertex.hpp`
    and is now a handle over an intrusive `value_t*` (`adopt`, `share`, `composed`, copy =
    retain; the `std::shared_ptr` constructor is gone; `composed` may hand back an EMPTY
    handle when the heap refuses); `tr::graph::value_storage_t<N>` — an on-stack `value_t`
    with up to `N` links for handing an unstored write to a HANDLER sink without a heap draw.
  - **`subscriber.hpp` — `subscriber_fn_t` is `void (*)(void* ctx, const value_t& value)`**
    (was `const rope_t&`); `edge_latch_t::value` is a `value_ref_t`. `graph_t::subscribe`'s
    lambda sugar requires `std::invocable<F&, const value_t&>`.
  - **`graph.hpp` — `remote_delivery_fn_t` takes `const value_t&`;** `store_value` returns
    `result_t<value_ref_t>`; `drain_unflushed` fills a `std::vector<value_ref_t>`.
    `fwd_router_t::deliver_remote` takes `const graph::value_t&` to match.
  - **`vertex.hpp` — `try_make_lkv` removed;** `store(rope_t, std::pmr::memory_resource*)`
    is `store(const value_ref_t&)`; `read_stored` returns a `value_ref_t`;
    `ring_entry_t::value` is a `value_ref_t`; `ring_admit` / `drain_unflushed` follow.
  - **`lkv_slot.hpp` — both slot policies speak `value_t*`:** `store(value_t*)` ADOPTS the
    reference it is handed (a `false` return leaves it the caller's), `load()` returns a
    `value_ref_t`; the `value_ptr_t` alias is gone; `detail_hp::node_t::sp` is `v`
    (`const value_t*`).
  - **`rope.hpp` — `links()` gains a mutable overload** (what `value_t::make` moves out of).
  - **`mem_source.hpp` / `mem_heap.hpp` — the test-only `tr::detail::probe_fail_hook` /
    `probe_hook_ok` seam moved down to `mem_source.hpp`** (same names), and the
    process-default `heap_source_t::try_alloc` honours it, so an injected refusal reaches a
    `value_t` draw. `heap_source_t::acquire` — the direct-call arm — does not consult it.

## [0.16.1] — 2026-09-29

### Added

- **`tr::net::fwd_router_t` takes an optional seventh seam, `retained`**
  ([#1610](https://github.com/avatarsd-llc/libtracer/issues/1610)). A remote SUBSCRIBE's two
  life-of-the-subscription allocations draw from it; it defaults to `flat` when not injected,
  so existing six-argument callers are unchanged.

- **BREAKING — enqueue-then-write in the stream links (RFC 0028 slice 2; fixes
  [#1619](https://github.com/avatarsd-llc/libtracer/issues/1619)).** A stalled or silent peer can
  no longer stall an unrelated writer. Wire-neutral: no frame changes shape.

  - **`tx_handoff.hpp` — `tr::net::tx_handoff_t`, new.** A bounded enqueue-then-write queue: a
    link's lock guards the queue and a "writer in flight" flag and is never held across I/O. The
    publisher that finds no write in flight becomes the writer; one that finds a write in flight
    copies its record into a slot and returns at once; one that finds every slot taken drops it
    and the link counts it. Slot storage comes from a failable `block_source_t`.
  - **`posix_endpoint.hpp` — the single-peer stream senders (`tcp_transport_t`,
    `transport_ws_client`) send through `stream_endpoint_t::handoff_send`.** A second publisher
    no longer waits on `write_m_` for the rest of another publisher's write to a peer that
    stopped reading (it used to wait up to the whole liveness window). Behaviour change: when
    more than `stream_endpoint_t::kTxQueueDepth` (8) records are already waiting behind the
    writer, the next one is dropped and counted in `dropped_tx()` instead of waited on. The
    writer still waits on I/O — its own record, then each queued record it drains — bounded per
    record by the liveness window (#838), and the peer is torn down after
    `kMaxConsecutiveStalls` (3) stalled writes in a row, so the writer pays at most three
    windows.
    **Removed:** `stream_endpoint_t::send_all_locked` (protected, no caller) — use
    `handoff_send`.

### Changed

- **`tr::net::fwd_router_t`'s four peer-reachable ownership copies draw from its injected
  `flat` backend, never the global heap**
  ([#1582](https://github.com/avatarsd-llc/libtracer/issues/1582)). The COMPACT delivery
  payload copy (both the memoized warm arm and the cold `deliver_local` arm) and the host-local
  `subscribe_toward` door's return-route PATH TLV and `SUBSCRIBER` TLV took the one-argument
  `view::over_bytes` — an unbounded heap draw on a receive thread behind no ACL — while the
  router already held `flat` for exactly this. A refusal is answered as before: a counted
  `delivery_drops().out_of_memory` for the two deliveries, `BACKPRESSURE` by value for the
  subscribe; there is no heap fallback. A host that size-classes `flat` now sees these draws
  there (one per COMPACT delivery; two per host-local subscribe, retained for the subscription's
  life). Wire-neutral; an un-injected router is unchanged. Test: `router_flat_seam_test`.

### Removed

- **BREAKING — `tr::net::transport_vertex_t::module_for_locked` is removed**
  ([#1602](https://github.com/avatarsd-llc/libtracer/issues/1602)). It had no internal caller
  since S7; its body is folded into the public `module_for`, which takes the lock itself. A
  caller that held `ctl_m_` and called the `_locked` form calls `module_for` without the lock.

- **BREAKING — `tr::graph::sp_atomic_slot_t` is removed; the default LKV slot is now the new
  `single_writer_slot_t`**
  ([#1618](https://github.com/avatarsd-llc/libtracer/issues/1618), RFC 0028 §5.5 slice 1,
  [#1627](https://github.com/avatarsd-llc/libtracer/pull/1627)). The removed slot was
  `std::atomic<std::shared_ptr<const rope_t>>`, which libstdc++ implements with a pointer-lock bit
  that `load` and `store` spin on with `sched_yield`. On a priority-preemptive single core,
  `sched_yield` yields only to equal or higher priority, so a high-priority reader that preempted
  a low-priority writer inside that window spun until the task watchdog fired. It was the default
  on every target, the ESP-IDF chip builds included, and nothing asserted against it.
  Reproduced on the host with two `SCHED_FIFO` threads pinned to one CPU: the reader livelocks on
  the first run.

  - **Added** `single_writer_slot_t` (and the template behind it,
    `basic_single_writer_slot_t<guard_t>`). It is a plain `shared_ptr`, swapped on publish and
    copied on read inside `config_t::reader_guard_t`. The displaced value is released after the
    guard closes, so no destructor runs with interrupts masked. A publish cannot fail, and the
    slot has no registry.
  - **Added** `default_config_t::kSingleWriter` (per-build, default `false`),
    `default_config_t::reader_guard_t`, `tr::graph::no_guard_t` (for a single-threaded build), and
    `tr::graph::mutex_guard_t` (the host guard: 64 cache-line-padded one-word locks striped by
    slot address — one `exchange` to take, one release store to give back; a contender re-reads
    briefly and then sleeps in bounded naps, never spinning on a descheduled holder). A
    `std::mutex` per stripe was the first cut and the blocking perf gate refused it
    ([#1628](https://github.com/avatarsd-llc/libtracer/pull/1628): `inproc-target-stored`
    −13 %, one guarded section per delivery); a parking mutex's unlock must fence or RMW to
    find its sleeper, and a lock whose contender sleeps on a timer has no wakeup to lose.
    `kSingleWriter` states the one-publisher contract; the guard serializes writers either way,
    so a build that breaks it stays memory-safe. It does **not** let the writer skip the guard:
    a `shared_ptr` is two words, so one reader can observe a half-done swap or retain a control
    block the writer has just released, single publisher or not. That shortcut becomes sound
    only with the one-word intrusive slot of RFC 0028 slice 3, and `lkv_slot.hpp` says why.
  - **Added** a mandatory `static constexpr bool may_spin` on every slot policy. `vertex.hpp`
    refuses a policy that does not declare it, and refuses one that declares `true` where
    `kSpinWaitSafe` is `false`. The `spin_slot_guard` ctest checks both refusals by their
    diagnostics. Both shipped policies declare `false`.
  - **Changed** `default_config_t::lkv_slot_t` from `sp_atomic_slot_t` to `single_writer_slot_t`
    and `default_config_t::reader_guard_t` to `mutex_guard_t`. The host perf gate passes with no
    allowance: bytes per vertex and per value are unchanged, and `mixed` is within noise.
    `hazard_slot_t` stays a host opt-in; on that gate it adds 23 B and one block per published
    value (its indirection node) and loses 24–30 % on `mixed`, because deferred reclamation of
    displaced values defeats the allocator's thread cache. An embedded target overrides
    `reader_guard_t` with an interrupt-masking guard.
  - **Changed** the `LIBTRACER_LKV_SLOT` CMake option to default to `single_writer_slot_t` and to
    accept only `single_writer_slot_t` or `hazard_slot_t`. `sp_atomic_slot_t` is a configure-time
    error.
  - **Migration:** an override fragment that named `sp_atomic_slot_t` drops the line to take
    `single_writer_slot_t`, or binds `hazard_slot_t`. A custom slot policy adds `may_spin`.

### Fixed

- **A request the `fwd_router_t` terminus cannot serve for want of memory is answered, not
  dropped** ([#1612](https://github.com/avatarsd-llc/libtracer/issues/1612)). The three resource
  arms of the terminus — the rx block source refusing the decode arena, the egress backend refusing
  the reply head, the rx source refusing the reply's iov table — counted a drop and returned, so
  the requester saw only its own timeout and a memory condition read as a lost frame or a dead
  link. Each arm now also emits an **addressed** `FWD{REPLY, kind=ERROR,
  STATUS{tr::flow::backpressure}}` whose `dst` is the request's own `src`, located by offset in the
  raw frame bytes (no decode, no arena) and built on the stack — the reply reaches **no allocator**,
  because the memory that just refused cannot fund it (reference 04 §"Exhaustion is a value" now
  states this corollary). The request's TF=0 wire-time stamp is echoed as on every other reply. A
  refused frame whose `src` cannot be located stays a counted drop with nothing on the wire. The
  counters are unchanged and still move; the forward hop is untouched. Wire-neutral for a
  conforming peer — the frame is the existing RFC-0004 §D error reply, emitted where silence was.
  Pinned by `cpp/core/tests/fwd_terminus_refusal_reply_test.cpp`, including a zero-global-allocation
  count across the refused receive.

## [0.16.0] — 2026-08-29

### Added

- **`vertex.hpp` — `tr::graph::admission_t`, `handlers_t::on_admit` and
  `handlers_t::on_app_field_admit`: a pre-store ADMISSION seam for stored-value and app-field
  writes.** Until now the only user callback in the write path was `on_write`, which runs on the
  HANDLER role alone — and a handler retains nothing. A consumer therefore had to choose between
  RETENTION (a `STORED_VALUE`/`STREAM` vertex, with its last-known-value, `await` wake and
  composed reads) and VALIDATION (a handler that can refuse), or keep both and reconcile them by
  hand. These two seams close that gap without moving anything else:

  - `std::function<admission_t(const rope_t&, const write_ctx_t&)> on_admit` runs inside
    `graph_t::store_value`, on the retaining roles, BEFORE the value is stored — therefore before
    the sequence bump, the `await` wake, a STREAM ring admission and every subscriber delivery.
    `admission_t` is `result_t<std::optional<rope_t>>`: `std::nullopt` accepts the write as
    written, a rope is stored INSTEAD of it (normalisation — and it is what every reader and
    subscriber then sees), and `std::unexpected(status)` refuses, propagating to the writer
    exactly as an `on_write` refusal does while the prior last-known-value stands. Every door
    that stores is filtered (`write`, `assign`, a `FWD{WRITE}` terminus, an inbound edge's
    delivery, each landing site of a branch decomposition); the owner's own writes included, told
    apart by `write_ctx_t::is_local_owner`. A HANDLER-role vertex still takes `on_write` and never
    this. A vertex that installs no filter pays one flag-bit test and no seam-block load.
  - `std::function<result_t<view_t>(std::string_view, const view_t&)> on_app_field_admit` is the
    same power on the RFC-0010 app-field plane: it runs below the ACL and writability gates and
    above the store, and may return the view it was handed (verbatim, the pre-existing
    behaviour), a different view (normalisation — stored, read back, and handed to the apply
    seam), or a status (refused — prior bytes intact, `on_app_field_write` unfired). The void
    `on_app_field_write` apply seam is unchanged and keeps firing exactly as before for admitted
    writes, so existing users need no edit.

  A refused delivery arriving at a filtered target over a local-target edge is now counted as
  `delivery_drops().denied` rather than `out_of_memory`: the store-failure leg reads the status
  instead of assuming a resource cause, which it no longer is in every case.

  Both filters are stored on the GRAPH, in the same insert-only immortal declaration list the
  RFC-0014 payload-right rows use, with one flag bit on the vertex saying they exist. No
  per-vertex structure grows: a vertex that installs no filter is byte-for-byte what it was, and
  so is one that bears a value seam or declares app fields.

- **`playout.hpp` — `tr::wire::playout_batch`, `playout_cursor_t`, `playout_clock_t`,
  `playout_sample_t`, `playout_report_t` and `playout_continuity_t`: the reference PLAYOUT
  helper, header-only** ([#1546](https://github.com/avatarsd-llc/libtracer/issues/1546),
  [RFC-0025](../../docs/spec/rfcs/0025-stream-class-values.md) §4.7's SHOULD, scope ruled
  2026-08-26). PLAYOUT is the one clock of §4.2.1's three-clock model that is never
  transmitted — the consumer derives it from the SAMPLE time in the batch's payload `TIME`
  (`0x0C`) child. This is that derivation, written once so every consumer spells it the same
  way, and its whole scope is two things:

  - **Per-sample timestamps.** `base + i × dt_ns` on a UNIFORM stream at **0 bytes per sample**
    (the §4.3 descriptor's `dt_ns` is a reader's fact the producer already declared), `base +
    offsets[i]` on a NON-UNIFORM one out of the packed `i32` run. A derivation that would leave
    the representable ns epoch is reported UNDATED, never wrapped into a plausible time.
  - **Late/gap flagging against a caller-supplied "now"** (`playout_clock_t`), with the
    caller's own lateness budget. `late` is a FLAG, never a disposition: a late sample is still
    visited, in order, like every other. A `tr::flow::address_shift_gap` the caller reports
    surfaces as `playout_continuity_t::GAP` and **resets the sequence expectation** — loss is
    never masked, and not one sample of the batch behind a gap is skipped.

  **Explicitly refused: reorder, de-jitter, interpolate, pace.** Those are consumer policy (a
  recorder wants none of them), and pacing *schedules* — RFC-0005's ban on timers stands
  unqualified (RFC-0025 §4.1.3, Amendment 4). Nothing here sleeps, arms a timer or reads a
  clock; the "now" is a number the application passes in, from its own thread and its own
  clock, above the graph. It is a pure value-consuming derivation: it allocates nothing (pinned
  by a global-`operator new` counter with a live-counter positive control), and the only state
  it carries — a two-scalar `playout_cursor_t` sequence expectation — is declared and owned by
  the CALLER. Header-only and in `tr::wire` because a batch is a value: an MCU pays the
  footprint only if it includes the header. Host tests only (`cpp/core/tests/playout_test.cpp`) —
  a receiver-side derivation has no wire-observable bytes, the reading §7 items 2/4/5/6/7/9
  already carry — so no conformance vector moves and no wire surface changes.

- **`tr::net::fwd_router_t::adopt_path_label`, `label_dispatch` (+ `label_dispatch_t`) and
  `fall_back_on_label_refusal` — the RFC-0027 ORIGIN, which closes the one seam the RFC left
  unwired three times** ([#1551](https://github.com/avatarsd-llc/libtracer/issues/1551),
  [RFC-0027](../../docs/spec/rfcs/0027-label-switched-path-compression.md) §6.1 amendment 8).
  Erratum 2 ended on it (*"what is still open, and is NOT ruled here"*), erratum 4 repeated it
  verbatim, and this file recorded it beside the car-4 forwarder work as *"not wired"*. Until now
  every label this codebase minted was written to a reply and then thrown away, and §7.2's deref
  was exercised only by tests that hand-built the labelled request.

  - **`adopt_path_label(path, link_name, reply)`** — the analogue of `adopt_binding`. It reads
    the decoded `FWD{REPLY}`'s `src` (erratum 4: the only region any hop ever labels), prepends
    the origin's own first-hop local part — the one hop no peer ever sees (§4.1) — and hands the
    body to `path_t::cache_path_label`, whose existing refusals are the whole validation.
  - **The handed spelling is cached VERBATIM, and the origin stands up NO mint table** (ruled
    2026-08-24). Its own part goes on as **literal segments**: amendment 7 keeps the label table
    opt-in and off by default because the per-hop saving is a **WIDE**-node claim (+2.3 ns/hop at
    width 1, +64.0 ns/hop at width 64) and an origin is very often the narrowest node on the
    route, while a mint is never load-bearing (§6.3). There is **no normalization and no
    completion pass**: a mixed spelling — labels where hops minted, strings where they did not —
    is the expected steady state (§5.2, `path-label/label-mixed`), not a degraded one.
  - **`label_dispatch(path)`** — the spend. The origin consumes its own literal head through the
    ordinary strip-K mount descent (ADR-0061, the same one a canonical `dst` takes) and puts the
    labelled residual on the wire as the next request's `dst`. No ACL right is taken and the
    asymmetry with `bound_dispatch` is deliberate: a binding's element 0 is a peer-visible
    reference that must be dereferenced and re-checked (§6.2), whereas this head is a NAME this
    node resolves locally. Every hop that reads a label re-checks the ACL at the vertex it
    dereferences (§8.2). A bus mount is refused — bus children are never labelled.
  - **`fall_back_on_label_refusal(path, reply)`** — §7.2, and nothing more: on
    `tr::path::not_found`, drop the cached spelling. The canonical bytes were never discarded, so
    the next operation goes out in strings and the reply after it re-mints. **No withdraw frame,
    no unbind, no lease, no TTL, no repair, no retry against a different slot** (§7.3). The
    identity is read narrowly, at `STATUS > ERROR > VALUE`: a denial or a malformed address says
    nothing about the spelling, and clearing on one would re-mint a label that was never the
    problem.
  - **Raw graph slot indices are NOT the label**, and it is written down because it will be
    proposed again: the 16/16 field cannot hold an unbounded deque position (a truncating cast
    there is a silent mis-delivery), it would freeze `graph_t`'s storage layout into protocol ABI,
    a dense global index space is an enumerable existence oracle that voids §8.3's per-peer
    ceiling, and a label's generation tracks spelling departure while `vertex_t::retire_gen_`
    tracks vertex retirement (ADR-0062) — different events, different meanings.
  - **`cpp/core/tests/path_label_origin_test.cpp`** closes the round trip against the production
    `fwd_router_t` on both ends, and `fwd/fwd-label-stale` — *"the bytes an origin sends after
    caching the spelling `fwd/fwd-label-mint-reply` came back with"* — is now **emitted by the
    origin** and pinned byte-exact instead of hand-built by a test.
  - **The symbol ratchet is unmoved (+0 B on every pin)**, and one line of the implementation is
    shaped by that: the residual `PATH` is emitted as `emit_header` + insert rather than
    `emit_tlv`, because one more inlinable `emit_tlv` call in this TU re-partitions GCC's inline
    budget and pushes `route_fwd_forward<rope_cursor>` back from 2620 B to the 2939 B shape the
    ratchet re-pinned away from — on a hop that executes none of this code. The emitted bytes are
    identical (`emit_tlv`'s only extra act is widening the length past 0xFFFF, and a labelled body
    is bounded by `kMaxPathBytes` long before that). Measured, not asserted: the same source with
    `emit_tlv` reads +319 B on that symbol.

- **`tr::graph::default_config_t::kSelfHealLinks` and `kSelfHealWorkerStackBytes` — the
  RFC-0014 S5 link-liveness engine becomes an excludable module with a sizable worker**
  ([#1470](https://github.com/avatarsd-llc/libtracer/issues/1470)). `cpp/links/common/src/self_heal_link.cpp`
  linked into every image unconditionally: measured by the reporter on an ESP32-C6 (riscv32,
  `-Os -fno-exceptions -fno-rtti`), `nm` on the linked ELF finds **4,336 B** of reachable
  `self_heal_link_t` symbols and **0 B** of `.dram0.bss`. Bound `false`, the mint site in
  `transport_vertex.cpp` and the four calls into the engine are discarded at compile time, so
  the linker never pulls the archive member in; the matching build switches
  (`LIBTRACER_SELF_HEAL_LINKS`, `CONFIG_LIBTRACER_SELF_HEAL_LINKS`) drop the TU as well.
  Measured host-side on the same source (x86-64, `RelWithDebInfo`, `size -t libtracer.a`):
  **−21,843 B of `.text`**. Both default to today's behaviour, so no existing build moves.

  **It is a REFUSAL, never a silent downgrade** — the `kBusLinks` rule (#375) applied to this
  module: `register_transport_type` does not catalogue a `self_heal_dial` kind on a closed-out
  build, so a `SPEC` naming it answers `SCHEMA_NOT_FOUND` and a debug build asserts at the
  registration. Registering it with the trait cleared would bring the connection up eagerly,
  with no redial and no liveness publishing, and say nothing. Note for readers sizing an image:
  the built-in `udp`/`tcp`/`ws` factories now DO set `self_heal_dial`
  ([#1548](https://github.com/avatarsd-llc/libtracer/issues/1548), the Changed entry below), so
  a stock host node that creates connections from config reaches the engine. They read this very
  knob at their own registration site, so binding it `false` leaves them catalogued and eager
  rather than refused — the refusal above is for a third-party kind that *claims* the engine.
  An ESP node that stages its links with `provide_link` still never reaches the engine at all,
  and is the target this knob is for.

  `kSelfHealWorkerStackBytes` is the second half, and it is not ESP-specific: the engine's
  worker was a bare `std::thread`, which has no stack-size parameter, so on any RTOS target it
  took the pthread default from the heap **per link** (12,288 B on the reporter's sdkconfig,
  against ~76 KB of free heap). It is now spawned with `pthread_create` +
  `pthread_attr_setstacksize` — the mechanism `posix_endpoint_t::start` and
  `socketcan_link_t::start` already use, honoured by glibc and by IDF's pthread alike — which
  also removes a `std::thread`-constructor `std::abort()` on spawn failure under
  `-fno-exceptions`. `0` (the default, and every host build) touches no attribute and leaves
  the spawn byte-for-byte as it shipped.

- **`tr::graph::payload_right_t` and `handlers_t::payload_rights` — a handler vertex may declare
  a payload-type → required-ACL-right table** ([#492](https://github.com/avatarsd-llc/libtracer/issues/492),
  [RFC-0014](../../docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
  §5.1 Amendment 2). The one value-write gate (`graph_t::write_impl`) hardcoded
  `acl_right_t::WRITE` for every vertex; it now asks the **vertex** which right a written TLV
  type costs. Absent declaration — every vertex in every existing program — is plain `WRITE` at
  **zero** cost: the rows are moved out of `handlers_t` at registration and kept on the graph in an
  insert-only, immortal list, so no vertex grows a byte (`vertex_t`, `vertex_ext_t` and the
  `value_handlers_t` seam block are all byte-identical, and the `reg_escape` memory probe measures
  the same 312 B / 4 blocks as before), and the write gate stops at one relaxed flag-bit test on a
  word it already holds. The selector is the written value's **leading TLV type and nothing else**: a
  content-keyed rule would run the vertex's own parsing ahead of the ACL check. An undeclared type
  falls back to `WRITE` (undeclared means `WRITE`, never ungated), the gate does not move, and a
  refusal still counts into the single-sited `delivery_drops_t::denied`.
  The transport **creator endpoint is the first user** and declares RFC-0014 §5's own mapping —
  `SPEC` ⇒ `CREATE`, `NAME` ⇒ `WRITE` — so a peer can hold create-but-not-remove or the reverse,
  delegable on the endpoint's own ACL with no right on the parent transport (§5 discharged). The
  contract is deliberately general: an application subtree-owner implementing create-on-write
  declares the same way, with no core change. Gated by `cpp/core/tests/payload_right_table_test.cpp`,
  which also pins **Amendment 3** (§2.1): a `conn:schema` catalog read answers the ordinary
  `POINT{NAME, SETTINGS{…}}` envelope with an **empty `SETTINGS`** for a module that declares no
  catalog — never `SCHEMA_NOT_FOUND`, which would make the §6 creatability probe ambiguous.

- **`tr::graph::graph_t::value_backend()`** — the `mem_backend_t` every `view::segment_t` the
  graph owns is drawn from ([#873](https://github.com/avatarsd-llc/libtracer/issues/873)
  phase 3). `mem::heap_backend` for a process-default graph, the graph's own
  `mem::source_backend_t` over the injected source otherwise. Published for the reason
  `control_source()` and `default_ring_source()` are — census and observable wiring — and
  because the read-back encoders in `graph.cpp` are free functions that need to name it.

- **`tr::mem::heap_source_t::acquire` / `reclaim`** — the platform-heap arms as `static`,
  non-virtual entry points, so a caller that must not pay a virtual draw can still express
  its acquisition on the substrate ([#873](https://github.com/avatarsd-llc/libtracer/issues/873)
  phase 3). `try_alloc` / `release` forward to them unchanged.

- **`mem_source_backend.hpp` — `tr::mem::source_backend_t`: the `mem_backend_t` WRAPPER over a
  `block_source_t`** ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1,
  [ADR-0079](../../docs/adr/0079-allocation-store-composition-defaults-to-per-plane-mid.md)
  amendment 2026-08-27). ADR-0079 kept `mem_backend_t` separate from `block_source_t` because a
  segment carries what raw bytes do not — an intrusive refcount and the DMA cache-op hooks. The
  2026-08-26 ruling settled how the two relate: the substrate is `block_source_t`, and
  `mem_backend_t` survives as a **wrapper type** over it, no longer an injection seam of its own.
  `alloc` answers a **null `segment_t*`** on refusal — the BACKPRESSURE signal the write path
  already answered; `destroy` returns what it took, sized. (Phase 1 shipped this as two draws
  per segment, control block + payload, mirroring `heap_backend_t`'s `operator new` pair;
  **phase 3, below, packs them into one** — the shape that ships. Same release, so the two-draw
  form was never released.) Tagged `backend_tag::UNKNOWN`, so reclaim takes the virtual
  `destroy` fallback every out-of-core backend already takes; the module-set `SOURCE`
  enumerator is decided against in phase 3. One direction only, exactly as `source_resource_t`
  is.

### Changed

- **`tr::mem::source_backend_t` draws ONE block per segment, and `tr::mem::heap_backend_t`
  acquires through the substrate's own platform-heap arm**
  ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) **phase 3** — the last of the
  three phases; phase 2 was measured and carved out).

  - `source_backend_t::alloc` packs the `segment_t` control block and the payload into a
    **single** `block_source_t::try_alloc` (`block_bytes(size)` at `kBlockAlign`, the header
    padded so the payload keeps `alignment()`), where phase 1 took two draws. On the
    deployments that construct this type — a bounded node with an injected `pool_source_t` —
    two draws meant two size classes, two refusal opportunities and the per-class rounding
    paid twice for one segment. `destroy` returns the one block, sized. The new public
    constants `kBlockAlign`, `kHeaderBytes` and `block_bytes(size)` let a deployer size its
    slab and let an instrument name the draw. **Behaviour change for any test or census that
    counted the phase-1 two-draw shape**; `cpp/core/tests/mem_source_backend_test.cpp` pins the
    new one.
  - `heap_backend_t`'s two draws and two returns now go through `heap_source_t::acquire` /
    `heap_source_t::reclaim` — new `static`, non-virtual entry points on the substrate's
    platform-heap source, so the backend tier no longer carries a second, independently
    spelled `::operator new` pair. It is deliberately NOT an injected `block_source_t&`: this
    backend is the process default on the hottest allocation path, an injected draw there
    buys no bounding (bounding comes from injecting a source into `graph_t`, which yields a
    `source_backend_t`), and phase 2 measured that virtual draw at +22.7 % on the hazard
    domain. One visible consequence: the payload draw takes the PLAIN nothrow `operator new`
    whenever `alignof(std::max_align_t) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__` instead of
    always naming the over-aligned overload, and the reclaim is the sized
    `operator delete(p, bytes)`. No alignment guarantee is lost (the guard is the definition
    of plain `operator new`'s guarantee) and the allocation COUNT is unchanged.
  - **`graph_t`'s read-back encoders draw their segments from the graph's own backend.**
    `:point`, `:settings`, `:settings.app`, `:acl`, `:children`, the identity record, the
    stats block, an app field's stored bytes and the subscriber / mount-route records
    `subscribe` composes were all calling `tr::view::over_bytes`'s single-argument,
    global-heap overload, so a peer's READ escaped the one injection. They now use the
    backend `graph_t` resolved at construction, and a refusal is the BACKPRESSURE every one
    of those sites already returned. On a bounded node this charges reads to the deployer's
    slab; on a process-default graph nothing moves.
  - The **module-set `SOURCE` enumerator** phase 1 deferred to "the phase that decides
    whether `source_backend_t` is the only backend left" is **decided: not added.** It is not
    the only backend left (`heap_backend_t`, `pool_t` and the two borrowed backends all stay,
    each for a stated reason), and a fifth `backend_set.cpp` arm would cost every host target
    text for a devirtualization only the injected-source composition uses.

- **`tr::detail::try_reserve` / `try_push_back` take any allocator, and their
  `-fno-exceptions` probe now asks the RIGHT store**
  ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1, narrowing the #981
  residuals). The helpers were `std::vector<T>`-only and probed the global heap. They are now
  generic over the allocator, and a new `tr::detail::try_grow_from` probes the store an
  allocator publishes.

  This is deliberately NOT the generalization `mem_heap.hpp` has a standing warning against.
  That warning is about `std::pmr::vector`, and every sentence of it turns on the probe testing
  a DIFFERENT allocator from the one the growth uses — answering "yes" about memory the
  container will never touch, then aborting on the real allocation. A `source_allocator_t`
  publishes its store (`source()`), so the probe asks exactly the store the growth will draw
  from. The #850 probe-then-commit race window is UNCHANGED and still documented at each site;
  what stops is asking the wrong memory. `probe_fail_hook` is honoured on both arms.

  The default-allocator path is untouched by construction: `growth_source` is a `constexpr`
  two-overload dispatch returning `nullptr` for any allocator that publishes no store, so a
  plain `std::vector<T>` folds straight back to the old `try_grow` call with no branch.

- **Four `graph.cpp` growth sites move off the global heap onto the graph's injected source**
  ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1). The branch-write
  decode's open-node stack and its landing-site PLAN, the branch-write admission table, and the
  composed read's NODE table. All four are peer-driven counts — a peer picks how deep and wide
  the branch it writes is, and which composed root it reads — so they are exactly the growth a
  bounded node must be able to cap, and all four carried a `#981 residual` note saying they
  could not take `block_array_t` because their elements own a `std::vector`, a `shared_ptr` or
  a `view_t`. Those notes are narrowed rather than deleted: the blocks are bounded now, the
  `-fno-exceptions` window is not.

  **Not migrated, and why**: every remaining `try_assign` / `try_reserve` on a
  `std::vector<std::byte>` KEY (`try_build_key`'s out-parameter, `select_sweep`'s output, the
  branch-write child-key composition, the sweep snapshot's element type). Their container type
  is fixed by member-function signatures and by the `pending_` / `unconditional_` key sets, so
  moving them is a key-type change across the graph rather than an allocator swap — out of
  phase 1's scope, and stated here rather than left to be rediscovered.

- **BREAKING — `graph_t`'s constructor collapses to ONE injected `tr::mem::block_source_t`**
  ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1, maintainer ruling
  2026-08-26,
  [ADR-0079](../../docs/adr/0079-allocation-store-composition-defaults-to-per-plane-mid.md)
  amendment). The four positional, defaulted seams are gone:

  ```cpp
  // before
  explicit graph_t(std::pmr::memory_resource* mr = std::pmr::get_default_resource(),
                   mem::mem_backend_t*   value_backend = &mem::heap_backend(),
                   mem::block_source_t*  ctl  = &mem::heap_source(),
                   mem::block_source_t*  ring = &mem::heap_source());
  // after
  explicit graph_t(mem::block_source_t* src = &mem::heap_source());
  explicit graph_t(mem::block_source_t& src);          // the no-null spelling
  ```

  **Migration.** `graph_t{}` is unchanged and keeps allocating exactly what it did. A caller that
  passed `&mr` alone drops the argument. A caller that injected a `block_source_t` as `ctl`
  passes it as the sole argument. A caller that injected a `pool_t`/custom `mem_backend_t` as
  `value_backend` injects a `block_source_t` instead — the graph builds a
  `tr::mem::source_backend_t` over it — or, if it needs its own backend at a *transport* seam,
  is unaffected (that seam did not move).

  **One contract TIGHTENS: a `value_ref_t` must not outlive the graph.** A stored LKV is an
  `allocate_shared<rope_t>` through the pmr channel, so a handle's control block calls
  `deallocate` on that channel's resource when the last reference drops. That resource used to
  be host-owned and could be kept alive past the graph; it is now a graph member. The graph's
  own state is safe by construction — the two adapters are declared FIRST, so they are
  destroyed LAST, after the vertex tree holding every LKV — but an application that copies a
  `value_ref_t` out must drop it before the graph. Every `vertex_handle_t` obtained from the
  graph already dangles at that point, so nothing in the reference API was meant to outlive it.

  **What now flows through the one source:** the per-write LKV control block and rope (through a
  `tr::mem::source_resource_t` the graph builds internally), the write-path value `segment_t` and
  both folded reads' POINT headers (through a `tr::mem::source_backend_t`), every failable #551
  block (`control_source()`), and the graph-level default receiver ring
  (`default_ring_source()`). `control_source()` and `default_ring_source()` both survive and now
  answer the same object; `set_ring_source` per vertex is untouched, so per-vertex isolation
  stays exactly where ADR-0079's amendment measured it.

  **The failure convention does not leak.** The substrate speaks raw `nullptr`-on-exhaustion and
  nothing wraps it in a `result_t`. Adapters translate at their own boundaries only: the pmr
  adapter to `std::bad_alloc` (its contract requires a throw), the backend adapter to a null
  `segment_t`. No channel falls back to the global heap.

  **NARROW vs WIDE is which source, never a knob.** Passing nothing gets `heap_source()` —
  unbounded, honestly reporting the platform heap's ceiling. A bounded node injects a
  `pool_source_t` and the slab's size IS the bound. No `default_config_t` option was added and
  none will be.

  **The process-default composition is byte-for-byte the old one.** A graph handed nothing (or
  `&heap_source()`, or `nullptr`) folds its pmr channel back onto `std::pmr::new_delete_resource()`
  and its value channel back onto `mem::heap_backend()` — the exact objects the retired defaults
  named, including the ADR-0047 §2 devirtualized `HEAP` reclaim arm. One branch at construction,
  never again, so no default-built graph gains an indirection on the write path.

  **Still bypassing the injection after phase 1**, phased rather than forgotten: the LKV
  hazard-slot nodes (`lkv_slot.hpp`) stay on the global heap — **phase 2**, gated on a dedicated
  hazard-slot acquisition A/B because the naive fix puts an atomic on `store()`
  ([#897](https://github.com/avatarsd-llc/libtracer/issues/897)) — and re-layering the backend /
  pmr adapters into the backend seam proper is **phase 3**.

- **`mem_source_alloc.hpp` — `tr::mem::source_allocator_t<T>` and `tr::mem::source_vector_t<T>`:
  the standard-`Allocator` face of the substrate** ([#873](https://github.com/avatarsd-llc/libtracer/issues/873)
  phase 1). `block_array_t` requires trivially copyable AND trivially destructible elements,
  which is why the graph's collection tables — holding `std::vector<std::byte>` keys,
  `std::shared_ptr` LKVs and refcounted `view_t`s — sat on `std::vector` over the GLOBAL heap
  with a `#981 residual` note apiece. An allocator changes only WHERE the block comes from and
  leaves the element type and its destructors alone, so those sites become bounded without
  being rewritten. It still THROWS on exhaustion (the Allocator requirements admit no other
  signal); `tr::detail::try_reserve` is what turns that into a value. A path that must survive
  exhaustion with no throw anywhere still migrates to `block_array_t`.

  A separate header for the reason `mem_source_sync.hpp` and `mem_source_pmr.hpp` are:
  `mem_source.hpp` is compiled into the freestanding footprint sentinel and this one needs
  `<vector>`.

- **`tr::net::child_registry_t`'s chunks draw from an injected `tr::mem::block_source_t`, not
  the global heap** ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1,
  the second of the two cold-path channels the ruling names). The NAME→link demux table grew
  by `new (std::nothrow) chunk_t()` — one of the four allocation channels #873 was filed
  about, and the one that meant a node injecting sources at every seam still could not bound
  its own routing table. `child_registry_t` now takes
  `mem::block_source_t& src = mem::heap_source()` and allocates its chunks with
  `src.try_alloc(sizeof(chunk_t), alignof(chunk_t))`, returning them with the matching sized
  `release` at teardown.

  `fwd_router_t` wires it to **`label_src`**, deliberately and not to `rx`: chunks are
  long-lived control state whose high-water mark is the count of DISTINCT link names ever
  registered, so they belong with the label tables and must not sit on a per-frame store that
  a `bump_source_t` may legitimately be (it would fill monotonically under them). No public
  `fwd_router_t` signature changed.

  Behaviour is unchanged in every direction that matters: a refused chunk is still `nullptr`,
  `append` still answers `nullptr`, `add` still reports it could not grow, and
  `transport_vertex_t::make_connection` still rolls the whole creation back with
  `BACKPRESSURE` (`conn_add_oom_test`, `mount_add_oom_test`). The process default is
  byte-for-byte the old allocation: `heap_source_t` serves a fundamental-alignment request
  through the same plain nothrow `operator new` the `new (std::nothrow)` expression used.

- **`tr::mem::heap_source_t` serves a fundamental-alignment request through the PLAIN nothrow
  `operator new`, not the over-aligned one** ([#873](https://github.com/avatarsd-llc/libtracer/issues/873)
  phase 1). A request at or below `__STDCPP_DEFAULT_NEW_ALIGNMENT__` no longer goes through the
  `std::align_val_t` overload, which libstdc++ routes to `aligned_alloc`/`posix_memalign` even
  when the plain allocator already guarantees that alignment — a different glibc path with a
  different size-class layout. That distinction became load-bearing when the collapse above put
  channels that had ALWAYS used the plain `operator new` behind this seam, and it is what makes
  "the process default preserves today's behaviour byte-for-byte" literally rather than
  approximately true. Over-aligned requests keep the aligned pair, so nothing loses a guarantee.

- **The terminus REPLY egress no longer routes through the `-fno-exceptions` probe window**
  ([#1570](https://github.com/avatarsd-llc/libtracer/issues/1570), the reply path's half of
  [#981](https://github.com/avatarsd-llc/libtracer/issues/981)). `fwd_router_t::resolve_terminus`
  and `::resolve_terminus_rope` built their scatter-gather span table with
  `tr::view::rope_t::try_to_iovec` — a `std::vector` on the global heap, grown through
  `tr::detail::try_reserve`, which on a profile whose allocation does not throw probes the heap,
  frees the probe block and then runs the throwing `reserve` on the inference that the block is
  still free. A task switch in that window `abort()`s the node
  ([#850](https://github.com/avatarsd-llc/libtracer/issues/850)) — once per inbound request
  frame, behind no ACL. Both sites now gather the reply rope's `links()` into a
  `tr::mem::block_array_t` drawn from the router's injected RECEIVE source (the same seam the
  frame's own arena decode charges, ADR-0067 §3), so growth is ONE refusable `try_alloc` with no
  window. Failure is unchanged in kind and now unconditional in reach: the reply is dropped and
  counted on `router_stats_t::reply_iov_dropped`, at any reply size including a composed root's
  — there is no fixed-size table anywhere on the path, so a wide composed reply cannot be
  truncated or refused for its width. `rope_t::try_to_iovec` itself is unchanged (no API moved);
  it now has no in-tree router caller, and its documented residual says so.

- **BEHAVIOUR CHANGE: `tr::net::transport_vertex_t::register_module` REFUSES a second module
  for an already-declared *(kind, role)* pair with `PATH_IN_USE` instead of silently renaming
  the first.** A declaration is keyed on the pair — `module_for` resolves through it — so
  `register_module("b", "ws", DIAL)` after `register_module("a", "ws", DIAL)` used to overwrite
  the recorded name in place. The result was two live creation doors: `a`'s
  `/net/a/conn` endpoint stayed minted and answering, while every later resolution of
  *(ws, DIAL)* pointed at `b`. Nothing said so — a silent rename where this repo's convention
  is a loud refusal by value. Re-declaring the SAME `(module, kind, role)` triple is unchanged
  and still succeeds (idempotent setup is not a contradictory claim), and one module may still
  serve several pairs (`can` for both roles, a module declared for two kinds). What is refused
  is one pair claimed by two modules. The refusal is taken BEFORE the mint, so it leaves no
  grouping vertex and no second creator endpoint behind. Callers that relied on the rename to
  re-point a pair must now pick the module name once; a `[[nodiscard]]` result was already on
  the signature, so a caller that checks it sees the new status at the call site.

- **BEHAVIOUR CHANGE: a built-in `udp`/`tcp`/`ws` DIAL connection no longer dials at creation —
  it is minted `DORMANT` and dials on first use** ([#1548](https://github.com/avatarsd-llc/libtracer/issues/1548),
  [RFC-0014](../../docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md) §4
  S5, [#492](https://github.com/avatarsd-llc/libtracer/issues/492)). The three built-in
  point-to-point factories now register with
  `transport_kind_traits_t{.self_heal_dial = …, .delivers_ropes = true}`
  (`tr::net::kBuiltinPointToPointTraits`, `builtin_transports.hpp`), so their DIAL connections
  are driven by the S5 liveness engine (`tr::net::self_heal_link_t`) instead of constructing a
  socket on the creation path. The engine shipped in `[0.15.0]` and no in-tree kind reached it;
  this is the flip that puts the shipped defaults on it, and it was deliberately sequenced after
  the S6 control-plane ownership seam.

  **What an embedder sees change.** A `SPEC{ kind = tcp|ws, addr, port }` written while the peer
  is down used to fail the write with `TRANSPORT_DOWN` and leave nothing behind. It now
  **succeeds**: the connection vertex exists, publishes `DORMANT` (0x00), and the socket is
  constructed on the first op or the first `acquire_link` — bounded by `connect_timeout`,
  self-healing with `backoff` while a standing binding holds, and closed back to dormant on the
  last release. Code that treated a creating write as "the link is up" must read (or `await`) the
  connection vertex's liveness value instead; code that retried creation on `TRANSPORT_DOWN` no
  longer needs to. The `backoff` and `connect_timeout` config keys, parsed since S1 with no
  consumer on any shipped kind, now have one.

  **What does NOT change.** LISTEN connections of the same kinds still bind eagerly at creation
  and report `LISTENING` (RFC-0014 §4: a LISTEN link ignores refcount) — including the ws/tcp
  `peer_named` bus facet, which exists only on the listener. **Bus kinds keep the eager default**
  and must not be registered `self_heal_dial`: the engine has no socket at creation, so the
  router's `bus_of` wiring at `add_child` would never see the facet and a `can` connection's
  ADR-0044 peer listing would be dead for its whole life (stated at `can_transport_factory`).
  The out-of-tree `quic` / `webtransport` factories are embedder-registered and untouched.
  `TRANSPORT_DOWN` still means what #929 made it mean — the factory's `make_checked` mapping is
  unmoved; it now reaches an op's drop census rather than the creating write.

  **On a `kSelfHealLinks = false` build the built-ins declare `self_heal_dial = false`** and keep
  today's eager dial. They consult the knob at their own registration site, so the loud
  `register_transport_type` refusal (#1470) does not fire for them — that refusal is reserved for
  a THIRD-PARTY kind that *claims* an engine the image does not carry. This is not the silent
  downgrade the refusal exists to prevent: a build-conditioned declaration never claims what it
  cannot have, and making the refusal fire here would drop `udp`/`tcp`/`ws` out of the catalog
  and turn a default-on feature into a default-broken build. Both shapes are pinned by
  `transport_vertex_test`, which runs on the stock and the closed-out CI legs and asserts a
  different outcome on each; the built-in end-to-end run through the engine — creation dormant,
  real dial, remote hangup, factory re-run, heal back to `UP` — is `link_liveness_test`.

- **BREAKING: `tr::net::path_label_table_t` takes an injected `tr::mem::block_source_t*`, not a
  `std::pmr::memory_resource*`** ([#1478](https://github.com/avatarsd-llc/libtracer/issues/1478),
  [RFC-0027](../../docs/spec/rfcs/0027-label-switched-path-compression.md) §8.3,
  [ADR-0065](../../docs/adr/0065-failable-allocation-gets-its-own-seam-block-source.md),
  [ADR-0079](../../docs/adr/0079-allocation-store-composition-defaults-to-per-plane-mid.md)). The mint table is fed by
  **remote peers**, so its allocations are exactly the reachable-from-the-network class the
  failable seam exists to bound — and it was the one such store still on the throwing pmr
  channel, which on the `-fno-exceptions` shipping profile reaches ESP-IDF's link-wrapped
  `__cxa_throw` → `abort()` stub. Exhaustion is now a **refusal by value**, counted into the
  `refused_mints` §8.3 already defines, and never a throw.
  Both arrays become `mem::block_array_t` (nothrow, `memcpy`-relocating). The **slot array is
  reserved to `capacity` at construction**, so a mint takes a slot out of storage the table
  already owns and the peer-provoked path allocates nothing at all; this reverses the earlier
  grow-on-demand shape, which spread the same total across the traffic that provoked it. A
  source that cannot serve the reservation leaves the table at `kMintsNothing` — the §6.3
  conformant string-forwarding host — and `capacity()` reports the `0` rather than the table
  pretending it was sized; construction never fails, because a failure a constructor cannot
  report by value is the abort this seam removes.
  **New fourth constructor parameter `max_peers`** with `kPeersFollowCapacity` (`0`) deriving it
  from `capacity` — the bound that was always true, since a peer holds a census entry only while
  it holds a live label — plus a `max_peers()` accessor. The census keeps a small reserved floor
  and grows on demand up to that ceiling; reaching either the ceiling or an exhausted source
  refuses the mint, returns the slot, and counts it.
  **Migration**: `path_label_table_t{&my_pmr, cap, per_peer}` becomes
  `path_label_table_t{&my_block_source, cap, per_peer}`; the default argument moves from
  `std::pmr::get_default_resource()` to `&tr::mem::heap_source()`. An embedder holding only a
  pmr arena points a `mem::pool_source_t` at the same storage — never a pmr-behind-the-seam
  adapter, which `mem_source.hpp` documents as unable to report exhaustion at all.

- **`graph_t::vertex_slot` is O(1): the reverse index is memoized, in bytes that cost nothing**
  ([#1486](https://github.com/avatarsd-llc/libtracer/issues/1486),
  [#1487](https://github.com/avatarsd-llc/libtracer/issues/1487)). The terminus mint found a
  vertex's slot by SCANNING `vertex_slots_` — O(N), and held under the shared `map_mutex_` the
  whole time. Measured on the #1496 population ladder: 450 ns at 10³ resident vertices, **410 µs
  at 10⁶**, per binding. Route formation over M bindings therefore cost O(M×N) — ~200 s at
  M = N = 10⁶ — with every concurrent reader queued behind the hold. Each vertex now carries the
  index of its own slot, stamped once when the slot is appended, under the same unique hold; the
  mint validates it against the index and returns. The scan survives only as the fallback for a
  `vertex_t` no graph ever slotted.
  The memo was previously declined for lack of RAM, and the #1487 census falsified that premise:
  there are 4 dead bytes at object offset 36–39 on **both** ABIs. Spending them costs **zero** —
  `sizeof(vertex_t)` stays 96 (x86-64) / 72 (rv32), `offsetof(vertex_t, lkv_)` stays 0 (the #1285
  straddle gate) and both `config_t` ratchets still pass, pinned to their measurements. The price
  is a layering compromise, not bytes: on x86-64 those 4 B are the TAIL PADDING of the `name_`
  subobject, which C++ makes unreachable to any sibling member of `vertex_t`, so the field lives
  inside **`path_key_t`** (`owner_slot_`, private, documented as borrowed) and nowhere else.
  `sizeof(path_key_t)` is now 24 on every target and is pinned by a `static_assert`.
  **No API changes and no new accessor**: the memo is private to `graph_t`, is not readable
  through `path_key_t`, is never copied or moved with a name, and is NOT a second staleness
  signal — the generation remains the whole of that (RFC-0024 §5.1). Equivalence is gated by
  `cpp/core/tests/bound_path_test.cpp`, which round-trips every slot in a mixed
  placeholder/registered population in both directions and pins the foreign-vertex fallback.

- **The composed branch read skips ENUMERATION-HIDDEN children** ([#492](https://github.com/avatarsd-llc/libtracer/issues/492),
  [RFC-0016](../../docs/spec/rfcs/0016-composed-branch-read.md) Amendment 1). `graph_t::read` of a
  branch walked `registered()` children while both `:children[]` doors walk
  `registered() && !enumeration-hidden`, so a composed read of `/net/<module>` served the hidden
  RFC-0014 §3 creator endpoint that the listing hid — one question answered two ways. The walk now
  takes the same `vertex_t::enumerable_member()` predicate as the other two listings, so a hidden
  child contributes no node and no subtree. **Enumeration-shaped surfaces hide it; direct addressing
  always sees it** — `hide_from_enumeration` governs enumeration, never reach, which is what keeps
  RFC-0014 §6's `read <module>/conn:schema` creatability probe the discovery route for a
  deliberately unlisted endpoint. Only a branch with a hidden child sees different reply bytes; the
  shape is an ordinary composed `POINT`. Gated by `cpp/core/tests/subtree_read_test.cpp`.

- **`delivery_policy_t::reliability` (bits 0–1) is documented as CARRIED VERBATIM, READ BY
  NOTHING** — a documentation-contract change, no code and no bytes
  ([#1204](https://github.com/avatarsd-llc/libtracer/issues/1204),
  [RFC-0025](../../docs/spec/rfcs/0025-stream-class-values.md) §Erratum 2026-08-24). §4.4's
  pressure arm is selected by the **receiving vertex's own declaration**
  (`ring_state_t::reliable`, set owner-side through `graph_t::set_ring_source`), never by a
  bit consulted per-edge in the fan-out loop: reading one there means growing `edge_view_t`,
  the always-inlined per-edge body of the wide fan-out loop, whose size is a cliff — one added
  field cost **12 %** ([#1223](https://github.com/avatarsd-llc/libtracer/issues/1223) /
  [#1250](https://github.com/avatarsd-llc/libtracer/issues/1250)) — and receiver-pays
  (Amendment 2) puts the declaration with the party that funds the ring. `subscriber.hpp` no
  longer promises that `reliability` awaits work that will honour it; `priority` and
  `delivery_class` keep their wording. Decode, storage, read-back from `:subscribers[]` and
  re-emission are unchanged, and no conformance vector's bytes move. The §4.7 attach-forward
  contract (§7 vector 7) is newly pinned by `cpp/core/tests/delivery_class_honour_test.cpp`.

### Removed

- **BREAKING — the `/net:children[]` connection-creation door is RETIRED, and with it the SPEC's
  `type` pair and the `role` config key** ([#492](https://github.com/avatarsd-llc/libtracer/issues/492)
  S7, [RFC-0014](../../docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
  **Amendment 4**, executing the supersession
  [ADR-0059](../../docs/adr/0059-creator-endpoint-creation-and-removal-are-writes-to-a-vertex.md) ruled).

  - **Wire.** `transport_vertex_t` no longer registers the `client` and `listener` child types on
    the graph, so `write /net:children[] += SPEC{ type = "client"|"listener", name, config }`
    answers `SCHEMA_NOT_FOUND` — the ordinary unregistered-catalog-type answer, not a new error
    identity. The ONE wire path that creates a connection is now the per-module creator endpoint:
    `write /net/<module>/conn <- SPEC{ name, config }`, removal `<- NAME{ name }`. An orchestrator
    still on the old spelling must move; there is no compatibility shim, deliberately — a
    superseded door that still answers is still a door, and two doors onto one creation semantics
    is the drift the shared body was split to prevent.
  - **The `role` config key is gone.** It existed only to override the catalog type's default
    direction, and the catalog type is what died. The role has been POSITIONAL since S2b — it *is*
    the module (`ws-client` = DIAL, `ws-server` = LISTEN) — and the endpoint always overwrote a
    written `role` with the module's, so the key was already inert. `parse_config` no longer reads
    it: a `role` pair on the wire is now an ordinary unknown pair, **ignored** per the config
    walk's forward-compatibility rule, never obeyed and never an error.
  - **C++ API.** `tr::net::conn_spec_t(type, name)` and `conn_spec_t::role(conn_role_t)` are
    removed, and the free function changes shape:
    `conn_spec(type, name, role, port, kind, addr)` → **`conn_spec(name, port, kind, addr)`**.
    `explicit conn_spec_t(name)` — the endpoint spelling — is unchanged and is now the only one.
    `transport_vertex_t::make_connection` (the private child-factory adapter) is gone;
    `make_connection_locked` is unchanged and is reached only through the endpoint.
    `register_module(module, kind, role)` is what an application must now call before any
    connection can be created — it is what mints `/net/<module>/conn`.
  - **NOT retired, and the distinction is the whole point.** `:children[]` as an **enumeration** is
    untouched: `/net:children[]` lists this plane's modules, `/net/<module>:children[]` lists that
    module's member connections (with `conn` hidden, RFC-0014 §3), and a bus connection's
    `:children[]` still serves its live peers. `:children[]` as a **generic creation** surface
    ([RFC-0013](../../docs/spec/rfcs/0013-creatable-child-type-catalog.md)) is untouched too —
    `stored_value` and every application-registered type still create through it, and
    `graph_t::register_child_type` is unchanged public API. What was removed is two registrations,
    not a mechanism.
  - **Conformance.** The `spec/conn-client-ws` vector — the retired door's spelling of the same
    connection — is deleted, per the ruling that it lives exactly as long as its door. The one
    claim it carried that outlives the door (a config's values are typed **per key**: `addr` a
    textual `NAME`, `port` an opaque `VALUE` u16, neither substituting for the other) moved to
    `conn/create-via-spec`, whose `config` carries the same mix. With the vectors complete,
    Amendment 4 promotes **every remaining `proposed pending` byte clause in RFC-0014 to
    normative** — the `SPEC`/`NAME`/`config` layout, the §2 error identities, the absent-endpoint
    identity and the liveness-enum encoding.

### Fixed

- **`tr::wire::playout_batch` no longer signed-overflows when the last derived sample time is
  negative** ([#1580](https://github.com/avatarsd-llc/libtracer/issues/1580)). The re-prime
  computed its epoch headroom as `int64max - last_ns`, which is undefined behaviour the moment
  `last_ns < 0` — peer-reachable, because a NON-UNIFORM batch's time is `base + offsets[i]` and
  RFC-0025 §4.2.1 permits a negative `i32` offset, so `read_batch`'s `base_ns >= 0` guarantee
  does not survive the addition. Reproduced under `-fsanitize=undefined` with a single negative
  offset. The headroom is now computed on both arms of the sign, mirroring the guarded addition
  of `batch_view_t::sample_time_ns`, and the re-prime's own sum is spelled unsigned so it stays
  defined for every `dt_ns` the guard admits. Behaviour on a non-negative derived time is
  unchanged, and the zero-allocation pin is unchanged; regression pinned by claim 7 of
  `cpp/core/tests/playout_test.cpp`.

- **`tr::wire::batch_view_t::sample_time_ns` no longer signed-overflows on its UNIFORM arm for
  a negative `base_ns`** ([#1600](https://github.com/avatarsd-llc/libtracer/issues/1600)). The
  rate arm spelled its epoch headroom as `int64max - base_ns`, the same undefined behaviour
  [#1580](https://github.com/avatarsd-llc/libtracer/issues/1580) fixed in the playout re-prime.
  Not peer-reachable — `read_batch` pins `base_ns >= 0` — but `batch_view_t` is a public
  aggregate a caller may fill from a non-wire source, so the UB was one designated initialiser
  away. Reproduced under `-fsanitize=undefined`. The headroom is now computed on both arms of
  the sign and the derivation's own sum is spelled unsigned, exactly as the non-uniform arm
  three lines above and as `playout.hpp`'s re-prime; behaviour on a non-negative `base_ns` is
  byte-identical. Regression pinned by claim 2b of `cpp/core/tests/batch_test.cpp`.
