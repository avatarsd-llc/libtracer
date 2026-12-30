/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/**
 * @file
 * @brief `<sys/random.h>`, which newlib lacks (#3262): `getrandom` over newlib's `getentropy`,
 *        whose source is the project's `_getentropy` (the chip's RNG). Without one it fails, as
 *        the callers allow for.
 */
#pragma once

#include <reent.h>
#include <stddef.h>
#include <sys/types.h>

/** @brief Fill @p out with @p size random bytes, at most 256. Never blocks for entropy. */
static inline ssize_t getrandom(void* out, size_t size, unsigned int flags) {
    (void)flags;
    return _getentropy_r(_REENT, out, size) == 0 ? (ssize_t)size : -1;
}
