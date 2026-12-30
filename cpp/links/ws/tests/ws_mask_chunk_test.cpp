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
std::atomic<unsigned> g_last{0};      /**< @brief Writes made without the hold-for-more hint. */
std::atomic<std::size_t> g_masked{0}; /**< @brief Payload bytes copied through the mask. */

/** @brief The bytes a wrapped write may move now: 0 for a full socket. */
std::size_t allowed(std::size_t want, int flags) {
    if ((flags & MSG_MORE) == 0) g_last.fetch_add(1, std::memory_order_relaxed);
    const std::size_t wake = g_wake.load(std::memory_order_relaxed);
    if (wake == 0) return want;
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

    /** @brief Accept the dial and answer its Upgrade. */
    void upgrade() {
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
            std::string(tr::net::ws::accept_key(key).view()) + "\r\n\r\n";
        (void)::send(fd_, resp.data(), resp.size(), MSG_NOSIGNAL);
    }

    /** @brief The next frame's payload, unmasked; empty when the stream ended, stalled or is
     *         not a whole masked BINARY message. */
    std::vector<std::byte> next() {
        std::vector<std::byte> buf(2);
        if (!read(buf, 0)) return {};
        tr::net::ws::header_t h;
        for (;;) {
            h = tr::net::ws::decode_header(buf, tr::net::ws::kNoPayloadCap);
            if (h.status != tr::net::ws::decode_status_t::NEED_MORE) break;
            const std::size_t have = buf.size();
            buf.resize(h.size);
            if (!read(buf, have)) return {};
        }
        if (h.status != tr::net::ws::decode_status_t::OK || !h.masked || !h.fin ||
            h.op != tr::net::ws::opcode_t::BINARY)
            return {};
        std::vector<std::byte> body(h.len);
        if (!read(body, 0)) return {};
        for (std::size_t i = 0; i < body.size(); ++i) body[i] ^= std::byte{h.mask_key[i % 4]};
        return body;
    }

    std::uint16_t port = 0;

   private:
    bool read(std::vector<std::byte>& into, std::size_t from) const {
        while (from < into.size()) {
            const ssize_t n = ::recv(fd_, into.data() + from, into.size() - from, 0);
            if (n <= 0) return false;
            from += static_cast<std::size_t>(n);
        }
        return true;
    }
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
    explicit link_t(tr::mem::block_source_t* io) : client(dial(io)) {
        check(client.ok() && client.start_receiving(), "ws client dialled");
        peer.upgrade();
        check(tr::testing::wait_until_up(client), "ws client upgraded");
    }
    ~link_t() { g_wake = 0; }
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
    tr::net::ws_client_transport_t dial(tr::mem::block_source_t* io) const {
        tr::net::ws_client_config_t cfg{};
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
    return tr::testing::summary("ws_mask_chunk");
}
