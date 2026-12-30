<!-- SPDX-License-Identifier: Apache-2.0 -->
<!-- SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC -->

# libtracer

**A decentralized, zero-copy, graph-based pub/sub protocol — one wire format from a 16 KB microcontroller to a GPU host, across vendors and transports.**

[![conformance](https://github.com/avatarsd-llc/libtracer/actions/workflows/conformance.yml/badge.svg)](https://github.com/avatarsd-llc/libtracer/actions/workflows/conformance.yml)
[![core CI](https://github.com/avatarsd-llc/libtracer/actions/workflows/core-ci.yml/badge.svg)](https://github.com/avatarsd-llc/libtracer/actions/workflows/core-ci.yml)
[![docs](https://img.shields.io/badge/docs-libtracer.avatarsd.com-2ea043)](https://libtracer.avatarsd.com/)
[![spec: protocol v1 (draft)](https://img.shields.io/badge/spec-protocol%20v1%20(draft)-blue)](https://libtracer.avatarsd.com/docs/spec/v1.html)
[![license: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)
[![stars](https://img.shields.io/github/stars/avatarsd-llc/libtracer?style=flat)](https://github.com/avatarsd-llc/libtracer/stargazers)

libtracer is the C++ reference implementation of **Tracer**, a protocol for distributed state and messaging. A node is a graph of addressable **vertices**, and the same TLV bytes are the wire encoding, the in‑memory value *and* the graph node, so publishing moves **zero bytes** (a refcount bump) and any node can route or relay another node's state without understanding it. It runs on Linux, on ESP‑IDF and on bare‑metal microcontrollers; a Rust and a TypeScript core speak the same bytes.

**The top use case: a fast board‑to‑board link with the remote graph mounted.** Node A links to node B, and B's whole graph appears under a path on A (`/net/<module>/b/…`). A binds its own sink to B's source, and reads and writes B's vertices by path; every hop is one self‑routing frame. **[Two nodes, one value](https://libtracer.avatarsd.com/docs/examples/two-nodes-one-value.html)** walks it with a program CI builds and runs.

**Three cornerstones** hold everywhere in the library:

- **[No timers or clock reads.](https://libtracer.avatarsd.com/docs/concepts/transports.html)** The library starts no timer and reads no clock. Every deadline (a retry, a liveness check, an ACL expiry, a request you stop waiting for) runs on the `now` your application passes in, from its own clock.
- **[Compile‑time policies.](https://libtracer.avatarsd.com/docs/concepts/concurrency/reclamation.html)** What a build can decide (locking, reclamation, ACL evaluation, sizes) is a compile‑time policy, not a runtime switch, so a build pays only for what it chose.
- **[Receiver pays.](https://libtracer.avatarsd.com/docs/concepts/memory.html)** A cost a peer provokes is drawn from the receiving link's own memory source. There are no library‑internal buffers, and one receiver's exhaustion does not starve another's.

This repo is not just a library — it **defines a protocol the community can implement, extend, and interoperate around**, including across competing products and proprietary ecosystems.

> **📖 Full documentation:** **[libtracer.avatarsd.com](https://libtracer.avatarsd.com/)** — architecture, the normative spec, reproducible benchmarks, worked examples, and the [implementation capability matrix](https://libtracer.avatarsd.com/docs/capability-matrix.html).

---

## What else it gives you

- **One substrate.** Wire bytes ≡ in‑memory value ≡ graph node. No encode‑on‑send / decode‑on‑receive / copy‑into‑the‑graph tax: an in‑process hand‑off is a refcount bump, and a network hop ships the bytes that *already are* the value.
- **Zero‑copy everywhere.** Values are refcounted **views** over backing memory; a logically contiguous value scattered across segments is a **rope** (a chain of views, never `memcpy`). Fan‑out to N subscribers is N refcount bumps. Egress lowers a rope straight to the transport's scatter‑gather — one syscall per composite, no flatten. The borrowed read path is **flat ~80 ns even at 8 KB**.
- **Stateless, decentralized routing.** Explicit source‑routing: a remote endpoint is addressed by its full path through transport‑vertices, and each forwarding node **strips its own mount run and passes the rest** — stateless, loop‑free by construction, no dedup, no shared state. **Any node with ≥2 links forwards**, whether or not they share a transport kind; there are **no privileged `router`/`orchestrator` roles**.
- **Three calls + an `ioctl`.** The wire data API is **`read` / `write` / `await`** — no `connect`/`subscribe`/`disconnect`. Control (subscriptions, QoS, ACLs) is **field‑writes on a `:` plane** — the vertex's `ioctl`. Subscribing *is* a consumer‑initiated write into the producer's subscriber list; delivery *is* an ordinary write. In the C++ host API today, a node issues a remote read or write through its router (`originate`) or binds a subscription with `graph_t::subscribe`; [#1944](https://github.com/avatarsd-llc/libtracer/issues/1944) makes the plain `read`/`write` walk through a mount.
- **Zero overhead on constrained buses.** **Header‑elided framing** lets a transport's native identity (a CAN ID, a WS channel) *be* the path — the TLV header is synthesized on ingress and elided on egress, so it never hits the bus; existing CAN/WS frames are byte‑unchanged.
- **One model across 8 orders of magnitude.** A 1‑bit boolean, a GPIO register, an IMU record, a 1 GB/s ADC stream, and a GPU tensor are the *same* vertex model — addressed identically, lighting up different optional `:` fields. A Cortex‑M0 is a first‑class node: the required‑module set is gated at **16 KiB of flash** on every nightly build, and the gate fails the build past it; no malloc/`snprintf` on the hot path, ISR‑safe.

## Implementations — what's real today

libtracer is a **spec first**, then implementations. The C++ core is the golden reference; the Rust and TypeScript cores are *from‑scratch native reimplementations* kept byte‑identical to it by the same [shared conformance vectors](conformance/) ([ADR‑0028](docs/adr/0028-native-cores-kept-consistent-by-conformance-vectors.md)). Every claim below is backed by a CI‑run test — see the **[capability matrix](https://libtracer.avatarsd.com/docs/capability-matrix.html)** (generated from that evidence, so it can't drift).

| Implementation | Scope | Status |
| --- | --- | --- |
| **C++ core** ([`cpp/core/`](cpp/core/)) | the **full** protocol — codec, graph runtime, FWD routing; links in [`cpp/links/`](cpp/links/): CAN, UDP, TCP, WebSocket, HTTP, and Noise over a datagram link | reference; extensive test suite |
| **Rust** ([`rust/`](rust/)) | native `#![no_std]` **wire codec + typed tier** (builders, PATH, ERROR registry, FWD/FIELD) — no transports/runtime yet | byte‑verified; pre‑release |
| **TypeScript** ([`typescript/`](typescript/)) | native browser/**edge** — codec + client (read/write/await/subscribe) + WebSocket/WebTransport | byte‑verified; client/transports experimental |
| **Linux** ([`cpp/platform/linux/`](cpp/platform/linux/)) | the host platform: POSIX sockets and epoll, plus QUIC and WebTransport links, CUDA device memory | CI‑built and tested on every change |
| **Bare metal** ([`cpp/platform/blocks/`](cpp/platform/blocks/)) | the required‑module set cross‑compiled for Cortex‑M0 and gated at 16 KiB flash; the lwIP and single‑executor blocks a bare‑metal node composes | gated; a packaged bare‑metal platform is [#3260](https://github.com/avatarsd-llc/libtracer/issues/3260) |
| **ESP‑IDF** ([`cpp/platform/esp-idf/`](cpp/platform/esp-idf/)) | packages the full C++ node as a managed component (CI‑built esp32c6/c3 + linux) | working |
| **PlatformIO** ([`cpp/platform/esp-idf/platformio/`](cpp/platform/esp-idf/platformio/)) | packages + compiles the portable core (codec/graph/tcp/udp/ws/can; on `espressif32` **no ws** — the POSIX pair is excluded per #947/#984, see the [integration README](cpp/platform/esp-idf/platformio/README.md)) | working; esp32 CAN via a best‑effort build hook (board‑unverified) |
| **ESPHome** ([`cpp/platform/esp-idf/esphome/`](cpp/platform/esp-idf/esphome/)) | platform packaging | placeholder stub |
| **ROS 2** (`rmw_tracer`, [`cpp/platform/linux/ros2/`](cpp/platform/linux/ros2/)) | drop‑in RMW over the C++ graph | **early stub** |

## Quick start

**C++ (the reference):**
```bash
cmake -S cpp/core -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```
Then `find_package(libtracer)` + `target_link_libraries(app PRIVATE libtracer::libtracer)`. See the **[getting‑started guide](https://libtracer.avatarsd.com/docs/getting-started.html)**.

**Other surfaces** (published in lockstep by the same release tag):

```bash
npm install @avatarsd-llc/libtracer          # TypeScript codec
cargo add libtracer                          # Rust codec
# ESP-IDF:  idf.py add-dependency "avatarsd-llc/libtracer"
```

## How it compares

- **vs DDS / RTPS** — DDS doesn't fit a 16 KB MCU and copies samples on fan‑out; libtracer fits the MCU and does zero‑copy refcounted fan‑out with no heavyweight discovery.
- **vs Zenoh** — comparable goals; libtracer is benchmarked head‑to‑head on the **[performance page](https://libtracer.avatarsd.com/docs/performance.html)** (absolute numbers, generated in CI, no cherry‑picked ratios) and reaches embedded targets Zenoh can't. *(Honest niche: Zenoh's ROS integration is mature; libtracer's edge is embedded / ultra‑low‑latency / zero‑copy / on‑robot fabric.)*
- **vs MQTT** — no central broker; state is a typed, addressable graph, not opaque topic payloads; delivery is zero‑copy.
- **vs a bespoke CAN glue layer** — header elision rides your existing bus frames with **zero added bytes**, while still giving you addressing, fan‑out, QoS, and a bridge to IP.

## Boundary cases & honest limits

- **Pre‑1.0.** The wire format is **DRAFT** and not yet frozen — pin to a commit/tag if you depend on it today.
- **Route length is bounded by the frame size** — a remote op carries its explicit `dst` path in the frame.
- **No auto‑multipath / mesh failover.** Routing is explicit source‑routing; a peer reachable two ways is two explicit addresses (deliberate redundancy, not automatic dedup).
- **No global clock or cross‑producer ordering** — timestamps are per‑producer monotonic; cross‑node coherence needs a coordinated trigger.
- **Authentication is per link.** Each device on a Noise link proves its own static key, the node's `:identity` ed25519 key in X25519 form, and the fleet pre‑shared key: an `XXpsk3` first contact, then `IKpsk2` for every later link‑up and rekey. The application's verifier policy turns the proven key into the subject the ACLs judge, and can revoke one device without re‑keying the fleet. The policy plugs into the verifier seam; there is no default policy, and a link without one does not compile. See the [Noise module](https://libtracer.avatarsd.com/docs/modules/security-noise.html).

## Open community + proprietary products

A deliberate separation lets vendors build proprietary products on top without fragmenting the ecosystem, and lets the community contribute without fearing capture:

1. **The Protocol** (open, normative, [`docs/spec/`](docs/spec/)) — RFC‑2119 + conformance vectors. *An implementation is compatible if it passes the vectors for a spec version.* Changes go through the [RFC process](.github/GOVERNANCE.md).
2. **The Reference Implementation** (Apache 2.0) — ship it in proprietary firmware without copyleft. Independent re‑implementations are welcome — register in [`docs/implementations.md`](docs/implementations.md).
3. **Proprietary products & services** — cloud, fleet management, hosted bridges, hardware. Compete there while interoperating at Layer 1. **"libtracer" is a trademark** ([TRADEMARKS.md](.github/TRADEMARKS.md)): say "compatible with libtracer" if you pass the suite.

## Repository layout

```text
libtracer/
├── cpp/                 C++ reference implementation (Apache 2.0)
│   ├── core/            The library — src, include, tests
│   │   └── examples/    Runnable, CI-built example programs (CC0)
│   ├── links/           Portable links — common/ · tcp/ · udp/ · ws/ · http/ · can/ · noise/
│   ├── platform/        One folder per platform — linux/ · esp-idf/ (with platformio/ · esphome/)
│   │                    · blocks/ (the pieces a platform composes: sockets, lwIP, crypto, sync)
│   ├── integrations/    Bridges to foreign protocols
│   ├── bench/           libtracer↔Zenoh benchmark harness (feeds the live perf page)
│   └── tests/           Packaging fixture and mesh testbed
├── rust/                Native Rust implementation (crates.io `libtracer`)
├── typescript/          Native TypeScript implementation (npm `@avatarsd-llc/*`)
├── conformance/         Cross-implementation vectors + run-all.py driver
├── docs/                Spec (normative) · concepts · reference · ADRs (rationale)
└── CONTEXT.md           Canonical glossary
```

## Contributing

Every change lands via a pull request; commits are DCO‑signed (`git commit -s`). Spec changes go through an [RFC](.github/GOVERNANCE.md). Start with **[CONTRIBUTING.md](.github/CONTRIBUTING.md)** and [the libtracer plane](https://libtracer.avatarsd.com/docs/plane.html).

## License

| Scope | License |
| --- | --- |
| Reference implementation (`cpp/`, `rust/`, `typescript/`) | **Apache 2.0** ([LICENSE](LICENSE)) |
| Protocol specification (`docs/spec/`) | **CC BY 4.0** |
| Example code (`cpp/core/examples/`) | **CC0 1.0** ([cpp/core/examples/LICENSE](cpp/core/examples/LICENSE)) |

Copyright **avatarsd LLC** for company‑authored work; outside contributions remain their authors', licensed per the scope above. The **"libtracer" name** is a trademark of avatarsd LLC ([TRADEMARKS.md](.github/TRADEMARKS.md)).
