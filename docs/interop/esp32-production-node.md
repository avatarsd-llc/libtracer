# ESP32 node profile

A node that runs libtracer as its **primary communication stack** on an ESP32-class
MCU is a **bounded reactor**: every resource the graph plane touches is an injected,
fixed-capacity pool declared at init, and overload is answered as backpressure
rather than as an allocation failure — §1 names the sites where that is not yet
true. Where the
[custom-device guide](custom-device.md) says *what* a device exposes, this page says
how to run it within an MCU's RAM, flash and task budget.

The compile-tested starting point is the bundled
[`full_node` example](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/platform/esp-idf/examples/full_node)
(`cpp/platform/esp-idf/examples/full_node`); this page is the hardening layered on
top of it.

---

## 1. The node profile: a bounded reactor

On a single-core MCU there is no second core to absorb a leak — the heap watermark
only ever ratchets down. So the whole graph plane draws from storage the application
owns and sized, and reports exhaustion by value.

The one-slab recipe
([ADR-0039 — pmr memory model](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0039-pmr-memory-model-host-aligned-allocation.md),
[ADR-0042 — refcounted receiver seam](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0042-refcounted-receiver-seam-view-delivery.md)):

```cpp
/** @brief One static slab feeds the RX pool and the link source — nothing grows at runtime. */
static std::byte g_slab[14 * 1024];

// Front region: the RX segment pool. The receive seam is a mem_backend_t like
// the other two and carries the same thread-safety obligation — every endpoint
// allocates on its own receive thread, and a delivered segment reclaims on
// whichever thread drops the last reference — so it takes a SYNCHRONISED pool,
// never a bare pool_t. On this single-core target that is the interrupt-disable
// policy (#770); a spinlock would let a high-priority task spin on a lock its
// lower-priority holder cannot release.
tr::mem::critical_pool_t rx_pool{std::span<std::byte>(g_slab, kRxRegion), 1536};
// ... transport_vertex_t net{graph, router, "/net", &rx_pool};

// There is no pmr region: no core seam takes a std::pmr::memory_resource any more.
// The graph takes ONE tr::mem::block_source_t (below) and builds its containers over it.
//
// The FAILABLE seams: everything a PEER can provoke — the terminus decode arena and
// the router's receive path — draws from one, and reports exhaustion by value
// instead of throwing (ADR-0065). Leaving them unset draws from the graph's source.
//
// `blocks` is the per-child RX source (see the warning below: give each receive
// thread its own).
//
// The BYTE-BUFFER seams fwd_router_t's `flat` and `egress` are left unset, so they
// take the graph's backend over `graph_src` (#3486); the warning below says why a
// BARE pool_t is never what that source may be (both are reached from several
// threads). They may take a critical_pool_t of their own, sized from what this node
// actually stores.
//
// `link_blocks` is ONE source shared by the whole router (it feeds the NAME->link
// demux chunks) and therefore takes a locking policy — it is touched only when a
// link is registered, which is the "wiring frequency" case `sync_mutex_t` is for.
static tr::mem::size_class_t link_classes[12];
static tr::mem::pool_source_t<tr::mem::sync_mutex_t> link_blocks{link_region, link_classes};
//
// ... graph_t graph{graph_src};  // one tr::mem::block_source_t, or default-constructed
// ... fwd_router_t router{graph, {.link_src = &link_blocks, .rx = &blocks}};
```

`cpp/platform/esp-idf/examples/full_node` is this recipe as running code: two slab
regions (RX pool / link source) and a self-proof that prints the link
source's own census (bytes used, size classes used, blocks overflowed), so the sizing above
is a number to check against your own node rather than one to copy.

Those all reach the ONE injection point of `graph_t`'s constructor
(`cpp/core/include/libtracer/core/graph.hpp:graph_t::graph_t(mem::block_source_t&`): since
[#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1 the graph takes a single
`tr::mem::block_source_t` and builds the pmr resource and the value backend over it internally,
so a device recipe sizes one slab where it used to wire four arguments. Beside it are the
**four** of
`fwd_router_t`: the failable `link_src` source its long-lived link state draws from, the
failable `rx` source, the `flat` byte backend its rope flattens draw from, the
`egress` byte backend the terminus reply head draws from, and the `retained`
source a remote SUBSCRIBE's one life-of-the-subscription block draws from
(`cpp/core/include/libtracer/core/fwd_router.hpp:router_planes_t`, the `router_planes_t` aggregate; `egress` is #795 / ADR-0074,
`retained` is #1610 and defaults to `link_src` when un-injected, #2875).
Each is its own injection because each one's live set is governed by a different
quantity — threads inside the router, replies in flight, flattens in flight, and
the subscription population respectively — and a slab is sized against that
quantity, so a shared seam silently re-scopes it. A plane left unset takes the graph's
source (`graph_t::net_source()`, and `graph_t::net_backend()` for the two byte backends,
#3486), so a node whose one root is sized for all of them names none.
`link_src` was a `std::pmr::memory_resource` until #603 defect 1 — it could not
stay one, because a peer's frame reached it (the since-retired `ADVERTISE`) and
pmr reports exhaustion by throwing. The full set of
build-time and injected bounds is catalogued in
[the configuration space](../design/config/00-configuration-space.md); the failure
semantics of the third seam are in
[failable allocation and backpressure](../design/allocation-and-backpressure.md).

:::{warning}
**Do not point `value_backend` or `flat` at a bare `tr::mem::pool_t`.** Both are
`mem_backend_t` seams, and an injected `mem_backend_t` MUST be thread-safe
([ADR-0060 — LKV copy store](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0060-lkv-copy-store-injected-value-backend.md)
§2): a `segment` self-routes its reclaim on whichever thread drops the last reference,
which is not in general the thread that allocated it. `flat` adds a second reason —
three of the router's four flatten sites run on a transport child's **receive** thread
(several children receive concurrently) and the fourth runs on the **writer** thread
inside the remote-delivery fan-out. `pool_t`'s free list is a plain `std::size_t` head
and count with no lock and no atomic, so two threads can be handed the same slot and a
stored value aliases onto an outbound frame.

The synchronised pool this target needs **is built**:
`synchronized_pool_t<Sync>` (`cpp/core/include/libtracer/core/mem_pool.hpp:synchronized_pool_t`) keeps `pool_t`'s
bounded slab and makes the critical section a compile-time policy, chosen as an
[ADR-0047 — build-time closed module sets](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0047-build-time-closed-module-sets-compile-time-seams.md)
§2 module-set trait, because the target knows its concurrency model at build time
([ADR-0068](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0068-build-configuration-is-plain-cpp-config-header.md)).
`tr::mem::synchronized_pool_t<>` over the HOST guard is the multi-core host pairing — wrong
here, where a lower-priority task holding the lock cannot run while a higher-priority task
waits on it. **`tr::mem::critical_pool_t`** (`libtracer/platform/critical_pool.hpp`, shipped by the
ESP-IDF component because it needs FreeRTOS headers) is the interrupt-disable pairing
ADR-0060 §2 names, and it is what a C6 injects — at the receive seam above, and at
`value_backend` / `flat` if you want those bytes in the slab too. It is opt-in
construction: no seam defaults to a pool, and `heap_backend()` (thread-safe) remains the
default at all three.

What is still **not** safe is the bare primitive: `transport_vertex_t`'s `rx_backend` is
handed unchanged to every endpoint, each endpoint allocates on its own receive thread, and
a delivered segment reclaims on whichever thread drops the last reference — a bare
`pool_t` there is the identical race the two byte seams have. The bundled `full_node`
example wires the synchronised pool through a per-target platform TU
(`main/platform.hpp`'s `rx_backend()`: `critical_pool_t` on a chip, `synchronized_pool_t<>` on the
`linux` host target), which is the same recipe in the form an example that builds for two
targets can take.
:::

Keeping `flat` on the heap means every rope flatten on the forward **and** terminus paths
sits outside the node's slab bound — the
cold bus-name rejection flatten and the per-delivery egress one, plus
the terminus resolver's rope-tier flattens one call below `resolve_terminus_rope`
(`view_node::ensure_cache`, `view_node::own_wire` — both of its branches, so a
peer cannot escape the bound by sending a payload that happens to land contiguously) and, since
#801, the span tier's `arena_node::own_wire` (which is what this node's synchronous CAN/UART
children actually take, since they deliver contiguous spans rather than ropes), all of which
the router reaches by handing `flat` to its `op_resolver_t`. Two caveats remain, so
the bound is not read wider than it is: `flat` bounds the flattened and copied *bytes*, not
the frame builds beside them, and not the terminus arena — that is `blocks`. And the
terminus **reply head segment** is not `flat`'s either: since #795 it draws from the router's
own `egress` injection (ADR-0074), defaulting to the global heap, so a node that wants it in
the slab must point `egress` there too — leaving it defaulted is a live allocation on both
tiers outside the bound. Its *failure* half was always answered by value: a refused head
degrades to an addressed `BACKPRESSURE`, never an abort.

:::{warning}
Do **not** reach for `tr::mem::bump_source_t` as `blocks`. It is scope-lifetime only:
a bump block is never reclaimed, so a long-lived bump seam fills monotonically and
then refuses every frame. An 8 KiB bump source wired as a router's `rx`, decoding a
53-byte FWD, served **six frames and rejected the next 194**
([ADR-0067 — bounded recycling source](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0067-bounded-recycling-source-and-per-owner-topology.md)
§1; the same figure is carried on the type at
`cpp/core/include/libtracer/core/mem_source.hpp:bump_source_t`). A frames-served count without the
payload size is not a measurement — 194 rejected 53-byte frames is a different fact
from 194 rejected 1 KiB frames.

Use `tr::mem::pool_source_t`, which recycles.
:::

`pool_source_t` takes the slab **and** a caller-owned span of `size_class_t` slots
(`cpp/core/include/libtracer/core/mem_source.hpp:pool_source_t::pool_source_t(std::span<std::byte>`), so both bounds belong to the caller
rather than to the library
([RFC-0006 — resource-bounded nesting depth](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0006-resource-bounded-nesting-depth.md)):

```cpp
// One region of the slab, plus a class table sized from what this node actually draws.
static tr::mem::size_class_t ctl_classes[8];
static tr::mem::pool_source_t<> blocks{ctl_region, ctl_classes};
```

:::{warning}
**Give each transport child its own source; do not share one across receive
threads.** A shared free-list pool measured at roughly **a fifteenth of its own
single-thread rate** on a 12-core host while the platform heap scaled, and a
lock-free `[index | ABA-tag]` CAS does not fix it — it replaces one contended word
with the same word
([ADR-0060 — LKV copy store](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0060-lkv-copy-store-injected-value-backend.md)
erratum 1). Confirmed at the router's own RX draw by `bench_rx_source_topology`
(median of three 300 ms runs, 12-core / 24-thread host): the shared pool falls to a
**sixty-seventh** of its single-thread rate, 244 ns → 16,428 ns per thread, while a
per-child pool tracks the scaling heap across the sweep (ADR-0067 §3).

Pass the source per child instead — the bound then also becomes per-peer, so one
noisy link cannot starve another's decode:

```cpp
(void)router.attach_link("up", up_link, /*rx=*/&up_blocks);
```

A source shared at **wiring** frequency — a graph's `ctl`, or the router's
`link_src` — is fine with a locking
`Sync` policy (`tr::mem::sync_mutex_t` from `mem_source_sync.hpp`, or a target's own
interrupt-disable section). The policy is the `pool_source_t<Sync>` template parameter, defaulting
to `tr::no_guard_t`, which compiles to nothing.
:::

After a soak run, `classes_used()` says how many slots the node really needed and
`overflowed()` must read zero (`cpp/core/include/libtracer/core/mem_source.hpp:pool_source_t::classes_used`, `cpp/core/include/libtracer/core/mem_source.hpp:pool_source_t::overflowed`) — a
non-zero count means the class span is too small and blocks are being lost to the
slab.

Rules that follow:

- **Steady state allocates from the slab, not the global heap.** After init, an
  ESP-IDF heap trace shows libtracer flat.
- **Allocation failure must not abort.** ESP-IDF's default C++ `new` throws; under
  `-fno-exceptions` that lowers to `abort()`. The seams above are the mechanism for
  alloc-or-backpressure — drop the sample, count it, publish the counter (§6) — but the
  rule is **not yet met everywhere**: `try_reserve`'s throwing second step under
  concurrency (#850) still aborts on exhaustion. (It is the last of three. The CAN egress
  window table went in #1110 — `can_framing.hpp`'s `can_frame_at` now derives each window and
  allocates nothing — and the peer-driven label-table binds of #603 defect 1 went with the
  route handle itself, which chain delivery retired.) Price that one before shipping a `-fno-exceptions` image, and audit any
  path that calls throwing `new`; the full accounting is in
  [failable allocation and backpressure](../design/allocation-and-backpressure.md).
- **Size the pool from the transport, not from hope.** `udp_transport_t` sizes RX
  segments to `min(64 KiB, backend->max_segment_size())`, and to one byte past the link's
  `max_frame` within that; unset, `max_frame` is one MTU (`kDefaultMaxFrame = 1472`, #2132)
  (`cpp/links/udp/src/transport_udp.cpp:const std::size_t rx_cap =`; `kMaxDatagram = 65536` at
  `cpp/links/udp/include/libtracer/udp/transport_udp.hpp:udp_transport_t::kMaxDatagram`). Give the pool MTU-sized slots and
  datagrams arrive without a 64 KiB scratch buffer on a small thread stack.

## 2. Role composition and the transport RAM lever

**Transports, not the core, dominate idle RAM: each socket/CAN listener costs a
dedicated FreeRTOS task.** Budget stack + TCB ≈ **12 KB apiece** plus the transport's
own protocol buffers, and ~**24 KB** of idle RAM for a node that enables TCP-listen
"just in case" and CAN "because the silicon has it".

:::{note}
Those two figures are a **budgeting rule of thumb**, not a measurement — they carry
no named instrument or host. The 12 KB has a configuration basis rather than a
measured one: on ESP-IDF a `std::thread` is a pthread on FreeRTOS, so every recv
thread takes `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT`, which the bundled example
pins at `12288` (`cpp/platform/esp-idf/examples/full_node/sdkconfig.defaults`).
Right-size against real high-water marks per §4 rather than against this number.
:::

So compose per deployment role, and load nothing else:

| Role | Load | Do not load |
| ---- | ---- | ---- |
| Wi-Fi leaf publishing sensors | 1× WS **or** UDP listener | TCP-listen, CAN |
| CAN sensor pod | `transport_can` (TWAI link) | all socket transports |
| CAN↔IP gateway (forwarder) | CAN + one socket transport | the third transport |
| Bench/debug image | whatever is under test | a ship image is not a debug image |

Listeners are **config-created in-band**: a `SPEC{name, config}` write to the module's
creator endpoint `/net/<module>/conn` creates a connection. The universal keys are
`addr`, `kind`, `port`, `max_frame`, `backoff`, `connect_timeout` (`cpp/links/common/src/transport_vertex.cpp:parse_config`, read at `cpp/links/common/src/transport_vertex.cpp:if (const auto v = cfg.name("kind"))`);
there is no `type` pair and no `role` key, because the module segment in the path fixes
both the transport and the role. The created connection mounts and routes at
`/net/<module>/<name>`, the module **declared by the application** via `register_module`
(`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::register_module`) — declared-only per ADR-0073 §4, so an undeclared `(kind, role)` pair fails
creation with `SCHEMA_NOT_FOUND` (`cpp/links/common/src/transport_vertex.cpp:transport_vertex_t::module_for`). This is the surface
[RFC-0014 — creator endpoint, connection lifecycle and link liveness](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
specifies, and it is the only one: the single global `/net:children[]` catalog it
replaced was retired at S7, so a node built against this release writes
`/net/<module>/conn`.

Role composition is therefore deployment configuration, not a firmware fork — but the
*type set* compiled in is the flash and RAM commitment, so turn the component's
`CONFIG_LIBTRACER_TRANSPORT_*` modules down to the kinds the product ships (§7).

Budget for the plane itself: a full graph plane (codec, graph, router, one socket
transport) adds **tens of KB of idle heap** over a bare-metal firmware. That figure
is a hedged expectation, not a measurement. It is the cost of a real comms stack, not
a leak — reclaim RAM by shedding transports and retiring the ad-hoc stacks libtracer
replaces, not by shaving the core.

## 3. Single-core tuning

- **`CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES=4`** (menuconfig → libtracer;
  `cpp/platform/esp-idf/libtracer/Kconfig:48`). The stripe table is the only global
  mutable buffer libtracer links: `N * sizeof(vertex_stripe_t)` bytes of `.bss`
  reserved at link time, plus the same for the condvar table. Sixteen stripes suit a
  multi-core host — that is the default (`kVertexLockStripes = 16`,
  `cpp/core/include/libtracer/core/config.hpp:default_config_t::kVertexLockStripes`) — while a single-core chip reclaims RAM at
  **4**, the component's default on a single-core chip
  (`config.hpp:default_config_t::kVertexLockStripes`). Each stripe holds its FreeRTOS
  mutex inline (`tr::static_mutex_t`, #2454), so the table draws no heap: on esp32c6
  a stripe is 92 B plus a 16 B condvar, 432 B at 4 and 1,728 B at 16.
  `CONFIG_LIBTRACER_PARK_STRIPES` sizes the park table the same way, at 100 B a stripe.
- **Turn lwIP core locking on**: `CONFIG_LWIP_TCPIP_CORE_LOCKING=y` and
  `CONFIG_LWIP_TCPIP_CORE_LOCKING_INPUT=y` in `sdkconfig.defaults`. IDF's default sends every
  socket call to the tcpip task and back (2 task switches a call); with locking on, an inbound
  WebSocket frame costs about 1 switch instead of about 9 [est]. The component README's
  *Recommended sdkconfig* section gives the counts per path.
- **Pin task priorities deliberately**: transport RX threads just below the
  application's control loop. Publish cadence belongs to the producer; no throttling
  exists in the library.
- **ISR handlers enqueue, they do not dispatch.** The TWAI RX callback runs in ISR
  context and only enqueues; dispatch happens on the task that drives the wait module. An
  application apply seam
  that does real work defers likewise rather than running inside a transport thread's
  delivery path.

## 4. Task-stack sizing

**Size stacks from stressed high-water marks, never idle ones.** A stack that reads
40 % free at idle can overflow on the first deep path. ESP-IDF's HTTP server task
takes its stack from `httpd_config_t.stack_size`, which `HTTPD_DEFAULT_CONFIG()`
leaves at **4096 B** — enough for plain request serving. libtracer's WebSocket server
runs on the application's task that drives the node's wait module, so that task's stack
carries the deep WS send path. Right-sizing means running the device at its boundary (max
peers, churn of subscribe/unsubscribe, biggest frames, OTA in flight), then reading
`uxTaskGetStackHighWaterMark` per task and adding margin. Publishing the census as
vertices (§6) makes every later soak test re-check it.

**A stack size is configuration: keep every override in versioned
`sdkconfig.defaults`.** An override that lives only in a local `sdkconfig` reverts on
a clean checkout, and the regression reappears weeks later on someone else's machine.

```ini
# sdkconfig.defaults — stack sizes are product decisions, not local state
CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192
CONFIG_HTTPD_TASK_STACK_SIZE=8192   # if the node runs esp_http_server
```

`CONFIG_ESP_MAIN_TASK_STACK_SIZE` is an upstream ESP-IDF symbol (IDF default 3584).
`CONFIG_HTTPD_TASK_STACK_SIZE` is **not** — no such symbol exists in ESP-IDF, whose
httpd stack is the runtime `httpd_config_t.stack_size` field. A product that wants
the httpd stack under version control declares the symbol in its own
`Kconfig.projbuild` and assigns it into the config struct before `httpd_start`; the
`sdkconfig.defaults` line above is then the versioned record of that decision. Set
without the project-side symbol, the line is inert.

## 5. Network behavior under pressure

- **An oversized or unsendable frame is that frame's problem, not the session's.**
  Drop the one delivery and count it; never tear down a peer's session because one
  fan-out payload did not fit. A session drop turns one slow subscriber into a
  reconnect storm.
- **Egress is gather, not copy.** The rope-to-wire path lowers to an iovec `sendmsg`
  (`cpp/platform/blocks/posix-sockets/src/posix_endpoint.cpp:stream_endpoint_t::write_all_iov`,
  written by `cpp/platform/blocks/lwip-sockets/src/socket_send_lwip.cpp:socket_send` on a
  chip; the TCP assembly is at `cpp/links/tcp/src/transport_tcp.cpp:prefixed_iov_t`). lwIP provides
  `sendmsg`, but takes only the flags `MSG_DONTWAIT` and `MSG_MORE`, so the chip's socket write
  passes no other. Do not flatten payloads before send; the only legitimate flatten is a
  substrate boundary DMA cannot span.
- **Backpressure beats buffering.** Where a node buffers for a slow subscriber, the
  buffer is bounded and newest-wins. An unbounded egress queue on a 512 KB-RAM chip
  is a crash with extra steps.
- **A tcp dial never blocks the calling task, and lwIP keeps an abandoned connect's socket.**
  The connect completes on the node's wait. One the network never answers is abandoned by the
  application's `sweep(now, deadline)`. lwIP cannot shut a connect in flight down, so the
  abandon does not end the socket. It does close the link for libtracer at once: the link-down
  is reported, and later sends are dropped and counted. The socket itself lingers until lwIP's
  own connect retries (`TCP_SYNMAXRTX`) run out, and is closed then, with no second report.
  Budget that socket against `CONFIG_LWIP_MAX_SOCKETS` while it lingers.
- **Give a UDP link a receive mailbox that holds a whole burst**:
  `CONFIG_LWIP_UDP_RECVMBOX_SIZE=16` in `sdkconfig.defaults`. ESP-IDF's default mailbox holds
  6 datagrams, and lwIP drops a datagram that arrives while it is full, so a burst of 8 lost 2.
  At 16, the board run of 2026-12-26 on the image built in CI run 51844443874
  (8b-client-burst-lan-mbox16) passed 160 of 160 bursts of 8 on a C6 UDP link, with no stall and
  1.05 to 1.15 wakes per burst. Its TCP and WebSocket arms, which the setting does not affect,
  were the controls and passed 160 of 160 too. Each slot is a pointer, so 16 slots take 64 B per
  UDP socket, 40 B more than the default (computed from the slot size, not measured).
  `full_node`, `concepts/one_link`, `concepts/noise_link` and `delivery_bench` set it.
  #3308 (open) plans a receive path that lends the pbuf to dispatch. If it lands as a raw-API
  `udp_recv` callback, that path has no mailbox to size; a netconn path keeps this one. Until
  then every UDP link reads through a socket and needs this setting.

## 6. Observability vertices

Everything a soak test needs is readable — and subscribable — through the node
itself, described via `:schema` like any other data
([interoperability](../interoperability.md)):

```text
/system/
├── heap/free          u32 bytes — current free heap
├── heap/min_free      u32 bytes — lifetime low-watermark
├── tasks/<name>/hwm   u32 bytes — per-task stack high-water mark
└── drops/<counter>    u32 — backpressure counters (WS drops, pool exhaustion, …)
```

The backpressure counters come from `graph_t::delivery_drops()`
(`cpp/core/include/libtracer/core/graph.hpp:graph_t::delivery_drops`), which snapshots four per-cause totals —
`no_target`, `denied`, `out_of_memory`, `fan_out_truncated` (`graph.hpp:graph_t::delivery_drops`). Each
counts shed **deliveries**, not events, so a fan-out shed whole under memory pressure moves
them by its width. `denied` counts an `:acl` refusal on every plane — a local API write, a
`FWD{WRITE}` terminus and a subscription edge alike (#1068) — so on a
node whose vertices carry ACLs it is the signal that a peer is writing where it may not, and
a peer whose grant was revoked shows up here rather than as a link that simply went quiet.
They are counted and
never enforced: nothing in the library reads them, so the deployment decides what to
alarm on. The loads are individually relaxed rather than one atomic snapshot,
so their useful reading is "is this growing", not an instant total.

The `min_free` trend under stress is the most predictive health signal a fleet
dashboard can watch; per-task HWM vertices make §4's re-check a `read` rather than a
JTAG session.

## 7. ESP-IDF build-system rules

- **A `CONFIG_*`-gated `PRIV_REQUIRES` never propagates** — component requirements
  resolve before Kconfig runs. Gate **SRCS** on `CONFIG_*`, keep REQUIRES
  unconditional, and keep a CI job building each Kconfig-gated TU.
- **A new core source goes into its group in core's one source list**
  (`cpp/core/cmake/libtracer_sources.cmake`), which `cpp/core/CMakeLists.txt` and the component
  both include, so the chip build cannot fall behind the host build.
  `tools/check_source_list.py` fails CI when a source is in no group, a build names a
  source directly, or the PlatformIO deny-list disagrees with the groups.
- **Platform TU selection is a build-system concern, not an `#ifdef`.** Chip targets
  compile `twai_link.cpp` plus a SocketCAN stub; the `linux` target compiles real
  SocketCAN and no TWAI (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:if(CONFIG_LIBTRACER_TRANSPORT_CAN)`).
  Extend that pattern rather than adding macros.
- Build with `-fno-exceptions -fno-rtti` and treat any throwing construct on the
  delivery path as a defect (§1).

## 8. Flash layout

- **Two OTA app slots plus rollback** (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`): a
  new image confirms itself healthy or the bootloader reverts.
- **Web assets ship in a dedicated data partition**, not inside the app image — a UI
  change then does not burn an app slot, and the app image stays under the slot
  ceiling. The staleness footgun: a partition flashed once and forgotten serves last
  month's UI against this month's firmware, so the asset write belongs to the same
  release step as the app OTA.
- Expect the graph plane to be roughly **flash-neutral-to-negative** against the
  ad-hoc stacks it replaces — protocol handlers, bespoke framing, glue. The codec and
  graph cost is offset by the deleted legacy; whether the net is negative on a given
  product depends on how much legacy actually goes away.

## 9. Validation procedure

Measurements of an embedded node are only comparable under these conditions:

1. **The config is pinned before comparing.** Idle-heap deltas between two images
   mean nothing unless both `sdkconfig`s are diffed; config drift reads as a code
   regression.
2. **Baselines are rebuilt, not inherited.** The label on an already-flashed board
   is not evidence of what it is running; flash both images in the same session.
3. **Churn is the test.** Hundreds of rounds of subscribe/unsubscribe, create/delete
   and connect/disconnect while publishing at rate. Crashes live in the churn path,
   not the steady state.
4. **Numbers are banked from the boundary.** Min-free heap and per-task HWM are read
   *after* the stress run (§6), on the shipping image, with the shipping transport
   set (§2).

---

## Bring-up order

```text
boot ─► NVS/config ─► one-slab init (§1) ─► graph_t + vertices + :schema tables
     ─► fwd_router + transport_vertex (catalog: only the kinds this role ships, §2)
     ─► register_module per (kind, role) this role uses — mints /net/<module>/conn
     ─► /net/<module>/conn SPEC writes create the role's listeners
     ─► observability vertices registered (§6)
     ─► owner loop: sample hardware ─► write vertices (fan-out) ─► feed watchdog
```

A node built to this profile runs libtracer as its primary stack in a few tens of KB
of RAM, degrades under overload by dropping *data* rather than *sessions or uptime*,
and exposes everything an integrator — or a fleet dashboard, or a stranger's coding
agent — needs through the same three verbs and `:schema` as every other libtracer
device.

Related reading: [building a custom interoperable device](custom-device.md) for what
a device exposes, [failable allocation and
backpressure](../design/allocation-and-backpressure.md) for the semantics of the
`ctl` seam, and [the configuration
space](../design/config/00-configuration-space.md) for the full set of build-time
knobs and injected bounds.
