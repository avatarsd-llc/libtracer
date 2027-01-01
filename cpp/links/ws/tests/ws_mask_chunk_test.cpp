/**
 * @file
 * @brief #3505: a WebSocket client's send draws one block, masks each payload byte once however
 *        slowly the socket takes it, and never writes the caller's bytes.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Built twice: against the library (`ws_mask_chunk`), where the block is the frame, and against
 * the link I/O pool preset (`ws_mask_chunk_pool`), where it is at most the 4 KiB pool's largest
 * class, 1 KiB, and a longer published value is masked through it a window at a time. The peer is
 * a raw socket that checks each frame byte for byte. A link-time wrap of the socket writes makes
 * the peer take a set number of bytes per wake, so a long frame leaves over many write turns.
 * Where the build carries the seal seam (`config_t::kWsSeal`, #2296), the same is asked of a
 * sealed client: a frame is sealed once, before it is masked, whichever turn writes it. And a
 * server's widest kept frame, 17 spans, draws nothing but itself however many turns it takes.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "libtracer/common/egress.hpp"
#include "libtracer/core/iov_table.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_source_backend.hpp"
#include "libtracer/core/value.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "own_thread_links.hpp"
#include "test_support.hpp"

namespace {

/** @brief Bytes the socket takes per wake, after which one write finds it full; 0: no limit. */
std::atomic<std::size_t> g_wake{0};
std::atomic<std::size_t> g_left{0};   /**< @brief Of those, what this wake still takes. */
std::atomic<bool> g_hold{false};      /**< @brief The socket takes nothing: every write is full. */
std::atomic<unsigned> g_last{0};      /**< @brief Writes made without the hold-for-more hint. */
std::atomic<std::size_t> g_masked{0}; /**< @brief Payload bytes copied through the mask. */

/** @brief The bytes a wrapped write may move now: 0 for a full socket. */
std::size_t allowed(std::size_t want, int flags) {
    if ((flags & MSG_MORE) == 0) g_last.fetch_add(1, std::memory_order_relaxed);
    const std::size_t wake = g_wake.load(std::memory_order_relaxed);
    if (wake == 0) return want;
    if (g_hold.load()) return 0;
    const std::size_t left = g_left.load(std::memory_order_relaxed);
    const std::size_t take = std::min(want, left);
    g_left.store(left == 0 ? wake : left - take, std::memory_order_relaxed);
    return take;
}

}  // namespace

extern "C" {
ssize_t __real_send(int fd, const void* buf, std::size_t n, int flags);
ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);

/** @brief The counter `mask_copy` reports each copied piece to (`LIBTRACER_COUNT_MASK_COPY`). */
void note_mask_copy(std::size_t n) noexcept { g_masked.fetch_add(n, std::memory_order_relaxed); }

ssize_t __wrap_send(int fd, const void* buf, std::size_t n, int flags) {
    const std::size_t take = allowed(n, flags);
    if (take != 0 || n == 0) return __real_send(fd, buf, take, flags);
    errno = EAGAIN;
    return -1;
}

ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    if (g_wake.load(std::memory_order_relaxed) == 0) {
        (void)allowed(0, flags);
        return __real_sendmsg(fd, msg, flags);
    }
    // One entry's worth, cut short: the caller resumes from any byte.
    return __wrap_send(fd, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len, flags);
}
}

namespace {

using tr::mem::kLinkIoBlockBytes;
using tr::testing::check;
using namespace std::chrono_literals;

/** @brief Whether a long published value goes out through a pool block. */
constexpr bool kPool = tr::mem::kLinkIoBytes != 0;
/** @brief The block the sizes sent are picked around: the pool's widest, else 64 KiB. */
constexpr std::size_t kBlock = kPool ? kLinkIoBlockBytes : 65536;
/** @brief Frame bytes that block holds. */
constexpr std::size_t kRoom = kBlock - sizeof(tr::net::egress_frame_t);
/** @brief A wake that cuts every block of either build short, at no boundary of either. */
constexpr std::size_t kShortWake = 509;

/** @brief The heap, counted: draws, the widest of them, bytes live; refuses one draw on
 *         request. */
class gate_source_t final : public tr::mem::block_source_t {
   public:
    gate_source_t() noexcept : block_source_t("gate") {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        const int nth = draws.fetch_add(1) + 1;
        if (nth == refuse_nth.load()) return nullptr;
        std::size_t w = widest.load();
        while (w < bytes && !widest.compare_exchange_weak(w, bytes)) {
        }
        live.fetch_add(bytes);
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        live.fetch_sub(bytes);
        tr::mem::heap_source().release(p, bytes, align);
    }
    /** @brief Count from zero, and refuse draw @p nth from here (0: none). */
    void arm(int nth) {
        draws = 0;
        widest = 0;
        refuse_nth = nth;
    }
    std::atomic<int> draws{0};
    std::atomic<int> refuse_nth{0};
    std::atomic<std::size_t> widest{0};
    std::atomic<std::size_t> live{0};
};

/** @brief Read @p into from its byte @p from off @p fd; false when the stream ended or stalled. */
bool read_into(int fd, std::vector<std::byte>& into, std::size_t from) {
    while (from < into.size()) {
        const ssize_t n = ::recv(fd, into.data() + from, into.size() - from, 0);
        if (n <= 0) return false;
        from += static_cast<std::size_t>(n);
    }
    return true;
}

/** @brief The next frame's payload off @p fd, unmasked; empty when the stream ended, stalled or
 *         is not a whole BINARY message, masked when @p masked (a client's) and not when not. */
std::vector<std::byte> next_frame(int fd, bool masked) {
    std::vector<std::byte> buf(2);
    if (!read_into(fd, buf, 0)) return {};
    tr::net::ws::header_t h;
    for (;;) {
        h = tr::net::ws::decode_header(buf, tr::net::ws::kNoPayloadCap);
        if (h.status != tr::net::ws::decode_status_t::NEED_MORE) break;
        const std::size_t have = buf.size();
        buf.resize(h.size);
        if (!read_into(fd, buf, have)) return {};
    }
    if (h.status != tr::net::ws::decode_status_t::OK || h.masked != masked || !h.fin ||
        h.op != tr::net::ws::opcode_t::BINARY)
        return {};
    std::vector<std::byte> body(h.len);
    if (!read_into(fd, body, 0)) return {};
    if (masked)
        for (std::size_t i = 0; i < body.size(); ++i) body[i] ^= std::byte{h.mask_key[i % 4]};
    return body;
}

/** @brief The raw peer: one connection, upgraded, whose frames the test reads one at a time. */
class raw_peer_t {
   public:
    raw_peer_t() {
        lfd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(local);
        check(::bind(lfd_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) == 0 &&
                  ::listen(lfd_, 1) == 0 &&
                  ::getsockname(lfd_, reinterpret_cast<sockaddr*>(&local), &len) == 0,
              "raw listener bound");
        port = ntohs(local.sin_port);
    }
    ~raw_peer_t() {
        ::close(fd_);
        ::close(lfd_);
    }
    raw_peer_t(const raw_peer_t&) = delete;
    raw_peer_t& operator=(const raw_peer_t&) = delete;

    /** @brief Accept the dial and answer its Upgrade, agreeing @p protocol unless it is empty. */
    void upgrade(std::string_view protocol) {
        fd_ = ::accept(lfd_, nullptr, nullptr);
        const timeval limit{.tv_sec = 20, .tv_usec = 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
        std::string req;
        for (char c = 0; !req.ends_with("\r\n\r\n") && ::recv(fd_, &c, 1, 0) == 1;) req += c;
        constexpr std::string_view kKey = "Sec-WebSocket-Key: ";
        const std::size_t at = req.find(kKey);
        if (at == std::string::npos) return;
        const std::string_view key =
            std::string_view(req).substr(at + kKey.size(), tr::net::ws::base64_len(16));
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " +
            std::string(tr::net::ws::accept_key(key).view()) +
            (protocol.empty() ? "" : "\r\nSec-WebSocket-Protocol: " + std::string(protocol)) +
            "\r\n\r\n";
        (void)::send(fd_, resp.data(), resp.size(), MSG_NOSIGNAL);
    }

    /** @brief The next frame's payload, unmasked; empty when the stream ended, stalled or is
     *         not a whole masked BINARY message. */
    std::vector<std::byte> next() const { return next_frame(fd_, true); }

    std::uint16_t port = 0;

   private:
    int lfd_ = -1;
    int fd_ = -1;
};

/** @brief @p n bytes no two of whose neighbouring words repeat. */
std::vector<std::byte> pattern(std::size_t n, unsigned seed) {
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i)
        out[i] = static_cast<std::byte>((i * 31 + (i >> 8) * 7 + seed) & 0xFFu);
    return out;
}

/** @brief A published value over @p bytes, in three links cut at odd offsets, on the platform
 *         heap: the preset's arena is smaller than the values sent. */
tr::graph::value_ref_t publish(const std::vector<std::byte>& bytes) {
    const std::array<std::size_t, 4> cut{0, bytes.size() / 5 + 1, bytes.size() / 2 + 3,
                                         bytes.size()};
    static tr::mem::source_backend_t heap{tr::mem::heap_source()};
    std::array<tr::view::view_t, 3> links;
    for (std::size_t i = 0; i < links.size(); ++i) {
        const std::size_t n = cut[i + 1] - cut[i];
        tr::view::segment_ptr_t seg = tr::view::segment_alloc(heap, n);
        std::memcpy(seg->bytes.data(), bytes.data() + cut[i], n);
        links[i] = tr::view::view_t{std::move(seg), 0, n};
    }
    return tr::graph::value_ref_t::adopt(
        tr::graph::value_t::make(std::span<const tr::view::view_t>(links), tr::mem::heap_source()));
}

/** @brief A published value over @p bytes in @p n links of about one length, on the heap. */
tr::graph::value_ref_t publish_in(const std::vector<std::byte>& bytes, std::size_t n) {
    static tr::mem::source_backend_t heap{tr::mem::heap_source()};
    std::vector<tr::view::view_t> links(n);
    for (std::size_t i = 0, at = 0; i < n; ++i) {
        const std::size_t len = (bytes.size() * (i + 1)) / n - at;
        tr::view::segment_ptr_t seg = tr::view::segment_alloc(heap, len);
        std::memcpy(seg->bytes.data(), bytes.data() + at, len);
        links[i] = tr::view::view_t{std::move(seg), 0, len};
        at += len;
    }
    return tr::graph::value_ref_t::adopt(
        tr::graph::value_t::make(std::span<const tr::view::view_t>(links), tr::mem::heap_source()));
}

/** @brief Whether @p value still reads as @p bytes. */
bool reads_as(const tr::graph::value_t& value, const std::vector<std::byte>& bytes) {
    std::size_t at = 0;
    bool same = value.total_length() == bytes.size();
    for (const tr::view::view_t& l : value.links()) {
        same = same && std::memcmp(l.bytes().data(), bytes.data() + at, l.length) == 0;
        at += l.length;
    }
    return same;
}

/** @brief @p head then @p body. */
std::vector<std::byte> joined(const std::vector<std::byte>& head,
                              const std::vector<std::byte>& body) {
    std::vector<std::byte> out = head;
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

/** @brief An upgraded client and its raw peer. */
struct link_t {
    explicit link_t(tr::mem::block_source_t* io, tr::net::ws_seal_t* seal = nullptr)
        : client(dial(io, seal)) {
        check(client.ok() && client.start_receiving(), "ws client dialled");
        peer.upgrade(seal == nullptr ? "" : kProtocol);
        check(tr::testing::wait_until_up(client), "ws client upgraded");
    }
    ~link_t() {
        g_hold = false;
        g_wake = 0;
    }
    link_t(const link_t&) = delete;
    link_t& operator=(const link_t&) = delete;

    void send_value(const std::vector<std::byte>& head, const tr::graph::value_t& value) {
        const std::array<std::span<const std::byte>, 2> parts{
            std::span<const std::byte>(head).first(head.size() / 2),
            std::span<const std::byte>(head).subspan(head.size() / 2)};
        client.send(parts, value, tr::graph::delivery_lane_t{});
    }
    std::uint32_t dropped() const { return client.drop_stats().dropped_tx; }

    raw_peer_t peer;
    tr::net::ws_client_transport_t client;

   private:
    static constexpr std::string_view kProtocol = "sealed-test";
    tr::net::ws_client_transport_t dial(tr::mem::block_source_t* io,
                                        tr::net::ws_seal_t* seal) const {
        tr::net::ws_client_config_t cfg{};
        cfg.seal = seal;
        if (seal != nullptr) cfg.subprotocol = kProtocol;
        if (io != nullptr) cfg.memory.io = io;
        return tr::net::ws_client_transport_t("127.0.0.1", peer.port, cfg);
    }
};

/** @brief A send returned every byte it drew, once its last write turn has ended. */
bool returned(const gate_source_t& src) {
    for (int i = 0; i < 5000 && src.live.load() != 0; ++i) std::this_thread::sleep_for(1ms);
    return src.live.load() == 0;
}

/** @brief A long retained send: one block, and the value another holder reads is untouched. */
void a_shared_value_is_masked_outside_it(bool cut_short) {
    std::printf("retained sends, the socket %s:\n", cut_short ? "cut short" : "open");
    gate_source_t src;
    link_t link(&src);
    check(returned(src), "the idle link holds nothing");
    const std::vector<std::byte> head = pattern(37, 5);
    for (const std::size_t len : {std::size_t{100}, kRoom - 37 - 14, kRoom - 37, std::size_t{16384},
                                  std::size_t{65536}, 4 * kBlock + 777}) {
        const std::vector<std::byte> bytes = pattern(len, 1);
        const tr::graph::value_ref_t value = publish(bytes);
        // Another subscriber's reference to the same published block, read all through the send.
        std::atomic<bool> done{false};
        std::atomic<bool> intact{true};
        std::thread other([&, held = value] {
            while (!done.load()) intact = intact && reads_as(*held, bytes);
        });
        src.arm(0);
        g_wake = cut_short ? kShortWake : 0;
        g_masked = 0;
        g_last = 0;
        link.send_value(head, *value);
        const bool arrived = link.peer.next() == joined(head, bytes);
        g_wake = 0;
        check(arrived, "the peer reads the message whole");
        done = true;
        other.join();
        check(intact && reads_as(*value, bytes), "the shared value's bytes never changed");
        const std::size_t frame = sizeof(tr::net::egress_frame_t) +
                                  tr::net::ws::detail::client_frame_bytes(head.size() + len);
        check(src.draws == 1 && src.widest == (kPool ? std::min(frame, kBlock) : frame),
              "one block, no wider than the pool's widest");
        check(g_masked == head.size() + len, "each byte is masked once");
        check(cut_short || g_last == 1, "every write but the frame's last is held for the next");
        check(returned(src), "and it went back");
        for (int i = 0; i < 1000 && value->use_count() != 1; ++i) std::this_thread::sleep_for(1ms);
        check(value->use_count() == 1, "the link let the value go");
    }
    check(link.dropped() == 0, "nothing was dropped");
}

/** @brief A send of borrowed bytes: one block, the masked frame, at every length. */
void borrowed_bytes_take_one_block(bool cut_short) {
    std::printf("borrowed sends, the socket %s:\n", cut_short ? "cut short" : "open");
    gate_source_t src;
    link_t link(&src);
    check(returned(src), "the idle link holds nothing");
    for (const std::size_t len : {std::size_t{0}, std::size_t{100}, kRoom, std::size_t{16384},
                                  std::size_t{65536}, 40 * std::size_t{1000} + 20 * kRoom}) {
        const std::vector<std::byte> bytes = pattern(len, 9);
        const std::vector<std::byte> before = bytes;
        const std::span<const std::byte> all(bytes);
        const std::array<std::span<const std::byte>, 4> parts{
            all.first(len / 3), {}, all.subspan(len / 3, len / 4), all.subspan(len / 3 + len / 4)};
        const std::size_t wire = tr::net::ws::detail::client_frame_bytes(len);
        src.arm(0);
        g_wake = cut_short ? kShortWake : 0;
        link.client.send(std::span<const std::span<const std::byte>>(parts));
        const bool arrived = len == 0 || link.peer.next() == bytes;
        if (len == 0) (void)link.peer.next();
        g_wake = 0;
        check(arrived, "the peer reads the message whole");
        check(bytes == before, "the caller's bytes are untouched");
        check(src.draws == 1 && src.widest == sizeof(tr::net::egress_frame_t) + wire,
              "one block, the frame");
        check(returned(src), "and it went back");
    }
    check(link.dropped() == 0, "nothing was dropped");
}

/** @brief Whichever draw of a frame is refused, no byte of it reaches the wire. */
void a_refused_block_drops_the_frame_whole() {
    std::printf("a refused draw:\n");
    gate_source_t src;
    link_t link(&src);
    check(returned(src), "the idle link holds nothing");
    const std::vector<std::byte> bytes = pattern(3 * kRoom + 5, 3);
    const std::vector<std::byte> small = pattern(20, 4);
    const std::vector<std::byte> head = pattern(11, 6);
    const tr::graph::value_ref_t value = publish(bytes);
    const std::uint32_t dropped0 = link.dropped();
    src.arm(1);
    link.client.send(bytes);
    src.arm(1);
    link.send_value(head, *value);
    check(value->use_count() == 1, "a refused retained send keeps nothing");
    check(link.dropped() == dropped0 + 2, "each is one counted drop");
    src.arm(0);
    link.client.send(small);
    check(link.peer.next() == small, "the next message follows on a stream in step");

    // Refused behind a frame part-written: that frame finishes, and the stream stays in step.
    src.arm(0);
    g_wake = kShortWake;
    link.send_value(head, *value);
    src.arm(1);
    link.client.send(bytes);
    src.arm(0);
    link.client.send(small);
    check(link.peer.next() == joined(head, bytes), "the frame on the wire finishes whole");
    check(link.peer.next() == small, "and the next message follows it");
    g_wake = 0;
    check(link.dropped() == dropped0 + 3, "the refused one is one counted drop");
    check(link.client.link_up() && returned(src), "the link stays up and holds nothing");
}

/** @brief A peer that takes 8 KiB per wake: each byte of a published value is masked once, however
 *         many write turns the frame takes (ADR-0087 §7: at most one copy per frame). */
void a_slow_peer_costs_one_mask() {
    std::printf("a peer that takes 8 KiB per wake:\n");
    gate_source_t src;
    link_t link(&src);
    check(returned(src), "the idle link holds nothing");
    const std::vector<std::byte> head = pattern(37, 5);
    for (const std::size_t len :
         {std::size_t{64}, std::size_t{1024}, std::size_t{16384}, std::size_t{1024} * 1024}) {
        const std::vector<std::byte> bytes = pattern(len, 1);
        const tr::graph::value_ref_t value = publish(bytes);
        g_left = 0;
        g_wake = 8192;
        g_masked = 0;
        link.send_value(head, *value);
        check(link.peer.next() == joined(head, bytes), "the peer reads the message whole");
        g_wake = 0;
        std::printf("  %zu B: %zu bytes masked\n", len, g_masked.load());
        check(g_masked == head.size() + len, "each byte is masked once");
        check(returned(src), "the block went back");
    }
    check(link.dropped() == 0, "nothing was dropped");
}

/**
 * @brief The widest frame a sender keeps: a server's, of a value in as many links as a record
 *        lays out on the stack and no head of its own, so 17 spans. Cut short over many write
 *        turns, it draws its frame and nothing else, so no full source refuses it part-written.
 */
void the_widest_kept_frame_draws_no_table() {
    std::printf("a server frame of %zu spans, the socket cut short:\n", tr::net::kMaxInlineIov + 1);
    gate_source_t src;
    tr::net::ws_server_config_t cfg{};
    cfg.memory.io = &src;
    tr::net::ws_server_transport_t server(0, cfg);
    check(server.ok(), "ws server bound");
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(server.local_port());
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const timeval limit{.tv_sec = 20, .tv_usec = 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
    constexpr std::string_view kUpgrade =
        "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    std::string resp;
    const bool sent = ::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
                      ::send(fd, kUpgrade.data(), kUpgrade.size(), MSG_NOSIGNAL) ==
                          static_cast<ssize_t>(kUpgrade.size());
    for (char c = 0; sent && !resp.ends_with("\r\n\r\n") && ::recv(fd, &c, 1, 0) == 1;) resp += c;
    check(resp.starts_with("HTTP/1.1 101"), "raw client upgraded");
    std::size_t open = 0;
    for (int i = 0; i < 5000 && open == 0; ++i) {
        server.enumerate_peers([&](std::string_view) { ++open; });
        if (open == 0) std::this_thread::sleep_for(1ms);
    }
    check(open == 1 && returned(src), "the server holds the peer open, and nothing else");

    const std::vector<std::byte> bytes = pattern(tr::net::kMaxInlineIov * 700 + 5, 7);
    const tr::graph::value_ref_t value = publish_in(bytes, tr::net::kMaxInlineIov);
    src.arm(2);  // the frame is the first draw; a gather table would be the second
    g_left = 0;
    g_wake = kShortWake;
    server.send({}, *value, tr::graph::delivery_lane_t{});
    const bool arrived = next_frame(fd, false) == bytes;
    g_wake = 0;
    check(arrived, "the peer reads the message whole");
    check(src.draws == 1, "the frame is the one draw: its write turns drew no table");
    check(server.drop_stats().dropped_tx == 0 && returned(src),
          "nothing was dropped, and the frame went back");
    ::close(fd);
}

/** @brief A frame keeps a value of as many links as a write turn's stack table holds after the
 *         head, and refuses one more, whichever link draws it. */
void a_frame_keeps_no_wider_value() {
    std::printf("a kept value of %zu links and of one more:\n", tr::net::kMaxInlineIov);
    gate_source_t src;
    src.arm(0);
    const std::vector<std::byte> bytes = pattern(170, 3);
    const std::array<std::byte, 4> head{};
    const std::span<const std::byte> one[1] = {head};
    for (const std::size_t n : {tr::net::kMaxInlineIov, tr::net::kMaxInlineIov + 1}) {
        const tr::graph::value_ref_t value = publish_in(bytes, n);
        tr::net::egress_frame_t* const f = tr::net::egress_frame_t::make(src, one, &*value);
        check((f != nullptr) == (n <= tr::net::kMaxInlineIov),
              n <= tr::net::kMaxInlineIov ? "the widest is kept" : "one link more is refused");
        tr::net::egress_frame_t::release(f);
        check(value->use_count() == 1 && returned(src), "and nothing is held after");
    }
}

/** @brief On the pool itself: long retained sends take one block of its largest class. */
void the_pool_serves_long_sends() {
    if constexpr (tr::mem::kLinkIoBytes != 0) {
        std::printf("from the %zu B pool, blocks of %zu B:\n", tr::mem::kLinkIoBytes,
                    kLinkIoBlockBytes);
        const auto stats = [] { return tr::mem::io_source().stats(); };
        const auto idle = [&] {
            for (int i = 0; i < 5000 && stats().in_use != 0; ++i) std::this_thread::sleep_for(1ms);
            return stats().in_use == 0;
        };
        link_t link(nullptr);
        check(idle(), "the idle link holds nothing");
        const std::vector<std::byte> head = pattern(60, 5);
        for (const bool cut_short : {false, true}) {
            for (const std::size_t len : {std::size_t{16384}, std::size_t{65536}}) {
                const std::vector<std::byte> bytes = pattern(len, 2);
                const tr::graph::value_ref_t value = publish(bytes);
                g_wake = cut_short ? kShortWake : 0;
                link.send_value(head, *value);
                check(link.peer.next() == joined(head, bytes), "the peer reads the message whole");
                g_wake = 0;
                check(idle(), "the block went back");
            }
        }
        check(stats().peak == kLinkIoBlockBytes, "the pool's peak is one block");
        check(stats().refused == 0 && link.dropped() == 0, "nothing was refused");

        // Borrowed bytes are copied: a frame one block holds is served, a wider one is not.
        const std::vector<std::byte> fits = pattern(kRoom - 8, 7);
        link.client.send(fits);
        check(link.peer.next() == fits, "a borrowed send of one block is served");
        check(idle(), "and gives it back");
        const std::vector<std::byte> wide = pattern(16384, 8);
        link.client.send(wide);
        check(stats().refused == 1 && link.dropped() == 1,
              "one past the class is refused, counted");
        check(idle(), "and holds nothing");
        link.client.send(fits);
        check(link.peer.next() == fits, "the next message follows on a stream in step");
    }
}

/**
 * @brief A seal whose output only one order of work can produce: a counter for a nonce, a
 *        keystream made from it, and a tag over the sealed bytes. A frame masked before it is
 *        sealed, sealed twice, or sealed ahead of one written before it does not open.
 */
class counting_seal_t final : public tr::net::ws_seal_t {
   public:
    void opened(std::uint32_t /*at*/, tr::net::ws_seal_slot_t& slot) override {
        slot.bound = 65536;
    }
    tr::view::view_t open(std::uint32_t /*at*/, tr::net::ws_seal_slot_t& /*slot*/,
                          tr::view::view_t /*message*/) override {
        return {};
    }
    bool admits(std::size_t /*bytes*/) override { return true; }
    bool seal(tr::net::ws_seal_slot_t& /*slot*/, std::span<const std::byte> frame,
              std::span<std::byte> out) override {
        const std::uint64_t nonce = sealed.fetch_add(1);
        out[0] = kType;
        std::memcpy(out.data() + 1, &nonce, sizeof(nonce));
        for (std::size_t i = 0; i < frame.size(); ++i)
            out[kSealHead + i] = frame[i] ^ stream(nonce, i);
        const auto tag = tag_of(out.first(kSealHead + frame.size()));
        std::memcpy(out.data() + kSealHead + frame.size(), tag.data(), tag.size());
        return true;
    }
    void gone(tr::net::ws_seal_slot_t& /*slot*/) noexcept override {}

    /** @brief The frame inside message @p m, the @p nonce th sealed; empty when it is not that. */
    static std::vector<std::byte> unseal(const std::vector<std::byte>& m, std::uint64_t nonce) {
        if (m.size() < kSealBytes || m[0] != kType ||
            std::memcmp(m.data() + 1, &nonce, sizeof(nonce)) != 0)
            return {};
        const std::size_t end = m.size() - (kSealBytes - kSealHead);
        const auto tag = tag_of(std::span(m).first(end));
        if (std::memcmp(m.data() + end, tag.data(), tag.size()) != 0) return {};
        std::vector<std::byte> out(m.begin() + kSealHead, m.begin() + std::ptrdiff_t(end));
        for (std::size_t i = 0; i < out.size(); ++i) out[i] ^= stream(nonce, i);
        return out;
    }

    std::atomic<std::uint64_t> sealed{0}; /**< @brief Frames sealed, and the next nonce. */

   private:
    static constexpr std::byte kType{0x04};
    static std::byte stream(std::uint64_t nonce, std::size_t i) {
        return static_cast<std::byte>((nonce * 37 + i * 13 + (i >> 8) * 5 + 0x5A) & 0xFFu);
    }
    static std::array<std::byte, kSealBytes - kSealHead> tag_of(std::span<const std::byte> bytes) {
        std::uint64_t h = 0xcbf29ce484222325u;
        for (const std::byte b : bytes)
            h = (h ^ std::to_integer<std::uint64_t>(b)) * 0x100000001b3u;
        std::array<std::byte, kSealBytes - kSealHead> tag{};
        std::memcpy(tag.data(), &h, sizeof(h));
        std::memcpy(tag.data() + sizeof(h), &h, sizeof(h));
        return tag;
    }
};

/** @brief Sealed frames written a few bytes per turn: one sealed when it is built, two that wait
 *         behind it and are sealed at their own first write, each in one block, never staged. */
void a_sealed_frame_is_sealed_once_then_masked() {
    std::printf("sealed sends, over many write turns:\n");
    gate_source_t src;
    counting_seal_t seal;
    link_t link(&src, &seal);
    check(returned(src), "the idle link holds nothing");
    const std::vector<std::byte> head = pattern(37, 5);
    std::uint64_t nonce = 0;
    for (const std::size_t len : {std::size_t{300}, kRoom, std::size_t{16384}, 2 * kBlock + 77}) {
        const std::vector<std::byte> bytes = pattern(len, 1);
        const std::vector<std::byte> borrowed = pattern(len + 3, 2);
        const tr::graph::value_ref_t value = publish(bytes);
        src.arm(0);
        g_left = 0;
        g_wake = len / 7;
        g_hold = true;
        link.send_value(head, *value);
        check(seal.sealed == nonce + 1, "a frame the writer takes at once is sealed there");
        link.send_value(head, *value);
        link.client.send(borrowed);
        check(seal.sealed == nonce + 1, "one that waits is not sealed yet");
        check(src.draws == 4 &&
                  src.widest == sizeof(tr::net::egress_frame_t) +
                                    tr::net::ws::detail::client_frame_bytes(
                                        head.size() + len + tr::net::ws_seal_t::kSealBytes),
              "three frames of one whole block each, pool or not, and the lane's queue");
        check(value->use_count() == 1, "and keeps no reference to the value");
        g_hold = false;
        const std::vector<std::byte> whole = joined(head, bytes);
        check(counting_seal_t::unseal(link.peer.next(), nonce) == whole, "the first opens");
        check(counting_seal_t::unseal(link.peer.next(), nonce + 1) == whole, "the second opens");
        check(counting_seal_t::unseal(link.peer.next(), nonce + 2) == borrowed, "the third opens");
        g_wake = 0;
        nonce += 3;
        check(seal.sealed == nonce, "each was sealed once, in the order of the wire");
        check(reads_as(*value, bytes), "the shared value's bytes never changed");
        check(returned(src), "the blocks went back");
    }
    check(link.dropped() == 0, "nothing was dropped");
}

/** @brief On the pool itself: a sealed frame one block holds is served over many turns; a wider
 *         one is refused before it is sealed, so the next one's nonce follows on. */
void the_pool_serves_sealed_sends() {
    if constexpr (tr::mem::kLinkIoBytes != 0) {
        std::printf("sealed sends from the %zu B pool:\n", tr::mem::kLinkIoBytes);
        counting_seal_t seal;
        link_t link(nullptr, &seal);
        const std::vector<std::byte> head = pattern(37, 5);
        const std::size_t most = kRoom - head.size() - tr::net::ws_seal_t::kSealBytes - 8;
        std::uint64_t nonce = 0;
        for (const std::size_t len : {std::size_t{100}, most, most + 1, std::size_t{16384}, most}) {
            const std::vector<std::byte> bytes = pattern(len, 1);
            const tr::graph::value_ref_t value = publish(bytes);
            const std::uint32_t dropped = link.dropped();
            g_left = 0;
            g_wake = 97;
            link.send_value(head, *value);
            if (len <= most) {
                check(counting_seal_t::unseal(link.peer.next(), nonce++) == joined(head, bytes),
                      "a frame of one block arrives and opens");
                check(link.dropped() == dropped, "and nothing was dropped");
            } else {
                check(link.dropped() == dropped + 1, "a wider one is one counted drop");
            }
            g_wake = 0;
            check(seal.sealed == nonce, "only a frame that is written is sealed");
        }
    }
}

}  // namespace

int main() {
    if constexpr (!tr::net::kLinkThreads) return tr::testing::skip_own_thread_links();
    the_pool_serves_long_sends();
    for (const bool cut_short : {false, true}) {
        a_shared_value_is_masked_outside_it(cut_short);
        borrowed_bytes_take_one_block(cut_short);
    }
    a_slow_peer_costs_one_mask();
    a_refused_block_drops_the_frame_whole();
    the_widest_kept_frame_draws_no_table();
    a_frame_keeps_no_wider_value();
    if constexpr (tr::net::kWsSeal) {
        a_sealed_frame_is_sealed_once_then_masked();
        the_pool_serves_sealed_sends();
    }
    return tr::testing::summary("ws_mask_chunk");
}
