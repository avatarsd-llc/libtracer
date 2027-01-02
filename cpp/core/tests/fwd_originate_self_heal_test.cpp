/**
 * @file
 * @brief #3698 — a request through a door over a self-healing link: its reply is accepted from the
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

using tr::graph::graph_t;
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

/** @brief What a handle's sink saw: how many ends, and the last one's error. */
struct got_t {
    int calls = 0;
    std::optional<tr::graph::status_t> error;
};

void on_got(void* ctx, const tr::graph::pending_outcome_t& out) {
    auto* g = static_cast<got_t*>(ctx);
    ++g->calls;
    g->error = out.error;
}

/** @brief An opaque `VALUE` TLV holding a little-endian `u32`. */
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> raw(4);
    tr::detail::store_le<std::uint32_t>(raw, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, raw);
    return out;
}

/** @brief The answer a far side sends to the request in slot 0 at generation @p gen. */
std::vector<std::byte> answer_to(std::uint32_t gen) {
    const std::string token = tr::testing::reply_token(1, 0, gen);
    return tr::testing::b_fwd_reply(b_path({token}), b_value_u32(21));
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
        fwd_router_t a{g, tr::net::boot_epoch_t{1}};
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
        const auto temp = g.make_path("/net/sh/b/sensor/temp");
        if (!temp) return tr::testing::summary("fwd_originate_self_heal");
        got_t first;
        tr::graph::pending_t s1{&on_got, &first};
        check(g.read(*temp, s1).has_value(), "  the read went through the door");
        check(conns[0]->sent.size() == 1, "  the request went over the connection");
        conns[0]->push(answer_to(0));
        check(first.calls == 1 && !first.error, "  its reply, delivered by the engine, matches");
        check(a.drop_stats().reply_arrival_dropped == 0 && a.drop_stats().reply_unmatched == 0,
              "  nothing refused");

        std::printf("a reconnect ends the pending request; its late reply pairs nothing\n");
        got_t second;
        tr::graph::pending_t s2{&on_got, &second};
        check(g.read(*temp, s2).has_value(), "  a second request went through the door");
        conns[0]->drop();
        for (auto s = link.born(); s; s = link.born()) {  // the owner takes the states owed
        }
        check(wait_for([&] { return second.calls == 1; }), "  the request ended");
        check(!s2.armed() && second.error == tr::graph::status_t::TRANSPORT_DOWN,
              "  its sink got TRANSPORT_DOWN");
        check(a.origin_link_downs() == 1, "  the end is counted");
        for (auto s = link.acquire(); s; s = link.born()) {
        }
        check(wait_for(
                  [&] { return link.state() == tr::net::link_state_t::UP && conns.size() == 2; }),
              "  the link is up again on a new connection");
        if (conns.size() == 2) conns[1]->push(answer_to(1));
        check(second.calls == 1 && a.drop_stats().reply_unmatched == 1,
              "  the late reply matches nothing");
        return tr::testing::summary("fwd_originate_self_heal");
    }
}

}  // namespace

int main() {
    std::printf("#3698 — a door request over a self-healing link\n\n");
    return run<tr::net::kSelfHealLinks>();
}
