/**
 * @file
 * @brief Where the conformance vectors are, resolved when the test runs (#2990).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The vectors (`tests/conformance/vectors/v1`) used to reach 22 test files as an absolute
 * compile definition, and 13 of them carried their own identical `vector_bytes`. The absolute
 * path made every one of those objects depend on where the checkout sits: a CI job that
 * builds from a per-run directory compiled them anew on every run instead of hitting the
 * compiler cache. Now no object carries the path. CMake sets `LIBTRACER_VECTORS_DIR` in every
 * test's ctest `ENVIRONMENT`, and the tests read it here.
 *
 * A test binary run by hand, outside ctest, needs the variable set the same way. Without it
 * the test stops at the first vector it needs and names the variable, instead of failing on an
 * empty file. The conformance driver (`conformance_runner`) is the one exception: tools outside
 * ctest launch it from the repo root, so it resolves the directory itself (see its `main`).
 *
 * `tr::testing` is a tests-only namespace — it is not a layer in the L0..L5 model and nothing
 * under `core/src` or `core/include` may name it.
 */
#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

namespace tr::testing {

/**
 * @brief The conformance vectors' root, from `LIBTRACER_VECTORS_DIR`.
 *
 * Exits with status 2 when the variable is unset or empty, naming it: a vector that cannot be
 * found is a test-environment error, not a protocol result.
 */
inline std::filesystem::path vectors_dir() {
    const char* const dir = std::getenv("LIBTRACER_VECTORS_DIR");
    if (dir == nullptr || *dir == '\0') {
        std::fputs(
            "LIBTRACER_VECTORS_DIR is not set: ctest sets it; to run this test by hand, "
            "set it to tests/conformance/vectors/v1 in the checkout\n",
            stderr);
        std::exit(2);
    }
    return dir;
}

/**
 * @brief The raw bytes of conformance vector @p case_dir's `input.bin`.
 *
 * Exits with status 2 and names the path when the file does not open. A vector that is missing
 * or misspelled is a test-tree error, and an empty answer would only resurface later as a
 * confusing mismatch.
 */
inline std::vector<std::byte> vector_bytes(std::string_view case_dir) {
    const std::filesystem::path p = vectors_dir() / case_dir / "input.bin";
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "conformance vector not found: %s\n", p.string().c_str());
        std::exit(2);
    }
    const std::vector<char> raw((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i)
        out[i] = static_cast<std::byte>(static_cast<unsigned char>(raw[i]));
    return out;
}

}  // namespace tr::testing
