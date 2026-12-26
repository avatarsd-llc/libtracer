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
| `sync` | the blocking primitives' default policy (`tr::std_sync_t`), the lock templates, the yield and nap a spinner takes, the single-thread probe, the `membarrier` fence | header |
| `thread_id` | the running context's identity (`tr::detail::thread_id_t`) | header |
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
| `std` | `sync` with the standard library | linux, the ESP-IDF component, the footprint builds |
| `freertos` | `thread_id` with the running task's handle | the ESP-IDF component |
| `posix-sockets` | `socket`, `wait` (the descriptor wait), the socket endpoint and the C library's socket write | linux, the ESP-IDF component |
| `lwip-sockets` | the `select` wait adapter and lwIP's socket write | the ESP-IDF component, a host test |
| `epoll` | the `epoll` wait adapter | linux |
| `socketcan` | `bus` with SocketCAN | linux |
| `openssl`, `sodium`, `psa-crypto` | `crypto` | linux; `psa-crypto` also the ESP-IDF component |

The linux platform (`cpp/platform/linux/platform.cmake`) composes `std`, `posix-sockets`,
`epoll`, `socketcan` and the three crypto blocks, plus its own `thread_id` header
(`std::thread::id`). Its adapters are the `libtracer_platform` target (`libtracer::platform`):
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

## Selecting a platform

```sh
cmake -S cpp/core -B build -DLIBTRACER_PLATFORM=linux
```

`linux` is the default and, for now, the one value. A link whose seam the platform does not
provide fails the configure with a message naming the seam, for example:

```text
libtracer: LIBTRACER_TRANSPORT_CAN needs the `bus` seam, which platform 'x' does not provide
```

A platform-only module selected on a platform that does not carry it fails the same way:

```text
libtracer: LIBTRACER_WITH_QUIC selects the `quic` module, which platform 'x' does not carry
```

## The seam contract suite

`cpp/platform/blocks/contract/tests/` holds the suite every platform runs: the `sync`
primitives lock and wake, the execution helpers behave, a datagram round-trips over the
`socket` calls, the `wait` module reports a readable source and drops a detached one, and
`thread_id` distinguishes contexts and never answers its sentinel. Each test links core and
`libtracer_platform` and no link, under the ctest label `seam_contract`:

```sh
cmake --build build --target libtracer_seam_contract_tests
ctest --test-dir build -L seam_contract
```

## Pitfalls

- A block's own header (`libtracer/platform/posix_endpoint.hpp`) is not a seam: the socket links
  (tcp, udp, ws) may use it, core, links/common and the other link modules may not.
- The `thread_id` and `sync` seams are separate headers on purpose: the ESP-IDF component takes
  the std block's `sync` with the FreeRTOS block's `thread_id`, because ESP-IDF's
  `pthread_self()` asserts in a task it did not create (#1532, task identity on a bare RTOS
  task).

## API reference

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
