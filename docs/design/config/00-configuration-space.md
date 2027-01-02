# The configuration space

> **Scope:** the build configuration of the C++23 reference implementation under
> [`cpp/core/`](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/core/) — which knobs exist, what each costs on a given target, and
> which constants are not knobs. **Not the standard:** the [spec](../../spec/v1.md) constrains
> bytes on the wire, not build systems, and a second implementer needs none of this. Every
> number here is a measurement with its target and flags named. Standard-level companions:
> [`../../reference/10-module-catalog.md`](../../reference/10-module-catalog.md) for module
> responsibilities, [`../../reference/12-deployment-profiles.md`](../../reference/12-deployment-profiles.md)
> for which combinations serve which deployments.

## Framing

A libtracer node is not one artifact with runtime switches. It is **a chosen set of modules,
sized for one target**, and both choices are made at build time. That is a deliberate
consequence of serving two targets that share no sensible middle: a single-core
microcontroller with tens of kilobytes of RAM, and a many-core host. A runtime flag would
force both to carry the other's cost.

The configuration space therefore has exactly three kinds of axis, and no fourth:

| axis kind | what it selects | mechanism |
| --- | --- | --- |
| **module set** | which translation units compile at all | CMake `option()` / Kconfig — a dropped module leaves neither code nor a symbol. One module, `kBusLinks`, has no TU of its own and is stated in the config header instead — see *The one module that is not a TU list*, below; one, `kSelfHealLinks`, needs both a switch and a member — see *The module that is BOTH*, below |
| **buffer sizes** | how big the fixed tables are | `inline constexpr` in one hand-written header |
| **policy types** | which implementation of a named seam is bound | `using` alias in the same header |

All three are **plain C++ or build-system state — never a preprocessor feature macro**
([ADR-0068 — build configuration is plain C++](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0068-build-configuration-is-plain-cpp-config-header.md)).
A knob is a constant or an alias, so a wrong value is a compile error in the build that set it
rather than a silent behavioural fork between translation units.

The sizes and policies are members of **one named type**, `default_config_t`
(`cpp/core/include/libtracer/core/config.hpp:default_config_t`), bound once by `using config_t = default_config_t;`
(`cpp/core/include/libtracer/core/config.hpp:config_t`). An application declares its own by inheriting and overriding what differs (`cpp/core/include/libtracer/core/config.hpp:struct my_node_config_t : default_config_t {`):

```cpp
struct my_node_config_t : tr::graph::default_config_t {
    static constexpr std::size_t kCacheLineBytes = 0;   // single-core: no false sharing
};
using config_t = my_node_config_t;
```

Inheriting means a knob added later does not break the preset — it inherits the new default
rather than failing to compile. The rest of the library names the derived spellings re-exported
below the traits type (`cpp/core/include/libtracer/core/config.hpp:config_t`), each of which is exactly its traits member, so introducing
`config_t` moved no call site.

It is **bound once, not threaded as a template parameter**, and
[ADR-0070 — configuration is a named traits type](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0070-configuration-is-a-named-traits-type.md)
records why with measurements: a parameter produces byte-identical machine code, so it buys no
latency; its one unique capability — two configurations in one binary — would fork the
process-global stripe and hazard tables and so cost the RAM the configuration exists to save;
and an app-declared traits type cannot reach the library's out-of-line translation units anyway.

## The delivery mechanism

One header, `<libtracer/core/config.hpp>`, carries every size and policy. It is **ordinary
hand-written C++** and the only place a default is spelled — a consumer with no build-system
participation at all (a raw `-Icore/include` compile, a vendored source drop, the Cortex-M0
footprint gate) gets stock settings and builds.

A target that wants non-default values supplies an **override fragment**,
`libtracer/config_override.hpp`, earlier on the include path. `config.hpp` picks it up
automatically and uses the `config_t` it binds. One file per build is what makes a size
agreement impossible to break: a bare `-D` set on some TUs and not others would be an ODR
violation the linker is not obliged to notice.

The fragment **inherits** `default_config_t` and states only what differs:

```cpp
// libtracer/config_override.hpp
namespace tr::graph {
struct esp_config_t : default_config_t {
    static constexpr std::size_t kCacheLineBytes = 0;
};
using config_t = esp_config_t;
}  // namespace tr::graph
```

That inheritance is why there is no drift gate any more: a knob added to `config.hpp` reaches
every override with its new default, because no override restates the knobs it does not change.
Earlier revisions generated the whole header from a CMake template and byte-compared a default
render against the checked-in copy — a gate that existed only because the defaults were spelled
twice ([ADR-0068 §Erratum 1](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0068-build-configuration-is-plain-cpp-config-header.md)).

The consequence worth stating plainly: **the values are chosen by whoever builds libtracer's
sources.** For every real integration path that is the application's own build — the ESP-IDF
component, PlatformIO, a `FetchContent`/`add_subdirectory` CMake consumer — so an application
sets its own values. A consumer linking a *prebuilt* libtracer archive gets the values that
archive was built with; changing them means rebuilding it.

## The module set

Selection is by **which sources compile**, not by conditional compilation inside them. A
disabled transport contributes no TU and no registration call, so nothing in the image
references it. Every option defaults ON — modularity is opt-*out*, so the default build is a
full node.

| CMake option | module | ESP-IDF counterpart | what dropping it removes |
| --- | --- | --- | --- |
| `LIBTRACER_NET_PLANE` | FWD routing plane (`op_resolve`, `fwd_router`, `transport_vertex`) | none — the component has no counterpart | inter-node forwarding; a pure in-process graph still works |
| `LIBTRACER_TRANSPORT_TCP` | `tcp_transport_t` (`libtracer_tcp`) | `CONFIG_LIBTRACER_TRANSPORT_TCP` | — |
| `LIBTRACER_TRANSPORT_UDP` | `udp_transport_t` (`libtracer_udp`) | `CONFIG_LIBTRACER_TRANSPORT_UDP` | — |
| `LIBTRACER_TRANSPORT_HTTP` | `http_server_t` (`libtracer_http`) | compiled with the WebSocket halves | the WebSocket module, which needs it |
| `LIBTRACER_TRANSPORT_WS` | `transport_ws_*` (`libtracer_ws`) | `CONFIG_LIBTRACER_WS_CLIENT` and `CONFIG_LIBTRACER_WS_SERVER`, one per half (see below) | — |
| `LIBTRACER_TRANSPORT_CAN` | `transport_can` + its platform link (`libtracer_can`) | `CONFIG_LIBTRACER_TRANSPORT_CAN` | — |
| `LIBTRACER_WITH_QUIC` | `libtracer_quic` + `libtracer_webtransport`, linux platform modules (need msquic) | none | off by default |

`LIBTRACER_WITH_CUDA` is **gone** (#1381): the GPU backend is a linux platform module with its
own CMake project, `cpp/platform/linux/cuda/`, so "do I want it" is answered by whether you
configure that directory and link `libtracer_cuda` — not by a core option, and not by a compile
definition that used to reach every consumer TU of a CUDA-enabled build. It plugs into core through
`tr::mem::register_device_backend`, the memory layer's mirror of `register_transport_type`.

The always-compiled core is the L2/L3 wire codec, the L0/L1 substrate, `path`, and the L4
graph runtime. See [10-module-catalog.md](../../reference/10-module-catalog.md) for what each module is
responsible for and [12-deployment-profiles.md](../../reference/12-deployment-profiles.md) for the profiles
these combinations serve.

Each link option builds its link module (#3254), a folder under `cpp/links/` and a target of its
own; `libtracer` links every module the build makes. The socket links sharing one dependency
(`posix_endpoint`) is handled by the build, not by the modules: it compiles into
`libtracer_platform` when *any* of them is on.

**One pair, one or two options.** `LIBTRACER_TRANSPORT_WS` names the WebSocket *module*: core's
`ws_client_transport_t` and `ws_server_transport_t`, the built-in `ws_dial` and `ws_listen`
kinds, on lwIP's sockets on a chip (#2816 one WebSocket dialer, #2152 WebSocket server on lwIP).
The ESP-IDF component splits it into two options, `LIBTRACER_WS_CLIENT` (default on) and
`LIBTRACER_WS_SERVER` (default off), so a node builds only the half it uses. This is still
selection-by-which-TU-compiles, the same rule as `socketcan_link.cpp` versus its stub. See
[the ESP-IDF integration README](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/platform/esp-idf/README.md).

### The one module that is not a TU list — `kBusLinks`

Every module above is selected by which sources compile. The **bus** module — ADR-0044's
peer-named addressing tier: a mount's bus shape, per-peer resolution, in-band peer enumeration,
the peer-named receiver and the two peer-lifecycle notifiers — cannot be, and is the deliberate
exception ([#375](https://github.com/avatarsd-llc/libtracer/issues/375)). Whether a `tcp` or `ws`
*listener* is peer-named is a **wiring-time** choice made inside a TU that a bus-less target still
compiles for its point-to-point half, so there is no file to leave out. It is therefore stated as
a configuration member, `kBusLinks`, and reached through one gate, `tr::net::bus_of`, so the
closure is a compile-time fold at every consumer rather than a run-time branch. Measured on rv32
(`-Os -fno-exceptions -fno-rtti`, GCC 15.2, per-TU `.text`), binding it `false` removes 1,400 B
from `fwd_router.cpp` and 678 B from `transport_vertex.cpp` — 2,078 B of flash, 0 B of `.bss`, because
the tier is code and per-instance state rather than a static table. **`false` is the default since
v0.17.0** ([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670)): the lean choice, so a
node that needs the tier opts in (`kBusLinks = true`; ESP-IDF `CONFIG_LIBTRACER_BUS_LINKS`).

Closing it is a **refusal, never a silent downgrade**. A `peer_named=true` listener SPEC is
answered `TYPE_MISMATCH` (permanent — no retry grows a build a bus facet), a directly-constructed
peer-named listener reports `ok() == false`, and compiling `LIBTRACER_TRANSPORT_CAN` — a bus by
construction — is a `static_assert`. Serving such a configuration as flat would be worse than
either: the listener's own per-frame tier select would keep delivering peer-named into a sink the
router never installed.

### The module that is BOTH — `kSelfHealLinks`

The RFC-0014 §4 S5 link-liveness engine is the third shape, and the one this space did not have
before [#1470](https://github.com/avatarsd-llc/libtracer/issues/1470): it *does* have a TU of its
own (`cpp/links/common/src/self_heal_link.cpp`), so it is dropped by a build switch like every other module —
and it *also* needs a configuration member, because the one place it is minted sits inside
`transport_vertex.cpp`, a TU every net-plane node compiles. Without the member, dropping the TU
is a link error rather than a trim.

So it carries both, and they are held in step from opposite ends. `LIBTRACER_SELF_HEAL_LINKS`
(CMake) / `CONFIG_LIBTRACER_SELF_HEAL_LINKS` (Kconfig) decides whether the TU compiles;
`kSelfHealLinks` decides whether anything reaches it, folding the mint site and the four calls
into the engine away at compile time so the linker never pulls the archive member back in. The
ESP-IDF component drives both from the one Kconfig symbol, so they cannot disagree there; a core
build pairs them by hand, and `self_heal_link.cpp` opens with a `static_assert(kSelfHealLinks, …)`
that catches the mismatch in the direction a link error would not explain. The saving is the
reporter's C6 measurement: **4,336 B** of reachable `self_heal_link_t` symbols, **0 B** of
`.dram0.bss`. Both halves default OFF since v0.17.0
([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670), re-ruling #1548's default): an
opt-in turns the switch on AND binds `kSelfHealLinks = true`, which the core test build and
`cpp/bench/` do and the Kconfig symbol does in one step.

Closing it is a **refusal, never a silent downgrade**, on the same principle as the bus tier:
`register_transport_type` does not catalogue a `self_heal_dial` kind on such a build (so a `SPEC`
naming it answers `SCHEMA_NOT_FOUND`, and a debug build asserts at the registration), rather than
registering it with the trait cleared — which would bring the connection up eagerly, with no
redial and no liveness publishing, and say nothing. Today the whole question is latent: **no
in-tree kind sets `self_heal_dial`**, so the engine is unreachable on every stock target and the
knob is a pure saving until [#1548](https://github.com/avatarsd-llc/libtracer/issues/1548) flips
the built-in point-to-point kinds onto it.

### The required-modules footprint ceiling

The minimum-feature module set — `frame`, `tlv_arena`, `backend_set`, `mem_pool`, `mem_source`,
`rope`, `path` — targets **≤ 16 KiB of stripped flash** on
`arm-none-eabi-g++ -std=c++23 -Os -fno-exceptions -fno-rtti -mcpu=cortex-m0` with
`--specs=nano.specs` (`tools/cortexm0_footprint.py:REQUIRED_MODULES = (` for the module list, `tools/cortexm0_footprint.py:cxx_flags = [` for the
compile flags, `tools/cortexm0_footprint.py:"--specs=nano.specs"` for the link spec). One committed sentinel
measures against it: `tools/cortexm0_footprint.py`, driven by `.github/workflows/footprint-cortexm0.yml`
over the `cpp/core/tests/footprint/sentinel_node.cpp` fixture. A second tool, `tools/esp_size_gate.py`,
*reports* the component's flash and static-RAM contribution to the esp32c3/c6 **full-node** image
(all socket transports plus CAN — far more than the required modules) without setting a ceiling on
either: that image is one deployment's composition, not a budget the library owes, and a ceiling
there would constrain how thin a client this library can serve. Its numbers are published to the
job step summary and a `footprint-<target>` artifact, and reviewed run to run.

The Cortex-M0 sentinel is a hard gate (`--mode fail`, #2116): a node over 16 KiB reds the job.
It ran in warn mode while the node was over budget, which the slice-by-8 CRC-32C tables alone
explained: 7,168 B of the 8 KiB they took were the seven tables beyond the single one the
constant-evaluated CRC already carries. The sentinel's fragment now binds `kCrc32cSlices = 1` (below), the
NARROW choice, and the node measures under the budget; the library default stays slice-by-8. The per-translation-unit
attribution that found it is in the pull request that flipped the gate; the run-to-run record is
the `footprint-cortexm0` artifact series. The gate is a referee for
the compile-time doctrine
([ADR-0047 — build-time closed module sets](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0047-build-time-closed-module-sets-compile-time-seams.md) §5):
templating techniques are admissible exactly as far as it stays green, because it catches
type-erasure bloat and template-instantiation bloat alike.

## The sized and bound axes

Every knob is overridden the same way — as a member of the fragment's traits type. The column
below names the member; a knob the fragment does not state keeps the default beside it.

The **ESP-IDF column is that component's fragment**: it derives its knobs from its Kconfig
values and chip facts and writes them into a generated `libtracer/config_override.hpp`, listed
ahead of `cpp/core/include` on the component's include path. Everything the column calls *inherited*
is a knob the fragment does not state at all (#1244).

| knob | kind | default | ESP-IDF |
| --- | --- | --- | --- |
| `kVertexLockStripes` (`config.hpp:default_config_t::kVertexLockStripes`) | count | 16 | menuconfig `CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_VERTEX_LOCK_STRIPES ${CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES})`) |
| `kCacheLineBytes` (`config.hpp:default_config_t::kCacheLineBytes`) | padding width | 64 | derived from `CONFIG_FREERTOS_UNICORE`, not exposed (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:if(CONFIG_FREERTOS_UNICORE)`) |
| `kCrc32cSlices` (`config.hpp:default_config_t::kCrc32cSlices`) | table count | 8 — the portable CRC-32C fold's tables: slice-by-8 (8 KiB) or 1, the single 1 KiB Sarwate table a NARROW node binds (the Cortex-M0 sentinel does). Indicative host figure, one run: 1.1 / 2.3 / 2.2 GB/s at 64 B / 1 KiB / 16 KiB for 8, 0.33 / 0.40 / 0.44 GB/s for 1. A hardware-CRC CPU reads neither (#2116) | inherited — 8 |
| `kHazardReaderSlots` (`config.hpp:default_config_t::kHazardReaderSlots`) | count | 64 | inherited — unused on a chip, which binds the single-writer slot and never builds the domain |
| `kEdgePinSlots` (`config.hpp:default_config_t::kEdgePinSlots`) | count | 32 | set to 8 (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_EDGE_PIN_SLOTS 8)`) |
| `kParkStripes` (`config.hpp:default_config_t::kParkStripes`) | count | 8 — stripes in the park table `park_wait` / `park_wake` sleep on, each one mutex and one condition variable in `.bss`, about 100 B a stripe on esp32c6 (#2507); 0 only with a single-executor `sync_t` (#2596) | menuconfig `CONFIG_LIBTRACER_PARK_STRIPES`, 0 under `CONFIG_LIBTRACER_INLINE_SYNC`, 4 on a single-core chip and 8 otherwise (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_PARK_STRIPES ${CONFIG_LIBTRACER_PARK_STRIPES})`) |
| `kGuardStripes` (`config.hpp:default_config_t::kGuardStripes`) | count | 64 — locks in the host guard's stripe table, `kGuardStripes × kCacheLineBytes` of `.bss` (#1716); read only where `guard_t` keeps its default | inherited — read only on `linux`; a chip binds its own `guard_t` |
| `kInlineFanout` (`config.hpp:default_config_t::kInlineFanout`) | count | 8 — subscribers a publish snapshots on its own stack before it falls back to a wider frame; tuning, not a limit (#1708) | 2 on a chip, 8 on `linux` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_INLINE_FANOUT 2)`) |
| `kDeferredReleaseSlots` (`config.hpp:default_config_t::kDeferredReleaseSlots`) | count | 16 — retirements the QSBR domain holds while it waits for a grace period (ADR-0080) | inherited — 16 |
| `kQsbrParticipants` (`config.hpp:default_config_t::kQsbrParticipants`) | count | `kEdgePinSlots` — threads that may take part in the QSBR grace period at once (#1376) | inherited — follows `kEdgePinSlots`, so 8 |
| `kDeviceBackendSlots` (`config.hpp:default_config_t::kDeviceBackendSlots`) | count | 2 — `DEVICE`-space memory backends that may register a transfer hook (#1381) | inherited — 2 |
| `kPendingSlots` (`config.hpp:default_config_t::kPendingSlots`) | count | 8 — slots per chunk of the router's pending index: requests this node's own door may have outstanding at once, one word and one pointer each (8 B on rv32); one more is refused `BACKPRESSURE` by value (RFC-0030 §10.2, #1946) | inherited — 8 |
| `kPendingChunks` (`config.hpp:default_config_t::kPendingChunks`) | count | 1 — chunks of `kPendingSlots` the pending index may grow to, the first in the router and the rest drawn on demand from the link source; a WIDE build raises it (#1946) | inherited — 1 |
| `kBootEpochOptOut` (`config.hpp:default_config_t::kBootEpochOptOut`) | bool | false — a router must be given a `boot_epoch_t` that differs across boots; `true` lets a NARROW build use epoch 0 and gives up RFC-0030 §9.1's guarantee that a reply to a request made before a reboot cannot match one made after it (#1946) | inherited — false |
| `kParkEntries` (`config.hpp:default_config_t::kParkEntries`) | count | 1,024 — slots the graph's retire park may hold between two `graph_t::collect()` calls | menuconfig `CONFIG_LIBTRACER_PARK_ENTRIES`, default 64 (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_PARK_ENTRIES ${CONFIG_LIBTRACER_PARK_ENTRIES})`) |
| `kReadBudget` (`config.hpp:default_config_t::kReadBudget`) | count | 0 — off and compiled away; otherwise the READs one session may send in a run while another session reads, after which a READ is answered `BACKPRESSURE` (#2774) | menuconfig `CONFIG_LIBTRACER_READ_BUDGET`, default 0 (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_READ_BUDGET ${CONFIG_LIBTRACER_READ_BUDGET})`) |
| `kCanLearnedBindings` (`config.hpp:default_config_t::kCanLearnedBindings`) | count | 32,760 (8 × 4,095) — learned `id ↔ path` bindings one CAN link holds (#2203) | inherited |
| `kMaxVertexBytes64` / `kMaxVertexBytes32` (`config.hpp:default_config_t::kMaxVertexBytes64` / `config.hpp:default_config_t::kMaxVertexBytes32`) | RAM ratchet | 64 / 40 | the preset — deliberately not overridable |
| `kSizeClasses` (`config.hpp:default_config_t::kSizeClasses`) | size-class table | 81 rows: 16–128 B by 16, then eight per doubling to 64 KiB, then 64 KiB plus a 48 B segment header — the host slab pool's classes (#1777, #1990), and the static arena's where there is no slab pool (#1783) | inherited — the static arena's classes |
| `kSlabPool` (`config.hpp:default_config_t::kSlabPool`) | allocator choice | `true` — the host default root is a slab pool with value, table and net sub-pools (#1777); `false` makes it a static arena of `kArenaBytes`, with no heap (#1783) | `false`, the static arena (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:static constexpr bool kSlabPool = false`) |
| `kArenaBytes` (`config.hpp:default_config_t::kArenaBytes`) | size | 32,768 — the static arena behind the MCU default root, read only where `kSlabPool` is `false` (#1783); its free-list heads cover only the size classes no larger than it, and 0 compiles no arena at all and makes the platform heap the default root (`tr::mem::kHeapRoot`, #2090) | menuconfig `CONFIG_LIBTRACER_ARENA_BYTES` (0 via `CONFIG_LIBTRACER_DEFAULT_ROOT_HEAP`), 32,768 on a chip and 262,144 on `linux` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_ARENA_BYTES ${CONFIG_LIBTRACER_ARENA_BYTES})`) |
| `kRxMaxSegment` (`config.hpp:default_config_t::kRxMaxSegment`) | size | 16 MiB — the receive-source capacity of a heap-rooted build (`tr::mem::kHeapRoot`): the largest receive segment its default rx backend draws, which `heap_backend_t::max_segment_size()` answers there. A frame above it is a resource refusal, nothing is drawn and the peer is not told: a TCP link reads it past and counts `dropped_rx`, a UDP link refuses the datagram whole and counts `malformed_rx`, a WebSocket link's cap is the smaller of its `max_frame` and this value, so the frame is `malformed_rx` and the connection fails. Not a protocol limit; read nowhere else | menuconfig `CONFIG_LIBTRACER_RX_MAX_SEGMENT`, 32,768 (floor 2,048, above UDP's 1,472-byte default cap), read only with `CONFIG_LIBTRACER_DEFAULT_ROOT_HEAP` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_RX_MAX_SEGMENT ${CONFIG_LIBTRACER_RX_MAX_SEGMENT})`) |
| `kSlabBytes` (`config.hpp:default_config_t::kSlabBytes`) | size | 65,536 — the base slab | inherited — unused on a chip |
| `kSlabClassCap` (`config.hpp:default_config_t::kSlabClassCap`) | count | 2 — fully free slabs a class keeps | inherited — unused on a chip |
| `kThreadStackArenaBytes` (`config.hpp:default_config_t::kThreadStackArenaBytes`) | size | 0 — none; otherwise the static thread-stack region behind `tr::mem::stack_source()` on a build whose `kSlabPool` is `false` (#2288) | derived: menuconfig `CONFIG_LIBTRACER_THREAD_STACKS` (on a chip 1 when `CONFIG_LIBTRACER_TRANSPORT_CAN` compiles the TWAI link, else 0; 0 on `linux` or with the heap root) × (the pthread default stack + 640 B) (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:math(EXPR LIBTRACER_THREAD_STACK_ARENA_BYTES`) |
| `kLinkIoBytes` (`config.hpp:default_config_t::kLinkIoBytes`) | size | 0 — none, and `tr::mem::io_source()` is `tr::mem::net_source()`; otherwise a multiple of 64 bytes carved off the front of the static arena into the link I/O pool behind `tr::mem::io_source()`, the default of every link's `memory.io` and egress store, on a build whose `kSlabPool` is `false` (#3093). It is split between its size classes at build time (`kLinkIoCounts`), so no class can starve another; a draw wider than the largest class (`tr::mem::kLinkIoBlockBytes`) is refused. A WebSocket client masks a published value of any length through one block of it | menuconfig `CONFIG_LIBTRACER_LINK_IO_BYTES`, default 0 (off) (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_LINK_IO_BYTES ${CONFIG_LIBTRACER_LINK_IO_BYTES})`) |
| `kLinkIoCounts` (`config.hpp:default_config_t::kLinkIoCounts`) | table | all 0 — derived from `kLinkIoBytes` by `tr::mem::link_io_split`: the largest class is at most a quarter of the pool and each takes half of what the larger ones left (4,096 B: 4 × 64, 2 each of 128, 256, 512 and 1024); otherwise the blocks of 64, 128, 256, 512, 1024, 2048 and 4096 B, each at most 65,535, which add up to exactly `kLinkIoBytes` (`static_assert`) (#3505) | override fragment |
| `kUdpStackScratchBytes` (`config.hpp:default_config_t::kUdpStackScratchBytes`) | size | 0 — never; otherwise the largest `max_frame` a borrowing UDP link receives on its thread's stack (#2142) | inherited — 0 |
| `kMaxTlvBytes` (`config.hpp:default_config_t::kMaxTlvBytes`) | size | 16 MiB — the largest TLV `length` a header may declare; above it is `tr::frame::invalid` on every header. A NARROW build may lower it, never below `0xFFFF` | inherited — 16 MiB |
| `kPathChainBytes` (`config.hpp:default_config_t::kPathChainBytes`) | size | 40 — a path object's chain cache, in bytes of packed chain body (RFC-0030 §5.4) | inherited — 40 |
| `kWsPendingMaxMessage` (`config.hpp:default_config_t::kWsPendingMaxMessage`) | size | 4,096 — most a WebSocket server session not yet admitted may assemble as one message | menuconfig `CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE`, default 4,096 (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_WS_PENDING_MAX_MESSAGE ${CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE})`) |
| `kWsBusyUpgrade` (`config.hpp:default_config_t::kWsBusyUpgrade`) | flag | `false` — a WebSocket upgrade refused past `max_sockets` gets the busy response; `true` answers it 101, then a CLOSE of 1013 (#3414) | menuconfig `CONFIG_LIBTRACER_WS_SERVER_BUSY_UPGRADE`, default n (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_WS_BUSY_UPGRADE true)`) |
| `kWsSeal` (`config.hpp:default_config_t::kWsSeal`) | flag | `false` — a WebSocket link carries plain frames only; `true` compiles the seam the Noise link over a WebSocket needs (#2296) | menuconfig `CONFIG_LIBTRACER_WS_SEAL`, default n (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_WS_SEAL true)`) |
| `kCanMaxMessageBytes` (`config.hpp:default_config_t::kCanMaxMessageBytes`) | size | 65,536 — the longest message one CAN link reassembles (#2258) | inherited |
| `kCanRxInflightBytes` (`config.hpp:default_config_t::kCanRxInflightBytes`) | size | 2 × (65,536 + 1,024) — reassembly bytes one CAN link holds across its open groups (#2258) | inherited |
| `kWsAuthWindow` (`config.hpp:default_config_t::kWsAuthWindow`) | deadline | 10,000 — how long a WebSocket server session may stay pending, in the units of the `now` the application passes to `sweep`; the server reads no clock | menuconfig `CONFIG_LIBTRACER_WS_SERVER_AUTH_WINDOW_MS`, default 10,000 ms (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_WS_AUTH_WINDOW_MS ${CONFIG_LIBTRACER_WS_SERVER_AUTH_WINDOW_MS})`) |
| `acl_policy_t` (`config.hpp:default_config_t::acl_policy_t`) | policy type | `allow_only_policy_t` | inherited — the full policy is not selectable |
| `lkv_slot_t` (`config.hpp:default_config_t::lkv_slot_t`) | policy type | `single_writer_slot_t` | `single_writer_slot_t` on every chip, with `guard_t = tr::critical_guard_t`; inherited on `linux` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:if(LIBTRACER_SPIN_WAIT_SAFE)`) |
| `reclaim_policy_t` (`config.hpp:default_config_t::reclaim_policy_t`) | policy type | `reclaim_qsbr_t` on every target, a single-core RTOS included; `reclaim_strict_t` is the opt-out for NARROW bare metal with no preemption and no second core, and is independent of `lkv_slot_t` | inherited — every chip build runs FreeRTOS, which preempts, so it keeps QSBR |
| `guard_t` (`config.hpp:default_config_t::guard_t`) | policy type | `mutex_guard_t`, striped by `kGuardStripes` — the target's one critical-section type, around the LKV slot's swap and as the default `Sync` of `synchronized_pool_t` | `tr::critical_guard_t` on every chip; inherited on `linux` |
| `sync_t` (`config.hpp:default_config_t::sync_t`) | policy type | `std_sync_t` — the blocking mutex, shared mutex and condition variable (#2454); `tr::inline_sync_t` on a single-executor build (#2596) | `tr::static_sync_t` on every chip, `tr::inline_sync_t` under menuconfig `CONFIG_LIBTRACER_INLINE_SYNC`; inherited on `linux` |
| `fault_sink_t` (`config.hpp:default_config_t::fault_sink_t`) | policy type | `stderr_fault_sink_t` — where a setup-time sizing fault is reported before core aborts (#1885) | inherited |
| `frame_observer_t` (`config.hpp:default_config_t::frame_observer_t`) | policy type | `no_frame_observer_t` — told the arrival link's name of each inbound frame before routing (#2580) | bound only when the project sets both `LIBTRACER_FRAME_OBSERVER_HEADER` and `LIBTRACER_FRAME_OBSERVER_TYPE` |
| `kDefaultShareHint` (`config.hpp:default_config_t::kDefaultShareHint`) | policy value | `DEFAULT` — the copy-or-share hint of a vertex that declares none (RFC-0022 Amendment 3, #2226) | menuconfig `CONFIG_LIBTRACER_DEFAULT_SHARE_HINT`, default `DEFAULT` |
| `kSingleCore` (`config.hpp:default_config_t::kSingleCore`) | target fact | `false` — fails safe; true makes the QSBR bracket's fences compiler barriers (ADR-0080 Amendment 1 §2, #2126) | derived from `CONFIG_FREERTOS_UNICORE` on a chip, `false` on `linux` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_SINGLE_CORE true)`) |
| `kSpinWaitSafe` (`config.hpp:inline constexpr bool kSpinWaitSafe`) | target fact | `true` | derived from `IDF_TARGET` — `false` on every chip, `true` on `linux` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_SPIN_WAIT_SAFE true)`) |
| `kCxxExceptions` (`config.hpp:default_config_t::kCxxExceptions`) | target fact | `true` — the runtime reports an exhausted heap by a throw the nothrow `operator new` catches; picks how `heap_source_t` draws | derived from `CONFIG_COMPILER_CXX_EXCEPTIONS` |
| `kQsbrAsymmetricFence` (`config.hpp:default_config_t::kQsbrAsymmetricFence`) | target fact | `false` — when true, a frame bracket enters with a plain store and the reclaim side issues `membarrier(2)` | inherited — `false` |
| `kListedWaitSources` (`config.hpp:default_config_t::kListedWaitSources`) | target fact | `false` — when true, each wait source carries its own link in the lwIP wait adapter's list (#2147, receiver pays) | `true` on a chip that builds a socket transport (the lwIP callback adapter, which also runs no link thread: `kLinkThreads`, #2148), `false` on `linux` |
| `kBusLinks` (`config.hpp:default_config_t::kBusLinks`) | module presence | `false` — opt-in since v0.17.0 (#1670) | menuconfig `CONFIG_LIBTRACER_BUS_LINKS`, default `n`; CAN is offered only with it |
| `kSelfHealLinks` (`config.hpp:default_config_t::kSelfHealLinks`) | module presence | `false` — opt-in since v0.17.0 (#1670) | menuconfig `CONFIG_LIBTRACER_SELF_HEAL_LINKS`, default `n` (`cpp/platform/esp-idf/libtracer/CMakeLists.txt:set(LIBTRACER_SELF_HEAL_LINKS true)`) |
| `kInstrumentCounters` (`config.hpp:default_config_t::kInstrumentCounters`) | instrumentation | `false` — compiled out | menuconfig `CONFIG_LIBTRACER_INSTRUMENT_COUNTERS`, default `n`; set only by the `delivery_bench` example (#3185). On the host, the core test build and `cpp/bench/`'s `LIBTRACER_INSTRUMENT_COUNTERS` bind it (#1664) |
| `kFaultInjection` (`config.hpp:default_config_t::kFaultInjection`) | instrumentation | `false` — compiled out | inherited — only the core test build binds it, through `cpp/core/tests/instrumented/` (#1719) |
| `kHotPathIram` (`config.hpp:default_config_t::kHotPathIram`) | target fact | `false` — when true, the QSBR read-side entry is one out-of-line function a linker fragment can place (#3283) | menuconfig `CONFIG_LIBTRACER_IRAM_DELIVERY`, default `n`, under `CONFIG_LIBTRACER_IRAM_HOT_PATH` (default `n`) (#3288). On the host, `core-ci.yml`'s `install-consume` job binds it through `cpp/core/tests/presets/hot-path-iram/` |
| `kAllowInsecureTls` (`config.hpp:default_config_t::kAllowInsecureTls`) | capability | `false` — a SPEC `insecure` key is refused | inherited — only the `quic` workflow's second run binds it, through `cpp/core/tests/insecure-tls/` |
| `kCreationHooks` (`config.hpp:default_config_t::kCreationHooks`) | capability | `false` — a vertex can carry a creation hook that decides whether a write to a missing child creates it (RFC-0030 §7.2) | menuconfig `CONFIG_LIBTRACER_CREATION_HOOKS`, default `n` |
| `kSessionAdmission` (`config.hpp:default_config_t::kSessionAdmission`) | capability | `false` — the graph carries the session-admission seam, an embedder's per-session subscribe check (#1841) | menuconfig `CONFIG_LIBTRACER_SESSION_ADMISSION`, default `n` |
| `kLastingNames` (`config.hpp:default_config_t::kLastingNames`) | count | `0` — closed out; above 0, how many lasting names one listener keeps for its sessions (#3513) | menuconfig `CONFIG_LIBTRACER_LASTING_NAMES`, default `0` |

No knob has a CMake variable. The last two, `-DLIBTRACER_ACL_FULL` and `-DLIBTRACER_LKV_SLOT`,
were removed after their one transition release (#1722): configuring with a value that would
change the build is an error naming the trait to bind instead, and that refusal is permanent
(#2247), because the stale value would otherwise build a different ACL policy or LKV slot without
a word. The two compile definitions that duplicated a
trait went with them — `LIBTRACER_NO_ATOMIC` (the segment refcount now follows the target and
`guard_t`) and `LIBTRACER_PIN_INSTRUMENT` (folded into `kInstrumentCounters`); their refusals
went in #2247, since a stale one now gets the same answer or only counters. The five other cache variables this table used to
list were deleted with the template (#1142).

Each is documented at its declaration with what it costs and when to move it; that header is
the reference, not this table. What matters here is the shape: **every knob is named and
finite**, and the table's *kind* column sorts them: counts, a padding width, a per-target RAM
ceiling, sizes, the default root's choice (`kSlabPool`: the host slab pool or the MCU static
arena), policy-type bindings and a policy value, target facts rather than preferences,
module presence, instrumentation, capabilities and a deadline. The module-presence pair — `kBusLinks`, below, and
`kSelfHealLinks` (the RFC-0014 S5 link-liveness engine, #1470) — states whether a *module* is
present at all. `kSpinWaitSafe` says whether a task on this target may spin
for a lock another task holds, and the guard in `mem_pool.hpp` reads it to refuse
`synchronized_pool_t<spin_sync_t>` where the answer is no (#1158). The memory-ordering fact
that used to sit beside it, `kWeaklyOrdered`, was removed (#1717): the guard in `vertex.hpp`
now refuses a `kDeliverySkipOrder` weaker than `seq_cst` on every target (#1143), so no
build can waive it. No CI leg now runs on a weakly-ordered machine to show the anomaly the
guard prevents (the arm64 leg (#1140) was dropped 2026-10-29).

`kInstrumentCounters` is the one knob that selects no behaviour at all: it decides whether
`graph_t` carries the two counters that only tests and benches read (`ancestor_walks()`,
`target_canonical_resolves()`), each a relaxed 64-bit `fetch_add` — a libatomic call on rv32 —
on a node-wide line. The shipped default compiles them out; the core test build opts in through
the checked-in preset fragment `cpp/core/tests/instrumented/`, which yields to any fragment a CI leg
supplies (#1664). `kFaultInjection` is its twin for the test-only fault-injection hooks
(`probe_fail_hook_t::hook` and three transport seams): closed out, the default allocation path carries
no hook branch and no hook variable reaches the archive (#1719).

Several knobs carry no build-system variable at all. `kMaxVertexBytes64` / `kMaxVertexBytes32`,
`kSizeClasses`, `kSlabPool`, `kSlabBytes` and `kSlabClassCap` are preset members: an application moves them by declaring its own
traits type, not by passing `-D`.

Copy-or-share is no longer a knob
([RFC-0022](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md)
Amendment 3, #2143). The byte threshold `kShareThresholdBytes` was deleted: whether a trailer-less
written value is stored as a subview of its inbound receive block (shared, zero copy) or copied
into the value's own block is a trait of the block source the build composes, read from
`kSlabPool`, `kArenaBytes` and `kSizeClasses` (`tr::mem::share_fits`). The static arena and the
heap root always share; the slab pool shares when a copy would draw a block no smaller than the one
the value already sits in (above the last class row, where blocks are exact, no fewer bytes). An owner whose value is long-lived declares
`vertex_policy_t::share_hint = COPY` (or `SHARE`), the one per-vertex say in it.

The ESP-IDF component exposes exactly six options — `LIBTRACER_TRANSPORT_{UDP,TCP,CAN}`,
`LIBTRACER_WS_{CLIENT,SERVER}` and `LIBTRACER_VERTEX_LOCK_STRIPES` — so an integrator
reaching for the full ACL policy, the hazard slot, or the net-plane switch through menuconfig
will not find them. Those choices are made by
editing the component's render site or by building libtracer's sources from a CMake consumer.

### Where the bytes are

The lock-stripe table is the only global mutable buffer libtracer links into a node. Its cost
is reserved at link time, in `.bss`: `kVertexLockStripes` stripe structs plus the same number
of condvars, present whether or not a graph is ever constructed. Nothing behind them is lazy on
an ESP-IDF chip: `config_t::sync_t` there is `tr::static_sync_t` (#2454), whose mutex holds
its FreeRTOS semaphore inline, so an esp32c6 stripe is 92 B plus a 16 B condvar and draws no
heap. The component defaults a single-core chip to 4 stripes (432 B). The park table
(`kParkStripes`, menuconfig `CONFIG_LIBTRACER_PARK_STRIPES`) is the same shape at 100 B a stripe.

Where the mutex is a one-word handle (a host, or a target whose `sync_t` keeps its primitive
elsewhere), most of the struct is false-sharing padding, which is what `kCacheLineBytes`
governs. Measured on rv32 (`-Os -fno-exceptions -fno-rtti`, GCC 15.2, compiling the real
`cpp/core/src/graph.cpp`), 16 stripes:

| `kCacheLineBytes` | stripe table `.bss` | TU `.bss` + `.sbss` |
| ---: | ---: | ---: |
| 64 | 1,024 B | 1,200 B |
| 0 | 128 B | 304 B |

**896 B of a single-core node's static RAM, spent against a hazard it does not have** — there
is no second core for two stripes on one line to contend over.

The same knob governs the hazard domain's cells and retire lists, where at 64 slots it is worth
a further 6.5 KB. Measured on rv32 at N = 64, same instrument (`-Os`, real `cpp/core/src/graph.cpp`,
GCC 15.2):

| `kCacheLineBytes` | hazard registry `.bss` | TU `.bss` + `.sbss` |
| ---: | ---: | ---: |
| 64 | 8,384 B | 11,649 B |
| 0 | 1,828 B | 4,197 B |

The TU column is not the registry plus the stripes: binding `hazard_slot_t` also pulls in
roughly 2 KB of libstdc++ `atomic::wait` back-end (`__waiter_pool_base`) `.bss` beyond the
registry itself.

`kCacheLineBytes` is an optimization axis and never a correctness one: 0 on a multi-core target
costs control-plane throughput under concurrent verb traffic and changes nothing observable.
The ESP-IDF component therefore *derives* it from `CONFIG_FREERTOS_UNICORE` rather than exposing
it — a unicore build has no second core by construction, so the right value is not a question
an integrator should be asked.

### The LKV slot contract

`lkv_slot_t` is the one knob whose value is a **name the integrator supplies**, so it is the one
knob with a contract attached. The declaration instructs that the named type must satisfy the
policy contract in `lkv_slot.hpp` (`config.hpp:default_config_t::lkv_slot_t`, and the instruction itself at `config.hpp:named type must satisfy the contract in`) —
a header that is absent from `cpp/core/Doxyfile`'s `INPUT` list, so the generated API site does not
serve the page that instruction points at. The contract, stated here, is three operations over
`value_ptr_t = std::shared_ptr<const view::rope_t>` and one declaration:

| operation | signature | rule |
| --- | --- | --- |
| publish | `[[nodiscard]] bool store(value_ptr_t, std::memory_order = seq_cst)` | Sequentially consistent by default. **`false` means nothing was published** and the previous value still stands — the caller soft-fails; it never reports the write as taken. A slot that reclaims lazily has to allocate to publish, which is why the return type exists at all. |
| drop | `void clear(std::memory_order)` | Cannot fail, and says so in the return type: a clear releases resources rather than acquiring any. Only `revert_to_placeholder` calls it, with `release`. |
| read | `value_ptr_t load() const` | Returns an **owning** handle. |
| spin | `static constexpr bool may_spin` | Mandatory. `true` if any operation can spin-wait on another thread. `vertex.hpp` refuses a policy without it, and refuses `true` where `kSpinWaitSafe` is `false` (#1618). |

Owning is not negotiable. The composed branch read `graph_t::read_subtree_folded`
(`cpp/core/include/libtracer/core/graph.hpp:graph_t::read_subtree_folded`) stashes one LKV per node into a vector that outlives
the map lock and spans three passes, so **N values are held simultaneously**. A reclamation
scheme that can protect only one value per reader at a time — hazard pointers, as classically
stated — therefore cannot hand back a pinned pointer; it must promote the pin to a counted
reference before releasing it, and that promotion is a read-modify-write on the one cache line
every reader shares. That promotion, not the scheme, is what the measured win is net of; the
numbers and their conditions are in
[`../concurrency/00-scaling-and-serialization.md`](../concurrency/00-scaling-and-serialization.md),
which is where they belong rather than repeated here.

The default is `single_writer_slot_t`, whose reclamation is the refcount, so there is no scheme
to implement and no registry to size. Its one wait is `guard_t`, which on a chip is an
interrupt-masked critical section and on a host one of 64 address-striped mutexes. A WIDE
many-core host with many readers of one hot vertex can bind `hazard_slot_t` instead, the
lock-free slot, at a heap node per published value; a single core gains almost nothing from it
and publishes slower. That choice is independent of `reclaim_policy_t`, whose opt-out
`reclaim_strict_t` is for NARROW bare metal: the two are parallel opt-ins on different axes,
and neither supersedes the other. The refcount
slot that used to be the default, `std::atomic<std::shared_ptr<T>>`, was removed because
libstdc++ spin-locks both its load and its store, and on a priority-preemptive core that spin
can hang the target (#1618;
[ADR-0069 — the LKV slot is a compile-time policy](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0069-lkv-slot-is-a-compile-time-policy-hazard-reclamation.md)).

### Per-target nuances

Four differences that surprise people, each a property of the target rather than a choice:

- **The stripe table is a different object on a microcontroller.** libstdc++ makes
  `std::mutex`'s constructor `constexpr` only where its gthreads port supports static
  initialization. ESP-IDF's does not, so the host gets an `inline constinit` table indexed
  with no init-guard check, while the MCU gets a guarded function-local static — one
  predicted branch per control-plane verb. Prose describing "the `constinit` stripe table" is
  describing the host only.
- **The hazard domain costs nothing until it is bound.** Its storage lives inside an `inline`
  function whose static is never named under the single-writer slot, so a chip build emits
  no registry at all. Binding `hazard_slot_t` also pulls in roughly 2 KB of libstdc++
  `atomic::wait` back-end `.bss` beyond the registry itself.
- **`sizeof(vertex_t)` is gated in the header, not in a test.** The ceilings are `config_t`
  members and the assertions sit in `vertex.hpp` beside the type they constrain
  (`cpp/core/include/libtracer/core/vertex.hpp:static_assert(sizeof(void*) != 8`, `cpp/core/include/libtracer/core/vertex.hpp:static_assert(sizeof(void*) != 4`), so every build on every target checks its
  own binding, for free. A test-resident gate covers only the configurations CI actually
  builds: one, in practice, and never the 32-bit arm, because no CI leg cross-compiles that
  test while the ESP-IDF legs compile `vertex_t` itself on every change. That distinction has
  teeth here — both arms are **ratchets pinned to the measured size, so neither has headroom by
  construction** (`config.hpp:default_config_t::kMaxVertexBytes32`): 64 B on 64-bit, 40 B on rv32, and the next added member
  is a build failure on both. They were ceilings held above the measurement until 2026-08-10,
  which is why 16 B reclaimed on the 64-bit arm and 8 B on the 32-bit one went unnoticed — a
  ceiling answers "did you regress past a fixed point", never "did this get leaner". The stripe carries a companion
  assertion of a different kind: `alignof(vertex_stripe_t) == kStripeAlign` (`vertex_stripe.hpp:static_assert(alignof(vertex_stripe_t) == kStripeAlign`),
  which catches an `alignas` that asked for less than the payload's natural alignment and was
  therefore ignored — silently, by GCC, per `[dcl.align]/5`.
- **A single-core target's constraint is RAM; a many-core host's is the read path.** The two
  policy-type knobs exist because of that split: see
  [15-concurrency-and-scaling.md](../../reference/15-concurrency-and-scaling.md) for which shapes scale and
  [`../concurrency/`](../concurrency/README.md) for this implementation's
  measured costs.

## What is deliberately not configurable

Some constants look exactly like sizing knobs and are not:

- **The address bounds** — maximum segment length, maximum path length, maximum segment
  count, maximum field depth ([03-addressing.md](../../reference/03-addressing.md)). These are normative and
  incorporated by the spec: making them per-target would let one node accept a path another
  must reject, which is an interoperability failure dressed as a RAM saving. A node that
  wants a smaller bound is asking for a *profile*, and that is a spec question.
- **Anything derived from an injected resource.** Capacities that depend on how much memory
  the application handed the node come from that resource, not from a constant — bounds are
  injected or per-target configuration, never a magic number
  ([RFC-0006 — resource-bounded nesting depth](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0006-resource-bounded-nesting-depth.md)).
  Field depth is the worked example: resource-keyed rather than configurable, precisely so it
  cannot diverge between peers.

## Adding an axis

A knob is added as a `default_config_t` member in `config.hpp`, with its default as an ordinary
C++ literal. That is the whole procedure: there is one copy, so nothing has to be regenerated
and nothing can drift.

Nothing else has to be touched. Every override fragment inherits `default_config_t`, so an
existing override — the ESP-IDF component's, an application's — picks up the new knob at its
new default without an edit. Deliberately, a knob does **not** get a CMake cache variable: it is
set in the fragment, as C++. (`-DLIBTRACER_ACL_FULL` and `-DLIBTRACER_LKV_SLOT`, the last two
that had one, were removed in #1722.)

Put the knob in `default_config_t` even when it states an L0 fact — `kSpinWaitSafe` is a
`tr::mem` concept whose spelling is derived from `config_t`. A knob outside the one named type
cannot be reached by a fragment at all, which is exactly how that one ended up stranded in the
build system.
