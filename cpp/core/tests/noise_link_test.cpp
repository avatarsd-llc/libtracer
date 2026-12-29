/**
 * @file
 * @brief The Noise link (reference/23, RFC-0038, #3336): an XXpsk3 first contact and IKpsk2
 *        link-ups and rekeys over a Noise session, on an in-memory carrier where every datagram
 *        is counted, and over real UDP between two graph nodes.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * What a case here has to prove:
 *
 *   - a first contact is three handshake messages and a confirmation at once; an IKpsk2
 *     link-up two and the confirmation; the initiator reports `UP` only after the
 *     acknowledgement;
 *   - the link reproduces the RFC-0038 vectors' datagrams byte for byte from their inputs;
 *   - a wrong PSK or a replay is refused at the first-message MAC or the counter, counted,
 *     unanswered, with no X25519, no allocation and no draw from the link's source;
 *   - each side asks its verifier once per handshake, never on a rekey; a refusal is counted,
 *     silent, and holds a DIAL link refused until the application releases it;
 *   - the verified subject reaches every frame, across a rekey, and goes with the last session;
 *   - `revoke` ends every session and handshake bound to a key, a verified one still in a
 *     handshake slot included, and nothing is decrypted after it returns;
 *   - a handshake step's X25519 and verifier call run with the lock released: a sender, an
 *     accessor or `revoke` arriving during it does not wait, and a revoked step publishes
 *     nothing (#3600);
 *   - retransmission, the attempt deadline and the responder's expiry run only on `now`;
 *   - the state is one block at rest and one handshake slot per handshake, from the link's own
 *     `memory.state`;
 *   - the door and the terminus of a relaying node judge the same subject;
 *   - the mark survives a responder reboot only through a mark store (#2075);
 *   - a connection SPEC creates the link through the kind's factory (#2064).
 *
 * The allocation rows count every `malloc` family call in the process (glibc only, and not
 * under a sanitizer, which owns `malloc` itself); elsewhere they are skipped, not passed.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <expected>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "ctor_egress.hpp"
#include "factory_refusal.hpp"
#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_borrowed.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/udp/transport_udp.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)
#include "transport_vertex_test_access.hpp"

/** @name Process-wide allocation counter (glibc, no sanitizer) */
/** @{ */
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LT_NOISE_SANITIZED 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LT_NOISE_SANITIZED 1
#endif

#if defined(__GLIBC__) && !defined(LT_NOISE_SANITIZED)
/** @brief Whether this build counts allocations (glibc, no sanitizer). */
inline constexpr bool kCountsAllocations = true;
/** @brief Allocation calls since process start. Atomic: the UDP cases run receive threads. */
static std::atomic<std::size_t> g_allocations{0};

extern "C" {
void* __libc_malloc(std::size_t);
void* __libc_calloc(std::size_t, std::size_t);
void* __libc_realloc(void*, std::size_t);
void* __libc_memalign(std::size_t, std::size_t);
void __libc_free(void*);

/** @brief Counting `malloc`. */
void* malloc(std::size_t n) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    return __libc_malloc(n);
}
/** @brief Counting `calloc`. */
void* calloc(std::size_t c, std::size_t n) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    return __libc_calloc(c, n);
}
/** @brief Counting `realloc`. */
void* realloc(void* p, std::size_t n) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    return __libc_realloc(p, n);
}
/** @brief Counting `aligned_alloc`. */
void* aligned_alloc(std::size_t a, std::size_t n) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    return __libc_memalign(a, n);
}
/** @brief Counting `posix_memalign`. */
int posix_memalign(void** out, std::size_t a, std::size_t n) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    *out = __libc_memalign(a, n);
    return *out != nullptr ? 0 : 12;  // ENOMEM
}
/** @brief Plain `free`. */
void free(void* p) { __libc_free(p); }
}
#else
/** @brief Whether this build counts allocations (glibc, no sanitizer). */
inline constexpr bool kCountsAllocations = false;
/** @brief Allocation calls since process start (not counted on this build). */
static std::atomic<std::size_t> g_allocations{0};
#endif
/** @} */

/** @brief A nonce limit is unreachable by sending, so a test moves the send nonce there; and a
 *         session's subject is fixed, so a test replaces it. */
namespace tr::net {
struct noise_link_test_door_t {
    /** @brief Set the send nonce of @p l's current session to @p n. */
    template <class L>
    static void set_send_nonce(L& l, std::uint64_t n) {
        l.st_->current.send_nonce = n;
    }
    /** @brief Replace the subject @p l's session carries: the next frame it decrypts arrives
     *         under @p s. */
    template <class L>
    static void set_subject(L& l, std::string_view s) {
        l.st_->subject = *noise::subject_t::of(s);
    }
};
}  // namespace tr::net

namespace {

namespace noise = tr::net::noise;
using noise::counter_t;
using noise::key32_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::conn_role_t;
using tr::net::link_state_t;
using tr::net::noise_config_t;
using tr::testing::check;

/** @brief Parse a hex literal (spaces ignored) into bytes; test inputs only. */
std::vector<std::byte> unhex(std::string_view s) {
    std::vector<std::byte> out;
    auto nib = [](char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    int hi = -1;
    for (const char c : s) {
        if (c == ' ') continue;
        if (hi < 0) {
            hi = nib(c);
            continue;
        }
        out.push_back(static_cast<std::byte>((hi << 4) | nib(c)));
        hi = -1;
    }
    return out;
}

/** @brief A 32-byte key from hex. */
key32_t key(std::string_view s) {
    key32_t k{};
    const auto b = unhex(s);
    std::memcpy(k.data(), b.data(), k.size());
    return k;
}

/** @brief The fleet PSK of the RFC-0038 vectors, `00 01 … 1f`. */
const key32_t kPsk = key("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");

/** @brief How many of the next hashes fail: a case's backend failure. */
std::atomic<int> g_hash_fails{0};
/** @brief X25519 operations (key generation and agreement) since process start. */
std::atomic<std::size_t> g_x25519{0};
/** @brief Successful ChaCha20-Poly1305 opens since process start. */
std::atomic<std::size_t> g_opens{0};

/** @brief Keys the backend holds now: one per keyed cipher and key pair, as a PSA build holds
 *         one key slot for each. */
std::atomic<std::size_t> g_keys_live{0};
/** @brief The most keys the backend may hold: a model of a PSA build's static key-slot table
 *         (`MBEDTLS_PSA_KEY_SLOT_COUNT`), on every backend. Unbounded unless a case sets it. */
std::atomic<std::size_t> g_key_slots{~std::size_t{0}};

/** @brief One modelled key slot: taken when its key is first set, freed on `clear` or at the
 *         key's end, and refused, as a full PSA table refuses an import, when none is free. */
class key_slot_t {
   public:
    key_slot_t() = default;
    key_slot_t(const key_slot_t&) = delete;
    key_slot_t& operator=(const key_slot_t&) = delete;
    ~key_slot_t() { release(); }
    /** @brief Take a slot unless this key already holds one; false when the table is full. */
    [[nodiscard]] bool take() noexcept {
        if (held_) return true;
        if (g_keys_live.load() >= g_key_slots.load()) return false;
        g_keys_live.fetch_add(1);
        held_ = true;
        return true;
    }
    /** @brief Free the slot, if this key holds one. */
    void release() noexcept {
        if (held_) g_keys_live.fetch_sub(1);
        held_ = false;
    }
    /** @brief Exchange slots with @p other, as their keys are exchanged. */
    void swap(key_slot_t& other) noexcept { std::swap(held_, other.held_); }

   private:
    bool held_ = false; /**< @brief Whether this key holds a slot. */
};

/**
 * @brief The build's backend with its X25519 operations and successful opens counted: what
 *        RFC-0038 §13.3 asks a refusal to prove ("runs no X25519"), and what the concurrent
 *        `revoke` case reads ("nothing decrypts after `revoke` returns").
 */
struct count_crypto_t : noise::default_crypto_t {
    /** @brief The wrapped backend. */
    using base_t = noise::default_crypto_t;
    /** @brief Hash, unless a case asked the next @ref g_hash_fails hashes to fail. */
    [[nodiscard]] static bool hash(std::span<const std::byte> a, std::span<const std::byte> b,
                                   key32_t& out) {
        if (g_hash_fails.load() > 0 && g_hash_fails.fetch_sub(1) > 0) return false;
        return base_t::hash(a, b, out);
    }
    /** @brief A key pair whose every operation is counted. */
    struct dh_key_t : base_t::dh_key_t {
        /** @brief Count, then take a key slot and generate the public key. */
        [[nodiscard]] bool set(const key32_t& priv, key32_t& pub) {
            g_x25519.fetch_add(1, std::memory_order_relaxed);
            return slot_.take() && base_t::dh_key_t::set(priv, pub);
        }
        /** @brief Release the key and its slot. */
        void clear() noexcept {
            base_t::dh_key_t::clear();
            slot_.release();
        }
        /** @brief Count, then agree. */
        [[nodiscard]] bool agree(const key32_t& peer, key32_t& out) const {
            g_x25519.fetch_add(1, std::memory_order_relaxed);
            return base_t::dh_key_t::agree(peer, out);
        }

       private:
        key_slot_t slot_; /**< @brief The modelled slot. */
    };
    /** @brief A cipher whose successful opens are counted, holding a modelled key slot while
     *         keyed. */
    struct aead_t : base_t::aead_t {
        /** @brief Exchange keys and their slots with @p other. */
        void swap(aead_t& other) noexcept {
            base_t::aead_t::swap(other);
            slot_.swap(other.slot_);
        }
        /** @brief Take a key slot, then key the cipher. */
        [[nodiscard]] bool set_key(const key32_t& k) {
            return slot_.take() && base_t::aead_t::set_key(k);
        }
        /** @brief Release the key and its slot. */
        void clear() noexcept {
            base_t::aead_t::clear();
            slot_.release();
        }
        /** @brief Open, and count it when the tag verified. */
        [[nodiscard]] bool open(std::uint64_t n, std::span<const std::byte> ad,
                                std::span<const std::byte> ct, std::byte* out) {
            const bool ok = base_t::aead_t::open(n, ad, ct, out);
            if (ok) g_opens.fetch_add(1, std::memory_order_relaxed);
            return ok;
        }

       private:
        key_slot_t slot_; /**< @brief The modelled slot. */
    };
};
static_assert(noise::crypto_backend<count_crypto_t>);

/** @brief The backend every link here runs on. */
using B = count_crypto_t;

/** @brief One device of the `ed25519-to-x25519` vector. */
struct device_t {
    std::string_view seed;      /**< @brief The ed25519 seed. */
    std::string_view ed_public; /**< @brief Its ed25519 public key. */
    std::string_view x_public;  /**< @brief Its X25519 public key. */
};
/** @brief Device A, the vectors' initiator. */
constexpr device_t kDeviceA{"606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f",
                            "174553b456dddfc6908ecab1c101fe6ab21e2baa0617795b7d43a63482993fd5",
                            "e240f142b821efa128c8a1b1ee98c5c2d0d6186429edeedd3cccde89f7bf754a"};
/** @brief Device B, the vectors' responder. */
constexpr device_t kDeviceB{"808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f",
                            "cd14b37f956e953194ff7fb73b3d81dcc561d61a7538094b7c3e1a643ee5f3aa",
                            "3de70cb2b9bb0bda3873d13e8a7cf4ea870dabeb296caa1dfce0a5f411c8d234"};
/** @brief A third node key, the vectors' bare X25519 client key, used as device C. */
constexpr std::string_view kDeviceCPrivate =
    "a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf";
/** @brief Its X25519 public key. */
constexpr std::string_view kDeviceCPublic =
    "605a725d2a4adfeeb1a29e17edd621c1b7593ee8cdbc44ac6c4ab6e2f805d23c";
/** @brief Device A's credential in the vectors (29 B). */
constexpr std::string_view kCredA = "opaque credential of device A";
/** @brief Device B's credential in the vectors (61 B). */
constexpr std::string_view kCredB = "opaque credential of device B, which the library never parses";

/** @brief A VALUE TLV over @p payload: one complete Tracer frame. */
std::vector<std::byte> value_frame(std::string_view payload) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::as_bytes(std::span(payload)));
    return out;
}

/** @brief The deadlines of the in-memory cases: retry 10 to 40, attempt 1000, pending 500. */
constexpr noise::timing_t kMemTiming{
    .retry = 10, .retry_cap = 40, .attempt = 1000, .pending_expiry = 500};
/** @brief The deadlines of the UDP cases, in nanoseconds: retry 20 ms, attempt 2 s. */
constexpr noise::timing_t kUdpTiming{.retry = 20'000'000,
                                     .retry_cap = 200'000'000,
                                     .attempt = 2'000'000'000,
                                     .pending_expiry = 2'000'000'000};

/**
 * @brief The application's seams for a test: one PSK under one name, the node's ed25519 key
 *        and credential, the peer key for an IKpsk2 link-up, a verifier policy that accepts or
 *        refuses, the link list `revoke` walks, a counter, and either a list of fixed ephemeral
 *        keys (the vectors') or a deterministic test generator.
 *
 * The generator is NOT a random source; an application injects a cryptographic one.
 */
struct test_host_t {
    /** @brief A host whose node key is device @p device's (0 = A, 1 = B), or, for 2, the
     *         vectors' bare X25519 client key (device C here), or, for 3, no key at all, and
     *         whose links run on @p timing. */
    explicit test_host_t(int device = 0, noise::timing_t timing = kMemTiming) : deadlines(timing) {
        (void)B::init();
        if (device == 2) {
            installed = key_.install_x25519(key(kDeviceCPrivate));
            return;
        }
        if (device == 3) return;
        const device_t& d = device == 0 ? kDeviceA : kDeviceB;
        installed = key_.install_ed25519(key(d.seed), key(d.ed_public));
    }
    test_host_t(const test_host_t&) = delete;
    test_host_t& operator=(const test_host_t&) = delete;

    key32_t psk_key = kPsk;                       /**< @brief The one key in the store. */
    std::string_view name = "link-psk";           /**< @brief Its key-store name. */
    std::vector<key32_t> fixed{};                 /**< @brief Ephemeral keys to hand out first. */
    std::size_t used = 0;                         /**< @brief How many of @ref fixed are used. */
    std::uint64_t state = 0x9E3779B97F4A7C15;     /**< @brief The test generator's state. */
    std::uint64_t counter = 0;                    /**< @brief The last counter handed out. */
    std::optional<std::uint64_t> counter_fixed{}; /**< @brief A counter to hand out instead. */
    std::optional<key32_t> peer{};                /**< @brief The peer key `peer_key` answers. */
    std::string subject = "peer";                 /**< @brief The subject `verify` answers. */
    std::vector<std::pair<key32_t, std::string>> named{}; /**< @brief Per-key subjects. */
    bool refuse_all = false;                              /**< @brief `verify` refuses every key. */
    std::vector<key32_t> refused{};                       /**< @brief Keys `verify` refuses. */
    std::vector<std::pair<key32_t, std::vector<std::byte>>> asked{}; /**< @brief verify calls. */
    std::mutex mu;             /**< @brief Guards the policy's state. */
    bool installed = false;    /**< @brief The node key installed. */
    noise::timing_t deadlines; /**< @brief What `timing()` answers; set before any link. */
    /** @brief Run as `verify` begins, before the policy's lock: a test holds a handshake step
     *         there (#3600). */
    std::function<void()> on_verify{};
    /** @brief Run as `ephemeral` begins: a test holds a handshake step there (#3600). */
    std::function<void()> on_ephemeral{};

    /** @brief Present @p c in every handshake that carries this node's key. */
    void set_credential(std::string_view c) {
        cred_.assign(reinterpret_cast<const std::byte*>(c.data()),
                     reinterpret_cast<const std::byte*>(c.data()) + c.size());
        (void)key_.set_credential(cred_);
    }
    /** @brief Make `verify` refuse @p k from now on (the policy's change before `revoke`). */
    void refuse(const key32_t& k) {
        const std::lock_guard lock(mu);
        refused.push_back(k);
    }
    /** @brief How many times `verify` was asked. */
    std::size_t asks() {
        const std::lock_guard lock(mu);
        return asked.size();
    }

    /** @brief The key store: @ref psk_key under @ref name, with its MAC key, at a stable
     *         address the link borrows. */
    const noise::psk_t* psk(std::string_view ref) {
        if (ref != name || !store_.set<B>(psk_key)) return nullptr;
        return &store_;
    }
    /** @brief The node's static key. */
    [[nodiscard]] const noise::node_key_t<B>& node_key() const { return key_; }
    /** @brief The peer key for an IKpsk2 link-up, when the test supplied one. */
    bool peer_key(std::uint64_t, key32_t& out) {
        if (!peer) return false;
        out = *peer;
        return true;
    }
    /** @brief The verifier policy: accept with @ref subject, unless refused. */
    std::optional<noise::subject_t> verify(const noise::static_key_t& k,
                                           std::span<const std::byte> cred) {
        if (on_verify) on_verify();
        const std::lock_guard lock(mu);
        asked.emplace_back(k, std::vector<std::byte>(cred.begin(), cred.end()));
        if (refuse_all || std::find(refused.begin(), refused.end(), k) != refused.end())
            return std::nullopt;
        for (const auto& [k2, name] : named)
            if (k2 == k) return noise::subject_t::of(name);
        return noise::subject_t::of(subject);
    }
    /** @brief The list `revoke` walks. */
    noise::link_list_t& link_list() { return list_; }
    /** @brief The deadlines every link of this host runs on. */
    [[nodiscard]] const noise::timing_t& timing() const { return deadlines; }
    /** @brief The ephemeral source. */
    bool ephemeral(key32_t& out) {
        if (on_ephemeral) on_ephemeral();
        if (used < fixed.size()) {
            out = fixed[used++];
            return true;
        }
        for (std::size_t i = 0; i < out.size(); i += 8) {
            state += 0x9E3779B97F4A7C15;
            std::uint64_t z = state;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EB;
            z ^= z >> 31;
            std::memcpy(out.data() + i, &z, 8);
        }
        return true;
    }
    /** @brief The initiator counter. */
    std::uint64_t next_counter() { return counter_fixed ? *counter_fixed : ++counter; }

   private:
    noise::node_key_t<B> key_{};    /**< @brief The node's static key. */
    noise::link_list_t list_{};     /**< @brief The module's link list. */
    noise::psk_t store_{};          /**< @brief The key store's one entry. */
    std::vector<std::byte> cred_{}; /**< @brief The credential the key presents. */
};
static_assert(noise::link_host<test_host_t, B>);

/** @brief A host with every seam but the verifier: no Noise link builds over it (RFC-0038
 *         §6.9, "a link configured for this binding MUST have a policy"). */
struct no_policy_host_t {
    /** @brief The key store. */
    const noise::psk_t* psk(std::string_view) { return nullptr; }
    /** @brief The node's static key. */
    [[nodiscard]] const noise::node_key_t<B>& node_key() const;
    /** @brief No peer key. */
    bool peer_key(std::uint64_t, key32_t&) { return false; }
    /** @brief The list `revoke` walks. */
    noise::link_list_t& link_list();
    /** @brief The ephemeral source. */
    bool ephemeral(key32_t&) { return false; }
    /** @brief The initiator counter. */
    std::uint64_t next_counter() { return 0; }
    /** @brief The deadlines. */
    [[nodiscard]] const noise::timing_t& timing() const { return kMemTiming; }
};
static_assert(!noise::link_host<no_policy_host_t, B>,
              "a host without verify does not build a Noise link: no default policy, no open "
              "fallback");

/** @brief The addresses of the in-memory wire's two ends. */
constexpr std::uint64_t kAddrA = 0xA;
/** @brief See @ref kAddrA. */
constexpr std::uint64_t kAddrB = 0xB;
/** @brief An address that is neither end, for messages a stranger sends. */
constexpr std::uint64_t kAddrStranger = 0xC;

/** @brief One datagram on the in-memory wire. */
struct datagram_t {
    int from = 0;                 /**< @brief 0 = A, 1 = B. */
    std::uint64_t to = 0;         /**< @brief The address it was sent to. */
    std::vector<std::byte> bytes; /**< @brief Its bytes. */
};

/** @brief The in-memory wire: what each side sent, and what is queued for each side. */
struct mem_wire_t {
    std::vector<datagram_t> log;                   /**< @brief Every datagram, in order. */
    std::array<std::deque<datagram_t>, 2> inbox;   /**< @brief Queued for A (0) and B (1). */
    std::function<bool(const datagram_t&)> drop{}; /**< @brief Lose a datagram when true. */
};

/**
 * @brief An in-memory datagram carrier: a send is logged and queued for the other end, and
 *        the test pumps each queue, so every datagram is visible and the order is exact.
 */
class mem_carrier_t final : public tr::net::transport_t {
   public:
    /** @brief Side @p side (0 = A, 1 = B) of @p wire, accepting datagrams up to @p bound. */
    mem_carrier_t(mem_wire_t& wire, int side, std::size_t bound = 65535)
        : wire_(wire), side_(side), bound_(bound) {}
    /** @brief Unused by the Noise link, which always addresses its sends. */
    void send(std::span<const std::byte> frame) override {
        const std::span<const std::byte> one[1] = {frame};
        send_to(peer_address(), one);
    }
    /** @brief Unused by the Noise link, which always addresses its sends. */
    void send(std::span<const std::span<const std::byte>> iov) override {
        send_to(peer_address(), iov);
    }
    using tr::net::transport_t::send_to;
    /** @brief Log and queue one datagram. */
    void send_to(std::uint64_t to, std::span<const std::span<const std::byte>> iov) {
        datagram_t d{.from = side_, .to = to, .bytes = {}};
        for (const auto s : iov) d.bytes.insert(d.bytes.end(), s.begin(), s.end());
        wire_.log.push_back(d);
        if (wire_.drop && wire_.drop(d)) return;
        wire_.inbox[std::size_t(1 - side_)].push_back(std::move(d));
    }
    /** @brief Always up. */
    [[nodiscard]] bool ok() const noexcept { return true; }
    /** @brief The datagram bound. */
    [[nodiscard]] std::size_t effective_max_frame() const noexcept { return bound_; }
    /** @brief The in-flight datagram's source. */
    [[nodiscard]] std::uint64_t inbound_source() const noexcept { return source_; }
    /** @brief The other end. */
    [[nodiscard]] std::uint64_t peer_address() const noexcept {
        return side_ == 0 ? kAddrB : kAddrA;
    }
    /** @brief Deliver every datagram queued for this end; returns how many. */
    std::size_t pump() {
        std::size_t n = 0;
        auto& q = wire_.inbox[std::size_t(side_)];
        while (!q.empty()) {
            n += pump_one();
        }
        return n;
    }
    /** @brief Deliver the first datagram queued for this end, if any; returns how many. */
    std::size_t pump_one() {
        auto& q = wire_.inbox[std::size_t(side_)];
        if (q.empty()) return 0;
        datagram_t d = std::move(q.front());
        q.pop_front();
        inject(d.bytes, d.from == 0 ? kAddrA : kAddrB);
        return 1;
    }
    /** @brief Deliver @p bytes as a datagram from @p source, owning, in a segment of its own
     *         as a real carrier's receive segment is (the link decrypts in place in it). */
    void inject(std::span<const std::byte> bytes, std::uint64_t source) {
        tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
        if (!bytes.empty()) std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
        source_ = source;
        rx_.deliver(tr::view::view_t::over(std::move(seg)));
    }
    /** @brief Deliver @p bytes as they are, with no copy and no draw (the link may decrypt them
     *         in place): lent to the link for the call, so nothing it hands up is retained. */
    void inject_in_place(std::span<std::byte> bytes, std::uint64_t source) {
        source_ = source;
        tr::view::lent_segment_t lent(bytes);
        rx_.deliver(lent.view());
    }

   private:
    mem_wire_t& wire_;         /**< @brief The wire. */
    int side_;                 /**< @brief This end. */
    std::size_t bound_;        /**< @brief The datagram bound. */
    std::uint64_t source_ = 0; /**< @brief The in-flight datagram's source. */
};

/** @brief A Noise link over the in-memory wire. */
using mem_link_t = tr::net::noise_link_t<B, test_host_t, mem_carrier_t>;
/** @brief A Noise link over UDP. */
using udp_link_t = tr::net::noise_link_t<B, test_host_t, tr::net::udp_transport_t>;

/** @brief What a link's receiver saw. */
struct sink_t {
    std::vector<std::vector<std::byte>> frames;             /**< @brief Every frame delivered. */
    std::function<void(std::span<const std::byte>)> then{}; /**< @brief Run after recording. */
    /** @brief The borrowed-span receiver callable. */
    void operator()(std::span<const std::byte> f) {
        frames.emplace_back(f.begin(), f.end());
        if (then) then(f);
    }
};

/** @brief The config every in-memory case starts from; its deadlines are @ref kMemTiming. */
noise_config_t mem_config() { return noise_config_t{.psk_ref = "link-psk"}; }

/** @brief Two Noise links over one in-memory wire, A (device A) dialing B (device B). */
struct mem_pair_t {
    mem_wire_t wire;       /**< @brief The wire. */
    test_host_t host_a{0}; /**< @brief A's seams. */
    test_host_t host_b{1}; /**< @brief B's seams. */
    mem_link_t a;          /**< @brief The initiator. */
    mem_link_t b;          /**< @brief The responder. */
    sink_t sink_a;         /**< @brief What A delivered. */
    sink_t sink_b;         /**< @brief What B delivered. */

    /** @brief Build the pair with configs @p ca and @p cb, A's links on @p ta and B's on
     *         @p tb. */
    explicit mem_pair_t(noise_config_t ca = mem_config(), noise_config_t cb = mem_config(),
                        noise::timing_t ta = kMemTiming, noise::timing_t tb = kMemTiming)
        : host_a(0, ta),
          host_b(1, tb),
          a(conn_role_t::DIAL, host_a, ca, wire, 0),
          b(conn_role_t::LISTEN, host_b, cb, wire, 1) {
        a.set_receiver(sink_a);
        b.set_receiver(sink_b);
    }
    /** @brief Deliver everything queued, both ways, until the wire is quiet. */
    void settle() {
        while (b.carrier().pump() + a.carrier().pump() != 0) {
        }
    }
};

/** @brief The type byte of datagram @p i in the log. */
std::uint8_t type_of(const mem_wire_t& w, std::size_t i) {
    return i < w.log.size() && !w.log[i].bytes.empty()
               ? std::to_integer<std::uint8_t>(w.log[i].bytes[0])
               : 0;
}

/** @brief The @p nth (from 0) datagram side @p from sent with type @p type; empty if none. */
std::vector<std::byte> find_sent(const mem_wire_t& w, int from, std::uint8_t type,
                                 std::size_t nth = 0) {
    for (const datagram_t& d : w.log)
        if (d.from == from && !d.bytes.empty() &&
            std::to_integer<std::uint8_t>(d.bytes[0]) == type && nth-- == 0)
            return d.bytes;
    return {};
}

/** @brief How many datagrams side @p from has sent on @p w. */
std::size_t sent_by(const mem_wire_t& w, int from) {
    return std::size_t(std::count_if(w.log.begin(), w.log.end(),
                                     [from](const datagram_t& d) { return d.from == from; }));
}

/** @brief The subject @p l answers for its peer now, as the terminus would ask for it. */
std::string subject_of(const tr::net::transport_t& l) {
    std::array<char, tr::net::kPeerNameChars> scratch{};
    return std::string(l.peer_subject(l.inbound_peer(), scratch));
}

/**
 * @brief The acceptance flow on a first contact: a request on a dormant link fails and dials;
 *        XXpsk3's three messages, the confirmation at once, and the request on the
 *        unacknowledged session; `UP` only after the acknowledgement. Each side asks its verifier
 *        once, with the key the handshake proved.
 */
void first_contact_request_reply() {
    std::printf("an XXpsk3 first contact, then one request and reply:\n");
    mem_pair_t n;
    n.host_b.subject = "dev-a";
    check(n.a.ok() && n.b.ok(), "  both links came up");
    check(n.a.state() == link_state_t::DORMANT && n.b.state() == link_state_t::LISTENING,
          "  DIAL starts dormant, LISTEN listening");
    const auto request = value_frame("ping");
    const auto reply = value_frame("pang");
    std::string subject_at_delivery;
    n.sink_b.then = [&](std::span<const std::byte>) {
        subject_at_delivery = subject_of(n.b);
        n.b.send(std::span(reply));
    };

    n.a.send(std::span(request));  // no session: fails at once, and is a demand
    check(n.a.drop_stats().dropped_tx == 1, "  the send on a dormant link is dropped, counted");
    check(n.wire.log.size() == 1 && type_of(n.wire, 0) == 0x18 &&
              n.wire.log[0].bytes.size() == 73 && n.wire.log[0].to == kAddrB,
          "  ... and starts a first contact: a 73-byte XXpsk3 first message to the peer");
    check(n.a.state() == link_state_t::DIALING, "  DIALING while the attempt is in flight");
    n.a.send(std::span(request));  // the handshake is not complete: nothing may be sealed
    check(n.wire.log.size() == 1 && n.a.drop_stats().dropped_tx == 2,
          "  a send before the handshake completes seals nothing and is dropped, counted");

    n.b.carrier().pump();
    check(n.wire.log.size() == 2 && type_of(n.wire, 1) == 0x19 &&
              n.wire.log[1].bytes.size() == 98 && n.wire.log[1].to == kAddrA,
          "  the responder answers at the first message's source with its 98-byte second");
    check(n.host_b.asks() == 0, "  the responder asks nothing before the third message");
    (void)n.b.sweep(0, 0);
    check(!n.b.link_up(), "  the responder holds no session yet");

    n.a.carrier().pump();
    check(n.host_a.asks() == 1 && n.host_a.asked[0].first == key(kDeviceB.x_public) &&
              n.host_a.asked[0].second.empty(),
          "  the initiator asks its verifier once, with the responder's proven X25519 key");
    check(n.wire.log.size() == 4 && type_of(n.wire, 2) == 0x1A &&
              n.wire.log[2].bytes.size() == 66 && type_of(n.wire, 3) == 0x04 &&
              n.wire.log[3].bytes.size() == 25,
          "  the 66-byte third message, then the empty confirmation at once");
    check(n.a.link_up() && n.a.state() == link_state_t::DIALING,
          "  the initiator holds an unacknowledged session: send admitted, not yet UP");

    n.a.send(std::span(request));
    check(n.wire.log.size() == 5 && n.wire.log[4].bytes.size() == request.size() + 25,
          "  the request goes on the unacknowledged session");
    n.b.carrier().pump();
    check(n.host_b.asks() == 1 && n.host_b.asked[0].first == key(kDeviceA.x_public),
          "  the responder asks its verifier once, with the initiator's proven key");
    check(n.sink_b.frames.size() == 1 && n.sink_b.frames[0] == request,
          "  the responder delivers the request, byte-identical");
    check(subject_at_delivery == "dev-a",
          "  ... under the subject its verifier answered (transport_t::peer_subject)");
    check(n.b.remote_static() == key(kDeviceA.x_public),
          "  the responder holds the initiator's key with the session");
    check(n.wire.log.size() == 7 && n.wire.log[5].bytes.size() == 25 &&
              n.wire.log[6].bytes.size() == reply.size() + 25 && n.wire.log[6].to == kAddrA,
          "  the empty acknowledgement, then the reply sent from the receive callback");
    check(n.a.state() == link_state_t::DIALING, "  the initiator is still not UP before them");
    n.a.carrier().pump();
    check(n.sink_a.frames.size() == 1 && n.sink_a.frames[0] == reply, "  the reply is delivered");
    check(n.a.state() == link_state_t::UP, "  UP only after the acknowledgement");
    check(n.a.remote_static() == key(kDeviceB.x_public),
          "  the initiator holds the responder's key: the one a later IKpsk2 uses");
    for (const counter_t c : {counter_t::HANDSHAKE_FAILED, counter_t::STALE, counter_t::RETRANSMITS,
                              counter_t::IDENTITY_REFUSED})
        check(n.a.count(c) == 0 && n.b.count(c) == 0, "  no failure counter moved");
    check(n.a.drop_stats().malformed_rx == 0 && n.b.drop_stats().malformed_rx == 0,
          "  nothing counted as malformed");
    n.a.send(std::span(request));
    n.settle();
    check(n.sink_b.frames.size() == 2 && n.sink_a.frames.size() == 2, "  a second exchange flows");
}

/**
 * @brief A first contact, then a link-up with IKpsk2: the application hands the link the key
 *        the first contact proved, and a rekey after a first contact is IKpsk2 too.
 */
void first_contact_then_link_up() {
    std::printf("a first contact, then IKpsk2 link-ups and rekeys (RFC-0038 §7.6):\n");
    std::optional<key32_t> learned;
    {
        mem_pair_t n;
        n.sink_b.then = [&n](std::span<const std::byte> f) { n.b.send(f); };
        n.a.dial();
        n.settle();
        learned = n.a.remote_static();
        const std::size_t asks = n.host_a.asks() + n.host_b.asks();
        n.a.rekey();
        check(
            type_of(n.wire, n.wire.log.size() - 1) == 0x28 && n.wire.log.back().bytes.size() == 122,
            "  a rekey after a first contact is IKpsk2, with no credential (122 B)");
        n.settle();
        check(n.a.state() == link_state_t::UP && n.host_a.asks() + n.host_b.asks() == asks,
              "  it completes, and asks no verifier: the subject carries over (§6.7)");
    }
    check(learned == key(kDeviceB.x_public), "  (the first contact proved B's key)");
    mem_pair_t n;
    n.host_a.peer = learned;
    n.host_a.set_credential(kCredA);
    n.a.dial();
    check(n.wire.log.size() == 1 && type_of(n.wire, 0) == 0x28 &&
              n.wire.log[0].bytes.size() == 122 + kCredA.size(),
          "  with the peer key supplied, the next link-up is IKpsk2: 122 + L bytes");
    n.b.carrier().pump();
    check(n.host_b.asks() == 1 && n.host_b.asked[0].first == key(kDeviceA.x_public) &&
              n.host_b.asked[0].second.size() == kCredA.size(),
          "  the responder verifies the initiator's key and credential before it answers");
    check(n.wire.log.size() == 2 && type_of(n.wire, 1) == 0x29 && n.wire.log[1].bytes.size() == 50,
          "  and answers with the 50-byte IKpsk2 second message");
    n.a.carrier().pump();
    check(n.host_a.asks() == 1 && n.host_a.asked[0].first == key(kDeviceB.x_public) &&
              type_of(n.wire, 2) == 0x04,
          "  the initiator verifies the responder and confirms at once");
    n.settle();
    check(n.a.state() == link_state_t::UP && n.b.remote_static() == key(kDeviceA.x_public),
          "  UP after one round trip and the acknowledgement");
}

/**
 * @brief The RFC-0038 vectors through the link: fed the vectors' ephemeral keys, counter and
 *        credentials, the link writes `xxpsk3-first-contact`'s and `ikpsk2-link-up`'s datagrams
 *        byte for byte, transport messages included.
 */
void vectors_through_the_link() {
    std::printf("the RFC-0038 vectors, reproduced by the link:\n");
    const key32_t e_i = key("202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f");
    const key32_t e_r = key("404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f");
    const auto ping = unhex("0100040070696e67");
    const auto pang = unhex("0100040070616e67");
    {
        mem_pair_t n;
        n.host_a.fixed = {e_i};
        n.host_b.fixed = {e_r};
        n.host_a.counter_fixed = 4294967297;
        n.host_a.set_credential(kCredA);
        n.host_b.set_credential(kCredB);
        n.a.dial();
        check(n.wire.log.size() == 1 &&
                  n.wire.log[0].bytes ==
                      unhex("18358072d6365880d1aeea329adf9121383851ed21a28e3b75e965d0d2cd166254"
                            "0031119878ff2de0e237bf7532902b6701000000010000008023222110629e5b24"
                            "50be1a15105daa"),
              "  xxpsk3-first-contact msg1 (73 B)");
        n.b.carrier().pump();
        check(n.wire.log.size() == 2 &&
                  n.wire.log[1].bytes ==
                      unhex("1979a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51a"
                            "5119447922ea2e4eed4a777d5745ac79296b121c05c356969a7a72432d70d75157"
                            "a42664782066a11f0853de394a891aa691435db33d286e70655c8b531732e01808"
                            "b8625404bc40deb32cea007353feac5620d45dc29f509b3635151b4073b5e1f2aa"
                            "89c9971b7de4a34cd10f58c360a9755a0695675e687dc01ea87e0e"),
              "  msg2 (159 B), with device B's credential");
        n.a.carrier().pump();
        check(
            n.wire.log.size() == 4 &&
                n.wire.log[2].bytes ==
                    unhex("1af3f8b47d715adf177a041ab85bfc5fb3c596ae8ed69df7ad802b45955d0894ab"
                          "6451f24dc44f38a2de44b8b06059b649119023b5904dc3586e3f0d44e4bacbf4eb"
                          "0b32caa9814b8d016b4bf8eef270f306f45a0a0463939405a00b268ae9") &&
                n.wire.log[3].bytes == unhex("0400000000000000003e7d3b0ffe13f66a8f0c8dfd1f4fed24"),
            "  msg3 (95 B), with device A's credential, and the confirmation");
        n.a.send(std::span(ping));
        check(n.wire.log.size() == 5 &&
                  n.wire.log[4].bytes ==
                      unhex("040100000000000000dd8738aa19e9f4ab5ce74b6bd2648cb30fe6cf5df3f1833f"),
              "  the ping (n=1)");
        n.b.carrier().pump();
        check(n.wire.log.size() == 6 &&
                  n.wire.log[5].bytes ==
                      unhex("0400000000000000003408241382b3e3f91d792a7c0eff77f5") &&
                  n.sink_b.frames.size() == 1 && n.sink_b.frames[0] == ping,
              "  the acknowledgement (n=0), and the responder delivers ping");
        n.b.send(std::span(pang));
        check(n.wire.log.size() == 7 &&
                  n.wire.log[6].bytes ==
                      unhex("0401000000000000000367687bb334a76590b1b93cad0e9aa35c48f877ceb9221d"),
              "  the pang (n=1)");
        n.a.carrier().pump();
        check(n.a.state() == link_state_t::UP && n.sink_a.frames.size() == 1 &&
                  n.sink_a.frames[0] == pang,
              "  the initiator is UP and receives pang");
    }
    {
        mem_pair_t n;
        n.host_a.fixed = {e_i};
        n.host_b.fixed = {e_r};
        n.host_a.counter_fixed = 4294967298;
        n.host_a.peer = key(kDeviceB.x_public);
        n.host_a.set_credential(kCredA);
        n.host_b.set_credential(kCredB);
        n.a.dial();
        check(n.wire.log.size() == 1 &&
                  n.wire.log[0].bytes ==
                      unhex("28358072d6365880d1aeea329adf9121383851ed21a28e3b75e965d0d2cd166254"
                            "ffbc090dcb5604d435c941e9656551bb376c2933ba0138e670b53fe0591764c79d"
                            "ece8a46608bef22af4f9a24798c5990229d65b68c365ac5537037188c3cc858ba9"
                            "a83cc20529985da16bda1bbb44bf3f0ee34a8e2364aded00a5f690b00200000001"
                            "0000002900002b89d43e106b7e23d94ce2ca92"),
              "  ikpsk2-link-up msg1 (151 B)");
        n.b.carrier().pump();
        check(n.wire.log.size() == 2 &&
                  n.wire.log[1].bytes ==
                      unhex("2979a631eede1bf9c98f12032cdeadd0e7a079398fc786b88cc846ec89af85a51a"
                            "912c7a2a029be0b616af2c9bf4dd280e8b"),
              "  msg2 (50 B): the responder presents no credential");
        n.a.carrier().pump();
        check(
            n.wire.log.size() == 3 &&
                n.wire.log[2].bytes == unhex("040000000000000000638fd091db4fc75645dc4f8cbe26943f"),
            "  the confirmation (n=0)");
        n.a.send(std::span(ping));
        check(n.wire.log.size() == 4 &&
                  n.wire.log[3].bytes ==
                      unhex("040100000000000000e3326b350dd7340bd33ecc954513eddd85ca24182ce8eff6"),
              "  the ping (n=1)");
        n.b.carrier().pump();
        check(
            n.wire.log.size() == 5 &&
                n.wire.log[4].bytes == unhex("0400000000000000008af8c49803308cfdf10417dc80b4a2df"),
            "  the acknowledgement (n=0)");
        n.b.send(std::span(pang));
        check(n.wire.log.size() == 6 &&
                  n.wire.log[5].bytes ==
                      unhex("0401000000000000006412acf24101eb205afea645d598d428a54bd251dc169e10"),
              "  the pang (n=1)");
    }
}

/** @brief A block source that counts what it hands out, over the heap. */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() : block_source_t("counting") {}
    /** @brief Count, then draw from the heap. */
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        ++allocs;
        live += bytes;
        peak = std::max(peak, live);
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    /** @brief Return to the heap. */
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        live -= bytes;
        tr::mem::heap_source().release(p, bytes, align);
    }
    std::size_t allocs = 0; /**< @brief Blocks handed out. */
    std::size_t live = 0;   /**< @brief Bytes not yet returned. */
    std::size_t peak = 0;   /**< @brief The most bytes out at once. */
};

/**
 * @brief A wrong PSK: refused at the first-message MAC, counted, nothing sent back, and before
 *        any Diffie-Hellman: no X25519, no allocation, no draw from the link's own source.
 */
void wrong_key_is_refused_silently() {
    std::printf("a wrong PSK is refused at the MAC, counted and silent (RFC-0038 §7.2):\n");
    mem_pair_t n;
    test_host_t other{1};
    other.psk_key[0] ^= std::byte{1};
    counting_source_t state;
    noise_config_t c = mem_config();
    c.memory.state = &state;
    mem_link_t b2(conn_role_t::LISTEN, other, c, n.wire, 1);
    n.a.dial();
    check(n.wire.log.size() == 1, "  the initiator sends its first message");
    const std::vector<std::byte> first = n.wire.inbox[1].front().bytes;
    n.wire.inbox[1].clear();
    // Warm the path once, then count: the refused read must allocate nothing.
    b2.carrier().inject(first, kAddrA);
    std::vector<std::byte> probe = first;
    const std::size_t draws = state.allocs;
    const std::size_t dh = g_x25519.load();
    const std::size_t before = g_allocations.load();
    b2.carrier().inject_in_place(probe, kAddrA);
    const std::size_t allocated = g_allocations.load() - before;
    check(b2.count(counter_t::HANDSHAKE_FAILED) == 2, "  each refused first message is counted");
    check(g_x25519.load() == dh, "  ... and runs no X25519");
    check(state.allocs == draws && draws == 1, "  ... and draws no handshake slot");
    check(n.wire.log.size() == 1, "  the responder sends nothing");
    (void)b2.sweep(0, 0);
    check(b2.state() == link_state_t::LISTENING && !b2.link_up(), "  and holds no session");
    if (kCountsAllocations)
        check(allocated == 0, "  reading a first message under a wrong PSK allocates nothing");
    else
        std::printf("  (allocation row skipped: not counted on this build)\n");
    (void)n.a.sweep(0, 0);
    check(n.a.state() == link_state_t::DIALING && !n.a.link_up(),
          "  the initiator sees only a handshake that never completes");
    check(n.a.drop_stats().malformed_rx == 0 && n.a.count(counter_t::STALE) == 0,
          "  ... and learns nothing from the responder");
}

/**
 * @brief Lost handshake messages: a lost second message is recovered by the initiator's
 *        byte-identical retransmission on `now`, answered with the stored second; a lost third
 *        by its resend with an empty confirmation; a retransmission from another address is
 *        not answered (RFC-0038 §7.4).
 */
void retransmit_on_now() {
    std::printf("retransmission runs on the application's now:\n");
    {
        mem_pair_t n;
        (void)n.a.sweep(0, 0);
        int lost = 0;
        n.wire.drop = [&lost](const datagram_t& d) {
            return d.from == 1 && std::to_integer<std::uint8_t>(d.bytes[0]) == 0x19 && lost++ == 0;
        };
        n.a.dial();
        n.b.carrier().pump();  // msg2 is lost
        n.a.carrier().pump();
        check(n.a.sweep(9, 0) == 10 && !n.a.link_up() && n.wire.log.size() == 2,
              "  before the retry deadline: nothing, and the retry is the next deadline");
        const std::uint64_t next = n.a.sweep(10, 0);
        check(n.wire.log.size() == 3 && n.wire.log[2].bytes == n.wire.log[0].bytes,
              "  at the deadline the first message is resent, byte-identical");
        check(next == 30, "  the next retry is at twice the interval");
        check(n.a.count(counter_t::RETRANSMITS) == 1, "  counted in noise_retransmits (initiator)");
        n.b.carrier().inject(n.wire.log[0].bytes, kAddrStranger);
        check(n.wire.log.size() == 3 && n.b.count(counter_t::STALE) == 1,
              "  the same first message from another address is not answered (noise_stale)");
        n.b.carrier().pump();
        check(n.wire.log.size() == 4 && n.wire.log[3].bytes == n.wire.log[1].bytes,
              "  from the first source the responder resends its stored second message");
        check(
            n.b.count(counter_t::RETRANSMITS) == 1 && n.b.count(counter_t::HANDSHAKE_REPLAYED) == 0,
            "  counted in noise_retransmits (responder), never as a replay");
        n.a.carrier().pump();
        check(n.a.link_up(), "  the initiator now holds a session");
        const auto request = value_frame("ping");
        n.sink_b.then = [&](std::span<const std::byte> f) { n.b.send(f); };
        n.a.send(std::span(request));
        n.settle();
        check(n.a.state() == link_state_t::UP && n.sink_a.frames.size() == 1,
              "  and the exchange completes");
    }
    {
        mem_pair_t n;
        (void)n.a.sweep(0, 0);
        int lost = 0;
        n.wire.drop = [&lost](const datagram_t& d) {
            return d.from == 0 && std::to_integer<std::uint8_t>(d.bytes[0]) == 0x1A && lost++ == 0;
        };
        n.a.dial();
        n.b.carrier().pump();
        n.a.carrier().pump();  // msg3 is lost; the confirmation reaches B
        n.b.carrier().pump();
        check(n.b.count(counter_t::STALE) == 1 && !n.b.link_up(),
              "  a confirmation ahead of its third message names no session: stale");
        const std::size_t sent = n.wire.log.size();
        (void)n.a.sweep(10, 0);
        check(n.wire.log.size() == sent + 2 && type_of(n.wire, sent) == 0x1A &&
                  n.wire.log[sent].bytes == find_sent(n.wire, 0, 0x1A) &&
                  type_of(n.wire, sent + 1) == 0x04,
              "  at the retry deadline the stored third message is resent, then a confirmation");
        n.settle();
        check(n.a.state() == link_state_t::UP, "  which brings the session up");
    }
}

/** @brief The attempt deadline ends an attempt; the next demand starts a fresh one. */
void attempt_deadline() {
    std::printf("the attempt deadline, and an unacknowledged session's confirmations:\n");
    mem_pair_t n;
    (void)n.a.sweep(0, 0);
    n.a.dial();
    (void)n.a.sweep(10, 0);  // retransmit 1, next at 30
    (void)n.a.sweep(30, 0);  // retransmit 2, next at 70 (cap 40)
    (void)n.a.sweep(70, 0);  // retransmit 3, next at 110
    check(n.a.count(counter_t::RETRANSMITS) == 3, "  the interval doubles up to its cap");
    (void)n.a.sweep(999, 0);
    check(n.a.state() == link_state_t::DIALING, "  still dialing before the deadline");
    (void)n.a.sweep(1000, 0);
    check(n.a.state() == link_state_t::DORMANT, "  dormant at the attempt deadline");
    const std::size_t sent = n.wire.log.size();
    check(n.a.sweep(5000, 0) == 0 && n.wire.log.size() == sent,
          "  an unheld link starts nothing on its own");
    n.a.dial();
    check(n.wire.log.size() == sent + 1 && n.wire.log.back().bytes != n.wire.log[0].bytes,
          "  a new demand starts a new attempt: new ephemeral key, new counter");
    n.wire.inbox[1].clear();
    n.wire.inbox[1].push_back(n.wire.log.back());
    n.b.carrier().pump();
    n.wire.drop = [](const datagram_t& d) { return d.from == 0; };
    n.a.carrier().pump();  // the third message and the confirmation are lost
    n.wire.drop = nullptr;
    const std::size_t before = n.wire.log.size();
    (void)n.a.sweep(5010, 0);
    check(n.wire.log.size() == before + 2 && n.wire.log.back().bytes.size() == 25,
          "  an unacknowledged session resends its third message and a confirmation");
    n.settle();
    check(n.a.state() == link_state_t::UP, "  which acknowledges the session");
}

/**
 * @brief A deadline armed before the link's first sweep counts from the first `now` the
 *        application supplies, not from 0 (#2736).
 */
void deadlines_before_the_first_sweep() {
    std::printf("a deadline armed before the first sweep counts from the first now:\n");
    constexpr std::uint64_t kFirst = 100000;  // far past the 1000 attempt span
    mem_pair_t n;
    n.a.dial();
    check(n.a.sweep(kFirst, 0) == kFirst + 10 && n.a.state() == link_state_t::DIALING &&
              n.a.count(counter_t::RETRANSMITS) == 0,
          "  the first sweep neither abandons the attempt nor retransmits; retry due at now + 10");
    (void)n.a.sweep(kFirst + 10, 0);
    check(n.a.count(counter_t::RETRANSMITS) == 1, "  the first retransmit comes a retry later");
    (void)n.a.sweep(kFirst + 999, 0);
    check(n.a.state() == link_state_t::DIALING, "  still dialing before the full attempt span");
    (void)n.a.sweep(kFirst + 1000, 0);
    check(n.a.state() == link_state_t::DORMANT, "  dormant at the first now plus the attempt span");

    mem_pair_t m;
    m.a.dial();
    m.b.carrier().pump();  // the responder holds a handshake, never swept
    check(m.b.sweep(kFirst, 0) == kFirst + 500 && m.b.count(counter_t::PENDING_EXPIRED) == 0,
          "  a responder handshake armed before the first sweep expires a full span after it");
}

/** @brief A responder's handshake expires on its `now`; its third message is then stale. */
void pending_expiry() {
    std::printf("a responder's handshake expires on its now:\n");
    mem_pair_t n;
    (void)n.b.sweep(100, 0);
    n.a.dial();
    n.b.carrier().pump();
    n.a.carrier().pump();
    check(n.b.sweep(599, 0) == 600, "  the handshake's expiry is the next deadline");
    (void)n.b.sweep(600, 0);
    check(n.b.count(counter_t::PENDING_EXPIRED) == 1, "  counted in noise_pending_expired");
    n.b.carrier().pump();
    n.a.send(std::span<const std::byte>(value_frame("late")));
    n.b.carrier().pump();
    check(n.b.count(counter_t::STALE) == 3 && n.sink_b.frames.empty() &&
              n.b.count(counter_t::IDENTITY_REFUSED) == 0 && n.host_b.asks() == 0,
          "  the late third message, its confirmation and a frame are stale; none delivered");
}

/** @brief Bring pair @p n up with a first contact and one request and reply. */
void bring_up(mem_pair_t& n) {
    n.sink_b.then = [&n](std::span<const std::byte> f) { n.b.send(f); };
    n.a.dial();
    n.settle();
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.settle();
    n.sink_b.then = nullptr;
}

/**
 * @brief An IKpsk2 first message written by hand: initiator key @p from, responder key
 *        @p to, payload @p payload, counter @p counter, under @p psk. For the refusals the
 *        link itself never writes.
 */
std::vector<std::byte> crafted_ik_first(const noise::node_key_t<B>& from, const key32_t& to,
                                        std::span<const std::byte> payload, std::uint64_t counter,
                                        const key32_t& psk = kPsk) {
    noise::handshake_t<B> hs(noise::pattern_t::IKPSK2, noise::role_t::INITIATOR, from, psk, to);
    std::vector<std::byte> d(hs.message_bytes(payload.size()) + noise::kTrailerBytes);
    const key32_t e = key("e0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    key32_t k_mac{};
    const bool ok = hs.write(e, payload, d).has_value() && noise::first_mac_key<B>(psk, k_mac) &&
                    noise::seal_first_mac<B>(k_mac, counter, d);
    return ok ? d : std::vector<std::byte>{};
}

/** @brief First-message replay, the roles, reserved and retired types, the bounds, the flags,
 *         the rekey rules and the frame rule. */
void refusals() {
    std::printf("refusals, each counted where reference/23 §9 and RFC-0038 say:\n");
    mem_pair_t n;
    n.sink_b.then = [&](std::span<const std::byte> f) { n.b.send(f); };
    n.a.dial();
    n.settle();
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.settle();
    check(n.a.state() == link_state_t::UP, "  (setup: the link is up)");
    const std::size_t sent = n.wire.log.size();
    const auto first = find_sent(n.wire, 0, 0x18);
    const auto second = find_sent(n.wire, 1, 0x19);
    const auto third = find_sent(n.wire, 0, 0x1A);
    const auto request = n.wire.log[sent - 2].bytes;  // the ping, before B's echo
    check(n.wire.log[sent - 2].from == 0 && request.size() == value_frame("ping").size() + 25,
          "  (setup: the ping on the wire)");

    std::vector<std::byte> replay = first;
    const std::size_t dh = g_x25519.load();
    const std::size_t before = g_allocations.load();
    n.b.carrier().inject_in_place(replay, kAddrA);
    const std::size_t allocated = g_allocations.load() - before;
    check(n.b.count(counter_t::HANDSHAKE_REPLAYED) == 1 && n.wire.log.size() == sent,
          "  a replayed first message stops at the counter, unanswered");
    check(g_x25519.load() == dh, "  ... before any X25519");
    if (kCountsAllocations) check(allocated == 0, "  ... and it allocates nothing");
    n.b.carrier().inject(request, kAddrStranger);
    check(n.b.count(counter_t::REPLAYED) == 1 && n.sink_b.frames.size() == 1,
          "  a copy of the newest frame is refused by the replay window");
    auto tampered = request;
    tampered[12] ^= std::byte{1};
    tampered[1] = std::byte{9};  // a fresh nonce, so the window passes it to the tag
    n.b.carrier().inject(tampered, kAddrStranger);
    check(n.b.count(counter_t::DECRYPT_FAILED) == 1, "  a tampered message fails its tag");
    n.b.send(std::span<const std::byte>(value_frame("pang")));
    check(n.wire.log.size() == sent + 1 && n.wire.log.back().to == kAddrA,
          "  the replayed and tampered messages from a stranger never moved B's peer (§4)");
    n.b.carrier().inject(second, kAddrA);
    n.a.carrier().inject(first, kAddrB);
    n.a.carrier().inject(third, kAddrB);
    check(n.b.count(counter_t::STALE) == 1 && n.a.count(counter_t::STALE) == 2,
          "  a message for the other role is stale (roles never swap)");
    n.a.carrier().inject(second, kAddrB);
    check(n.a.count(counter_t::STALE) == 3,
          "  a second message with no attempt in flight is stale");
    n.b.carrier().inject(unhex("03 00"), kAddrA);
    n.b.carrier().inject(std::vector<std::byte>(58, std::byte{0x01}), kAddrA);
    n.b.carrier().inject(std::vector<std::byte>(first.begin(), first.end() - 1), kAddrA);
    auto ik = first;
    ik[0] = std::byte{0x20};
    ik.resize(98);
    n.b.carrier().inject(ik, kAddrA);
    auto oversize = std::vector<std::byte>(122 + noise::kCredentialCap + 1, std::byte{0});
    oversize[0] = std::byte{0x28};
    n.b.carrier().inject(oversize, kAddrA);
    check(n.b.drop_stats().malformed_rx == 5,
          "  a reserved type, NNpsk0's retired 0x01, a short first message, a client IK "
          "message on UDP and a credential above the cap are malformed");
    const std::string raw = "not a frame";
    n.a.send(std::as_bytes(std::span(raw)));
    n.b.carrier().pump();
    check(n.b.drop_stats().malformed_rx == 6 && n.sink_b.frames.size() == 1,
          "  a plaintext that is not exactly one frame is malformed, not delivered");
    check(n.wire.log.size() == sent + 2, "  none of these drew an answer");
    const std::size_t dropped = n.a.drop_stats().dropped_tx;
    n.a.send(std::span<const std::byte>{});
    check(n.a.drop_stats().dropped_tx == dropped + 1 && n.wire.log.size() == sent + 2,
          "  an empty frame is refused at send: an empty plaintext is the protocol's (§3)");

    // Handshakes the link never writes, judged by B while its session with A stands.
    const std::size_t failed = n.b.count(counter_t::HANDSHAKE_FAILED);
    const std::byte reserved[1] = {std::byte{0x02}};
    n.b.carrier().inject(
        crafted_ik_first(n.host_a.node_key(), key(kDeviceB.x_public), reserved, 1u << 20), kAddrA);
    check(n.b.count(counter_t::HANDSHAKE_FAILED) == failed + 1,
          "  a first payload with a reserved flag bit set fails the handshake");
    std::vector<std::byte> with_cred{std::byte{0x00}};
    with_cred.insert(with_cred.end(), 8, std::byte{0x41});
    n.b.carrier().inject(
        crafted_ik_first(n.host_a.node_key(), key(kDeviceB.x_public), with_cred, (1u << 20) + 1),
        kAddrA);
    check(n.b.count(counter_t::HANDSHAKE_FAILED) == failed + 2,
          "  a rekey that carries a credential fails (§6.7)");
    noise::node_key_t<B> stranger;
    (void)stranger.install_x25519(
        key("a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf"));
    const std::byte rekey[1] = {std::byte{0x00}};
    n.b.carrier().inject(crafted_ik_first(stranger, key(kDeviceB.x_public), rekey, (1u << 20) + 2),
                         kAddrA);
    check(n.b.count(counter_t::HANDSHAKE_FAILED) == failed + 3,
          "  a rekey under another static key fails: a rekey cannot change who is on the link");
    check(n.wire.log.size() == sent + 2 && n.host_b.asks() == 1,
          "  none of them was answered or reached the verifier");
    n.a.send(std::span<const std::byte>(value_frame("still")));
    n.b.carrier().pump();
    check(n.sink_b.frames.size() == 2, "  and the current session stands");
}

/** @brief The link-state notifier as a counter of downs. */
void count_down(void* ctx, bool up) {
    if (!up) ++*static_cast<int*>(ctx);
}

/** @brief The link-state notifier as a log: `U` or `D` per edge, `!` after one that
 *         `link_up()` disagreed with when it fired (#2835). */
struct edge_log_t {
    const tr::net::transport_t* link = nullptr; /**< @brief The link it records. */
    std::string seq;                            /**< @brief The edges so far. */
    /** @brief The notifier body. */
    static void fire(void* ctx, bool up) {
        auto* const self = static_cast<edge_log_t*>(ctx);
        self->seq += up ? 'U' : 'D';
        if (self->link->link_up() != up) self->seq += '!';
    }
};

/**
 * @brief A rekey under traffic, with no previous session kept (RFC-0038 §10.2; reference/23 §6
 *        makes keeping one optional). Once its confirmation is out the initiator sends on the
 *        new session, and the responder switches on its first message, so in order nothing is
 *        lost; only a message under the old keys arriving after the switch is, counted stale.
 *        The subject reaches every delivered frame.
 */
void rekey_under_traffic() {
    std::printf("a rekey under traffic, with no previous session (reference/23 §6):\n");
    mem_pair_t n;
    n.host_b.subject = "dev-a";
    bring_up(n);
    check(n.a.state() == link_state_t::UP, "  (setup: the link is up)");
    int downs_a = 0;
    int downs_b = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs_a);
    (void)n.b.set_link_state_notifier(&count_down, &downs_b);
    std::vector<std::string> subjects;
    n.sink_b.then = [&](std::span<const std::byte>) { subjects.push_back(subject_of(n.b)); };
    const std::size_t a_base = n.sink_a.frames.size();
    const std::size_t b_base = n.sink_b.frames.size();
    const std::size_t old_type_at = n.wire.log.size();

    n.a.send(std::span<const std::byte>(value_frame("f0")));
    n.a.rekey();
    check(type_of(n.wire, n.wire.log.size() - 1) == 0x28, "  the rekey is IKpsk2");
    n.a.send(std::span<const std::byte>(value_frame("f1")));
    check(n.a.state() == link_state_t::UP, "  a rekey does not pass through dialing");
    n.b.carrier().pump();  // f0, the first message, f1: the old session is still current
    check(n.sink_b.frames.size() == b_base + 2, "  frames ahead of the switch are delivered");
    n.a.carrier().pump();  // the second message: the empty confirmation goes out at once
    n.a.send(std::span<const std::byte>(value_frame("f2")));  // the new session, after it
    n.b.send(std::span<const std::byte>(value_frame("r0")));  // the responder's old session
    n.b.carrier().pump();  // the confirmation switches B; f2 follows on the new session
    check(n.sink_b.frames.size() == b_base + 3 && n.b.count(counter_t::STALE) == 0,
          "  the frame sent after the confirmation goes on the new session and is delivered");
    auto& to_a = n.wire.inbox[0];
    check(to_a.size() == 2, "  the old-key reply and the acknowledgement are in flight, in order");
    n.a.carrier().pump();
    check(n.a.state() == link_state_t::UP && n.sink_a.frames.size() == a_base + 1,
          "  in order, the old-key reply lands before the acknowledgement switches A");
    n.a.send(std::span<const std::byte>(value_frame("f3")));
    const auto new_type = type_of(n.wire, n.wire.log.size() - 1);
    n.b.send(std::span<const std::byte>(value_frame("r1")));
    n.settle();
    check(n.sink_b.frames.size() == b_base + 4 && n.sink_a.frames.size() == a_base + 2,
          "  frames on the new session flow both ways");
    check(subjects == std::vector<std::string>(4, "dev-a"),
          "  each delivered frame carries the verified subject, across the rekey");
    check(new_type != type_of(n.wire, old_type_at), "  the new session sends in the other phase");
    check(n.a.count(counter_t::STALE) == 0 && n.a.count(counter_t::REPLAYED) == 0 &&
              n.b.count(counter_t::REPLAYED) == 0,
          "  nothing else was stale or replayed");
    check(downs_a == 0 && downs_b == 0, "  a routine rekey is no session boundary");
    check(n.host_b.asks() == 1 && n.host_a.asks() == 1, "  and no verifier was asked again");

    n.b.carrier().inject(n.wire.log[old_type_at].bytes, kAddrA);
    check(n.b.count(counter_t::STALE) == 1,
          "  after the switch, any message under the old keys is stale: no previous session");
}

/** @brief `rekey_after` starts a rekey; `reject_after` discards the session; both on `now`. The
 *         subject goes with the link's last session. */
void session_deadlines() {
    std::printf("session deadlines run on the application's now:\n");
    noise::timing_t ta = kMemTiming;
    ta.rekey_after = 50;
    ta.reject_after = 200;
    mem_pair_t n(mem_config(), mem_config(), ta);
    bring_up(n);
    int downs = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs);
    check(n.a.sweep(1, 0) == 51, "  a session's age counts from the first sweep that sees it");
    const std::size_t sent = n.wire.log.size();
    const auto old_phase = find_sent(n.wire, 1, 0x04);  // B's acknowledgement, first session
    check(!old_phase.empty(), "  (setup: a message from B under the first session)");
    (void)n.a.sweep(51, 0);
    check(n.wire.log.size() == sent + 1 && type_of(n.wire, sent) == 0x28,
          "  rekey_after starts an IKpsk2 handshake");
    n.settle();
    check(n.a.state() == link_state_t::UP && n.a.count(counter_t::EXPIRED) == 0 && downs == 0,
          "  it completes with the link up");
    check(n.a.remote_static() == key(kDeviceB.x_public),
          "  (the initiator holds the responder's identity)");
    check(n.a.sweep(60, 0) == 110, "  the new session's age starts over");
    n.wire.drop = [](const datagram_t&) { return true; };
    (void)n.a.sweep(110, 0);
    (void)n.a.sweep(260, 0);
    check(n.a.count(counter_t::EXPIRED) == 1, "  reject_after discards the session, counted");
    check(downs == 1, "  and the link goes down: a session boundary");
    check(subject_of(n.a).empty() && !n.a.remote_static(),
          "  the subject and the remote key are gone with the last session");
    n.a.carrier().inject(old_phase, kAddrB);
    check(n.a.count(counter_t::STALE) == 1, "  a message under an earlier session is stale");
    check(n.a.state() == link_state_t::RECONNECTING && !n.a.link_up(),
          "  the attempt still in flight is now reconnecting, with no send admitted");
}

/** @brief The nonce limits: 2^60 starts a rekey; at 2^62 nothing is sealed or opened. */
void nonce_limits() {
    std::printf("the nonce limits (reference/23 §5):\n");
    mem_pair_t n;
    bring_up(n);
    int downs = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs);
    const auto transport = find_sent(n.wire, 0, 0x04);

    tr::net::noise_link_test_door_t::set_send_nonce(n.a, noise::kRekeyNonce);
    n.a.send(std::span<const std::byte>(value_frame("late")));
    // The frame leaves first, and the rekey's first message after it: the step runs once the
    // send has released the link's lock (#3600).
    check(type_of(n.wire, n.wire.log.size() - 2) == 0x04 &&
              type_of(n.wire, n.wire.log.size() - 1) == 0x28,
          "  a send nonce of 2^60 goes out, then starts a rekey");
    n.settle();
    check(n.a.state() == link_state_t::UP && downs == 0, "  which completes with the link up");

    auto ceiling = transport;
    ceiling[8] = std::byte{0x40};  // the nonce's top byte: 2^62
    const std::uint64_t malformed = n.b.drop_stats().malformed_rx;
    const std::uint64_t failed = n.b.count(counter_t::DECRYPT_FAILED);
    n.b.carrier().inject(ceiling, kAddrA);
    check(n.b.drop_stats().malformed_rx == malformed + 1 &&
              n.b.count(counter_t::DECRYPT_FAILED) == failed,
          "  a received nonce of 2^62 is malformed, and is never decrypted");

    tr::net::noise_link_test_door_t::set_send_nonce(n.a, noise::kNonceLimit);
    const std::size_t sent = n.wire.log.size();
    const std::uint64_t dropped = n.a.drop_stats().dropped_tx;
    n.a.send(std::span<const std::byte>(value_frame("spent")));
    check(n.wire.log.size() == sent && n.a.drop_stats().dropped_tx == dropped + 1,
          "  a send at 2^62 is dropped, counted, and nothing leaves");
    check(n.a.count(counter_t::EXPIRED) == 1 && !n.a.link_up() && downs == 1,
          "  the session is spent: discarded, counted, and the link goes down");
}

/** @brief A responder that lost its session verifies the rekey as a link-up and answers in the
 *         same phase: the initiator drops its current session and the new one carries frames. */
void responder_lost_the_session() {
    std::printf("a responder that lost the session answers in the same phase (reference/23 §4):\n");
    mem_pair_t n;
    bring_up(n);
    int downs = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs);
    test_host_t restarted_host{1};
    mem_link_t restarted(conn_role_t::LISTEN, restarted_host, mem_config(), n.wire, 1);
    sink_t restarted_sink;
    restarted_sink.then = [&](std::span<const std::byte> f) { restarted.send(f); };
    restarted.set_receiver(restarted_sink);

    n.a.rekey();
    restarted.carrier().pump();
    check(restarted_host.asks() == 1,
          "  a rekey to a responder with no session is verified as a link-up");
    const std::size_t sent = n.wire.log.size();
    n.a.carrier().pump();
    check(n.wire.log.size() == sent + 1 && type_of(n.wire, sent) == 0x04,
          "  the initiator confirms at once");
    check(n.a.state() == link_state_t::RECONNECTING && n.a.link_up(),
          "  the session is lost: reconnecting, with a send admitted on the new one");
    check(n.a.count(counter_t::EXPIRED) == 0 && downs == 0,
          "  not an expiry, and no boundary until the new session is acknowledged");
    restarted.carrier().pump();
    n.a.carrier().pump();
    check(n.a.state() == link_state_t::UP, "  the acknowledgement brings it up");
    check(downs == 1, "  the responder started fresh: one boundary");
    n.a.send(std::span<const std::byte>(value_frame("again")));
    restarted.carrier().pump();
    n.a.carrier().pump();
    check(restarted_sink.frames.size() == 1 && n.sink_a.frames.size() == 2,
          "  frames flow on the new session");
}

/**
 * @brief A handshake the backend has no key slot for is refused and counted, by the side that
 *        ran out (the receiver pays), with nothing leaked and the links already up untouched.
 *
 * A PSA build's key-slot table is a fixed size, and a full one refuses an import. Modelled here
 * on every backend: once the dialer's first message is on the wire, the table is filled to the
 * keys held now, so the responder cannot take a slot for its side of the handshake.
 */
void key_slots_exhausted() {
    std::printf("a handshake with no key slot left is refused and counted, and leaks nothing:\n");
    mem_pair_t n;
    bring_up(n);
    test_host_t late_host;
    late_host.counter = 5000;
    mem_link_t late(conn_role_t::DIAL, late_host, mem_config(), n.wire, 0);
    late.dial();
    const std::size_t live = g_keys_live.load();
    g_key_slots.store(live);
    const std::uint64_t failed = n.b.count(counter_t::HANDSHAKE_FAILED);
    n.b.carrier().pump();
    check(n.b.count(counter_t::HANDSHAKE_FAILED) == failed + 1,
          "  the responder, out of slots, refuses the handshake and counts it");
    check(g_keys_live.load() == live, "  and holds no key for it: nothing leaked");
    check(n.b.link_up() && n.b.remote_static() == key(kDeviceA.x_public),
          "  the responder's session with its first peer stays up");
    const std::size_t delivered = n.sink_b.frames.size();
    n.a.send(std::span<const std::byte>(value_frame("still")));
    n.b.carrier().pump();
    check(n.sink_b.frames.size() == delivered + 1, "  and still carries frames");

    // The dialer's side: a full table refuses the attempt before anything is sent. The table
    // is unbounded while the dialer's host installs its node key and the link is built, then
    // filled to what is held.
    g_key_slots.store(~std::size_t{0});
    test_host_t later_host;
    later_host.counter = 6000;
    mem_link_t later(conn_role_t::DIAL, later_host, mem_config(), n.wire, 0);
    g_key_slots.store(g_keys_live.load());
    const std::size_t live_dial = g_keys_live.load();
    const std::size_t sent = n.wire.log.size();
    later.dial();
    check(later.count(counter_t::HANDSHAKE_FAILED) == 1,
          "  a dialer out of slots refuses its attempt and counts it once");
    check(n.wire.log.size() == sent, "  it sends nothing");
    check(g_keys_live.load() == live_dial, "  and holds no key for it");
    g_key_slots.store(~std::size_t{0});
}

/** @brief The generation rule: only a session whose peer started fresh is a boundary. */
void generation_rule() {
    std::printf("only a confirmed session from a fresh peer is a boundary (reference/23 §10):\n");
    mem_pair_t n;
    int downs_a = 0;
    int downs_b = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs_a);
    (void)n.b.set_link_state_notifier(&count_down, &downs_b);
    bring_up(n);
    check(downs_a == 0 && downs_b == 0,
          "  the first session is an up, not a down: nothing was up before it (#2835)");
    n.a.rekey();
    n.settle();
    check(n.a.state() == link_state_t::UP && downs_a == 0 && downs_b == 0,
          "  a routine rekey advances nothing");

    std::vector<std::byte> second_session = find_sent(n.wire, 0, 0x05);
    check(!second_session.empty(), "  (setup: a message under the rekeyed session)");

    int downs_at_delivery = -1;
    n.sink_b.then = [&](std::span<const std::byte>) { downs_at_delivery = downs_b; };
    test_host_t rebooted_host;
    rebooted_host.counter = 1000;
    mem_link_t rebooted(conn_role_t::DIAL, rebooted_host, mem_config(), n.wire, 0);
    rebooted.dial();
    n.b.carrier().pump();
    check(downs_b == 0, "  a first message alone is no boundary");
    rebooted.carrier().pump();
    rebooted.send(std::span<const std::byte>(value_frame("back")));
    n.b.carrier().pump();
    check(downs_b == 1 && n.sink_b.frames.size() == 2,
          "  a confirmed session whose initiator started fresh is a boundary");
    check(downs_at_delivery == 1, "  ... that fires before the session's first frame is delivered");
    n.sink_b.then = nullptr;
    const std::uint64_t stale = n.b.count(counter_t::STALE);
    n.b.carrier().inject(second_session, kAddrA);
    check(n.b.count(counter_t::STALE) == stale + 1,
          "  the session a fresh peer's session replaces is discarded, not kept to receive");

    test_host_t other_host;
    other_host.counter = 2000;
    mem_link_t other(conn_role_t::DIAL, other_host, mem_config(), n.wire, 0);
    test_host_t third_host;
    third_host.counter = 3000;
    mem_link_t third(conn_role_t::DIAL, third_host, mem_config(), n.wire, 0);
    other.dial();
    n.b.carrier().pump();
    third.dial();
    n.b.carrier().pump();
    check(n.b.count(counter_t::PENDING_SUPERSEDED) == 1,
          "  a newer first message supersedes a handshake in flight, counted apart from expiry");
    check(n.b.count(counter_t::PENDING_EXPIRED) == 0, "  ... and is not an expiry");
}

/** @brief #2835: the notifier fires one up per down-to-up transition. */
void link_state_edges() {
    std::printf("the link-state notifier follows link_up() (#2835):\n");
    mem_pair_t n;
    edge_log_t log_a{.link = &n.a, .seq = {}};
    edge_log_t log_b{.link = &n.b, .seq = {}};
    (void)n.a.set_link_state_notifier(&edge_log_t::fire, &log_a);
    (void)n.b.set_link_state_notifier(&edge_log_t::fire, &log_b);
    bring_up(n);
    check(log_a.seq == "U" && log_b.seq == "U", "  the first session is one up on each side");
    n.a.rekey();
    n.settle();
    check(log_a.seq == "U" && log_b.seq == "U", "  a routine rekey reports nothing");

    test_host_t rebooted_host;
    rebooted_host.counter = 1000;
    mem_link_t rebooted(conn_role_t::DIAL, rebooted_host, mem_config(), n.wire, 0);
    rebooted.dial();
    n.b.carrier().pump();
    rebooted.carrier().pump();
    rebooted.send(std::span<const std::byte>(value_frame("back")));
    n.b.carrier().pump();
    check(log_b.seq == "UD!U" && n.b.link_up(),
          "  a fresh peer's session is a down, then an up, with the link sending throughout");

    tr::net::noise_link_test_door_t::set_send_nonce(n.a, noise::kNonceLimit);
    n.a.send(std::span<const std::byte>(value_frame("spent")));
    check(log_a.seq == "UD" && !n.a.link_up(), "  a spent session is one down");
}

/** @brief Print every counter of link @p l, named @p side, on one line. */
template <class Link>
void print_counters(const char* side, const Link& l) {
    std::printf("    %s:", side);
    for (std::size_t i = 0; i < noise::kCounterNouns.size(); ++i)
        std::printf(" %.*s=%llu", int(noise::kCounterNouns[i].size()),
                    noise::kCounterNouns[i].data(),
                    static_cast<unsigned long long>(l.count(counter_t(i))));
    const auto d = l.drop_stats();
    std::printf(" malformed_rx=%llu dropped_tx=%llu\n",
                static_cast<unsigned long long>(d.malformed_rx),
                static_cast<unsigned long long>(d.dropped_tx));
}

/**
 * @brief A copy of A's XXpsk3 third message delivered after B promoted the session finds no
 *        handshake to repeat: B counts it stale, nothing else moves, and data still flows both
 *        ways (the late retransmission a loaded host can produce, RFC-0038 §7.4).
 */
void late_handshake_repeat_is_stale() {
    std::printf("a third message arriving after promotion:\n");
    mem_pair_t n;
    bring_up(n);
    check(n.a.state() == link_state_t::UP, "  (setup: the link is up)");
    const auto third = find_sent(n.wire, 0, 0x1A);
    check(!third.empty(), "  (setup: A's third message on the wire)");
    const std::size_t sent = n.wire.log.size();
    const std::uint64_t retransmits_a = n.a.count(counter_t::RETRANSMITS);
    const std::uint64_t retransmits_b = n.b.count(counter_t::RETRANSMITS);
    n.b.carrier().inject(third, kAddrA);
    check(n.b.count(counter_t::STALE) == 1 && n.wire.log.size() == sent,
          "  B counts the late copy in noise_stale and answers nothing");
    bool quiet = n.a.drop_stats().dropped_tx == 0 && n.b.drop_stats().dropped_tx == 0 &&
                 n.a.drop_stats().malformed_rx == 0 && n.b.drop_stats().malformed_rx == 0 &&
                 n.a.count(counter_t::STALE) == 0 &&
                 n.a.count(counter_t::RETRANSMITS) == retransmits_a &&
                 n.b.count(counter_t::RETRANSMITS) == retransmits_b;
    for (const counter_t c :
         {counter_t::HANDSHAKE_FAILED, counter_t::HANDSHAKE_REPLAYED, counter_t::PENDING_SUPERSEDED,
          counter_t::PENDING_EXPIRED, counter_t::DECRYPT_FAILED, counter_t::REPLAYED,
          counter_t::OVERSIZE, counter_t::EXPIRED, counter_t::IDENTITY_REFUSED})
        quiet = quiet && n.a.count(c) == 0 && n.b.count(c) == 0;
    check(quiet, "  ... no other counter moves on either side, nor either side's retransmits");
    if (!quiet) {
        print_counters("A", n.a);
        print_counters("B", n.b);
    }
    const std::size_t at_b = n.sink_b.frames.size();
    const std::size_t at_a = n.sink_a.frames.size();
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.b.send(std::span<const std::byte>(value_frame("pong")));
    n.settle();
    check(n.sink_b.frames.size() == at_b + 1 && n.sink_a.frames.size() == at_a + 1 &&
              n.a.link_up() && n.b.link_up(),
          "  the session still carries data both ways");
}

/** @brief A frame above `max_frame` is refused at send, whole, and counted. */
void oversize_refused() {
    std::printf("a frame above max_frame is refused at send:\n");
    noise_config_t c = mem_config();
    c.max_frame = 64;
    mem_pair_t n(c, mem_config());
    check(n.a.max_frame() == 64, "  max_frame is the configured one");
    n.a.dial();
    n.settle();
    const std::vector<std::byte> big(65, std::byte{0x5A});
    const std::size_t sent = n.wire.log.size();
    n.a.send(std::span(big));
    check(n.a.count(counter_t::OVERSIZE) == 1 && n.wire.log.size() == sent,
          "  counted in noise_oversize; nothing is sent, nothing truncated");
    mem_wire_t w;
    test_host_t h;
    mem_link_t tiny(conn_role_t::DIAL, h, mem_config(), w, 0, std::size_t{609});
    check(!tiny.ok(), "  a carrier below the largest handshake message cannot carry the link");
}

/**
 * @brief The state at rest is one block from `memory.state`; a handshake draws its slot from
 *        the same source and returns it at promotion; each send draws one block from
 *        `memory.io`. The sizes printed are the RAM per link at rest and per handshake.
 */
void state_from_the_links_own_source() {
    std::printf("session and handshake state come from the link's own source:\n");
    counting_source_t state_a;
    counting_source_t io_a;
    counting_source_t state_b;
    counting_source_t io_b;
    noise_config_t ca = mem_config();
    ca.memory.state = &state_a;
    ca.memory.io = &io_a;
    noise_config_t cb = mem_config();
    cb.memory.state = &state_b;
    cb.memory.io = &io_b;
    {
        mem_pair_t n(ca, cb);
        check(state_a.allocs == 1 && state_b.allocs == 1 && state_a.live > 0,
              "  one block per link at rest, drawn when it is built");
        const std::size_t rest_a = state_a.live;
        const std::size_t rest_b = state_b.live;
        std::printf("  state_bytes(): %zu B (RFC-0038 §10.2: one session, remote key, subject)\n",
                    mem_link_t::state_bytes());
        check(rest_a == mem_link_t::state_bytes() && rest_b == mem_link_t::state_bytes(),
              "  the block at rest is state_bytes(), in either role");
        n.sink_b.then = [&](std::span<const std::byte> f) { n.b.send(f); };
        n.a.dial();
        n.settle();
        for (int i = 0; i < 3; ++i) n.a.send(std::span<const std::byte>(value_frame("ping")));
        n.settle();
        check(n.sink_a.frames.size() == 3, "  (three exchanges completed)");
        std::printf(
            "  at rest: DIAL %zu B, LISTEN %zu B; XXpsk3 peak: DIAL +%zu B, LISTEN +%zu B\n",
            rest_a, rest_b, state_a.peak - rest_a, state_b.peak - rest_b);
        check(state_a.allocs == 2 && state_b.allocs == 2 && state_a.live == rest_a &&
                  state_b.live == rest_b,
              "  a handshake draws one slot per side and returns it at promotion");
        state_a.peak = state_a.live;
        state_b.peak = state_b.live;
        n.a.rekey();
        n.settle();
        std::printf("  IKpsk2 rekey peak: DIAL +%zu B, LISTEN +%zu B\n", state_a.peak - rest_a,
                    state_b.peak - rest_b);
        check(state_a.allocs == 3 && state_b.allocs == 3 && state_a.live == rest_a &&
                  state_b.live == rest_b,
              "  ... and so does a rekey");
        check(io_a.allocs == 3 && io_b.allocs == 3 && io_a.live == 0 && io_b.live == 0,
              "  one seal block per frame from memory.io, each returned after its send");
        n.b.carrier().inject(n.wire.log[0].bytes, kAddrA);  // a replayed first message
        check(state_b.allocs == 3 && io_b.allocs == 3, "  a refused first message draws nothing");
    }
    check(state_a.live == 0 && state_b.live == 0, "  every block is returned with the link");
    test_host_t h;
    h.name = "other";
    mem_wire_t w;
    mem_link_t unknown(conn_role_t::DIAL, h, mem_config(), w, 0);
    check(!unknown.ok(), "  an unknown PSK reference leaves the link inert");
}

/** @brief #3533: a link whose node static key did not install reports `BIND_FAILED`, whatever
 *         its role, and a demand does not change that. */
void inert_link_reports_bind_failed() {
    std::printf("a link with no installed node key reports BIND_FAILED:\n");
    test_host_t h{3};
    mem_wire_t w;
    mem_link_t dialer(conn_role_t::DIAL, h, mem_config(), w, 0);
    mem_link_t listener(conn_role_t::LISTEN, h, mem_config(), w, 1);
    check(!h.installed && !dialer.ok() && !listener.ok(), "  (setup: both links are inert)");
    check(listener.state() == link_state_t::BIND_FAILED, "  on LISTEN");
    check(dialer.state() == link_state_t::BIND_FAILED, "  on DIAL");
    dialer.dial();
    dialer.send(std::span<const std::byte>(value_frame("demand")));
    (void)dialer.sweep(1, 0);
    check(dialer.state() == link_state_t::BIND_FAILED && w.log.empty(),
          "  ... and still after a dial, a send and a sweep, with nothing sent");
}

/** @brief #3602: the constructor points the base's egress store at `memory.io`. */
void ctor_wires_the_base_egress() {
    std::printf("the base's egress store is the link's memory.io:\n");
    tr::testing::counted_io_t io;
    noise_config_t c = mem_config();
    c.memory.io = &io;
    test_host_t h;
    mem_wire_t w;
    mem_link_t link(conn_role_t::LISTEN, h, c, w, 1);
    check(link.ok(), "  (setup: the link came up)");
    tr::testing::check_ctor_wires_egress(link, io);
}

/** @brief #3551: the factory's refusal names the key that caused it. */
void factory_refusal_names_the_key() {
    std::printf("the Noise factory names the SPEC key it refuses:\n");
    using tr::graph::status_t;
    test_host_t h;
    const tr::net::udp_config_t carrier{};
    const auto factory = tr::net::noise_transport_factory<tr::net::udp_transport_t, B>(h, carrier);
    const auto spec = [] { return tr::net::conn_spec_t("x").text("psk", "link-psk"); };
    const auto listen = tr::testing::whole_settings(conn_role_t::LISTEN);
    for (const std::string_view key : noise::kRemovedDeadlineKeys)
        tr::testing::check_refusal(factory, listen, spec().u32(key, 1), status_t::SCHEMA_NOT_FOUND,
                                   key);
    tr::testing::check_refusal(factory, listen, tr::net::conn_spec_t("x"), status_t::TYPE_MISMATCH,
                               "psk");
    auto no_port = listen;
    no_port.port_set = false;
    tr::testing::check_refusal(factory, no_port, spec(), status_t::TYPE_MISMATCH, "port");
    auto no_addr = tr::testing::whole_settings(conn_role_t::DIAL);
    no_addr.addr = {};
    tr::testing::check_refusal(factory, no_addr, spec(), status_t::TYPE_MISMATCH, "addr");
    auto any_port = listen;
    any_port.port = 0;
    tr::testing::check_refusal(factory, any_port,
                               tr::net::conn_spec_t("x").text("psk", "no-such-key"),
                               status_t::TRANSPORT_DOWN, {});
}

/**
 * @brief A verifier refusal on each side and in each pattern (RFC-0038 §6.6): counted in
 *        `noise_identity_refused`, nothing sent, nothing kept; a refused DIAL link is held
 *        refused, with no attempt and no X25519, until the application releases it.
 */
void verifier_refusals() {
    std::printf("a verifier refusal on each side and in each pattern:\n");
    {
        mem_pair_t n;
        n.host_b.refuse_all = true;
        n.a.dial();
        n.b.carrier().pump();
        n.a.carrier().pump();
        const std::size_t sent = sent_by(n.wire, 1);
        n.b.carrier().pump();
        check(n.b.count(counter_t::IDENTITY_REFUSED) == 1 && sent_by(n.wire, 1) == sent &&
                  !n.b.link_up() && !n.b.remote_static(),
              "  XXpsk3 responder: refused at the third message, counted, silent, nothing kept");
    }
    {
        mem_pair_t n;
        n.host_b.refuse_all = true;
        n.host_a.peer = key(kDeviceB.x_public);
        n.a.dial();
        n.b.carrier().pump();
        check(n.b.count(counter_t::IDENTITY_REFUSED) == 1 && sent_by(n.wire, 1) == 0,
              "  IKpsk2 responder: refused before its second message, nothing sent");
    }
    for (const bool ik : {false, true}) {
        mem_pair_t n;
        (void)n.a.sweep(0, 0);
        n.host_a.refuse_all = true;
        if (ik) n.host_a.peer = key(kDeviceB.x_public);
        n.a.dial();
        n.b.carrier().pump();
        const std::size_t sent = sent_by(n.wire, 0);
        n.a.carrier().pump();
        check(n.a.count(counter_t::IDENTITY_REFUSED) == 1 && sent_by(n.wire, 0) == sent,
              ik ? "  IKpsk2 initiator: refused, counted, no confirmation"
                 : "  XXpsk3 initiator: refused, counted, no third message");
        check(n.a.held_refused() && n.a.state() == link_state_t::DORMANT && !n.a.link_up(),
              "  ... and held refused: dormant");
        const std::size_t dh = g_x25519.load();
        (void)n.a.sweep(10'000, 0);
        n.a.dial();
        n.a.send(std::span<const std::byte>(value_frame("x")));
        check(sent_by(n.wire, 0) == sent && g_x25519.load() == dh,
              "  no attempt on a deadline, a demand or a send, and no X25519");
        n.a.release_refused();
        check(sent_by(n.wire, 0) == sent, "  release starts nothing itself");
        n.a.dial();
        check(sent_by(n.wire, 0) == sent + 1, "  the next demand dials again");
    }
}

/** @brief An IKpsk2 attempt to a peer whose key changed never completes and never falls back
 *         to a first contact (RFC-0038 §7.6). */
void changed_key_never_falls_back() {
    std::printf("an IKpsk2 attempt to a changed key never falls back to XXpsk3:\n");
    mem_pair_t n;
    (void)n.a.sweep(0, 0);
    n.host_a.peer = key(kDeviceA.x_public);  // not B's key
    n.a.dial();
    for (std::uint64_t t = 10; t <= 1000; t += 10) {
        n.settle();
        (void)n.a.sweep(t, 0);
    }
    n.settle();
    n.a.dial();
    bool only_ik = true;
    for (const datagram_t& d : n.wire.log)
        if (d.from == 0) only_ik = only_ik && std::to_integer<std::uint8_t>(d.bytes[0]) == 0x28;
    check(!n.a.link_up() && sent_by(n.wire, 1) == 0, "  the responder never answers");
    check(only_ik && sent_by(n.wire, 0) > 2,
          "  every attempt, after the deadline too, is IKpsk2: no automatic downgrade");
    check(n.b.count(counter_t::HANDSHAKE_FAILED) >= 1 && n.host_b.asks() == 0,
          "  the responder counts it a failed handshake, before its verifier");
}

/**
 * @brief `revoke` (RFC-0038 §6.10): a live session ends at once, nothing is sent, and the next
 *        IKpsk2 is refused by the verifier; a key with no session changes nothing; a key verified
 *        but still in a handshake slot never becomes the link's identity.
 */
void revoke_cases() {
    std::printf("revoke ends every session bound to a key (RFC-0038 §6.10):\n");
    const key32_t a_pub = key(kDeviceA.x_public);
    const key32_t b_pub = key(kDeviceB.x_public);
    {
        mem_pair_t n;
        bring_up(n);
        int downs_b = 0;
        (void)n.b.set_link_state_notifier(&count_down, &downs_b);
        const std::size_t sent = n.wire.log.size();
        n.host_b.link_list().revoke(key("00" + std::string(62, '7')));
        check(n.b.link_up() && downs_b == 0 && n.wire.log.size() == sent,
              "  a key no link holds changes nothing");
        n.host_b.refuse(a_pub);  // the policy refuses first, then revokes
        n.host_b.link_list().revoke(a_pub);
        check(!n.b.link_up() && downs_b == 1 && n.wire.log.size() == sent,
              "  the responder's session ends at once: link down, nothing sent to the peer");
        check(n.b.state() == link_state_t::LISTENING && !n.b.remote_static() &&
                  subject_of(n.b).empty(),
              "  it keeps listening, with no key and no subject");
        n.a.send(std::span<const std::byte>(value_frame("after")));
        n.b.carrier().pump();
        check(n.sink_b.frames.size() == 1 && n.b.count(counter_t::STALE) == 1,
              "  the peer's next frame names no session");
        n.a.rekey();
        n.b.carrier().pump();
        check(n.b.count(counter_t::IDENTITY_REFUSED) == 1 && sent_by(n.wire, 1) == 3,
              "  its next IKpsk2 is refused by the verifier, unanswered");
    }
    {
        mem_pair_t n;
        bring_up(n);
        int downs_a = 0;
        (void)n.a.set_link_state_notifier(&count_down, &downs_a);
        const std::size_t sent = n.wire.log.size();
        n.host_a.refuse(b_pub);
        n.host_a.link_list().revoke(b_pub);
        check(!n.a.link_up() && downs_a == 1 && n.a.held_refused() &&
                  n.a.state() == link_state_t::DORMANT && n.wire.log.size() == sent,
              "  a DIAL link to the revoked key goes down, dormant and held refused");
        n.a.send(std::span<const std::byte>(value_frame("x")));
        check(n.wire.log.size() == sent, "  ... and does not re-dial");
    }
    {
        mem_pair_t n;
        n.a.dial();
        n.b.carrier().pump();
        n.a.carrier().pump();      // the third message and the confirmation, queued for B
        n.b.carrier().pump_one();  // B verifies A at the third message, then holds it pending
        check(n.host_b.asks() == 1 && !n.b.remote_static(),
              "  (setup: B verified A and awaits the confirmation)");
        n.host_b.refuse(a_pub);
        n.host_b.link_list().revoke(a_pub);
        n.b.carrier().pump();  // the confirmation
        check(n.b.count(counter_t::STALE) == 1 && !n.b.remote_static() && subject_of(n.b).empty() &&
                  n.sink_b.frames.empty(),
              "  revoked before its confirmation: the handshake is discarded, A never becomes "
              "the responder's identity");
    }
    {
        mem_pair_t n;
        n.host_a.peer = b_pub;
        n.a.dial();
        n.b.carrier().pump();
        n.a.carrier().pump();  // A verified B, confirms, holds the session unacknowledged
        check(n.a.link_up() && n.host_a.asks() == 1, "  (setup: A unacknowledged)");
        n.host_a.refuse(b_pub);
        n.host_a.link_list().revoke(b_pub);
        check(!n.a.link_up() && n.a.held_refused() && !n.a.remote_static(),
              "  revoked while unacknowledged: discarded, held refused, B never A's identity");
        n.settle();
        check(n.a.count(counter_t::STALE) == 1 && n.a.state() == link_state_t::DORMANT,
              "  the acknowledgement that follows names no session");
    }
}

/**
 * @brief Two keys on one LISTEN link (identity is bound at promotion): B holds a live session
 *        from device A (K1, `dev-a`) while device C (K2, `dev-c`) brings a handshake that is
 *        verified but not yet confirmed. `revoke` ends only what is bound to the key it names.
 */
void revoke_with_two_keys() {
    std::printf("revoke with a live session and another key's handshake pending:\n");
    const key32_t k1 = key(kDeviceA.x_public);
    const key32_t k2 = key(kDeviceCPublic);
    for (const bool revoke_live : {true, false}) {
        mem_pair_t n;
        n.host_b.named = {{k1, "dev-a"}, {k2, "dev-c"}};
        bring_up(n);
        int downs_b = 0;
        (void)n.b.set_link_state_notifier(&count_down, &downs_b);
        test_host_t host_c{2};
        host_c.counter = 1000;
        mem_link_t c(conn_role_t::DIAL, host_c, mem_config(), n.wire, 0);
        sink_t sink_c;
        c.set_receiver(sink_c);
        c.dial();
        n.b.carrier().pump();      // C's first message: B answers with its second
        c.carrier().pump();        // C verifies B, sends its third and its confirmation
        n.b.carrier().pump_one();  // B verifies C at the third message; C's session is pending
        check(n.host_b.asks() == 2 && n.host_b.asked.back().first == k2,
              "  (setup: B verified C's key, the session awaits its confirmation)");
        datagram_t confirmation = std::move(n.wire.inbox[1].front());
        n.wire.inbox[1].pop_front();
        std::vector<std::string> seen;
        n.sink_b.then = [&](std::span<const std::byte>) { seen.push_back(subject_of(n.b)); };
        n.a.send(std::span<const std::byte>(value_frame("from-a")));
        n.b.carrier().pump();
        check(seen == std::vector<std::string>{"dev-a"} && n.b.remote_static() == k1,
              "  before promotion, a frame from A is judged as dev-a, and the link's key is K1");
        if (revoke_live) {
            n.host_b.refuse(k1);
            n.host_b.link_list().revoke(k1);
            check(downs_b == 1 && !n.b.remote_static(),
                  "  revoke(K1): A's session ends, with a down edge");
            n.b.carrier().inject(confirmation.bytes, kAddrA);
            check(n.b.remote_static() == k2 && n.b.link_up(),
                  "  C's pending handshake survives, and its confirmation promotes it");
            n.sink_b.then = [&](std::span<const std::byte>) { seen.push_back(subject_of(n.b)); };
            c.carrier().pump();  // B's acknowledgement
            c.send(std::span<const std::byte>(value_frame("from-c")));
            n.b.carrier().pump();
            check(seen.size() == 2 && seen.back() == "dev-c",
                  "  the link's identity is now K2, dev-c");
        } else {
            n.host_b.refuse(k2);
            n.host_b.link_list().revoke(k2);
            check(downs_b == 0 && n.b.remote_static() == k1 && n.b.link_up(),
                  "  revoke(K2): A's live session stands, with no edge");
            n.b.carrier().inject(confirmation.bytes, kAddrA);
            check(n.b.count(counter_t::STALE) >= 1 && n.b.remote_static() == k1,
                  "  C's handshake was discarded: its confirmation names no session");
            n.a.send(std::span<const std::byte>(value_frame("again")));
            n.b.carrier().pump();
            check(seen.size() == 2 && seen.back() == "dev-a",
                  "  and frames from A are still delivered as dev-a");
        }
    }
}

/** @brief The test application's clock: steady nanoseconds (the link has none of its own). */
std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

/** @brief Poll until @p pred holds or @p budget passes, driving both links with `now`. */
template <class Pred>
bool drive(udp_link_t& a, udp_link_t& b, Pred pred, std::chrono::milliseconds budget) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < budget) {
        const std::uint64_t now = now_ns();
        (void)a.sweep(now, 0);
        (void)b.sweep(now, 0);
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return pred();
}

/** @brief A READ reply's record. */
struct got_t {
    std::atomic<int> calls{0};    /**< @brief Replies seen. */
    std::mutex mu;                /**< @brief Guards @ref bytes. */
    std::vector<std::byte> bytes; /**< @brief The last reply. */
};

/** @brief The record sink. */
void on_got(void* ctx, const tr::view::rope_t& reply) {
    auto* g = static_cast<got_t*>(ctx);
    const tr::view::view_t m = reply.materialize();
    {
        const std::lock_guard lock(g->mu);
        g->bytes.assign(m.bytes().begin(), m.bytes().end());
    }
    g->calls.fetch_add(1);
}

/** @brief The u64 value of @p noun in a decoded `:stats` block, or ~0. */
std::uint64_t stat(const tr::wire::tlv_t& block, std::string_view noun) {
    for (std::size_t i = 0; i + 1 < block.children.size(); i += 2) {
        if (tr::detail::as_string_view(block.children[i].payload) != noun) continue;
        if (block.children[i + 1].payload.size() != 8) break;
        return tr::detail::load_le<std::uint64_t>(block.children[i + 1].payload);
    }
    return ~std::uint64_t{0};
}

/** @brief A decoded stats block and the bytes its spans point into. */
struct stats_read_t {
    std::vector<std::byte> bytes; /**< @brief The bytes. */
    tr::wire::tlv_t tlv;          /**< @brief The decoded block. */
};

/** @brief Read `/sensor/temp:stats.link.<child>` on @p g and decode it. */
std::optional<stats_read_t> stats_block(graph_t& g, const char* path) {
    const auto p = path_t::parse(path);
    if (!p) return std::nullopt;
    const auto v = g.find(p->key());
    if (!v) return std::nullopt;
    const auto r = g.read(*v, p->field(), {});
    if (!r) return std::nullopt;
    const tr::view::view_t flat = (*r)->flatten();
    std::optional<stats_read_t> out(std::in_place);
    out->bytes.assign(flat.bytes().begin(), flat.bytes().end());
    auto decoded = tr::wire::decode(out->bytes);
    if (!decoded) return std::nullopt;
    out->tlv = std::move(*decoded);
    return out;
}

/** @brief The config of the UDP cases; their deadlines are @ref kUdpTiming. */
noise_config_t udp_config() { return noise_config_t{.psk_ref = "link-psk"}; }

/**
 * @brief Two graph nodes over real UDP: node A reads `/sensor/temp` on node B through a Noise
 *        link, and B's `:stats.link.a` carries the `noise_*` nouns.
 */
void two_nodes_over_udp() {
    std::printf("two nodes over a Noise link on UDP: a READ and its reply:\n");
    graph_t ga;
    graph_t gb;
    tr::net::fwd_router_t ra(ga);
    tr::net::fwd_router_t rb(gb);
    test_host_t host_a{0, kUdpTiming};
    test_host_t host_b{1, kUdpTiming};
    // The links after the routers, so they are destroyed first (their carriers' threads join).
    udp_link_t b(conn_role_t::LISTEN, host_b, udp_config(), std::uint16_t{0}, std::string_view{},
                 std::uint16_t{0});
    udp_link_t a(conn_role_t::DIAL, host_a, udp_config(), std::uint16_t{0},
                 std::string_view{"127.0.0.1"}, b.carrier().local_port());
    check(a.ok() && b.ok(), "  both links came up");
    (void)a.sweep(now_ns(), 0);  // deadlines count from the last `now` a link was given
    (void)b.sweep(now_ns(), 0);
    const auto temp = gb.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, tr::testing::make_value(value_frame("21.5")));
    (void)ra.attach_link("b", a);
    (void)rb.attach_link("a", b);

    got_t dropped;
    tr::net::fwd_router_t::origin_t first{&on_got, &dropped};
    check(ra.originate(first, fwd_op_t::READ, path_t("/b/sensor/temp")).has_value(),
          "  a READ on the dormant link is originated");
    check(a.drop_stats().dropped_tx == 1, "  ... fails at once, counted, and dials");
    (void)ra.cancel(first);
    check(drive(
              a, b, [&] { return a.link_up(); }, std::chrono::milliseconds(3000)),
          "  the initiator holds a session after the first contact");

    got_t got;
    tr::net::fwd_router_t::origin_t second{&on_got, &got};
    check(ra.originate(second, fwd_op_t::READ, path_t("/b/sensor/temp")).has_value(),
          "  the READ is sent on the session");
    check(drive(
              a, b, [&] { return got.calls.load() == 1; }, std::chrono::milliseconds(3000)),
          "  the reply arrives");
    check(a.state() == link_state_t::UP, "  the initiator is UP");
    {
        const std::lock_guard lock(got.mu);
        const auto decoded = tr::wire::decode(got.bytes);
        const auto want = value_frame("21.5");
        check(decoded && decoded->children.size() >= 5 &&
                  decoded->children[4].payload.size() == 4 &&
                  std::memcmp(decoded->children[4].payload.data(), want.data() + 4, 4) == 0,
              "  the reply carries B's value");
    }

    const auto block = stats_block(gb, "/sensor/temp:stats.link.a");
    check(block.has_value(), "  B's :stats.link.a reads");
    if (block) {
        // A handshake message the other side retransmitted can arrive after the step it
        // repeats is over: a third message after B promoted its pending session, or a stored
        // second message after A split. The late copy finds no handshake to repeat and counts
        // as stale (late_handshake_repeat_is_stale shows it). On a loaded host the 20 ms retry
        // can fire before the reply lands, so each side's stale is bounded by the other's
        // retransmits. A's one dropped_tx is the READ on the dormant link above.
        const auto failed = [](const udp_link_t& l) {
            return l.count(counter_t::HANDSHAKE_FAILED) != 0 || l.count(counter_t::OVERSIZE) != 0;
        };
        const bool ok = stat(block->tlv, "noise_handshake_failed") == 0 &&
                        stat(block->tlv, "noise_oversize") == 0 &&
                        stat(block->tlv, "dropped_tx") == 0 &&
                        stat(block->tlv, "noise_stale") <= a.count(counter_t::RETRANSMITS) &&
                        !failed(a) && a.drop_stats().dropped_tx == 1 &&
                        a.count(counter_t::STALE) <= b.count(counter_t::RETRANSMITS);
        check(ok, "  ... with the noise_* nouns beside the universal three");
        if (!ok) {
            print_counters("A", a);
            print_counters("B", b);
        }
        // A loaded host can retransmit even on loopback, so the count is only required present.
        check(stat(block->tlv, "noise_retransmits") != ~std::uint64_t{0} &&
                  stat(block->tlv, "noise_expired") == 0 &&
                  stat(block->tlv, "noise_identity_refused") == 0,
              "  ... all eleven of them");
    }
}

/** @brief A wrong PSK over UDP: the responder counts it, and the initiator never comes up. */
void wrong_key_over_udp() {
    std::printf("a wrong PSK over UDP:\n");
    test_host_t host_a{0, kUdpTiming};
    test_host_t host_b{1, kUdpTiming};
    host_b.psk_key[31] ^= std::byte{0x80};
    udp_link_t b(conn_role_t::LISTEN, host_b, udp_config(), std::uint16_t{0}, std::string_view{},
                 std::uint16_t{0});
    udp_link_t a(conn_role_t::DIAL, host_a, udp_config(), std::uint16_t{0},
                 std::string_view{"127.0.0.1"}, b.carrier().local_port());
    (void)a.sweep(now_ns(), 0);
    (void)b.sweep(now_ns(), 0);
    a.dial();
    check(drive(
              a, b, [&] { return b.count(counter_t::HANDSHAKE_FAILED) >= 2; },
              std::chrono::milliseconds(3000)),
          "  the responder refuses the first message and its retransmission");
    check(!a.link_up() && a.state() == link_state_t::DIALING,
          "  the initiator never holds a session");
    check(a.count(counter_t::STALE) == 0 && a.drop_stats().malformed_rx == 0 &&
              a.count(counter_t::HANDSHAKE_FAILED) == 0,
          "  the initiator received nothing at all");
}

/** @brief A receiver that only counts frames, from the carrier's thread. */
struct count_sink_t {
    std::atomic<std::size_t>* n; /**< @brief The count. */
    /** @brief Count one frame. */
    void operator()(std::span<const std::byte>) const { n->fetch_add(1); }
};

/**
 * @brief `revoke` against frames in flight, over real UDP (maintainer decision 2026-12-25,
 *        recorded on #3336): a sender thread streams frames while the policy revokes the
 *        sender's key; once `revoke` returns, nothing more is decrypted on either link. Frames
 *        decrypted before it may still be delivered. Run under TSan in CI.
 */
void revoke_under_traffic_over_udp() {
    std::printf("revoke against frames in flight, over UDP:\n");
    test_host_t host_a{0, kUdpTiming};
    test_host_t host_b{1, kUdpTiming};
    host_a.peer = key(kDeviceB.x_public);
    udp_link_t b(conn_role_t::LISTEN, host_b, udp_config(), std::uint16_t{0}, std::string_view{},
                 std::uint16_t{0});
    udp_link_t a(conn_role_t::DIAL, host_a, udp_config(), std::uint16_t{0},
                 std::string_view{"127.0.0.1"}, b.carrier().local_port());
    std::atomic<std::size_t> delivered{0};
    count_sink_t sink{&delivered};
    b.set_receiver(sink);
    (void)a.sweep(now_ns(), 0);
    (void)b.sweep(now_ns(), 0);
    a.dial();
    const auto frame = value_frame("stream");
    check(drive(
              a, b,
              [&] {
                  a.send(std::span(frame));
                  return a.state() == link_state_t::UP && delivered.load() > 0;
              },
              std::chrono::milliseconds(3000)),
          "  (setup: the link is up and frames flow)");
    std::atomic<bool> stop{false};
    std::thread sender([&] {
        while (!stop.load()) {
            a.send(std::span(frame));
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    host_b.refuse(key(kDeviceA.x_public));
    host_b.link_list().revoke(key(kDeviceA.x_public));
    const std::size_t opens_at_return = g_opens.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true);
    sender.join();
    check(g_opens.load() == opens_at_return,
          "  once revoke returns, no frame is decrypted on either link");
    check(b.count(counter_t::STALE) > 0 && !b.link_up(),
          "  the frames that keep arriving name no session");
}

/** @brief The `now` of the config-created cases, in milliseconds. */
std::uint64_t now_ms() { return now_ns() / 1'000'000; }

/** @brief One node of the config-created cases: graph, router, `/net`, its host. */
struct spec_node_t {
    /** @brief First, so it outlives the links `/net` holds; deadlines in milliseconds. */
    test_host_t host{
        0, noise::timing_t{.retry = 20, .retry_cap = 200, .attempt = 2000, .pending_expiry = 2000}};
    tr::net::udp_config_t carrier{};
    graph_t g;
    tr::net::fwd_router_t router{g};
    tr::net::transport_vertex_t net{g, router};
    /** @brief Register the Noise kind and a module per role. */
    spec_node_t() {
        net.register_transport_type(
            "noise", tr::net::noise_transport_factory<tr::net::udp_transport_t, B>(host, carrier));
        (void)net.register_module("noise-server", "noise", conn_role_t::LISTEN);
        (void)net.register_module("noise-client", "noise", conn_role_t::DIAL);
    }
    /** @brief The Noise link the factory built for @p name, or null. */
    udp_link_t* link(std::string_view name) {
        return dynamic_cast<udp_link_t*>(tr::testing::link_of(net, name));
    }
};

/** @brief Sweep both nodes with `now` in milliseconds until @p pred holds or 3 s pass. */
template <class Pred>
bool drive_nodes(spec_node_t& a, spec_node_t& b, Pred pred) {
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(3)) {
        const std::uint64_t now = now_ms();
        (void)a.net.sweep(now, 0);
        (void)b.net.sweep(now, 0);
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return pred();
}
/**
 * @brief Two nodes whose Noise links are created by connection SPECs: the factory parses `psk`
 *        (#2064; the deadlines are the host's, #3412), refuses a SPEC without `psk`, and a READ and
 * its reply cross the session the SPECs built.
 */
void config_created_over_udp() {
    std::printf("two nodes, Noise links created from connection SPECs:\n");
    spec_node_t a;
    spec_node_t b;
    check(!b.g.write(path_t("/net/noise-server/conn"),
                     tr::net::conn_spec_t("x").port(0).kind("noise").view())
               .has_value(),
          "  a SPEC without the kind-private psk key is refused");
    check(!b.g.write(
                  path_t("/net/noise-server/conn"),
                  tr::net::conn_spec_t("y").port(0).kind("noise").text("psk", "no-such-key").view())
               .has_value(),
          "  a SPEC naming a key the store does not hold is refused");
    // The deadline keys #3412 removed are refused, never skipped: each on its own, so a refusal
    // for any other reason cannot stand in for one of them.
    for (const std::string_view key :
         {"retry", "retry_cap", "attempt", "pending_expiry", "rekey_after", "reject_after"}) {
        const auto refused =
            b.g.write(path_t("/net/noise-server/conn"), tr::net::conn_spec_t("r")
                                                            .port(0)
                                                            .kind("noise")
                                                            .text("psk", "link-psk")
                                                            .u32(key, 2000)
                                                            .view());
        check(!refused.has_value() && refused.error() == tr::graph::status_t::SCHEMA_NOT_FOUND &&
                  b.link("net/noise-server/r") == nullptr,
              std::string("  a SPEC carrying the removed key ") + std::string(key) +
                  " is refused with SCHEMA_NOT_FOUND");
    }
    check(b.g.write(path_t("/net/noise-server/conn"),
                    tr::net::conn_spec_t("a").port(0).kind("noise").text("psk", "link-psk").view())
              .has_value(),
          "  B: a LISTEN SPEC with psk builds the link");
    udp_link_t* const lb = b.link("net/noise-server/a");
    const std::uint16_t port = lb != nullptr ? lb->carrier().local_port() : 0;
    check(port != 0, "  ... a Noise link over UDP, bound");
    check(a.g.write(path_t("/net/noise-client/conn"), tr::net::conn_spec_t("b")
                                                          .port(port)
                                                          .kind("noise")
                                                          .addr("127.0.0.1")
                                                          .text("psk", "link-psk")
                                                          .view())
              .has_value(),
          "  A: a DIAL SPEC with psk builds the link, on its host's deadlines");
    udp_link_t* const la = a.link("net/noise-client/b");
    const auto s = a.net.settings_of("net/noise-client/b");
    check(la != nullptr && s.has_value() && s->kind == "noise" && s->port == port,
          "  ... and :settings carry only the universal keys");
    if (la == nullptr || lb == nullptr) return;

    const auto temp = b.g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)b.g.write(temp, tr::testing::make_value(value_frame("21.5")));
    got_t dropped;
    tr::net::fwd_router_t::origin_t first{&on_got, &dropped};
    (void)a.net.sweep(now_ms(), 0);
    (void)b.net.sweep(now_ms(), 0);
    check(a.router.originate(first, fwd_op_t::READ, path_t("/net/noise-client/b/sensor/temp"))
              .has_value(),
          "  a READ on the link without a session is originated");
    check(la->drop_stats().dropped_tx == 1, "  ... fails at once, counted, and dials");
    (void)a.router.cancel(first);
    check(drive_nodes(a, b, [&] { return la->link_up(); }),
          "  the handshake completes on the swept node's now");
    got_t got;
    tr::net::fwd_router_t::origin_t second{&on_got, &got};
    check(a.router.originate(second, fwd_op_t::READ, path_t("/net/noise-client/b/sensor/temp"))
              .has_value(),
          "  the READ is sent on the session");
    check(drive_nodes(a, b, [&] { return got.calls.load() == 1; }), "  the reply arrives");
    check(la->state() == link_state_t::UP && lb->count(counter_t::HANDSHAKE_FAILED) == 0,
          "  the link is UP and nothing was refused");
}

/** @brief A host that persists the responder's mark to @ref disk (#2075). */
struct store_host_t : test_host_t {
    std::uint64_t* disk = nullptr; /**< @brief The persisted mark: outlives any one link. */
    std::size_t writes = 0;        /**< @brief How many times the mark was persisted. */
    std::string ref{};             /**< @brief The PSK reference of the last call. */
    bool fail = false;             /**< @brief Make every write fail. */

    /** @brief The mark last persisted. */
    std::uint64_t restore_mark(std::string_view r) {
        ref = r;
        return *disk;
    }
    /** @brief Persist the mark. */
    bool persist_mark(std::string_view r, std::uint64_t m) {
        ref = r;
        ++writes;
        if (fail) return false;
        *disk = m;
        return true;
    }
};
static_assert(noise::mark_store<store_host_t> && !noise::mark_store<test_host_t>);

/** @brief A Noise link whose responder persists its mark. */
using store_link_t = tr::net::noise_link_t<B, store_host_t, mem_carrier_t>;

static_assert(noise::boot_counter_t{.boot = 2}.next() == (std::uint64_t{2} << 32 | 1));
static_assert(noise::boot_counter_t{.boot = 2, .attempt = UINT32_MAX}.next() == 0,
              "a boot that spent its attempts hands out 0, which every mark refuses");

/** @brief A first message with counter @p counter under @p psk, as an initiator on side 0 of
 *         @p w writes it; taken off the wire, not delivered. */
std::vector<std::byte> first_message(mem_wire_t& w, std::uint64_t counter,
                                     const key32_t& psk = kPsk) {
    test_host_t h;
    h.psk_key = psk;
    h.counter_fixed = counter;  // no peer key: an XXpsk3 first message
    mem_link_t a(conn_role_t::DIAL, h, mem_config(), w, 0);
    a.dial();
    std::vector<std::byte> out = w.inbox[1].back().bytes;
    w.inbox[1].clear();
    return out;
}

/** @brief How many datagrams side 1 (the responder) has sent on @p w. */
std::size_t answers(const mem_wire_t& w) {
    return std::size_t(
        std::count_if(w.log.begin(), w.log.end(), [](const datagram_t& d) { return d.from == 1; }));
}

/**
 * @brief A responder reboot (reference/23 §4, §12.5): with the mark in RAM only, each recorded
 *        first message is admitted at most once; with the mark persisted, none is.
 */
void mark_across_a_responder_reboot() {
    std::printf("the mark across a responder reboot:\n");
    mem_wire_t w;
    std::vector<std::vector<std::byte>> recorded;
    for (std::uint64_t c = 1; c <= 3; ++c) recorded.push_back(first_message(w, c));
    const auto replay_all = [&recorded](auto& link) {
        for (const auto& r : recorded) link.carrier().inject(r, kAddrA);
    };
    {
        test_host_t h;
        mem_link_t live(conn_role_t::LISTEN, h, mem_config(), w, 1);
        replay_all(live);
        check(answers(w) == 3, "  (live: three attempts are answered, the mark is 3)");
    }
    std::size_t before = answers(w);
    {
        test_host_t h;
        mem_link_t rebooted(conn_role_t::LISTEN, h, mem_config(), w, 1);
        replay_all(rebooted);
        replay_all(rebooted);
        // The newest one is still behind the pending session, so its copy is a retransmit,
        // answered with the stored second message: no second handshake (§4 step 1).
        check(answers(w) - before == 4 && rebooted.count(counter_t::RETRANSMITS) == 1 &&
                  rebooted.count(counter_t::HANDSHAKE_REPLAYED) == 2,
              "  mark in RAM: after a reboot each recorded first message is admitted once");
    }
    std::uint64_t disk = 0;
    {
        store_host_t h;
        h.disk = &disk;
        store_link_t live(conn_role_t::LISTEN, h, mem_config(), w, 1);
        check(h.ref == "link-psk", "  a mark store is asked for the mark of the link's PSK");
        replay_all(live);
        check(disk == 3 && h.writes == 3, "  persisted at each rise: one write per first message");
        key32_t wrong = kPsk;
        wrong[0] ^= std::byte{1};
        live.carrier().inject(first_message(w, 9, wrong), kAddrA);
        live.carrier().inject(recorded[0], kAddrA);
        check(h.writes == 3, "  a wrong PSK or a replay writes nothing");
    }
    before = answers(w);
    {
        store_host_t h;
        h.disk = &disk;
        store_link_t rebooted(conn_role_t::LISTEN, h, mem_config(), w, 1);
        replay_all(rebooted);
        check(answers(w) == before && rebooted.count(counter_t::HANDSHAKE_REPLAYED) == 3 &&
                  h.writes == 0,
              "  mark persisted: after a reboot no recorded first message is admitted");
        h.fail = true;
        rebooted.carrier().inject(first_message(w, 4), kAddrA);
        check(answers(w) == before && rebooted.count(counter_t::HANDSHAKE_FAILED) == 1 &&
                  h.writes == 1 && disk == 3,
              "  a write that fails refuses the message: counted, unanswered, nothing admitted");
        rebooted.carrier().inject(first_message(w, 4), kAddrA);
        check(answers(w) == before && rebooted.count(counter_t::HANDSHAKE_REPLAYED) == 4,
              "  ... and the same message is not admitted later either");
        check(!rebooted.clear_mark(), "  clear_mark reports a write that fails");
    }
}

/**
 * @brief A replaced initiator that shares the PSK and restarted its counter: refused, then
 *        admitted once the mark is cleared or the PSK replaced. One that counts boots needs
 *        neither (reference/23 §4).
 */
void replaced_initiator_is_admitted() {
    std::printf("a replaced initiator is not locked out:\n");
    std::uint64_t disk = 0;
    mem_wire_t w;
    store_host_t hb;
    hb.disk = &disk;
    store_link_t b(conn_role_t::LISTEN, hb, mem_config(), w, 1);
    sink_t sb;
    sb.then = [&b](std::span<const std::byte> f) { b.send(f); };
    b.set_receiver(sb);
    const auto settle = [&](mem_link_t& a) {
        while (b.carrier().pump() + a.carrier().pump() != 0) {
        }
    };
    const auto request = [&](mem_link_t& a) {
        a.send(std::span<const std::byte>(value_frame("ping")));
        settle(a);
        return a.state() == link_state_t::UP;
    };
    const auto fresh_start = [&w] {
        w.inbox[0].clear();
        w.inbox[1].clear();
    };
    {
        test_host_t ha;
        ha.counter = 1000;
        mem_link_t a(conn_role_t::DIAL, ha, mem_config(), w, 0);
        a.dial();
        settle(a);
        check(request(a) && disk == 1001, "  (the old initiator was up at counter 1001)");
    }
    const std::vector<std::byte> old_first = w.log[0].bytes;
    fresh_start();
    {
        test_host_t ha;
        mem_link_t a(conn_role_t::DIAL, ha, mem_config(), w, 0);
        (void)a.sweep(0, 0);
        a.dial();
        settle(a);
        check(b.count(counter_t::HANDSHAKE_REPLAYED) == 1 && !a.link_up(),
              "  its replacement restarts at counter 1 and is refused");
        check(b.clear_mark() && disk == 0, "  clear_mark persists 0");
        (void)a.sweep(10, 0);  // the retransmitted first message, counter 1
        settle(a);
        check(request(a), "  after the clear, the replacement's next first message is admitted");
    }
    fresh_start();
    const key32_t next_psk =
        key("a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf");
    hb.psk_key = next_psk;
    hb.name = "next-psk";
    check(b.replace_psk("next-psk") && disk == 0 && hb.ref == "next-psk",
          "  replace_psk resets the mark to 0, persisted under the new PSK's name");
    check(!b.replace_psk("no-such-psk") && hb.ref == "next-psk",
          "  an unknown PSK changes nothing");
    {
        test_host_t ha;
        ha.psk_key = next_psk;
        ha.name = "next-psk";
        noise_config_t ca = mem_config();
        ca.psk_ref = "next-psk";
        mem_link_t a(conn_role_t::DIAL, ha, ca, w, 0);
        a.dial();
        settle(a);
        check(request(a) && disk == 1,
              "  a new initiator at counter 1 under the new PSK is admitted");
        const std::size_t failed = b.count(counter_t::HANDSHAKE_FAILED);
        b.carrier().inject(old_first, kAddrA);
        check(b.count(counter_t::HANDSHAKE_FAILED) == failed + 1,
              "  and a first message recorded under the old PSK fails the PSK check");
    }
    for (std::uint32_t boot = 1; boot <= 2; ++boot) {
        fresh_start();
        test_host_t ha;
        ha.psk_key = next_psk;
        ha.name = "next-psk";
        noise::boot_counter_t bc{.boot = boot};
        ha.counter_fixed = bc.next();
        noise_config_t ca = mem_config();
        ca.psk_ref = "next-psk";
        mem_link_t a(conn_role_t::DIAL, ha, ca, w, 0);
        a.dial();
        settle(a);
        check(request(a), boot == 1 ? "  an initiator that counts boots is admitted"
                                    : "  ... and again after its reboot, with no action");
    }
}
/** @brief A transport that only records what was sent: the mount's far side. */
class span_sink_t final : public tr::net::transport_t {
   public:
    /** @brief Record one frame. */
    void send(std::span<const std::byte> frame) override {
        sent.emplace_back(frame.begin(), frame.end());
    }
    /** @brief Record one gathered frame. */
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte>& f = sent.emplace_back();
        for (const std::span<const std::byte>& s : iov) f.insert(f.end(), s.begin(), s.end());
    }
    std::vector<std::vector<std::byte>> sent; /**< @brief Every frame sent. */
};

/** @brief A heap-owned view over @p bytes (the graph stores owning views). */
tr::view::view_t owned(std::span<const std::byte> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    if (!bytes.empty()) std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    return tr::view::view_t::over(std::move(seg));
}

/** @brief An ACL granting @p subject READ. */
std::vector<std::byte> allow_read(std::string_view subject) {
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = 0,
        .subject = tr::graph::subject_of(subject),
        .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::READ),
        .expires_ns = 0,
    };
    return tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1));
}

/**
 * @brief On a relaying node, an operation forwarded through a mount gets the same verdict at the
 *        door as the same operation judged at the terminus (maintainer decision 2026-12-25,
 *        recorded on #3347; RFC-0038 §6.9): both judge `subject_for(inbound)`, here the Noise
 *        link's verified subject, never its link name.
 *
 * The relay grants READ either to the verified subject `dev-a` or to the inbound link's name
 * `cli`, on its own vertex and on its mount's door alike. A client reads the relay's vertex
 * (judged at the terminus) and reads through the mount (judged at the door).
 */
void door_and_terminus_judge_the_same_subject() {
    std::printf("the door and the terminus judge the same verified subject (#3347):\n");
    for (const bool grant_subject : {true, false}) {
        graph_t g;
        g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
                   {&tr::testing::caller_is_subject_into, nullptr});
        const auto temp = g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
        (void)g.write(temp, tr::testing::make_value(value_frame("21.5")));
        (void)g.register_vertex(path_t("/up"), role_t::STORED_VALUE);
        const auto acl = allow_read(grant_subject ? "dev-a" : "cli");
        (void)g.write(path_t("/sensor/temp:acl"), owned(acl));
        (void)g.write(path_t("/up:acl"), owned(acl));
        tr::net::fwd_router_t r(g);
        graph_t gc;
        tr::net::fwd_router_t rc(gc);
        span_sink_t up;
        mem_wire_t wire;
        test_host_t host_c{0};
        test_host_t host_r{1};
        host_r.subject = "dev-a";
        mem_link_t client(conn_role_t::DIAL, host_c, mem_config(), wire, 0);
        mem_link_t cli(conn_role_t::LISTEN, host_r, mem_config(), wire, 1);
        (void)rc.attach_link("relay", client);
        (void)r.attach_link("cli", cli);
        (void)r.attach_link("up", up);
        const auto settle = [&] {
            while (cli.carrier().pump() + client.carrier().pump() != 0) {
            }
        };
        client.dial();
        settle();
        check(client.state() == link_state_t::UP && cli.remote_static().has_value(),
              "  (setup: the client is up, verified as dev-a)");
        got_t got;
        tr::net::fwd_router_t::origin_t at_terminus{&on_got, &got};
        (void)rc.originate(at_terminus, fwd_op_t::READ, path_t("/relay/sensor/temp"));
        settle();
        const auto value = value_frame("21.5");
        bool terminus_allows = false;
        {
            const std::lock_guard lock(got.mu);
            terminus_allows =
                got.calls.load() == 1 &&
                std::ranges::search(got.bytes, std::span(value).subspan(4)).size() != 0;
        }
        got_t through;
        tr::net::fwd_router_t::origin_t at_door{&on_got, &through};
        (void)rc.originate(at_door, fwd_op_t::READ, path_t("/relay/up/x"));
        settle();
        const bool door_allows = up.sent.size() == 1;
        (void)rc.cancel(at_door);
        check(terminus_allows == grant_subject,
              grant_subject ? "  granted to the verified subject: the terminus allows"
                            : "  granted to the link name only: the terminus refuses");
        check(door_allows == terminus_allows,
              "  ... and the door gives the forwarded read the same verdict");
    }
}
}  // namespace

/**
 * @brief An abandoned unacknowledged rekey is a session boundary for both roles (maintainer
 *        decision 2026-12-26, #3336): the initiator seals nothing more on the session it drops,
 *        reports the link down, and a fresh handshake brings it back up. Driven by state: the
 *        confirmation is lost, and `replace_psk` abandons the handshake in flight.
 */
void abandoned_rekey_is_a_boundary() {
    std::printf("an abandoned unacknowledged rekey is a session boundary:\n");
    mem_pair_t n;
    n.host_b.subject = "dev-a";
    bring_up(n);
    int downs_a = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs_a);
    n.a.rekey();
    n.b.carrier().pump();     // the IKpsk2 first message: B answers and holds the session pending
    n.a.carrier().pump();     // the second message: A holds it unacknowledged, confirms at once
    n.wire.inbox[1].clear();  // the confirmation is lost
    check(n.a.link_up() && n.a.state() == link_state_t::UP,
          "  (setup: A holds an unacknowledged rekey, still up)");
    check(n.a.replace_psk(n.host_a.name), "  replacing the PSK abandons the handshake in flight");
    check(!n.a.link_up() && n.a.state() != link_state_t::UP && downs_a == 1,
          "  the initiator drops its session too: the link reports down, one down edge");
    const std::size_t before = n.wire.log.size();
    n.a.send(std::span<const std::byte>(value_frame("after")));
    bool sealed = false;
    for (std::size_t i = before; i < n.wire.log.size(); ++i)
        sealed = sealed || type_of(n.wire, i) == 0x04 || type_of(n.wire, i) == 0x05;
    check(!sealed && n.wire.log.size() == before + 1,
          "  a send seals nothing on the dropped session: it starts a fresh handshake instead");
    n.settle();
    const std::size_t delivered = n.sink_b.frames.size();
    n.a.send(std::span<const std::byte>(value_frame("fresh")));
    n.settle();
    check(n.a.state() == link_state_t::UP && n.sink_b.frames.size() == delivered + 1,
          "  the fresh handshake brings the link up and delivers on the new session");
}

/**
 * @brief A frame is judged under the subject it was decrypted with (RFC-0038 §6.9, §6.10): a
 *        revoke that runs between its decryption and the terminus, here inside the receive
 *        callback, leaves that frame's caller context unchanged, and the next frame is not
 *        delivered.
 */
void subject_captured_with_the_frame() {
    std::printf("a frame keeps the subject it was decrypted with:\n");
    mem_pair_t n;
    n.host_b.subject = "dev-a";
    bring_up(n);
    const key32_t a_pub = key(kDeviceA.x_public);
    std::string seen;
    n.sink_b.then = [&](std::span<const std::byte>) {
        n.host_b.refuse(a_pub);  // the policy refuses first, then revokes
        n.host_b.link_list().revoke(a_pub);
        seen = subject_of(n.b);
    };
    const std::size_t before = n.sink_b.frames.size();
    n.a.send(std::span<const std::byte>(value_frame("in-flight")));
    n.b.carrier().pump();
    check(n.sink_b.frames.size() == before + 1 && seen == "dev-a" && !n.b.link_up(),
          "  revoked during delivery, the frame is still judged as dev-a");
    n.sink_b.then = nullptr;
    n.a.send(std::span<const std::byte>(value_frame("after")));
    n.b.carrier().pump();
    check(n.sink_b.frames.size() == before + 1 && subject_of(n.b).empty(),
          "  the next frame is not delivered, and no subject is answered outside a delivery");
}

/**
 * @brief A delivery re-entered on the same thread, from inside the receive callback, leaves the
 *        outer frame's subject in place when it returns.
 */
void reentrant_delivery_keeps_the_outer_subject() {
    std::printf("a re-entered delivery keeps the outer frame's subject:\n");
    mem_pair_t n;
    n.host_b.subject = "dev-a";
    bring_up(n);
    n.a.send(std::span<const std::byte>(value_frame("outer")));
    n.a.send(std::span<const std::byte>(value_frame("inner")));
    auto& to_b = n.wire.inbox[1];
    check(to_b.size() == 2, "  (setup: two frames queued for B)");
    datagram_t inner = std::move(to_b.back());
    to_b.pop_back();
    std::string during_inner;
    std::string after_inner;
    int calls = 0;
    n.sink_b.then = [&](std::span<const std::byte>) {
        if (++calls != 1) {
            during_inner = subject_of(n.b);
            return;
        }
        // The inner frame arrives under another subject, so only a link that restores the
        // outer frame's capture reads dev-a again once the inner delivery returns.
        tr::net::noise_link_test_door_t::set_subject(n.b, "dev-x");
        n.b.carrier().inject(inner.bytes, kAddrA);  // delivered re-entrantly, on this thread
        after_inner = subject_of(n.b);
    };
    n.b.carrier().pump();
    check(calls == 2 && during_inner == "dev-x",
          "  the inner frame is judged under the subject it arrived with, dev-x");
    check(after_inner == "dev-a",
          "  after the inner delivery returns, the outer frame is still judged as dev-a");
}

/**
 * @brief An unacknowledged rekey abandoned at its attempt deadline, on the application's `now`, is
 *        a session boundary (maintainer decision 2026-12-26, #3336): the link reports down,
 *        seals nothing more on the dropped session, and a fresh handshake brings it back up.
 */
void rekey_abandoned_at_its_deadline() {
    std::printf("an unacknowledged rekey abandoned at its attempt deadline:\n");
    mem_pair_t n;
    n.host_b.subject = "dev-a";
    bring_up(n);
    int downs_a = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs_a);
    (void)n.a.sweep(1, 0);
    n.a.rekey();
    n.b.carrier().pump();  // B answers and holds the session pending
    n.wire.drop = [](const datagram_t& d) { return d.from == 0; };  // nothing from A arrives
    n.a.carrier().pump();  // A holds the rekey unacknowledged; its confirmation is lost
    check(n.a.link_up() && downs_a == 0, "  (setup: an unacknowledged rekey, link up)");
    (void)n.a.sweep(1 + 1000, 0);  // the attempt deadline of mem_config()
    check(!n.a.link_up() && downs_a == 1,
          "  at the attempt deadline the initiator drops its session: link down, one edge");
    const std::size_t before = n.wire.log.size();
    n.wire.drop = nullptr;
    n.a.send(std::span<const std::byte>(value_frame("after")));
    check(n.wire.log.size() == before + 1 && type_of(n.wire, before) != 0x04 &&
              type_of(n.wire, before) != 0x05,
          "  a send seals nothing on the dropped session: it starts a fresh handshake");
    n.settle();
    const std::size_t delivered = n.sink_b.frames.size();
    n.a.send(std::span<const std::byte>(value_frame("fresh")));
    n.settle();
    check(n.a.state() == link_state_t::UP && n.sink_b.frames.size() == delivered + 1,
          "  the fresh handshake brings the link up and delivers on the new session");
}

/** @brief A point a handshake step waits at, inside a host seam (#3600). */
struct gate_t {
    std::atomic<bool> arrived{false}; /**< @brief A step is waiting here. */
    std::atomic<bool> open{false};    /**< @brief The step may go on. */
    /** @brief The seam's hook: wait here until opened. */
    void wait() {
        arrived = true;
        while (!open) std::this_thread::yield();
    }
    /** @brief Whether a step arrived within five seconds. */
    bool reached() const {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!arrived && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return arrived;
    }
};

/**
 * @brief Run @p f on its own thread and say whether it returned, within five seconds, while
 *        @p g still held the step; then open @p g and join, so an @p f that waited for the step
 *        finishes too and the case does not hang.
 */
bool returns_while_held(gate_t& g, const std::function<void()>& f) {
    std::atomic<bool> done{false};
    std::thread t([&] {
        f();
        done = true;
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool prompt = done && !g.open;
    g.open = true;
    t.join();
    return prompt;
}

/**
 * @brief #3600: a handshake step's X25519 and verifier call run with the link's lock released,
 *        so a sender, an accessor or `revoke` that arrives during the step does not wait for it.
 *        A sender with no session counts `dropped_tx` and starts no second attempt; one during a
 *        rekey goes out on the current session; a `revoke` during the step makes it publish
 *        nothing and return its slot.
 */
void steps_run_unlocked() {
    std::printf("a handshake step runs with the link's lock released (#3600):\n");
    const key32_t a_pub = key(kDeviceA.x_public);
    const key32_t b_pub = key(kDeviceB.x_public);
    const std::vector<std::byte> frame = value_frame("mid");
    {
        mem_pair_t n;
        n.host_a.peer = b_pub;
        gate_t g;
        n.host_b.on_verify = [&g] { g.wait(); };
        n.a.dial();  // IKpsk2: B's first step asks its verifier about A
        std::thread rx([&n] { n.b.carrier().pump_one(); });
        check(g.reached(), "  (setup: B's step waits in its verifier)");
        const std::uint64_t dropped = n.b.drop_stats().dropped_tx;
        link_state_t state{};
        check(returns_while_held(g,
                                 [&] {
                                     n.b.send(std::span<const std::byte>(frame));
                                     state = n.b.state();
                                 }),
              "  a LISTEN send and an accessor do not wait for the responder's step");
        rx.join();
        check(state == link_state_t::LISTENING && n.b.drop_stats().dropped_tx == dropped + 1,
              "  ... the send, with no session, counts dropped_tx");
        n.settle();
        check(n.a.link_up() && n.b.link_up() && n.host_b.asks() == 1,
              "  the step then completes the link-up, the verifier asked once");
    }
    {
        mem_pair_t n;
        gate_t g;
        n.host_a.on_ephemeral = [&g] { g.wait(); };
        std::thread tx([&n] { n.a.dial(); });
        check(g.reached(), "  (setup: A's first step waits for its ephemeral key)");
        const std::uint64_t dropped = n.a.drop_stats().dropped_tx;
        link_state_t state{};
        check(returns_while_held(g,
                                 [&] {
                                     n.a.send(std::span<const std::byte>(frame));
                                     state = n.a.state();
                                 }),
              "  a DIAL send does not wait for its attempt's first step");
        tx.join();
        check(state == link_state_t::DIALING && n.a.drop_stats().dropped_tx == dropped + 1 &&
                  sent_by(n.wire, 0) == 1,
              "  ... it counts dropped_tx, the link is DIALING, and one attempt goes out, not two");
        n.settle();
        check(n.a.link_up() && n.b.link_up(), "  the attempt then completes");
    }
    {
        mem_pair_t n;
        bring_up(n);
        const std::size_t got = n.sink_b.frames.size();
        const std::size_t asks = n.host_b.asks();
        gate_t g;
        n.host_a.on_ephemeral = [&g] { g.wait(); };
        std::thread tx([&n] { n.a.rekey(); });
        check(g.reached(), "  (setup: A's rekey waits for its ephemeral key)");
        check(returns_while_held(g, [&] { n.a.send(std::span<const std::byte>(frame)); }),
              "  a send during a rekey's first step does not wait for it");
        tx.join();
        n.settle();
        check(n.sink_b.frames.size() == got + 1 && n.a.link_up() && n.b.link_up() &&
                  n.host_b.asks() == asks && n.b.count(counter_t::HANDSHAKE_FAILED) == 0,
              "  ... it goes out on the current session, and the rekey completes");
    }
    {
        // B's first step waits in its verifier while the application replaces the PSK.
        mem_pair_t n;
        n.host_a.peer = b_pub;
        gate_t g;
        n.host_b.on_verify = [&g] { g.wait(); };
        n.a.dial();
        std::thread rx([&n] { n.b.carrier().pump_one(); });
        check(g.reached(), "  (setup: B's step waits in its verifier)");
        bool replaced = false;
        check(returns_while_held(g, [&] { replaced = n.b.replace_psk("link-psk"); }),
              "  replace_psk does not wait for a step in flight");
        rx.join();
        check(replaced && sent_by(n.wire, 1) == 0 && !n.b.link_up() && n.host_b.asks() == 1,
              "  ... which publishes nothing: no second message and no session");
    }
    {
        // A's second step (it verifies B) waits in its verifier while its attempt deadline
        // passes.
        mem_pair_t n;
        (void)n.a.sweep(0, 0);  // the first sweep: deadlines count from now = 0
        gate_t g;
        n.host_a.on_verify = [&g] { g.wait(); };
        n.a.dial();
        n.b.carrier().pump();  // B's second message, queued for A
        std::thread rx([&n] { n.a.carrier().pump_one(); });
        check(g.reached(), "  (setup: A's step waits in its verifier)");
        const std::size_t sent = sent_by(n.wire, 0);
        check(returns_while_held(g, [&] { (void)n.a.sweep(kMemTiming.attempt + 1, 0); }),
              "  a sweep past the attempt deadline does not wait for a step in flight");
        rx.join();
        check(sent_by(n.wire, 0) == sent && !n.a.link_up() && n.a.state() == link_state_t::DORMANT,
              "  ... the attempt ends, and the step publishes nothing: no third message, no "
              "confirmation");
    }
    {
        // An IKpsk2 attempt whose handshake does not start: its backend fails the first hash.
        mem_pair_t n;
        n.host_a.peer = b_pub;
        g_hash_fails = 1;
        n.a.dial();
        g_hash_fails = 0;
        check(n.a.count(counter_t::HANDSHAKE_FAILED) == 1 && n.wire.log.empty() &&
                  n.a.state() == link_state_t::DORMANT,
              "  a handshake that does not start fails its step, counted, and returns its slot");
        n.a.dial();
        n.settle();
        check(sent_by(n.wire, 0) >= 1 && n.a.link_up(), "  ... and the link dials again");
    }
    {
        counting_source_t state_b;
        noise_config_t cb = mem_config();
        cb.memory.state = &state_b;
        mem_pair_t n(mem_config(), cb);
        n.host_a.peer = b_pub;
        gate_t g;
        n.host_b.on_verify = [&g] { g.wait(); };
        n.a.dial();
        std::thread rx([&n] { n.b.carrier().pump_one(); });
        check(g.reached(), "  (setup: B's step waits in its verifier)");
        const std::size_t cancelled = n.host_b.link_list().steps_cancelled();
        check(returns_while_held(g, [&] { n.host_b.link_list().revoke(a_pub); }),
              "  revoke does not wait for a step in flight");
        rx.join();
        check(n.host_b.link_list().steps_cancelled() == cancelled + 1,
              "  ... and the module counts the step it ended (steps_cancelled)");
        n.host_b.link_list().revoke(a_pub);
        check(n.host_b.link_list().steps_cancelled() == cancelled + 1,
              "  ... a revoke with no step in flight counts none");
        check(sent_by(n.wire, 1) == 0 && !n.b.remote_static() && !n.b.link_up() &&
                  state_b.live == mem_link_t::state_bytes(),
              "  ... which publishes nothing: no second message, no session, its slot returned");
    }
}

/** @brief A state source that, as each block comes back, looks in it for the PSK's bytes: a
 *         handshake slot keeps its own copy of the PSK, which must be wiped on every way out
 *         (#3600). Atomic: a block may come back on a step's thread. */
class psk_scan_source_t final : public tr::mem::block_source_t {
   public:
    psk_scan_source_t() : block_source_t("psk-scan") {}
    /** @brief Draw from the heap. */
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    /** @brief Look for the PSK in the block, then return it to the heap. */
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        const auto* const b = static_cast<const std::byte*>(p);
        const bool kept = std::search(b, b + bytes, kPsk.begin(), kPsk.end()) != b + bytes;
        ++released;
        holding += kept ? 1U : 0U;
        tr::mem::heap_source().release(p, bytes, align);
    }
    std::atomic<std::size_t> released{0}; /**< @brief Blocks returned. */
    std::atomic<std::size_t> holding{0};  /**< @brief Of them, blocks that still held the PSK. */
};

/**
 * @brief #3600: the handshake slot's copy of the PSK is all zero when the slot comes back, on
 *        every way a handshake ends: promoted, refused, and cancelled by a `revoke` while its
 *        step ran. After that `revoke`, no accessor answers the ended session's key or subject.
 */
void psk_copy_and_identity_after_the_handshake() {
    std::printf("a handshake slot's PSK copy is wiped on every way out (#3600):\n");
    const key32_t a_pub = key(kDeviceA.x_public);
    const key32_t b_pub = key(kDeviceB.x_public);
    psk_scan_source_t sa;
    psk_scan_source_t sb;
    const auto config = [](psk_scan_source_t& src) {
        noise_config_t c = mem_config();
        c.memory.state = &src;
        return c;
    };
    {
        mem_pair_t n(config(sa), config(sb));
        bring_up(n);  // an XXpsk3 first contact, promoted
        n.a.rekey();  // an IKpsk2 rekey, promoted
        n.settle();
        check(n.a.link_up() && sa.released == 2 && sb.released == 2,
              "  (setup: a first contact and a rekey, each slot returned at promotion)");
        check(sa.holding == 0 && sb.holding == 0, "  promoted: no returned slot holds the PSK");
    }
    {
        mem_pair_t n(config(sa), config(sb));
        n.host_b.refuse_all = true;
        n.a.dial();
        n.settle();
        check(n.b.count(counter_t::IDENTITY_REFUSED) == 1 && sb.holding == 0 && sa.holding == 0,
              "  refused by the verifier: no returned slot holds the PSK");
    }
    {
        // An IKpsk2 link-up from A, held in B's verifier, then revoked.
        mem_pair_t n(config(sa), config(sb));
        n.host_a.peer = b_pub;
        gate_t g;
        n.host_b.on_verify = [&g] { g.wait(); };
        n.a.dial();
        std::thread rx([&n] { n.b.carrier().pump_one(); });
        check(g.reached(), "  (setup: B's step waits in its verifier)");
        const std::size_t before = sb.released;
        check(returns_while_held(g, [&] { n.host_b.link_list().revoke(a_pub); }),
              "  (setup: revoked while the step runs)");
        rx.join();
        check(sb.released == before + 1 && sb.holding == 0,
              "  cancelled by a revoke: the slot comes back, and it holds no PSK");
    }
    {
        mem_pair_t n;
        bring_up(n);
        std::vector<std::string> seen;
        n.sink_b.then = [&](std::span<const std::byte>) { seen.push_back(subject_of(n.b)); };
        n.host_b.refuse(a_pub);
        n.host_b.link_list().revoke(a_pub);
        n.a.send(std::span<const std::byte>(value_frame("after")));
        n.b.carrier().pump();
        check(subject_of(n.b).empty() && !n.b.remote_static() && seen.empty(),
              "  after a revoke the subject reads none, the key none, and no frame carries "
              "either");
    }
}

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    first_contact_request_reply();
    abandoned_rekey_is_a_boundary();
    rekey_abandoned_at_its_deadline();
    subject_captured_with_the_frame();
    reentrant_delivery_keeps_the_outer_subject();
    first_contact_then_link_up();
    vectors_through_the_link();
    wrong_key_is_refused_silently();
    retransmit_on_now();
    attempt_deadline();
    deadlines_before_the_first_sweep();
    pending_expiry();
    refusals();
    late_handshake_repeat_is_stale();
    oversize_refused();
    rekey_under_traffic();
    session_deadlines();
    nonce_limits();
    responder_lost_the_session();
    generation_rule();
    key_slots_exhausted();
    link_state_edges();
    state_from_the_links_own_source();
    inert_link_reports_bind_failed();
    ctor_wires_the_base_egress();
    factory_refusal_names_the_key();
    verifier_refusals();
    changed_key_never_falls_back();
    revoke_cases();
    revoke_with_two_keys();
    steps_run_unlocked();
    psk_copy_and_identity_after_the_handshake();
    mark_across_a_responder_reboot();
    replaced_initiator_is_admitted();
    door_and_terminus_judge_the_same_subject();
    two_nodes_over_udp();
    wrong_key_over_udp();
    revoke_under_traffic_over_udp();
    config_created_over_udp();
    return tr::testing::summary("noise_link");
}
