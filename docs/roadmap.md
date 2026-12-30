# Roadmap

Where libtracer is going, by branch of work. Each line is one tracked issue, with its
number and a short name. **Now** is the release in flight (v0.25.0), **next** is the one
after it (v0.26.0), and **later** has no release yet. **Done** is release-level; the
changelogs hold the item-level history. "Done (v0.25)" means landed on main but not yet
in a release. The page is a selection: not every open v0.25.0 or v0.26.0 issue is listed.

This page links and does not restate. For what works today, see the
[capability matrix](capability-matrix.md). For what shipped, see the changelogs
([core](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/CHANGELOG.md)). For
why it looks the way it does, see the [ADR and RFC index](adr-rfc-index.md). The live list
is the [project board](https://github.com/orgs/avatarsd-llc/projects/4).

The page is kept by hand and checked against the tracker at each release cut.

```{mermaid}
flowchart TD
    accTitle: Branches of work and their key dependencies
    accDescr: Memory, platforms and links feed the secure board-to-board link together with security. Core and routing give the remote mount. Both feed the wire freeze at 1.0, which the spec work also feeds; bindings follow the freeze. Tooling gates core and links, and docs describe the result.
    MEM[Memory and RAM budget] --> LINKS[Links and transports]
    PLAT[Platforms: Linux, bare metal, ESP-IDF] --> LINKS
    LINKS --> B2B([Secure board-to-board link])
    SEC[Security: Noise, credentials, ACL] --> B2B
    CORE[Core graph and delivery] --> MOUNT([Mount a remote graph])
    ROUTE[Routing: one walk] --> MOUNT
    B2B --> V1{{v1.0: wire freeze, Tracer RFC}}
    MOUNT --> V1
    SPEC[Spec and IETF draft] --> V1
    V1 --> BIND[Bindings: TypeScript, Rust, ROS 2]
    TOOLS[Tooling, CI, bench] -.gates.-> CORE
    TOOLS -.gates.-> LINKS
    DOCS[Docs and examples] -.describes.-> V1
```

The two rounded nodes are the top use case: a fast, secure link between two boards, with
one board's graph mounted on the other. They come first below.

## Secure board-to-board link

Two boards authenticate each other and exchange frames over UDP with no broker.

- **Done:** Noise session over UDP with rekey and reboot counters (v0.20 to v0.23).
- **Now:** #1994 (verifier-policy seam) · #1995 (CWT credential verifier) ·
  #3336 (IKpsk2 with an XXpsk3 first contact) · #2735 (a session boundary bumps the link
  generation) · #3412 (Noise link RAM toward 256 B) · #2296 (Noise inside WebSocket) ·
  #1996 (example: a phone enrols two boards)
- **Next:** #3355 (Noise datagram as one lwIP pbuf) · #3316 (hardware AES-GCM backend, RFC)
- **Later:** #1789 (end-to-end value sealing) · #3043 (single-role images)

## Mount a remote graph

A path below a connection vertex reaches the peer's graph with the same calls as a local
path. Spec: #1938 (one walk: the connection vertex is the door).

- **Done:** one walk and one gate (v0.20) · no link without its connection vertex (v0.21) ·
  graph-owned path object (v0.22)
- **Now:** #3447 (one door for subscriber edges: a local write reaches a mount target)
- **Next:** #1944 (host read and write below a door reach the remote) · #1946 (the reply
  is a remote write; AWAIT and REPLY retire) · #3431 (the terminus decodes once and writes
  through the slot) · #2236 (remote subscriber edges go through the door) · #1948 (bus
  peers are vertices under their door) · #1953 (CAN link-local compression) · #3349 (many
  clients behind one relay)
- **Later:** #1567 (device-to-device subscription origination) · #58 (declarative network
  manifest)

## Core graph and delivery

- **Done:** one subscription gate for every party (v0.24) · bounded retire park (v0.24) ·
  READ budget (v0.23) · lock-free ACL read (v0.25)
- **Now:** #3428 (a stale vertex handle acts on the next tenant) · #3429 (subscription
  handles carry an entry generation) · #3436 (install the config fragment; a config
  mismatch fails to link) · #2164 (remove unused delivery-class bits) · #3286 (cheaper
  plain-VALUE accessor)
- **Next:** #3432 (one application door on the graph) · #3433 (one time type for `now`) ·
  #3434 (one execution-model trait) · #2092 (subscriber slots: suspend and manage) ·
  #2254 (one field table per shape) · #1734 (statistics as snapshots) · #2298 (connection
  observer) · #3287 (slimmer trusted-edge delivery)
- **Later:** #1998 (element writes on app fields) · #3042 (reclaim of retired path records)

## Memory and RAM budget

Target: a 16 KB node, at most 256 B per peer. Spec: #2671 (vertex header and per-link RAM
budget).

- **Done:** one allocation seam; the MCU archive reaches no heap (v0.22)
- **Now:** #3093 (bounded link I/O pool) · #3359 (stream servers draw egress from
  `memory.io`) · #3335 (static RAM tripwire per ESP example)
- **Next:** #3438 (a Cortex-M0 row with graph, router and link, RAM gated) · #2675 (one
  cold pointer per vertex) · #2676 (child array growth) · #2677 (router child context) ·
  #3413 (lean per-link transport base) · #3440 (smaller fan-out frame on NARROW) ·
  #2299 (on-device memory census) · #3315 (grow-only store root)
- **Later:** #3046 (slab sizing) · #3156 (store occupancy) · #2332 (compile the default
  root out)

## Links and transports

TCP, UDP, WebSocket, CAN, QUIC, WebTransport. Spec for the shared peer path: #2136 (the
peer path).

- **Done:** one egress and one ingress module (v0.20) · one wait module per node (v0.23) ·
  own WebSocket and HTTP server on lwIP (v0.24) · no self-heal thread (v0.24.1)
- **Now:** #3353 (lwIP send by reference) · #3308 (lend the received pbuf) · #3383 (no
  link thread under strict reclaim) · #3393 (CAN factory through the platform bus seam) ·
  #3396 (writer-role wakeup)
- **Next:** #2150 (one peer record per peer) · #2252 (no blocking socket write) ·
  #3261 (nothing in core or links blocks) · #2681 (scatter-gather is the one send) ·
  #2209 (UDP holds nothing at rest) · #2261 (TWAI per-frame cost) · #2259 (QUIC and
  WebTransport copies)
- **Later:** #1935 (64 KiB stream throughput) · #3071 (merge `send_on` into `send_to`)

## Platforms

Linux, bare metal, ESP-IDF, STM32. Spec: #3249 (one folder per module, bare metal
reachable).

- **Done:** `cpp/` layout, platform blocks and lwIP on the host (v0.25) · single-executor
  sync policy (v0.25)
- **Now:** #2149 (wait adapter for lwIP NO_SYS=1) · #3260 (bare-metal platform from the
  app main loop) · #3354 (lwip-raw on ESP-IDF) · #3288 (IRAM placement for the hot path)
- **Next:** #3262 (stm32-freertos, compile-only) · #2110 (flash-resident intent document
  on ESP)
- **Later:** #1386 (wasm32 target) · #1557 (hardware-in-the-loop runner)

## Bindings

- **Done:** TypeScript client, WebSocket and WebTransport packages; Rust `no_std` codec
- **Now:** #2297 (Noise-inside-WebSocket browser client)
- **Next:** #2109 (TypeScript reads a vertex's intent document)
- **Later:** #92 (browser-to-robot through `rmw_tracer`) · #1788 (MQTT adapter)

## Spec and the Tracer RFC

The plan is to freeze the wire at v1.0.0 and publish it as an Informational RFC. Spec: #1961
(publish the wire protocol as an IETF RFC).

- **Done:** protocol named Tracer · Internet-Draft built in CI · wire audit (v0.20 to v0.22)
- **Now:** #3068 (erratum: frame-level rejects carry no ERROR reply)
- **Next:** #2420 (rules stated only on non-normative pages) · #3313 (unacknowledged
  WRITE, RFC) · #3314 (echo suppression, RFC)
- **Later (v1.0.0):** #1965 (one normative source) · #1966 (Security Considerations) ·
  #1967 (IANA registries) · #1969 (publish draft-00) · #1978 to #1989 (wire-audit
  deletions) · #1971 (freeze the wire) · #1972 (request publication)

## Tooling, CI and bench

- **Done:** perf gate over several code layouts · counted ledger bands (v0.25)
- **Now:** flaky tests #3216 (close-counts timing), #3342 (directed-send hook race) and
  #3375 (TCP reply backpressure under TSan)
- **Next:** #2362 (model-check the delivery gates) · #2402 and #2424 (conformance vectors
  for CAN, TCP, Noise and memory) · #3443 (one shared recording link for tests)
- **Later:** #3303 (checked build that survives NDEBUG)

## Docs and examples

- **Done:** concept pages; sidebar by reader intent
- **Now:** #3419 (a first program and an example ladder) · #3449 (task page: two nodes,
  one value) · #3450 (task page: a secure board-to-board link) · #3426 (performance page
  split into results and history)
- **Next:** #2374 (one documentation format) · #2383 (publish the ADRs) · #3259 (docs
  examples built in CI) · #3420 (ladder steps: mount and secure link) · #2255 (app-owned
  persistence guide) · #2108 (intent-document guide)
