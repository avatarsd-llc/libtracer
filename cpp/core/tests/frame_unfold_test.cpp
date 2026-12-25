/**
 * @file
 * @brief #3350: the docs' byte-by-byte frames, generated from the library and checked against
 *        the page include that shows them.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The concept page `docs/concepts/more-per-send.md` unfolds every way of doing more per frame
 * and per send as wire bytes, down to each nested TLV. No byte on that page is typed: this
 * program produces every frame through the library's own calls, decodes it with the library's
 * own TLV decoder, and writes the annotated hex as Markdown. Run as the `frame_unfold` test, it
 * compares that text with the checked-in include (its one argument) and fails on any drift,
 * printing the fresh text, each line prefixed `FRAMES|`, so the include is regenerated from the
 * log.
 *
 * - **Graph frames** (single writes, a BATCH, STREAM entries, a timeline with `dt_ns`, an
 *   `assign` + `propagate` flush, a FOLD, a forwarded frame with a PAIR route) come from real
 *   `graph_t` and `fwd_router_t` nodes, joined by an in-memory link that queues each frame and
 *   hands it on in order when the test pumps it. Its tap records each frame with the egress
 *   lane it was sent in.
 * - **Link framing** (WebSocket, TCP) is what the real links write: a server link and a dialled
 *   TCP link over loopback, with `send` and `sendmsg` wrapped at link time
 *   (`-Wl,--wrap=send,--wrap=sendmsg`) to record each write's bytes and its `MSG_MORE` flag.
 * - **Noise** is `transport_cipher_t` under the RFC-0033 Appendix A test keys, read from
 *   `noise/nnpsk0-appendix-a/transcript.json`, so the ciphertext is deterministic.
 *
 * Cross-checks: the two batch values are byte-exact against `stream/batch-composed-standalone`
 * and `stream/batch-time-roundtrip`, and the Appendix A `ping` datagram is resealed and compared
 * with the transcript before any frame is sealed.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "libtracer/common/egress.hpp"
#include "libtracer/common/length_prefix_framer.hpp"
#include "libtracer/core/batch.hpp"
#include "libtracer/core/path_element.hpp"
#include "libtracer/core/tlv_arena.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/noise/security_noise.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "libtracer/ws/ws.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"

using tr::testing::check;

namespace {

using bytes_t = std::vector<std::byte>;

// --- the socket writes the real links make ---------------------------------------------------

/** @brief One write a wrapper saw on the connection under test. */
struct write_seen_t {
    bool more = false; /**< @brief The call carried `MSG_MORE`. */
    bytes_t bytes;     /**< @brief The bytes the call wrote. */
};

std::mutex g_m;                   /**< @brief Guards the three below. */
std::uint16_t g_port = 0;         /**< @brief The port under test; 0 records nothing. */
bool g_local = true;              /**< @brief Match the writer's local port (else its peer's). */
std::vector<write_seen_t> g_seen; /**< @brief The writes seen, in call order. */

/** @brief The port of @p fd 's local (@p peer false) or remote end, or 0. */
std::uint16_t port_of(int fd, bool peer) {
    sockaddr_in a{};
    socklen_t len = sizeof(a);
    const int rc = peer ? ::getpeername(fd, reinterpret_cast<sockaddr*>(&a), &len)
                        : ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
    return rc == 0 ? ntohs(a.sin_port) : 0;
}

/** @brief Record the @p n bytes of @p iov a write on @p fd took, when it is under test. */
void record(int fd, int flags, const iovec* iov, std::size_t iovcnt, ssize_t n) {
    if (n <= 0) return;
    const std::lock_guard lock(g_m);
    if (g_port == 0 || port_of(fd, !g_local) != g_port) return;
    write_seen_t w{.more = (flags & MSG_MORE) != 0, .bytes = {}};
    auto left = static_cast<std::size_t>(n);
    for (std::size_t i = 0; i < iovcnt && left > 0; ++i) {
        const std::size_t take = std::min(left, iov[i].iov_len);
        const auto* p = static_cast<const std::byte*>(iov[i].iov_base);
        w.bytes.insert(w.bytes.end(), p, p + take);
        left -= take;
    }
    g_seen.push_back(std::move(w));
}

}  // namespace

extern "C" {
ssize_t __real_send(int fd, const void* buf, std::size_t len, int flags);
ssize_t __real_sendmsg(int fd, const msghdr* msg, int flags);

/** @brief The link-time wrap of `send(2)`: write, then record what was written. */
ssize_t __wrap_send(int fd, const void* buf, std::size_t len, int flags) {
    const ssize_t n = __real_send(fd, buf, len, flags);
    const iovec one{const_cast<void*>(buf), len};
    record(fd, flags, &one, 1, n);
    return n;
}

/** @brief The link-time wrap of `sendmsg(2)`: write, then record what was written. */
ssize_t __wrap_sendmsg(int fd, const msghdr* msg, int flags) {
    const ssize_t n = __real_sendmsg(fd, msg, flags);
    record(fd, flags, msg->msg_iov, msg->msg_iovlen, n);
    return n;
}
}

namespace {

// --- formatting ------------------------------------------------------------------------------

/** @brief printf into a std::string. */
template <typename... A>
std::string fmt(const char* f, A... a) {
    std::array<char, 512> buf{};
    const int n = std::snprintf(buf.data(), buf.size(), f, a...);
    return std::string(buf.data(),
                       n < 0 ? 0 : std::min<std::size_t>(std::size_t(n), buf.size() - 1));
}

/** @brief @p b as lower-case hex pairs separated by spaces. */
std::string hex(std::span<const std::byte> b) {
    std::string s;
    for (std::size_t i = 0; i < b.size(); ++i) {
        if (i) s += ' ';
        s += fmt("%02x", unsigned(std::to_integer<std::uint8_t>(b[i])));
    }
    return s;
}

/** @brief @p b as one hex run, no spaces. */
std::string hex_run(std::span<const std::byte> b) {
    std::string s;
    for (const std::byte x : b) s += fmt("%02x", unsigned(std::to_integer<std::uint8_t>(x)));
    return s;
}

/** @brief Little-endian unsigned read of @p b (at most 8 bytes). */
std::uint64_t le(std::span<const std::byte> b) {
    std::uint64_t v = 0;
    for (std::size_t i = b.size(); i-- > 0;) v = (v << 8) | std::to_integer<std::uint8_t>(b[i]);
    return v;
}

/** @brief The bytes of @p r, flattened. */
bytes_t flat(const tr::view::rope_t& r) {
    bytes_t out;
    r.walk([&out](std::span<const std::byte> b) { out.insert(out.end(), b.begin(), b.end()); });
    return out;
}

/** @brief One row of an unfolded frame: its offset, its bytes, its depth and what it is. */
struct row_t {
    std::size_t off = 0;
    std::span<const std::byte> bytes;
    int depth = 0;
    std::string what;
};

/**
 * @brief An annotated hex listing of one buffer: offset, bytes (8 per line), field, nesting.
 *
 * Every byte of the buffer must land in exactly one row, in order: @ref complete checks it, so
 * a listing cannot skip or repeat a byte.
 */
class unfold_t {
   public:
    explicit unfold_t(std::span<const std::byte> buf) : buf_(buf) {}

    /** @brief A row for @p b, which lies inside the buffer. */
    void add(std::span<const std::byte> b, int depth, std::string what) {
        rows_.push_back({std::size_t(b.data() - buf_.data()), b, depth, std::move(what)});
    }
    /** @brief A row with no bytes of its own: a reading of the row above. */
    void note(int depth, std::string what) {
        rows_.push_back({kNoOffset, {}, depth, std::move(what)});
    }
    /** @brief Whether the rows tile the buffer exactly, in order. */
    [[nodiscard]] bool complete() const {
        std::size_t at = 0;
        for (const row_t& r : rows_) {
            if (r.off == kNoOffset) continue;
            if (r.off != at) return false;
            at += r.bytes.size();
        }
        return at == buf_.size();
    }
    /** @brief The listing, as the body of a `text` fence. */
    [[nodiscard]] std::string render() const {
        std::string s = "  off  bytes                    field\n";
        for (const row_t& r : rows_) {
            const std::string pad(std::size_t(2 * r.depth), ' ');
            if (r.off == kNoOffset) {
                s += fmt("%5s  %-23s  %s%s\n", "", "", pad.c_str(), r.what.c_str());
                continue;
            }
            for (std::size_t i = 0; i < r.bytes.size() || i == 0; i += 8) {
                const auto chunk = r.bytes.subspan(i, std::min<std::size_t>(8, r.bytes.size() - i));
                const std::string text = i == 0 ? pad + r.what : std::string{};
                std::string line = fmt("%5zu  %-23s  ", r.off + i, hex(chunk).c_str()) + text;
                while (!line.empty() && line.back() == ' ') line.pop_back();
                s += line + "\n";
            }
        }
        return s;
    }

   private:
    static constexpr std::size_t kNoOffset = ~std::size_t{0};
    std::span<const std::byte> buf_;
    std::vector<row_t> rows_;
};

// --- the TLV walk ----------------------------------------------------------------------------

/** @brief How to read a BATCH's children: what the stream's descriptor would say. */
struct shape_t {
    bool offsets = false;    /**< @brief A non-uniform stream: an i32 offset run follows TIME. */
    std::uint16_t width = 0; /**< @brief A packed block of samples this wide, else framed. */
};

using tr::wire::type_t;

/** @brief The reference-05 name of @p t. */
std::string type_name(type_t t) {
    switch (t) {
        case type_t::VALUE:
            return "VALUE";
        case type_t::NAME:
            return "NAME";
        case type_t::SUBSCRIBER:
            return "SUBSCRIBER";
        case type_t::PATH:
            return "PATH";
        case type_t::POINT:
            return "POINT";
        case type_t::STATUS:
            return "STATUS";
        case type_t::SETTINGS:
            return "SETTINGS";
        case type_t::TIME:
            return "TIME";
        case type_t::FWD:
            return "FWD";
        case type_t::FIELD:
            return "FIELD";
        case type_t::PATH_REF_REVERSE:
            return "PATH_REF_REVERSE";
        case type_t::BATCH:
            return "BATCH";
        default:
            return fmt("type 0x%02x", unsigned(t));
    }
}

/** @brief An opaque payload read as the unsigned integer its width suggests. */
std::string number(std::span<const std::byte> p) {
    switch (p.size()) {
        case 1:
            return fmt("u8 %u", unsigned(le(p)));
        case 2:
            return fmt("u16 LE %u", unsigned(le(p)));
        case 4:
            return fmt("u32 LE %lu", static_cast<unsigned long>(le(p)));
        case 8:
            return fmt("u64 LE %llu", static_cast<unsigned long long>(le(p)));
        default:
            return fmt("%zu bytes", p.size());
    }
}

/** @brief A walk over one decoded frame, writing rows into an @ref unfold_t. */
class tlv_walk_t {
   public:
    tlv_walk_t(unfold_t& u, const tr::wire::tlv_arena_t& a, shape_t shape)
        : u_(u), a_(a), shape_(shape) {}

    /** @brief Node @p i and its subtree, at @p depth, in the role @p role. */
    void node(std::uint32_t i, int depth, const std::string& role) {
        const tr::wire::arena_tlv_t& n = a_[i];
        const auto head = n.wire.first(n.wire.size() - n.body.size());
        const auto opt = std::to_integer<std::uint8_t>(n.wire[1]);
        std::string what =
            (role.empty() ? "" : role + ": ") + type_name(n.type) + fmt(", len %zu", n.body.size());
        if (opt != 0) what += fmt(", opt 0x%02x%s", unsigned(opt), (opt & 0x40) ? " (PL)" : "");
        if (opt & 0x40) {
            u_.add(head, depth, what);
            children(i, depth + 1);
            return;
        }
        leaf(n, head, depth, what, role);
    }

   private:
    /** @brief The children of structured node @p i, each with the role its place gives it. */
    void children(std::uint32_t i, int depth) {
        const type_t parent = a_[i].type;
        int k = 0;
        int paths = 0;
        int samples = 0;
        bool after_time = false;
        std::string last_name;
        for (std::uint32_t j = i + 1; j < a_[i].end; j = a_[j].end, ++k) {
            const type_t t = a_[j].type;
            std::string role;
            if (parent == type_t::FWD) {
                if (k == 0 && t == type_t::VALUE)
                    role = "op";
                else if (t == type_t::PATH)
                    role = ++paths == 1 ? "dst" : "src";
                else if (t == type_t::FIELD)
                    role = "field selector";
                else if (t == type_t::PATH_REF_REVERSE)
                    role = "reverse route";
                else
                    role = "payload";
            } else if (parent == type_t::BATCH) {
                if (t == type_t::TIME) {
                    role = "base";
                    after_time = true;
                } else if (after_time && shape_.offsets) {
                    role = "offsets";
                    after_time = false;
                } else if (shape_.width != 0) {
                    role = "packed block";
                } else {
                    role = fmt("sample %d", samples++);
                    after_time = false;
                }
            } else if (parent == type_t::SETTINGS && t == type_t::VALUE) {
                role = last_name == "delivery_policy" ? "delivery policy word" : "value";
            } else if (parent == type_t::FIELD) {
                role = t == type_t::NAME ? "field" : "index mode";
            } else if (parent == type_t::POINT) {
                role = t == type_t::NAME ? "name" : t == type_t::VALUE ? "value" : "branch";
            } else if (parent == type_t::SUBSCRIBER) {
                role = t == type_t::SETTINGS ? "settings" : "target";
            }
            if (t == type_t::NAME)
                last_name.assign(reinterpret_cast<const char*>(a_[j].body.data()),
                                 a_[j].body.size());
            node(j, depth, role);
        }
    }

    /** @brief An opaque TLV: one row when it fits, else its header then its payload. */
    void leaf(const tr::wire::arena_tlv_t& n, std::span<const std::byte> head, int depth,
              const std::string& what, const std::string& role) {
        const auto p = n.body;
        if (n.type == type_t::PATH || n.type == type_t::PATH_REF_REVERSE) {
            u_.add(head, depth, what);
            path_body(p, depth + 1);
            return;
        }
        std::string value;
        if (n.type == type_t::NAME) {
            value = "\"" + std::string(reinterpret_cast<const char*>(p.data()), p.size()) + "\"";
        } else if (role == "op") {
            const unsigned op = unsigned(le(p)) & 0x3F;
            static constexpr std::array<const char*, 4> kOps{"READ", "WRITE", "AWAIT", "REPLY"};
            value = fmt("%u (%s)", op, op < kOps.size() ? kOps[op] : "?");
        } else if (role == "offsets") {
            value = "i32[] LE ns:";
            for (std::size_t o = 0; o + 4 <= p.size(); o += 4) {
                auto v = static_cast<std::uint32_t>(le(p.subspan(o, 4)));
                value += fmt(" %d", static_cast<std::int32_t>(v));
            }
        } else if (role == "packed block") {
            value = fmt("%zu samples of %u B:", p.size() / shape_.width, unsigned(shape_.width));
            for (std::size_t o = 0; o + shape_.width <= p.size(); o += shape_.width)
                value += " " + std::to_string(le(p.subspan(o, shape_.width)));
        } else if (role == "base") {
            value = fmt("u64 LE ns %llu", static_cast<unsigned long long>(le(p)));
        } else if (role == "index mode") {
            value = fmt("%u (%s)", unsigned(le(p)), le(p) == 1 ? "append" : "replace");
        } else {
            value = number(p);
        }
        if (n.wire.size() <= 8) {
            u_.add(n.wire, depth, what + " = " + value);
        } else {
            u_.add(head, depth, what);
            u_.add(p, depth + 1, value);
        }
        if (role == "delivery policy word") policy_bits(unsigned(le(p)), depth + 1);
    }

    /** @brief The records of a packed PATH body, one row each, read by the library's codec. */
    void path_body(std::span<const std::byte> body, int depth) {
        if (body.empty()) {
            u_.note(depth, "(empty)");
            return;
        }
        for (std::size_t at = 0; at < body.size();) {
            const tr::wire::path_element_t e = tr::wire::path_element_at(body, at);
            check(e.ok() && e.bytes != 0, "every PATH record decodes");
            if (!e.ok() || e.bytes == 0) return;
            const auto rec = body.subspan(at, e.bytes);
            if (e.kind == tr::wire::path_element_kind_t::SEGMENT)
                u_.add(rec, depth, "segment \"" + std::string(e.text()) + "\"");
            else if (e.kind == tr::wire::path_element_kind_t::PAIR)
                u_.add(rec, depth,
                       fmt("PAIR: index %u, generation %u", unsigned(e.pair.index),
                           unsigned(e.pair.generation)));
            else
                u_.add(rec, depth, fmt("escape, kind 0x%02x", unsigned(e.escape_kind)));
            at += e.bytes;
        }
    }

    /** @brief The fields of a delivery-policy word (reference 05 §SUBSCRIBER). */
    void policy_bits(unsigned w, int depth) {
        u_.note(depth, fmt("bits 0-1 reliability = %u", w & 3u));
        u_.note(depth, fmt("bits 2-4 priority = %u", (w >> 2) & 7u));
        u_.note(depth, fmt("bit 5 durability_request = %u", (w >> 5) & 1u));
        u_.note(depth, fmt("bits 6-7 delivery class = %u: carried but unread, being removed "
                           "(#2164)",
                           (w >> 6) & 3u));
        u_.note(depth, fmt("bits 8-15 reserved = %u", w >> 8));
    }

    unfold_t& u_;
    const tr::wire::tlv_arena_t& a_;
    shape_t shape_;
};

/** @brief Walk the Tracer frame @p f (inside @p u's buffer) at @p depth. */
void walk_frame(unfold_t& u, std::span<const std::byte> f, int depth, shape_t shape = {}) {
    const auto a = tr::wire::decode_into(f, tr::mem::heap_source());
    check(a.has_value(), "the frame decodes with the library's own decoder");
    if (!a) {
        u.add(f, depth, "(does not decode)");
        return;
    }
    tlv_walk_t(u, *a, shape).node(0, depth, "");
    const std::size_t used = a->root().wire.size();
    if (used < f.size()) u.add(f.subspan(used), depth, "trailer");
}

// --- the page --------------------------------------------------------------------------------

/** @brief The Markdown include under construction. */
std::string g_page;

void para(const std::string& s) { g_page += s + "\n\n"; }
void heading(const std::string& s) { g_page += "#### " + s + "\n\n"; }
void code(const char* lang, const std::string& body) {
    g_page += std::string("```") + lang + "\n" + body;
    if (!body.empty() && body.back() != '\n') g_page += "\n";
    g_page += "```\n\n";
}

/** @brief One frame, unfolded, under a caption line. */
void show_frame(const std::string& caption, std::span<const std::byte> f, shape_t shape = {}) {
    unfold_t u(f);
    walk_frame(u, f, 0, shape);
    check(u.complete(), "the listing covers every byte of the frame once");
    para(caption);
    code("text", u.render());
}

// --- in-memory nodes -------------------------------------------------------------------------

/** @brief One frame a link was asked to send, with the lane it was sent in. */
struct sent_t {
    bytes_t bytes;
    bool vertex_lane = false; /**< @brief A subscription delivery's lane, else the control lane. */
    std::uint16_t depth = 0;  /**< @brief The lane's depth (a vertex lane only). */
};

class pipe_link_t;

/** @brief Frames on the in-memory wire, in send order, until @ref pump hands them on. */
std::deque<std::pair<pipe_link_t*, bytes_t>> g_wire;

/**
 * @brief One end of an in-memory link: what it is sent is queued for its peer, and recorded
 *        when a tap is set. Every send form lands in the same place, so the tap sees each
 *        frame exactly as the peer receives it.
 */
class pipe_link_t final : public tr::net::transport_t {
   public:
    void connect(pipe_link_t& peer) { peer_ = &peer; }
    void tap(std::vector<sent_t>* t) { tap_ = t; }
    void inject(std::span<const std::byte> f) { rx_.deliver_borrowed(f); }

    using tr::net::transport_t::send;
    void send(std::span<const std::byte> f) override { put(bytes_t(f.begin(), f.end()), {}); }
    void send(std::span<const std::span<const std::byte>> iov) override {
        bytes_t f;
        for (const auto& s : iov) f.insert(f.end(), s.begin(), s.end());
        put(std::move(f), {});
    }
    void send(std::span<const std::span<const std::byte>> head, const tr::graph::value_t& value,
              const tr::graph::delivery_lane_t& lane) override {
        bytes_t f;
        for (const auto& s : head) f.insert(f.end(), s.begin(), s.end());
        for (const tr::view::view_t& l : value.links())
            f.insert(f.end(), l.bytes().begin(), l.bytes().end());
        put(std::move(f), lane);
    }
    void send_to(std::uint64_t, std::span<const std::span<const std::byte>> head,
                 const tr::graph::value_t& value, const tr::graph::delivery_lane_t& lane) override {
        send(head, value, lane);
    }

   private:
    void put(bytes_t f, const tr::graph::delivery_lane_t& lane) {
        if (tap_ != nullptr)
            tap_->push_back({f, lane.key != nullptr,
                             static_cast<std::uint16_t>(lane.key != nullptr ? lane.depth : 0)});
        if (peer_ != nullptr) g_wire.emplace_back(peer_, std::move(f));
    }
    pipe_link_t* peer_ = nullptr;
    std::vector<sent_t>* tap_ = nullptr;
};

/** @brief Hand every queued frame to its link, in order, until the wire is quiet. */
void pump() {
    while (!g_wire.empty()) {
        auto [to, f] = std::move(g_wire.front());
        g_wire.pop_front();
        to->inject(f);
    }
}

using tr::graph::path_t;
using tr::graph::role_t;

/** @brief One node: a graph and its router. */
struct node_t {
    tr::graph::graph_t g;
    tr::net::fwd_router_t r{g};

    /** @brief Register @p text and its ancestors as plain vertices; answer its handle. */
    tr::graph::vertex_handle_t vertex(std::string_view text, role_t role = role_t::STORED_VALUE) {
        for (std::size_t at = text.find('/', 1); at != std::string_view::npos;
             at = text.find('/', at + 1)) {
            const path_t up{text.substr(0, at)};
            if (!g.find(up.key())) (void)g.register_vertex(up, role_t::STORED_VALUE);
        }
        const path_t p{text};
        if (const auto v = g.find(p.key())) return *v;
        return g.register_vertex(p, role);
    }
    /** @brief Mount @p l at @p mount, its connection vertex registered first. */
    void mount(std::string_view mount, pipe_link_t& l) {
        (void)vertex("/" + std::string(mount));
        check(r.attach_link(mount, l), "the link mounts");
    }
};

/** @brief Join @p a and @p b as the two ends of one link. */
void join(pipe_link_t& a, pipe_link_t& b) {
    a.connect(b);
    b.connect(a);
}

/** @brief A `VALUE` TLV holding @p x as a u16, as the application encodes a sample. */
tr::view::view_t value_u16(std::uint16_t x) {
    bytes_t v;
    tr::wire::emit_value_le(v, x);
    return tr::testing::make_value(v);
}

/**
 * @brief The `SUBSCRIBER` record of a routed subscribe: no target (the return route is the
 *        target), and a `SETTINGS` child carrying the delivery-policy word @p policy.
 */
bytes_t subscriber_record(std::uint16_t policy) {
    bytes_t members;
    tr::wire::emit_name(members, "delivery_policy");
    tr::wire::emit_value_le(members, policy, 2);
    bytes_t settings;
    tr::wire::emit_tlv(settings, type_t::SETTINGS, tr::wire::opt_t{.pl = true}, members);
    bytes_t sub;
    tr::wire::emit_tlv(sub, type_t::SUBSCRIBER, tr::wire::opt_t{.pl = true}, settings);
    return sub;
}

/** @brief The originate records and return routes a node's subscriptions keep alive. */
struct subscriptions_t {
    std::deque<path_t> routes;
    std::vector<std::unique_ptr<tr::net::fwd_router_t::origin_t>> slots;
    int replies = 0;

    /** @brief Subscribe @p reply_to on @p client to @p dst; true once the reply came home. */
    bool add(node_t& client, std::string_view dst, std::string_view reply_to,
             std::uint16_t policy) {
        const auto target = path_t::parse(dst);
        if (!target) return false;
        routes.emplace_back(reply_to);
        slots.push_back(std::make_unique<tr::net::fwd_router_t::origin_t>(
            [](void* ctx, const tr::view::rope_t&) {
                ++static_cast<subscriptions_t*>(ctx)->replies;
            },
            this));
        const int before = replies;
        const auto r = client.r.originate(*slots.back(), tr::graph::fwd_op_t::WRITE, *target,
                                          subscriber_record(policy), &routes.back());
        pump();
        return r.has_value() && replies == before + 1;
    }
};

/** @brief "N frame(s), M B" for a run of sends. */
std::string totals(const std::vector<sent_t>& s) {
    std::size_t b = 0;
    for (const sent_t& x : s) b += x.bytes.size();
    return fmt("%zu frame%s, %zu B", s.size(), s.size() == 1 ? "" : "s", b);
}

/** @brief What a send's lane was. */
std::string lane_of(const sent_t& s) {
    return s.vertex_lane ? fmt("the sending vertex's lane, depth %u", unsigned(s.depth))
                         : std::string("the control lane");
}

/** @brief Show each of @p frames, captioned with @p hop, its place in the run and its lane. */
void show_run(const std::string& hop, const std::vector<sent_t>& frames, shape_t shape = {}) {
    for (std::size_t i = 0; i < frames.size(); ++i)
        show_frame(fmt("Frame %zu of %zu, %s, %zu B, sent in ", i + 1, frames.size(), hop.c_str(),
                       frames[i].bytes.size()) +
                       lane_of(frames[i]) + ":",
                   frames[i].bytes, shape);
}

// --- the shared payload ----------------------------------------------------------------------

/** @brief The batch base of both batch vectors: the sample time of frame 0, in ns. */
constexpr std::int64_t kBase = 1'700'000'000'000'000'000;
/** @brief The non-uniform offsets of `stream/batch-composed-standalone`, in ns. */
constexpr std::array<std::int32_t, 3> kOffsets{0, 1500, -250};
/** @brief The three samples every variant sends. */
constexpr std::array<std::uint16_t, 3> kSamples{100, 101, 102};

/** @brief One row of the comparison table. */
struct cmp_row_t {
    std::string variant;
    std::vector<std::size_t> frames; /**< @brief Each frame's size. */
    std::string samples;             /**< @brief Which samples reach the subscriber. */
};
std::vector<cmp_row_t> g_cmp;

/** @brief The frame sizes of @p s. */
std::vector<std::size_t> sizes(const std::vector<sent_t>& s) {
    std::vector<std::size_t> out;
    for (const sent_t& x : s) out.push_back(x.bytes.size());
    return out;
}

/** @brief The frames that variant 1 sent, for the link-framing and Noise sections. */
std::vector<sent_t> g_single;
/** @brief The two legs of a write through a hop, for the Noise section. */
std::vector<sent_t> g_leg1;
std::vector<sent_t> g_leg2;

// --- variants 0-5: one producer node B, one subscriber node C, one link ----------------------

void direct_variants() {
    pipe_link_t at_c;  // C's end, mounted on C as net/link/b
    pipe_link_t at_b;  // B's end, mounted on B as net/link/c
    join(at_c, at_b);
    node_t b;
    node_t c;
    const auto x = b.vertex("/x");
    const auto s = b.vertex("/s", role_t::STREAM);
    check(b.g.set_policy(s, {.retention = tr::graph::retention_t::N, .depth = 4}).has_value(),
          "B's /s is a STREAM of depth 4");
    const auto arm = b.vertex("/arm");
    const auto j1 = b.vertex("/arm/j1");
    const auto j2 = b.vertex("/arm/j2");
    (void)c.vertex("/sink");
    const auto sink_s = c.vertex("/stream-sink", role_t::STREAM);
    check(c.g.set_policy(sink_s, {.retention = tr::graph::retention_t::N, .depth = 8}).has_value(),
          "C's /stream-sink is a STREAM of depth 8");
    (void)c.vertex("/fold/arm");
    (void)c.vertex("/fold/j1");
    (void)c.vertex("/fold/j2");
    b.mount("net/link/c", at_b);
    c.mount("net/link/b", at_c);
    subscriptions_t subs;

    // 0. The subscription every variant rides.
    std::vector<sent_t> sub_frames;
    at_c.tap(&sub_frames);
    check(subs.add(c, "/net/link/b/x:subscribers[]", "/sink", 0x0040), "C subscribes to B's /x");
    at_c.tap(nullptr);
    check(b.g.has_subscribers(x) && !sub_frames.empty(), "the subscribe bound, and was seen");
    check(subs.add(c, "/net/link/b/s:subscribers[]", "/stream-sink", 0x0040) &&
              subs.add(c, "/net/link/b/arm:subscribers[]", "/fold/arm", 0x0040) &&
              subs.add(c, "/net/link/b/arm/j1:subscribers[]", "/fold/j1", 0x0040) &&
              subs.add(c, "/net/link/b/arm/j2:subscribers[]", "/fold/j2", 0x0040),
          "C subscribes to /s, /arm, /arm/j1 and /arm/j2 alike");

    heading("The subscription every variant rides");
    para(
        "Node C subscribes to `/x` on node B, over the link C mounts as `net/link/b`. The "
        "record names no target, so B delivers to the subscribe's `src`, `/sink`. Its "
        "delivery-policy word sets the delivery class to 1; nothing reads it.");
    code("cpp",
         "// C: one routed :subscribers[] append; its reply arrives on `slot`.\n"
         "tr::net::fwd_router_t::origin_t slot(on_reply, ctx);\n"
         "const tr::graph::path_t reply_to(\"/sink\");\n"
         "(void)router.originate(slot, tr::graph::fwd_op_t::WRITE,\n"
         "                       *tr::graph::path_t::parse(\"/net/link/b/x:subscribers[]\"),\n"
         "                       subscriber_record, &reply_to);\n"
         "// subscriber_record: SUBSCRIBER{ SETTINGS{ NAME \"delivery_policy\", VALUE u16 0x0040 } "
         "}");
    show_frame(fmt("The subscribe, C to B, %zu B:", sub_frames.front().bytes.size()),
               sub_frames.front().bytes);

    std::vector<sent_t> run;
    at_b.tap(&run);

    // 1. Single writes.
    for (const std::uint16_t v : kSamples) (void)b.g.write(x, value_u16(v));
    pump();
    g_single = run;
    heading("1. Single writes");
    para(
        "Verb `write`, a plain receiving vertex, B's `/x` a newest-value vertex (lane depth 1): "
        "one frame per value, " +
        totals(run) + ".");
    code("cpp",
         "for (const std::uint16_t v : {100, 101, 102}) {\n"
         "    std::vector<std::byte> tlv;\n"
         "    tr::wire::emit_value_le(tlv, v);  // VALUE u16\n"
         "    (void)g.write(x, tr::testing::make_value(tlv));\n"
         "}");
    show_run("B to C", run);
    g_cmp.push_back({"1. Single writes", sizes(run), "all 3"});
    run.clear();

    // 2. An application BATCH record, framed and non-uniform, then packed.
    std::vector<tr::view::view_t> samples;
    for (const std::uint16_t v : kSamples) samples.push_back(value_u16(v));
    const tr::view::rope_t framed = tr::wire::compose_batch(
        tr::mem::heap_backend(), tr::wire::batch_carriage_t::STANDALONE, kBase, samples, kOffsets);
    check(flat(framed) == tr::testing::vector_bytes("stream/batch-composed-standalone"),
          "the framed batch is byte-exact against stream/batch-composed-standalone");
    (void)b.g.write(x, framed);
    pump();
    heading("2. An application BATCH record");
    para(
        "The application composes one value from the three samples and writes it once. On a "
        "non-uniform stream (descriptor `dt_ns == 0`) an `i32` offset run follows the base: " +
        totals(run) +
        ". The value is byte-exact against the conformance vector "
        "`batch-composed-standalone`.");
    code("cpp",
         "const std::array<std::int32_t, 3> offsets_ns{0, 1500, -250};\n"
         "const tr::view::rope_t batch = tr::wire::compose_batch(\n"
         "    tr::mem::heap_backend(), tr::wire::batch_carriage_t::STANDALONE,\n"
         "    1'700'000'000'000'000'000, samples, offsets_ns);  // samples: 3 VALUE u16 views\n"
         "(void)g.write(x, batch);");
    show_run("B to C", run, {.offsets = true});
    g_cmp.push_back({"2. BATCH, framed, non-uniform", sizes(run), "all 3"});
    run.clear();

    bytes_t block;
    for (const std::uint16_t v : kSamples) {
        block.push_back(std::byte(v & 0xFF));
        block.push_back(std::byte(v >> 8));
    }
    bytes_t packed(tr::wire::packed_batch_wire_bytes(block.size()));
    const std::size_t pn = tr::wire::encode_packed_batch(
        packed, tr::wire::batch_carriage_t::STANDALONE, kBase, 2, block);
    check(pn == packed.size(), "the packed batch encodes");
    (void)b.g.write(x, tr::testing::make_value(packed));
    pump();
    para(
        "Packed: the descriptor declares `width = 2`, so the samples are one opaque block with no "
        "per-sample header, on a uniform stream: " +
        totals(run) + ".");
    code("cpp",
         "std::vector<std::byte> out(tr::wire::packed_batch_wire_bytes(block.size()));\n"
         "const std::size_t n = tr::wire::encode_packed_batch(\n"
         "    out, tr::wire::batch_carriage_t::STANDALONE, 1'700'000'000'000'000'000,\n"
         "    /*width=*/2, block);  // block: 64 00 65 00 66 00\n"
         "(void)g.write(x, tr::testing::make_value(std::span(out).first(n)));");
    show_run("B to C", run, {.width = 2});
    g_cmp.push_back({"2. BATCH, packed, uniform", sizes(run), "all 3"});
    run.clear();

    // 3. STREAM entries.
    for (const std::uint16_t v : kSamples) (void)b.g.write(s, value_u16(v));
    pump();
    heading("3. STREAM entries");
    para(
        "The same three writes from B's `/s`, a STREAM of depth 4, so each frame is sent in a "
        "lane of depth 4, and into C's `/stream-sink`, a STREAM of depth 8. Depth is no wire "
        "byte: " +
        totals(run) + ", laid out as in variant 1.");
    code("cpp",
         "// B, the sender: its depth is the egress lane's depth toward each peer.\n"
         "const auto s = g.register_vertex(path_t(\"/s\"), role_t::STREAM);\n"
         "(void)g.set_policy(s, {.retention = tr::graph::retention_t::N, .depth = 4});\n"
         "// C, the receiver: its depth is how many entries it keeps.\n"
         "const auto rx = g.register_vertex(path_t(\"/stream-sink\"), role_t::STREAM);\n"
         "(void)g.set_policy(rx, {.retention = tr::graph::retention_t::N, .depth = 8});\n"
         "// B: one write per entry.\n"
         "for (const std::uint16_t v : {100, 101, 102}) (void)g.write(s, value_u16(v));");
    show_run("B to C", run);
    g_cmp.push_back({"3. STREAM entries", sizes(run), "all 3"});
    run.clear();

    for (const std::uint16_t v : kSamples) (void)b.g.assign(s, value_u16(v));
    (void)b.g.propagate(s);
    pump();
    para("The same STREAM source flushed with `assign` three times and one `propagate`: " +
         totals(run) + ".");
    code("cpp",
         "for (const std::uint16_t v : {100, 101, 102}) (void)g.assign(s, value_u16(v));\n"
         "(void)g.propagate(s);");
    show_run("B to C", run);
    g_cmp.push_back({"3. STREAM, assign + propagate", sizes(run), "as sent"});
    run.clear();

    // 4. A timeline with dt_ns: the uniform batch.
    const tr::view::rope_t uniform = tr::wire::compose_batch(
        tr::mem::heap_backend(), tr::wire::batch_carriage_t::STANDALONE, kBase, samples);
    check(flat(uniform) == tr::testing::vector_bytes("stream/batch-time-roundtrip"),
          "the uniform batch is byte-exact against stream/batch-time-roundtrip");
    (void)b.g.write(x, uniform);
    pump();
    heading("4. A timeline with dt_ns");
    para(
        "A uniform stream: the descriptor declares `dt_ns = 1000`, so sample `i` is at "
        "`base + i * 1000` ns and the batch carries no offset run, 0 B per sample on time: " +
        totals(run) +
        ". The value is byte-exact against the conformance vector "
        "`batch-time-roundtrip`.");
    code("cpp",
         "const tr::view::rope_t batch = tr::wire::compose_batch(\n"
         "    tr::mem::heap_backend(), tr::wire::batch_carriage_t::STANDALONE,\n"
         "    1'700'000'000'000'000'000, samples);  // no offsets: uniform\n"
         "(void)g.write(x, batch);\n"
         "// The reader passes the descriptor's dt_ns to tr::wire::read_batch.");
    show_run("B to C", run);
    g_cmp.push_back({"4. BATCH, framed, uniform (dt_ns)", sizes(run), "all 3"});
    run.clear();

    // 5. assign + propagate, then a FOLD.
    for (const std::uint16_t v : kSamples) (void)b.g.assign(x, value_u16(v));
    (void)b.g.propagate(x);
    pump();
    heading("5. An assign + propagate flush");
    para(
        "Three `assign`s change B's `/x` and deliver nothing; one `propagate` delivers its "
        "current value: " +
        totals(run) + ". The earlier values are not sent.");
    code("cpp",
         "for (const std::uint16_t v : {100, 101, 102}) (void)g.assign(x, value_u16(v));\n"
         "(void)g.propagate(x);");
    show_run("B to C", run);
    g_cmp.push_back({"5. assign + propagate", sizes(run), "the newest"});
    run.clear();

    const std::array<tr::graph::vertex_handle_t, 3> tree{arm, j1, j2};
    for (std::size_t i = 0; i < tree.size(); ++i) (void)b.g.assign(tree[i], value_u16(kSamples[i]));
    (void)b.g.propagate(arm);
    pump();
    const std::vector<sent_t> per_vertex = run;
    run.clear();
    for (std::size_t i = 0; i < tree.size(); ++i) (void)b.g.assign(tree[i], value_u16(kSamples[i]));
    const auto folded = b.g.propagate(arm, tr::graph::emission_mode_t::FOLD);
    check(folded.has_value(), "the FOLD sweep is admitted");
    pump();
    para(
        "A subtree: `/arm`, `/arm/j1` and `/arm/j2` each assigned once, and C subscribed to "
        "each. `propagate(arm)` sends one frame per vertex, " +
        totals(per_vertex) +
        "; `propagate(arm, FOLD)` sends the swept subtree as one branch write, " + totals(run) +
        ".");
    code("cpp",
         "(void)g.assign(arm, value_u16(100));\n"
         "(void)g.assign(j1, value_u16(101));\n"
         "(void)g.assign(j2, value_u16(102));\n"
         "(void)g.propagate(arm, tr::graph::emission_mode_t::FOLD);");
    show_run("B to C, FOLD", run);
    g_cmp.push_back({"5. propagate, per vertex (subtree)", sizes(per_vertex), "3 vertices"});
    g_cmp.push_back({"5. propagate, FOLD (subtree)", sizes(run), "3 vertices"});
    run.clear();
    at_b.tap(nullptr);
}

// --- variant 6: a forwarded frame with a PAIR route -------------------------------------------

void hop_variant() {
    pipe_link_t c_a;  // C's end of C-A, mounted on C as net/link/a
    pipe_link_t a_c;  // A's end of C-A, mounted on A as net/link/c
    pipe_link_t a_b;  // A's end of A-B, mounted on A as net/link/b
    pipe_link_t b_a;  // B's end of A-B, mounted on B as net/link/a
    join(c_a, a_c);
    join(a_b, b_a);
    node_t b;
    node_t a;
    node_t c;
    const auto x = b.vertex("/x");
    (void)c.vertex("/sink");
    b.mount("net/link/a", b_a);
    a.mount("net/link/c", a_c);
    a.mount("net/link/b", a_b);
    c.mount("net/link/a", c_a);
    subscriptions_t subs;

    std::vector<sent_t> up1;
    std::vector<sent_t> up2;
    c_a.tap(&up1);
    a_b.tap(&up2);
    check(subs.add(c, "/net/link/a/net/link/b/x:subscribers[]", "/sink", 0x0040),
          "C subscribes to B's /x through A");
    c_a.tap(nullptr);
    a_b.tap(nullptr);
    check(b.g.has_subscribers(x) && !up1.empty() && !up2.empty(),
          "the subscribe crossed both legs and bound at B");

    heading("6. A forwarded frame with a PAIR route");
    para(
        "Three nodes, C to A to B. C subscribes to B's `/x` through A, naming the route by "
        "mounts. Each hop rewrites the frame as it forwards it: `dst` loses the mount it "
        "consumed and the reverse route gains the hop's PAIR. B then delivers along the PAIRs, "
        "and each hop consumes one.");
    code("cpp",
         "// C: the same routed append as above, through A's mount of B.\n"
         "(void)router.originate(slot, tr::graph::fwd_op_t::WRITE,\n"
         "    *tr::graph::path_t::parse(\"/net/link/a/net/link/b/x:subscribers[]\"),\n"
         "    subscriber_record, &reply_to);\n"
         "// B: an ordinary write. The route is learned; there is no setting to turn it on.\n"
         "// The forwarder's chain cache is tr::graph::config_t::kPathChainBytes (default 40).\n"
         "(void)g.write(x, value_u16(100));");
    show_frame(fmt("The subscribe, leg 1, C to A, %zu B:", up1.front().bytes.size()),
               up1.front().bytes);
    show_frame(fmt("The subscribe, leg 2, A to B, %zu B:", up2.front().bytes.size()),
               up2.front().bytes);

    b_a.tap(&g_leg1);
    a_c.tap(&g_leg2);
    (void)b.g.write(x, value_u16(kSamples[0]));
    pump();
    show_run("delivery leg 1, B to A", g_leg1);
    show_run("delivery leg 2, A to C", g_leg2);
    g_cmp.push_back({"6. Single write, leg B to A", sizes(g_leg1), "1"});
    g_cmp.push_back({"6. Single write, leg A to C", sizes(g_leg2), "1"});

    std::vector<sent_t> b1;
    std::vector<sent_t> b2;
    b_a.tap(&b1);
    a_c.tap(&b2);
    std::vector<tr::view::view_t> samples;
    for (const std::uint16_t v : kSamples) samples.push_back(value_u16(v));
    (void)b.g.write(
        x, tr::wire::compose_batch(tr::mem::heap_backend(), tr::wire::batch_carriage_t::STANDALONE,
                                   kBase, samples));
    pump();
    b_a.tap(nullptr);
    a_c.tap(nullptr);
    para("The uniform batch of variant 4 through the same hop: leg 1 " + totals(b1) + ", leg 2 " +
         totals(b2) +
         ". The route costs the same whether a frame carries one "
         "sample or many.");
    g_cmp.push_back({"6. BATCH (dt_ns), leg B to A", sizes(b1), "all 3"});
    g_cmp.push_back({"6. BATCH (dt_ns), leg A to C", sizes(b2), "all 3"});
}

// --- variant 7: the link framing the real links write -----------------------------------------

/** @brief A collecting receiver with a deadline wait. */
struct frame_sink_t {
    std::mutex m;
    std::condition_variable cv;
    std::size_t count = 0;
    void operator()(std::span<const std::byte>) {
        {
            const std::lock_guard lock(m);
            ++count;
        }
        cv.notify_all();
    }
    bool wait_count(std::size_t n) {
        std::unique_lock lock(m);
        return cv.wait_for(lock, std::chrono::seconds(5), [&] { return count >= n; });
    }
};

/** @brief Start recording writes on @p port, matched on the writer's local or peer port. */
void record_on(std::uint16_t port, bool local) {
    const std::lock_guard lock(g_m);
    g_port = port;
    g_local = local;
    g_seen.clear();
}

/** @brief Stop recording; answer what was recorded. */
std::vector<write_seen_t> recorded() {
    const std::lock_guard lock(g_m);
    g_port = 0;
    return std::move(g_seen);
}

/** @brief Send the variant-1 frames through @p send, the hint alive on all but the last. */
template <class Send>
void burst(bool hinted, Send&& send) {
    for (std::size_t i = 0; i < g_single.size(); ++i) {
        const tr::net::more_follows_t more(hinted && i + 1 < g_single.size());
        send(std::span<const std::byte>(g_single[i].bytes));
    }
}

/** @brief One recorded write, its link framing and the Tracer frames inside it. */
void show_write(const std::string& caption, const write_seen_t& w, bool ws) {
    const std::span<const std::byte> b(w.bytes);
    unfold_t u(b);
    for (std::size_t at = 0; at < b.size();) {
        std::size_t head = 0;
        std::size_t len = 0;
        if (ws) {
            const auto b0 = std::to_integer<std::uint8_t>(b[at]);
            const auto b1 = std::to_integer<std::uint8_t>(b[at + 1]);
            head = (b1 & 0x7F) < 126 ? 2 : (b1 & 0x7F) == 126 ? 4 : 10;
            len = (b1 & 0x7F) < 126 ? (b1 & 0x7F) : std::size_t(0);
            for (std::size_t i = 2; i < head; ++i)
                len = (len << 8) | std::to_integer<std::uint8_t>(b[at + i]);
            u.add(b.subspan(at, head), 0,
                  fmt("WebSocket header: FIN %u, opcode 0x%x (binary), MASK %u, payload length %zu",
                      unsigned(b0 >> 7), unsigned(b0 & 0x0F), unsigned(b1 >> 7), len));
        } else {
            head = tr::net::length_prefix_framer_t::kPrefixBytes;
            len = std::size_t(le(b.subspan(at, head)));
            u.add(b.subspan(at, head), 0, fmt("TCP length prefix: u32 LE %zu", len));
        }
        if (at + head + len > b.size()) break;
        walk_frame(u, b.subspan(at + head, len), 1);
        at += head + len;
    }
    check(u.complete(), "the write's listing covers each of its bytes once");
    para(caption);
    code("text", u.render());
}

/** @brief The `MSG_MORE` flags of @p w, as a list for the page. */
std::string flags_of(const std::vector<write_seen_t>& w) {
    std::string s;
    for (std::size_t i = 0; i < w.size(); ++i)
        s += fmt("%swrite %zu: %zu B, %s", i ? "; " : "", i + 1, w[i].bytes.size(),
                 w[i].more ? "`MSG_MORE`" : "no `MSG_MORE`");
    return s;
}

void link_framing_variant() {
    heading("7. A coalesced WebSocket or TCP segment");
    para(
        "The three frames of variant 1, sent by a real WebSocket server link and a real dialled "
        "TCP link over loopback, once with `more_follows_t` held on all but the last frame and "
        "once without. Each row below is one write the link made, recorded at `send` and "
        "`sendmsg` with its bytes and flags. The library's part ends at the write: the hint is "
        "`MSG_MORE`, and how the stack turns held writes into segments is the socket layer's. "
        "Every socket has `TCP_NODELAY` set.");
    code("cpp",
         "{\n"
         "    const tr::net::more_follows_t more;  // frames 0 .. n-2: MSG_MORE\n"
         "    for (std::size_t i = 0; i + 1 < n; ++i) link.send(frames[i]);\n"
         "}\n"
         "link.send(frames[n - 1]);  // unhinted: the stack sends what it holds");

    // WebSocket: the server's writes toward a client it accepted.
    {
        frame_sink_t at_client;
        tr::net::ws_server_transport_t server(0);
        check(server.ok(), "the WebSocket server listens");
        tr::net::ws_client_transport_t client("127.0.0.1", server.local_port());
        client.set_receiver(at_client);
        check(client.start_receiving() && tr::testing::wait_until_up(client),
              "the WebSocket client is up");
        record_on(server.local_port(), true);
        burst(true, [&](std::span<const std::byte> f) { server.send(f); });
        check(at_client.wait_count(g_single.size()), "the hinted burst arrives");
        const std::vector<write_seen_t> held = recorded();
        record_on(server.local_port(), true);
        burst(false, [&](std::span<const std::byte> f) { server.send(f); });
        check(at_client.wait_count(2 * g_single.size()), "the unhinted burst arrives");
        const std::vector<write_seen_t> plain = recorded();
        check(held.size() == g_single.size() && plain.size() == g_single.size(),
              "one write per frame on the WebSocket link");
        para("WebSocket, server to client, held: " + flags_of(held) +
             ". Without the hint: " + flags_of(plain) + ". The bytes are the same both ways:");
        for (std::size_t i = 0; i < held.size(); ++i)
            show_write(fmt("WebSocket write %zu of %zu, %zu B%s:", i + 1, held.size(),
                           held[i].bytes.size(), held[i].more ? ", `MSG_MORE`" : ""),
                       held[i], true);
    }

    // TCP: a dialled link's writes toward a plain listening socket.
    {
        const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)::bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof(local));
        (void)::listen(listener, 1);
        socklen_t llen = sizeof(local);
        (void)::getsockname(listener, reinterpret_cast<sockaddr*>(&local), &llen);
        const std::uint16_t port = ntohs(local.sin_port);
        auto link =
            std::make_unique<tr::net::tcp_transport_t>("127.0.0.1", port, tr::net::tcp_config_t{});
        (void)link->start_receiving();
        const int peer = ::accept(listener, nullptr, nullptr);
        check(peer >= 0 && tr::testing::wait_until_up(*link), "the TCP link is up");
        const timeval tv{.tv_sec = 5, .tv_usec = 0};
        ::setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::size_t expect = 0;
        for (const sent_t& f : g_single)
            expect += tr::net::length_prefix_framer_t::kPrefixBytes + f.bytes.size();
        const auto drain = [&] {
            std::vector<std::byte> in(expect);
            std::size_t got = 0;
            while (got < expect) {
                const ssize_t n = ::recv(peer, in.data() + got, expect - got, 0);
                if (n <= 0) break;
                got += std::size_t(n);
            }
            return got == expect;
        };
        record_on(port, false);
        burst(true, [&](std::span<const std::byte> f) { link->send(f); });
        check(drain(), "the hinted TCP burst arrives");
        const std::vector<write_seen_t> held = recorded();
        record_on(port, false);
        burst(false, [&](std::span<const std::byte> f) { link->send(f); });
        check(drain(), "the unhinted TCP burst arrives");
        const std::vector<write_seen_t> plain = recorded();
        link.reset();
        ::close(peer);
        ::close(listener);
        check(held.size() == g_single.size() && plain.size() == g_single.size(),
              "one write per frame on the TCP link");
        para("TCP, dialled link to its peer, held: " + flags_of(held) +
             ". Without the hint: " + flags_of(plain) + ". The bytes are the same both ways:");
        for (std::size_t i = 0; i < held.size(); ++i)
            show_write(fmt("TCP write %zu of %zu, %zu B%s:", i + 1, held.size(),
                           held[i].bytes.size(), held[i].more ? ", `MSG_MORE`" : ""),
                       held[i], false);
    }
}

// --- variant 8: a Noise transport message per hop ---------------------------------------------

/** @brief The value under @p key in the Appendix A transcript, decoded from hex. */
bytes_t transcript_hex(const std::string& text, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const std::size_t at = text.find(needle);
    if (at == std::string::npos) return {};
    const std::size_t open = text.find('"', text.find(':', at + needle.size()));
    const std::size_t close = text.find('"', open + 1);
    const std::string h = text.substr(open + 1, close - open - 1);
    bytes_t out;
    for (std::size_t i = 0; i + 1 < h.size(); i += 2)
        out.push_back(std::byte(std::stoul(h.substr(i, 2), nullptr, 16)));
    return out;
}

/** @brief One sealed datagram, its clear header, ciphertext and tag. */
void show_datagram(const std::string& caption, std::span<const std::byte> d) {
    namespace noise = tr::net::noise;
    unfold_t u(d);
    const auto type = std::to_integer<std::uint8_t>(d[0]);
    u.add(d.first(1), 0,
          fmt("type 0x%02x: transport message, key phase %u", unsigned(type), unsigned(type & 1u)));
    u.add(d.subspan(1, 8), 0,
          fmt("nonce: u64 LE %llu", static_cast<unsigned long long>(le(d.subspan(1, 8)))));
    const std::size_t ct = d.size() - noise::kTransportOverhead;
    u.add(d.subspan(noise::kTransportHeaderBytes, ct), 0,
          fmt("ciphertext, %zu B: the frame above, ChaCha20-Poly1305", ct));
    u.add(d.last(noise::kTagLen), 0, fmt("tag, %zu B", noise::kTagLen));
    check(u.complete(), "the datagram's listing covers each of its bytes once");
    para(caption);
    code("text", u.render());
}

void noise_variant() {
    namespace noise = tr::net::noise;
    using backend_t = noise::default_crypto_t;
    std::ifstream in(tr::testing::vectors_dir() / "noise/nnpsk0-appendix-a/transcript.json");
    std::stringstream text;
    text << in.rdbuf();
    const std::string t = text.str();
    const auto key = [&](std::string_view k) {
        noise::key32_t out{};
        const bytes_t b = transcript_hex(t, k);
        if (b.size() == out.size()) std::copy(b.begin(), b.end(), out.begin());
        return out;
    };
    check(backend_t::init(), "the Noise crypto backend starts");
    noise::transport_cipher_t<backend_t> cipher;
    check(cipher.set_keys(key("k_i2r"), key("k_r2i")), "the Appendix A transport keys load");

    // The cross-check first: Appendix A's `ping`, resealed at its own nonce, is its datagram.
    const bytes_t ping = transcript_hex(t, "frame_i2r");
    bytes_t check_out(ping.size() + noise::kTransportOverhead);
    const auto n = cipher.seal(0, 1, ping, check_out);
    check(n.has_value() && check_out == transcript_hex(t, "datagram_i2r"),
          "Appendix A's ping datagram reseals byte-exact under the transcript keys");

    heading("8. A Noise transport message per hop");
    para(
        "Each hop of variant 6 over a Noise link: the frame is the plaintext, sealed whole, "
        "behind a type byte and an 8-byte nonce, with a 16-byte tag: " +
        fmt("%zu B per frame", noise::kTransportOverhead) +
        ", on top of the datagram carrier. Each hop is its own session with its own keys. "
        "Here both legs are sealed under the RFC-0033 Appendix A test keys, at different "
        "nonces, so the bytes are reproducible. Resealing Appendix A's own `ping` frame "
        "reproduces its datagram byte for byte.");
    code("cpp",
         "// A Noise link (reference 23) over a UDP carrier.\n"
         "tr::net::noise_link_t<tr::net::noise::default_crypto_t, host_t, "
         "tr::net::udp_transport_t>\n"
         "    link(tr::net::conn_role_t::DIAL, host, config, /*udp carrier args*/...);\n"
         "// config: a tr::net::noise_config_t; host: the key store, random source and counter.\n"
         "// What it does per frame:\n"
         "(void)cipher.seal(/*phase=*/0, nonce, frame, datagram);  // datagram: frame + 25 B");
    code("text",
         "# ESP-IDF sdkconfig: the Noise crypto backend (default n)\n"
         "CONFIG_LIBTRACER_NOISE_CRYPTO_PSA=y");

    std::uint64_t nonce = 2;
    for (const auto* leg : {&g_leg1, &g_leg2}) {
        if (leg->empty()) continue;
        const bytes_t& frame = leg->front().bytes;
        bytes_t d(frame.size() + noise::kTransportOverhead);
        const auto r = cipher.seal(0, nonce, frame, d);
        check(r.has_value() && *r == d.size(), "the frame seals");
        show_datagram(fmt("%s, nonce %llu: the %zu B frame unfolded in variant 6 becomes a "
                          "%zu B datagram:",
                          leg == &g_leg1 ? "Leg 1, B to A" : "Leg 2, A to C",
                          static_cast<unsigned long long>(nonce), frame.size(), d.size()),
                      d);
        ++nonce;
    }
}

// --- the comparison --------------------------------------------------------------------------

void comparison() {
    namespace ws = tr::net::ws;
    heading("The same samples, every way");
    para(
        "Each row is one run above. The link columns add each link's own framing to every "
        "frame of the row, computed by the links' encoders: the WebSocket header "
        "(`tr::net::ws::encode_frame_header`), the TCP length prefix "
        "(`length_prefix_framer_t::kPrefixBytes`) and the Noise overhead "
        "(`tr::net::noise::kTransportOverhead`). IP and TCP headers are the stack's, not the "
        "library's, and are not counted.");
    std::string t =
        "| Run | Frames | Tracer bytes | On WebSocket | On TCP | On Noise | Samples delivered |\n"
        "| --- | ---: | ---: | ---: | ---: | ---: | --- |\n";
    for (const cmp_row_t& r : g_cmp) {
        std::size_t tracer = 0;
        std::size_t on_ws = 0;
        std::size_t on_tcp = 0;
        std::size_t on_noise = 0;
        for (const std::size_t f : r.frames) {
            std::array<std::byte, ws::kMaxServerFrameHeader> h{};
            tracer += f;
            on_ws += f + ws::encode_frame_header(h, ws::opcode_t::BINARY, f);
            on_tcp += f + tr::net::length_prefix_framer_t::kPrefixBytes;
            on_noise += f + tr::net::noise::kTransportOverhead;
        }
        t += fmt("| %s | %zu | %zu | %zu | %zu | %zu | %s |\n", r.variant.c_str(), r.frames.size(),
                 tracer, on_ws, on_tcp, on_noise, r.samples.c_str());
    }
    g_page += t + "\n";
}

}  // namespace

int main(int argc, char** argv) {
    g_page =
        "% Generated by cpp/core/tests/frame_unfold_test.cpp, run as the frame_unfold test.\n"
        "% Do not edit by hand: a stale copy fails that test, which prints the fresh text.\n\n";
    para(
        "Every frame here was produced by the library and decoded by its own TLV decoder; "
        "none is typed. Offsets are from the first byte of each frame or write, and nesting is "
        "indentation. The payload is the same throughout: three samples, each a `VALUE` "
        "holding a `u16` (100, 101, 102), with a batch base of 1700000000000000000 ns. The "
        "delivery behaviour comes from three controls, named beside each run: the verb, the "
        "receiving vertex's role, and the egress lane's depth, which is the sending vertex's "
        "depth.");
    direct_variants();
    hop_variant();
    link_framing_variant();
    noise_variant();
    comparison();
    while (g_page.size() > 1 && g_page[g_page.size() - 1] == '\n' &&
           g_page[g_page.size() - 2] == '\n')
        g_page.pop_back();

    if (argc < 2) {
        std::fputs(g_page.c_str(), stdout);
        return tr::testing::summary("frame_unfold");
    }
    std::ifstream in(argv[1], std::ios::binary);
    std::stringstream have;
    have << in.rdbuf();
    const bool same = in.good() || in.eof() ? have.str() == g_page : false;
    if (!same) {
        std::printf("frame_unfold: %s is stale; the fresh text follows, each line prefixed:\n",
                    argv[1]);
        std::istringstream lines(g_page);
        for (std::string line; std::getline(lines, line);) std::printf("FRAMES|%s\n", line.c_str());
    }
    check(same, "the checked-in include matches the frames the library produces");
    return tr::testing::summary("frame_unfold");
}
