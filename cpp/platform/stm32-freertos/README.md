# The stm32-freertos platform

libtracer on a Cortex-M STM32: the plain FreeRTOS kernel, lwIP's sockets, and the chip's FDCAN or
bxCAN controller through ST's HAL (#3262).

**Status: it compiles and links.** CI builds the example project for an STM32H743 and an
STM32F407 (`.github/workflows/stm32-freertos.yml`) and runs neither image. Nothing here has run on
a board.

## Add it to a CubeMX project

Generate the project with the CMake toolchain, FreeRTOS and lwIP, then:

```cmake
set(LIBTRACER_PLATFORM stm32-freertos CACHE STRING "")
set(LIBTRACER_STM32_CAN fdcan CACHE STRING "")   # or bxcan
set(LIBTRACER_TRANSPORT_CAN ON CACHE BOOL "")
add_subdirectory(<libtracer>/cpp/core libtracer)
target_include_directories(stm32cubemx INTERFACE <libtracer>/cpp/platform/stm32-freertos/tls)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE libtracer::libtracer)
```

`LIBTRACER_STM32_TARGET` names the target whose include folders and definitions carry the HAL,
the kernel and lwIP; it defaults to CubeMX's `stm32cubemx`. `tests/cubemx/` is a whole project laid
out this way.

## What the project provides

| Where | What | Why |
| --- | --- | --- |
| `FreeRTOSConfig.h` | `configUSE_NEWLIB_REENTRANT 0`, then `#include "libtracer_stm32_tls.h"` | gives each task its own `thread_local` objects and `errno`; needs FreeRTOS 11: in the 10.5 and 10.6 kernels, deleting a task ends the `thread_local` objects of the task that deletes it, so an older kernel fails the build |
| `FreeRTOSConfig.h` | static allocation, mutexes, `INCLUDE_vTaskSuspend`, `INCLUDE_vTaskDelete`, `INCLUDE_vTaskDelay`, `INCLUDE_eTaskGetState` | checked in `include/freertos/FreeRTOS.h` |
| `lwipopts.h` | `LWIP_COMPAT_SOCKETS 2`, `LWIP_POSIX_SOCKETS_IO_NAMES 1`, lwIP 2.2 or later | checked in `include/sys/socket.h` |
| linker script | `.tdata`, `.tbss` and the `__tls_*` symbols | the image each task's `thread_local` objects start from; `tests/cubemx/STM32_FLASH.ld` has them |
| `_gettimeofday` | a time base | the CAN link reads `std::chrono::steady_clock` |
| `_sbrk`, `__malloc_lock` | a C heap that tasks can share | the toolchain's own fail or race in a task |
| `_getentropy` | the chip's random number generator, if the ws link dials | the `random` seam reads it; `tests/cubemx/Core/Src/freertos_hooks.c` has one over the HAL. The toolchain's own always fails, and then a client does not connect |
| HAL callbacks | forward to `stm32_can_link_t::rx_isr` and `tx_isr` | they are global functions, so the application's |
| CAN setup | `Init.AutoRetransmission = ENABLE` | a frame that fails on the bus otherwise frees its buffer without a transmit-complete interrupt, and queued frames wait for the next write. On a bxCAN with it off, forward `HAL_CAN_ErrorCallback` to `tx_isr` too |
| bxCAN setup | `Init.TransmitFifoPriority = ENABLE` | a message's frames then leave in the order written |

Beside `FreeRTOSConfig.h`, a `libtracer/config_override.hpp` may derive from
`tr::graph::stm32_config_t` to change a knob; without one the platform's defaults apply.

An interrupt that calls libtracer has a priority the kernel allows
(`configMAX_SYSCALL_INTERRUPT_PRIORITY`).

## RAM

Measured on the example node for an STM32F407 (`arm-none-eabi-gcc` 13.2, `-Os`):

- **Every task pays for `thread_local`, whether or not it calls libtracer.** Its objects take 76 B
  off the top of the task's own stack, and its control block grows by 296 B, of which 288 B is
  newlib's per-task state (`configUSE_NEWLIB_REENTRANT` would cost the same). Size a small task's
  stack with the 76 B in mind.
- **The platform binds a one-core chip's sizes, not a host's**: 4 vertex lock stripes, 4 park
  stripes, 64 park entries and a 4,096 B longest CAN message, in `stm32_config_t`. The two stripe
  counts are static RAM, 1,536 B less than core's defaults of 16 and 8. A fragment of your own
  raises any of them.
- **A CAN link is 152 B, and its queues are one block from `memory.state`.** A queued frame takes
  16 B on a bxCAN and 72 B on an FDCAN, whose frames may carry 64 bytes. Its dispatch task's stack
  comes from `memory.stack`.

The transmit queue sets the longest message, because a write never waits. For a CAN path of up to 6
bytes, with 16 frames of receive queue (the bxCAN rows are measured, the FDCAN rows worked out from
the same queue):

| Controller | `tx_queue_depth` | Both queues | Longest message, classic | CAN-FD frames |
| --- | ---: | ---: | ---: | ---: |
| bxCAN, default | 56 | 1,152 B | 448 B | none |
| bxCAN, deeper | 128 | 2,304 B | 1,024 B | none |
| FDCAN, three transmit buffers, default | 16 | 2,304 B | 128 B | 1,024 B |
| FDCAN, a FIFO of 16, default | 16 | 2,304 B | 232 B | 1,856 B |

## Known limits

- **A burst longer than the transmit queue and the controller's own buffers is dropped and
  counted.** A frame that finds the controller full waits in the queue for the transmit-complete
  interrupt; one that finds the queue full too is dropped (`tx_dropped()`), and its message is lost.
  Messages sent close together share the room. A message is its data frames and at least three
  frames that announce it. Raise `tx_queue_depth` for longer ones.
- **At most eight tasks may publish or dispatch at once** (`kEdgePinSlots`). A task claims a place
  the first time it does and gives it back when the kernel deletes it. Past eight, a publish falls
  back to a mutex, and memory is not reclaimed while such a task is inside libtracer.
- **A task may register four `thread_local` destructors**, three of them libtracer's. They run when
  the task is deleted, with the scheduler suspended, so one must not block. A
  fifth is a `configASSERT` failure; with that macro undefined, the fifth never runs.
- **Build the node in one task first.** The bare toolchain does not make the first use of a
  function-local `static` safe between tasks. Construct the graph, the router and the links in one
  task before another calls them.
- **Noise is not built here.** The platform names the `psa-crypto` block for
  `LIBTRACER_NOISE_CRYPTO=psa`, over the project's own mbedTLS, and CI does not compile it.
- **One core.** The CM4 of a dual-core H7 is a second node, not a second core of this one.

## Layout

- `platform.cmake` composes the seams.
- `include/` gives the plain kernel and lwIP the header names the shared blocks use, and holds
  `stm32_config_t`.
- `tls/`, `src/` hold the per-task storage, the 64-bit atomics the toolchain leaves out, and the
  compile gate.
- `can/` is the CAN module: one link, and one HAL seam each for FDCAN and bxCAN.
- `tests/cubemx/` is the example project CI builds. It fetches FreeRTOS (MIT), lwIP and the HAL
  (BSD-3-Clause), and CMSIS (Apache-2.0) at pinned commits; none is copied into this repository.
