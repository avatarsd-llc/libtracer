/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The Noise link over a WebSocket (reference/23 §13, #2296, #3668). The published vectors are
 * replayed byte for byte over a raw socket against the dialer. A server derives its own challenge,
 * so against it the raw peer makes the vectors' first message under the challenge it was sent and
 * then replays the rest, whose transport bytes do not depend on the challenge. The behaviours of
 * §13.12 run over that raw peer or over real links on the loopback. The deadlines run on the `now`
 * the test passes, never on a clock.
 */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/transport_noise_ws.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"
#include "test_vectors.hpp"

namespace {

namespace noise = tr::net::noise;
using noise::counter_t;
using noise::key32_t;
using tr::testing::check;
using B = noise::default_crypto_t;
using bytes_t = std::vector<std::byte>;

/** @brief Hex to bytes; test inputs only. */
bytes_t unhex(std::string_view s) {
    const auto nib = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    bytes_t out(s.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<std::byte>(nib(s[2 * i]) << 4 | nib(s[2 * i + 1]));
    return out;
}

/** @brief A 32-byte key from hex. */
key32_t key(std::string_view s) {
    key32_t k{};
    std::ranges::copy(unhex(s), k.begin());
    return k;
}

constexpr std::string_view kSeedA =
    "606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f";
constexpr std::string_view kEdA =
    "174553b456dddfc6908ecab1c101fe6ab21e2baa0617795b7d43a63482993fd5";
constexpr std::string_view kXA = "e240f142b821efa128c8a1b1ee98c5c2d0d6186429edeedd3cccde89f7bf754a";
constexpr std::string_view kSeedB =
    "808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f";
constexpr std::string_view kEdB =
    "cd14b37f956e953194ff7fb73b3d81dcc561d61a7538094b7c3e1a643ee5f3aa";
constexpr std::string_view kXB = "3de70cb2b9bb0bda3873d13e8a7cf4ea870dabeb296caa1dfce0a5f411c8d234";
constexpr std::string_view kEphI =
    "202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f";
constexpr std::string_view kEphR =
    "404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f";
constexpr std::string_view kAck = "0400000000000000008af8c49803308cfdf10417dc80b4a2df";
constexpr std::uint64_t kVectorCounter = 4294967298;

/** @brief The application's seams: device A's or B's key, one PSK, a policy that names the peer. */
struct host_t {
    explicit host_t(bool device_a, noise::timing_t t = {.attempt = 1000, .pending_expiry = 500})
        : timing_(t) {
        (void)B::init();
        (void)key_.install_ed25519(key(device_a ? kSeedA : kSeedB), key(device_a ? kEdA : kEdB));
        cred_ = device_a ? "opaque credential of device A" : "";
        (void)key_.set_credential(std::as_bytes(std::span(cred_)));
        (void)psk_.set<B>(key("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"));
        (void)other_.set<B>(key(kEphI));
    }
    const noise::psk_t* psk(std::string_view ref) {
        return ref == "psk" ? &psk_ : ref == "other" ? &other_ : nullptr;
    }
    [[nodiscard]] const noise::node_key_t<B>& node_key() const { return key_; }
    bool peer_key(std::uint64_t address, key32_t& out) {
        asked_address = address;
        if (peer) out = *peer;
        return peer.has_value();
    }
    std::optional<noise::subject_t> verify(const key32_t& k, std::span<const std::byte> cred) {
        ++asks;
        credential.assign(cred.begin(), cred.end());
        if (refuse) return std::nullopt;
        return noise::subject_t::of(k == key(kXA) ? "device-a" : "device-b");
    }
    noise::link_list_t& link_list() { return list_; }
    bool ephemeral(key32_t& out) {
        if (dry) return false;
        ++drawn;
        if (fixed) {
            out = *fixed;
            return true;
        }
        for (std::byte& b : out)
            b = static_cast<std::byte>((seed_ = seed_ * 1103515245 + 12345) >> 16);
        return true;
    }
    std::uint64_t next_counter() { return counter++; }
    [[nodiscard]] const noise::timing_t& timing() const { return timing_; }

    std::optional<key32_t> peer{};         /**< @brief The peer key an initiator links up with. */
    std::optional<key32_t> fixed{};        /**< @brief The vectors' ephemeral key. */
    std::atomic<std::uint64_t> counter{1}; /**< @brief The next initiator counter. */
    std::atomic<int> drawn{0};             /**< @brief Ephemeral keys drawn. */
    std::atomic<int> asks{0};              /**< @brief `verify` calls. */
    std::atomic<bool> refuse{false};       /**< @brief `verify` refuses. */
    std::atomic<bool> dry{false};          /**< @brief The random source fails. */
    std::atomic<std::uint64_t> asked_address{0}; /**< @brief What `peer_key` was asked. */
    bytes_t credential{};                        /**< @brief The last credential seen. */

   private:
    noise::timing_t timing_;
    std::string cred_;
    noise::node_key_t<B> key_{};
    noise::psk_t psk_{}, other_{};
    noise::link_list_t list_{};
    std::uint32_t seed_ = 7;
};

/** @brief Device A's seams through one shared host, with a counter of its own: an initiator whose
 *         counter has nothing in common with the others' (and no key imported again). */
struct own_counter_t {
    const noise::psk_t* psk(std::string_view ref) { return shared.psk(ref); }
    [[nodiscard]] const noise::node_key_t<B>& node_key() const { return shared.node_key(); }
    bool peer_key(std::uint64_t address, key32_t& out) { return shared.peer_key(address, out); }
    std::optional<noise::subject_t> verify(const key32_t& k, std::span<const std::byte> cred) {
        return shared.verify(k, cred);
    }
    noise::link_list_t& link_list() { return shared.link_list(); }
    bool ephemeral(key32_t& out) { return shared.ephemeral(out); }
    std::uint64_t next_counter() { return counter++; }
    [[nodiscard]] const noise::timing_t& timing() const { return shared.timing(); }

    host_t& shared;
    std::atomic<std::uint64_t> counter;
};

using client_t = tr::net::noise_ws_link_t<B, host_t, tr::net::ws_client_transport_t>;
using server_t = tr::net::noise_ws_link_t<B, host_t, tr::net::ws_server_transport_t>;

/** @brief One complete VALUE frame over @p payload. */
bytes_t value_frame(std::string_view payload) {
    bytes_t out;
    tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, tr::wire::opt_t{},
                       std::as_bytes(std::span(payload)));
    return out;
}

/** @brief Wait, bounded, for @p done. */
template <class F>
bool eventually(F&& done) {
    for (int i = 0; i < 5000; ++i) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return done();
}

/** @brief The frames one link delivered, each with its segment's address and subject. */
struct inbox_t {
    explicit inbox_t(tr::net::transport_t& l) : link(l) {
        if (tr::net::bus_link_t* const bus = l.bus())
            bus->set_peer_rope_receiver(
                [](void* c, tr::net::peer_handle_t p, tr::view::rope_t f) {
                    static_cast<inbox_t*>(c)->take(p, std::move(f));
                },
                this);
        else
            l.set_rope_receiver(
                [](void* c, tr::view::rope_t f) {
                    static_cast<inbox_t*>(c)->take(static_cast<inbox_t*>(c)->link.inbound_peer(),
                                                   std::move(f));
                },
                this);
    }
    void take(tr::net::peer_handle_t p, tr::view::rope_t f) {
        std::array<char, 64> scratch{};
        const std::lock_guard lock(mu);
        subject = std::string(link.peer_subject(p, scratch));
        links = f.links().size();
        offset = f.links()[0].offset;
        frames.emplace_back(f.links()[0].bytes().begin(), f.links()[0].bytes().end());
    }
    std::size_t size() {
        const std::lock_guard lock(mu);
        return frames.size();
    }
    bytes_t at(std::size_t i) {
        const std::lock_guard lock(mu);
        return i < frames.size() ? frames[i] : bytes_t{};
    }
    tr::net::transport_t& link;
    std::mutex mu;
    std::vector<bytes_t> frames;
    std::string subject;
    std::size_t links = 0;
    std::size_t offset = 0;
};

// ---- the raw peer ------------------------------------------------------------------------

/** @brief One WebSocket frame as a raw peer reads it, unmasked. */
struct raw_frame_t {
    std::uint8_t first = 0; /**< @brief FIN and the opcode. */
    bool masked = false;    /**< @brief It carried a mask. */
    bytes_t payload;        /**< @brief The payload. */
};

/** @brief A socket that speaks just enough RFC 6455 to replay a transcript. */
struct raw_t {
    explicit raw_t(int s) : fd(s) {
        const timeval t{.tv_sec = 5, .tv_usec = 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    }
    raw_t(const raw_t&) = delete;
    raw_t& operator=(const raw_t&) = delete;
    ~raw_t() { ::close(fd); }

    void write(std::span<const std::byte> b) const {
        (void)::send(fd, b.data(), b.size(), MSG_NOSIGNAL);
    }
    void write(std::string_view s) const { write(std::as_bytes(std::span(s))); }
    /** @brief A masked binary client message. */
    void message(std::span<const std::byte> p) const { frame_out(0x82, p); }
    /** @brief One masked client frame: FIN and opcode @p first , payload @p p . */
    void frame_out(std::uint8_t first, std::span<const std::byte> p) const {
        bytes_t b{std::byte{first}};
        if (p.size() < 126) {
            b.push_back(static_cast<std::byte>(0x80 | p.size()));
        } else {
            b.push_back(std::byte{0xFE});
            b.push_back(static_cast<std::byte>(p.size() >> 8));
            b.push_back(static_cast<std::byte>(p.size()));
        }
        b.insert(b.end(), 4, std::byte{0});  // a zero mask
        b.insert(b.end(), p.begin(), p.end());
        write(b);
    }
    bool read(std::span<std::byte> out) const {
        for (std::size_t n = 0; n < out.size();) {
            const ssize_t r = ::recv(fd, out.data() + n, out.size() - n, 0);
            if (r <= 0) return false;
            n += std::size_t(r);
        }
        return true;
    }
    /** @brief The headers up to the blank line. */
    [[nodiscard]] std::string head() const {
        std::string s;
        std::byte b{};
        while (!s.ends_with("\r\n\r\n") && read({&b, 1})) s += char(b);
        return s;
    }
    /** @brief The next frame; none once the peer closed, or after 5 s of silence. */
    [[nodiscard]] std::optional<raw_frame_t> frame() const {
        std::array<std::byte, 2> h{};
        if (!read(h)) return std::nullopt;
        raw_frame_t f{.first = std::uint8_t(h[0]),
                      .masked = (h[1] & std::byte{0x80}) != std::byte{},
                      .payload = {}};
        std::size_t len = std::size_t(h[1] & std::byte{0x7F});
        if (len == 126) {
            std::array<std::byte, 2> x{};
            if (!read(x)) return std::nullopt;
            len = std::size_t(x[0]) << 8 | std::size_t(x[1]);
        }
        std::array<std::byte, 4> mask{};
        if (f.masked && !read(mask)) return std::nullopt;
        f.payload.resize(len);
        if (!read(f.payload)) return std::nullopt;
        for (std::size_t i = 0; i < len; ++i) f.payload[i] ^= mask[i % 4];
        return f;
    }
    /** @brief The next data message's payload; empty for a close or an end. */
    [[nodiscard]] bytes_t data() const {
        const auto f = frame();
        return f && f->first == 0x82 ? f->payload : bytes_t{};
    }
    /** @brief Whether nothing arrives for a while: a silent peer. */
    [[nodiscard]] bool silent() const {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        std::byte b{};
        return ::recv(fd, &b, 1, MSG_DONTWAIT | MSG_PEEK) < 0;
    }
    int fd;
};

/** @brief A TCP connection to @p port that has sent nothing. */
std::unique_ptr<raw_t> raw_connect(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto r = std::make_unique<raw_t>(::socket(AF_INET, SOCK_STREAM, 0));
    return ::connect(r->fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 ? std::move(r)
                                                                            : nullptr;
}

/** @brief Upgrade @p r , offering @p protocol when it is not empty. */
bool raw_upgrade(const raw_t& r, std::string_view protocol, std::string* reply = nullptr) {
    std::string req =
        "GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate\r\n";
    if (!protocol.empty()) req += "Sec-WebSocket-Protocol: " + std::string(protocol) + "\r\n";
    r.write(req + "\r\n");
    const std::string head = r.head();
    if (reply != nullptr) *reply = head;
    return head.starts_with("HTTP/1.1 101");
}

/** @brief Connect to @p port and upgrade, offering @p protocol when it is not empty. */
std::unique_ptr<raw_t> raw_dial(std::uint16_t port, std::string_view protocol,
                                std::string* reply = nullptr) {
    auto r = raw_connect(port);
    return r != nullptr && raw_upgrade(*r, protocol, reply) ? std::move(r) : nullptr;
}

/** @brief A raw listener for the dialer to call. */
struct raw_listener_t {
    raw_listener_t() : fd(::socket(AF_INET, SOCK_STREAM, 0)) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t n = sizeof a;
        (void)::bind(fd, reinterpret_cast<sockaddr*>(&a), n);
        (void)::listen(fd, 4);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n);
        port = ntohs(a.sin_port);
    }
    ~raw_listener_t() { ::close(fd); }
    /** @brief Accept one upgrade and answer it with @p extra header lines. */
    [[nodiscard]] std::unique_ptr<raw_t> accept(std::string_view extra,
                                                std::string* request = nullptr) const {
        auto r = std::make_unique<raw_t>(::accept(fd, nullptr, nullptr));
        const std::string head = r->head();
        if (request != nullptr) *request = head;
        const std::string_view name = "Sec-WebSocket-Key: ";
        const std::size_t at = head.find(name) + name.size();
        const std::string k = head.substr(at, head.find("\r\n", at) - at);
        std::string out =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Accept: ";
        const auto accept_key = tr::net::ws::accept_key(k);
        out += accept_key.view();
        r->write(out + "\r\n" + std::string(extra) + "\r\n");
        return r;
    }
    int fd;
    std::uint16_t port = 0;
};
constexpr std::string_view kEcho = "Sec-WebSocket-Protocol: tracer-noise-v2\r\n";

/** @brief The vectors' IKpsk2 first message from device A to B (its ephemeral, credential and
 *         counter), made under the connection's @p challenge: its prologue and its MAC. */
bytes_t first_message(std::span<const std::byte> challenge,
                      std::uint64_t counter = kVectorCounter) {
    host_t a(true);
    const noise::psk_t& psk = *a.psk("psk");
    noise::handshake_t<B> hs(noise::pattern_t::IKPSK2, noise::role_t::INITIATOR, a.node_key(),
                             psk.key, key(kXB), challenge);
    const std::string_view cred = "opaque credential of device A";
    const std::size_t n = 1 + cred.size();
    const std::size_t msg = hs.message_bytes(n);
    bytes_t out(msg + noise::kTrailerBytes);
    const std::span<std::byte> m(out);
    const std::span<std::byte> pt = m.subspan(msg - n - noise::kTagLen, n);
    pt[0] = std::byte{1};
    std::memcpy(pt.data() + 1, cred.data(), cred.size());
    const bool ok = hs.write(key(kEphI), pt, m.first(msg)).has_value() &&
                    noise::seal_first_mac<B>(psk.k_mac, counter, m, challenge);
    return ok ? out : bytes_t{};
}

/** @brief A server's challenge frame, unmasked, carrying @p challenge . */
bytes_t challenge_frame(std::span<const std::byte> challenge) {
    bytes_t b{std::byte{0x82}, static_cast<std::byte>(challenge.size())};
    b.insert(b.end(), challenge.begin(), challenge.end());
    return b;
}

// ---- the vectors -------------------------------------------------------------------------

/** @brief One frame of a `ws.json`. */
struct vector_frame_t {
    bool from_client = false;
    bytes_t payload;
    bytes_t bytes;
};

/** @brief The frames of the case @p name, read off its generated layout. */
std::vector<vector_frame_t> vector_frames(std::string_view name) {
    std::ifstream f(tr::testing::vectors_dir() / "noise" / name / "ws.json");
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const auto field = [&](std::string_view k, std::size_t& at) {
        at = s.find("\"" + std::string(k) + "\": \"", at) + k.size() + 5;
        return s.substr(at, s.find('"', at) - at);
    };
    std::vector<vector_frame_t> out;
    for (std::size_t at = s.find("\"frames\": [\n    {"); (at = s.find("\"dir\"", at)) != s.npos;) {
        vector_frame_t v;
        v.from_client = field("dir", at) == "c2s";
        v.payload = unhex(field("payload", at));
        v.bytes = unhex(field("bytes", at));
        out.push_back(std::move(v));
    }
    if (out.empty()) std::exit(2);
    return out;
}

/** @brief Device B serving with the vectors' ephemeral key. */
struct vector_server_t {
    explicit vector_server_t(std::size_t max_frame = 0)
        : link(host, "psk", 0, {.max_frame = max_frame}), inbox(link) {
        host.fixed = key(kEphR);
        check(link.ok() && link.start_receiving(), "the server is up");
        peer = raw_dial(link.local_port(), "tracer-noise-v2");
        check(peer != nullptr, "the peer upgrades");
        challenge = peer->data();
        check(challenge.size() == noise::kChallengeBytes && challenge[0] == noise::kChallengeType,
              "the server speaks first: its challenge");
    }
    /** @brief The vectors' handshake under the challenge: the first message made for it, then
     *         the transcript's confirmation; the second message and the acknowledgement read. */
    void handshake() {
        peer->message(first_message(challenge));
        check(peer->data().size() == 50, "the second message");
        peer->write(vector_frames("ws-handshake-transcript")[3].bytes);
        check(peer->data() == unhex(kAck), "the acknowledgement");
    }
    [[nodiscard]] std::uint64_t malformed() const { return link.drop_stats().malformed_rx; }
    host_t host{false};
    server_t link;
    inbox_t inbox;
    std::unique_ptr<raw_t> peer;
    bytes_t challenge;
};

void test_vector_transcripts() {
    std::printf("the published transcripts, byte for byte:\n");
    {
        vector_server_t s;
        const auto frames = vector_frames("ws-handshake-transcript");
        check(first_message(frames[0].payload) == frames[1].payload,
              "the first message made under the vector's challenge is the vector's");
        s.peer->message(first_message(s.challenge));
        check(s.peer->data().size() == 50, "a second message");
        bool same = true;
        for (std::size_t i = 3; i < frames.size(); ++i) {
            const vector_frame_t& f = frames[i];
            if (f.from_client) {
                s.peer->write(f.bytes);
                continue;
            }
            // The server's own data frame is the transcript's last: the test sends it.
            if (f.payload ==
                unhex("0401000000000000006412acf24101eb205afea645d598d428a54bd251dc169e10")) {
                check(eventually([&] { return s.inbox.size() == 1; }), "the frame arrives");
                s.link.send(unhex("0100040070616e67"));
            }
            bytes_t got(f.bytes.size());
            same = s.peer->read(got) && got == f.bytes && same;
        }
        check(same, "ws-handshake-transcript: the transport bytes are the vector's");
        check(s.inbox.at(0) == unhex("0100040070696e67"), "and hands on the frame inside");
        check(s.inbox.subject == "device-a", "under the verifier's subject");
        check(s.inbox.links == 1 && s.inbox.offset % 64 == noise::kTransportHeaderBytes,
              "in the segment it was read into, past the transport header");
        check(s.host.credential.size() == 28 + 1, "the verifier saw the credential");
    }
    {
        vector_server_t s;
        // The first message's three fragments carry the vector's MAC: it goes whole, made for
        // this connection, and every later message in the vector's fragments.
        const auto frames = vector_frames("ws-fragmented");
        s.peer->message(first_message(s.challenge));
        check(s.peer->data().size() == 50, "ws-fragmented: a second message");
        bytes_t sent;
        int client = 0;
        for (const vector_frame_t& f : frames)
            if (f.from_client && ++client > 3) s.peer->write(f.bytes);
        check(eventually([&] { return s.inbox.size() == 1; }), "ws-fragmented: the frame arrives");
        s.link.send(unhex("0100040070616e67"));
        for (int i = 0; i < 2; ++i) {
            const bytes_t m = s.peer->data();
            sent.insert(sent.end(), m.begin(), m.end());
        }
        check(sent == unhex(std::string(kAck) +
                            "0401000000000000006412acf24101eb205afea645d598d428a54bd251dc169e10"),
              "ws-fragmented: the same transport datagrams back");
        check(s.inbox.at(0) == unhex("0100040070696e67") && s.inbox.links == 1,
              "reassembled into one segment");
    }
    {
        vector_server_t s;
        const bytes_t first = first_message(s.challenge);
        s.peer->frame_out(0x02, std::span(first).first(29));
        s.peer->frame_out(0x89, {});
        s.peer->frame_out(0x80, std::span(first).subspan(29));
        const auto pong = s.peer->frame();
        check(pong && pong->first == 0x8A, "ws-ping-between-continuations: the pong");
        check(s.peer->data().size() == 50, "and the second message");
    }
}

void test_vector_refusals() {
    std::printf("the published refusals:\n");
    for (const std::string_view name : {"ws-oversize-fragments", "ws-oversize-single"}) {
        std::printf(" %.*s\n", int(name.size()), name.data());
        vector_server_t s(16);
        s.handshake();
        int client = 0;
        for (const vector_frame_t& f : vector_frames(name))
            if (f.from_client && ++client > 2) s.peer->write(f.bytes);  // past the handshake
        check(eventually([&] { return s.inbox.size() == 1; }),
              "the message after the refused one is delivered: the connection is open");
        check(s.malformed() == 1, "the refused message counts once");
    }
    // Each variant: the challenge, the over-long message, then a first message, whose vector
    // bytes carry the vector's challenge, so one made for the connection goes instead.
    const auto preproof = vector_frames("ws-preproof-bound");
    for (const auto& [from, to] : {std::pair{1, 2}, std::pair{4, 6}}) {
        vector_server_t s;
        for (int i = from; i < to; ++i) s.peer->write(preproof[std::size_t(i)].bytes);
        s.peer->message(first_message(s.challenge));
        check(s.peer->data().size() == 50, "ws-preproof-bound: the next first message is answered");
        check(s.malformed() == 1, "the refused message counts once");
    }
    {
        // The vector's first message was made under its own challenge, so on a connection of
        // this server it fails the MAC, after its fragments were put together around a Ping.
        vector_server_t s;
        const auto frames = vector_frames("ws-ping-between-continuations");
        for (const vector_frame_t& f : frames)
            if (f.from_client) s.peer->write(f.bytes);
        const auto pong = s.peer->frame();
        check(pong && pong->first == 0x8A, "ws-ping-between-continuations: the pong");
        check(eventually([&] { return s.link.count(counter_t::HANDSHAKE_FAILED) == 1; }) &&
                  s.malformed() == 0 && s.peer->silent(),
              "and the reassembled first message reaches the MAC");
    }
    {
        vector_server_t s;
        const auto frames = vector_frames("ws-challenge-replay");
        const int drawn = s.host.drawn;
        s.peer->write(frames[1].bytes);
        check(eventually([&] { return s.link.count(counter_t::HANDSHAKE_FAILED) == 1; }) &&
                  s.peer->silent() && s.host.drawn == drawn,
              "ws-challenge-replay: refused at the MAC, no key drawn, nothing sent");
    }
    vector_server_t s;
    s.peer->write(vector_frames("ws-text-opcode")[1].bytes);
    check(eventually([&] { return s.malformed() == 1; }) && s.peer->silent(),
          "ws-text-opcode: counted, nothing sent, the connection open");
    check(s.link.count(counter_t::HANDSHAKE_FAILED) == 0, "and no handshake failed");
}

void test_vector_dialer() {
    std::printf("the dialer writes the transcript's datagrams:\n");
    raw_listener_t l;
    host_t a(true);
    a.peer = key(kXB);
    a.fixed = key(kEphI);
    a.counter = kVectorCounter;
    client_t c(a, "psk", "127.0.0.1", l.port);
    inbox_t inbox(c);
    std::atomic<int> ups{0};
    c.set_link_state_notifier([](void* p, bool up) { *static_cast<std::atomic<int>*>(p) += up; },
                              &ups);
    check(c.ok() && c.start_receiving(), "the dial starts");
    std::string request;
    const auto peer = l.accept(kEcho, &request);
    check(request.find("Sec-WebSocket-Protocol: tracer-noise-v2\r\n") != request.npos,
          "the request offers the subprotocol");
    const auto frames = vector_frames("ws-handshake-transcript");
    check(peer->silent(), "the dialer waits for the challenge");
    const auto server_frame = [&](const bytes_t& b) { peer->write(b); };
    server_frame(frames[0].bytes);
    const auto first = peer->frame();
    check(first && first->masked && first->payload == frames[1].payload,
          "the first message, under the challenge");
    check(!c.link_up(), "the upgrade alone is not a link");
    server_frame(frames[2].bytes);
    check(peer->data() == frames[3].payload, "the confirmation");
    check(c.link_up() && ups == 0, "a send is admitted before the acknowledgement");
    c.send(unhex("0100040070696e67"));
    bytes_t want;
    for (const vector_frame_t& f : frames)
        if (f.from_client) want = f.payload;
    check(peer->data() == want, "the frame");
    for (std::size_t i = 3; i < frames.size(); ++i)
        if (!frames[i].from_client) server_frame(frames[i].bytes);
    check(eventually([&] { return inbox.size() == 1; }) && ups == 1, "up on the acknowledgement");
    check(inbox.at(0) == unhex("0100040070616e67") && inbox.subject == "device-b",
          "and the peer's frame, under its subject");
    check(a.asked_address == (std::uint64_t{htonl(INADDR_LOOPBACK)} << 16 | l.port),
          "peer_key was asked for the address dialled");
}

// ---- behaviour ---------------------------------------------------------------------------

/** @brief A server on device B and dialers on device A. */
struct pair_t {
    explicit pair_t(noise::timing_t ta = {.attempt = 1000, .pending_expiry = 500},
                    noise::timing_t tb = {.attempt = 1000, .pending_expiry = 500})
        : a(true, ta), b(false, tb), server(b, "psk", 0, {.peer_named = true}), at_b(server) {
        check(server.ok() && server.start_receiving(), "the server is up");
    }
    std::unique_ptr<client_t> dial(std::string_view psk = "psk") {
        return std::make_unique<client_t>(a, psk, "127.0.0.1", server.local_port());
    }
    std::size_t peers() const {
        std::size_t n = 0;
        const_cast<server_t&>(server).bus()->enumerate_peers([&](std::string_view) { ++n; });
        return n;
    }
    host_t a, b;
    server_t server;
    inbox_t at_b;
};

/** @brief Whether @p c went down. */
struct downs_t {
    explicit downs_t(client_t& c) {
        c.set_link_state_notifier(
            [](void* p, bool up) {
                ++(up ? static_cast<downs_t*>(p)->up : static_cast<downs_t*>(p)->down);
            },
            this);
    }
    std::atomic<int> up{0}, down{0};
};

void test_pair(bool first_contact) {
    std::printf("%s, both ways:\n", first_contact ? "a first contact" : "a link-up");
    pair_t p;
    if (!first_contact) p.a.peer = key(kXB);
    const auto c = p.dial();
    inbox_t at_a(*c);
    downs_t edges(*c);
    check(c->ok() && c->start_receiving() && tr::testing::wait_until_up(*c), "the dialer comes up");
    const bytes_t one = value_frame("one");
    c->send(one);
    check(eventually([&] { return p.at_b.size() == 1; }) && p.at_b.at(0) == one, "a frame there");
    check(p.at_b.subject == "device-a" && p.a.asks == 1 && p.b.asks == 1,
          "each side verified once");
    const bytes_t two = value_frame(std::string(3000, 'x'));
    const std::array<std::span<const std::byte>, 3> pieces{
        std::span(two).first(2), std::span(two).subspan(2, 900), std::span(two).subspan(902)};
    p.server.send(pieces);
    check(eventually([&] { return at_a.size() == 1; }) && at_a.at(0) == two,
          "and one of pieces back");
    check(edges.up == 1 && p.peers() == 1, "one up, one peer");
    const bytes_t big(c->max_frame() + 1);
    c->send(big);
    check(c->count(counter_t::OVERSIZE) == 1, "a frame above max_frame is refused");

    // A rekey, in band, loses nothing.
    c->rekey();
    for (int i = 0; i < 200; ++i) c->send(one);
    check(eventually([&] { return p.at_b.size() == 201; }), "a rekey loses no frame");
    check(eventually([&] {
              p.server.send(one);
              return at_a.size() > 1;
          }),
          "either way");
    check(p.a.asks == 1 && p.b.asks == 1 && edges.up == 1 && edges.down == 0,
          "and asks nobody, and is no edge");
    check(c->count(counter_t::HANDSHAKE_FAILED) + p.server.count(counter_t::HANDSHAKE_FAILED) == 0,
          "no failure");

    p.b.link_list().revoke(key(kXA));
    check(eventually([&] { return edges.down == 1 && p.peers() == 0; }),
          "revoke closes the connection bound to the key");
    check(!c->link_up(), "and the dialer is down");
}

/** @brief Senders on both sides across many rekeys, each in its vertex's lane: whatever waits, or
 *         overtakes what waits, is sealed in the order of the wire, so no frame arrives under keys
 *         that are gone or behind the replay window (§13.7). A lane may shed one; the cipher never
 *         costs one. */
void test_rekey_under_load() {
    std::printf("rekeys under load:\n");
    constexpr noise::timing_t kNever{.attempt = 0, .pending_expiry = 1'000'000};
    pair_t p(kNever, kNever);
    auto c = p.dial();
    inbox_t at_a(*c);
    downs_t edges(*c);
    check(c->ok() && c->start_receiving() && tr::testing::wait_until_up(*c), "the dialer comes up");
    std::atomic<bool> stop{false};
    std::array<int, 4> vertices{};
    std::vector<std::thread> senders;
    for (std::size_t i = 0; i < vertices.size(); ++i)
        senders.emplace_back([&, i] {
            const auto value = tr::graph::value_ref_t::copy(
                value_frame(std::string(i % 2 == 0 ? 10 : 20000, 'x')));
            const tr::graph::delivery_lane_t lane{.key = &vertices[i], .depth = 100};
            while (!stop) {
                c->send({}, *value, lane);
                p.server.send({}, *value, lane);
                // A server whose egress is never idle reads nothing, a rekey included.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    // Asked again until 20 have run: one in flight ignores the call.
    const bool ran = eventually([&] {
        c->rekey();
        return p.b.drawn > 20;
    });
    stop = true;
    for (std::thread& t : senders) t.join();
    check(ran, "20 rekeys run");
    std::uint64_t lost = 0;
    for (const counter_t k : {counter_t::STALE, counter_t::REPLAYED, counter_t::DECRYPT_FAILED,
                              counter_t::HANDSHAKE_FAILED})
        lost += c->count(k) + p.server.count(k);
    check(lost == 0, "no frame is refused by the cipher");
    check(edges.down == 0, "and the link stays up");
    c.reset();  // before the inbox it delivers to
    check(eventually([&] { return p.peers() == 0; }), "the server hears the close");
}

void test_replay_and_duplicate() {
    std::printf("recorded messages:\n");
    const auto frames = vector_frames("ws-handshake-transcript");
    vector_server_t s;
    const bytes_t first = first_message(s.challenge);
    s.peer->message(first);
    check(s.peer->data().size() == 50, "a first message is answered");
    s.peer->message(first);
    check(eventually([&] { return s.link.count(counter_t::RETRANSMITS) == 1; }) && s.peer->silent(),
          "its duplicate is counted and not answered");
    s.peer->write(frames[3].bytes);
    check(s.peer->data() == unhex(kAck), "and the handshake goes on");
    s.peer->write(frames[3].bytes);
    check(eventually([&] { return s.link.count(counter_t::REPLAYED) == 1; }), "a replayed message");
    s.peer->message(first_message(s.challenge, kVectorCounter - 1));
    check(eventually([&] { return s.link.count(counter_t::HANDSHAKE_REPLAYED) == 1; }) &&
              s.peer->silent(),
          "a rekey whose counter is not above the connection's last is refused");

    const auto other = raw_dial(s.link.local_port(), "tracer-noise-v2");
    check(other->data().size() == noise::kChallengeBytes, "another connection, its own challenge");
    other->write(frames[3].bytes);
    check(eventually([&] { return s.link.count(counter_t::STALE) == 1; }),
          "a transport message on another connection is stale");
    const int drawn = s.host.drawn;
    other->message(first);
    check(eventually([&] { return s.link.count(counter_t::HANDSHAKE_FAILED) == 1; }) &&
              other->silent() && s.host.drawn == drawn,
          "the first message on another connection fails at the MAC, before any key is drawn");
    check(s.link.count(counter_t::HANDSHAKE_REPLAYED) == 1, "and is no replay of the counter");
    bytes_t forged = first_message(s.challenge);
    forged[40] ^= std::byte{1};
    other->message(forged);
    check(eventually([&] { return s.link.count(counter_t::HANDSHAKE_FAILED) == 2; }) &&
              other->silent(),
          "a failed MAC sends nothing and closes nothing");
    // It closes at first_message.
    (void)s.link.sweep(1'000'000, 1'000'000);
    (void)s.link.sweep(2'000'000, 1'000'000);
    const auto f = other->frame();
    check(f && f->first == 0x88 && f->payload == unhex("03e8"), "until first_message");
}

/** @brief Three initiators under one PSK, whose counters have nothing in common, share one
 *         endpoint: all three connect at once, and each rekeys while another whose counter is
 *         higher is connected, which a counter mark shared by the endpoint refused (#3668). Two
 *         links at a time rekey, within the 17 key slots of the CI's PSA leg. */
void test_shared_psk() {
    std::printf("three initiators under one PSK:\n");
    pair_t p;
    using own_client_t = tr::net::noise_ws_link_t<B, own_counter_t, tr::net::ws_client_transport_t>;
    const std::array<std::uint64_t, 3> counters{1'000'000'000'000, 1, 4294967298};
    std::array<std::unique_ptr<own_counter_t>, 3> hosts;
    std::array<std::unique_ptr<own_client_t>, 3> dialers;
    const auto dial = [&](std::size_t i) {
        dialers[i] =
            std::make_unique<own_client_t>(*hosts[i], "psk", "127.0.0.1", p.server.local_port());
        return dialers[i]->start_receiving() && tr::testing::wait_until_up(*dialers[i]);
    };
    const auto rekeyed = [&](std::size_t i) {
        const std::uint64_t before = hosts[i]->counter;
        return eventually([&] {
            dialers[i]->rekey();
            return hosts[i]->counter > before;
        });
    };
    for (std::size_t i = 0; i < 3; ++i) {
        hosts[i] = std::make_unique<own_counter_t>(p.a, counters[i]);
        check(dial(i), "an initiator comes up");
    }
    check(eventually([&] { return p.peers() == 3; }), "all three at once");
    dialers[2].reset();
    check(rekeyed(0) && rekeyed(1), "the highest counter rekeys, then the lowest");
    dialers[0].reset();
    check(dial(2) && rekeyed(2) && rekeyed(1), "the third again, and the lowest after it");
    const bytes_t one = value_frame("one");
    dialers[1]->send(one);
    dialers[2]->send(one);
    check(eventually([&] { return p.at_b.size() == 2; }), "and their frames arrive");
    check(p.server.count(counter_t::HANDSHAKE_REPLAYED) == 0 &&
              p.server.count(counter_t::HANDSHAKE_FAILED) == 0,
          "the server refused none");
    for (auto& d : dialers) d.reset();
}

/** @brief A reseed keeps the open connections and their rekeys; dropping a seed closes the
 *         connections it made, counted (#3668). */
void test_reseed() {
    std::printf("the challenge seeds:\n");
    pair_t p;
    const auto up = [&] {
        auto c = p.dial();
        check(c->start_receiving() && tr::testing::wait_until_up(*c), "a connection");
        return c;
    };
    auto first = up();
    downs_t first_edges(*first);
    p.server.reseed();
    auto second = up();
    downs_t second_edges(*second);
    check(p.server.challenge_counts() == std::pair<std::uint64_t, std::uint64_t>{1, 0},
          "a reseed at the next connection");
    const auto rekeyed = [&](client_t& c) {
        const std::uint64_t before = p.a.counter;
        return eventually([&] {
            c.rekey();
            return p.a.counter > before;
        });
    };
    check(rekeyed(*first), "a rekey on the connection of the previous seed");
    first->send(value_frame("one"));
    check(eventually([&] { return p.at_b.size() == 1; }) && first_edges.down == 0,
          "the connection of the previous seed still rekeys");
    p.server.reseed();
    auto third = up();
    check(eventually([&] { return first_edges.down == 1; }), "dropping its seed closes it");
    check(p.server.challenge_counts() == std::pair<std::uint64_t, std::uint64_t>{2, 1},
          "counted apart from any other close");
    check(rekeyed(*second), "a rekey on the connection of the seed that is now previous");
    second->send(value_frame("two"));
    check(eventually([&] { return p.at_b.size() == 2; }) && second_edges.down == 0,
          "and it goes on");
    check(p.server.count(counter_t::HANDSHAKE_FAILED) == 0, "no first message failed");
    first.reset();
    second.reset();
    third.reset();
}

/** @brief Connections whose upgrades complete in the reverse of their accept order take their
 *         ids in accept order: no reseed, and an established session stays up (#3668). */
void test_upgrade_order() {
    std::printf("upgrades out of accept order:\n");
    pair_t p;
    auto c = p.dial();
    downs_t edges(*c);
    check(c->start_receiving() && tr::testing::wait_until_up(*c), "a session");
    const auto first = raw_connect(p.server.local_port());
    const auto second = raw_connect(p.server.local_port());
    check(first && second && raw_upgrade(*second, "tracer-noise-v2") &&
              second->data().size() == noise::kChallengeBytes,
          "the later connection upgrades first and is challenged");
    check(raw_upgrade(*first, "tracer-noise-v2") && first->data().size() == noise::kChallengeBytes,
          "then the earlier one");
    check(p.server.challenge_counts() == std::pair<std::uint64_t, std::uint64_t>{0, 0},
          "with no reseed");
    const std::uint64_t before = p.a.counter;
    check(eventually([&] {
              c->rekey();
              return p.a.counter > before;
          }) &&
              edges.down == 0,
          "and the session stays up and rekeys");
}

/** @brief A storm of connections that prove nothing, accepted, upgraded or not, and dropped in
 *         a fixed pseudo-random order, never reseeds and never closes a session (#3668). */
void test_storm() {
    std::printf("a storm of unproven connections:\n");
    pair_t p;
    std::array<std::unique_ptr<client_t>, 2> sessions{p.dial(), p.dial()};
    std::array<std::unique_ptr<downs_t>, 2> edges;
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        edges[i] = std::make_unique<downs_t>(*sessions[i]);
        check(sessions[i]->start_receiving() && tr::testing::wait_until_up(*sessions[i]),
              "a session");
    }
    struct raw_conn_t {
        std::unique_ptr<raw_t> raw;
        bool upgraded = false;
    };
    std::vector<raw_conn_t> open;
    std::uint32_t rng = 3668;
    const auto next = [&](std::uint32_t n) {
        rng = rng * 1103515245 + 12345;
        return (rng >> 16) % n;
    };
    int connected = 0;
    int challenged = 0;
    for (int step = 0; step < 200; ++step) {
        // 0 connects, 1 upgrades, 2 drops; at most six are open at once.
        std::uint32_t op = open.empty() ? 0 : next(3);
        if (op == 0 && open.size() >= 6) op = 2;
        if (op == 0) {
            if (auto r = raw_connect(p.server.local_port())) {
                open.push_back({std::move(r), false});
                ++connected;
            }
            continue;
        }
        const std::size_t at = next(static_cast<std::uint32_t>(open.size()));
        raw_conn_t& conn = open[at];
        if (op == 1 && !conn.upgraded && raw_upgrade(*conn.raw, "tracer-noise-v2")) {
            conn.upgraded = true;
            challenged += conn.raw->data().size() == noise::kChallengeBytes;
            continue;
        }
        open.erase(open.begin() + std::ptrdiff_t(at));
    }
    open.clear();
    check(connected > 40 && challenged > 10, "many connections, some upgraded");
    check(p.server.challenge_counts() == std::pair<std::uint64_t, std::uint64_t>{0, 0},
          "no reseed, and no connection closed for its seed");
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        const std::uint64_t before = p.a.counter;
        check(edges[i]->down == 0 && eventually([&] {
                  sessions[i]->rekey();
                  return p.a.counter > before;
              }),
              "and each session is still up and rekeys");
    }
    for (auto& c : sessions) c.reset();
}

/** @brief A seed draw that fails: at start the server is not built; at a reseed it challenges
 *         nobody until a draw succeeds, and closes nothing (#3668). */
void test_seed_failure() {
    std::printf("a failed seed draw:\n");
    {
        host_t b(false);
        b.dry = true;
        check(!server_t(b, "psk", 0).ok(), "at start, the server is not ok");
    }
    pair_t p;
    auto c = p.dial();
    downs_t edges(*c);
    check(c->start_receiving() && tr::testing::wait_until_up(*c), "a session");
    p.b.dry = true;
    p.server.reseed();
    for (int i = 0; i < 2; ++i) {
        const auto r = raw_dial(p.server.local_port(), "tracer-noise-v2");
        const auto f = r ? r->frame() : std::nullopt;
        check(r && (!f || f->first == 0x88), "at a reseed, a newcomer is closed unchallenged");
    }
    check(p.server.challenge_counts() == std::pair<std::uint64_t, std::uint64_t>{0, 0} &&
              edges.down == 0,
          "and nothing else is closed");
    p.b.dry = false;
    const auto r = raw_dial(p.server.local_port(), "tracer-noise-v2");
    check(r && r->data().size() == noise::kChallengeBytes &&
              p.server.challenge_counts() == std::pair<std::uint64_t, std::uint64_t>{1, 0},
          "the next draw that succeeds challenges again");
    check(edges.down == 0, "and the session is still up");
}

/** @brief The challenge derivation's known answers (`ws-challenge-derivation`). */
void test_derivation() {
    std::printf("the challenge derivation:\n");
    std::ifstream f(tr::testing::vectors_dir() / "noise" / "ws-challenge-derivation" / "ws.json");
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const auto field = [&](std::string_view k, std::size_t& at) {
        at = s.find("\"" + std::string(k) + "\": \"", at) + k.size() + 5;
        return s.substr(at, s.find('"', at) - at);
    };
    int rows = 0;
    bool same = true;
    for (std::size_t at = s.find("\"rows\""); (at = s.find("\"seed\"", at)) != s.npos; ++rows) {
        const key32_t seed = key(field("seed", at));
        const auto slot = std::uint32_t(std::stoul(field("slot_decimal", at)));
        const auto gen = std::uint32_t(std::stoul(field("gen_decimal", at)));
        const bytes_t want = unhex(field("challenge", at));
        noise::challenge_t got{};
        same = noise::derive_challenge<B>(seed, slot, gen, got) &&
               bytes_t(got.begin(), got.end()) == want && same;
    }
    check(rows == 5 && same, "ws-challenge-derivation: every row");
}

void test_subprotocol() {
    std::printf("the subprotocol:\n");
    vector_server_t s;
    std::string reply;
    check(
        raw_dial(s.link.local_port(), "", &reply) == nullptr && !reply.starts_with("HTTP/1.1 101"),
        "no offer, no upgrade");
    const auto many = raw_dial(s.link.local_port(), "chat, tracer-noise-v2", &reply);
    check(many != nullptr && reply.find(kEcho) != reply.npos, "one of several is selected");
    check(reply.find("xtensions") == reply.npos, "and deflate is declined");
    check(raw_dial(s.link.local_port(), "tracer-noise-v1", &reply) == nullptr,
          "the earlier form's subprotocol is refused at the upgrade");
    for (const std::string& extra :
         {std::string(), std::string("Sec-WebSocket-Protocol: chat\r\n"),
          std::string(kEcho) + "Sec-WebSocket-Extensions: permessage-deflate\r\n"}) {
        raw_listener_t l;
        host_t a(true);
        client_t c(a, "psk", "127.0.0.1", l.port);
        downs_t edges(c);
        check(c.start_receiving(), "a dial");
        const auto peer = l.accept(extra);
        check(!peer->frame() && eventually([&] { return edges.down == 1; }) && edges.up == 0,
              "is closed with no message when the answer is wrong");
    }
}

void test_refusals() {
    std::printf("refused peers:\n");
    for (const bool ik : {false, true}) {
        pair_t p;
        if (ik) p.a.peer = key(kXB);
        p.a.refuse = !ik;  // the responder's key reaches the initiator's verifier either way
        p.b.refuse = ik;
        const auto c = p.dial();
        downs_t edges(*c);
        check(c->start_receiving(), "a dial");
        if (!ik) {
            check(eventually([&] { return edges.down == 1; }) && edges.up == 0 && c->held_refused(),
                  "a dialer whose verifier refuses closes, held refused");
            check(c->count(counter_t::IDENTITY_REFUSED) == 1, "counted");
            continue;
        }
        check(eventually([&] { return p.server.count(counter_t::IDENTITY_REFUSED) == 1; }),
              "a server whose verifier refuses counts it");
        check(p.peers() == 0 && edges.down == 0, "sends nothing and serves nobody");
        (void)p.server.sweep(1000, 0);
        (void)p.server.sweep(1499, 0);
        check(edges.down == 0, "stays silent");
        (void)p.server.sweep(1500, 0);
        check(eventually([&] { return edges.down == 1; }), "and closes at the pending expiry");
        check(p.server.count(counter_t::PENDING_EXPIRED) == 0, "which no handshake reached");
    }
}

void test_deadlines() {
    std::printf("the deadlines:\n");
    {
        raw_listener_t l;
        host_t a(true);
        client_t c(a, "psk", "127.0.0.1", l.port);
        downs_t edges(c);
        check(c.start_receiving(), "a dial");
        const auto peer = l.accept(kEcho);
        peer->write(challenge_frame(vector_frames("ws-handshake-transcript")[0].payload));
        check(peer->data().size() == 73, "sends its first contact after the challenge");
        check(c.sweep(5000, 0) == 6000, "and answers the attempt's deadline");
        check(peer->silent(), "nothing is retransmitted");
        (void)c.sweep(6000, 0);
        check(eventually([&] { return edges.down == 1; }), "which closes the connection");
        const auto f = peer->frame();
        check(f && f->first == 0x88, "with a close frame");
    }
    {
        vector_server_t s;
        s.peer->message(first_message(s.challenge));
        check(!s.peer->data().empty(), "a responder answers");
        (void)s.link.sweep(100, 0);
        (void)s.link.sweep(600, 0);
        const auto f = s.peer->frame();
        check(f && f->first == 0x88 && s.link.count(counter_t::PENDING_EXPIRED) == 1,
              "and closes a handshake never confirmed");
    }
    pair_t p({.attempt = 1000, .pending_expiry = 500, .rekey_after = 100, .reject_after = 300});
    const auto c = p.dial();
    downs_t edges(*c);
    check(c->start_receiving() && eventually([&] { return edges.up == 1; }), "a session");
    (void)c->sweep(1000, 0);
    const std::uint64_t before = p.a.counter;
    (void)c->sweep(1099, 0);
    check(p.a.counter == before, "no rekey before rekey_after");
    (void)c->sweep(1100, 0);
    check(p.a.counter == before + 1, "a rekey at it");
    // The new session dates from its own first sweep, so wait for the promotion.
    check(eventually([&] { return c->sweep(1100, 0) == 1200; }), "the new session is dated afresh");
    check(p.server.replace_psk("other"), "the server's PSK is replaced");
    (void)c->sweep(1200, 0);
    check(eventually([&] { return p.server.count(counter_t::HANDSHAKE_FAILED) == 1; }),
          "a rekey under the old one fails");
    c->send(value_frame("still"));
    check(eventually([&] { return p.at_b.size() == 1; }) && edges.down == 0, "the session goes on");
    (void)c->sweep(1400, 0);
    check(eventually([&] { return edges.down == 1 && p.peers() == 0; }) &&
              c->count(counter_t::EXPIRED) == 1,
          "and ends at reject_after, with its connection");
}

/** @brief A block source that counts, and refuses once told to. */
struct counting_source_t final : tr::mem::block_source_t {
    counting_source_t() noexcept : block_source_t("counting") {}
    void* try_alloc(std::size_t n, std::size_t a) noexcept override {
        if (refuse) return nullptr;
        ++live;
        return ::operator new(n, std::align_val_t(a), std::nothrow);
    }
    void release(void* p, std::size_t /*n*/, std::size_t a) noexcept override {
        --live;
        ++freed;
        ::operator delete(p, std::align_val_t(a));
    }
    std::atomic<int> live{0}, freed{0};
    std::atomic<bool> refuse{false};
};

void test_resources() {
    std::printf("what a connection draws:\n");
    const auto frames = vector_frames("ws-handshake-transcript");
    counting_source_t src;
    host_t b(false);
    b.fixed = key(kEphR);
    {
        tr::net::ws_server_config_t config;
        config.memory.state = &src;
        config.peer_named = true;
        server_t s(b, "psk", 0, config);
        inbox_t inbox(s);
        check(s.ok() && s.start_receiving(), "the server is up");
        const auto good = raw_dial(s.local_port(), "tracer-noise-v2");
        const auto bad = raw_dial(s.local_port(), "tracer-noise-v2");
        const bytes_t good_chal = good->data();
        const bytes_t bad_chal = bad->data();
        const int idle = src.live;
        bytes_t forged = first_message(bad_chal);
        forged.back() ^= std::byte{1};
        bad->message(forged);
        check(eventually([&] { return s.count(counter_t::HANDSHAKE_FAILED) == 1; }) &&
                  src.live == idle && b.asks == 0,
              "nothing before the MAC");
        good->message(first_message(good_chal));
        check(!good->data().empty() && src.live == idle + 2,
              "a session and a handshake slot after it");
        const int before = src.freed;
        good->write(frames[3].bytes);
        check(!good->data().empty() && eventually([&] { return src.freed > before; }),
              "the slot goes back at the confirmation");
        // Served, which draws the session's own state, before the store runs dry.
        check(eventually([&] {
                  int n = 0;
                  s.bus()->enumerate_peers([&](std::string_view) { ++n; });
                  return n == 1;
              }),
              "and the peer is served");
        src.refuse = true;
        bad->message(first_message(bad_chal));
        const auto f = bad->frame();
        check(f && f->first == 0x88, "exhaustion closes the newcomer");
        good->write(frames[4].bytes);
        check(eventually([&] { return inbox.size() == 1; }), "and evicts no one");
        src.refuse = false;
    }
    check(src.live == 0, "everything is returned");
}

void test_build_refusals() {
    std::printf("a link that may not be built:\n");
    host_t b(false);
    check(!server_t(b, "psk", 0, {.max_frame = 65520}).ok(), "max_frame above 65519");
    check(server_t(b, "psk", 0, {.max_frame = 65519}).ok(), "65519 is the most");
    check(!server_t(b, "nobody", 0).ok(), "an unknown PSK");
    host_t never(false, {.attempt = 1000, .pending_expiry = 0});
    check(!server_t(never, "psk", 0).ok(), "a server whose handshakes never expire");
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    test_vector_transcripts();
    test_vector_refusals();
    test_vector_dialer();
    test_pair(true);
    test_pair(false);
    test_rekey_under_load();
    test_replay_and_duplicate();
    test_shared_psk();
    test_reseed();
    test_derivation();
    test_upgrade_order();
    test_storm();
    test_seed_failure();
    test_subprotocol();
    test_refusals();
    test_deadlines();
    test_resources();
    test_build_refusals();
    return tr::testing::summary("noise_ws");
}
