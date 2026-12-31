# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The toolchain file: arm-none-eabi, newlib-nano, no exceptions, no RTTI. BAREMETAL_CPU picks the
# core; the image of a smaller one runs on a larger one.
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_C_COMPILER arm-none-eabi-gcc)
set(CMAKE_CXX_COMPILER arm-none-eabi-g++)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES BAREMETAL_CPU)

set(BAREMETAL_CPU cortex-m0 CACHE STRING "The core this project targets, as -mcpu names it")
set(CMAKE_C_FLAGS_INIT "-mcpu=${BAREMETAL_CPU} -mthumb -ffunction-sections -fdata-sections")
set(CMAKE_CXX_FLAGS_INIT "${CMAKE_C_FLAGS_INIT} -fno-exceptions -fno-rtti")
set(CMAKE_BUILD_TYPE_INIT MinSizeRel)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-mcpu=${BAREMETAL_CPU} -mthumb --specs=nano.specs -Wl,--gc-sections")
