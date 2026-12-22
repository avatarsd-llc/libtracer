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
