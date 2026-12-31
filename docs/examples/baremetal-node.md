# Bare metal: a node in a main loop

One graph on a Cortex-M with no operating system, reachable over UDP on lwIP built `NO_SYS` 1. The
application's main loop runs everything.

## What to notice

- **libtracer starts nothing.** There is no task, no lock and no timer. A turn of the loop that does
  not call `run_once` delivers nothing.
- **The loop feeds lwIP first.** `netif_poll_all` takes in what the interfaces received and
  `sys_check_timeouts` runs lwIP's own timers, so `run_once` finds the sockets that are ready.
- **`run_once` never waits.** It fires each ready socket once and returns; the loop sleeps in `wfi`
  until the next interrupt.
- **The link names the wait module.** Without `config.wait` the link is refused, because it would
  need a thread of its own.
- **It has not run on a board.** CI compiles and links it for a Cortex-M0. The project has no
  Ethernet driver, so only the loopback interface is up.

## Source

```{literalinclude} /cpp/platform/baremetal/tests/node/main.cpp
:language: cpp
:linenos:
```

## Build

```console
$ cd cpp/platform/baremetal/tests/node
$ cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cortex-m.cmake
$ cmake --build build --target node
```

It needs `arm-none-eabi-gcc` 13 and fetches lwIP at a pinned commit.
`cpp/platform/baremetal/README.md` lists what a project of your own adds and what each part costs.
See also: [the platform seams](../modules/platform.md) ·
[STM32: a node over TCP and CAN](stm32-freertos-node.md).
