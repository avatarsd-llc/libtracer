/**
 * @file
 * @brief #3698 — a request originated over a self-healing link: its reply is accepted from the
 *        connection it was sent in, and a reconnect ends it.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A real `self_heal_link_t` whose every dial builds an in-memory connection. The connection
 * queues what the router sends and delivers what the test pushes, through the engine, so a
 * reply arrives as it would off a socket: inside the engine's delivery, where the link names
 * the connection (`link_epoch`). The request is sent from the test's own thread, where the
 * link names none.
 *
 * What is pinned:
 *   - a request sent from an application thread pairs with its reply;
 *   - a reconnect ends the request still pending: its sink gets `TRANSPORT_DOWN`, the end is
 *     counted, and its late reply, over the new connection, pairs with nothing.
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/common/self_heal_link.hpp"
#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::reply_kind_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_path;
using tr::testing::check;

/** @brief One in-memory connection: it queues what is sent and delivers what is pushed. */
class conn_t final : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        sent.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte>& f = sent.emplace_back();
        for (const auto& s : iov) f.insert(f.end(), s.begin(), s.end());
    }
    /** @brief A frame from the far side, delivered up the connection's receiver. */
    void push(std::span<const std::byte> frame) { rx_.deliver_borrowed(frame); }
    /** @brief The connection drops. */
    void drop() const { notify_down(); }
    std::deque<std::vector<std::byte>> sent; /**< @brief Frames sent over the connection. */
};

/** @brief What a record's sink saw: how many replies, and the last one's bytes and tree. */
struct got_t {
    int calls = 0;
    std::vector<std::byte> bytes;
    std::optional<tr::wire::tlv_t> reply;
};

void on_got(void* ctx, const tr::view::rope_t& reply) {
    auto* g = static_cast<got_t*>(ctx);
    ++g->calls;
    const tr::view::view_t m = reply.materialize();
    g->bytes.assign(m.bytes().begin(), m.bytes().end());
    g->reply.reset();
    if (auto d = tr::wire::decode(g->bytes)) g->reply = std::move(*d);
}

/** @brief The reply's `kind` (child 3), or 0xFF when there is none. */
std::uint8_t kind_of(const got_t& g) {
    if (!g.reply || g.reply->children.size() < 4) return 0xFF;
    return tr::detail::load_le<std::uint8_t>(g.reply->children[3].payload);
}

/** @brief The error code an `ERROR` reply carries in its `STATUS{ ERROR{ VALUE u16 } }`. */
std::optional<std::uint16_t> err_of(const got_t& g) {
    if (kind_of(g) != static_cast<std::uint8_t>(reply_kind_t::ERROR) ||
        g.reply->children.size() < 5)
        return std::nullopt;
    const auto& st = g.reply->children[4];
    if (st.children.empty() || st.children[0].children.empty()) return std::nullopt;
    const auto& v = st.children[0].children[0].payload;
    if (v.size() != 2) return std::nullopt;
    return tr::detail::load_le<std::uint16_t>(v);
}

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> raw(4);
    tr::detail::store_le<std::uint32_t>(raw, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief The answer a far side sends to the router's request number @p n. */
std::vector<std::byte> answer_to(char n) {
    const std::string token = std::string("~o0000000") + n;
    return tr::testing::b_fwd_reply(reply_kind_t::RESULT, b_path({token}),
                                    b_path({"sensor", "temp"}), b_value_u32(21));
}

/** @brief Spin (with yields) until @p ready holds, for at most about two seconds. */
template <class Ready>
bool wait_for(Ready&& ready) {
    for (int i = 0; i < 2000 && !ready(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return ready();
}

template <bool kEngine>
int run() {
    if constexpr (!kEngine) {
        return tr::testing::skipped("fwd_originate_self_heal", "kSelfHealLinks = false");
    } else {
        std::vector<conn_t*> conns;
        tr::net::self_heal_link_t link(
            [&conns](const tr::net::conn_settings_t&, const tr::wire::tlv_node_t*,
                     tr::mem::block_source_t& src) -> tr::net::transport_result_t {
                tr::net::transport_ptr_t p = tr::net::make_transport<conn_t>(src);
                if (!p) return std::unexpected(tr::graph::status_t::BACKPRESSURE);
                conns.push_back(static_cast<conn_t*>(p.get()));
                return p;
            },
            tr::net::conn_settings_t{}, {}, false, tr::mem::heap_source());
        graph_t g;
        fwd_router_t a{g};
        int stray = 0;
        a.on_reply([](void* c, const tr::view::rope_t&) { ++*static_cast<int*>(c); }, &stray);
        (void)a.attach_link("net/sh/b", link);
        // The owner's part, with no vertex to write: each state handed back is dropped.
        for (auto s = link.born(); s; s = link.born()) {
        }
        for (auto s = link.acquire(); s; s = link.born()) {
        }
        check(wait_for(
                  [&] { return link.state() == tr::net::link_state_t::UP && conns.size() == 1; }),
              "the link is up on its first connection");
        if (conns.size() != 1) return tr::testing::summary("fwd_originate_self_heal");

        std::printf("a request sent from the application's thread pairs with its reply\n");
        got_t first;
        fwd_router_t::origin_t s1{&on_got, &first};
        check(a.originate(s1, fwd_op_t::READ, path_t("/net/sh/b/sensor/temp")).has_value(),
              "  originate accepted");
        check(conns[0]->sent.size() == 1, "  the request went over the connection");
        conns[0]->push(answer_to('0'));
        check(first.calls == 1 && kind_of(first) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "  its reply, delivered by the engine, is paired");
        check(a.drop_stats().reply_arrival_dropped == 0 && stray == 0, "  nothing refused");

        std::printf("a reconnect ends the pending request; its late reply pairs nothing\n");
        got_t second;
        fwd_router_t::origin_t s2{&on_got, &second};
        check(a.originate(s2, fwd_op_t::READ, path_t("/net/sh/b/sensor/temp")).has_value(),
              "  a second request accepted");
        conns[0]->drop();
        for (auto s = link.born(); s; s = link.born()) {  // the owner takes the states owed
        }
        check(wait_for([&] { return second.calls == 1; }), "  the request ended");
        check(!s2.armed() &&
                  err_of(second) == static_cast<std::uint16_t>(tr::wire::err_t::TRANSPORT_DOWN),
              "  its sink got TRANSPORT_DOWN");
        check(a.origin_link_downs() == 1, "  the end is counted");
        for (auto s = link.acquire(); s; s = link.born()) {
        }
        check(wait_for(
                  [&] { return link.state() == tr::net::link_state_t::UP && conns.size() == 2; }),
              "  the link is up again on a new connection");
        if (conns.size() == 2) conns[1]->push(answer_to('1'));
        check(second.calls == 1 && stray == 1, "  the late reply pairs nothing");
        return tr::testing::summary("fwd_originate_self_heal");
    }
}

}  // namespace

int main() {
    std::printf("#3698 — originate over a self-healing link\n\n");
    return run<tr::net::kSelfHealLinks>();
}
