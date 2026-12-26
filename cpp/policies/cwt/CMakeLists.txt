# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The CWT verifier policy module (#1995): a CWT (RFC 8392) signed with COSE_Sign1 (RFC 9052)
# under Ed25519, behind the verifier seam (RFC-0038 §6.9). Optional and outside core:
# cpp/core/CMakeLists.txt adds this folder, and with LIBTRACER_CWT_VERIFIER off (the default) it
# configures nothing, so core links no crypto and no CBOR. On, it makes the header-only INTERFACE
# target `libtracer_cwt` (alias and export name `libtracer::cwt`) over the Noise module: Ed25519
# comes through the Noise link's crypto backend, so the module brings no crypto library of its
# own (maintainer rulings of 2026-12-25 on #1995, among them ruling 397).
option(LIBTRACER_CWT_VERIFIER "Build the CWT/COSE_Sign1 Ed25519 verifier policy module (needs a Noise crypto backend)" OFF)
if(LIBTRACER_CWT_VERIFIER)
    if(NOT TARGET libtracer_noise)
        message(FATAL_ERROR "LIBTRACER_CWT_VERIFIER=ON verifies through the Noise link's crypto "
            "backend: set LIBTRACER_NOISE_CRYPTO to openssl, sodium or psa.")
    endif()
    add_library(libtracer_cwt INTERFACE)
    add_library(libtracer::cwt ALIAS libtracer_cwt)
    set_target_properties(libtracer_cwt PROPERTIES EXPORT_NAME cwt)
    target_link_libraries(libtracer_cwt INTERFACE libtracer_noise)
    target_include_directories(libtracer_cwt INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_features(libtracer_cwt INTERFACE cxx_std_23)
    message(STATUS "libtracer: CWT verifier policy module = ON (crypto: ${LIBTRACER_NOISE_CRYPTO})")
endif()
