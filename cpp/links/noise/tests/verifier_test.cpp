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
 * The NNpsk0 handshake proves no static key, so these cases call the link's hand-off point
 * (`verified`) through the test door, at the step where an identity pattern proves the key
 * (#3336 calls it there). Everything after that point is the link's and the graph's own: the
 * subject at the terminus and the ACL, the refusal counter, the held-refused bit, and `revoke`.
 *
 * Cases:
 *  - a host without identity builds today's link: no subject, never held, ten `:stats` nouns,
 *    and a node without a `subject_lookup` hook stays open;
 *  - the credential reaches the policy as the link was handed it, byte for byte and unread, and
 *    each frame is delivered under the subject its link's policy accepted;
 *  - the subject is captured with the decrypted frame: a revoke between decryption and the
 *    terminus leaves that frame judged under the subject it arrived with;
 *  - a link of an identity host delivers no frame without a subject;
 *  - at the graph's public interface, a READ over the link is judged under the subject the policy
 *    accepted: granted for the pinned subject, refused for another, and a changed key is refused
 *    and counted in `noise_identity_refused`;
 *  - a DIAL link whose policy refuses is held refused until the application releases it;
 *  - `revoke` ends the sessions of the revoked key on both sides, sends nothing, holds the DIAL
 *    side refused, and touches a link of another key not at all; a link joins its host's list
 *    when it is built and leaves it when it is destroyed.
 */

#include "libtracer/noise/verifier.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

/** @brief The hand-off point is private: a test calls it under the link's lock, as #3336 does. */
namespace tr::net {
struct noise_link_test_door_t {
    /** @brief Ask @p l's policy about @p key and @p credential, under the link's lock. */
    template <class L>
    static bool verified(L& l, const noise::static_key_t& key,
                         std::span<const std::byte> credential) {
        const std::lock_guard lock(l.mu_);
        return l.verified(key, credential);
    }
};
}  // namespace tr::net

namespace {

namespace noise = tr::net::noise;
using door = tr::net::noise_link_test_door_t;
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

/** @brief A key whose 32 bytes are all @p b. */
constexpr key32_t key_of(std::uint8_t b) {
    key32_t k{};
    for (std::byte& x : k) x = std::byte{b};
    return k;
}

/** @brief The static keys of the cases: A's, B's, and one nobody pinned. */
constexpr key32_t kKeyA = key_of(0xA1);
/** @brief See @ref kKeyA. */
constexpr key32_t kKeyB = key_of(0xB2);
/** @brief See @ref kKeyA. */
constexpr key32_t kKeyOther = key_of(0xC3);

/** @brief A VALUE TLV over @p payload: one complete Tracer frame. */
std::vector<std::byte> value_frame(std::string_view payload) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::as_bytes(std::span(payload)));
    return out;
}

/** @brief A link host with no identity: a PSK, a deterministic ephemeral source, a counter.
 *         The generator is NOT a random source; an application injects a cryptographic one. */
struct plain_host_t {
    std::uint64_t state = 0x9E3779B97F4A7C15; /**< @brief The test generator's state. */
    std::uint64_t counter = 0;                /**< @brief The last counter handed out. */

    /** @brief The key store: one PSK, `00 01 … 1f`, named `link-psk`. */
    bool resolve_psk(std::string_view ref, key32_t& out) {
        for (std::size_t i = 0; i < out.size(); ++i) out[i] = std::byte(i);
        return ref == "link-psk";
    }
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
};

/** @brief A link host with identity: the fake policy (a key-to-subject table that records what
 *         it was handed) and the link list its links join. */
struct fake_host_t : plain_host_t {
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
        auto& q = wire_.inbox[std::size_t(side_)];
        while (!q.empty()) {
            auto [from, bytes] = std::move(q.front());
            q.pop_front();
            source_ = from;
            rx_.deliver_borrowed(std::span<std::byte>(bytes));
            ++n;
        }
        return n;
    }

   private:
    mem_wire_t& wire_;
    int side_;
    std::uint64_t source_ = 0;
};

/** @brief A Noise link of host @p H over the in-memory wire. */
template <class H>
using mem_link_t = tr::net::noise_link_t<noise::default_crypto_t, H, mem_carrier_t>;

/** @brief The config of every case: retry 10, attempt 1000, pending 500. */
noise_config_t mem_config() {
    return noise_config_t{.psk_ref = "link-psk",
                          .retry = 10,
                          .retry_cap = 40,
                          .attempt = 1000,
                          .pending_expiry = 500};
}

/** @brief Two Noise links of host @p H over one in-memory wire, A dialing B. */
template <class H>
struct mem_pair_t {
    mem_wire_t wire;
    H host_a;
    H host_b;
    mem_link_t<H> a{conn_role_t::DIAL, host_a, mem_config(), wire, 0};
    mem_link_t<H> b{conn_role_t::LISTEN, host_b, mem_config(), wire, 1};

    /** @brief Deliver everything queued, both ways, until the wire is quiet. */
    void settle() {
        while (b.carrier().pump() + a.carrier().pump() != 0) {
        }
    }
    /** @brief The handshake's two messages, each side's policy asked where the key is proven,
     *         then one frame each way: both links hold the acknowledged session. */
    void bring_up(std::span<const std::byte> cred_a = {}, std::span<const std::byte> cred_b = {}) {
        a.set_receiver(&ignore, nullptr);
        b.set_receiver(&echo, &b);
        a.dial();
        b.carrier().pump();  // the first message; an IK responder proves the key here
        if constexpr (noise::identity_host<H>) (void)door::verified(b, kKeyA, cred_a);
        a.carrier().pump();  // the second message; the initiator proves the key here
        if constexpr (noise::identity_host<H>) (void)door::verified(a, kKeyB, cred_b);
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

/** @brief What a receiver saw of its link's subject, asked as the terminus asks it, while each
 *         frame was delivered. */
struct seen_t {
    const tr::net::transport_t* link = nullptr; /**< @brief The delivering link. */
    std::vector<std::string> subjects{};        /**< @brief One per frame delivered. */
    std::function<void()> first{};              /**< @brief Run in the callback, before asking. */

    /** @brief The receiver body. */
    static void on_frame(void* ctx, std::span<const std::byte>) {
        auto* const self = static_cast<seen_t*>(ctx);
        if (self->first) self->first();
        self->subjects.push_back(peer_subject_of(*self->link));
    }
};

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

/** @brief A host without identity builds the link as it was before the seam. */
void no_verifier_is_todays_link() {
    std::printf("a host without identity builds today's link:\n");
    mem_pair_t<plain_host_t> n;
    n.bring_up();
    check(n.a.state() == link_state_t::UP && n.b.link_up(), "  the pair comes up");
    check(!n.a.inbound_peer().valid() && !n.b.inbound_peer().valid(),
          "  no per-peer handle, so the terminus keeps the link's own name");
    check(peer_subject_of(n.a).empty() && peer_subject_of(n.b).empty(), "  no subject");
    check(!n.a.held_refused() && !n.b.held_refused(), "  never held refused");

    graph_t g;
    check(!g.acl_enforced(), "  a node without a subject_lookup hook is open: not TOFU");
    tr::net::fwd_router_t router(g);
    (void)g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    mem_wire_t wire;
    plain_host_t host;
    mem_link_t<plain_host_t> l(conn_role_t::LISTEN, host, mem_config(), wire, 1);
    (void)router.attach_link("a", l);
    check(link_stat(g, "/sensor/temp:stats.link.a", "noise_oversize") == 0 &&
              link_stat(g, "/sensor/temp:stats.link.a", "noise_identity_refused") ==
                  ~std::uint64_t{0},
          "  ten noise_* nouns: no noise_identity_refused");
    std::printf("  per-link bytes: %zu without identity, %zu with (+%zu: identity %zu, hook %zu)\n",
                sizeof(mem_link_t<plain_host_t>), sizeof(mem_link_t<fake_host_t>),
                sizeof(mem_link_t<fake_host_t>) - sizeof(mem_link_t<plain_host_t>),
                sizeof(noise::identity_t), sizeof(noise::revocable_link_t));
}

/** @brief The credential reaches the policy as the link was handed it: same bytes, unread. */
void credential_passes_through_unread() {
    std::printf("the credential reaches the policy unread:\n");
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, "alice"}};
    n.host_a.table = {{kKeyB, "bob"}};
    std::vector<std::byte> cred(300);
    for (std::size_t i = 0; i < cred.size(); ++i) cred[i] = std::byte(255 - i % 256);
    n.bring_up(cred, {});
    check(n.host_b.asked == 1 && n.host_a.asked == 1, "  each side asks its policy once");
    check(n.host_b.seen_at == cred.data() && n.host_b.seen == cred,
          "  the responder's policy gets the very bytes, unread and uncopied");
    check(n.host_a.seen.empty(), "  no credential: an empty span");
    seen_t at_a{.link = &n.a};
    seen_t at_b{.link = &n.b};
    n.a.set_receiver(&seen_t::on_frame, &at_a);
    n.b.set_receiver(&seen_t::on_frame, &at_b);
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.b.send(std::span<const std::byte>(value_frame("pong")));
    n.settle();
    check(at_b.subjects == std::vector<std::string>{"alice"} &&
              at_a.subjects == std::vector<std::string>{"bob"},
          "  each frame is delivered under the subject its link's policy accepted");
    check(n.a.inbound_peer() == tr::net::kSolePeerHandle, "  ... for the link's one peer");
    check(peer_subject_of(n.a).empty(), "  outside a delivery the link answers no subject");
}

/** @brief The subject is captured with the decrypted frame: a revoke that lands between the
 *         decryption and the terminus leaves that frame judged under the subject it arrived
 *         with, and no later frame of the key is delivered. */
void subject_is_captured_with_the_frame() {
    std::printf("a frame is judged under the subject it arrived with:\n");
    mem_pair_t<fake_host_t> n;
    n.host_b.table = {{kKeyA, "alice"}};
    n.host_a.table = {{kKeyB, "bob"}};
    n.bring_up();
    seen_t at_b{.link = &n.b, .first = [&n] { n.host_b.links.revoke(kKeyA); }};
    n.b.set_receiver(&seen_t::on_frame, &at_b);
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.b.carrier().pump();
    check(at_b.subjects == std::vector<std::string>{"alice"},
          "  revoked after decryption: the frame still carries alice to the terminus");
    check(!n.b.link_up(), "  ... and the revoke took effect");
    const std::uint64_t stale = n.b.count(counter_t::STALE);
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.b.carrier().pump();
    check(at_b.subjects.size() == 1 && n.b.count(counter_t::STALE) == stale + 1,
          "  the next frame of the revoked key is not decrypted, counted in noise_stale");
}

/** @brief A link of an identity host delivers no frame without a subject. */
void no_subject_no_delivery() {
    std::printf("a link of an identity host delivers no frame without a subject:\n");
    mem_pair_t<fake_host_t> n;
    n.host_a.table = {{kKeyB, "bob"}};
    seen_t at_b{.link = &n.b};
    n.b.set_receiver(&seen_t::on_frame, &at_b);
    n.a.dial();
    n.b.carrier().pump();  // the responder's policy is never asked
    n.a.carrier().pump();
    check(door::verified(n.a, kKeyB, {}), "  the initiator accepts the responder");
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.b.carrier().pump();
    check(at_b.subjects.empty() && n.b.count(counter_t::STALE) == 1,
          "  the responder holds no subject: the frame is not delivered, counted in noise_stale");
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

    if (subject == "alice") {
        // A changed key: the same peer slot proves another key, which the policy refuses.
        check(!door::verified(n.b, kKeyOther, {}), "  a changed key is refused");
        check(n.b.count(counter_t::IDENTITY_REFUSED) == 1 &&
                  link_stat(gb, "/sensor/temp:stats.link.a", "noise_identity_refused") == 1,
              "  ... counted in :stats.link.a noise_identity_refused");
        check(!n.b.held_refused(), "  ... a LISTEN link is never held");
        got_t again;
        tr::net::fwd_router_t::origin_t slot2{&on_got, &again};
        (void)ra.originate(slot2, fwd_op_t::READ, path_t("/b/sensor/temp"));
        n.settle();
        check(again.calls == 1 && callers.only("alice"),
              "  ... and keeps nothing from it: the next READ is still judged as alice");
    }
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
    n.b.carrier().pump();
    check(door::verified(n.b, kKeyA, {}), "  the responder accepts the initiator");
    n.a.carrier().pump();
    check(!door::verified(n.a, kKeyB, {}), "  the initiator's policy refuses the responder");
    check(n.a.held_refused() && n.a.state() == link_state_t::DORMANT && !n.a.link_up(),
          "  ... the attempt ends: held refused, dormant, no session");
    check(n.a.count(counter_t::IDENTITY_REFUSED) == 1, "  ... counted");
    const std::size_t sent = n.wire.sent;
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    n.a.dial();
    (void)n.a.sweep(10'000, 0);
    check(n.wire.sent == sent, "  no attempt for a send, a demand or a deadline");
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
    check(n.a.state() == link_state_t::UP && downs_a == 0 && n.host_a.links.size() == 1,
          "  a key no link holds changes nothing");

    const std::size_t sent = n.wire.sent;
    n.host_a.links.revoke(kKeyB);
    check(!n.a.link_up() && n.a.state() == link_state_t::DORMANT && n.a.held_refused(),
          "  the DIAL side: sessions gone, dormant, held refused");
    check(downs_a == 1, "  ... its link-down fired");
    n.a.send(std::span<const std::byte>(value_frame("ping")));
    check(n.wire.sent == sent, "  ... nothing is sent to the peer, and it does not re-dial");

    n.host_b.links.revoke(kKeyA);
    check(!n.b.link_up() && n.b.state() == link_state_t::LISTENING && !n.b.held_refused(),
          "  the LISTEN side: sessions gone, still listening, never held");
    check(downs_b == 1, "  ... its link-down fired");

    {
        mem_wire_t wire;
        mem_link_t<fake_host_t> gone(conn_role_t::DIAL, n.host_a, mem_config(), wire, 0);
        check(n.host_a.links.size() == 2, "  a link joins its host's list when it is built");
    }
    check(n.host_a.links.size() == 1, "  ... and leaves it when it is destroyed");
}

}  // namespace

int main() {
    no_verifier_is_todays_link();
    credential_passes_through_unread();
    subject_is_captured_with_the_frame();
    no_subject_no_delivery();
    subject_reaches_the_acl();
    refused_dial_is_held();
    revoke_ends_the_sessions();
    return tr::testing::summary("noise_verifier");
}
