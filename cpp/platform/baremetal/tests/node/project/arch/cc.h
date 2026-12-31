/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/** @file @brief lwIP's port header: newlib's types and errno, and no output. */
#pragma once

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/types.h>

#define LWIP_ERRNO_STDINCLUDE 1
#define LWIP_NO_CTYPE_H 1
/** @brief Local ports and sequence numbers: board.cpp's, where a chip has a generator to read. */
#ifdef __cplusplus
extern "C"
#endif
    uint32_t
    board_random(void);
#define LWIP_RAND() board_random()
#define LWIP_PLATFORM_DIAG(x)
#define LWIP_PLATFORM_ASSERT(x) abort()
