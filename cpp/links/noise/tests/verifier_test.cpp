/**
 * @file
 * @brief The verifier-policy seam of a Noise link (RFC-0038 §6.6, §6.9, §6.10, #1994).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The policy here is a fake: a table from static key to subject, which records what it was
 * handed. The library ships the seam and no policy.
 *
 * The handshakes are real (XXpsk3 for a first contact, IKpsk2 when the host holds the peer's
 * key, #3336) between Appendix A's devices A and B, so each policy is asked with the static key
 * the handshake proved and the credential it carried.
 *
 * Cases:
 *  - a host without a policy does not compile: no default verifier and no open fallback
 *    (RFC-0038 §6.9 MUST); a node without a `subject_lookup` hook stays open;
 *  - the credential reaches the policy as the peer presented it, byte for byte and unread, on a
 *    first contact and on an IKpsk2 link-up;
 *  - at the graph's public interface, a READ over the link is judged under the subject the policy
 *    accepted: granted for the pinned subject, refused for another; an unknown key is refused,
 *    counted in `noise_identity_refused`, and answered with nothing;
 *  - a DIAL link whose policy refuses is held refused until the application releases it;
 *  - `revoke` ends the sessions of the revoked key on both sides, sends nothing, holds the DIAL
 *    side refused, touches a link of another key not at all, and skips a destroyed link;
 *  - `revoke` of a key verified but still waiting in the handshake slot discards the handshake,
 *    so the key never becomes the link's identity;
 *  - `revoke` against inbound traffic on another thread: nothing is decrypted after it returns
 *    (maintainer decision 2026-12-25, recorded on #3336).
 */

#include "libtracer/noise/verifier.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <expected>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

namespace noise = tr::net::noise;
using crypto_t = noise::default_crypto_t;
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

/** @brief A 32-byte key from 64 hex digits (test inputs only). */
constexpr key32_t key_hex(std::string_view s) {
    key32_t k{};
    const auto nib = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t i = 0; i < k.size(); ++i)
        k[i] = static_cast<std::byte>((nib(s[2 * i]) << 4) | nib(s[2 * i + 1]));
    return k;
}

/** @brief A 32-byte key whose byte i is `base + i` (Appendix A's seeds). */
constexpr key32_t ramp(int base) {
    key32_t k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::byte>(base + int(i));
    return k;
}

/** @brief Device A's and B's ed25519 public keys (Appendix A, `ed25519-to-x25519`). */
constexpr std::array<key32_t, 2> kEd = {
    key_hex("174553b456dddfc6908ecab1c101fe6ab21e2baa0617795b7d43a63482993fd5"),
    key_hex("cd14b37f956e953194ff7fb73b3d81dcc561d61a7538094b7c3e1a643ee5f3aa")};

/** @brief The static keys of the cases, in X25519 form: A's, B's, and one nobody holds. */
constexpr key32_t kKeyA =
    key_hex("e240f142b821efa128c8a1b1ee98c5c2d0d6186429edeedd3cccde89f7bf754a");
/** @brief See @ref kKeyA. */
constexpr key32_t kKeyB =
    key_hex("3de70cb2b9bb0bda3873d13e8a7cf4ea870dabeb296caa1dfce0a5f411c8d234");
/** @brief See @ref kKeyA. */
constexpr key32_t kKeyOther = ramp(0xC0);

/** @brief A VALUE TLV over @p payload: one complete Tracer frame. */
std::vector<std::byte> value_frame(std::string_view payload) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::as_bytes(std::span(payload)));
    return out;
}

/**
 * @brief A link host with no policy: a PSK, a node key, a peer key, a deterministic ephemeral
 *        source and a counter. The generator is NOT a random source; an application injects a
 *        cryptographic one.
 */
struct plain_host_t {
    std::uint64_t state = 0x9E3779B97F4A7C15; /**< @brief The test generator's state. */
    std::uint64_t counter = 0;                /**< @brief The last counter handed out. */
    noise::node_key_t<crypto_t> key{};        /**< @brief This node's static key. */
    std::optional<key32_t> peer{};            /**< @brief The peer key for IKpsk2, if held. */

    /** @brief Device @p which (0 = A, 1 = B) of Appendix A. */
    explicit plain_host_t(int which = 0) {
        (void)crypto_t::init();
        (void)key.install_ed25519(ramp(which == 0 ? 0x60 : 0x80), kEd[std::size_t(which)]);
    }
    /** @brief The node's static key. */
    const noise::node_key_t<crypto_t>& node_key() const { return key; }
    /** @brief The peer's static key when the application holds it: then IKpsk2. */
    bool peer_key(std::uint64_t, key32_t& out) const {
        if (peer) out = *peer;
        return peer.has_value();
    }

    /** @brief The key store: one PSK, named `link-psk`, and its MAC key, at a stable address. */
    const noise::psk_t* psk(std::string_view ref) {
        noise::key32_t k{};
        for (std::size_t i = 0; i < k.size(); ++i) k[i] = std::byte(i);
        const bool ok = ref == "link-psk" && psk_store.set<crypto_t>(k);
        noise::wipe(k);
        return ok ? &psk_store : nullptr;
    }
    noise::psk_t psk_store{}; /**< @brief The key store's one entry. */
    /** @brief The ephemeral source. */
    bool ephemeral(key32_t& out) {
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
    std::uint64_t next_counter() { return ++counter; }
    /** @brief The deadlines of every case: retry 10 to 40, attempt 1000, pending 500. */
    [[nodiscard]] const noise::timing_t& timing() const {
        static constexpr noise::timing_t kTiming{
            .retry = 10, .retry_cap = 40, .attempt = 1000, .pending_expiry = 500};
        return kTiming;
    }
};

/** @brief A link host with identity: the fake policy (a key-to-subject table that records what
 *         it was handed) and the link list its links join. */
struct fake_host_t : plain_host_t {
    using plain_host_t::plain_host_t;
    std::vector<std::pair<key32_t, std::string>> table{}; /**< @brief The accepted keys. */
    noise::link_list_t links{};                           /**< @brief The links of this host. */
    int asked = 0;                                        /**< @brief `verify` calls. */
    const std::byte* seen_at = nullptr; /**< @brief The last credential's address. */
    std::vector<std::byte> seen{};      /**< @brief The last credential's bytes. */

    /** @brief The seam: the table's subject for @p key, or a refusal. */
    std::optional<noise::subject_t> verify(const noise::static_key_t& key,
                                           std::span<const std::byte> credential) {
        ++asked;
        seen_at = credential.data();
        seen.assign(credential.begin(), credential.end());
        for (const auto& [k, s] : table)
            if (k == key) return noise::subject_t::of(s);
        return std::nullopt;
    }
    /** @brief The list this host's links join. */
    noise::link_list_t& link_list() { return links; }
};

/** @brief A host with a policy but no link list: `revoke` could not reach its links. */
struct no_list_host_t : plain_host_t {
    /** @brief A policy that accepts everyone. */
    std::optional<noise::subject_t> verify(const noise::static_key_t&, std::span<const std::byte>) {
        return noise::subject_t::of("anyone");
    }
};

// No default policy and no open fallback (RFC-0038 §6.9: a link configured for this binding MUST
// have a policy): a host without `verify`, or without the list `revoke` walks, builds no link.
static_assert(!noise::link_host<plain_host_t, crypto_t>,
              "a host without a verifier policy must not build a Noise link");
static_assert(!noise::link_host<no_list_host_t, crypto_t>,
              "a host without a link list must not build a Noise link");
static_assert(noise::link_host<fake_host_t, crypto_t>);
static_assert(!noise::identity_host<plain_host_t> && noise::identity_host<fake_host_t>);
static_assert(noise::subject_t::of("").has_value() == false &&
                  noise::subject_t::of(std::string_view("0123456789abcdef0123456789abcdefX"))
                          .has_value() == false &&
                  noise::subject_t::of("alice")->view() == "alice",
              "a subject token is 1 to 32 bytes");

/** @brief The addresses of the in-memory wire's two ends. */
constexpr std::uint64_t kAddrA = 0xA;
/** @brief See @ref kAddrA. */
constexpr std::uint64_t kAddrB = 0xB;

/** @brief The in-memory wire: every datagram sent, and what is queued for each end. */
struct mem_wire_t {
    std::mutex mu;        /**< @brief Guards the queues and the count, for the threaded case. */
    std::size_t sent = 0; /**< @brief Sent. */
    std::array<std::deque<std::pair<std::uint64_t, std::vector<std::byte>>>, 2>
        inbox; /**< @brief Queued. */
};

/** @brief An in-memory datagram carrier: a send is queued for the other end, and the test pumps
 *         each queue, so the order is exact. */
class mem_carrier_t final : public tr::net::transport_t {
   public:
    /** @brief Side @p side (0 = A, 1 = B) of @p wire. */
    mem_carrier_t(mem_wire_t& wire, int side) : wire_(wire), side_(side) {}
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
    /** @brief Queue one datagram for the other end. */
    void send_to(std::uint64_t, std::span<const std::span<const std::byte>> iov) {
        std::vector<std::byte> d;
        for (const auto s : iov) d.insert(d.end(), s.begin(), s.end());
        const std::lock_guard lock(wire_.mu);
        ++wire_.sent;
        wire_.inbox[std::size_t(1 - side_)].emplace_back(side_ == 0 ? kAddrA : kAddrB,
                                                         std::move(d));
    }
    /** @brief Always up. */
    [[nodiscard]] bool ok() const noexcept { return true; }
    /** @brief The datagram bound. */
    [[nodiscard]] std::size_t effective_max_frame() const noexcept { return 65535; }
    /** @brief The in-flight datagram's source. */
    [[nodiscard]] std::uint64_t inbound_source() const noexcept { return source_; }
    /** @brief The other end. */
    [[nodiscard]] std::uint64_t peer_address() const noexcept {
        return side_ == 0 ? kAddrB : kAddrA;
    }
    /** @brief Deliver every datagram queued for this end; returns how many. */
    std::size_t pump() {
        std::size_t n = 0;
        while (pump_one()) ++n;
        return n;
    }
    /** @brief Deliver the next datagram queued for this end, if any; the queue's lock is not
     *         held while the link handles it. */
    bool pump_one() {
        std::pair<std::uint64_t, std::vector<std::byte>> d;
        {
            const std::lock_guard lock(wire_.mu);
            auto& q = wire_.inbox[std::size_t(side_)];
            if (q.empty()) return false;
            d = std::move(q.front());
            q.pop_front();
        }
        source_ = d.first;
        // Owning, as a real carrier's receive segment is: the link decrypts in place in it.
        tr::view::segment_ptr_t seg = tr::view::heap_alloc(d.second.size());
        if (!d.second.empty()) std::memcpy(seg->bytes.data(), d.second.data(), d.second.size());
        rx_.deliver(tr::view::view_t::over(std::move(seg)));
        return true;
    }

   private:
    mem_wire_t& wire_;
    int side_;
    std::uint64_t source_ = 0;
};

/** @brief A Noise link of host @p H over the in-memory wire. */
template <class H>
using mem_link_t = tr::net::noise_link_t<noise::default_crypto_t, H, mem_carrier_t>;

/** @brief The config of every case; the deadlines are the host's. */
noise_config_t mem_config() { return noise_config_t{.psk_ref = "link-psk"}; }

/** @brief Two Noise links of host @p H over one in-memory wire, A dialing B. */
template <class H>
struct mem_pair_t {
    mem_wire_t wire;
    H host_a{0};
    H host_b{1};
    mem_link_t<H> a{conn_role_t::DIAL, host_a, mem_config(), wire, 0};
    mem_link_t<H> b{conn_role_t::LISTEN, host_b, mem_config(), wire, 1};

    /** @brief Deliver everything queued, both ways, until the wire is quiet. */
    void settle() {
        while (b.carrier().pump() + a.carrier().pump() != 0) {
        }
    }
    /** @brief The handshake, each side's policy asked where the key is proven, then one frame
     *         each way: both links hold the acknowledged session. @p cred_a and @p cred_b are the
     *         credentials A and B present; they must outlive the call. */
    void bring_up(std::span<const std::byte> cred_a = {}, std::span<const std::byte> cred_b = {}) {
        (void)host_a.key.set_credential(cred_a);
        (void)host_b.key.set_credential(cred_b);
        a.set_receiver(&ignore, nullptr);
        b.set_receiver(&echo, &b);
        a.dial();
        settle();
        a.send(std::span<const std::byte>(value_frame("ping")));
        settle();
        b.set_receiver(&ignore, nullptr);
    }
    /** @brief A receiver that drops what it gets. */
    static void ignore(void*, std::span<const std::byte>) {}
    /** @brief A receiver that sends each frame back on its link. */
    static void echo(void* link, std::span<const std::byte> f) {
        static_cast<mem_link_t<H>*>(link)->send(f);
    }
};

/** @brief The subject @p l answers for its one peer, as the terminus asks it. */
std::string peer_subject_of(const tr::net::transport_t& l) {
    std::array<char, tr::net::kPeerNameChars> scratch{};
    return std::string(l.peer_subject(l.inbound_peer(), scratch));
}

/** @brief The link-state notifier as a counter of downs. */
void count_down(void* ctx, bool up) {
    if (!up) ++*static_cast<int*>(ctx);
}

/** @brief The u64 value of @p noun in a decoded `:stats` block, or ~0 when it is absent. */
std::uint64_t stat(const tr::wire::tlv_t& block, std::string_view noun) {
    for (std::size_t i = 0; i + 1 < block.children.size(); i += 2) {
        if (tr::detail::as_string_view(block.children[i].payload) != noun) continue;
        if (block.children[i + 1].payload.size() != 8) break;
        return tr::detail::load_le<std::uint64_t>(block.children[i + 1].payload);
    }
    return ~std::uint64_t{0};
}

/** @brief A noun of `<path>:stats.link.<child>` on @p g; ~0 when absent or unreadable. */
std::uint64_t link_stat(graph_t& g, const char* path, std::string_view noun) {
    const auto p = path_t::parse(path);
    const auto v = p ? g.find(p->key()) : std::nullopt;
    if (!v) return ~std::uint64_t{0};
    const auto r = g.read(*v, p->field(), {});
    if (!r) return ~std::uint64_t{0};
    const tr::view::view_t flat = (*r)->flatten();
    const std::vector<std::byte> bytes(flat.bytes().begin(), flat.bytes().end());
    const auto decoded = tr::wire::decode(bytes);
    return decoded ? stat(*decoded, noun) : ~std::uint64_t{0};
}

/** @brief No policy is no access control: a node without a `subject_lookup` hook is open,
 *         and that is not trust on first use (the library ships no policy). */
void no_hook_is_open() {
    std::printf("a node without a subject_lookup hook is open:\n");
    graph_t g;
    check(!g.acl_enforced(), "  acl_enforced() is false: not TOFU, no access control at all");
}

/** @brief The credential reaches the policy as the peer presented it: same bytes, unread. */
void credential_passes_through_unread() {
    std::printf("the credential reaches the policy unread:\n");
    std::vector<std::byte> cred(200);
    for (std::size_t i = 0; i < cred.size(); ++i) cred[i] = std::byte(255 - i % 256);
    {
        mem_pair_t<fake_host_t> n;  // no peer key: an XXpsk3 first contact
        n.host_b.table = {{kKeyA, "alice"}};
        n.host_a.table = {{kKeyB, "bob"}};
        n.bring_up(cred, {});
        check(n.a.state() == link_state_t::UP, "  first contact: the pair comes up");
        check(n.host_b.asked == 1 && n.host_a.asked == 1, "  each side asks its policy once");
        check(n.host_b.seen == cred && n.host_b.seen_at != cred.data(),
              "  the responder's policy gets the bytes A presented, decrypted where they arrived");
        check(n.host_a.seen.empty(), "  B presented none: an empty span");
        check(n.b.remote_static() == kKeyA && n.a.remote_static() == kKeyB,
              "  each link holds the key its policy accepted (the subject is answered for the "
              "frames it delivers: subject_reaches_the_acl)");
        check(n.a.inbound_peer() == tr::net::kSolePeerHandle, "  ... for its one peer");
        check(n.a.remote_static() == kKeyB && n.b.remote_static() == kKeyA,
              "  each link holds the other's static key");
    }
    {
        mem_pair_t<fake_host_t> n;  // A holds B's key: an IKpsk2 link-up
        n.host_a.peer = kKeyB;
        n.host_b.table = {{kKeyA, "alice"}};
        n.host_a.table = {{kKeyB, "bob"}};
        n.bring_up(cred, cred);
        check(n.a.state() == link_state_t::UP && n.host_b.seen == cred && n.host_a.seen.empty(),
              "  IKpsk2: A's credential reaches B; B's second message carries none");
    }
}

/** @brief An unknown key is refused by the responder's policy: counted, answered by nothing. */
void unknown_key_is_refused() {
    std::printf("an unknown key is refused and answered by nothing:\n");
    graph_t g;
    tr::net::fwd_router_t router(g);
    (void)g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    // The links after the router, so they are destroyed first.
    mem_pair_t<fake_host_t> n;
    n.host_a.peer = kKeyB;  // IKpsk2: the responder proves A's key on the first message
    n.host_a.table = {{kKeyB, "bob"}};
    (void)router.attach_link("a", n.b);
    n.a.dial();
    n.b.carrier().pump();
    check(n.host_b.asked == 1 && n.b.count(counter_t::IDENTITY_REFUSED) == 1 &&
              link_stat(g, "/sensor/temp:stats.link.a", "noise_identity_refused") == 1,
          "  refused, counted in :stats.link.a noise_identity_refused");
    check(n.wire.sent == 1 && n.a.carrier().pump() == 0,
          "  nothing sent back: the first message is the only datagram");
    check(peer_subject_of(n.b).empty() && !n.b.held_refused(),
          "  a LISTEN link keeps nothing from it and is never held");
}

/** @brief What the subject hook of B saw. */
struct callers_t {
    std::vector<std::string> seen; /**< @brief Every caller context judged. */

    /** @brief Whether it judged something, and only @p subject. */
    [[nodiscard]] bool only(std::string_view subject) const {
        if (seen.empty()) return false;
        for (const std::string& s : seen)
            if (s != subject) return false;
        return true;
    }
};

/** @brief The subject hook: records the caller, which is the subject token. */
std::expected<void, tr::wire::err_t> record_caller(void* ctx, std::string_view caller,
                                                   tr::mem::bytes_t& out, std::uint64_t& now) {
    static_cast<callers_t*>(ctx)->seen.emplace_back(caller);
    return tr::testing::caller_is_subject_into(nullptr, caller, out, now);
}

/** @brief A reply's record. */
struct got_t {
    int calls = 0;                /**< @brief Replies seen. */
    std::vector<std::byte> bytes; /**< @brief The last reply. */
};

/** @brief The reply sink. */
void on_got(void* ctx, const tr::view::rope_t& reply) {
    auto* g = static_cast<got_t*>(ctx);
    const tr::view::view_t m = reply.materialize();
    g->bytes.assign(m.bytes().begin(), m.bytes().end());
    ++g->calls;
}

/**
 * @brief Node A reads `/sensor/temp` on node B over a Noise link, B's policy mapping A's key to
 *        @p subject, and B's ACL granting READ to `alice` only.
 * @return Whether the reply carried B's value; @p callers is what B's subject hook judged.
 */
bool read_as(std::string_view subject, callers_t& callers) {
    graph_t ga;
    graph_t gb;
    tr::net::fwd_router_t ra(ga);
    tr::net::fwd_router_t rb(gb);
    gb.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {record_caller, &callers});
    const auto temp = gb.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    (void)gb.write(temp, tr::testing::make_value(value_frame("21.5")));
    const std::vector<tr::graph::ace_t> grant{
        tr::graph::ace_t{.type = tr::graph::ace_type_t::ALLOW,
                         .flags = 0,
                         .subject = tr::graph::subject_of("alice"),
                         .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::READ),
                         .expires_ns = 0}};
    (void)gb.write(path_t("/sensor/temp:acl"),
                   tr::testing::make_value(tr::graph::encode_acl(grant)));
    // The links after the routers, so they are destroyed first.
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, std::string(subject)}};
    n.host_a.table = {{kKeyB, "b"}};
    n.bring_up();
    (void)ra.attach_link("b", n.a);
    (void)rb.attach_link("a", n.b);

    got_t got;
    tr::net::fwd_router_t::origin_t slot{&on_got, &got};
    (void)ra.originate(slot, fwd_op_t::READ, path_t("/b/sensor/temp"));
    n.settle();
    const auto want = value_frame("21.5");
    const auto decoded = tr::wire::decode(got.bytes);
    const bool value = got.calls == 1 && decoded && decoded->children.size() >= 5 &&
                       decoded->children[4].payload.size() == 4 &&
                       std::memcmp(decoded->children[4].payload.data(), want.data() + 4, 4) == 0;

    return value;
}

/** @brief At the graph's public interface, a READ is judged under the accepted subject. */
void subject_reaches_the_acl() {
    std::printf("the accepted subject is what the terminus judges:\n");
    callers_t alice;
    check(read_as("alice", alice), "  the pinned key's subject is granted: the value comes back");
    check(alice.only("alice"), "  ... and subject_lookup judged exactly that subject");
    callers_t mallory;
    check(!read_as("mallory", mallory), "  another subject is refused by the ACL");
    check(mallory.only("mallory"), "  ... judged as itself, not as the link's name");
}

/** @brief A DIAL link whose policy refuses is held refused until it is released. */
void refused_dial_is_held() {
    std::printf("a refused DIAL link is held refused until released:\n");
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, "alice"}};
    n.a.dial();
    n.b.carrier().pump();  // the first message; B answers with its key and credential
    n.a.carrier().pump();  // the second message; A's policy refuses B's key
    check(n.host_a.asked == 1, "  the initiator's policy is asked once, and refuses");
    check(n.a.held_refused() && n.a.state() == link_state_t::DORMANT && !n.a.link_up(),
          "  ... the attempt ends: held refused, dormant, no session");
    check(n.a.count(counter_t::IDENTITY_REFUSED) == 1, "  ... counted");
    const std::size_t sent = n.wire.sent;
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.a.dial();
    (void)n.a.sweep(10'000, 0);
    check(n.wire.sent == sent && n.b.carrier().pump() == 0,
          "  no third message, and no attempt for a send, a demand or a deadline");
    n.a.release_refused();
    check(!n.a.held_refused() && n.wire.sent == sent, "  released: nothing starts by itself");
    n.a.dial();
    check(n.wire.sent == sent + 1, "  ... the next demand dials");
}

/** @brief `revoke` ends the revoked key's sessions on both sides and nothing else. */
void revoke_ends_the_sessions() {
    std::printf("revoke ends every session of the key, and only those:\n");
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, "alice"}};
    n.host_a.table = {{kKeyB, "bob"}};
    n.bring_up();
    int downs_a = 0;
    int downs_b = 0;
    (void)n.a.set_link_state_notifier(&count_down, &downs_a);
    (void)n.b.set_link_state_notifier(&count_down, &downs_b);
    check(n.a.state() == link_state_t::UP, "  the pair is up");

    n.host_a.links.revoke(kKeyOther);
    check(n.a.state() == link_state_t::UP && downs_a == 0 && n.a.remote_static() == kKeyB,
          "  a key no link holds changes nothing");

    const std::size_t sent = n.wire.sent;
    n.host_a.links.revoke(kKeyB);
    check(!n.a.link_up() && n.a.state() == link_state_t::DORMANT && n.a.held_refused(),
          "  the DIAL side: sessions gone, dormant, held refused");
    check(downs_a == 1 && peer_subject_of(n.a).empty(),
          "  ... its link-down fired, no subject left");
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    check(n.wire.sent == sent, "  ... nothing is sent to the peer, and it does not re-dial");

    n.host_b.links.revoke(kKeyA);
    check(!n.b.link_up() && n.b.state() == link_state_t::LISTENING && !n.b.held_refused(),
          "  the LISTEN side: sessions gone, still listening, never held");
    check(downs_b == 1 && peer_subject_of(n.b).empty(),
          "  ... its link-down fired, no subject left");

    {
        mem_wire_t wire;
        mem_link_t<fake_host_t> gone(conn_role_t::DIAL, n.host_a, mem_config(), wire, 0);
    }
    n.host_a.links.revoke(kKeyB);
    check(n.a.held_refused(), "  a destroyed link left the list: the walk skips it");
}

/**
 * @brief `revoke` of a key verified but not yet promoted (RFC-0038 §6.10 step 4): B has read A's
 *        third message and verified A, and waits for the confirmation; revoking A then discards
 *        the handshake, so A never becomes B's identity, and the confirmation finds no session.
 */
void revoke_before_confirmation() {
    std::printf("revoke of a verified key still in the handshake slot:\n");
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, "alice"}};
    n.host_a.table = {{kKeyB, "bob"}};
    n.a.dial();
    n.b.carrier().pump();      // msg1 -> B answers msg2
    n.a.carrier().pump();      // msg2 -> A verifies B, sends msg3 and its confirmation
    n.b.carrier().pump_one();  // msg3 only: B verifies A and holds the pending session
    check(n.host_b.asked == 1, "  B verified A from the third message");
    n.host_b.links.revoke(kKeyA);
    n.b.carrier().pump();  // the confirmation
    check(!n.b.remote_static() && peer_subject_of(n.b).empty() && !n.b.link_up(),
          "  A never becomes B's identity: no session, no key, no subject");
    check(n.b.count(counter_t::STALE) >= 1, "  the confirmation finds no session: stale");
}

/** @brief A receiver that counts the frames it gets, in an atomic. */
void count_frame(void* ctx, std::span<const std::byte>) {
    static_cast<std::atomic<std::size_t>*>(ctx)->fetch_add(1);
}

/**
 * @brief `revoke` against inbound traffic on another thread: once it returns, no frame of the
 *        revoked key is decrypted (maintainer decision 2026-12-25, recorded on #3336). A frame
 *        decrypted before it may still be delivered: no lock is held across delivery. Run under
 *        TSan in CI.
 */
void revoke_against_traffic() {
    std::printf("revoke against inbound traffic on another thread:\n");
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, "alice"}};
    n.host_a.table = {{kKeyB, "bob"}};
    n.bring_up();
    std::atomic<std::size_t> delivered{0};
    n.b.set_receiver(&count_frame, &delivered);
    constexpr std::size_t kFrames = 400;
    const auto frame = value_frame("tick");
    for (std::size_t i = 0; i < kFrames; ++i) n.a.send(std::span<const std::byte>(frame));
    std::atomic<bool> go{false};
    std::thread rx([&] {
        while (!go.load()) std::this_thread::yield();
        while (n.b.carrier().pump_one()) {
        }
    });
    go.store(true);
    while (delivered.load() < kFrames / 4) std::this_thread::yield();
    n.host_b.links.revoke(kKeyA);
    const std::size_t at_return = delivered.load();
    rx.join();
    const std::size_t after = delivered.load();
    std::printf("  %zu of %zu frames delivered before revoke returned, %zu after\n", at_return,
                kFrames, after - at_return);
    check(after <= at_return + 1,
          "  at most the one frame already decrypted is delivered after revoke returns");
    check(n.b.count(counter_t::STALE) + after == kFrames,
          "  every later frame finds no session (stale) and is never decrypted");
}

}  // namespace

int main() {
    no_hook_is_open();
    credential_passes_through_unread();
    unknown_key_is_refused();
    subject_reaches_the_acl();
    refused_dial_is_held();
    revoke_ends_the_sessions();
    revoke_before_confirmation();
    revoke_against_traffic();
    return tr::testing::summary("noise_verifier");
}
