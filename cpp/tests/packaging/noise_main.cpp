/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Downstream consumer of the INSTALLED Noise module (#3253): compiled against an install
 * prefix configured with a LIBTRACER_NOISE_CRYPTO backend, with that backend's
 * LIBTRACER_NOISE_CRYPTO_<BACKEND> define. security_noise.hpp includes the crypto seam,
 * libtracer/platform/crypto.hpp, so the compile fails if the install left the backend out.
 * core-ci's Noise legs compile it, syntax only: it names no symbol a link would need.
 */
#include <libtracer/security_noise.hpp>

static_assert(tr::net::noise::crypto_backend<tr::net::noise::default_crypto_t>,
              "the installed crypto seam answers with a Noise backend");

int main() { return 0; }
