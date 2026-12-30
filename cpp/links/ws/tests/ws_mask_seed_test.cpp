/**
 * @file
 * @brief #2305 — the WS client's masking-key stream is seeded from the platform's `random`
 *        seam once per dial, never from a clock.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * RFC 6455 §5.3 masking only needs keys that vary between connections. The seed used to be a
 * `steady_clock` read mixed with the link's address; it is now one `tr::random_fill` read (#3442)
 * mixed with the address. A raw loopback listener answers the client's Upgrade with a valid 101 and
 * reads the masking key of the first frame the client sends. Two links dialled one after the other,
 * from the same stack frame, usually reuse one address, so the address mix alone cannot tell
 * them apart: different first keys show the entropy read is in the seed.
 *
 * The other cases inject what the seam answers, by wrapping the call it makes on this platform:
 * a fixed seed and a client at a fixed address give one key every time, another seed another
 * key, and a read that fails still dials, on the address alone.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

using tr::testing::check;

/** @brief What the wrapped `getrandom` below does with a read. */
enum class rng_t : std::uint8_t { REAL, FIXED, FAIL };
rng_t rng = rng_t::REAL;
std::uint64_t rng_seed = 0; /**< @brief What a FIXED read answers. */
int rng_reads = 0;          /**< @brief The reads since a case last cleared it. */

}  // namespace

extern "C" ssize_t __real_getrandom(void* buf, std::size_t len, unsigned flags);
extern "C" ssize_t __wrap_getrandom(void* buf, std::size_t len, unsigned flags) {
    ++rng_reads;
    if (rng == rng_t::FAIL) return -1;
    if (rng == rng_t::REAL) return __real_getrandom(buf, len, flags);
    if (len != sizeof(rng_seed)) return -1;
    std::memcpy(buf, &rng_seed, len);
    return static_cast<ssize_t>(len);
}

namespace {

/** @brief What one dial showed the raw listener. */
struct seen_t {
    bool ok = false;                   /**< @brief A 101 went out and a frame header came back. */
    std::array<std::uint8_t, 4> key{}; /**< @brief The first frame's masking key. */
    std::uintptr_t self = 0;           /**< @brief The client object's address. */
};

/** @brief Read until @p want bytes arrived, the peer closed, or the receive timeout hit. */
bool read_exact(int fd, std::span<std::uint8_t> want) {
    std::size_t got = 0;
    while (got < want.size()) {
        const ssize_t n = ::recv(fd, want.data() + got, want.size() - got, 0);
        if (n <= 0) return false;
        got += static_cast<std::size_t>(n);
    }
    return true;
}

/** @brief Accept one client, answer its Upgrade, and read its first frame's masking key. */
void serve_one(int lfd, seen_t& out) {
    const int cfd = ::accept(lfd, nullptr, nullptr);
    if (cfd < 0) return;
    const timeval tv{.tv_sec = 5, .tv_usec = 0};
    ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string req;
    std::array<char, 512> buf{};
    while (req.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(cfd, buf.data(), buf.size(), 0);
        if (n <= 0) break;
        req.append(buf.data(), static_cast<std::size_t>(n));
    }
    constexpr std::string_view kKey = "Sec-WebSocket-Key: ";
    const std::size_t at = req.find(kKey);
    const std::size_t end = at == std::string::npos ? at : req.find("\r\n", at);
    if (end != std::string::npos) {
        const std::string_view key =
            std::string_view(req).substr(at + kKey.size(), end - at - kKey.size());
        const std::string resp = std::string(
                                     "HTTP/1.1 101 Switching Protocols\r\n"
                                     "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                                     "Sec-WebSocket-Accept: ") +
                                 std::string(tr::net::ws::accept_key(key).view()) + "\r\n\r\n";
        std::array<std::uint8_t, 6> head{};  // 2 header bytes + the 4-byte masking key
        out.ok = ::send(cfd, resp.data(), resp.size(), MSG_NOSIGNAL) ==
                     static_cast<ssize_t>(resp.size()) &&
                 read_exact(cfd, head) && (head[1] & 0x80u) != 0;
        for (std::size_t i = 0; i < 4; ++i) out.key[i] = head[2 + i];
    }
    ::close(cfd);
}

/** @brief The one place every dial builds its client, so their addresses are equal. */
std::optional<tr::net::ws_client_transport_t> client_slot;

/** @brief Dial the listener on @p port once and send one frame; the client dies on return. */
void dial_once(int lfd, std::uint16_t port, seen_t& out) {
    std::thread server([lfd, &out] { serve_one(lfd, out); });
    {
        tr::net::ws_client_transport_t& client = client_slot.emplace("127.0.0.1", port);
        out.self = reinterpret_cast<std::uintptr_t>(&client);
        if (client.ok() && client.start_receiving() && tr::testing::wait_until_up(client)) {
            const std::byte one[1] = {std::byte{0x01}};
            client.send(std::span<const std::byte>(one));
        }
        server.join();
        client_slot.reset();
    }
}

/** @brief A loopback listener on an ephemeral port; @p port gets it. */
int listen_raw(std::uint16_t& port) {
    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(lfd >= 0, "raw listener created");
    const int on = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0, "listener bound");
    check(::listen(lfd, 2) == 0, "listener listening");
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    ::getsockname(lfd, reinterpret_cast<sockaddr*>(&bound), &blen);
    port = ntohs(bound.sin_port);
    return lfd;
}

void test_two_dials_get_different_mask_streams(int lfd, std::uint16_t port) {
    std::printf("ws client — two dials get different masking keys:\n");
    rng = rng_t::REAL;
    seen_t a;
    seen_t b;
    dial_once(lfd, port, a);
    dial_once(lfd, port, b);
    check(a.self == b.self, "both clients had one address, so only the read tells them apart");
    check(a.ok && b.ok, "both dials completed the handshake and sent a masked frame");
    check(a.key != b.key, "the two links' first masking keys differ");
}

/** @brief The seed is what the seam answers, read once per dial (#3442). */
void test_the_seed_is_the_seams(int lfd, std::uint16_t port) {
    std::printf("ws client — an injected seed decides the masking key:\n");
    seen_t a;
    seen_t again;
    seen_t other;
    seen_t zero;
    seen_t failed;
    rng = rng_t::FIXED;
    rng_seed = 0x5A5A;
    rng_reads = 0;
    dial_once(lfd, port, a);
    check(a.ok && rng_reads == 1, "a dial reads the seam once");
    dial_once(lfd, port, again);
    check(again.ok && again.key == a.key, "the same seed gives the same key");
    rng_seed = 0xA5A5;
    dial_once(lfd, port, other);
    check(other.ok && other.key != a.key, "another seed gives another key");
    rng_seed = 0;
    dial_once(lfd, port, zero);
    rng = rng_t::FAIL;
    dial_once(lfd, port, failed);
    check(failed.ok && failed.key == zero.key,
          "a read that fails still dials, on the address alone");
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    std::uint16_t port = 0;
    const int lfd = listen_raw(port);
    test_two_dials_get_different_mask_streams(lfd, port);
    test_the_seed_is_the_seams(lfd, port);
    ::close(lfd);
    return tr::testing::summary("ws_mask_seed");
}
