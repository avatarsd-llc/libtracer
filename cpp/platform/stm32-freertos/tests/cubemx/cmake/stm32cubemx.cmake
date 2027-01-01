# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The `stm32cubemx` target, as STM32CubeMX generates one: the HAL, CMSIS, FreeRTOS and lwIP
# include folders and definitions, and `stm32cubemx_sources`, their objects for an image. CubeMX
# copies those trees into the project; here each is fetched at configure time from a pinned commit,
# checked against its SHA-256, and never copied into this repository. Licences: FreeRTOS MIT, lwIP
# BSD-3-Clause, ST's HAL drivers BSD-3-Clause, CMSIS core and CMSIS device Apache-2.0.
include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)  # an extracted file carries the time it was extracted
endif()
set(_family ${STM32_FAMILY})
if(_family STREQUAL "h7")
    set(STM32_CAN fdcan)
    set(_chip STM32H743xx)
    set(_startup startup_stm32h743xx.s)
    set(_port ARM_CM7/r0p1)
    set(_can_driver fdcan)
else()
    set(STM32_CAN bxcan)
    set(_chip STM32F407xx)
    set(_startup startup_stm32f407xx.s)
    set(_port ARM_CM4F)
    set(_can_driver can)
endif()
string(TOUPPER ${_family} _FAMILY)

# stm32_fetch(<name> <repository> <commit> <sha256>): the source tree, in ${<name>_SOURCE_DIR}.
macro(stm32_fetch name repository commit sha256)
    FetchContent_Declare(${name}
        URL "https://github.com/${repository}/archive/${commit}.tar.gz"
        URL_HASH "SHA256=${sha256}"
        SOURCE_SUBDIR "no-cmake-project")  # sources only: no build of theirs is added
    FetchContent_MakeAvailable(${name})
endmacro()
# FreeRTOS-Kernel V11.1.0, lwIP 2.2.0, HAL H7 1.11.3 and F4 1.8.3, CMSIS core 5.9.0 (ST's copy),
# CMSIS device H7 1.10.4 and F4 2.6.10.
stm32_fetch(freertos FreeRTOS/FreeRTOS-Kernel dbf70559b27d39c1fdb68dfb9a32140b6a6777a0
    31e570365bc3feb7fbbfa36b93cbc4e2da22f4d02801a1b1513b0f25594f1cea)
stm32_fetch(lwip lwip-tcpip/lwip 0a0452b2c39bdd91e252aef045c115f88f6ca773
    72856d557f72911cf6826ef745c23c54822df83a474557823241164a1d1361aa)
stm32_fetch(cmsis_core STMicroelectronics/cmsis-core 1a2f783395dd72778a98ebe7771f36ca1c30a35e
    0dd7b9316c8ff157479d8a7ee21c2734f7ef543ffbd6bf680fdba631d2381853)
if(_family STREQUAL "h7")
    stm32_fetch(hal STMicroelectronics/stm32h7xx-hal-driver fec141ce999da655a48e1a15db83a72d564a1312
        1ef8c31348e9e798c574e12ff061dc4cb92bc679f0d5358bd30d34c368b01474)
    stm32_fetch(cmsis_device STMicroelectronics/cmsis-device-h7 faccfec37f82f7a1319c21638111b0f7335de7fe
        cf7b6a3ea1840d8d2a06341c30e4ce439af364e9f7aa3f655b9eea71ccd39436)
else()
    stm32_fetch(hal STMicroelectronics/stm32f4xx-hal-driver c2e1406d7ea4b73aa42b98ddeb75a8670b1a5a16
        a78844548d362a8548935f877201b3deafad9aac93fc4815bc3c2fa20f99dc02)
    stm32_fetch(cmsis_device STMicroelectronics/cmsis-device-f4 5f41fb29d22773896c780052bf61e47fc924d524
        7b70f5e3613eac5472426b206765620aa4192d96df1f21a3a5d84ea999f70c41)
endif()

add_library(stm32cubemx INTERFACE)
target_compile_definitions(stm32cubemx INTERFACE USE_HAL_DRIVER ${_chip})
target_include_directories(stm32cubemx INTERFACE
    "${CMAKE_CURRENT_LIST_DIR}/../${_family}"
    "${CMAKE_CURRENT_LIST_DIR}/../Core/Inc"
    "${CMAKE_CURRENT_LIST_DIR}/../../../tls"  # libtracer_stm32_tls.h, for FreeRTOSConfig.h
    "${hal_SOURCE_DIR}/Inc"
    "${cmsis_device_SOURCE_DIR}/Include"
    "${cmsis_core_SOURCE_DIR}/Include"
    "${freertos_SOURCE_DIR}/include"
    "${freertos_SOURCE_DIR}/portable/GCC/${_port}"
    "${lwip_SOURCE_DIR}/src/include"
    "${lwip_SOURCE_DIR}/contrib/ports/freertos/include")

file(GLOB _lwip_core "${lwip_SOURCE_DIR}/src/core/*.c" "${lwip_SOURCE_DIR}/src/core/ipv4/*.c"
                     "${lwip_SOURCE_DIR}/src/api/*.c"
                     "${lwip_SOURCE_DIR}/src/netif/ethernet.c")
set(_hal "${hal_SOURCE_DIR}/Src/stm32${_family}xx_hal")
add_library(stm32cubemx_sources OBJECT
    "${cmsis_device_SOURCE_DIR}/Source/Templates/gcc/${_startup}"
    "${cmsis_device_SOURCE_DIR}/Source/Templates/system_stm32${_family}xx.c"
    "${_hal}.c" "${_hal}_cortex.c" "${_hal}_rcc.c" "${_hal}_rcc_ex.c" "${_hal}_${_can_driver}.c" "${_hal}_rng.c"
    "${freertos_SOURCE_DIR}/tasks.c" "${freertos_SOURCE_DIR}/queue.c" "${freertos_SOURCE_DIR}/list.c"
    "${freertos_SOURCE_DIR}/timers.c"
    "${freertos_SOURCE_DIR}/portable/GCC/${_port}/port.c"
    "${freertos_SOURCE_DIR}/portable/MemMang/heap_4.c"
    ${_lwip_core} "${lwip_SOURCE_DIR}/contrib/ports/freertos/sys_arch.c"
    "${CMAKE_CURRENT_LIST_DIR}/../Core/Src/freertos_hooks.c")
target_link_libraries(stm32cubemx_sources PUBLIC stm32cubemx)
target_link_options(stm32cubemx INTERFACE
    "-T${CMAKE_CURRENT_LIST_DIR}/../STM32_FLASH.ld" "-L${CMAKE_CURRENT_LIST_DIR}/../${_family}")
