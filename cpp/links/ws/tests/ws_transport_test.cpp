/**
 * @file
 * @brief #54 — transport_ws SERVER socket-layer tests.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A ws_server_transport_t binds an
 * ephemeral localhost port; the test drives it with a raw TCP client: send a
 * correct RFC 6455 Upgrade request, verify the 101 response carries the right
 * Sec-WebSocket-Accept (cross-checked with ws::accept_key), then (a) send a
 * MASKED client BINARY frame and assert the transport_t receiver got exactly the
 * payload, and (b) call server.send() and assert the client reads back a server
 * BINARY frame ws::decode_frame()s to those bytes. Built under TSan (recv thread
 * + receiver handoff) and ASan+UBSan.
 *
 * A second test wires a ws_client_transport_t into a ws_server_transport_t and
 * asserts a full round trip (client.send → server receiver, server.send → client
 * receiver) — the real integration test for the dial-out (client) half (#54).
 *
 * The last group inverts the roles: a raw socket acts as a HOSTILE SERVER and our
 * ws_client_transport_t dials it, which is the only way to reach the client's own control-frame
 * reply and teardown paths over a socket (#1010).
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "libtracer/common/egress.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "link_edge_log.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

using namespace std::chrono_literals;
namespace ws = tr::net::ws;

using tr::testing::check;

/**
 * @brief Connect a raw TCP client to 127.0.0.1:port.
 *
 * Returns the fd, or -1.
 */
int tcp_connect(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void write_str(int fd, std::string_view s) {
    std::size_t off = 0;
    while (off < s.size()) {
        const ssize_t n = ::send(fd, s.data() + off, s.size() - off, 0);
        if (n <= 0) return;
        off += static_cast<std::size_t>(n);
    }
}

/**
 * @brief Write every byte of @p b to @p fd.
 *
 * `MSG_NOSIGNAL` is load-bearing here, not hygiene: the §5.5 client vectors below make the
 * transport under test FAIL the connection mid-write, so the peer really does vanish under
 * this loop, and the default `send` would take the process down with SIGPIPE.
 */
void write_bytes(int fd, std::span<const std::byte> b) {
    std::size_t off = 0;
    while (off < b.size()) {
        const ssize_t n = ::send(fd, b.data() + off, b.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return;
        off += static_cast<std::size_t>(n);
    }
}

/**
 * @brief Read up to `cap` bytes with a per-read poll timeout; stops when `done(buf)` is true or the
 *        deadline passes.
 *
 * Keeps the test deterministic. @p closed (when given) reports that the PEER went away
 * during the window — an orderly FIN (`recv` == 0) or a reset (`recv` < 0), which are the
 * two shapes a `teardown_peer` on the other end can take depending on whether bytes were
 * still queued for it. A budget that simply expires leaves it untouched.
 */
template <typename Done>
std::vector<std::byte> read_until(int fd, Done done, std::chrono::milliseconds budget,
                                  bool* closed = nullptr) {
    std::vector<std::byte> buf;
    std::array<std::byte, 1024> chunk;
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!done(buf) && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 50) <= 0) continue;
        const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (n <= 0) {
            if (closed != nullptr) *closed = true;
            break;
        }
        buf.insert(buf.end(), chunk.data(), chunk.data() + n);
    }
    return buf;
}

/**
 * @brief Build a MASKED client→server frame (RFC 6455 §5.3): FIN=1, given opcode, the MASK bit set
 *        with a 4-byte key, payload XOR-masked.
 *
 * Small payloads only (<126).
 */
std::vector<std::byte> masked_client_frame(ws::opcode_t op, std::span<const std::byte> payload,
                                           std::array<std::uint8_t, 4> mask, bool fin = true) {
    std::vector<std::byte> out;
    out.push_back(static_cast<std::byte>((fin ? 0x80u : 0x00u) | static_cast<std::uint8_t>(op)));
    out.push_back(
        static_cast<std::byte>(0x80u | static_cast<std::uint8_t>(payload.size())));  // MASK=1
    for (std::uint8_t m : mask) out.push_back(static_cast<std::byte>(m));
    for (std::size_t i = 0; i < payload.size(); ++i) {
        out.push_back(
            static_cast<std::byte>(std::to_integer<std::uint8_t>(payload[i]) ^ mask[i % 4]));
    }
    return out;
}

/**
 * @brief Drive the RFC 6455 opening handshake on a raw client fd.
 *
 * Returns true on 101.
 */
bool raw_handshake(int cfd) {
    const std::string client_key = "dGhlIHNhbXBsZSBub25jZQ==";
    std::string upgrade =
        "GET / HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: ";
    upgrade += client_key;
    upgrade += "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    write_str(cfd, upgrade);
    const auto resp_bytes = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                       .find("\r\n\r\n") != std::string_view::npos;
        },
        2s);
    const std::string resp(reinterpret_cast<const char*>(resp_bytes.data()), resp_bytes.size());
    return resp.find("101 Switching Protocols") != std::string::npos;
}

/**
 * @brief A peer is OPEN to senders the instant its `101` is on the wire — the handshake
 *        window is closed, proven by holding it open rather than by racing for it.
 *
 * `ws_server_transport_t::on_readable` writes the `101 Switching Protocols` response and
 * then opens the session (its egress, then `open = true`) before this hook runs (#2144).
 * Open it after the hook instead and there is a window in which the peer has already read the
 * response — so it believes the connection is up — while every `send` still skips the slot as
 * not-open and the frame goes nowhere. In production that window is a few instructions and shows up
 * only as an occasional lost first frame (it went from 0/40 to 1/40 the moment #848 made the server
 * egress fast enough to reach `send` inside it), which is exactly the kind of fix a racing test
 * cannot pin.
 *
 * So this test does not race: `detail::ws_peer_published_hook_t::hook` PARKS the server's poll
 * thread at the instant after the response write, the test does its whole `send` inside that
 * parked window, and only then releases it. With the session opened first the send lands
 * and the client decodes the frame; with the open moved after the hook, the identical sequence
 * reads an empty socket until the budget expires. Deterministic in both directions.
 */
void test_peer_open_before_response_is_readable() {
    std::printf("transport_ws server — a peer is open to senders the instant its 101 lands:\n");

    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "listen socket bound");

    // The parked window. `reached` is set on the server's poll thread; `released` is set by
    // this thread once its send has been made.
    std::mutex m;
    std::condition_variable cv;
    bool reached = false;
    bool released = false;
    bool armed = true;  // one-shot: later peers (none here) must not park
    struct hook_state_t {
        std::mutex* m;
        std::condition_variable* cv;
        bool* reached;
        bool* released;
        bool* armed;
    };
    static hook_state_t s_state{};  // the hook is a plain function pointer: no capture
    s_state = hook_state_t{&m, &cv, &reached, &released, &armed};

    /** @brief Clears the seam however this test leaves. */
    struct hook_guard_t {
        ~hook_guard_t() { tr::net::detail::ws_peer_published_hook_t::hook = nullptr; }
    } const guard;

    tr::net::detail::ws_peer_published_hook_t::hook = [] {
        std::unique_lock lock(*s_state.m);
        if (!*s_state.armed) return;
        *s_state.armed = false;
        *s_state.reached = true;
        s_state.cv->notify_all();
        // Park the handshake here until the test has sent. Bounded so a broken build fails
        // the assertions rather than hanging the suite.
        s_state.cv->wait_for(lock, 5s, [] { return *s_state.released; });
    };

    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client connected + 101 handshake");

    {
        std::unique_lock lock(m);
        check(cv.wait_for(lock, 2s, [&] { return reached; }),
              "the server reached the instant just past the 101 write");
    }

    // The whole send happens INSIDE the parked window: nothing but the publish-under-lock
    // can make this frame reach the peer.
    const std::array<std::byte, 4> payload{std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE},
                                           std::byte{0xEF}};
    server.send(std::span<const std::byte>(payload));

    {
        const std::lock_guard lock(m);
        released = true;
    }
    cv.notify_all();

    auto got = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            auto copy = b;  // the decoder unmasks in place
            return ws::decode_frame(copy).has_value();
        },
        2s);
    const auto dec = ws::decode_frame(got);
    check(dec.has_value(), "the frame sent in that instant REACHED the peer");
    if (dec)
        check(dec->first.payload.size() == payload.size() &&
                  std::memcmp(dec->first.payload.data(), payload.data(), payload.size()) == 0,
              "and it is byte-identical to what was sent");

    ::close(cfd);
}

/**
 * @brief A fragmented message reaches the OWNING sink as the rope its fragments already are — one
 *        owning link per fragment, chained, never memcpy'd flat (ADR-0053 §5) — with an interleaved
 *        control frame (PING) handled mid-message per RFC 6455.
 */
void test_fragmented_message_rope() {
    std::printf("transport_ws server — fragmented message -> rope (ADR-0053):\n");

    // The promise + named receiver lambda live BEFORE the transport: the slot
    // binds the callable by address, and the server dtor joins the recv thread.
    std::promise<tr::view::rope_t> got;
    auto fut = got.get_future();
    auto rope_rx = [&](tr::view::rope_t msg) { got.set_value(std::move(msg)); };
    tr::net::ws_server_transport_t server(0);
    check(server.ok() && server.delivers_ropes(), "server up; delivers_ropes() is true");

    server.set_rope_receiver(rope_rx);

    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client connected + 101 handshake");

    const std::array<std::uint8_t, 4> mask{0x37, 0xFA, 0x21, 0x3D};
    const auto part = [](const char* t) {
        std::vector<std::byte> v(std::strlen(t));
        std::memcpy(v.data(), t, v.size());
        return v;
    };
    const auto p1 = part("AAAA"), p2 = part("BBB"), p3 = part("CC");
    write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, p1, mask, /*fin=*/false));
    write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, p2, mask, /*fin=*/false));
    // A control frame MAY be injected in the middle of a fragmented message
    // (RFC 6455 §5.4) — it must not disturb the assembly.
    write_bytes(cfd, masked_client_frame(ws::opcode_t::PING, p3, mask));
    write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, p3, mask, /*fin=*/true));

    const bool arrived = fut.wait_for(2s) == std::future_status::ready;
    check(arrived, "one completed message delivered to the rope sink");
    if (arrived) {
        const tr::view::rope_t msg = fut.get();
        check(msg.link_count() == 3, "one owning link per fragment (chained, not flattened)");
        check(msg.total_length() == 9, "total length == sum of fragments");
        std::vector<std::byte> flat;
        msg.walk(
            [&](std::span<const std::byte> sp) { flat.insert(flat.end(), sp.begin(), sp.end()); });
        check(flat.size() == 9 && std::memcmp(flat.data(), "AAAABBBCC", 9) == 0,
              "reassembled bytes are byte-exact");
    }
    ::close(cfd);
}

/**
 * @brief The same fragmented message on the SPAN tier: delivered once, byte-exact (the borrowed
 *        tier pays the single flatten inside the transport).
 */
void test_fragmented_message_span() {
    std::printf("transport_ws server — fragmented message -> span tier:\n");

    std::promise<std::vector<std::byte>> got;
    auto fut = got.get_future();
    auto rx = [&](std::span<const std::byte> f) {
        got.set_value(std::vector<std::byte>(f.begin(), f.end()));
    };
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "server up");

    server.set_receiver(rx);

    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client connected + 101 handshake");

    const std::array<std::uint8_t, 4> mask{0x11, 0x22, 0x33, 0x44};
    const std::array<std::byte, 3> a{std::byte{1}, std::byte{2}, std::byte{3}};
    const std::array<std::byte, 2> b{std::byte{4}, std::byte{5}};
    write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, a, mask, /*fin=*/false));
    write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, b, mask, /*fin=*/true));

    const bool arrived = fut.wait_for(2s) == std::future_status::ready;
    check(arrived, "one completed message delivered to the span sink");
    if (arrived) {
        const auto r = fut.get();
        const std::array<std::byte, 5> want{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                                            std::byte{5}};
        check(r.size() == 5 && std::memcmp(r.data(), want.data(), 5) == 0,
              "span delivery is byte-exact (single flatten inside the transport)");
    }
    ::close(cfd);
}

/**
 * @brief #1060 — a RESERVED data frame injected BETWEEN two fragments FAILS the connection
 *        instead of being stepped over while the assembler stitches around it.
 *
 * The consequence the transports' `default:` arm hid. Reassembly state is touched only in the
 * `BINARY`/`CONT` arm, so a reserved frame — sorted as DATA by `is_control_opcode`, hence
 * subject to no decoder rule at all before this — was dropped with `assembling` untouched and
 * the two halves were joined as though nothing had arrived between them. RFC 6455 §5.4 permits
 * exactly one thing to be interleaved into a fragmented message, a CONTROL frame, and
 * `test_fragmented_message_rope` above pins that a PING still may be.
 *
 * The second assertion is what makes this vector about FRAGMENTATION rather than a third copy
 * of the plain reserved-opcode case: with the §5.2 clause ablated the connection stays up AND
 * `12` + `345` is delivered as one 5-byte message, so both assertions redden together.
 */
void test_reserved_frame_between_fragments_fails_the_connection() {
    std::printf("transport_ws server — a reserved frame between two fragments fails it (#1060):\n");

    std::promise<std::vector<std::byte>> got;
    auto fut = got.get_future();
    auto rx = [&](std::span<const std::byte> f) {
        got.set_value(std::vector<std::byte>(f.begin(), f.end()));
    };
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "server up");
    server.set_receiver(rx);

    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client connected + 101 handshake");

    const std::array<std::uint8_t, 4> mask{0x11, 0x22, 0x33, 0x44};
    const std::array<std::byte, 2> head{std::byte{1}, std::byte{2}};
    const std::array<std::byte, 3> tail{std::byte{3}, std::byte{4}, std::byte{5}};
    const std::array<std::byte, 2> junk{std::byte{0x5A}, std::byte{0x5A}};
    write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, head, mask, /*fin=*/false));
    // Opcode 0x3: reserved, non-control, and otherwise IMPECCABLE — FIN set, masked, two
    // payload bytes, far inside both §5.5's bound and the receive cap.
    write_bytes(cfd, masked_client_frame(static_cast<ws::opcode_t>(0x3), junk, mask));
    write_bytes(cfd, masked_client_frame(ws::opcode_t::CONT, tail, mask, /*fin=*/true));

    bool closed = false;
    auto back = read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 2s, &closed);
    const std::vector<std::byte> want{std::byte{0x88}, std::byte{2}, std::byte{0x03},
                                      std::byte{0xEA}};
    check(back == want && closed, "only a CLOSE with 1002 came back, and the server FAILED it");
    check(fut.wait_for(500ms) != std::future_status::ready,
          "the fragments were NOT stitched around the reserved frame");
    check(server.drop_stats().malformed_rx == 1,
          "the reserved frame was COUNTED as malformed, exactly once");
    ::close(cfd);
}

void test_handshake_and_frames() {
    std::printf("transport_ws server — handshake + masked recv + server send:\n");

    std::promise<std::vector<std::byte>> got;
    auto fut = got.get_future();
    auto rx = [&](std::span<const std::byte> f) {
        got.set_value(std::vector<std::byte>(f.begin(), f.end()));
    };
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "listen socket bound");
    const std::uint16_t port = server.local_port();
    check(port != 0, "ephemeral port resolved");

    server.set_receiver(rx);

    const int cfd = tcp_connect(port);
    check(cfd >= 0, "raw TCP client connected");

    // --- Opening handshake ---
    const std::string client_key = "dGhlIHNhbXBsZSBub25jZQ==";  // RFC 6455 §1.3 example
    std::string upgrade =
        "GET / HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: ";
    upgrade += client_key;
    upgrade += "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    write_str(cfd, upgrade);

    const auto resp_bytes = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                       .find("\r\n\r\n") != std::string_view::npos;
        },
        2s);
    const std::string resp(reinterpret_cast<const char*>(resp_bytes.data()), resp_bytes.size());
    check(resp.find("101 Switching Protocols") != std::string::npos, "got 101 Switching Protocols");
    check(resp.find("Upgrade: websocket") != std::string::npos, "response has Upgrade: websocket");
    check(resp.find("Connection: Upgrade") != std::string::npos,
          "response has Connection: Upgrade");
    const std::string expect_accept(ws::accept_key(client_key).view());
    check(resp.find("Sec-WebSocket-Accept: " + expect_accept) != std::string::npos,
          "Sec-WebSocket-Accept matches ws::accept_key");

    // --- (a) client → server: a MASKED BINARY frame carrying TLV bytes ---
    const std::array<std::byte, 5> tlv{std::byte{0x01}, std::byte{0x07}, std::byte{0xDE},
                                       std::byte{0xAD}, std::byte{0xBE}};
    const std::array<std::uint8_t, 4> mask{0x37, 0xFA, 0x21, 0x3D};
    const auto frame = masked_client_frame(ws::opcode_t::BINARY, tlv, mask);
    write_bytes(cfd, frame);

    const bool arrived = fut.wait_for(2s) == std::future_status::ready;
    check(arrived, "server receiver fired on inbound BINARY frame");
    if (arrived) {
        const auto r = fut.get();
        check(r.size() == tlv.size() && std::memcmp(r.data(), tlv.data(), tlv.size()) == 0,
              "unmasked payload matches the sent TLV bytes");
    }

    // --- (b) server → client: server.send() produces an unmasked BINARY frame ---
    const std::array<std::byte, 4> out_tlv{std::byte{0x01}, std::byte{0x02}, std::byte{0xCA},
                                           std::byte{0xFE}};
    server.send(out_tlv);

    auto srv_bytes = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            auto copy = b;  // the decoder unmasks in place
            return ws::decode_frame(copy).has_value();
        },
        2s);
    auto decoded = ws::decode_frame(srv_bytes);
    check(decoded.has_value(), "client decoded a server frame");
    if (decoded) {
        const auto& f = decoded->first;
        check(f.op == ws::opcode_t::BINARY, "server frame is BINARY");
        check(f.payload.size() == out_tlv.size() &&
                  std::memcmp(f.payload.data(), out_tlv.data(), out_tlv.size()) == 0,
              "server BINARY payload matches server.send() bytes");
    }

    ::close(cfd);
}

/**
 * @brief Zero-copy scatter-gather egress: server.send(iov) with the payload split into N spans
 *        round-trips to a connected client identically to a flat server.send(span).
 *
 * The server→client path is UNMASKED (RFC 6455 §5.1), so the override rides the frame header ahead
 * of the payload spans with no flatten copy. The client decodes an ordinary unmasked BINARY frame;
 * the reassembled payload must be byte-identical whether the server gathered it from spans or wrote
 * it flat. A 200-byte payload forces the 126 + u16-BE extended-length header, so the shared
 * encode_frame_header helper is exercised on both paths.
 */
void test_scatter_gather_send() {
    std::printf("transport_ws server — scatter-gather send(iov) zero-copy egress:\n");

    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "listen socket bound");
    const std::uint16_t port = server.local_port();

    const int cfd = tcp_connect(port);
    check(cfd >= 0 && raw_handshake(cfd), "raw client connected + 101 handshake");

    // A payload deliberately > 125 bytes so the frame header takes the 126 + u16-BE
    // extended-length form; split into four uneven spans — the "rope" a router gathers.
    std::vector<std::byte> payload(200);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::byte>((i * 7 + 1) & 0xFF);
    const std::array<std::size_t, 4> cut{40, 55, 5, 100};  // sums to 200
    std::vector<std::span<const std::byte>> spans;
    std::size_t off = 0;
    for (std::size_t c : cut) {
        spans.emplace_back(payload.data() + off, c);
        off += c;
    }

    // --- (a) scatter-gather send: the four spans emit as ONE server frame ---
    server.send(std::span<const std::span<const std::byte>>(spans));
    auto sg_bytes = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            auto copy = b;  // the decoder unmasks in place
            return ws::decode_frame(copy).has_value();
        },
        2s);
    auto sg = ws::decode_frame(sg_bytes);
    check(sg.has_value(), "client decoded the scatter-gather server frame");
    if (sg) {
        check(sg->first.op == ws::opcode_t::BINARY, "scatter-gather frame is BINARY");
        check(sg->first.payload.size() == payload.size() &&
                  std::memcmp(sg->first.payload.data(), payload.data(), payload.size()) == 0,
              "scatter-gather payload == the gathered spans concatenated");
    }

    // --- (b) flat send of the SAME payload: byte-identical reassembly ---
    server.send(std::span<const std::byte>(payload));
    auto flat_bytes = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            auto copy = b;  // the decoder unmasks in place
            return ws::decode_frame(copy).has_value();
        },
        2s);
    auto flat = ws::decode_frame(flat_bytes);
    check(flat.has_value(), "client decoded the flat server frame");
    if (sg && flat)
        check(std::ranges::equal(flat->first.payload, sg->first.payload),
              "flat send and scatter-gather send reassemble to identical bytes");

    ::close(cfd);
}

/**
 * @brief Two real transport_t endpoints over a live WS connection: a ws_server_transport_t and a
 *        ws_client_transport_t dialing into it.
 *
 * Asserts a FULL round trip — the
 * client's MASKED BINARY frame surfaces at the server's receiver as exact bytes,
 * and the server's UNMASKED BINARY frame surfaces at the client's receiver as
 * exact bytes. Deterministic via futures with a deadline. This is the real
 * integration test for the dial-out (client) half (#54).
 */
void test_client_server_roundtrip() {
    std::printf("transport_ws client <-> server — full round trip:\n");

    std::promise<std::vector<std::byte>> srv_got;
    auto srv_fut = srv_got.get_future();
    auto srv_rx = [&](std::span<const std::byte> f) {
        srv_got.set_value(std::vector<std::byte>(f.begin(), f.end()));
    };
    std::promise<std::vector<std::byte>> cli_got;
    auto cli_fut = cli_got.get_future();
    auto cli_rx = [&](std::span<const std::byte> f) {
        cli_got.set_value(std::vector<std::byte>(f.begin(), f.end()));
    };

    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "server listen socket bound");
    const std::uint16_t port = server.local_port();
    check(port != 0, "ephemeral port resolved");

    server.set_receiver(srv_rx);

    tr::net::ws_client_transport_t client("127.0.0.1", port);
    client.start_receiving();
    check(client.ok() && tr::testing::wait_until_up(client),
          "client connected + 101 Sec-WebSocket-Accept verified");

    client.set_receiver(cli_rx);

    // --- client → server: client.send() emits a MASKED BINARY frame ---
    const std::array<std::byte, 5> c2s{std::byte{0x01}, std::byte{0x07}, std::byte{0xDE},
                                       std::byte{0xAD}, std::byte{0xBE}};
    client.send(c2s);
    const bool got_at_server = srv_fut.wait_for(2s) == std::future_status::ready;
    check(got_at_server, "server receiver fired on client.send()");
    if (got_at_server) {
        const auto r = srv_fut.get();
        check(r.size() == c2s.size() && std::memcmp(r.data(), c2s.data(), c2s.size()) == 0,
              "server got the exact bytes client.send() emitted");
    }

    // --- server → client: server.send() emits an UNMASKED BINARY frame ---
    const std::array<std::byte, 4> s2c{std::byte{0x01}, std::byte{0x02}, std::byte{0xCA},
                                       std::byte{0xFE}};
    server.send(s2c);
    const bool got_at_client = cli_fut.wait_for(2s) == std::future_status::ready;
    check(got_at_client, "client receiver fired on server.send()");
    if (got_at_client) {
        const auto r = cli_fut.get();
        check(r.size() == s2c.size() && std::memcmp(r.data(), s2c.data(), s2c.size()) == 0,
              "client got the exact bytes server.send() emitted");
    }
}

/** @brief A collecting span sink with a deadline wait (multi-shot, unlike a promise). */
struct frame_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::vector<std::byte>> frames;

    /** @brief The receiver callable (bound by address via set_receiver(F&)). */
    void operator()(std::span<const std::byte> f) {
        {
            const std::lock_guard lock(m);
            frames.emplace_back(f.begin(), f.end());
        }
        cv.notify_all();
    }
    /** @brief True once at least @p n frames arrived before @p timeout. */
    bool wait_count(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= n; });
    }
};

/** @brief The peer-named sink: records the HANDLE each frame carried and the NAME it
 *         resolves back to through the seam's own `peer_name` (#1294). */
struct peer_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::pair<std::string, std::vector<std::byte>>> frames;
    /** @brief The link the handle is resolved against; set before frames flow. */
    tr::net::bus_link_t* bus = nullptr;

    /** @brief The peer-named receiver callable (bound by address). */
    void operator()(tr::net::peer_handle_t peer, std::span<const std::byte> f) {
        std::array<char, tr::net::kPeerNameChars> scratch{};
        const std::string_view name =
            bus != nullptr ? bus->peer_name(peer, scratch) : std::string_view{};
        {
            const std::lock_guard lock(m);
            frames.emplace_back(std::string(name), std::vector<std::byte>(f.begin(), f.end()));
        }
        cv.notify_all();
    }
    /** @brief True once at least @p n frames arrived before @p timeout. */
    bool wait_count(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return frames.size() >= n; });
    }
};

/**
 * @brief #362 — the multi-peer server: two concurrent clients, peer-named inbound
 *        delivery through the bus_link_t facet, broadcast send, a DIRECTED
 *        peer_link send reaching exactly one peer, and live peer enumeration
 *        tracking a departure.
 */
void test_multi_peer_bus() {
    std::printf("transport_ws server — multi-peer (#362, bus facet):\n");

    // Sinks live BEFORE the transports (the file's destruction-order idiom):
    // every transport joins its recv thread before the sink it delivers to dies.
    peer_sink_t srv_sink;
    frame_sink_t a_sink;
    frame_sink_t b_sink;

    tr::net::ws_server_transport_t server(0, {.peer_named = true});
    check(server.ok(), "listen socket bound");
    const std::uint16_t port = server.local_port();
    check(server.bus() != nullptr, "peer_named server exposes the bus_link_t facet (ADR-0044)");
    srv_sink.bus = server.bus();
    server.bus()->set_peer_receiver(srv_sink);

    tr::net::ws_client_transport_t a("127.0.0.1", port);
    a.set_receiver(a_sink);
    a.start_receiving();
    std::optional<tr::net::ws_client_transport_t> b;
    b.emplace("127.0.0.1", port);
    b->set_receiver(b_sink);
    b->start_receiving();
    check(a.ok() && b->ok() && tr::testing::wait_until_up(a) && tr::testing::wait_until_up(*b),
          "TWO clients connected concurrently (listen(fd,1) era over)");

    // --- inbound: each client's frame arrives tagged with a DISTINCT peer name ---
    const std::array<std::byte, 2> pa{std::byte{0x01}, std::byte{0xA1}};
    const std::array<std::byte, 2> pb{std::byte{0x01}, std::byte{0xB1}};
    a.send(pa);
    b->send(pb);
    check(srv_sink.wait_count(2, 2s), "server got both clients' frames");
    std::string name_a;
    {
        const std::lock_guard lock(srv_sink.m);
        check(srv_sink.frames[0].first != srv_sink.frames[1].first,
              "the two deliveries carry two distinct peer names");
        for (const auto& [peer, bytes] : srv_sink.frames)
            if (bytes == std::vector<std::byte>(pa.begin(), pa.end())) name_a = peer;
    }
    check(!name_a.empty(), "client a's frame is identifiable by its peer tag");

    // --- enumeration: both peers audible ---
    std::size_t n_peers = 0;
    server.bus()->enumerate_peers([&](std::string_view) { ++n_peers; });
    check(n_peers == 2, "enumerate_peers lists both open peers");

    // --- broadcast: the flat send() reaches every open peer ---
    const std::array<std::byte, 2> bc{std::byte{0x01}, std::byte{0xCC}};
    server.send(bc);
    check(a_sink.wait_count(1, 2s) && b_sink.wait_count(1, 2s),
          "flat server.send() broadcast to both clients");

    // --- directed: peer_link(name)->send() reaches exactly that peer ---
    tr::net::transport_t* const link_a = server.bus()->peer_link(name_a);
    check(link_a != nullptr, "peer_link resolves client a's name");
    const std::array<std::byte, 2> da{std::byte{0x01}, std::byte{0xDA}};
    if (link_a != nullptr) link_a->send(da);
    check(a_sink.wait_count(2, 2s), "directed send reached client a");
    check(!b_sink.wait_count(2, std::chrono::milliseconds(300)),
          "directed send did NOT reach client b");

    // --- departure: closing b frees its slot; enumeration tracks it ---
    b.reset();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    std::size_t live = 2;
    while (std::chrono::steady_clock::now() < deadline) {
        live = 0;
        server.bus()->enumerate_peers([&](std::string_view) { ++live; });
        if (live == 1) break;
        std::this_thread::sleep_for(20ms);
    }
    check(live == 1, "departed peer left enumeration (slot recycled)");
    check(server.bus()->peer_link(name_a) != nullptr, "surviving peer still resolves");

    // --- #426 / ADR-0073 §2: peer names are the routable `p<slot>~<gen>` fallback ---
    // The old `<ip>:<port>` name contained two reserved characters, so a peer was
    // enumerable but unaddressable, and the delivery tag TAINTED the accumulated
    // return route. Every name must now pass THE segment predicate (fails before
    // the rename), and be exactly the slot spelling.
    {
        bool all_legal = true;
        std::vector<std::string> names;
        server.bus()->enumerate_peers([&](std::string_view p) {
            names.emplace_back(p);
            if (!tr::graph::valid_segment(p)) all_legal = false;
        });
        check(all_legal, "every enumerated peer name is a legal path segment (#426)");
        check(!names.empty() && tr::testing::is_session_name(names[0]),
              "the fallback name is the p<slot>~<gen> spelling");
        check(tr::testing::is_session_name(name_a) &&
                  (name_a.starts_with("p0~") || name_a.starts_with("p1~")),
              "the DELIVERY TAG is the p<slot>~<gen> name (the return route is addressable)");
    }

    // --- slot recycling: a new session lands in the freed slot under a FRESH name ---
    std::optional<tr::net::ws_client_transport_t> c;
    c.emplace("127.0.0.1", port);
    c->start_receiving();
    frame_sink_t c_sink;
    c->set_receiver(c_sink);
    check(c->ok() && tr::testing::wait_until_up(*c), "third client connected after the departure");
    const std::array<std::byte, 2> pc{std::byte{0x01}, std::byte{0xC1}};
    c->send(pc);
    check(srv_sink.wait_count(3, 2s), "server got the third client's frame");
    {
        const std::lock_guard lock(srv_sink.m);
        const auto& [peer, bytes] = srv_sink.frames.back();
        const bool p_form = tr::testing::is_session_name(peer);
        check(bytes == std::vector<std::byte>(pc.begin(), pc.end()) && p_form,
              "the new session delivers under a p<slot>~<gen> name");
        check(peer != name_a, "…and it is not the surviving peer's name (directedness held)");
    }
}

/**
 * @brief Dial @p port and wait for the server's verdict: true once the `101` brings the link up,
 *        false once a refusal brings it down or none came. The handshake runs on the wait
 *        (#2857), so a refusal is a link-down, not a constructor that failed.
 */
bool admitted(std::uint16_t port) {
    std::atomic<int> verdict{0};  // 1 = up, 2 = down; the first edge decides
    tr::net::ws_client_transport_t c("127.0.0.1", port);
    c.set_link_state_notifier(
        [](void* ctx, bool up) {
            int none = 0;
            static_cast<std::atomic<int>*>(ctx)->compare_exchange_strong(none, up ? 1 : 2);
        },
        &verdict);
    if (!c.ok() || !c.start_receiving()) return false;
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (verdict.load() == 0 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(1ms);
    return verdict.load() == 1;
}

/** @brief #362 — the max_peers deployment cap: a peer beyond it is refused cleanly,
 *         and a departure frees the slot for the next connection. */
void test_max_peers_cap() {
    std::printf("transport_ws server — max_peers admission cap (#362):\n");

    tr::net::ws_server_transport_t server(0, {.max_peers = 1});
    check(server.ok(), "capped server bound");
    const std::uint16_t port = server.local_port();

    std::optional<tr::net::ws_client_transport_t> a;
    a.emplace("127.0.0.1", port);
    a->start_receiving();
    check(a->ok() && tr::testing::wait_until_up(*a), "first client admitted");

    check(!admitted(port), "second client refused cleanly at the cap (handshake never completes)");

    a.reset();  // departure frees the slot...
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    bool readmitted = false;
    while (!readmitted && std::chrono::steady_clock::now() < deadline) {
        readmitted = admitted(port);
        if (!readmitted) std::this_thread::sleep_for(50ms);
    }
    check(readmitted, "...and the next client is admitted into the recycled slot");
}

/** @brief #374 — close_peer tears down exactly one named peer, recycling its slot
 *         precisely as a remote FIN would: the survivor stays resolvable, an unknown
 *         name is refused, and a fresh client is admitted into the freed slot. */
void test_close_peer() {
    std::printf("transport_ws server — single-peer close_peer (#374):\n");

    peer_sink_t srv_sink;
    frame_sink_t a_sink;
    frame_sink_t b_sink;

    tr::net::ws_server_transport_t server(0, {.max_peers = 2, .peer_named = true});
    check(server.ok(), "listen socket bound");
    const std::uint16_t port = server.local_port();
    srv_sink.bus = server.bus();
    server.bus()->set_peer_receiver(srv_sink);

    tr::net::ws_client_transport_t a("127.0.0.1", port);
    a.set_receiver(a_sink);
    a.start_receiving();
    std::optional<tr::net::ws_client_transport_t> b;
    b.emplace("127.0.0.1", port);
    b->set_receiver(b_sink);
    b->start_receiving();
    check(a.ok() && b->ok() && tr::testing::wait_until_up(a) && tr::testing::wait_until_up(*b),
          "two clients connected");

    // Drive one frame each so the server learns both peer names.
    const std::array<std::byte, 2> pa{std::byte{0x01}, std::byte{0xA1}};
    const std::array<std::byte, 2> pb{std::byte{0x01}, std::byte{0xB1}};
    a.send(pa);
    b->send(pb);
    check(srv_sink.wait_count(2, 2s), "server got both clients' frames");
    std::string name_a;
    std::string name_b;
    {
        const std::lock_guard lock(srv_sink.m);
        for (const auto& [peer, bytes] : srv_sink.frames) {
            if (bytes == std::vector<std::byte>(pa.begin(), pa.end())) name_a = peer;
            if (bytes == std::vector<std::byte>(pb.begin(), pb.end())) name_b = peer;
        }
    }
    check(!name_a.empty() && !name_b.empty(), "both peers identifiable by tag");

    std::size_t n_peers = 0;
    server.bus()->enumerate_peers([&](std::string_view) { ++n_peers; });
    check(n_peers == 2, "enumerate_peers lists both open peers");

    // Close b via the bus facet; its slot recycles asynchronously (one poll bound).
    check(server.bus()->close_peer(name_b), "close_peer(name_b) reports the peer was closed");
    std::size_t live = 0;
    server.bus()->enumerate_peers([&](std::string_view) { ++live; });
    check(live == 1, "close_peer unlists the peer at once, before its teardown (#2970)");
    // The teardown un-names the slot, after which the name resolves to nothing.
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline &&
           server.bus()->peer_link(name_b) != nullptr)
        std::this_thread::sleep_for(20ms);
    check(server.bus()->peer_link(name_a) != nullptr, "surviving peer still resolves");
    check(server.bus()->peer_link(name_b) == nullptr, "closed peer no longer resolves");
    check(!server.bus()->close_peer("0.0.0.0:1"), "close_peer of an unknown name returns false");

    // A fresh client is admitted into the recycled slot (proves it freed like a FIN,
    // under max_peers=2 with one survivor still occupying a slot).
    const auto rd = std::chrono::steady_clock::now() + 2s;
    bool readmitted = false;
    while (!readmitted && std::chrono::steady_clock::now() < rd) {
        readmitted = admitted(port);
        if (!readmitted) std::this_thread::sleep_for(50ms);
    }
    check(readmitted, "a new client is admitted into the recycled slot");

    b.reset();
}

/**
 * @brief What a flat server's `inbound_peer()` answered, read on its own poll thread: once
 *        inside each delivery and once from the link-down notifier, which runs outside one.
 */
struct inbound_probe_t {
    const tr::net::transport_t* link = nullptr;  /**< @brief The server under test. */
    std::mutex m;                                /**< @brief Guards the fields below. */
    std::condition_variable cv;                  /**< @brief Signalled on every record. */
    std::vector<tr::net::peer_handle_t> during;  /**< @brief One answer per delivery. */
    std::optional<tr::net::peer_handle_t> after; /**< @brief The answer at link-down. */

    /** @brief The flat receiver: record the answer while the frame is being delivered. */
    void operator()(std::span<const std::byte>) {
        {
            const std::lock_guard lock(m);
            during.push_back(link->inbound_peer());
        }
        cv.notify_all();
    }
    /** @brief The `{fn, ctx}` link-state notifier's down: record the answer outside a
     *         delivery. */
    static void on_down(void* ctx, bool up) {
        if (up) return;
        auto* self = static_cast<inbound_probe_t*>(ctx);
        {
            const std::lock_guard lock(self->m);
            self->after = self->link->inbound_peer();
        }
        self->cv.notify_all();
    }
    /** @brief True once @p n deliveries and the link-down landed before @p timeout. */
    bool wait_done(std::size_t n, std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return during.size() >= n && after.has_value(); });
    }
};

/**
 * @brief #1915 — a flat WS server names the delivering session only inside a delivery,
 *        including after a frame that records the session and is not delivered.
 *
 * The last frame is a non-final BINARY fragment: the server records the session for it and
 * then holds the fragment mid-message instead of delivering it. The link-down notifier, run
 * on the poll thread once the client hangs up, must still read no inbound session.
 */
void test_flat_server_inbound_peer_only_inside_a_delivery() {
    std::printf(
        "transport_ws server — flat: inbound_peer() outside a delivery is empty (#1915):\n");

    inbound_probe_t probe;
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    probe.link = &server;
    server.set_receiver(probe);
    server.set_link_state_notifier(&inbound_probe_t::on_down, &probe);

    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "raw client connected + 101 handshake");
    const std::array<std::byte, 3> payload{std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
    write_bytes(cfd, masked_client_frame(ws::opcode_t::BINARY, payload, {1, 2, 3, 4}));
    write_bytes(cfd,
                masked_client_frame(ws::opcode_t::BINARY, payload, {5, 6, 7, 8}, /*fin=*/false));
    if (cfd >= 0) ::close(cfd);  // the last session goes, so the link reports down

    check(probe.wait_done(1, 2s), "the whole frame delivered, then the link-down fired");
    const std::lock_guard lock(probe.m);
    check(probe.during.size() == 1 && probe.during[0].valid(),
          "inside the delivery the link names the delivering session");
    check(probe.after.has_value() && !probe.after->valid(),
          "outside a delivery the link reports no inbound session, even after a held fragment");
}

/**
 * @brief #889 — a FLAT ws server refuses peer-named wiring; delivery keys off the
 *        constructed mode, not off "a peer sink happens to be installed".
 *
 * `bus()` returning nullptr is the contract "this link has no peer-named tier", but
 * `bus_link_t` is a PUBLIC base, so `set_peer_receiver` is reachable by an explicit upcast
 * — and before #889 that flipped `ws_server_transport_t::on_readable` into peer-named
 * delivery, because its tier select read `peer_rx_.has_any()`. The refusal lives in
 * `bus_link_t` (so the upcast cannot dodge it) and the tier select reads `peer_named_`.
 *
 * The ws twin of the tcp case: the shared teardown/mode plumbing is guarded once in
 * `tcp_test`, but this file owns THIS server's framing-side tier select.
 *
 * A TEMPLATE for the reason its tcp twin is: the forced upcast lives in a discarded
 * `if constexpr` branch, because on a target that closed the bus module out a listener is
 * not a `bus_link_t` at all (#1438) and the out-of-contract path is refused by the type
 * system instead of by the runtime gate.
 */
template <typename server_t>
void force_peer_sink(server_t& server, peer_sink_t& sink) {
    sink.bus = &static_cast<tr::net::bus_link_t&>(server);
    static_cast<tr::net::bus_link_t&>(server).set_peer_receiver(sink);
}

/** @brief The #889 refusal, under whichever `kBusLinks` this build bound (see above). */
template <bool kBus = tr::net::kBusLinks>
void test_flat_server_rejects_peer_receiver() {
    std::printf("transport_ws server — flat server refuses peer-named wiring (#889):\n");

    frame_sink_t flat_sink;
    peer_sink_t forced_peer_sink;

    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    check(server.bus() == nullptr, "flat server exposes no bus facet (peer_named=false)");
    static_assert(std::is_base_of_v<tr::net::bus_link_t, tr::net::ws_server_transport_t> == kBus,
                  "the facet is a base of a listener iff this build carries the bus module");
    server.set_receiver(flat_sink);
    // The out-of-contract path itself: the public base, named explicitly. A member-shadowing
    // guard would not catch this call, so the refusal has to live in bus_link_t.
    if constexpr (kBus) force_peer_sink(server, forced_peer_sink);

    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port());
    client.start_receiving();
    check(client.ok() && tr::testing::wait_until_up(client), "client connected + 101 verified");

    const std::array<std::byte, 3> payload{std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
    client.send(payload);
    check(flat_sink.wait_count(1, 2s), "inbound still reached the FLAT transport_t receiver");
    {
        const std::lock_guard lock(flat_sink.m);
        check(flat_sink.frames.size() == 1 &&
                  flat_sink.frames[0] == std::vector<std::byte>(payload.begin(), payload.end()),
              "the flat delivery is byte-intact");
    }
    {
        const std::lock_guard lock(forced_peer_sink.m);
        check(forced_peer_sink.frames.empty(), "the forced peer-named sink received NOTHING");
    }
}

/**
 * @brief #889, the other direction — a PEER-NAMED ws server never downgrades to flat
 *        delivery just because only a flat receiver happens to be installed.
 *
 * Before #889 the tier select read `peer_rx_.has_any()`, so a peer-named link with no peer
 * sink wired handed its frames to the plain `transport_t` receiver UNTAGGED — and on a link
 * carrying many browser tabs under one name, a reply routed back by that untagged name
 * BROADCASTS to every tab (RFC-0020 / ADR-0073 §3). The mode says peer-named, so the peer
 * tier is the only tier; an unwired one drops. Paired with a live control on the SAME
 * connection so "nothing arrived" cannot be a dead link passing by accident.
 */
void test_peer_named_server_does_not_downgrade_to_flat() {
    std::printf("transport_ws server — a peer-named server does not downgrade to flat (#889):\n");

    frame_sink_t flat_sink;
    peer_sink_t peer_sink;

    tr::net::ws_server_transport_t server(0, {.peer_named = true});
    check(server.ok(), "peer-named server bound");
    check(server.bus() != nullptr, "peer-named server exposes the bus facet");
    // The WRONG tier for this mode, and the only one wired.
    server.set_receiver(flat_sink);

    tr::net::ws_client_transport_t client("127.0.0.1", server.local_port());
    client.start_receiving();
    check(client.ok() && tr::testing::wait_until_up(client), "client connected + 101 verified");
    const std::array<std::byte, 2> first{std::byte{0x0A}, std::byte{0x0B}};
    client.send(first);
    check(!flat_sink.wait_count(1, 500ms),
          "the peer-named link did NOT deliver to the flat transport_t receiver");

    // The control: same connection, the RIGHT tier wired — so the silence above was the
    // tier decision, not a dead link.
    peer_sink.bus = server.bus();
    server.bus()->set_peer_receiver(peer_sink);
    const std::array<std::byte, 2> second{std::byte{0x0C}, std::byte{0x0D}};
    client.send(second);
    check(peer_sink.wait_count(1, 2s), "…and the peer-named tier delivers once it is wired");
    {
        const std::lock_guard lock(peer_sink.m);
        check(peer_sink.frames.size() == 1 &&
                  peer_sink.frames[0].second ==
                      std::vector<std::byte>(second.begin(), second.end()) &&
                  peer_sink.frames[0].first.starts_with("p0~") &&
                  tr::testing::is_session_name(peer_sink.frames[0].first),
              "the delivered frame is intact and tagged with the p<slot>~<gen> peer name");
    }
    {
        const std::lock_guard lock(flat_sink.m);
        check(flat_sink.frames.empty(), "the flat receiver never received anything on this link");
    }
}

/** @brief Append one UNMASKED server→client frame (payload < 126) to @p out. */
void append_server_frame(std::vector<std::byte>& out, ws::opcode_t op,
                         std::span<const std::byte> payload, bool fin = true) {
    out.push_back(static_cast<std::byte>((fin ? 0x80u : 0x00u) | static_cast<std::uint8_t>(op)));
    out.push_back(static_cast<std::byte>(payload.size()));  // MASK=0: a server frame
    out.insert(out.end(), payload.begin(), payload.end());
}

/**
 * @brief #1020 — bytes the server pipelines behind its `101` reach the frame stream.
 *
 * The client's opening-handshake read (`read_upgrade`) collects the response until
 * CRLFCRLF, and a single `recv` routinely returns the `101` AND whatever the server sent
 * straight after it — which is what a server that pushes state on connect does. Those
 * bytes are off the socket; if the handshake drops them nothing can ever read them back,
 * and the frame vanishes with no counter moving. The accept side has carried them over
 * since it grew a second peer (`ws_server_transport_t::on_readable`); this is the DIAL side
 * of that rule.
 *
 * The peer here writes the `101`, a complete PING, and the FIRST fragment of a BINARY
 * message in ONE `::send`, so all three land in one `recv` on the client — the shape the
 * defect needs. Then it goes quiet. Two independent observables follow:
 *
 *  - the PONG. A complete pipelined control frame must be answered even though NOTHING
 *    more arrives on the socket — that fails both if the handshake discards the bytes and
 *    if the recv loop polls before draining what it was handed.
 *  - the message BYTES. The closing CONT is only written after the test has installed its
 *    receiver, so the delivery is not racing the recv thread's start; a dropped first
 *    fragment leaves that CONT stray (the assembler drops it) and NO message arrives.
 */
void test_frame_pipelined_behind_the_101() {
    std::printf("transport_ws client — a frame pipelined behind the 101 is not dropped (#1020):\n");

    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(lfd >= 0, "raw listener created");
    const int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;
    check(::bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0, "listener bound");
    check(::listen(lfd, 1) == 0, "listener listening");
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    ::getsockname(lfd, reinterpret_cast<sockaddr*>(&bound), &blen);

    const std::array<std::byte, 4> ping_payload{std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE},
                                                std::byte{0xEF}};
    const std::array<std::byte, 4> head_bytes{std::byte{0x01}, std::byte{0x02}, std::byte{0xF0},
                                              std::byte{0x0D}};
    const std::array<std::byte, 2> tail_bytes{std::byte{0xC0}, std::byte{0xDE}};

    std::promise<bool> one_write_done;  // the combined blob went out as ONE send
    std::promise<bool> pong_seen;       // the pipelined PING was answered
    std::promise<void> receiver_ready;  // the test has installed its sink
    std::promise<void> test_done;       // safe to close the peer socket
    auto one_write_fut = one_write_done.get_future();
    auto pong_fut = pong_seen.get_future();
    auto ready_fut = receiver_ready.get_future();
    auto done_fut = test_done.get_future();

    std::thread pusher([&] {
        const int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd < 0) {
            one_write_done.set_value(false);
            pong_seen.set_value(false);
            return;
        }
        const auto req = read_until(
            cfd,
            [](const std::vector<std::byte>& b) {
                return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                           .find("\r\n\r\n") != std::string_view::npos;
            },
            2s);
        const std::string_view text(reinterpret_cast<const char*>(req.data()), req.size());
        const std::size_t kpos = text.find("Sec-WebSocket-Key: ");
        if (kpos == std::string_view::npos) {
            one_write_done.set_value(false);
            pong_seen.set_value(false);
            ::close(cfd);
            return;
        }
        const std::size_t vstart = kpos + std::string_view("Sec-WebSocket-Key: ").size();
        const std::string key(text.substr(vstart, text.find("\r\n", vstart) - vstart));

        std::string head =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: ";
        head += ws::accept_key(key);
        head += "\r\n\r\n";
        std::vector<std::byte> blob;
        for (const char c : head) blob.push_back(static_cast<std::byte>(c));
        append_server_frame(blob, ws::opcode_t::PING, ping_payload);
        append_server_frame(blob, ws::opcode_t::BINARY, head_bytes, /*fin=*/false);
        // ONE syscall: the handshake reply and the frames behind it coalesce into a single
        // segment, so the client's first `recv` returns all of them together. A test that
        // paused here would prove nothing — that pause is the mask this case removes.
        const ssize_t sent = ::send(cfd, blob.data(), blob.size(), 0);
        one_write_done.set_value(sent == static_cast<ssize_t>(blob.size()));

        // Nothing else is written until the PONG comes back: the client must decode the
        // pipelined PING with no further bytes arriving on the socket.
        auto pong = read_until(
            cfd,
            [](const std::vector<std::byte>& b) {
                auto copy = b;  // the decoder unmasks in place
                return ws::decode_frame(copy).has_value();
            },
            3s);
        const auto dec = ws::decode_frame(pong);
        pong_seen.set_value(
            dec.has_value() && dec->first.op == ws::opcode_t::PONG &&
            dec->first.payload.size() == ping_payload.size() &&
            std::memcmp(dec->first.payload.data(), ping_payload.data(), ping_payload.size()) == 0);

        ready_fut.wait();
        std::vector<std::byte> cont;
        append_server_frame(cont, ws::opcode_t::CONT, tail_bytes, /*fin=*/true);
        write_bytes(cfd, cont);
        done_fut.wait();
        ::close(cfd);
    });

    // The sink outlives the transport that delivers to it (this file's destruction idiom).
    frame_sink_t sink;
    {
        tr::net::ws_client_transport_t client("127.0.0.1", ntohs(bound.sin_port));
        check(client.ok(), "the client dialled");
        client.set_receiver(sink);
        client.start_receiving();
        receiver_ready.set_value();

        check(one_write_fut.wait_for(3s) == std::future_status::ready && one_write_fut.get(),
              "the peer put the 101 and the frames behind it in ONE write");
        check(pong_fut.wait_for(4s) == std::future_status::ready && pong_fut.get(),
              "the PING pipelined behind the 101 was answered with a matching PONG");
        check(sink.wait_count(1, 4s), "the pipelined BINARY fragment completed into a message");
        std::vector<std::byte> got;
        {
            const std::lock_guard lock(sink.m);
            if (!sink.frames.empty()) got = sink.frames.front();
        }
        std::vector<std::byte> want(head_bytes.begin(), head_bytes.end());
        want.insert(want.end(), tail_bytes.begin(), tail_bytes.end());
        check(got == want, "and it carried the PIPELINED fragment's bytes, not just the CONT's");
        test_done.set_value();
    }
    pusher.join();
    ::close(lfd);
}

/**
 * @brief #1025 — a client does NOTHING on the wire until start_receiving(), so a message
 *        the server pushes ON CONNECT cannot be dropped into an empty sink.
 *
 * A constructor that dials, handshakes AND spawns the recv thread before it returns (the
 * eager shape #2247 removed) lets `set_receiver` run only afterwards. A server that pushes its
 * state the instant the handshake completes has that message in flight before the constructor
 * returns, and whether it beats the caller's next statement is decided by nothing but scheduling.
 * Lose that race and `receiver_slot_t`'s empty slot drops the message — no counter, no queue, a
 * healthy-looking connection.
 *
 * The dial itself runs on the wait (#2857), so the guard does not race it. The client is
 * constructed (unarmed), and three observables follow, in order:
 *
 *  - SILENCE. For a generous window the server receives NOTHING, not even the Upgrade request:
 *    the connection is not on the wait until `start_receiving()`, so no handshake, and no frame,
 *    can complete before the sink is installed.
 *  - the PONG, once `start_receiving()` runs: the server answers the request with the `101`, a
 *    PING and a COMPLETE BINARY message in ONE `::send` (so all of it is in the client's first
 *    read), and the PING behind the `101` is answered.
 *  - the MESSAGE, delivered to the sink installed before the start. In the one-phase shape this
 *    is exactly the frame that vanishes.
 */
void test_push_on_connect_waits_for_start_receiving() {
    std::printf("transport_ws client — a push-on-connect message waits for the sink (#1025):\n");

    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    check(lfd >= 0, "raw listener created");
    const int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;
    check(::bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0, "listener bound");
    check(::listen(lfd, 1) == 0, "listener listening");
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    ::getsockname(lfd, reinterpret_cast<sockaddr*>(&bound), &blen);

    const std::array<std::byte, 3> ping_payload{std::byte{0xA1}, std::byte{0xB2}, std::byte{0xC3}};
    const std::array<std::byte, 5> pushed{std::byte{0x50}, std::byte{0x55}, std::byte{0x53},
                                          std::byte{0x48}, std::byte{0x21}};

    std::promise<bool> one_write_done;  // the combined blob went out as ONE send
    std::promise<bool> stayed_quiet;    // nothing came while the client was not yet started
    std::promise<bool> pong_seen;       // ...and the PING was answered once it was released
    std::promise<void> armed;           // sink installed + start_receiving() called
    std::promise<void> test_done;       // safe to close the peer socket
    auto one_write_fut = one_write_done.get_future();
    auto quiet_fut = stayed_quiet.get_future();
    auto pong_fut = pong_seen.get_future();
    auto armed_fut = armed.get_future();
    auto done_fut = test_done.get_future();

    std::thread pusher([&] {
        const int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd < 0) {
            one_write_done.set_value(false);
            stayed_quiet.set_value(false);
            pong_seen.set_value(false);
            return;
        }
        // The held window. `read_until` with a predicate that never fires burns the whole
        // budget, so this is a full 500 ms of listening: a client that talked before
        // start_receiving() sends its request well inside it.
        auto early = read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 500ms);
        stayed_quiet.set_value(early.empty());

        armed_fut.wait();
        auto req = read_until(
            cfd,
            [](const std::vector<std::byte>& b) {
                return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                           .find("\r\n\r\n") != std::string_view::npos;
            },
            2s);
        req.insert(req.begin(), early.begin(), early.end());
        const std::string_view text(reinterpret_cast<const char*>(req.data()), req.size());
        const std::size_t kpos = text.find("Sec-WebSocket-Key: ");
        if (kpos == std::string_view::npos) {
            one_write_done.set_value(false);
            pong_seen.set_value(false);
            ::close(cfd);
            return;
        }
        const std::size_t vstart = kpos + std::string_view("Sec-WebSocket-Key: ").size();
        const std::string key(text.substr(vstart, text.find("\r\n", vstart) - vstart));

        std::string head =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: ";
        head += ws::accept_key(key);
        head += "\r\n\r\n";
        std::vector<std::byte> blob;
        for (const char c : head) blob.push_back(static_cast<std::byte>(c));
        append_server_frame(blob, ws::opcode_t::PING, ping_payload);
        append_server_frame(blob, ws::opcode_t::BINARY, pushed);  // COMPLETE, FIN=1
        // ONE syscall: the 101 and the push behind it coalesce into a single segment, so the
        // client's first read holds the whole message. This is the push-on-connect shape.
        const ssize_t sent = ::send(cfd, blob.data(), blob.size(), 0);
        one_write_done.set_value(sent == static_cast<ssize_t>(blob.size()));

        auto back = read_until(
            cfd,
            [](const std::vector<std::byte>& b) {
                auto copy = b;  // the decoder unmasks in place
                return ws::decode_frame(copy).has_value();
            },
            3s);
        const auto dec = ws::decode_frame(back);
        pong_seen.set_value(
            dec.has_value() && dec->first.op == ws::opcode_t::PONG &&
            dec->first.payload.size() == ping_payload.size() &&
            std::memcmp(dec->first.payload.data(), ping_payload.data(), ping_payload.size()) == 0);

        done_fut.wait();
        ::close(cfd);
    });

    // The sink outlives the transport that delivers to it (this file's destruction idiom).
    frame_sink_t sink;
    {
        tr::net::ws_client_transport_t client("127.0.0.1", ntohs(bound.sin_port));
        check(client.ok(), "the deferred client dialled");
        check(quiet_fut.wait_for(3s) == std::future_status::ready && quiet_fut.get(),
              "the client sent NOTHING before start_receiving(), not even its Upgrade request");

        // The install the one-phase shape cannot make in time.
        client.set_receiver(sink);
        client.start_receiving();
        armed.set_value();
        check(one_write_fut.wait_for(3s) == std::future_status::ready && one_write_fut.get(),
              "the peer put the 101 and a COMPLETE pushed message in ONE write");

        check(pong_fut.wait_for(4s) == std::future_status::ready && pong_fut.get(),
              "after start_receiving() the pipelined PING was answered with a matching PONG");
        check(sink.wait_count(1, 4s),
              "and the message the server pushed on connect was DELIVERED, not dropped");
        std::vector<std::byte> got;
        {
            const std::lock_guard lock(sink.m);
            if (!sink.frames.empty()) got = sink.frames.front();
        }
        check(got == std::vector<std::byte>(pushed.begin(), pushed.end()),
              "carrying the pushed message's own bytes");
        test_done.set_value();
    }
    pusher.join();
    ::close(lfd);
}

// ---------------------------------------------------------------------------
// #1010 — RFC 6455 §5.5 at the CLIENT: a hostile SERVER driven at our dial half.
//
// `transport_alloc_softfail_test.cpp` drives the same three vectors at the SERVER from a raw
// socket. Both halves route through the one `decode_frame_checked`, but they do NOT share
// what comes after it: the server answers out of `kMaxServerControlFrame` and fails a
// connection through `teardown_slot`, the client answers out of `kMaxClientControlFrame`
// (four bytes wider, because a client control frame is MASKED) and fails through
// `teardown_peer` + the departure seam. A regression in either of the client's two would
// leave the three server-side vectors green, which is the gap these three close. The
// deployment shape is ordinary: a libtracer node that dials out to a peer is the client, and
// that peer is exactly as untrusted as an inbound one.
// ---------------------------------------------------------------------------

/**
 * @brief Bind and listen on an ephemeral loopback port.
 *
 * @param port Out: the port the kernel chose, host byte order.
 * @retval -1 The listener could not be brought up.
 */
int bind_ephemeral_listener(std::uint16_t& port) {
    const int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) return -1;
    const int one = 1;
    ::setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;
    if (::bind(lfd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0 ||
        ::listen(lfd, 1) != 0) {
        ::close(lfd);
        return -1;
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(lfd, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
        ::close(lfd);
        return -1;
    }
    port = ntohs(bound.sin_port);
    return lfd;
}

/**
 * @brief Read our client's opening handshake off @p cfd and answer a valid `101`.
 *
 * The reply is legitimate — these cases are about what the peer does AFTER the upgrade, so
 * the handshake must not be the thing that fails.
 */
bool answer_opening_handshake(int cfd) {
    const auto req = read_until(
        cfd,
        [](const std::vector<std::byte>& b) {
            return std::string_view(reinterpret_cast<const char*>(b.data()), b.size())
                       .find("\r\n\r\n") != std::string_view::npos;
        },
        2s);
    const std::string_view text(reinterpret_cast<const char*>(req.data()), req.size());
    const std::size_t kpos = text.find("Sec-WebSocket-Key: ");
    if (kpos == std::string_view::npos) return false;
    const std::size_t vstart = kpos + std::string_view("Sec-WebSocket-Key: ").size();
    const std::string key(text.substr(vstart, text.find("\r\n", vstart) - vstart));

    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    resp += ws::accept_key(key);
    resp += "\r\n\r\n";
    write_str(cfd, resp);
    return true;
}

/**
 * @brief An UNMASKED server→client CONTROL frame DECLARING @p declared_len payload bytes —
 *        past the §5.5 bound — in the 16-bit length form, with that many bytes behind it.
 *
 * Hand-rolled on purpose: `ws::encode_server_control` refuses a payload past the §5.5 bound
 * (what `test_control_encoders_are_byte_identical` pins), so this shape has to be written
 * out byte by byte — which is the point, only a hostile peer emits it.
 */
std::vector<std::byte> oversize_server_control(ws::opcode_t op, std::size_t declared_len) {
    std::vector<std::byte> out;
    out.push_back(static_cast<std::byte>(0x80u | static_cast<std::uint8_t>(op)));
    out.push_back(static_cast<std::byte>(126u));  // MASK=0, 16-bit extended length
    out.push_back(static_cast<std::byte>((declared_len >> 8) & 0xFFu));
    out.push_back(static_cast<std::byte>(declared_len & 0xFFu));
    out.insert(out.end(), declared_len, std::byte{0x77});
    return out;
}

/**
 * @brief The link-down seam, latched.
 *
 * `%transport_t::set_link_state_notifier` is how the routing plane learns a point-to-point link
 * died (RFC-0009 §D extended to peer departure). It is the client's OWN report that it
 * failed the connection, which is a strictly different observable from the peer's socket
 * going away: a client that dropped the fd without taking the teardown path would satisfy
 * the second and not the first.
 */
struct down_latch_t {
    std::mutex m;
    std::condition_variable cv;
    bool fired = false;
    bool came_up = false; /**< @brief The up edge fired: the dial's `101` was verified (#2857). */

    /** @brief The `%transport_t::link_state_fn_t` entry point; @p ctx is the latch. */
    static void notify(void* ctx, bool up) {
        auto* self = static_cast<down_latch_t*>(ctx);
        {
            const std::lock_guard lock(self->m);
            (up ? self->came_up : self->fired) = true;
        }
        self->cv.notify_all();
    }
    /** @brief Whether the up edge has fired. */
    bool up_now() {
        const std::lock_guard lock(m);
        return came_up;
    }
    /** @brief True once the notifier fired, waiting up to @p timeout for it. */
    bool wait(std::chrono::milliseconds timeout) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, timeout, [&] { return fired; });
    }
    /** @brief Whether it has fired already, without waiting. */
    bool fired_now() {
        const std::lock_guard lock(m);
        return fired;
    }
};

/** @brief What a hostile server's illegal control frame drew out of our client. */
struct control_breach_outcome_t {
    bool handshaken = false;      /**< @brief The client completed its opening handshake. */
    std::vector<std::byte> reply; /**< @brief Every byte the client wrote back after it. */
    bool peer_closed = false;     /**< @brief The client's end of the socket went away. */
    bool link_down = false;       /**< @brief The departure seam fired. */
    std::uint64_t malformed_before =
        0;                             /**< @brief `drop_stats().malformed_rx` before the breach. */
    std::uint64_t malformed_after = 0; /**< @brief ...and after it. */
    bool link_up_before = false;       /**< @brief The link came up before the breach. */
    bool ok_after = false;             /**< @brief `ok()` after the teardown (came-up, #1059). */
    bool link_up_after = false;        /**< @brief `link_up()` after the teardown (liveness). */
};

/**
 * @brief Dial a `%ws_client_transport_t` at a raw socket acting as a HOSTILE SERVER, feed it
 *        @p breach, and collect what the client did about it.
 *
 * The deferred receive start is what makes this deterministic rather than a race: the breach is
 * written while the recv thread is still parked, so every byte of it is queued before the client is
 * allowed to look, and the observation window opens only once `start_receiving()` has run.
 * The window uses a predicate that never fires, so it burns its whole budget unless the
 * peer disappears — which is one of the two things being observed.
 *
 * The hostile end holds its socket OPEN until the caller says it is done. That is not
 * tidiness: closing it would make the client's recv return 0 and take the ordinary
 * remote-hangup teardown, which fires the departure seam too — so `link_down` would be
 * satisfied by the harness itself and assert nothing about §5.5. Ablating the gate is what
 * caught that: with the peer closing at the end of the window, `link_down` stayed green in
 * BOTH states.
 */
control_breach_outcome_t drive_control_breach(std::span<const std::byte> breach) {
    control_breach_outcome_t out;
    std::uint16_t port = 0;
    const int lfd = bind_ephemeral_listener(port);
    if (lfd < 0) return out;

    const std::vector<std::byte> frame(breach.begin(), breach.end());
    std::promise<void> armed;                                   // start_receiving() has run
    std::promise<std::pair<std::vector<std::byte>, bool>> obs;  // (bytes back, peer closed)
    std::promise<void> test_done;                               // safe to close the peer socket
    auto armed_fut = armed.get_future();
    auto obs_fut = obs.get_future();
    auto done_fut = test_done.get_future();

    std::thread hostile([&] {
        const int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd < 0) {
            obs.set_value({{}, false});
            return;
        }
        if (!answer_opening_handshake(cfd)) {
            obs.set_value({{}, false});
            ::close(cfd);
            return;
        }
        write_bytes(cfd, frame);
        armed_fut.wait();
        bool closed = false;
        auto got =
            read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 3s, &closed);
        obs.set_value({std::move(got), closed});
        done_fut.wait();
        ::close(cfd);
    });

    // The latch is the notifier's ctx and the sink is the receiver: both must outlive the
    // transport that calls into them (this file's destruction idiom).
    down_latch_t latch;
    frame_sink_t sink;
    {
        tr::net::ws_client_transport_t client("127.0.0.1", port);
        out.malformed_before = client.drop_stats().malformed_rx;
        client.set_receiver(sink);
        client.set_link_state_notifier(&down_latch_t::notify, &latch);
        client.start_receiving();
        armed.set_value();

        if (obs_fut.wait_for(6s) == std::future_status::ready) {
            auto observed = obs_fut.get();
            out.reply = std::move(observed.first);
            out.peer_closed = observed.second;
        }
        // Read BEFORE releasing the hostile end: past `test_done` its `close` would fire the
        // departure seam by itself and both of these would stop measuring the §5.5 gate.
        out.link_down = latch.wait(2s);
        out.malformed_after = client.drop_stats().malformed_rx;
        // The handshake completes on the wait (#2857), and the breach follows the 101 at once,
        // so the up edge, not a poll, is what says the link came up before it.
        out.link_up_before = latch.up_now();
        out.handshaken = client.ok() && out.link_up_before;
        // The #1059 divergence, read at the same point: the teardown path closes the
        // connection BEFORE the departure seam fires, so once `link_down` is true these
        // two reads are deterministic — `ok()` keeps the dial-started fact, `link_up()` the
        // liveness one.
        out.ok_after = client.ok();
        out.link_up_after = client.link_up();
        test_done.set_value();
    }
    hostile.join();
    ::close(lfd);
    return out;
}

/** @brief Whether all the client wrote back is one masked CLOSE with 1002 (#3534). */
bool only_protocol_error_close(const control_breach_outcome_t& got) {
    const std::vector<std::byte>& b = got.reply;
    return b.size() == 8 && b[0] == std::byte{0x88} && b[1] == std::byte{0x82} &&
           (b[6] ^ b[2]) == std::byte{0x03} && (b[7] ^ b[3]) == std::byte{0xEA};
}

/**
 * @brief #1010 — a 125-byte PING from the server we dialled is answered with a PONG that is
 *        byte-exact AND masked, and the link survives it.
 *
 * The mirror of the server's `test_ws_ping_at_the_bound_is_answered`, plus the thing only
 * the client half can get wrong: RFC 6455 §5.3 says every client→server frame is masked, so
 * the reply is four bytes wider than the server's and its payload is XOR-transformed. The two
 * existing client PING cases in this file (#1020, #1025) assert only that `ws::decode_frame`
 * recovers the payload — and decode UNMASKS, so an unmasked PONG passes both of them. This
 * one reads the wire bytes: the MASK bit, the frame's own key, and the XOR of every payload
 * byte under it.
 *
 * The liveness probe at the end is a POSITIVE control for "the legal frame did not fail the
 * connection" — a message sent after the PONG still arrives — rather than the vacuous
 * negative of merely observing no teardown.
 */
void test_client_answers_a_control_frame_at_the_bound_masked() {
    std::printf("transport_ws client — a 125-byte PING draws a MASKED byte-exact PONG (#1010):\n");

    std::uint16_t port = 0;
    const int lfd = bind_ephemeral_listener(port);
    check(lfd >= 0, "raw listener bound on an ephemeral loopback port");
    if (lfd < 0) return;

    std::vector<std::byte> ping_payload(ws::kMaxControlPayload);
    for (std::size_t i = 0; i < ping_payload.size(); ++i)
        ping_payload[i] = static_cast<std::byte>(i * 7u + 1u);
    const std::array<std::byte, 4> liveness{std::byte{0x10}, std::byte{0x20}, std::byte{0x30},
                                            std::byte{0x40}};

    std::promise<void> armed;                   // start_receiving() has run
    std::promise<std::vector<std::byte>> pong;  // what came back
    std::promise<void> test_done;               // safe to close the peer socket
    auto armed_fut = armed.get_future();
    auto pong_fut = pong.get_future();
    auto done_fut = test_done.get_future();

    std::thread hostile([&] {
        const int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd < 0) {
            pong.set_value({});
            return;
        }
        if (!answer_opening_handshake(cfd)) {
            pong.set_value({});
            ::close(cfd);
            return;
        }
        std::vector<std::byte> ping;
        append_server_frame(ping, ws::opcode_t::PING, ping_payload);
        write_bytes(cfd, ping);
        armed_fut.wait();
        pong.set_value(read_until(
            cfd,
            [](const std::vector<std::byte>& b) { return b.size() >= ws::kMaxClientControlFrame; },
            4s));
        // The liveness probe, written only once the PONG has been read: a LEGAL control
        // frame must leave the connection carrying traffic.
        std::vector<std::byte> msg;
        append_server_frame(msg, ws::opcode_t::BINARY, liveness);
        write_bytes(cfd, msg);
        done_fut.wait();
        ::close(cfd);
    });

    down_latch_t latch;
    frame_sink_t sink;
    {
        tr::net::ws_client_transport_t client("127.0.0.1", port);
        check(client.ok(), "the client dialled");
        client.set_receiver(sink);
        client.set_link_state_notifier(&down_latch_t::notify, &latch);
        client.start_receiving();
        armed.set_value();

        std::vector<std::byte> got;
        if (pong_fut.wait_for(6s) == std::future_status::ready) got = pong_fut.get();

        // Every verdict below is computed with its own size guard rather than nested under
        // one: a shape change must REPORT on each line it breaks, not make the lines
        // disappear. (An `if (size == …) { … }` wrapper hid the mask-bit check under the
        // ablation that flattened the reply to the server shape.)
        const bool whole = got.size() == ws::kMaxClientControlFrame;
        check(whole,
              "the client wrote back exactly one client control frame: 2 header + 4 mask key + "
              "125 payload bytes");
        check(got.size() >= 2 && got[0] == static_cast<std::byte>(0x80u | static_cast<std::uint8_t>(
                                                                              ws::opcode_t::PONG)),
              "FIN=1 and the opcode is PONG");
        check(got.size() >= 2 && got[1] == static_cast<std::byte>(0x80u | ws::kMaxControlPayload),
              "the MASK bit is SET with the 125-byte length inline — a client control frame "
              "is always masked (RFC 6455 §5.3)");
        bool xor_exact = whole;
        for (std::size_t i = 0; xor_exact && i < ws::kMaxControlPayload; ++i) {
            const std::uint8_t key_byte = std::to_integer<std::uint8_t>(got[2 + (i % 4)]);
            xor_exact =
                got[6 + i] ==
                static_cast<std::byte>(std::to_integer<std::uint8_t>(ping_payload[i]) ^ key_byte);
        }
        check(xor_exact,
              "every payload byte on the wire is the PING's byte XOR the frame's OWN key — "
              "byte-exact and actually masked");
        const auto dec = ws::decode_frame(got);
        check(dec.has_value() && dec->first.op == ws::opcode_t::PONG &&
                  std::ranges::equal(dec->first.payload, ping_payload),
              "and unmasking the frame recovers the 125-byte payload exactly");

        check(sink.wait_count(1, 4s),
              "the connection SURVIVED the legal control frame: a message sent after the PONG "
              "was delivered");
        std::vector<std::byte> after;
        {
            const std::lock_guard lock(sink.m);
            if (!sink.frames.empty()) after = sink.frames.front();
        }
        check(after == std::vector<std::byte>(liveness.begin(), liveness.end()),
              "carrying that message's own bytes");
        check(!latch.fired_now(), "and the link was never reported down");
        check(client.drop_stats().malformed_rx == 0,
              "a control frame exactly AT the §5.5 bound is not a breach");
        test_done.set_value();
    }
    hostile.join();
    ::close(lfd);
}

/**
 * @brief #1010 — an OVERSIZED control frame from the server we dialled FAILS the connection
 *        (RFC 6455 §5.5 / §7.1.7) instead of being echoed.
 *
 * The mirror of the server's `test_ws_oversized_ping_fails_the_connection`. The declared
 * length is checked off the HEADER, so the 4 KiB never has to be buffered — and it is never
 * reflected, which is what stops a dialled-out link from being an amplifier.
 *
 * What it does write is one CLOSE with 1002 (#3534), so the reply is compared whole: with the
 * §5.5 gate ablated no CLOSE goes out, and the teardown, the departure seam and the counter
 * redden with it.
 */
void test_client_fails_the_connection_on_an_oversize_control_frame() {
    std::printf(
        "transport_ws client — a hostile server's 4 KiB PING fails the connection (#1010):\n");
    auto got = drive_control_breach(oversize_server_control(ws::opcode_t::PING, 4096));
    check(got.handshaken, "the client completed its opening handshake");
    check(only_protocol_error_close(got), "a CLOSE with 1002 alone: no PONG, no reflection");
    check(got.peer_closed, "the client FAILED the connection: its end of the socket went away");
    check(got.link_down, "and it reported the link down through the departure seam");
    check(got.malformed_after > got.malformed_before,
          "the §5.5 breach was COUNTED as malformed, not silently tolerated");
    check(got.link_up_before && !got.link_up_after,
          "the link came up, and link_up() reads DOWN after the teardown (#1059)");
    check(got.ok_after, "while ok() still answers that the dial STARTED — the two diverge");
}

/**
 * @brief #1010 — a FRAGMENTED control frame from the server we dialled is equally illegal.
 *
 * The mirror of the server's `test_ws_fragmented_control_fails_the_connection`. This one is
 * the sharper of the two on the client: the `PING` arm of the recv loop's switch does not
 * itself look at `fin`, so with the §5.5 gate gone the client happily builds and sends a
 * PONG for a frame it should have torn the connection down over.
 */
void test_client_fails_the_connection_on_a_fragmented_control_frame() {
    std::printf(
        "transport_ws client — a hostile server's non-final PING fails the connection (#1010):\n");
    const std::array<std::byte, 8> payload{std::byte{0x01}, std::byte{0x02}, std::byte{0x03},
                                           std::byte{0x04}, std::byte{0x05}, std::byte{0x06},
                                           std::byte{0x07}, std::byte{0x08}};
    std::vector<std::byte> frame;
    append_server_frame(frame, ws::opcode_t::PING, payload, /*fin=*/false);

    auto got = drive_control_breach(frame);
    check(got.handshaken, "the client completed its opening handshake");
    check(only_protocol_error_close(got), "a CLOSE with 1002 alone: no PONG came back");
    check(got.peer_closed, "the client FAILED the connection: its end of the socket went away");
    check(got.link_down, "and it reported the link down through the departure seam");
    check(got.malformed_after > got.malformed_before,
          "the §5.5 breach was COUNTED as malformed, not silently tolerated");
    check(got.link_up_before && !got.link_up_after,
          "the link came up, and link_up() reads DOWN after the teardown (#1059)");
    check(got.ok_after, "while ok() still answers that the dial STARTED — the two diverge");
}

/**
 * @brief #1059 — the peer-CLOSE vector: a clean RFC 6455 CLOSE from the server clears
 *        `link_up()` while `ok()` keeps reporting the dial started.
 *
 * The second teardown vector the ruling names, and the one with NOTHING hostile in it: the
 * server sends a well-formed CLOSE, the client takes the ordinary teardown path — the
 * departure seam fires, `drop_stats().malformed_rx` does NOT move — and the two accessors diverge.
 * `ok()` is not the liveness answer: a `link_up()` that kept reading true after the
 * teardown turns the `link_up_after` line red.
 */
void test_client_link_up_clears_on_peer_close() {
    std::printf(
        "transport_ws client — a peer CLOSE clears link_up(), ok() stays came-up (#1059):\n");
    std::vector<std::byte> close_frame;
    append_server_frame(close_frame, ws::opcode_t::CLOSE, {});
    auto got = drive_control_breach(close_frame);
    check(got.handshaken, "the client completed its opening handshake");
    check(got.link_up_before, "the link came up on the handshaken, not-yet-closed connection");
    check(got.peer_closed, "the client closed its end of the socket on the peer's CLOSE");
    check(got.link_down, "and reported the link down through the departure seam");
    check(got.malformed_after == got.malformed_before,
          "a legal CLOSE is not a protocol breach — drop_stats().malformed_rx did not move");
    check(!got.link_up_after, "link_up() reports the closed link DOWN (#1059)");
    check(got.ok_after, "while ok() still answers that the dial STARTED — the two diverge");
}

/**
 * @brief #1060 — a RESERVED opcode from the server we dialled fails the connection (§5.2).
 *
 * @param op    The raw opcode nibble to send. A `std::uint8_t` on purpose: these are exactly
 *              the values `ws::opcode_t` does not name.
 * @param label How the case prints.
 *
 * The frame is otherwise IMPECCABLE — FIN set, an 8-byte payload well inside both §5.5's
 * bound and the receive cap — so neither existing rule can be what rejects it. Driven for
 * both halves of the reserved space, which reach the rule from opposite sides: `0x3`-`0x7`
 * are sorted as DATA by `is_control_opcode` and so met no opcode-shape rule, while
 * `0xB`-`0xF` are control frames a peer can shape perfectly legally and slide past §5.5.
 */
void drive_client_reserved_opcode(std::uint8_t op, const char* label) {
    std::printf("transport_ws client — a reserved opcode %s fails the connection (#1060):\n",
                label);
    const std::array<std::byte, 8> payload{std::byte{0x01}, std::byte{0x02}, std::byte{0x03},
                                           std::byte{0x04}, std::byte{0x05}, std::byte{0x06},
                                           std::byte{0x07}, std::byte{0x08}};
    std::vector<std::byte> frame;
    append_server_frame(frame, static_cast<ws::opcode_t>(op), payload);

    auto got = drive_control_breach(frame);
    check(got.handshaken, "the client completed its opening handshake");
    check(only_protocol_error_close(got), "the client wrote back a CLOSE with 1002 alone");
    check(got.peer_closed, "the client FAILED the connection: its end of the socket went away");
    check(got.link_down, "and it reported the link down through the departure seam");
    check(got.malformed_after > got.malformed_before,
          "the §5.2 breach was COUNTED as malformed, not silently ignored");
}

/** @brief #1060 — the reserved NON-CONTROL half (`0x3`), at the client. */
void test_client_fails_the_connection_on_a_reserved_data_opcode() {
    drive_client_reserved_opcode(0x3, "0x3 (reserved non-control)");
}

/** @brief #1060 — the reserved CONTROL half (`0xB`), legal-shaped, at the client. */
void test_client_fails_the_connection_on_a_reserved_control_opcode() {
    drive_client_reserved_opcode(0xB, "0xB, legal-shaped (reserved control)");
}

}  // namespace

/**
 * @brief #2835 — a FLAT ws server's notifier brackets the runs with a session open: an up
 *        at the first 101, a down at the last departure, agreeing with `link_up()`, and a
 *        new session after that is a new up.
 */
void test_flat_server_up_on_first_session() {
    std::printf("transport_ws server — flat: up on the first session, down on the last (#2835):\n");
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "flat server bound");
    auto ignore = [](std::span<const std::byte>) {};
    server.set_receiver(ignore);
    const tr::testing::link_edge_log_t log(server);
    check(!server.link_up() && log.seq().empty(), "with no session the flat link is down, silent");

    const int a = tcp_connect(server.local_port());
    check(a >= 0 && raw_handshake(a) && log.wait_for("U", 2s),
          "the first 101 is one up, and link_up() agrees");
    const int b = tcp_connect(server.local_port());
    check(b >= 0 && raw_handshake(b), "a second session opens");
    if (b >= 0) ::close(b);
    if (a >= 0) ::close(a);
    check(log.wait_for("UD", 2s) && !server.link_up(),
          "the second session reported nothing; the last departure is one down");
    const int c = tcp_connect(server.local_port());
    check(c >= 0 && raw_handshake(c) && log.wait_for("UDU", 2s) && server.link_up(),
          "a session after the last departure is a new up");
    if (c >= 0) ::close(c);
    check(log.wait_for("UDUD", 2s), "and its departure a new down");
}

/** @brief One frame a test peer read off the wire, unmasked. */
struct wire_frame_t {
    ws::opcode_t op;             /**< @brief The frame's opcode. */
    std::vector<std::byte> body; /**< @brief Its unmasked payload. */
};

/**
 * @brief Read @p fd until @p n whole client frames have arrived, or @p budget passes, and
 *        return them in wire order. A stream that does not split cleanly into frames (an
 *        interleaved or cut record) stops the decode, so the count comes back short.
 */
std::vector<wire_frame_t> read_frames(int fd, std::size_t n, std::chrono::milliseconds budget) {
    std::vector<wire_frame_t> out;
    std::vector<std::byte> buf;
    std::vector<std::byte> chunk(64 * 1024);
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (out.size() < n && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 50) <= 0) continue;
        const ssize_t got = ::recv(fd, chunk.data(), chunk.size(), 0);
        if (got <= 0) break;
        buf.insert(buf.end(), chunk.data(), chunk.data() + got);
        while (out.size() < n) {
            const auto dec = ws::decode_frame(buf);
            if (!dec) break;
            out.push_back({dec->first.op, std::vector<std::byte>(dec->first.payload.begin(),
                                                                 dec->first.payload.end())});
            buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(dec->second));
        }
    }
    return out;
}

/** @brief The frames in @p bytes, unmasked, in wire order; stops at the first partial one. */
std::vector<std::pair<ws::opcode_t, std::vector<std::byte>>> decode_all(
    std::vector<std::byte> bytes) {
    std::vector<std::pair<ws::opcode_t, std::vector<std::byte>>> out;
    std::span<std::byte> rest(bytes);
    while (const auto dec = ws::decode_frame(rest)) {
        out.emplace_back(dec->first.op, std::vector<std::byte>(dec->first.payload.begin(),
                                                               dec->first.payload.end()));
        rest = rest.subspan(dec->second);
    }
    return out;
}

/** @brief A record big enough that no loopback window takes it whole, even with the kernel's
 *         send buffer grown to its usual ceiling: the write is held. */
constexpr std::size_t kHeldFrameBytes = 32u * 1024u * 1024u;

/**
 * @brief A dialled client whose server answers the handshake and then reads nothing until
 *        told to: its window fills, and the test decides when it drains.
 */
struct parked_server_t {
    int lfd = -1;           /**< @brief The listener. */
    int cfd = -1;           /**< @brief The accepted connection, once accepted. */
    std::uint16_t port = 0; /**< @brief The listener's port. */

    parked_server_t() {
        lfd = bind_ephemeral_listener(port);
        // A small receive buffer, inherited by the accepted socket, and no reader: the window
        // stays full until `cfd` is read.
        const int small = 4096;
        if (lfd >= 0) ::setsockopt(lfd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    }
    /** @brief Accept and answer the handshake on a thread, since the dial blocks on it. */
    std::thread serve() {
        return std::thread([this] {
            cfd = ::accept(lfd, nullptr, nullptr);
            if (cfd >= 0 && !answer_opening_handshake(cfd)) {
                ::close(cfd);
                cfd = -1;
            }
        });
    }
    ~parked_server_t() {
        if (cfd >= 0) ::close(cfd);
        if (lfd >= 0) ::close(lfd);
    }
    parked_server_t(const parked_server_t&) = delete;
    parked_server_t& operator=(const parked_server_t&) = delete;
};

/** @brief A client whose egress draws from the heap, so a 32 MiB frame can be built. */
tr::net::ws_client_config_t heap_egress_config() {
    tr::net::ws_client_config_t cfg{};
    cfg.memory.io = &tr::mem::heap_source();
    return cfg;
}

/**
 * @brief #2816 (#2787's acceptance, now on the core client): with the server's window held
 *        full, the client's sends return without waiting on the peer, the ones past the
 *        control lane's depth are counted drops, and the connection stays up; once the server
 *        reads, the held frame and then the newest frames arrive whole and in order.
 *
 * No send timeout exists to expire: the socket is nonblocking and nothing judges a peer that
 * stopped reading (that is the application's liveness check, `frozen_peer_test`).
 */
void test_client_full_window_is_counted_drops_not_a_teardown() {
    std::printf(
        "transport_ws client — a full window is counted drops, never a teardown (#2816):\n");
    parked_server_t srv;
    check(srv.lfd >= 0, "raw listener bound on an ephemeral loopback port");
    if (srv.lfd < 0) return;
    std::thread accepter = srv.serve();
    down_latch_t latch;
    frame_sink_t sink;
    tr::net::ws_client_transport_t client("127.0.0.1", srv.port, heap_egress_config());
    client.set_receiver(sink);
    client.set_link_state_notifier(&down_latch_t::notify, &latch);
    client.start_receiving();
    accepter.join();
    check(client.ok() && srv.cfd >= 0 && tr::testing::wait_until_up(client),
          "the client dialled and the server answered the handshake");
    if (!client.link_up() || srv.cfd < 0) return;

    // The server reads nothing until `read_frames` below, so each send returning at all is
    // the proof it never waits on the peer: a send that waited would never return. Its own
    // cost (building and masking 32 MiB) is the caller's work, not a wait, so no wall-clock
    // bound judges it.
    const std::vector<std::byte> big(kHeldFrameBytes, std::byte{0x11});
    client.send(big);
    check(client.drop_stats().dropped_tx == 0,
          "a 32 MiB send into a full window returned with its frame held, not dropped");

    constexpr int kSends = 64;
    for (int i = 0; i < kSends; ++i) {
        std::vector<std::byte> f(64, std::byte{static_cast<std::uint8_t>(i)});
        client.send(f);
    }
    const std::uint64_t drops = client.drop_stats().dropped_tx;
    std::printf("       %d sends behind the held frame, %llu counted drops\n", kSends,
                static_cast<unsigned long long>(drops));
    check(drops == kSends - tr::net::kEgressControlDepth,
          "the sends past the control lane's depth are counted drops, the rest wait");
    // Held full for seconds, not milliseconds: a send bound or a write timeout would end the
    // connection inside this window.
    std::this_thread::sleep_for(2s);
    check(client.link_up() && !latch.fired_now() && client.drop_stats().dropped_tx == drops,
          "and the connection stayed up through 2 s of a full window: no send timeout judges "
          "the peer");

    const auto got = read_frames(srv.cfd, 1 + tr::net::kEgressControlDepth, 20s);
    check(got.size() == 1 + tr::net::kEgressControlDepth,
          "once the server reads, the held frame and the lane's frames arrive whole");
    check(!got.empty() && got[0].op == ws::opcode_t::BINARY && got[0].body == big,
          "the held 32 MiB frame first, byte for byte");
    bool newest = got.size() == 1 + tr::net::kEgressControlDepth;
    for (std::size_t i = 1; newest && i < got.size(); ++i)
        newest = got[i].body.size() == 64 &&
                 got[i].body[0] ==
                     static_cast<std::byte>(kSends - tr::net::kEgressControlDepth + (i - 1));
    check(newest, "then the newest frames in order: the lane shed its oldest");
    check(client.link_up() && !latch.fired_now() && client.drop_stats().dropped_tx == drops,
          "on the same connection, with no further drop");
}

/**
 * @brief #2816 (#2265's behaviour, on the core client): a PONG is a frame from no vertex, so
 *        it waits in the control lane behind a held write and goes out whole after it, never
 *        written into the middle of a frame from the receive path.
 */
void test_client_pong_waits_behind_a_held_frame() {
    std::printf(
        "transport_ws client — a PONG queues behind a held frame, never inside it (#2816):\n");
    parked_server_t srv;
    check(srv.lfd >= 0, "raw listener bound on an ephemeral loopback port");
    if (srv.lfd < 0) return;
    std::thread accepter = srv.serve();
    down_latch_t latch;
    frame_sink_t sink;
    tr::net::ws_client_transport_t client("127.0.0.1", srv.port, heap_egress_config());
    client.set_receiver(sink);
    client.set_link_state_notifier(&down_latch_t::notify, &latch);
    client.start_receiving();
    accepter.join();
    check(client.ok() && srv.cfd >= 0 && tr::testing::wait_until_up(client),
          "the client dialled and the server answered the handshake");
    if (!client.link_up() || srv.cfd < 0) return;

    const std::vector<std::byte> big(kHeldFrameBytes, std::byte{0x22});
    client.send(big);
    const std::array<std::byte, 4> ping_body{std::byte{0x50}, std::byte{0x51}, std::byte{0x52},
                                             std::byte{0x53}};
    std::vector<std::byte> ping;
    append_server_frame(ping, ws::opcode_t::PING, ping_body);
    write_bytes(srv.cfd, ping);
    // A liveness probe behind the PING: once it is delivered, the PING was read and answered.
    const std::array<std::byte, 2> probe{std::byte{0x01}, std::byte{0x02}};
    std::vector<std::byte> msg;
    append_server_frame(msg, ws::opcode_t::BINARY, probe);
    write_bytes(srv.cfd, msg);
    check(sink.wait_count(1, 4s), "the client read the PING and the message behind it");

    const auto got = read_frames(srv.cfd, 2, 20s);
    check(got.size() == 2, "the server read two whole frames: the stream never desynced");
    check(got.size() == 2 && got[0].op == ws::opcode_t::BINARY && got[0].body == big,
          "the held data frame first, whole");
    check(got.size() == 2 && got[1].op == ws::opcode_t::PONG &&
              std::ranges::equal(got[1].body, ping_body),
          "then the PONG, echoing the PING's payload");
    check(client.link_up() && !latch.fired_now() && client.drop_stats().dropped_tx == 0,
          "with the connection up and nothing dropped");
}

/** @brief A CLOSE payload: status @p code big-endian, then @p reason. */
std::vector<std::byte> close_payload(std::uint16_t code, std::string_view reason = {}) {
    std::vector<std::byte> p{static_cast<std::byte>(code >> 8),
                             static_cast<std::byte>(code & 0xFF)};
    for (const char c : reason) p.push_back(static_cast<std::byte>(c));
    return p;
}

/**
 * @brief #3126 — the client answers the server's CLOSE with one masked CLOSE that echoes its
 *        status code (RFC 6455 §5.5.1), then closes; a CLOSE with no status gets an empty one.
 */
void test_client_answers_a_close_with_a_close() {
    std::printf(
        "transport_ws client — a CLOSE is answered with one CLOSE, echoing its code (#3126):\n");
    std::vector<std::byte> close_frame;
    append_server_frame(close_frame, ws::opcode_t::CLOSE, close_payload(1000, "bye"));
    const auto got = drive_control_breach(close_frame);
    check(got.handshaken, "the client completed its opening handshake");
    const auto frames = decode_all(got.reply);
    check(frames.size() == 1 && frames[0].first == ws::opcode_t::CLOSE,
          "the client wrote back exactly one frame, a CLOSE: no second CLOSE");
    check(frames.size() == 1 && frames[0].second == close_payload(1000),
          "carrying the status code 1000 and no reason");
    check(got.reply.size() >= 2 && (std::to_integer<std::uint8_t>(got.reply[1]) & 0x80u) != 0,
          "masked, as every client frame is");
    check(got.peer_closed && got.link_down, "and the client then closed the connection");
    check(got.malformed_after == got.malformed_before, "a CLOSE is no breach");

    std::vector<std::byte> bare;
    append_server_frame(bare, ws::opcode_t::CLOSE, {});
    const auto none = drive_control_breach(bare);
    const auto bare_frames = decode_all(none.reply);
    check(bare_frames.size() == 1 && bare_frames[0].first == ws::opcode_t::CLOSE &&
              bare_frames[0].second.empty(),
          "a CLOSE with no status code is answered with an empty CLOSE");
}

/**
 * @brief #3126 — the server answers a peer's CLOSE with one unmasked CLOSE echoing its status
 *        code, then closes that session.
 */
void test_server_answers_a_close_with_a_close() {
    std::printf(
        "transport_ws server — a CLOSE is answered with one CLOSE, echoing its code (#3126):\n");
    tr::net::ws_server_transport_t server(0);
    check(server.ok(), "listen socket bound");
    const int cfd = tcp_connect(server.local_port());
    check(cfd >= 0 && raw_handshake(cfd), "a raw client completed the opening handshake");
    const auto close_bytes = masked_client_frame(ws::opcode_t::CLOSE, close_payload(1001, "away"),
                                                 {0x11, 0x22, 0x33, 0x44});
    write_bytes(cfd, close_bytes);
    bool closed = false;
    const auto reply =
        read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 3s, &closed);
    const auto frames = decode_all(reply);
    check(frames.size() == 1 && frames[0].first == ws::opcode_t::CLOSE,
          "the server wrote back exactly one frame, a CLOSE");
    check(frames.size() == 1 && frames[0].second == close_payload(1001),
          "carrying the status code 1001 and no reason");
    check(reply.size() >= 2 && (std::to_integer<std::uint8_t>(reply[1]) & 0x80u) == 0,
          "unmasked, as every server frame is");
    check(closed, "and the server then closed the session");
    ::close(cfd);
}

/**
 * @brief #3126 — a peer that sends CLOSE while it is not reading does not hold the connection:
 *        behind a frame its window still holds, the reply is dropped with the connection, and
 *        nothing is written into the middle of that frame.
 */
void test_client_close_behind_a_held_frame_does_not_hold_the_connection() {
    std::printf("transport_ws client — a CLOSE behind a held frame closes at once (#3126):\n");
    std::uint16_t port = 0;
    const int lfd = bind_ephemeral_listener(port);
    check(lfd >= 0, "raw listener bound");
    if (lfd < 0) return;
    const int small = 4096;
    ::setsockopt(lfd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    int cfd = -1;
    std::thread accepter([&] {
        cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd >= 0 && !answer_opening_handshake(cfd)) {
            ::close(cfd);
            cfd = -1;
        }
    });
    down_latch_t latch;
    frame_sink_t sink;
    tr::net::ws_client_config_t cfg{};
    cfg.memory.io = &tr::mem::heap_source();
    tr::net::ws_client_transport_t client("127.0.0.1", port, cfg);
    client.set_receiver(sink);
    client.set_link_state_notifier(&down_latch_t::notify, &latch);
    client.start_receiving();
    accepter.join();
    check(client.ok() && cfd >= 0 && tr::testing::wait_until_up(client),
          "the client dialled and the server answered");
    if (!client.link_up() || cfd < 0) {
        ::close(lfd);
        return;
    }
    const std::vector<std::byte> big(32u * 1024u * 1024u, std::byte{0x11});
    client.send(big);  // held: the server reads nothing
    std::vector<std::byte> close_frame;
    append_server_frame(close_frame, ws::opcode_t::CLOSE, close_payload(1000));
    write_bytes(cfd, close_frame);
    check(latch.wait(4s), "the client closed the connection on the CLOSE, held frame or not");
    // What reached the server: the start of the held frame and no CLOSE inside it.
    bool closed = false;
    const auto bytes =
        read_until(cfd, [](const std::vector<std::byte>&) { return false; }, 2s, &closed);
    check(closed, "the server saw the connection end");
    // The bytes are the start of the held frame: its header, then masked payload. Unmasked,
    // every payload byte that arrived must be the frame's own: a CLOSE spliced in would not be.
    const ws::header_t h = ws::detail::decode_header(bytes, false, ws::kNoPayloadCap);
    bool own = h.status == ws::decode_status_t::OK && h.op == ws::opcode_t::BINARY && h.masked &&
               h.len == big.size() && bytes.size() > h.size;
    for (std::size_t i = h.size; own && i < bytes.size(); ++i)
        own = (std::to_integer<std::uint8_t>(bytes[i]) ^ h.mask_key[(i - h.size) % 4]) == 0x11u;
    std::printf("       the server read %zu bytes of the held frame\n", bytes.size());
    check(own, "every byte the server read is the held frame's own: no CLOSE was written into it");
    ::close(cfd);
    ::close(lfd);
}

/**
 * @brief #3137 — a ws dial torn down during `shut_down()` reads down until it is destroyed:
 *        the fd its teardown keeps for the destructor is not a live connection.
 */
void test_link_up_false_after_a_teardown_during_shut_down() {
    std::printf("WS client — link_up() is false after a teardown during shut_down (#3137):\n");
    std::optional<tr::net::ws_server_transport_t> server;
    server.emplace(0);
    check(server->ok(), "server bound (ephemeral port)");
    tr::net::ws_client_transport_t client("127.0.0.1", server->local_port());
    check(client.ok() && client.start_receiving(), "dialled");
    check(tr::testing::wait_until_up(client), "the 101 arrived: link_up() is true");
    client.shut_down();
    check(!client.link_up(), "after shut_down: link_up() is false");
    server.reset();  // the server closes its end
    check(!client.link_up(), "after the server closed: still false, before the link is destroyed");
}

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    // #1438 — see tcp_test's twin of this guard: the `bus`-labelled cases below reach the
    // peer-named tier through `bus()`, which a build with no bus module answers null, so
    // running this suite there crashed rather than reporting. Skip, do not crash.
    if constexpr (!tr::net::kBusLinks)
        return tr::testing::skipped("ws_transport",
                                    "this build closed the ADR-0044 bus module out "
                                    "(kBusLinks = false); the peer-named tier under test "
                                    "does not exist here");
    test_handshake_and_frames();
    test_peer_open_before_response_is_readable();
    test_fragmented_message_rope();
    test_fragmented_message_span();
    test_reserved_frame_between_fragments_fails_the_connection();
    test_scatter_gather_send();
    test_client_server_roundtrip();
    test_multi_peer_bus();
    test_max_peers_cap();
    test_close_peer();
    test_flat_server_rejects_peer_receiver();
    test_flat_server_inbound_peer_only_inside_a_delivery();
    test_flat_server_up_on_first_session();
    test_peer_named_server_does_not_downgrade_to_flat();
    test_frame_pipelined_behind_the_101();
    test_push_on_connect_waits_for_start_receiving();
    test_client_answers_a_control_frame_at_the_bound_masked();
    test_client_fails_the_connection_on_an_oversize_control_frame();
    test_client_fails_the_connection_on_a_fragmented_control_frame();
    test_client_link_up_clears_on_peer_close();
    test_client_fails_the_connection_on_a_reserved_data_opcode();
    test_client_fails_the_connection_on_a_reserved_control_opcode();
    test_client_full_window_is_counted_drops_not_a_teardown();
    test_client_pong_waits_behind_a_held_frame();
    test_client_answers_a_close_with_a_close();
    test_server_answers_a_close_with_a_close();
    test_client_close_behind_a_held_frame_does_not_hold_the_connection();
    test_link_up_false_after_a_teardown_during_shut_down();
    return tr::testing::summary("ws_transport");
}
