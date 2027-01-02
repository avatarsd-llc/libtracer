/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

/**
 * @file
 * @brief ONE CONCEPT: a laptop claims two boards and hands each a signed credential, and from
 *        then on the boards know each other without it (#1996). Recipe:
 *        docs/examples/enrol-two-boards.md, which says what is trusted at each step.
 *
 * The laptop and both boards run in this one program, over Noise links on loopback UDP:
 *
 *  1. **Claim.** The laptop dials a board under the key on that board's label. The board pins the
 *     first key it sees there as its owner, and refuses any other afterwards: trust on first use.
 *     That link has a host of its own, so nothing said on the boards' link can claim a board.
 *  2. **Issue.** Over that link the laptop writes the board's list of issuers and its credential:
 *     the board's key and its role, signed by the laptop's issuer key.
 *  3. **Meet.** The boards dial each other under the fleet key. Each checks the other's credential
 *     with the CWT verifier (#1995), and an ACL gives the role its rights.
 *  4. **Revoke** one board, then **replace the issuer**, each with one write from the laptop.
 *
 * Commands between the boards are plain writes. Only credentials are signed.
 *
 * Every policy here (the pin, the roles, the ACL) is the application's. Runs under ctest as
 * `example_enrol_two_boards`; returns non-zero on any failed check.
 */

#include <sodium.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/cwt/cwt_verifier.hpp"
#include "libtracer/noise/transport_noise.hpp"
#include "libtracer/udp/transport_udp.hpp"

namespace {

namespace cwt = tr::net::cwt;
namespace noise = tr::net::noise;
using tr::graph::acl_right_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::conn_role_t;
using bytes_t = std::vector<std::byte>;
using crypto_t = noise::default_crypto_t;

bool g_ok = true;

/** @brief Print @p what with its verdict and remember a failure. */
void check(bool cond, const char* what) {
    std::printf("  [%s] %s\n", cond ? "ok" : "FAIL", what);
    g_ok = g_ok && cond;
}

/** @brief A new random 32-byte key. */
noise::key32_t random_key() {
    noise::key32_t k{};
    randombytes_buf(k.data(), k.size());
    return k;
}

// ---- the issuer: what only the laptop runs -----------------------------------------------------

/** @brief Append a CBOR head (RFC 8949): major type @p major with argument @p n, below 65536. */
void head(bytes_t& out, unsigned major, std::size_t n) {
    const auto put = [&](std::size_t b) { out.push_back(static_cast<std::byte>(b)); };
    if (n < 24) return put(major << 5 | n);
    put(major << 5 | (n < 256 ? 24 : 25));
    if (n >= 256) put(n >> 8);
    put(n & 0xFF);
}

/** @brief Append a CBOR integer. */
void integer(bytes_t& out, int v) {
    v < 0 ? head(out, 1, std::size_t(-1 - v)) : head(out, 0, std::size_t(v));
}

/** @brief Append a CBOR byte string (@p major 2) or text string (3). */
void string(bytes_t& out, unsigned major, std::span<const std::byte> s) {
    head(out, major, s.size());
    out.insert(out.end(), s.begin(), s.end());
}

/** @brief An issuer: a name of at most 8 bytes and an Ed25519 key pair. Guard the secret half: who
 *         holds it can admit a board to every node that lists this issuer. */
struct issuer_t {
    explicit issuer_t(std::string n) : name(std::move(n)) {
        crypto_sign_keypair(pub.data(), secret.data());
    }

    /** @brief A credential (CWT, RFC 8392, in COSE_Sign1): the holder of @p key has @p role until
     *         @p exp, in seconds since the Unix epoch. */
    [[nodiscard]] bytes_t issue(const noise::key32_t& key, std::string_view role,
                                std::uint64_t exp) const {
        bytes_t claims;
        head(claims, 5, 4);
        integer(claims, 1);  // iss
        string(claims, 3, std::as_bytes(std::span(name)));
        integer(claims, 2);  // sub: the role
        string(claims, 3, std::as_bytes(std::span(role)));
        integer(claims, 4);  // exp, a 32-bit argument
        claims.push_back(std::byte{0x1A});
        for (int shift = 24; shift >= 0; shift -= 8)
            claims.push_back(static_cast<std::byte>(exp >> shift));
        integer(claims, 8);  // cnf: the key, as a COSE_Key {kty: OKP, crv: X25519, x}
        head(claims, 5, 1);
        integer(claims, 1);
        head(claims, 5, 3);
        integer(claims, 1), integer(claims, 1);
        integer(claims, -1), integer(claims, 4);
        integer(claims, -2), string(claims, 2, key);

        constexpr std::array kEdDsa{std::byte{0xA1}, std::byte{0x01}, std::byte{0x27}};
        bytes_t signed_part;  // the Sig_structure of RFC 9052 §4.4
        head(signed_part, 4, 4);
        string(signed_part, 3, std::as_bytes(std::span(std::string_view("Signature1"))));
        string(signed_part, 2, kEdDsa);
        string(signed_part, 2, {});
        string(signed_part, 2, claims);
        std::array<unsigned char, crypto_sign_BYTES> sig{};
        crypto_sign_detached(sig.data(), nullptr,
                             reinterpret_cast<const unsigned char*>(signed_part.data()),
                             signed_part.size(), secret.data());

        bytes_t out;
        head(out, 6, 18);  // COSE_Sign1
        head(out, 4, 4);
        string(out, 2, kEdDsa);
        head(out, 5, 0);
        string(out, 2, claims);
        string(out, 2, std::as_bytes(std::span(sig)));
        return out;
    }

    /** @brief This issuer's record in a board's list: the name, zero-padded, then the key. */
    [[nodiscard]] bytes_t record() const {
        bytes_t r(cwt::kIssuerRecordBytes);
        std::memcpy(r.data(), name.data(), name.size());
        std::memcpy(r.data() + cwt::kIssuerNameBytes, pub.data(), pub.size());
        return r;
    }

    std::string name;
    std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> pub{};
    std::array<unsigned char, crypto_sign_SECRETKEYBYTES> secret{};
};

// ---- what every node has -----------------------------------------------------------------------

/** @brief The application's seams of a node's Noise links; the policy is @p Policy 's `judge`. */
template <class Policy>
struct host_t {
    host_t(Policy& p, const noise::key32_t& identity) : policy(p) {
        (void)key.install_x25519(identity);
    }

    const noise::psk_t* psk(std::string_view ref) {
        const auto it = psks.find(std::string(ref));
        return it == psks.end() ? nullptr : &it->second;
    }
    const noise::node_key_t<crypto_t>& node_key() const { return key; }
    /** @brief No stored key: every link-up here is a first contact, so each side proves itself
     *         and shows its credential again. */
    bool peer_key(std::uint64_t, noise::key32_t&) { return false; }
    std::optional<noise::subject_t> verify(const noise::static_key_t& peer,
                                           std::span<const std::byte> credential) {
        return policy.judge(peer, credential);
    }
    noise::link_list_t& link_list() { return links; }
    bool ephemeral(noise::key32_t& out) {
        out = random_key();
        return true;
    }
    std::uint64_t next_counter() { return counter.next(); }
    const noise::timing_t& timing() const {
        static constexpr noise::timing_t kTiming{.retry = 50'000'000,
                                                 .retry_cap = 400'000'000,
                                                 .attempt = 5'000'000'000,
                                                 .pending_expiry = 5'000'000'000};
        return kTiming;
    }

    Policy& policy;
    noise::node_key_t<crypto_t> key;          /**< @brief This node's identity. */
    std::map<std::string, noise::psk_t> psks; /**< @brief The key store. */
    noise::boot_counter_t counter{.boot = 1}; /**< @brief A real node persists the boot number. */
    noise::link_list_t links;                 /**< @brief What a revocation walks. */
};

template <class Policy>
using link_t = tr::net::noise_link_t<crypto_t, host_t<Policy>, tr::net::udp_transport_t>;

/** @brief The clock the links' deadlines run on, in nanoseconds. */
std::uint64_t now_ns() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count());
}

/** @brief A frame that writes @p value to @p to, the path as the sending node names it. */
bytes_t write_frame(std::initializer_list<std::string_view> to, std::span<const std::byte> value) {
    using namespace tr::wire;
    const std::byte op{static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE)};
    bytes_t segments, body, frame;
    for (const std::string_view s : to) (void)emit_path_segment(segments, s);
    emit_tlv(body, type_t::VALUE, opt_t{}, std::span(&op, 1));
    emit_tlv(body, type_t::PATH, opt_t{}, segments);
    emit_tlv(body, type_t::PATH, opt_t{}, std::span<const std::byte>{});
    emit_tlv(body, type_t::VALUE, opt_t{}, value);
    emit_tlv(frame, type_t::FWD, opt_t{.pl = true}, body);
    return frame;
}

// ---- a board ----------------------------------------------------------------------------------

/** @brief The subject the ACL judges is the one the policy answered. */
std::expected<void, tr::wire::err_t> subject(void*, std::string_view caller, tr::mem::bytes_t& out,
                                             std::uint64_t&) {
    if (!out.append(reinterpret_cast<const std::byte*>(caller.data()), caller.size()))
        return std::unexpected(tr::wire::err_t::FLOW_BACKPRESSURE);
    return {};
}

/** @brief Seconds since the Unix epoch: a board needs the date only to judge `exp`. */
std::uint64_t unix_now(void*) { return std::uint64_t(std::time(nullptr)); }

/** @brief The policy of a board's claim link, the one place an owner is made: the first key that
 *         proved the label's key is the owner for good. A credential counts for nothing here. */
struct claim_t {
    std::optional<noise::subject_t> judge(const noise::static_key_t& peer,
                                          std::span<const std::byte>) {
        const std::lock_guard lock(m);
        if (!pin) pin = peer;  // a real board writes it to flash before it answers
        return *pin == peer ? noise::subject_t::of("owner") : std::nullopt;
    }

    std::mutex m;
    std::optional<noise::static_key_t> pin; /**< @brief The owner's key. */
};

struct board_t {
    /** @brief A board as it leaves the factory: the key on its label and the fleet key, and no
     *         owner. */
    board_t(const noise::key32_t& label, const noise::key32_t& fleet,
            const noise::key32_t& identity = random_key())
        : claim_host(claim, identity),
          host(*this, identity),
          issuers(graph.register_vertex(path_t("/trust/issuers"), role_t::STORED_VALUE)),
          revoked(graph.register_vertex(path_t("/trust/revoked"), role_t::STORED_VALUE)),
          lamp(graph.register_vertex(path_t("/lamp"), role_t::STORED_VALUE)),
          verifier({&graph, issuers, revoked, {&unix_now, nullptr}, &host.links}) {
        (void)claim_host.psks["label"].set<crypto_t>(label);
        (void)host.psks["fleet"].set<crypto_t>(fleet);
        (void)graph.register_vertex(path_t("/trust"), role_t::STORED_VALUE);
        (void)graph.register_vertex(path_t("/trust/credential"), role_t::STORED_VALUE);
        graph.set_hook(&tr::graph::graph_hooks_t::subject_lookup, {&subject, nullptr});
        allow("/trust:acl", "owner", tr::graph::kAceInherit);
        allow("/lamp:acl", "switch", 0);
        // One write to the revocation list also ends the live sessions of the keys on it.
        (void)graph.subscribe(path_t("/trust/revoked"), &decltype(verifier)::revoke_listed,
                              &verifier);
        (void)graph.subscribe(path_t("/trust/credential"), on_credential);

        owner.emplace(conn_role_t::LISTEN, claim_host, tr::net::noise_config_t{.psk_ref = "label"},
                      std::uint16_t{0}, std::string_view{}, std::uint16_t{0});
        (void)router.attach_link("owner", *owner);
    }

    /** @brief The policy of the link between boards: a credential, and a role that is not the
     *         owner's. Knowing the fleet key alone gets a peer nothing. */
    std::optional<noise::subject_t> judge(const noise::static_key_t& peer,
                                          std::span<const std::byte> credential) {
        if (credential.empty()) return std::nullopt;
        const auto role = verifier.verify(peer, credential);
        return role && role->view() != "owner" ? role : std::nullopt;
    }

    /** @brief Let @p who read and write what @p acl_path covers; nobody else may. */
    void allow(std::string_view acl_path, std::string_view who, std::uint8_t flags) {
        const tr::graph::ace_t ace{
            .type = tr::graph::ace_type_t::ALLOW,
            .flags = flags,
            .subject = tr::graph::subject_of(who),
            .access_mask = std::uint32_t(acl_right_t::READ) | std::uint32_t(acl_right_t::WRITE)};
        const auto acl = tr::view::over_bytes(tr::graph::encode_acl({&ace, 1}));
        check(acl && graph.write(path_t(acl_path), *acl).has_value(), "the board sets an ACL");
    }

    /** @brief The lamp's value, 0 while it was never written. */
    [[nodiscard]] unsigned lamp_value() const {
        const auto v = graph.read(lamp);
        return v ? std::to_integer<unsigned>((*v)->only().bytes().back()) : 0;
    }

    tr::graph::graph_t graph;
    tr::net::fwd_router_t router{graph, tr::net::boot_epoch_t{1}};
    claim_t claim;
    host_t<claim_t> claim_host; /**< @brief The claim link's: it knows only the label's key. */
    host_t<board_t> host; /**< @brief The other boards' link's: it knows only the fleet key. */
    tr::graph::vertex_handle_t issuers, revoked, lamp;
    cwt::verifier_t<crypto_t> verifier;
    bytes_t credential; /**< @brief What this board shows its peers. */
    /** @brief A new credential from the owner is shown from the next handshake on. The key only
     *         borrows it, so replace it while no handshake runs. */
    std::function<void(const tr::graph::value_t&)> on_credential = [this](const auto& v) {
        const auto cwt = tr::wire::plain_value_payload(v.only().bytes());
        if (!cwt) return;
        credential.assign(cwt->begin(), cwt->end());
        (void)host.key.set_credential(credential);
        credential_set = true;
    };
    std::atomic<bool> credential_set{false};
    std::optional<link_t<claim_t>> owner; /**< @brief The links are last, so they stop first. */
    std::optional<link_t<board_t>> peer;
};

// ---- the laptop -------------------------------------------------------------------------------

struct laptop_t {
    /** @brief The board proved it holds the key dialled under, which is all the laptop asks. */
    std::optional<noise::subject_t> judge(const noise::static_key_t&, std::span<const std::byte>) {
        return noise::subject_t::of("board");
    }

    /** @brief Dial @p listener under @p psk, for a claim the key read from the board's label. */
    link_t<laptop_t>& dial(const std::string& name, const noise::key32_t& psk, auto& listener) {
        (void)host.psks[name].set<crypto_t>(psk);
        const auto it = links.try_emplace(
            name, conn_role_t::DIAL, host, tr::net::noise_config_t{.psk_ref = name},
            std::uint16_t{0}, std::string_view{"127.0.0.1"}, listener.carrier().local_port());
        it.first->second.dial();
        return it.first->second;
    }

    /** @brief Write @p value to `/trust/<list>` of the board @p name. */
    void write(const std::string& name, std::string_view list, std::span<const std::byte> value) {
        links.at(name).send(write_frame({"trust", list}, value));
    }

    host_t<laptop_t> host{*this, random_key()};
    std::map<std::string, link_t<laptop_t>> links;
};

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) {
        std::puts("SKIP: own-thread link refused under strict reclaim (#3383)");
        return 77;
    }
    if (sodium_init() < 0) return 1;

    // The factory: one fleet key in every board of the family, and one key per board, printed on
    // its label. Neither is ever sent.
    const noise::key32_t fleet = random_key(), label_a = random_key(), label_b = random_key();
    board_t a(label_a, fleet), b(label_b, fleet);
    laptop_t laptop, stranger;
    // A listener takes only a counter above the last one, so give each later dialer a higher one:
    // then the stranger is refused for its key alone, and board a gets past the stranger.
    stranger.host.counter.boot = 2;
    a.host.counter.boot = 3;

    // Drive the links' deadlines on this thread's clock until `done`, for at most 5 s.
    const auto wait = [&](auto done) {
        for (const std::uint64_t end = now_ns() + 5'000'000'000; now_ns() < end;) {
            const std::uint64_t now = now_ns();
            for (board_t* n : {&a, &b}) {
                (void)n->owner->sweep(now, 0);
                if (n->peer) (void)n->peer->sweep(now, 0);
            }
            for (laptop_t* l : {&laptop, &stranger})
                for (auto& entry : l->links) (void)entry.second.sweep(now, 0);
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    const auto up = [&](auto& link) {
        return wait([&] { return link.state() == tr::net::link_state_t::UP; });
    };
    const auto refusals = [](auto& link) { return link.count(noise::counter_t::IDENTITY_REFUSED); };

    const tr::net::noise_config_t config{.psk_ref = "fleet"};
    b.peer.emplace(conn_role_t::LISTEN, b.host, config, std::uint16_t{0}, std::string_view{},
                   std::uint16_t{0});
    // Dial board b's link for boards under the fleet key, with what the stranger's key shows.
    const auto intrude = [&] {
        const std::size_t seen = refusals(*b.peer);
        (void)stranger.dial("b", fleet, *b.peer);
        const bool refused = wait([&] { return refusals(*b.peer) > seen; });
        stranger.links.erase("b");
        return refused;
    };

    std::puts("1. claim: the laptop reads each label and dials the board");
    check(intrude() && !b.claim.pin, "the fleet key alone does not claim a new board");
    auto& to_a = laptop.dial("a", label_a, *a.owner);
    auto& to_b = laptop.dial("b", label_b, *b.owner);
    check(up(to_a) && up(to_b), "both boards take the laptop as their owner");
    (void)stranger.dial("a", label_a, *a.owner);
    check(wait([&] { return refusals(*a.owner) == 1; }),
          "a claimed board refuses another key, even with its label");

    std::puts("2. issue: each board gets its issuer list and its own credential");
    const issuer_t issuer("laptop");
    const std::uint64_t in_30_days = unix_now(nullptr) + 30 * 24 * 3600;
    laptop.write("a", "issuers", issuer.record());
    laptop.write("b", "issuers", issuer.record());
    laptop.write("a", "credential",
                 issuer.issue(to_a.remote_static().value(), "switch", in_30_days));
    laptop.write("b", "credential", issuer.issue(to_b.remote_static().value(), "lamp", in_30_days));
    check(wait([&] { return a.credential_set && b.credential_set; }), "both boards hold theirs");

    std::puts("3. meet: the boards dial each other; the laptop has no part in it");
    const bytes_t as_owner = issuer.issue(stranger.host.key.public_key(), "owner", in_30_days);
    (void)stranger.host.key.set_credential(as_owner);
    check(intrude(), "a credential cannot make its holder an owner");
    a.peer.emplace(conn_role_t::DIAL, a.host, config, std::uint16_t{0},
                   std::string_view{"127.0.0.1"}, b.peer->carrier().local_port());
    check(a.router.attach_link("peer", *a.peer) && b.router.attach_link("peer", *b.peer),
          "the links are mounted");
    a.peer->dial();
    check(up(*a.peer), "each accepts the other's credential");
    const auto set_lamp = [&](std::uint8_t v) {
        const std::byte value{v};
        a.peer->send(write_frame({"lamp"}, std::span(&value, 1)));
        return wait([&] { return b.lamp_value() == v; });
    };
    check(set_lamp(1), "board a, a switch, turns board b's lamp on: a plain write");
    a.peer->send(write_frame({"trust", "revoked"}, a.host.key.public_key()));
    check(set_lamp(2) && !b.graph.read(b.revoked), "it may not write board b's trust lists");

    // A dialer that lost its session dials again: here by ending its own side first.
    const auto redial = [&] {
        a.host.links.revoke(b.host.key.public_key());
        a.peer->release_refused();
        a.peer->dial();
    };
    std::puts("4. revoke board a, then admit it again under a new issuer");
    laptop.write("b", "revoked", a.host.key.public_key());
    check(wait([&] { return !b.peer->link_up(); }), "one write ends the live session");
    std::size_t before = refusals(*b.peer);
    redial();
    check(wait([&] { return refusals(*b.peer) > before; }), "and the next handshake is refused");

    const issuer_t next("laptop-2");
    laptop.write("b", "revoked", {});
    laptop.write("b", "issuers", next.record());
    before = refusals(*b.peer);
    redial();
    check(wait([&] { return refusals(*b.peer) > before; }),
          "a removed issuer's credentials are refused");
    a.credential_set = false;
    laptop.write("a", "credential", next.issue(to_a.remote_static().value(), "switch", in_30_days));
    check(wait([&] { return a.credential_set.load(); }), "board a gets one from the new issuer");
    redial();
    check(up(*a.peer), "which board b accepts; board a still lists the old issuer of board b");
    check(set_lamp(3), "and the lamp answers again");

    std::printf("RESULT %s\n", g_ok ? "ok" : "FAIL");
    return g_ok ? 0 : 1;
}
