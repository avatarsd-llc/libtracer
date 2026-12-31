# 16 — WebSocket session authentication

> **Status**: descriptive. It explains v1 and the reference implementation; v1 wins.
> **Audience**: anyone exposing a node over WebSocket, to browsers in particular.

This section describes SESSION behaviour on the WebSocket transport — who a node will talk to, and
when. It is not part of the normative wire protocol: nothing here changes a TLV, a frame layout or a
codec, and an implementation that never authenticates is still conformant. The normative surface is
[`../spec/v1.md`](../spec/v1.md).

## The problem: a browser cannot present a header

A libtracer node reachable over WebSocket has two natural places to decide whether it will
serve a peer at the handshake, both **before the HTTP 101**:

- a **token header** on the opening GET, which is what a native dialer (board-to-board,
  a CLI, a gateway) sends;
- a **cookie**, which is what a browser can be made to send — but only if some *other*
  HTTP endpoint minted it first.

The browser `WebSocket` API **cannot set request headers**. There is no argument for them
and no interception point. So a browser client cannot present a token at the handshake at
all, which leaves an embedder two options, both bad:

1. keep an HTTP login endpoint alive purely to mint a cookie — a second auth surface, a
   second session store, and a CORS/SameSite problem, on a node whose whole point was that
   the graph *is* the API;
2. put the credential in the WebSocket URL's query string — the classic workaround, and a
   credential leak: URLs land in server logs, in browser history, in `Referer`-adjacent
   surfaces, and in any proxy in between. **libtracer rejects this option**; a node should
   not be documented into leaking its own credentials.

## The answer: an in-band authentication frame

A third admission point, **after** the 101 and **before** the session is served:

> The socket is upgraded. It exists. It is served **nothing** until it presents a credential
> the node accepts, and it is **closed** if it does not present one in time.

The credential travels as an ordinary WebSocket data frame, which a browser *can* send. The
handshake-header path is unchanged and still available to peers that can use it; the two are
complementary, not alternatives, and a node may require both.

### One node, two kinds of peer

A node that is reachable by a browser is usually also reachable by a **native peer** — another
node, a CLI, a gateway — and a native peer authenticates at the handshake, because it can. So
the interesting configuration is not "frame instead of header"; it is **both at once, on the
same endpoint**, with each peer using the one it is capable of.

That only works if the handshake check can say *"this one is already authenticated"*. Otherwise
installing the frame check makes it mandatory for everybody, and a peer whose whole credential
was in the header — and which has no way to send a frame — is closed at the deadline with a
perfectly good credential. So the handshake check answers **three** ways rather than two:

| Handshake verdict | Then |
| --- | --- |
| refuse | no upgrade; the peer never reaches a session |
| admit | upgraded, and **not** authenticated: a credential frame is required, and the deadline runs |
| admit, authenticated | upgraded and served **from the 101**; no credential frame, no deadline, and the session may stay silent indefinitely |

The third verdict is what makes the two admission points composable rather than exclusive. It
is a property of one **session**, not a switch on the link: the same node answers "admit,
authenticated" to a peer presenting a header and "admit" to a browser presenting nothing, in
the same second.

A node that serves only browsers never needs it, and a node with no frame check is unaffected
by it. A fourth verdict, *refuse after the upgrade*, writes the 101 and then a close code the
peer can read, so a browser learns why it was turned away.

### What "served nothing" means

Between the 101 and acceptance, the session is not a peer. Concretely, an unauthenticated
session:

| It cannot… | because |
| --- | --- |
| read or write a vertex | its frames go to the credential check, never to the graph |
| subscribe | same — a SUBSCRIBE is a graph op, and no graph op is reachable |
| receive a subscription push | a broadcast skips it |
| receive a directed reply | it cannot be resolved to a sending endpoint |
| be discovered | it is absent from the peer census, so it appears in no synthesized `:children[]` |

That list is deliberately the *whole* surface, inbound and outbound. Gating only the inbound
direction would leave a socket that presented nothing still receiving every value the node
publishes — which is the more serious of the two leaks.

### The payload is opaque

The node does **not** interpret the credential. The frame is a **carrier**: its payload is
handed to the embedder's check verbatim, and what counts as a valid credential is entirely
that check's business.

This is a load-bearing commitment rather than an omission. A bearer token is simply the
first payload kind; the same frame carries a challenge–response exchange, and is intended to
carry an ed25519/Noise handshake unchanged when that lands. An authentication frame
specified as "a token, and here is its layout" would have had to be replaced; one specified
as a carrier does not.

Accordingly the check answers one of three verdicts, not two:

- **accept** — serve this session from the next frame on;
- **continue** — not finished; expect another frame (a multi-round-trip handshake);
- **reject** — close it.

Any verdict may carry a **reply payload** back to the peer in the same shape — the responder
message a handshake needs, or an application-level explanation alongside a rejection.

### The subject

On acceptance the check may bind a **subject** to the session: the identity of whoever is on
the other end, as text (an identity that is natively bytes — a public key — is spelled in
hex or base64). The handshake check may bind one too, with any verdict that admits: a peer
whose credential is a header is served from the 101 under the identity that header proved
([#3501](https://github.com/avatarsd-llc/libtracer/issues/3501)). Both checks pass a subject
through the same test (at most 127 bytes, no control character) and bind it the same way; a
subject that fails it refuses the session, at the handshake as a refusal before any 101
(counted in `peers_refused`, and so with no close code even for *refuse after the upgrade*,
which binds a subject too) and in-band as a rejection, and is never shortened. A pending session's later acceptance binds its own subject
in place of the handshake's.

The session *carries* the subject and publishes it for operators. The **handler-side half**
exists: `on_write` takes a `write_ctx_t` whose `subject` is the writer's resolved subject
token — the very value the vertex's ACL gate was evaluated against
([#375](https://github.com/avatarsd-llc/libtracer/issues/375) Part 1). **Part 2 built the
transport half**: every locally-terminating frame carries the opaque `peer_handle_t` its link
minted at accept, and the terminus derives the caller context from that handle through
`transport_t::peer_subject` — at either setting of `peer_named`, so a per-writer subject no
longer depends on the addressing facet. A stream listener answers that door with its `p<slot>~<gen>`
session token.

The **join** is done ([#1846](https://github.com/avatarsd-llc/libtracer/issues/1846)): a
subject bound by the authentication check is what `peer_subject` returns for that session, so
the session's later frames are gated by `:acl` and reach a handler under the identity the peer
proved, not the transport-minted token. The subject belongs to the session: it is answered only
for the slot generation that bound it and is dropped at close, so a later session in the same
slot never inherits it. A session that binds no subject keeps the transport-minted token. The
authentication frame is the right place to *capture* an identity because it is the first moment
one is known, and for a header credential that moment is the handshake; neither is the right
place to decide the whole authorization model.

A subject is **not** the same claim as a peer *name*, and the two are deliberately kept
apart ([ADR-0082](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0082-auth-subject-and-peer-named-are-decoupled-claims-default-stays-false.md)):
the subject answers *who wrote this*, while a listener's `peer_named` flag answers *where in
the graph this peer appears*. A name is assigned locally by the transport at accept and
attests nothing about the far end; only a subject bound by a check like the one above carries
a claim worth authorizing against. They compose, and neither implies the other — so turn
`peer_named` on when you must address, ACL or tear down an individual peer by name (and
budget its per-peer session-anchor vertex), and read the subject when you need identity for
an auth decision. `peer_named` stays **off** by default for exactly that reason.

One check may still answer both questions. Beside the subject, an accepted session of a
`peer_named` listener may be given a **lasting name** (`ws_auth_result_t::name`, or
`ws_admission_result_t::name` for one served at its handshake): the segment below
the listener that the device's next connection gets again, in place of `p<slot>~<gen>`
([RFC-0031](../spec/rfcs/0031-bus-session-anchors-are-children-of-their-door.md)
Amendment 1). It decides one thing, which device a paused subscription resumes toward, and it is
never a subject, so it grants nothing. Take it from what the credential proved: whoever gets the
name gets the data that waits for it. A name that a live session holds refuses the newcomer with
`4401`, before it is served anything, and the holder is not touched. The names are closed out by
default (`config_t::kLastingNames`).

## The deadline

An unauthenticated session is a resource holder: it occupies one of the server's `max_peers`
slots while it decides what to send, which on an embedded node with a small peer cap is a
cheap denial of service: open sockets, say nothing, and the cap is spent.

So the window is bounded. The server reads no clock and runs no timer for it. The
application's liveness check, `ws_server_transport_t::sweep(now, deadline)`, the same call
that closes frozen peers on every stream transport, stamps each pending session with the
first `now` that sees it, and the first later call whose `now` is more than its window past
that stamp closes it. A connection that has not completed its opening request is judged by
the request window (`config_t::kWsRequestWindow`, a compile-time value, 5 s by default) and
closed with no response; a session upgraded and owing its credential is judged by the auth
window (`config_t::kWsAuthWindow`, 10 s by default) and closed with `4408`. The first is
counted in `stats_t::request_expired`, the second in `stats_t::auth_expired`. It applies with
or without an auth hook, and it is the server's own, judged apart from the `deadline` the call
passes for frozen peers, so an application can bound authentication at 10 s and liveness at a
minute with one call. A node whose application
never makes the check leaves such a session until it departs.

- **The deadline is not extended by the peer's own traffic.** A multi-frame handshake gets
  the whole window for *all* of its frames. A peer that could refresh the deadline by
  sending anything at all would effectively have none.
- **It runs from accept.** A connection is pending from accept until it is served, and both
  windows count from the same stamp: a connection whose request stalls, or arrives a little at
  a time, is closed at the request window, and one that upgrades and says nothing at the auth
  window. The request itself is held to `max_handshake` bytes. A request handed to the
  raw-HTTP seam leaves the server with its socket, and no window applies to it any more.
- **It bounds only the sessions whose entitlement is not yet known.** A handshake answered
  *admit, authenticated* is served at its 101 and has no deadline; it may stay silent
  indefinitely, judged only by the frozen-peer rule below.
- **An expired session holds its slot only until the next check**, so the check's cadence
  bounds that exposure. How many sessions can be pending at once is bounded by the server's
  `max_peers`.
- **Connections past `max_sockets` are answered busy.** With `ws_server_config_t::max_sockets`
  set (below `max_peers`), a connection whose request completes while it is not among the
  oldest `max_sockets` connections the server holds (served, pending its credential, or still
  sending its request) is sent `ws_server_config_t::busy_response`, the application's own
  bytes (for example a `503` with its headers and body), and closed, counted in
  `stats_t::busy_refused`. No older connection and no admitted session is touched. What the
  client sent past its request headers is read off first, so the close after the response is
  an orderly one if the client sends nothing more (lwIP resets a connection shut with unread
  bytes, and a reset can cost the client the response); later bytes are not waited for. The
  response is copied into one frame from the `io` source per refused connection; when the
  source cannot hold it, the connection is closed with none. At or above `max_peers` the
  limit never acts: a connection past `max_peers` is closed at accept, with no response.
- **A browser needs a close code instead.** Its `WebSocket` hides the HTTP answer to a failed
  upgrade and reports `1006`, so the page cannot tell a full server from a broken one. A build
  with `config_t::kWsBusyUpgrade` (off by default; `CONFIG_LIBTRACER_WS_SERVER_BUSY_UPGRADE` on
  ESP-IDF) answers an upgrade past `max_sockets` with its 101 and a CLOSE of `1013`. The rule,
  the counter and the older connections are as above, and a request that is not an upgrade
  still gets `busy_response`.
- **Its messages are bounded too.** A pending session carries only its credential, so it
  assembles at most `kWsPendingMaxMessage` bytes as one message (4096 by default;
  `CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE` on ESP-IDF), unfragmented or fragmented
  alike, judged off the frame header before any receive buffer is drawn. Past it the session
  closes with `1009` and is counted in `stats_t::rx_dropped_oversize`, the counter of every
  session closed for a message over the receive cap.

### Calling the check

| Question | Answer |
| --- | --- |
| The call | `ws_server_transport_t::sweep(now, deadline)` (the `transport_t::sweep` seam). `now` is the application's own clock; `deadline` is `now` minus the application's frozen-peer window, in that clock's units. The auth window is the compile-time `config_t::kWsAuthWindow`, in the same units, 10 000 (10 s for a millisecond clock) by default, and the request window `config_t::kWsRequestWindow`, 5 000 by default; ESP-IDF binds them from `CONFIG_LIBTRACER_WS_SERVER_AUTH_WINDOW_MS` and `CONFIG_LIBTRACER_WS_SERVER_REQUEST_WINDOW_MS`. |
| Which thread | Any. The check reads and writes the sessions only under the server's peer lock, and the close code it writes goes through the session's egress, which takes any sender. It may run on a periodic task of the application's own while the server's driving task serves sessions. |
| How often | Every half of the shorter window is enough: 2.5 s at the 5 s request-window default. A pending session then lives between one and one and a half windows. The call returns when the next session is due under any window (0: none), so an application may also call it exactly then. |
| What one call does | It closes every pending session whose first stamp is more than its window before `now`, one that has not completed its opening request at the request window with no response, counted in `stats_t::request_expired`, and one upgraded with no credential accepted at the auth window with `4408`, counted in `stats_t::auth_expired`. In the same call, and under the same rule every other stream transport's `sweep` applies (the frozen-peer check), it closes every served session that owed a direction (a frame of ours it has not taken, or one of its own it began) and moved no byte in it since its record fell below `deadline`, counted in `frozen_closed()`. A served session that owes nothing is never closed, however long it is silent. |

## Close codes

A rejected peer and an expired peer need different client behaviour — re-prompt for a
credential versus retry the connection — so they are **different close codes**, in RFC 6455's
application range (4000–4999):

| Code | Meaning | Client should |
| --- | --- | --- |
| `4401` | the credential was refused | not retry with the same credential; obtain a new one (mnemonic: HTTP 401) |
| `4408` | the deadline expired before a credential arrived | retry; the credential itself was never judged (mnemonic: HTTP 408) |
| `4403` | the session was REVOKED by the node (`close_peer`) | stop reconnecting; the credential was fine, the access was withdrawn (mnemonic: HTTP 403) |

The third is not an authentication verdict at all — it is the administrative teardown
`close_peer` performs, and it is listed here because it shares the wire surface and a client
that cannot tell it from the other two behaves wrongly in the most expensive direction: a
revoked controller reading its close as a network fault reconnects forever.

Any session, authenticated or not, may also be closed with two of RFC 6455's own codes: `1009`
when it sends a frame or a fragmented message over the receive cap, and `1002` when it breaks
the framing rules (a reserved opcode, a control frame over 125 bytes or in fragments). The
dial-out client closes on the same two. The rest of the refused frame is not read, so a stack
that resets a connection closed with unread bytes can still cost the peer the code.

The code is written to the peer **before** the socket is shut down. A close that shut the
socket first would deliver no code at all, and a client left to infer the reason from a bare
disconnect will infer it wrong — most often by retrying a credential that will never be
accepted. A session whose socket is full, or whose egress another thread is writing, when it
is closed holds the code behind what it already owes: its socket is shut once its egress is
idle and the code is written, and a session still closing at the next liveness check is shut
then, written or not.

A handshake refused after its upgrade (`REFUSE_AFTER_UPGRADE`) reads the code the
application configured (`ws_admission_seam_t::refusal_close_code`, `1013` "try again later"
unless set) and, after it, `refusal_close_reason` when one is set (at most 123 bytes, read by a
browser as `CloseEvent.reason`), because a browser's `WebSocket` hides the HTTP status of a
refused upgrade. A connection past `max_peers` is closed at its accept, before any byte of its
request is read, so it hears no code: an application that wants every refusal to carry one
admits past its own limit and refuses there (below).

## Driving the server from the application

With `ws_server_config_t::wait` set, the server owns no thread: the application's own loop
drives the node's `wait_module_t` one pass at a time with `run_once(timeout_ms)`, and makes the
liveness check from the same loop. The module reads no clock, so the timeout comes from the
application's `now` and the due time the last check answered. Three patterns, in one sketch:

```cpp
// Busy refusal and a soft peer reserve: the hook sees the request before the 101.
constexpr std::size_t kTabs = 6, kReserved = 2, kSpare = 1;  // max_peers = 9
std::size_t g_tabs = 0;  // served tabs: raised on ACCEPT, recounted from the server each pass

ws_admission_result_t admit(void*, int, std::span<const std::byte> request) {
    if (const std::string_view node = peer_node(request); !node.empty())  // header credential
        return {.verdict = ws_admission_t::ADMIT_AUTHENTICATED, .subject = node};
    if (g_tabs >= kTabs) return {.verdict = ws_admission_t::REFUSE_AFTER_UPGRADE};  // 1013
    return {.verdict = ws_admission_t::ADMIT};  // pending until its credential frame
}

ws_auth_result_t auth(void*, int, std::span<const std::byte> credential) {
    if (!credential_ok(credential)) return {.verdict = ws_auth_verdict_t::REJECT};
    ++g_tabs;  // served from here on
    return {.verdict = ws_auth_verdict_t::ACCEPT, .subject = "tab"};
}

wait_module_t wait;
ws_server_transport_t web{80, {.max_peers = kTabs + kReserved + kSpare,
                               .wait = &wait,
                               .admission = {.fn = &admit,
                                             .refusal_close_reason = "busy; retry in 5 s"},
                               .auth = {.fn = &auth}}};

void app_loop() {  // the application's one task
    std::uint64_t check_at = 0;
    for (;;) {
        const std::uint64_t now = app_now_ms();  // the application's clock, not libtracer's
        if (now >= check_at) {
            (void)web.sweep(now, now - kFrozenWindowMs);
            // Every half of the shorter window is enough.
            check_at = now + std::min(config_t::kWsRequestWindow, config_t::kWsAuthWindow) / 2;
        }
        const std::uint64_t due = std::min(check_at, app_next_due());
        const std::uint64_t wait_ms = due - std::min(due, now);
        if (!wait.run_once(static_cast<std::uint32_t>(
                std::min<std::uint64_t>(wait_ms, wait_module_t::kWaitForever))))
            break;  // stop() was called
        g_tabs = 0;  // a departed tab leaves the count here
        web.enumerate_peer_stats([](const auto& p) { g_tabs += p.subject == "tab"; });
        app_work();  // the application's own sockets can be sources on `wait` too
    }
}
```

- **The pass.** `run_once` waits at most its timeout, dispatches what is ready, and returns;
  a wake from another thread (an attach, a write armed by a sender, `stop`) ends the wait
  early. An application's other tasks post work and call `wait.wake()`, from a task, not an
  interrupt, so the loop needs no short timeout to notice it. `run()` is the same pass in a
  loop, for an application that gives the module a task.
- **Busy refusal.** A connection past `max_peers` is closed before its request is read, so
  it can carry no code; it is counted in `peers_refused`. Leaving `kSpare` slots above the
  application's own limit lets the hook refuse after the upgrade instead: `1013` and the
  reason. Each spare costs one session while the refusal goes out. `max_sockets` below
  `max_peers`, with a `busy_response`, does the same before the upgrade with an HTTP answer,
  and counts every connection, served or not. A browser's page cannot read that answer; a build
  with `config_t::kWsBusyUpgrade` gives it `1013` there too.
- **The tab count.** It counts served tabs only: a tab is counted when its credential is
  accepted, and the recount after each pass drops the ones that departed. A pending session
  is never listed, so a tab that fails its credential, expires with `4408` or drops before it
  is accepted never enters the count and never leaks it.
- **The peer reserve is soft.** The hook keeps `kReserved` slots free of served tabs, so a
  peer node finds one. Pending tabs are not in the count: up to `max_peers` sessions can be
  pending at once, each for up to one and a half auth windows at a check every half window,
  and a connection holds a slot even before its request is read. A burst of tab connects can
  hold the reserved slots for that long; the liveness check closes each one past the request
  window while its request is outstanding, and past the auth window while its credential is.
  A guarantee would need the peer nodes on a listener of their own.
- **The peer node's subject.** `peer_node` answers the node's identity as a slice of the
  request (a header's value), which the server copies before it writes the 101. The `:acl`
  then judges the node under that identity, the same on every reconnect; with no subject it
  would be judged under its `p<slot>~<gen>` name, which changes with each connection.

## Observability

Refusals at the three admission stages are counted **separately**, because they are facts
about different actors and summing them hides which is happening
(`ws_server_transport_t::stats()`):

| Signal | Says |
| --- | --- |
| `peers_refused` | a connection was closed at accept because no slot was free (`max_peers`), or the admission hook turned a handshake away, before or after the upgrade, or answered a subject that fails the check |
| `busy_refused` | a connection past `max_sockets` was refused: sent the busy response, or closed with none when it is empty or the `io` source could not hold its frame, or, with `config_t::kWsBusyUpgrade`, upgraded and closed with 1013 |
| `auth_rejected` | a credential was **offered and refused** — the shape of a brute-force attempt, or of a fleet holding a stale token |
| `request_expired` | connections whose opening request was not whole within the request window, closed with no response |
| `auth_expired` | upgrades with **no credential accepted within the auth window** (`4408`). A trickle is normal (a tab closed mid-login); a rate that tracks connection attempts is not |
| `rx_dropped_oversize` | a pending session sent a frame past the pending cap or the framing rules |
| `lost`, `cut_frame`, `socket_error` | frames sessions still held as they closed, and which closes a failed write cut mid-frame or a socket error on the read ended |

Unauthenticated sessions are deliberately **not** enumerated per-session. A per-session
census of things that have not identified themselves is a census of an attacker's socket
count; the link-level tallies above are the right altitude. A served session is listed by
`enumerate_peer_stats` with its address (`endpoint_str`) and its `subject`.

## Implementation

Core's WebSocket server, `ws_server_transport_t`, implements this on every target, ESP-IDF's
lwIP included. `ws_server_config_t::admission` installs the handshake check, which answers a
`ws_admission_result_t` (`ws_admission_t::ADMIT_AUTHENTICATED` is the third verdict, and its
`subject` is the identity bound at the 101), `ws_server_config_t::auth`
installs the credential check (`ws_auth_verdict_t`), `sweep` carries the deadline, and the
close codes are `kCloseAuthFailed`, `kCloseAuthTimeout` and `kCloseRevoked`. Its host suite
(`ws_session_auth_test`) pins each property above.

The server has no TLS. The credential frame is the carrier for the Noise handshake inside
WebSocket ([#2296](https://github.com/avatarsd-llc/libtracer/issues/2296)), which is meant to
replace a bearer credential with an authenticated, encrypted session through this same frame.

See also [12-deployment-profiles.md](12-deployment-profiles.md) for where a browser-facing
node sits, and [13-network-formation.md](13-network-formation.md) for how peers find each
other once they are allowed to talk.

## History

:::{dropdown} How WebSocket session authentication got here
- Before the authentication frame existed, a peer that failed admission never reached a session slot
  at all — it was refused at the handshake.
:::
