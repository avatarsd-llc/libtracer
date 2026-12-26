/**
 * @file
 * @brief Ed25519 verify behind the crypto seam (#1995, maintainer ruling 397 of 2026-12-25): the
 *        build's backend under the shared acceptance policy, against RFC 8032 §7.1 and every
 *        Wycheproof Ed25519 verify vector.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built only when `LIBTRACER_NOISE_CRYPTO` names a backend, and each CI leg runs it on its own
 * backend, so sodium, openssl and psa all answer the same table:
 *
 * - every vector's final verdict is Wycheproof's: `valid` accepted, `invalid` and `acceptable`
 *   refused, so every backend gives the same verdict on each;
 * - every vector the trimmed file classes `policy` (a signature not 64 bytes, `S` at or above
 *   `L`, an `R` or `A` that is not a canonical point of prime order) is refused by the policy
 *   alone, before any backend, and every `maths` vector passes the policy, so the policy is exact
 *   and no backend's own edge-case rules decide a verdict.
 */

#include "libtracer/noise/ed25519.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <vector>

#include "libtracer/noise/security_noise.hpp"
#include "test_support.hpp"
#include "vectors/ed25519_vectors.hpp"

namespace {

namespace noise = tr::net::noise;
using crypto_t = noise::default_crypto_t;
using tr::testing::check;

/** @brief The bytes of the hex string @p hex. */
std::vector<std::byte> unhex(std::string_view hex) {
    std::vector<std::byte> out;
    const auto nibble = [](char c) {
        return static_cast<std::uint8_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
        out.push_back(static_cast<std::byte>(nibble(hex[i]) << 4 | nibble(hex[i + 1])));
    return out;
}

/** @brief A 32-byte key from hex. */
noise::key32_t key(std::string_view hex) {
    noise::key32_t k{};
    const auto b = unhex(hex);
    for (std::size_t i = 0; i < k.size() && i < b.size(); ++i) k[i] = b[i];
    return k;
}

void test_rfc8032() {
    std::printf("RFC 8032 section 7.1, tests 1 to 3 (%s):\n", crypto_t::kName);
    struct row_t {
        std::string_view pk, msg, sig;
    };
    constexpr std::array<row_t, 3> kRows{{
        {"d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
         "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e3970"
         "1cf9b46bd25bf5f0595bbe24655141438e7a100b"},
        {"3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
         "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613"
         "d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
        {"fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025", "af82",
         "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac18ff9b538d16f290ae67f760"
         "984dc6594a7c15e9716ed28dc027beceea1ec40a"},
    }};
    for (const row_t& r : kRows) {
        const auto msg = unhex(r.msg);
        auto sig = unhex(r.sig);
        const std::span<const std::byte, 64> s{sig.data(), 64};
        check(noise::ed25519_verify<crypto_t>(key(r.pk), msg, s), "the RFC signature verifies");
        sig[0] ^= std::byte{0x01};
        check(!noise::ed25519_verify<crypto_t>(key(r.pk), msg, s), "a changed R is refused");
    }
}

void test_wycheproof() {
    namespace wp = tr::testing::wycheproof_ed25519;
    std::printf("Wycheproof Ed25519, %zu vectors (%s):\n", wp::kTests.size(), crypto_t::kName);
    int wrong = 0;
    int policy_wrong = 0;
    for (const wp::test_t& t : wp::kTests) {
        const auto msg = unhex(t.msg);
        const auto sig = unhex(t.sig);
        const noise::key32_t pk = key(t.pk);
        const bool sized = sig.size() == 64;
        const bool admitted = sized && noise::ed25519_policy::admits(
                                           pk, std::span<const std::byte, 64>{sig.data(), 64});
        const bool accepted = sized && noise::ed25519_verify<crypto_t>(
                                           pk, msg, std::span<const std::byte, 64>{sig.data(), 64});
        if (accepted != (t.result == "valid")) {
            ++wrong;
            std::printf("  [MISMATCH] tcId %d (%s, %.*s): %s\n", t.id, t.result.data(),
                        static_cast<int>(t.flags.size()), t.flags.data(),
                        accepted ? "accepted" : "refused");
        }
        if (admitted != (t.cls == "maths")) {
            ++policy_wrong;
            std::printf("  [POLICY] tcId %d (%.*s): %s by the policy\n", t.id,
                        static_cast<int>(t.flags.size()), t.flags.data(),
                        admitted ? "admitted" : "refused");
        }
    }
    check(wrong == 0, "valid accepted; invalid and acceptable refused, on this backend");
    check(policy_wrong == 0,
          "the policy refuses exactly the vectors classed policy, before any backend");
}

}  // namespace

int main() {
    if (!crypto_t::init()) return 1;
    test_rfc8032();
    test_wycheproof();
    return tr::testing::summary("ed25519_test");
}
