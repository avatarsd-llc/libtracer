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
| `FreeRTOSConfig.h` | `configUSE_NEWLIB_REENTRANT 0`, then `#include "libtracer_stm32_tls.h"` | gives each task its own `thread_local` objects and `errno`; needs FreeRTOS 10.5 or later |
| `FreeRTOSConfig.h` | static allocation, mutexes, `INCLUDE_vTaskSuspend`, `INCLUDE_vTaskDelete`, `INCLUDE_vTaskDelay`, `INCLUDE_eTaskGetState` | checked in `include/freertos/FreeRTOS.h` |
| `lwipopts.h` | `LWIP_COMPAT_SOCKETS 2`, `LWIP_POSIX_SOCKETS_IO_NAMES 1`, lwIP 2.2 or later | checked in `include/sys/socket.h` |
| linker script | `.tdata`, `.tbss` and the `__tls_*` symbols | the image each task's `thread_local` objects start from; `tests/cubemx/STM32_FLASH.ld` has them |
| `_gettimeofday` | a time base | the CAN link reads `std::chrono::steady_clock` |
| `_sbrk`, `__malloc_lock` | a C heap that tasks can share | the toolchain's own fail or race in a task |
| `_getentropy` | the chip's random source, if the ws link dials | it seeds the frame mask |
| HAL callbacks | forward to `stm32_can_link_t::rx_isr` and `tx_isr` | they are global functions, so the application's |

Beside `FreeRTOSConfig.h`, a `libtracer/config_override.hpp` may derive from
`tr::graph::stm32_config_t` to change a knob; without one the platform's defaults apply.

An interrupt that calls libtracer has a priority the kernel allows
(`configMAX_SYSCALL_INTERRUPT_PRIORITY`).

## Known limits

- **A task that ends leaves its per-thread records behind.** The bare toolchain's runtime registers
  `thread_local` destructors for program exit, not task exit. Keep tasks that call libtracer
  running.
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
