# STM32: a node over TCP and CAN

One graph on an STM32 under FreeRTOS, reachable through a TCP listener on lwIP and through the
chip's own CAN controller. The program is the application half of a project laid out as
STM32CubeMX generates one.

## What to notice

- **One task drives the sockets.** `tcp_config_t::wait` names the node's wait module, so the TCP
  link starts no task of its own; `wait.run()` is the task's last call.
- **The application owns the CAN controller.** CubeMX generates its setup and the HAL's callbacks
  are global functions, so the application initialises it (`can_init()`) and forwards the two
  callbacks to the link.
- **The link pointer is set before the link starts.** The callbacks read `g_can`, and
  `can_transport_t` starts the receive interrupt.
- **It has not run on a board.** CI compiles and links it for an STM32H743 (FDCAN) and an
  STM32F407 (bxCAN), and runs neither image. Pins, clocks and the Ethernet interface are the
  board's and are not in the project.

## Source

```{literalinclude} /cpp/platform/stm32-freertos/tests/cubemx/Core/Src/main.cpp
:language: cpp
:linenos:
```

## Build

```console
$ cd cpp/platform/stm32-freertos/tests/cubemx
$ cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/gcc-arm-none-eabi.cmake -DSTM32_FAMILY=h7
$ cmake --build build --target app
```

It needs `arm-none-eabi-gcc` 13 and fetches FreeRTOS, lwIP, CMSIS and ST's HAL at pinned commits.
`cpp/platform/stm32-freertos/README.md` lists what a project of your own adds.
See also: [the platform seams](../modules/platform.md) ·
[ESP-IDF: one link](esp-idf-one-link.md).
