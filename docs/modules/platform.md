# platform — the seam contract and the blocks

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone building libtracer for a target, or porting it to a new one.

```{admonition} In one paragraph
:class: tip
Core and the link modules never include a platform or thread header. What they block, yield,
fence, read a socket or wait with comes from a fixed list of **seams**: header names under
`libtracer/platform/` that every platform provides, all in the `tr::` namespace. One CMake
setting, `LIBTRACER_PLATFORM`, picks the platform, and the platform decides which file answers
each name. The files themselves live in **blocks**, pieces several platforms compose, under
`cpp/platform/blocks/`. A port is done when the seam contract suite passes on it.
```

## What it does

The seams (#3253, the seam contract):

| Seam | What it provides | Kind |
| --- | --- | --- |
| `sync` | the blocking primitives' default policy (`tr::std_sync_t`), the lock templates, the yield and nap a spinner takes, the single-thread probe, the `membarrier` fence, and the static thread a link runs on (`tr::static_thread_t`) | header, plus the platform's thread |
| `thread_id` | the running context's identity (`tr::detail::thread_id_t`) | header |
| `random` | bytes from the platform's generator, without blocking (`tr::random_fill`) | header |
| `socket` | the BSD socket calls and types | header |
| `wait` | the socket wait module (`tr::net::wait_module_t`) | header, plus the platform's adapter |
| `bus` | a CAN bus driver | optional; the platform's adapter |
| `crypto` | a Noise crypto backend | optional; header, picked by `LIBTRACER_NOISE_CRYPTO` |

There is no clock seam: libtracer reads no clock. The public-std gate
(`tools/check_public_std.py`) holds core and the link modules to these header names: any other
`libtracer/platform/` header, and any platform or thread system header, fails it. The one
exception is the socket links' stream endpoint (below).

The blocks, and the platform that composes them:

| Block | Answers | Used by |
| --- | --- | --- |
| `std` | `sync` with the standard library, and its static thread with `pthread_create` | linux, esp-idf's `linux` target, the footprint builds |
| `inline` | `tr::inline_sync_t`, the single-executor policy a fragment binds as `config_t::sync_t`; the baremetal platform's own header adds the rest of `sync` | on the include path of linux, esp-idf, stm32-freertos, baremetal and the footprint builds, whose fragment binds it |
| `freertos` | `sync` with static FreeRTOS primitives (`tr::static_sync_t`) and its static task, `thread_id` with the running task's handle, and the interrupt-masked guard and pool (`tr::critical_guard_t`, `tr::mem::critical_pool_t`) | esp-idf on a chip, stm32-freertos |
| `posix-sockets` | `socket`, `wait` (the descriptor wait), the socket endpoint and the C library's socket write | linux, esp-idf, stm32-freertos and baremetal (not its socket write) |
| `lwip-sockets` | the wait adapter on lwIP's socket callbacks and lwIP's socket write | esp-idf on a chip, stm32-freertos, a host test |
| `lwip-raw` | `socket` and `wait` over lwIP's raw pcbs with `NO_SYS` 1: a descriptor table the BSD calls reach, a wait adapter that is one pass on the application's main loop, and its socket write | linux with `LIBTRACER_LINUX_LWIP_RAW` (a host test), and baremetal |
| `epoll` | the `epoll` wait adapter | linux, esp-idf's `linux` target |
| `socketcan` | `bus` with SocketCAN | linux, esp-idf's `linux` target |
| `socketcan-stub` | the always-off SocketCAN link the CAN module's config factory names where there is no SocketCAN | esp-idf on a chip, stm32-freertos, the PlatformIO package |
| `openssl`, `sodium`, `psa-crypto` | `crypto` | linux; `psa-crypto` also esp-idf and stm32-freertos |

The linux platform (`cpp/platform/linux/platform.cmake`) composes `std`, `posix-sockets`, `epoll`,
`socketcan` and the three crypto blocks, plus its own `thread_id` (`std::thread::id`) and `random`
(`getrandom`) headers. Its adapters are the `libtracer_platform` target (`libtracer::platform`):
the `epoll` wait and the static thread a host-side link runs on, and, when a socket link is on,
the socket endpoint and the socket write. The bus driver compiles into the CAN link
(`libtracer_can`), the one module that names it.

### The linux platform's own modules

Four modules exist only on linux and live in its folder, each its own target or project:

| Module | Folder | Built by |
| --- | --- | --- |
| `quic` | `cpp/platform/linux/quic/` | `LIBTRACER_WITH_QUIC` (`libtracer_quic`, needs msquic) |
| `webtransport` | `cpp/platform/linux/webtransport/` | `LIBTRACER_WITH_QUIC` (`libtracer_webtransport`, on quic) |
| `ros2` | `cpp/platform/linux/ros2/` | its own ament package (`rmw_tracer`) over core |
| `cuda` | `cpp/platform/linux/cuda/` | its own CMake project (`libtracer_cuda`) over core |

None of them is selectable for a microcontroller platform: an option or project that selects one
on a platform that does not carry it fails the configure, naming the module.

The esp-idf platform (`cpp/platform/esp-idf/platform.cmake`, #3256) composes, on a chip, the
`freertos` block's `sync` and `thread_id`, with the guard and pool the component's generated
configuration binds, `posix-sockets` and `lwip-sockets` for the sockets and the wait,
`psa-crypto`, its own `random` header over the chip's generator (`esp_fill_random`), and its own
twai module, `tr::net::twai_link_t`, for `bus`. Its `linux` target is a Linux host and takes the
linux platform's execution seams, `epoll` and `socketcan`. The `freertos` block is written against
FreeRTOS as ESP-IDF ships it (the `freertos/` header path and the portMUX critical section). The
platform also owns its package manifests: the ESP registry component (`libtracer/`) and the
PlatformIO package (`platformio/`), both staged and published from its folder.

The stm32-freertos platform (`cpp/platform/stm32-freertos/platform.cmake`, #3262) composes the same
`freertos`, `posix-sockets`, `lwip-sockets` and `psa-crypto` blocks on the plain kernel. Its own
pieces are the headers that give that kernel and lwIP the names the blocks use, a `random` header
over the project's `_getentropy`, per-task `thread_local` storage and 64-bit atomics, which the
bare `arm-none-eabi` toolchain leaves to the platform, and the CAN module,
`tr::net::stm32_can_link_t`, for `bus` on an FDCAN or a bxCAN controller. CI compiles and links it
for two chips and runs neither image: it has not run on a board.
`cpp/platform/stm32-freertos/README.md` lists what an application's project provides, and
[a node over TCP and CAN](../examples/stm32-freertos-node.md) is one.

The baremetal platform (`cpp/platform/baremetal/platform.cmake`, #3260) composes `inline`,
`lwip-raw` and the `posix-sockets` headers and endpoint for a Cortex-M with no operating system. It
provides no `bus` and no `crypto`. Its own pieces are the rest of `sync` and a `thread_id` for one
context, a `random` header over the project's `_getentropy`, the socket calls by their BSD names,
and the thread pointer and atomics the toolchain leaves out. CI compiles and links it for a
Cortex-M0; it has not run on a board. `cpp/platform/baremetal/README.md` lists what a project
provides and what each part costs, and [a node in a main loop](../examples/baremetal-node.md) is
one.

## Selecting a platform

```sh
cmake -S cpp/core -B build -DLIBTRACER_PLATFORM=linux
```

`linux` is the default. `esp-idf` builds through ESP-IDF: its
component, `cpp/platform/esp-idf/libtracer`, selects it, and Kconfig selects the links.
`stm32-freertos` is core's CMake build added to an STM32CubeMX project, and `baremetal` the same
added to a project with no operating system. A link
whose seam the platform does not provide fails the configure with a message naming the seam, for
example:

```text
libtracer: LIBTRACER_TRANSPORT_CAN needs the `bus` seam, which platform 'x' does not provide
```

A platform-only module selected on a platform that does not carry it fails the same way:

```text
libtracer: LIBTRACER_WITH_QUIC selects the `quic` module, which platform 'x' does not carry
```

## The seam contract suite

`cpp/platform/blocks/contract/tests/` holds the suite every platform runs: the `sync`
primitives lock and wake, the execution helpers behave, the static thread starts and joins, a
datagram round-trips over the `socket` calls, the `wait` module reports a readable source and
drops a detached one, `random` fills a buffer with bytes that differ from one read to the
next, and `thread_id` distinguishes contexts and never answers its sentinel.
Each test links core and `libtracer_platform` and no link, under the ctest label
`seam_contract`:

```sh
cmake --build build --target libtracer_seam_contract_tests
ctest --test-dir build -L seam_contract
```

On esp-idf the same two suites are an IDF project, `cpp/platform/esp-idf/tests/seam_contract/`,
built for the chips and built and run on the `linux` target, whose exit code is their verdict.
On stm32-freertos they are the `seam_contract` image of
`cpp/platform/stm32-freertos/tests/cubemx/`, which CI links and does not run. The blocks
baremetal composes run them on a host, in the `LIBTRACER_LINUX_LWIP_RAW` build. On a
single-executor build the suite checks that a lock never refuses and that a wait whose predicate
holds returns, in place of the checks that need a second thread.

## The main loop, with no OS

The `lwip-raw` block (#2149) runs the socket links where lwIP is built `NO_SYS` 1: no RTOS, no
tcpip thread, no lock. The application's main loop feeds lwIP, runs one pass of the node's wait
module, which fires every ready socket, and sleeps until its next turn; libtracer runs no thread,
keeps no timer and reads no clock. The loop, from the block's suites:

```{literalinclude} /cpp/platform/blocks/lwip-raw/tests/raw_loop.hpp
:language: cpp
:start-at: inline void turn
:end-before: /** @brief Turn the loop
```

`run_once` never waits on this block, so its timeout is not read, and `run` would only spin. The
links and the stream endpoint are unchanged: they make the BSD calls through the `socket` seam,
which reach the block's descriptor table, `LIBTRACER_LWIP_RAW_SOCKETS` records sized at build
time. A record holds its pcb and what lwIP delivered to it: TCP bytes stay in lwIP's own pbuf
chain until a read takes them, so a reader that stops reading closes the peer's window, and a
datagram socket holds one datagram and drops and counts the next. A connection a listener has no
record for is reset and counted on the listener. A build binds `kListedWaitSources` and the
single-executor policy (below). On a Linux host, `-DLIBTRACER_LINUX_LWIP_RAW=ON` with the
`lwip-raw` preset builds it on lwIP's Unix port, a tree for the block's suites: a suite that links
the block's dispatch has its IPv4 socket calls routed to the table by the linker's `--wrap`, and
`build-test-lwip-unix` runs them there.

## The single-executor policy

A build where one context runs all libtracer work (the application's task drives the wait
module, and delivery runs to completion inline) binds `tr::inline_sync_t` from the inline block
in its override fragment (#2596):

```cpp
#include <libtracer/platform/inline_sync.hpp>
struct my_config_t : default_config_t {
    using sync_t = ::tr::inline_sync_t;
    static constexpr std::size_t kParkStripes = 0;
};
```

Its locks are empty types whose operations compile away. Core's drain and contention waits
find their predicate already true on one executor; one whose predicate is false, which no other
context could ever make true, stops the program instead of returning. Core's data wait,
`graph_t::await`, does not wait on such a build: an unchanged vertex answers `TIMEOUT` at
once, and so does the synchronous AWAIT of an `op_resolver_t` with no await-defer sink. A
router defers its AWAITs, as on any build. The policy declares `kSingleExecutor`, which core
reads as `tr::kSingleExecutor`. With it, the park table may have no stripes, and a socket link
given no wait module is refused instead of running a thread of its own (`tr::net::kLinkThreads`
is false): a built-in factory answers `TYPE_MISMATCH` for it. On ESP-IDF,
`CONFIG_LIBTRACER_INLINE_SYNC` binds it. The `sync=inline` leg of core-ci builds the whole tree
under it and runs the core suite's single-threaded tests (`ctest -L core -LE threads`).

The CAN link's lap fence (`transport_can.cpp`, a wait with no predicate while frames are in
flight) is reached on one executor only by a send re-entered during a send, which deadlocked
before; the CAN and TWAI receive threads are contexts of their own and are not single-executor
capable. The thread-identity checks need no change under one executor: the control-plane re-entry
stamps of `transport_vertex_t` and the self-heal driver seat still tell the one context
re-entering from the one that is not, and the per-thread records (the QSBR participant cell,
the LKV participant, the value cache) are one record, whose grace-period rule holds with one
participant.

## Pitfalls

- A block's own header (`libtracer/platform/posix_endpoint.hpp`) is not a seam: the socket links
  (tcp, udp, ws) may use it, core, links/common and the other link modules may not.
- The `thread_id` and `sync` seams are separate headers on purpose: a FreeRTOS `thread_id` is
  the running task's handle whatever `sync` binds, because ESP-IDF's `pthread_self()` asserts in
  a task it did not create (#1532, task identity on a bare RTOS task).
- `random` is not part of `crypto`: that seam is a Noise backend a build may leave out, and the
  WebSocket client needs varying bytes for its masking keys in every build.
  It is not a cryptographic source and is never used for key material: Noise takes its entropy
  from what the application injects ([reference/23](../reference/23-noise-link-binding.md) §2).
- Two blocks declare `tr::static_thread_t`, each with its own layout, so one build includes one
  `sync` header: a platform never puts both the `std` and the `freertos` block's include folder on
  the path.

## API reference

```{doxygenfunction} tr::random_fill
:project: libtracer
```

```{doxygenstruct} tr::inline_sync_t
:project: libtracer
```

```{doxygenfunction} tr::yield_thread
:project: libtracer
```

```{doxygenfunction} tr::nap_thread
:project: libtracer
```

```{doxygenfunction} tr::process_single_threaded
:project: libtracer
```

```{doxygenvariable} tr::kHaveMembarrier
:project: libtracer
```

```{doxygenfunction} tr::membarrier_register
:project: libtracer
```

```{doxygenfunction} tr::membarrier_fence
:project: libtracer
```
