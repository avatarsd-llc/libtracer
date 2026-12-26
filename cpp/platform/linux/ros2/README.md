<!-- SPDX-License-Identifier: Apache-2.0 -->
<!-- SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC -->

# `rmw_tracer` — a ROS 2 middleware backed by libtracer

A concrete **RMW** (ROS MiddleWare) implementation: select it with
`RMW_IMPLEMENTATION=rmw_tracer` and any ROS 2 node — `rclcpp`, `rclpy`, or
`rclc`/micro-ROS — runs over a libtracer graph **transparently**, with no node
code changes. Architecture and rationale: **[ADR-0023](../../../../docs/adr/0023-ros2-binding-via-rmw-tracer.md)**.

> **Build status.** This package requires the ROS 2 / ament toolchain (`rmw`,
> `rcutils`, `rosidl_runtime_c` headers) and is **not** built by `cpp/core/`'s CMake
> or `ctest`. It is a separate ament package built with `colcon`. It is
> **build-verified** in `ros:jazzy` via [`tools/build-ros.sh`](../../../../tools/build-ros.sh)
> (libtracer + the package compile and link together); `src/rmw_tracer/identity.c`
> is the first real translation unit. The remaining `rmw_*.c` TUs (the
> [implementation plan](#implementation-plan-phased) below) are the work ahead.

## Concept mapping (libtracer ⇆ ROS 2)

| ROS 2 | libtracer (`cpp/core/`) |
| --- | --- |
| topic `/ns/foo` | vertex at path `/ns/foo` |
| message (CDR bytes from `rosidl` type support) | **opaque** `VALUE` payload (libtracer never parses it) |
| message type name | `:schema` POINT (introspection only) |
| `rmw_qos_profile_t` | **no single carrier** — see [QoS](#qos-there-is-no-settings-to-map-onto) below |
| publisher | a writer handle on the topic path |
| subscription | `subscribe(path)` — an edge appended to the *producer* vertex; delivery is a push, and the retained history is that **vertex's** STREAM ring (owner-sized and with no wire surface at all — `cpp/core/include/libtracer/core/graph.hpp:graph_t::write(vertex_handle_t v, view::rope_t`), never a per-subscriber queue |
| service / client | a `…/_request` + `…/_response` path pair |

## RMW entry points → graph operations (the implementation checklist)

- **Init / nodes** — `rmw_init`, `rmw_create_node`/`rmw_destroy_node`: stand up a
  `tr::graph::graph_t` per context; a node is a path-namespace + a `peer_id`.
- **Publish** — `rmw_create_publisher`, `rmw_publish`: `graph.write(path, VALUE)`
  where the payload is the already-CDR-serialized message (no extra copy —
  `rcl` serialized it before calling `rmw`).
- **Subscribe / take** — `rmw_create_subscription`, `rmw_take[_with_info]`:
  `graph.subscribe(path)`; `rmw_take` pops the ring, **copying** into the user
  buffer (DDS-equivalent path).
- **Zero-copy take (MANDATORY — the edge over `rmw_zenoh`)** —
  `rmw_borrow_loaned_message`, `rmw_publish_loaned_message`,
  `rmw_take_loaned_message`, `rmw_return_loaned_message`: a libtracer `view_t`
  **is** a loaned message — hand the borrowed view to the caller, **no copy**.
  This is required, not optional ([ADR-0023 §loaned messages](../../../../docs/adr/0023-ros2-binding-via-rmw-tracer.md)).
- **Wait set** — `rmw_create_wait_set`, `rmw_wait`, guard conditions: driven by
  the graph's `await` + subscription callbacks signalling readiness.
- **QoS** — translate `rmw_qos_profile_t` onto the three carriers below; there is
  no `:settings` to map onto and no wire surface for a namespaced QoS extension.
- **Graph events** — `rmw_get_node_names`, `rmw_*_graph_guard_condition`: from the
  graph's structural feed (subscribing a parent's `:children[]`).
- **Services / actions** — request/response path pairs; actions compose from
  services + topics, as ROS already does.

## QoS: there is no `:settings` to map onto

**Retracted (2026-08-04).** This page previously mapped `rmw_qos_profile_t` onto a
per-vertex `:settings` container — `:settings.reliability`, `:settings.durability`,
`:settings.history_keep_last`, `:settings.deadline_ns` — and proposed an
`rmw_tracer`-namespaced QoS *extension* riding the same container.
[RFC-0022](../../../../docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md)
(with its Amendment 1) deleted `settings_t` outright and removed the whole
`:settings.<knob>` **write** surface: a write to any of the seven names now answers
`SCHEMA_NOT_FOUND`, caller-independently (`cpp/core/src/graph_fields.cpp:field_surface_t::write_settings`). The `:settings`
**read** container survives with its shape and none
of its knobs — `SETTINGS{ [NAME "app" SETTINGS{…}] }`, `cpp/core/src/graph_fields.cpp:graph_t::read_settings` — so
there is nothing left for QoS to round-trip through, and no wire surface a namespaced
extension could ride. See [ADR-0023](../../../../docs/adr/0023-ros2-binding-via-rmw-tracer.md)'s
two errata. Nothing shipped against the old mapping: this package has one real TU
(`identity.c`) and `qos.c` is unwritten.

What `qos.c` maps onto instead — **three carriers, not one**:

| `rmw_qos_profile_t` field | libtracer carrier | where |
| --- | --- | --- |
| `reliability`, `durability` (libtracer packs a third bit-field, `priority`, that ROS has no profile member for) | the **subscription's** packed 16-bit `delivery_policy`, set at `rmw_create_subscription` time and carried in the `SUBSCRIBER`'s existing `SETTINGS` child as `NAME "delivery_policy" VALUE u16`. **`reliability` is a carrier only** — it is carried verbatim and read by nothing in the reference implementation (RFC-0025's 2026-08-24 §4.4 selector erratum, [#1204](https://github.com/avatarsd-llc/libtracer/issues/1204)): the pressure arm is the *receiving* vertex's own declaration, so an rmw subscription asking for `RELIABLE` gets whatever arm its target vertex declares, not what the profile says. `durability` **is** honoured (the join latch). | `cpp/core/include/libtracer/core/subscriber.hpp:delivery_policy_t`, decoded at `cpp/core/src/graph.cpp:graph_t::clear_pending`, RFC-0022 §3.A |
| `history` + `depth` | **owner-side** ring depth, declared independently at each end — the subscription's own target vertex is a STREAM whose depth `rmw_tracer` sets locally (that ring is what `rmw_take` pops); what a subscriber cannot set is the *producer's* depth, which has no wire surface | `cpp/core/include/libtracer/core/graph.hpp:graph_t::write(vertex_handle_t v, const field_path_t&`, `cpp/core/include/libtracer/core/vertex.hpp:role_t::STREAM` |
| `deadline`, `liveliness`, `lifespan` | **no mapping at all** | — |

This is *closer* to DDS than the retracted shape, not further: DDS puts reliability and
durability on the reader/writer pair for the same reason RFC-0022 did, and `durability`
became a per-subscriber *request* matched where the latch already fires rather than one
vertex-level flag silently applying to every subscriber. The three unmapped fields are the
honest state and were already the effective one — nothing ever enforced `deadline_ns`.

Two consequences `qos.c` has to live with:

- **`depth` is declared at each end, not negotiated between them.** ROS's per-subscription
  `depth` maps directly: the subscription's target vertex lives on *this* node, and
  `rmw_create_subscription` sizes its ring with `vertex_policy_t::retention` — the same ring
  `rmw_take` pops in R1. What `rmw_create_subscription` cannot do is set or read the
  **producer's** depth, since that has no wire surface (RFC-0022 §3.C) — so there is no basis
  for a DDS-style QoS-compatibility check, and what `rmw_get_subscriptions_info_by_topic`
  should report about a remote publisher's depth is still open.
- **A libtracer-only delivery mode is `rmw_tracer`-local, not a QoS extension.**
  `delivery_mode_t` (`vertex.hpp:delivery_mode_t` — `IF_NEWER` / `UNCONDITIONAL` / `EXPLICIT`; there is
  no `ON_CHANGE` member) is owner-side and wiring-time via `vertex_policy_t::delivery_mode`
  (`cpp/core/src/graph.cpp:graph_t::apply_delivery_mode`) with no wire spelling. `rmw_tracer` may set it on vertices it
  owns; it cannot round-trip it to a remote peer.

## Transports & the differentiators

`rmw_tracer` inherits libtracer's transports, so ROS 2 runs over **CAN / UART with
header elision** ([ADR-0022](../../../../docs/adr/0022-transport-framing-modes-elided-full-tlv-advertise.md))
— ROS on a 16 KB MCU, which DDS/Zenoh cannot reach — and ROS messages can land in
**GPU memory** via `mem_cuda` ([ADR-0024](../../../../docs/adr/0024-mem-cuda-gpu-backend-heterogeneous-rope.md)).

## Implementation plan (phased)

The full RMW C ABI is ~198 entry points. Build it in milestones, each `colcon`-built
and loadable (`RMW_IMPLEMENTATION=rmw_tracer`), so progress is always testable. One
TU per concern (mirroring `rmw_cyclonedds`); every function not yet implemented
returns `RMW_RET_UNSUPPORTED` so the library always links.

| Phase | TUs | Milestone (what works end-to-end) |
| --- | --- | --- |
| **R0 — loads** | `identity.c` (done), `init.c` (`rmw_init`/`shutdown`/`init_options`), `serialization.c`, plus an `unsupported.c` returning `RMW_RET_UNSUPPORTED` for the rest | `rmw_tracer` loads; `ros2 doctor` sees it |
| **R1 — pub/sub (copy path)** | `node.c`, `publisher.c` (`rmw_publish` → `graph.write(path, VALUE=CDR)`), `subscription.c` (`rmw_take` pops the ring, copies out), `wait.c` (`rmw_wait` over graph `await` + guard conditions) | a `talker`/`listener` pair over `rmw_tracer` |
| **R2 — zero-copy (the edge over `rmw_zenoh`)** | loaned-message TUs: `rmw_borrow_loaned_message`/`rmw_publish_loaned_message`/`rmw_take_loaned_message`/`rmw_return_loaned_message` | a `view_t` **is** the loaned message — no copy. This is the **`inproc-borrow` path the bench shows beating zenoh** (flat 80 ns @ 8 KB); intra-host SHM = `mem_shared`. |
| **R3 — QoS + graph** | `qos.c` (`rmw_qos_profile_t` → the subscription's packed `delivery_policy` + owner-side `vertex_policy_t::retention`; `reliability` maps onto a carrier that nothing reads — the pressure arm is declared at the receiving vertex, so `rmw_tracer` sets it there, not on the subscription (§QoS); `deadline`/`liveliness`/`lifespan` unmapped — see [QoS](#qos-there-is-no-settings-to-map-onto)), `graph.c` (`rmw_get_node_names`, graph guard conditions via `:children[]`) | reliability/durability ride the subscribe; `ros2 topic list` works |
| **R4 — services/actions** | `service.c`, `client.c` (request/response path pairs) | services; actions compose on top |
| **R5 — transport differentiators** | wire `rmw_tracer` to libtracer transports | ROS over **CAN/UART** (header-elided, [ADR-0022](../../../../docs/adr/0022-transport-framing-modes-elided-full-tlv-advertise.md)); ROS into **GPU memory** ([mem_cuda](../../../../docs/adr/0024-mem-cuda-gpu-backend-heterogeneous-rope.md)); high-rate topics over **scatter-gather composition** (`send(iov)` — see [Performance](../../../../docs/performance.md)) |

Each phase is validated in the `ros:jazzy` (and `nvidia/cuda` for R5) Docker images
via `tools/build-ros.sh`, never in CI (no ROS/GPU on the runners).

## Files

- `package.xml`, `CMakeLists.txt` — the ament package (build with `colcon build`).
- `src/rmw_tracer/identity.c` — the implementation-identifier / serialization-format
  entry points (the first real TU; build-verified).
- `src/rmw_tracer/*.c` — the remaining entry points per the phased plan above,
  written against the ROS 2 distro's `rmw` headers (one TU per RMW concern).
