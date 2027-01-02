# transport — the wire seam (L4)

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone writing a transport kind, or reading a link's state.

```{admonition} In one paragraph
:class: tip
**`transport_t`** is the seam between the routing plane and one wire technology:
`send` framed bytes (a single buffer **or** a scatter-gather `iovec`), install a
sink for inbound frames. It never sees TLV semantics — only bytes. Implementations:
**`loopback_channel_t`** (in-process dev/test), **`udp_transport_t`**
(localhost/LAN UDP), **`tcp_transport_t`** / **`tcp_server_transport_t`** (reliable
TCP stream, 4-byte u32-LE length-prefix framing — the prefix is transport framing,
not part of the TLV), **`ws_client_transport_t`** / **`ws_server_transport_t`** (the
browser↔robot WebSocket keystone, RFC 6455), **`transport_can`** (SocketCAN,
classic + CAN-FD), **`quic_transport_t`** and **`webtransport_transport_t`** (the
linux platform's separate `quic` and `webtransport` modules, msquic-backed).
```

## The seam

A transport accepts a complete frame's bytes — a `FWD` frame — and emits them; inbound frames
arrive on the installed sink, which may fire on an internal transport thread. Framing
below the TLV is the transport's own business: a datagram kind needs none, a stream
kind adds a `u32-LE length ++ frame` record (`cpp/links/tcp/include/libtracer/tcp/transport_tcp.hpp`),
a CAN kind fragments and reassembles.

The reference catalog describes the same shape — a small callback-based seam, one
frame in, one frame out ([10-module-catalog.md](../reference/10-module-catalog.md)
§Transport ↔ L4). What is an implementation choice rather than a described property
is the *concurrency*: each socket transport owns a receive thread and calls the sink
from it, matching how a real socket's receive loop feeds the router. The seam's
shape is declared implementation-defined ([ADR-0013 — v1 scope
boundaries](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0013-v1-scope-boundaries.md));
two conforming nodes share the wire format, not this class.

Routing above the seam — which link a frame leaves by, how a return route is grown,
how a link is mounted under `/net` — belongs to the FWD router, described at
[fwd-router](fwd-router.md). This page stops at the byte boundary.

## Two delivery tiers

The sink comes in two forms and a transport declares which one it honors.

| Tier | Installed by | Frame lifetime | Declared by |
| --- | --- | --- | --- |
| Borrowed span | `set_receiver(fn, ctx)` | valid only for the callback | the default |
| Owning rope | `set_rope_receiver(fn, ctx)` | refcounted; may be kept, subroped, forwarded | `delivers_ropes()` returns `true` |

A transport that can hand up *owning* frames implements the rope-receiver seam
([ADR-0042 — refcounted receiver seam,
view delivery](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0042-refcounted-receiver-seam-view-delivery.md),
generalized to ropes by [ADR-0053 — lazy rope-backed decode, view partial-path
routing](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0053-lazy-rope-backed-decode-view-partial-path-routing.md)):
it overrides `delivers_ropes()`
(`cpp/core/include/libtracer/core/transport.hpp:transport_t::delivers_ropes`) and
delivers each inbound frame as a `rope_t` of refcounted links over segments drawn
from a host-injected `mem_backend_t`. A contiguous frame is the single-link case; a
scattered one — a CAN reassembly group, a fragmented WebSocket message — crosses the
seam as the rope it already is, never a flatten copy. Ownership is the whole point:
the borrowed span dies when the callback returns, so a receiver that must outlive
the callback needs this tier.

There is deliberately no adapter that wraps a borrowed span into a rope; such a rope's
refcounts would lie about lifetime. `fwd_router_t::add_child` (`cpp/core/src/fwd_router.cpp:fwd_router_t::add_child`)
therefore branches on the link's declared capability and installs exactly one sink —
the rope form for an owning link, the span form otherwise (`fwd_router.cpp:link.set_rope_receiver(`, `fwd_router.cpp:link.set_receiver(`, and
`fwd_router.cpp:bus->set_peer_rope_receiver(`, `fwd_router.cpp:bus->set_peer_receiver(` for the peer-named bus equivalent).

Every socket transport in the tree declares the owning tier: UDP
(`transport_udp.hpp:udp_transport_t::delivers_ropes`), TCP client and server (`transport_tcp.hpp:tcp_transport_t::delivers_ropes`, `transport_tcp.hpp:tcp_server_transport_t::delivers_ropes`),
WebSocket server and client (`transport_ws.hpp:ws_server_transport_t::delivers_ropes`, `transport_ws.hpp:ws_client_transport_t::delivers_ropes`), CAN
(`transport_can.hpp:can_transport_t::delivers_ropes`), QUIC (`transport_quic.hpp:quic_transport_t::delivers_ropes`) and WebTransport
(`transport_webtransport.hpp:webtransport_transport_t::delivers_ropes`), and so do the Noise link
(`transport_noise.hpp:noise_link_t::delivers_ropes`), which decrypts in place in its carrier's
receive segment, and the loopback (`loopback.hpp:loopback_endpoint_t::delivers_ropes`). An
in-tree link hands every frame up owning, so a vertex declared `SHARE` can keep a received
value without a copy. The borrowed-span path is the base-class default and the tier an
out-of-tree transport gets for free.

A scattered frame crosses the owning seam as the rope it already is; trailing transport padding is trimmed by shortening the last link, never by flattening.

## Point-to-point links and bus links

A point-to-point link carries one peer, so the child NAME the router registers it
under fully addresses the far side. A **bus** link reaches many peers over one wire
and exposes them through the optional `bus_link_t` facet
(`cpp/core/include/libtracer/core/transport.hpp:bus_link_t`, [ADR-0044 — stateless transport peer
enumeration](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0044-stateless-transport-peer-enumeration-separate-paths-client-side-identity.md)):
`enumerate_peers` synthesizes the currently-audible names from the wire's own live
traffic, `peer_link` resolves one name to a directed sending endpoint, and
`set_peer_receiver` / `set_peer_rope_receiver` replace the flat sink with one that
tags each inbound frame with the sending peer's opaque **handle** — `peer_handle_t`,
an 8-byte `(index, generation)` POD minted once when the peer becomes audible and
valid until it departs (#1294) — from which `bus_link_t::peer_name` resolves the
NAME the routing plane routes by. Names stay the ADDRESSING surface
(`enumerate_peers`, `peer_link`, `close_peer`), because a name is what a routable
`dst` segment carries; the per-frame identity is the handle, so a consumer that
wants one does not re-derive it from a string on every frame. No vertex is created
for a peer and no peer state is stored.

A forwarded frame leaves through `transport_t::send_on` with a token: the session
`bus_link_t::peer_route` resolved, or the link's `link_epoch`. The default `send_on` is
the plain `send` and ignores the token, so a custom kind whose connections or sessions
follow one another overrides `send_on`, and `peer_route` or `link_epoch` with it.

`transport_t::bus()` returns the facet or `nullptr`. CAN always returns it
(`transport_can.hpp:can_transport_t::bus`); the TCP and WebSocket **servers** return it when
configured peer-named — one implementation, on the slot-server base both of them
inherit (`posix_endpoint.hpp:bus_slot_server_t::bus`); every other kind keeps the `nullptr` default.

That base is picked by the BUILD. `slot_server_t` owns the slot table and answers every
peer query off it, but it is not itself a `bus_link_t`; the facet — the base subobject, its
peer-named receiver slot and its two peer-lifecycle notifier pairs — lives one tier below,
in `bus_slot_server_t`, and the two servers derive from `stream_server_base_t`
(`posix_endpoint.hpp:stream_server_base_t`), which is that tier or the facet-free `flat_slot_server_t`
according to `tr::net::kBusLinks`. So on a target that closed the bus module out a listener
does not merely refuse to hand the facet out: its LAYOUT does not contain one.

Whether a link's peer-named tier exists is one query, `bus_link_t::peer_named()`
(`transport.hpp:bus_link_t::peer_named`): the constructed flag for the two stream servers
(`posix_endpoint.hpp:slot_server_t::peer_named`), `true` by construction for a kind that is a bus outright.
`bus_link_t` **refuses** each of its peer-named wiring calls — `set_peer_receiver`,
`set_peer_rope_receiver`, `set_peer_down_notifier` — while it is false. That refusal matters
because `bus_link_t` is a public base: on a flat server the setters are reachable by an
explicit upcast past the null `bus()`, and admitting one would flip the link into
peer-named delivery the null `bus()` denies.

For the two stream servers, whose mode is a wiring-time choice, the same flag is the whole
answer: `bus()`, the per-frame tier select and the departure seam all read it, so a
**peer-named** server delivers only on the peer tier (an unwired one drops rather than
handing a many-peer link's frame up untagged) and a **flat** one only on the flat tier. A
kind that is a bus outright keeps its own delivery precedence — CAN still falls back to the
flat sink for a single-peer consumer that wired no bus facet, which the gate does not
disturb because `peer_named()` is true there.

Departure follows the same split. A **peer-named** server evicts exactly the departed peer
(`notify_peer_down(name)`); a **flat** server has one routing identity for every peer it
carries — the registered child NAME — so its only seam is the whole link
(`transport_t::notify_down`), and it therefore waits until the **last** open session departs
(`posix_endpoint.cpp:slot_server_t::teardown_slot`). Firing it on a mid-life close would evict the surviving peers'
edges along with the departed one's.

The library invents no path text. The one name it mints itself is the creatorless-session fallback `p<slot>~<gen>` (the slot and its tenancy generation, so a reused slot gets a fresh name), which identifies a **session**, not a device. A device-stable identity is a named link, or for a device that dials in the lasting name the application gives its session (`fwd_router_t::name_peer`, [RFC-0031](../spec/rfcs/0031-bus-session-anchors-are-children-of-their-door.md) Amendment 1).

## Closing the bus module out at build time

The peer-named tier is a **module**, and a node whose links are all point-to-point does not
have to carry it. `tr::graph::default_config_t::kBusLinks`
(`cpp/core/include/libtracer/core/config.hpp:default_config_t::kBusLinks`)
is the knob, and its default is **`false`** — the lean choice
([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670)). A node that needs the tier —
a `peer_named` listener, CAN, the ESP-IDF WS server — opts in with an
[ADR-0068](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0068-build-configuration-is-plain-cpp-config-header.md)
override fragment, not a `-D` (ESP-IDF: `CONFIG_LIBTRACER_BUS_LINKS=y`; PlatformIO:
`custom_libtracer_bus_links = yes`):

```cpp
// libtracer/config_override.hpp
namespace tr::graph {
struct bus_node_config_t : default_config_t {
    static constexpr bool kBusLinks = true;
};
using config_t = bus_node_config_t;
}  // namespace tr::graph
```

The routing plane reaches the facet through exactly one door, `tr::net::bus_of`
(`cpp/core/include/libtracer/core/transport.hpp:bus_of`), and every consumer asks there: the
registry's
mount-shape stamp and its two peer-resolution paths, `fwd_router_t::add_child`'s peer wiring,
and the connection vertex's synthesized peer listing. `transport_t::bus()` itself is
untouched — still a virtual, still `nullptr` by default — so a transport may still *be* a
bus; what the knob changes is whether anything asks. Measured on rv32 (`-Os -fno-exceptions
-fno-rtti`, `rv32imac_zicsr_zifencei`/`ilp32`, GCC 15.2, per-TU `.text`): **−2,078 B of
flash** (`fwd_router` −1,400, `transport_vertex` −678) and **±0 B of `.bss`**, because the tier is code and
per-instance state rather than a static table. A `LIBTRACER_NET_PLANE=OFF` build gains
nothing — it never compiled those translation units.

The PROVIDER side of the same fold is the base-class selection described above
(`stream_server_base_t`). It is what makes the saving reach a listener's own bytes rather
than only the routing plane's code: measured on the esp32c6 full-node profile
(`-Os -fno-exceptions -fno-rtti`, `riscv32-esp-elf` 14.2.0), a bus-closed build's
`tcp_server_transport_t` shrinks **208 B → 168 B at rest, −40 B per listener**, with a further
**−568 B** of image `.text` and **±0 B of `.bss`**. With the module carried the listener's
size does not move and the seam costs **+80 B `.text` / +96 B `.rodata`** once, for the
forwarding overrides and the two peer-lifecycle hooks.

Asking for a bus on such a build is **refused**, never quietly served as a flat link:

| door | refusal |
| --- | --- |
| `LIBTRACER_TRANSPORT_CAN=ON` | a `static_assert` in `transport_can.cpp` — CAN is a bus by construction, so a bus-less CAN build is broken, not smaller |
| `SPEC{name, config{kind=tcp\|ws, peer_named=1}}` to a LISTEN module's `conn` | the factory answers `TYPE_MISMATCH` — permanent, because no retry grows this build a bus facet — and creates no connection |
| a directly constructed peer-named `slot_server_t` | `ok()` is false, the came-up predicate every caller already checks |

A quiet demotion would be the worse outcome, and specifically so: the listener's own
per-frame tier select reads its constructed mode, so a demoted-at-the-router-only server
would keep delivering peer-named into a sink the router never installed.

## QUIC and WebTransport

They are modules of the linux platform, each its own target (`libtracer_quic` in
`cpp/platform/linux/quic/`, `libtracer_webtransport` in `cpp/platform/linux/webtransport/`,
built on quic), both configured by
`LIBTRACER_WITH_QUIC` (`cpp/core/CMakeLists.txt:option(LIBTRACER_WITH_QUIC "Configure the`, default `OFF` because msquic must
be installed). Core itself contains no `#ifdef` and no msquic reference: the module
extends the transport catalog through `register_transport_type`, registering
`quic_transport_factory()` under kind `quic` and `webtransport_transport_factory()`
under kind `webtransport`.

- `quic_transport_t` — TLS 1.3, connection migration, one bidirectional stream
  carrying the same length-prefix framing as TCP. The hosted, secure link; the MCU
  class keeps UDP and CAN ([ADR-0043 — QUIC/WebTransport optional module,
  msquic](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0043-quic-webtransport-optional-module-msquic.md)
  Phase A).
- `webtransport_transport_t` — WebTransport over HTTP/3, the browser-reachable form
  of QUIC: a module-private minimal H3/QPACK handshake layer (`cpp/platform/linux/webtransport/src/wt_h3.hpp`,
  never installed) in front of one WebTransport bidirectional stream carrying the
  same framing (ADR-0043 Phase B). The browser side is the TypeScript
  `transport-webtransport` package ([ADR-0031 — direct browser-to-robot binding and
  WebTransport](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0031-direct-browser-to-robot-binding-and-webtransport.md)).

One msquic dependency serves both, because QUIC is the substrate WebTransport
requires.

Their TLS material is **app-owned**: the certificate, key and CA bundle come from the
table of `tr::net::tls_profile_t` the application hands the factory at registration,
never from a creation SPEC. A SPEC can at most name one of those profiles (the
kind-private `tls` key) and set the DIAL-side dev opt-out `insecure`. A SPEC-created
dialer **verifies its peer's certificate by default**; the key-by-key reference is
[connection config](connection-config.md).

## Interface

```cpp
class transport_t {
    virtual void send(std::span<const std::byte> frame) = 0;
    // Scatter-gather: ship a rope's to_iovec() as one frame, no flatten copy.
    // The default gathers into a temporary; native transports override
    // (sendmsg/writev/RDMA SGE).
    virtual void send(std::span<const std::span<const std::byte>> iov);

    // Two inbound sinks, {fn, ctx} — no type erasure. ctx must outlive delivery.
    using receiver_fn_t      = receiver_slot_t<>::span_fn_t;  // borrowed span
    using rope_receiver_fn_t = receiver_slot_t<>::rope_fn_t;  // owning rope
    void set_receiver(receiver_fn_t fn, void* ctx) noexcept;
    void set_rope_receiver(rope_receiver_fn_t fn, void* ctx) noexcept;
    template <typename F> void set_receiver(F& sink) noexcept;       // lvalue only
    template <typename F> void set_rope_receiver(F& sink) noexcept;  // lvalue only

    virtual bool delivers_ropes() const;                // false by default
    using link_state_fn_t = void (*)(void* ctx, bool up);
    bool set_link_state_notifier(link_state_fn_t fn, void* ctx) noexcept;  // true: went down first
    virtual bus_link_t* bus();                          // nullptr = point-to-point
};

class loopback_channel_t {                          // dev/test transport
    loopback_endpoint_t& a();  loopback_endpoint_t& b();  // each a transport_t
    void shutdown();                                // join recv threads
};

class udp_transport_t : public transport_t {
    udp_transport_t(std::uint16_t bind_port, const std::string& peer_host,
                    std::uint16_t peer_port,
                    mem::mem_backend_t* backend = &mem::heap_backend(),
                    std::size_t max_frame = 0, std::size_t recv_stack = 0);
    // send(span) = one sendto; send(iov) = one sendmsg(iovec) (sendto for one span) — a composite rope
    // in one syscall. Datagrams land in segments from `backend`; exhaustion drops
    // the datagram and ticks dropped_rx. `max_frame` (the universal :settings key,
    // 0 = kDefaultMaxFrame, one MTU's 1,472 B; at most kMaxDatagram) is the largest
    // datagram accepted, and sizes the RX segment — a longer one is refused
    // and ticks malformed_rx instead of being delivered, while the backend can
    // furnish max_frame + 1 bytes (below that it truncates first, #1074).
};
```

`loopback_channel_t` wires two endpoints: a frame sent on one is delivered to the
*other's* receiver, on that endpoint's receive thread, modeling asynchronous
cross-wire delivery. `shutdown()` joins both receive threads before the registered
receivers are destroyed.

## The forward hop that feeds a transport

What the router hands `send(iov)` on a forward hop is not a re-encoded frame: the
hop reads a few headers of the inbound frame by offset, builds the shortened headers
in small stack buffers, and scatter-gathers those heads with untouched views of the
inbound frame. The hop costs **0 heap allocations / 0 bytes**, measured by replacing
the global `operator new`/`delete` with a counting wrapper around exactly one hop
(`bench_forward_heap`, single-threaded, `ZEROHEAP_MAX=0` enforced in `perf.yml`;
[ADR-0038 — net-plane performance
model](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md)).

```{mermaid}
flowchart LR
    accTitle: The forward fast path
    accDescr: Inbound frame bytes get an offset peek at the first dst NAME, and child_registry_t maps the NAME to a transport. Stack-built heads plus the untouched frame views go out as one send(iov), one syscall.
    IN["inbound frame bytes"] --> PEEK["offset peek:<br/>first dst NAME"]
    PEEK --> DEMUX["child_registry_t<br/>NAME → transport"]
    DEMUX --> SG["stack-built heads<br/>+ untouched frame views"]
    SG -->|"send(iov) — one syscall"| T(["transport_t"])
```

## Two nodes over a wire

```{mermaid}
:caption: "Legend: vermillion = a link endpoint, orange = an inbox queue."
flowchart LR
    accTitle: A request and its reply between two nodes
    accDescr: fwd_router A sends through endpoint a, which enqueues into inbox B. Its receive thread hands it to endpoint b and on to fwd_router B. The FWD REPLY goes back the same way: endpoint b enqueues into inbox A, whose receive thread hands it through endpoint a to fwd_router A.
    FA["fwd_router A"] -->|send| EA["endpoint a"]
    EA -->|enqueue| QB[("inbox B")]:::ring
    QB -->|recv thread| EB["endpoint b"]
    EB -->|receiver| FB["fwd_router B"]
    FB -->|FWD REPLY send| EB2["endpoint b"]
    EB2 -->|enqueue| QA[("inbox A")]:::ring
    QA -->|recv thread| EA2["endpoint a"]
    EA2 -->|receiver| FA
    class EA,EB,EA2,EB2 peer
```

## Consequences

- **One seam, many wires** — the router and the whole stack above it are
  transport-agnostic; a new socket transport plugs in with no change upstream.
- **Deterministic testing** — the loopback exercises the full
  encode → FWD-route → decode path with no sockets, so forward and reply behavior is
  unit-testable and benchable.
- **Bytes only** — a transport cannot accidentally depend on graph semantics,
  because no graph type crosses the seam.
- **Capability, not configuration** — the delivery tier is a property the transport
  declares, so a link that cannot honor owning delivery can never be asked to.

## Pitfalls

- **A borrowed span dies at the callback's return.** Storing the span, or a `view_t`
  built over it, hands the router a dangling window on the next receive. A receiver
  that keeps the frame installs the rope sink and requires `delivers_ropes()`.
- **`ctx` must outlive every possible delivery.** The receive thread is already live
  when the connection opens, so a sink whose context is a local — or whose context
  is destroyed before `shutdown()` — races a frame already in flight. Both sinks and
  both notifiers must be installed before frames flow.
- **"Before frames flow" is not free on a DIAL link.** A transport that connects and
  spawns its receive thread in one constructor leaves no such window: the peer's push
  is provoked by our own connect, so its first message can be decoded before the owner's
  next statement runs, and an empty sink drops it with no counter moving
  ([#1025](https://github.com/avatarsd-llc/libtracer/issues/1025)). `start_receiving()`
  is the second phase that opens the window — a no-op default, so an owner calls it
  unconditionally as its last wiring step; `ws_client_transport_t` and `tcp_transport_t`
  DIAL links always defer to it
  ([#1045](https://github.com/avatarsd-llc/libtracer/issues/1045),
  [#2247](https://github.com/avatarsd-llc/libtracer/issues/2247)): the owner installs its
  receivers, then calls `start_receiving()`. `webtransport`'s DIAL side always defers
  as well ([#1101](https://github.com/avatarsd-llc/libtracer/issues/1101),
  [#2249](https://github.com/avatarsd-llc/libtracer/issues/2249)) — it owns no receive
  thread to withhold, so per
  [ADR-0081](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0081-pre-sink-ingress-native-window-hold-or-named-drop-never-parked.md)
  §2 the hold is msquic's **per-stream receive window**: the frame channel's RECEIVE
  events consume zero bytes and `start_receiving()` re-enables them, while the H3/QPACK
  state machine keeps consuming its own streams throughout. Nothing is buffered
  library-side. `quic` still takes the no-op default, with the LISTEN-side gates its own
  follow-up (#1114). `udp` has
  no DIAL constructor of this shape — it binds an ephemeral port, never `::connect`s and
  sends nothing in the constructor, so no peer can learn its source port to push to.
- **On a bus the window needs no provocation at all.** `can` has no dial to defer and no
  peer flow-control window to hold bytes in, and its RX callback cannot be withheld
  without starving the liveness bookkeeping it drives (`last_heard`, the
  pending/reassembly sweeps). Any bystander traffic already on the wire lands in the
  window, so the answer is [ADR-0081](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0081-pre-sink-ingress-native-window-hold-or-named-drop-never-parked.md)
  §4's other arm — drop, and tick `can_transport_t::dropped_presink()`
  ([#1103](https://github.com/avatarsd-llc/libtracer/issues/1103)).
- **The callable sugar binds by address.** `set_receiver(F& sink)` and
  `set_rope_receiver(F& sink)` take an lvalue; a temporary lambda does not compile,
  and a callable destroyed early dangles exactly like a stale `ctx`.
- **Overriding `send(iov)` is not optional for a scatter-gather wire.** The base
  implementation gathers into a temporary buffer and, when that allocation fails,
  **drops the frame** rather than aborting (`transport.hpp:transport_t::send(std::span<const std::span<const std::byte>> iov)`). A transport with a
  native `sendmsg`/`writev` that does not override it silently pays a copy per
  forward hop and inherits a drop path it did not intend.
- **The egress gather draws from the link's own injected store.** That temporary — and
  the `iov_table_t` overflow block the socket transports' `::iovec` tables grow into —
  comes from `transport_t::egress_source()`, a `mem::block_source_t` each built-in link
  wires in its constructor from its `link_memory_t::io`, the store its frames and rings use
  (#3359). The built-in factories pass `register_builtin_transports`' `egress_src` argument,
  fed by `transport_vertex_t`'s, as that `io`; left null, it is `mem::io_source()`
  (#3093). Both the entry count and the
  byte count are the *sending peer's* choice, so sizing that store is what bounds a
  node's egress allocation — [ADR-0079](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0079-allocation-store-composition-defaults-to-per-plane-mid.md)'s
  "bounded node is a property the deployer injects". Exhaustion is unchanged: the frame
  is dropped and counted, never truncated. A store whose concurrency contract is
  single-threaded belongs to a link only one thread sends on.
- **The link-state notifier is a routing seam, not a log hook.** Its down re-enters the
  routing plane to evict the departed link's temporary subscriber edges, so it must be fired
  with no internal transport locks held; a connectionless kind simply never fires it.
  Every kind with a connection fires one up per down-to-up transition (a reconnect, an
  accept, a connect, a flat server's first open session) and never two downs without an
  up between them, each agreeing with `link_up()` when it fires (#2835). The exception is a
  Noise session boundary: its down fires while `link_up()` still reads true, because the new
  session is already sending, and its up follows at once.

## Shared scaffolding

Three pieces are shared by every transport rather than reimplemented in each, and
they are the reason a new binding is small.

- **`receiver_slot_t`** is the one home of the delivery-tier mechanism: the
  guarded storage for a receiver pair, the per-frame snapshot, and the
  owning-rope-versus-borrowed-span tier select. Its callbacks are plain
  `{function pointer, context}` pairs, so taking a snapshot on the receive path
  is a trivial copy rather than a heap allocation. One generation word guards the
  pairs, so a delivery takes no lock and the slot is five words on every link at rest;
  a delivery that lands inside an install waits for it, on one mutex that every slot
  shares, and loses no frame. Its
  `Tag...` pack is how a bus link prepends the sending peer's HANDLE to both sinks.
- **`posix_endpoint_t`** is the receive-thread scaffold every POSIX socket
  transport shares: the stop flag, the thread lifecycle, and the bounded
  poll-and-recheck idioms that let a blocking socket loop notice a clean
  shutdown. `stream_endpoint_t` adds what only the *stream* transports need — the
  peer-fd atomic, the write mutex, and the teardown-under-write-lock ordering
  that keeps a concurrent send from writing to a reused descriptor. UDP keeps its
  datagram shape and uses only the base. `slot_server_t` is one tier further up,
  for the MULTI-peer stream servers: it owns the slot vector, the accept/poll/
  teardown machinery and the peer query trio, so `tcp_server_transport_t`
  and `ws_server_transport_t` differ only in their framing and handshake — the two
  hooks it dispatches into them. The ADR-0044 bus FACET is a tier below that
  again — `bus_slot_server_t` carries it, `flat_slot_server_t` does not, and
  `stream_server_base_t` picks between them by `tr::net::kBusLinks` — so a
  bus-less build's listener does not contain one.
- **`register_builtin_transports`** is how a node's transport catalog gets
  populated. Each `register_*_transport` lives in its own translation unit,
  compiled only when that transport is enabled, so a build that drops a transport
  leaves neither a compiled factory nor a dangling call to it. No preprocessor
  macro selects a transport: selection is which translation units get compiled.
- **`egress_t`** is the one egress module every POSIX stream link and the ESP-IDF WebSocket client adapt (ADR-0087 §2, #2144, #2277). A send builds at most one shared, refcounted frame (`egress_frame_t`: the copied head plus a kept value by reference), and a fan-out hands the same frame to every peer. Each (peer, vertex) pair has its own ring of frame references, shaped from the local vertex's retention depth carried on each send as a `graph::delivery_lane_t`: depth 1 is a SAMPLE, so a newer frame overwrites the waiting one; depth N is a STREAM, and a full ring applies that vertex's pressure arm (best-effort sheds the oldest, reliable refuses the newest). A frame from no vertex rides the peer's control lane (`kEgressControlDepth`, best-effort). Lanes leave round-robin, FIFO inside each; a ring is drawn from the link's source when its vertex's first frame has to wait and goes back when its last one leaves, so an idle peer holds no ring. A sender that finds the peer idle takes the writer role by try-lock and writes its own record from its own memory, taking no mutex at all (#2145): the role is one compare-and-swap and "nothing waits" one atomic read. One that finds a write in flight takes that peer's own lane lock once (a bit of its role byte, #2310) to leave its reference, and returns, so a stalled peer never delays another peer's send and no two peers' sends share a lock. A write the socket cuts short keeps its frame and offset and resumes when the socket reports writability or on the next send. An offer past a full STREAM lane whose turn moved no byte is counted as a stall, and never judged (#2899): the writer never waits and a full lane sheds counted frames, so a send burst against a slow reader keeps the link up. A peer that stopped reading is closed by the application's liveness check (`sweep(now)`, #2198), and only a failed write that cut a frame mid-way condemns the peer at once. A SAMPLE lane never stalls: its overwrite is its contract. The module reads no clock.

## API reference

### The seams

```{doxygenclass} tr::net::transport_t
:project: libtracer
:members:
:protected-members:
```

```{doxygenstruct} tr::net::sweep_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::transport_drop_stats_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::drop_tally_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::drop_classes_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::peer_handle_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::link_epoch_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::draw_generation
:project: libtracer
```

```{doxygenfunction} tr::net::generation_for
:project: libtracer
```

```{doxygenclass} tr::net::bus_link_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::session_bus_link_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::receiver_slot_t
:project: libtracer
:members:
```

```{doxygenenum} tr::net::link_state_t
:project: libtracer
```

```{doxygenstruct} tr::net::transport_kind_traits_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::self_heal_link_t
:project: libtracer
:members:
```

### The egress

Why these exist, and how the lanes, the control lane, the shared frame and
`more_follows_t` fit with the other ways to do more per frame and per send, is the concept
page [More per frame and per send](../concepts/more-per-send.md).

```{doxygenvariable} tr::net::kEgressControlDepth
:project: libtracer
```

```{doxygenclass} tr::net::more_follows_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::egress_frame_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::egress_step_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::egress_result_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::egress_peer_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::egress_t
:project: libtracer
:members:
```

### The POSIX scaffold

Every socket wait on a node belongs to its one wait module (ADR-0087 §3, #2147): a link
registers each socket it reads and owns no thread for it, and whatever drives the module runs
every delivery to completion. The wait has no timeout. A link given no module falls back to a
thread of its own that drives a private one.

```{doxygenenum} tr::net::ready_t
:project: libtracer
```

```{doxygenstruct} tr::net::wait_source_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::wait_module_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::posix_endpoint_t
:project: libtracer
:members:
:protected-members:
```

Every library thread is a `tr::static_thread_t`: its stack and task block come from one block
drawn from the link's `link_memory_t::stack` source, never the platform heap (#2288).

```{doxygenclass} tr::static_thread_t
:project: libtracer
:members:
```

The write helpers below never wait (#2252) and report how one record's write ended, so a
stalled peer is counted, its frame held and resumed on writability, and never blocked on (#838):

```{doxygenenum} tr::net::write_outcome_t
:project: libtracer
```

```{doxygenstruct} tr::net::write_result_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::stream_endpoint_t
:project: libtracer
:members:
:protected-members:
```

Frame ingress takes each frame of a stream link into a segment of its exact length, drawn from the
receiving link's own source, and reports how a read ended, ordered so that `>= DRAINED` is a
stream still open:

```{doxygenclass} tr::net::frame_ingress_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ingress_header_t
:project: libtracer
:members:
```

```{doxygenenum} tr::net::read_end_t
:project: libtracer
```

```{doxygenclass} tr::net::slot_server_t
:project: libtracer
:members:
:protected-members:
```

```{doxygenclass} tr::net::bus_slot_server_t
:project: libtracer
:members:
:protected-members:
```

```{doxygenclass} tr::net::flat_slot_server_t
:project: libtracer
:members:
:protected-members:
```

### Datagram and stream transports

```{doxygenstruct} tr::net::link_memory_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::udp_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::udp_transport_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::tcp_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::tcp_transport_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::tcp_server_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::tcp_server_transport_t
:project: libtracer
:members:
```

### WebSocket

```{doxygenstruct} tr::net::ws_client_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::ws_client_transport_t
:project: libtracer
:members:
```

The server's three application hooks: the raw-HTTP hand-off, admission before the 101, and
the in-band credential check ([16-websocket-session-auth.md](../reference/16-websocket-session-auth.md)):

```{doxygenstruct} tr::net::ws_http_seam_t
:project: libtracer
:members:
```

```{doxygenenum} tr::net::ws_admission_t
:project: libtracer
```

```{doxygenstruct} tr::net::ws_admission_result_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ws_admission_seam_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ws_auth_result_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ws_auth_seam_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ws_server_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::ws_server_transport_t
:project: libtracer
:members:
```

The seam a build with `config_t::kWsSeal` hands every message to
([the Noise link over a WebSocket](security-noise.md#over-a-websocket)):

```{doxygenclass} tr::net::ws_seal_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ws_seal_slot_t
:project: libtracer
:members:
```

The HTTP/1.1 responder (`http_responder.hpp`) serves what the raw-HTTP hand-off passes
on, on the same wait module: the application's routes, one buffer per connection in its own
memory, which the application writes its header lines and pulled body pieces into, and a fixed
pool of connections whose `seam()` is the server's `ws_http_seam_t`. It reads no clock: the
pool's `sweep(now, ...)`, called with the application's own clock, closes a connection idle
past its deadline or one whose peer stopped taking its response:

```{doxygenstruct} tr::net::http_request_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::http_handler_t
:project: libtracer
:members:
```

```{doxygenenum} tr::net::http_close_t
:project: libtracer
```

```{doxygenclass} tr::net::http_conn_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::http_conn_storage_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::http_server_t
:project: libtracer
:members:
```

The WebSocket wire layer itself — opcodes, frame decode, the accept-key
computation — is pure and lives in `tr::net::ws`:

```{doxygenenum} tr::net::ws::opcode_t
:project: libtracer
```

```{doxygenstruct} tr::net::ws::frame_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::ws::decode_frame
:project: libtracer
```

```{doxygenfunction} tr::net::ws::decode_frame_checked
:project: libtracer
```

```{doxygenvariable} tr::net::ws::kMaxControlPayload
:project: libtracer
```

```{doxygenvariable} tr::net::ws::kNoPayloadCap
:project: libtracer
```

```{doxygenfunction} tr::net::ws::try_encode_frame
:project: libtracer
```

```{doxygenfunction} tr::net::ws::encode_frame_header
:project: libtracer
```

```{doxygenfunction} tr::net::ws::encode_server_control
:project: libtracer
```

```{doxygenfunction} tr::net::ws::encode_client_control
:project: libtracer
```

```{doxygenfunction} tr::net::ws::try_encode_client_frame(mem::block_array_t<std::byte> &out, opcode_t op, std::span<const std::span<const std::byte>> parts, std::uint32_t mask_key, bool fin = true) noexcept
:project: libtracer
```

```{doxygenfunction} tr::net::ws::try_encode_client_frame(mem::block_array_t<std::byte> &out, opcode_t op, std::span<const std::byte> payload, std::uint32_t mask_key, bool fin = true) noexcept
:project: libtracer
```

```{doxygenfunction} tr::net::ws::accept_key
:project: libtracer
```

### QUIC and WebTransport (the optional module)

```{doxygenstruct} tr::net::quic_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::quic_transport_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::quic_dial_tls_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::webtransport_config_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::webtransport_transport_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::webtransport_dial_tls_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::tls_profile_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::find_tls_profile
:project: libtracer
```

```{doxygenfunction} tr::net::quic_transport_factory
:project: libtracer
```

```{doxygenfunction} tr::net::webtransport_transport_factory
:project: libtracer
```

### In-process loopback (development and test)

```{doxygenclass} tr::net::loopback_channel_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::loopback_endpoint_t
:project: libtracer
:members:
```

### Catalog registration

```{doxygenfunction} tr::net::register_builtin_transports
:project: libtracer
```

```{doxygenfunction} tr::net::register_udp_transport
:project: libtracer
```

```{doxygenfunction} tr::net::register_tcp_transport
:project: libtracer
```

```{doxygenfunction} tr::net::register_ws_dial_transport
:project: libtracer
```

```{doxygenfunction} tr::net::register_ws_listen_transport
:project: libtracer
```

```{doxygenstruct} tr::net::ws_halves_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::ws_listen_args_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::bus_of
:project: libtracer
```

```{doxygenfunction} tr::net::write_fault_stats
:project: libtracer
```

CAN is a stack of its own — the ID codec, the advertise stream, the splitter and
the reassembler as well as the binding — and has [its own page](can.md).

The transport set closes at **link time**: it is the sources a target compiles and the factories it registers, with ordinary runtime dispatch inside, and adding a platform transport appends to that set without editing core. Kinds are fixed at build time, but connections stay runtime: a creator-endpoint `SPEC` write names the kind as data.

## History

:::{dropdown} How transports got here
- Admitting a peer-named wiring call on a flat server through the `bus_link_t` upcast used to flip
  the link into peer-named delivery the null `bus()` had denied.
- Since v0.17.0 the `kBusLinks` default is **`false`**
  ([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670)).
:::

See: [can](can.md), [fwd-router](fwd-router.md), [interface map](interface-map.md),
[reference §communication flows](../reference/04-communication-flows.md),
[bench suite](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/README.md).
