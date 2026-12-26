# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The noise link module (#3254): Noise over any byte link (udp, tcp, ws), header-only, with its
# crypto drawn from the platform's `crypto` seam. cpp/core/CMakeLists.txt adds this folder.
#
# Its crypto backend (RFC-0033, #2072) is one compile-time choice, with no runtime switch.
# `none` (the default) configures nothing, so a build without the Noise link compiles none of it
# and links no crypto library. Any other value makes the header-only INTERFACE target
# `libtracer_noise` (alias and export name `libtracer::noise`), which links links/common (and so
# core), and carries the backend library and the
# `LIBTRACER_NOISE_CRYPTO_<BACKEND>` define that `security_noise.hpp` aliases as
# `tr::net::noise::default_crypto_t`. The core library itself stays crypto-free (ADR-0045).
#   openssl  libcrypto 3 (find_package(OpenSSL))
#   sodium   libsodium (sodium.h + libsodium)
#   psa      mbedTLS through PSA: an existing MbedTLS::tfpsacrypto / MbedTLS::mbedcrypto
#            target, else find_package(MbedTLS), else psa/crypto.h + libtfpsacrypto or
#            libmbedcrypto on the search path. Build it with MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS
#            (see the psa-crypto block's libtracer/platform/crypto.hpp).
set(LIBTRACER_NOISE_CRYPTO "none" CACHE STRING
    "Crypto backend of the Noise link module (none, openssl, sodium, psa)")
set_property(CACHE LIBTRACER_NOISE_CRYPTO PROPERTY STRINGS none openssl sodium psa)
if(NOT LIBTRACER_NOISE_CRYPTO STREQUAL "none")
    libtracer_require_seams("LIBTRACER_NOISE_CRYPTO=${LIBTRACER_NOISE_CRYPTO}" crypto)
    add_library(libtracer_noise INTERFACE)
    add_library(libtracer::noise ALIAS libtracer_noise)
    set_target_properties(libtracer_noise PROPERTIES EXPORT_NAME noise)
    target_link_libraries(libtracer_noise INTERFACE libtracer_links_common)
    set(_libtracer_noise_dependency "")
    # The platform's crypto seam (#3253): the block that answers libtracer/platform/crypto.hpp
    # with the backend named here.
    target_include_directories(libtracer_noise INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        "$<BUILD_INTERFACE:${LIBTRACER_PLATFORM_CRYPTO_DIR_${LIBTRACER_NOISE_CRYPTO}}>"
        $<INSTALL_INTERFACE:include>)
    target_compile_features(libtracer_noise INTERFACE cxx_std_23)
    if(LIBTRACER_NOISE_CRYPTO STREQUAL "openssl")
        find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
        target_link_libraries(libtracer_noise INTERFACE OpenSSL::Crypto)
        set(_libtracer_noise_dependency "find_dependency(OpenSSL 3 COMPONENTS Crypto)")
        target_compile_definitions(libtracer_noise INTERFACE LIBTRACER_NOISE_CRYPTO_OPENSSL=1)
    elseif(LIBTRACER_NOISE_CRYPTO STREQUAL "sodium")
        find_path(LIBTRACER_SODIUM_INCLUDE_DIR sodium.h)
        find_library(LIBTRACER_SODIUM_LIBRARY NAMES sodium libsodium)
        if(NOT LIBTRACER_SODIUM_INCLUDE_DIR OR NOT LIBTRACER_SODIUM_LIBRARY)
            message(FATAL_ERROR "LIBTRACER_NOISE_CRYPTO=sodium but libsodium was not found "
                "(install libsodium-dev, or set CMAKE_PREFIX_PATH).")
        endif()
        target_include_directories(libtracer_noise SYSTEM INTERFACE "${LIBTRACER_SODIUM_INCLUDE_DIR}")
        target_link_libraries(libtracer_noise INTERFACE "${LIBTRACER_SODIUM_LIBRARY}")
        target_compile_definitions(libtracer_noise INTERFACE LIBTRACER_NOISE_CRYPTO_SODIUM=1)
    elseif(LIBTRACER_NOISE_CRYPTO STREQUAL "psa")
        if(NOT TARGET MbedTLS::tfpsacrypto AND NOT TARGET MbedTLS::mbedcrypto)
            find_package(MbedTLS CONFIG QUIET)
        endif()
        if(TARGET MbedTLS::tfpsacrypto)
            target_link_libraries(libtracer_noise INTERFACE MbedTLS::tfpsacrypto)
            set(_libtracer_noise_dependency "find_dependency(MbedTLS CONFIG)")
        elseif(TARGET MbedTLS::mbedcrypto)
            target_link_libraries(libtracer_noise INTERFACE MbedTLS::mbedcrypto)
            set(_libtracer_noise_dependency "find_dependency(MbedTLS CONFIG)")
        else()
            find_path(LIBTRACER_PSA_INCLUDE_DIR psa/crypto.h)
            find_library(LIBTRACER_PSA_LIBRARY NAMES tfpsacrypto mbedcrypto)
            if(NOT LIBTRACER_PSA_INCLUDE_DIR OR NOT LIBTRACER_PSA_LIBRARY)
                message(FATAL_ERROR "LIBTRACER_NOISE_CRYPTO=psa but no PSA Crypto library was "
                    "found (an MbedTLS CMake package, or psa/crypto.h and libmbedcrypto; set "
                    "CMAKE_PREFIX_PATH).")
            endif()
            target_include_directories(libtracer_noise SYSTEM INTERFACE "${LIBTRACER_PSA_INCLUDE_DIR}")
            target_link_libraries(libtracer_noise INTERFACE "${LIBTRACER_PSA_LIBRARY}")
        endif()
        target_compile_definitions(libtracer_noise INTERFACE LIBTRACER_NOISE_CRYPTO_PSA=1)
        # Ed25519 verify on psa: mbedTLS has none, so the block vendors Monocypher 4.0.2
        # (maintainer decision 2026-12-25, #1995; vendor/monocypher/README.md). Kept for #1995's
        # verify; nothing in the Noise link calls it. Only this backend compiles it.
        enable_language(C)
        set(_libtracer_monocypher_dir "${LIBTRACER_PLATFORM_CRYPTO_DIR_psa}/../vendor/monocypher")
        add_library(libtracer_monocypher STATIC "${_libtracer_monocypher_dir}/monocypher.c"
                                                "${_libtracer_monocypher_dir}/monocypher-ed25519.c")
        add_library(libtracer::monocypher ALIAS libtracer_monocypher)
        set_target_properties(libtracer_monocypher PROPERTIES EXPORT_NAME monocypher
                                                              POSITION_INDEPENDENT_CODE ON)
        target_include_directories(libtracer_monocypher SYSTEM PUBLIC
            $<BUILD_INTERFACE:${_libtracer_monocypher_dir}>
            $<INSTALL_INTERFACE:include/libtracer/monocypher>)
        target_link_libraries(libtracer_noise INTERFACE libtracer_monocypher)
    else()
        message(FATAL_ERROR "LIBTRACER_NOISE_CRYPTO='${LIBTRACER_NOISE_CRYPTO}': expected one of "
            "none, openssl, sodium, psa.")
    endif()
    message(STATUS "libtracer: Noise link crypto backend = ${LIBTRACER_NOISE_CRYPTO}")
    # What the installed package re-finds for this target (cpp/core/CMakeLists.txt), when the
    # backend is an imported target; a library found by path is exported by path.
    set(LIBTRACER_NOISE_PACKAGE_DEPENDENCY "${_libtracer_noise_dependency}" PARENT_SCOPE)
endif()
