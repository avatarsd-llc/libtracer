/**
 * @file
 * @brief Host stand-in for lwIP's light protection (see api.h).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#define SYS_ARCH_DECL_PROTECT(lev) int lev = 0 /**< @brief The saved level. */
#define SYS_ARCH_PROTECT(lev) ((void)(lev))    /**< @brief Enter (a no-op on the host). */
#define SYS_ARCH_UNPROTECT(lev) ((void)(lev))  /**< @brief Leave (a no-op on the host). */
