# The baremetal platform

libtracer on a Cortex-M with no operating system: lwIP built `NO_SYS` 1, and the application's main
loop as the one context that runs anything (#3260).

**Status: it builds in CI and has run only in an emulator.** CI builds and links the example project
for a Cortex-M0 (`.github/workflows/footprint-cortexm0.yml`), and runs the seam contract on these
blocks on a Linux host. The check image passes under QEMU by hand (below). Nothing here has run on a
board.

## Add it to a project

```cmake
set(LIBTRACER_PLATFORM baremetal CACHE STRING "")
set(LIBTRACER_LWIP_TARGET lwip CACHE STRING "")
set(LIBTRACER_TRANSPORT_WS OFF CACHE BOOL "")
set(LIBTRACER_TRANSPORT_HTTP OFF CACHE BOOL "")
add_subdirectory(<libtracer>/cpp/core libtracer)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE libtracer::libtracer)
```

`LIBTRACER_LWIP_TARGET` names the project's target whose include folders hold lwIP's headers and
`lwipopts.h`, and which links lwIP. `tests/node/` is a whole project laid out this way.

## What the project provides

| Where | What | Why |
| --- | --- | --- |
| `lwipopts.h` | `NO_SYS 1`, `LWIP_SOCKET 0`, `LWIP_NETCONN 0` | lwIP's own socket layer needs threads; the lwip-raw block answers the socket calls |
| main loop | `netif_poll_all` or the driver's input, `sys_check_timeouts`, `wait_module_t::run_once` | nothing else moves a byte |
| `sys_now` | milliseconds | lwIP's timers; libtracer reads no clock |
| linker script | `.tdata`, `.tbss` and `__libtracer_tp` | where `thread_local` objects lie; `tests/node/image.ld` has the lines |
| `_sbrk` | a C heap, if the application uses one | the toolchain's own is enough for a program with one context |
| `_getentropy` | the chip's random number generator, if the ws link dials | the `random` seam reads it |

Beside `lwipopts.h`, a `libtracer/config_override.hpp` may derive from
`tr::graph::baremetal_config_t` to change a knob; without one the platform's defaults apply.

## One context

- **An interrupt handler never calls libtracer or lwIP.** It sets a flag or fills a buffer, and the
  main loop acts on it. Every lock in this build is empty, so a second context corrupts state and
  nothing reports it.
- **The application's own `std::atomic` works between a handler and the loop.** The operations the
  chip has no instruction for run with interrupts masked for a few instructions
  (`src/runtime.cpp`).
- **A link names its wait module.** One that names none is refused, because it would need a thread.
- **`graph_t::await` answers at once.** An unchanged vertex is `TIMEOUT`: nothing else could change
  it while the caller waits.

## Cost

The example node (one graph, the router, one UDP link, lwIP) with GCC 13.2 at `-Os`, in bytes. CI
prints this table on every run of the footprint job and pins the lwip-raw row.

| Part | Flash | `.data` | `.bss` |
| --- | ---: | ---: | ---: |
| graph and memory | 60,437 | 156 | 8,978 |
| router and resolver | 53,118 | 0 | 12 |
| lwIP, UDP and TCP | 20,724 | 8 | 7,155 |
| application, with inlined library code | 4,517 | 4 | 772 |
| C and C++ library | 3,543 | 84 | 777 |
| lwip-raw block | 2,919 | 0 | 996 |
| UDP link | 2,336 | 0 | 0 |
| socket endpoint block | 466 | 0 | 0 |
| BSD names, runtime calls | 358 | 0 | 0 |

- **`size` reports 147,532 B of text, 268 B of `.data` and 18,764 B of `.bss`.** A graph with no
  link, router or lwIP is 46,028, 248 and 10,208 B on a Cortex-M3. A TCP link in place of the UDP
  one adds 7,172 B of text and 136 B of `.bss` there.
- **8,192 B of the `.bss` is the arena** (`kArenaBytes`), from which the graph and the links draw.
  Two whole nodes joined over UDP in one image drew at most 4,864 B of it.
- **A descriptor record is 124 B**, and `LIBTRACER_LWIP_RAW_SOCKETS` sets how many (8).
- **The stack is on top.** The check image reached 5,312 B under QEMU on a Cortex-M3, with `printf`.

## Run the check

```console
$ cd cpp/platform/baremetal/tests/node
$ cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cortex-m.cmake
$ cmake --build build
$ qemu-system-arm -M mps2-an385 -nographic -semihosting -kernel build/check.elf
```

It runs the seam contract suites, passes a frame each way over TCP, and delivers a write from one
node to another over UDP. The exit code is the number of suites that failed. CI does not run it: its
image has no emulator.

## Layout

- `platform.cmake` composes the seams.
- `include/` holds the seam headers, `baremetal_config_t`, and the BSD header names over lwIP.
- `src/` holds the BSD calls by name and the runtime calls the toolchain leaves out.
- `tests/node/` is the example project. It fetches lwIP (BSD-3-Clause) at a pinned commit; it is not
  copied into this repository.
