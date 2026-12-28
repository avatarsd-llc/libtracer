/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief mbedTLS user config for the delivery_bench example (MBEDTLS_USER_CONFIG_FILE): static PSA
 * key slots, sized for the Noise arm's two links, their two node keys, and nothing else.
 *
 * Without static slots every key import allocates, every session and handshake key included,
 * and the psa-crypto backend refuses to build. The rule (docs/modules/security-noise.md): at
 * least 6 slots per Noise link (two sessions of two keys during a rekey, the handshake's
 * ephemeral key, and its cipher during one message), one per node static key, plus the peak of
 * the image's other PSA users, each slot as large as the largest key imported. The delivery_bench
 * image holds two links and two node keys (one per end) and no other PSA user: 14 slots of 32 B.
 *
 * With IDF v6.0's mbedTLS 4 the two sizes must skip mbedTLS's own config-check unit, which
 * refuses PSA values from this file; the guard is a no-op on mbedTLS 3.6.
 */
#pragma once

#define MBEDTLS_PSA_STATIC_KEY_SLOTS
#undef MBEDTLS_PSA_KEY_STORE_DYNAMIC
#if !defined(MBEDTLS_CONFIG_CHECK_WASSET_MBEDTLS_PSA_KEY_SLOT_COUNT)
#define MBEDTLS_PSA_KEY_SLOT_COUNT 14
#define MBEDTLS_PSA_STATIC_KEY_SLOT_BUFFER_SIZE 32
#endif
