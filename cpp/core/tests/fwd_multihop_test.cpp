/**
 * @file
 * @brief RFC-0004 / ADR-0035 slice 3 — multi-hop FWD forwarding + zero-copy `src` accumulation,
 *        proven over LIVE transport_ws links.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A 4-party chain
 *
 *     client  --ws-->  node A (forwarder)  --ws-->  node M (forwarder)  --ws-->  node B (terminus)
 *
 * carries a FWD{op, dst=/up/up/sensor, src=/reply-ep} from the client. Each forwarder resolves
 * the leading dst segment "up" to its transport child, STRIPS it, PREPENDS to src the NAME by
 * which it addresses the inbound link ("cli" at A, "a" at M), and forwards. B sees
 * FWD{dst=/sensor, src=/a/cli/reply-ep}, resolves /sensor locally and answers with a reply
 * write (RFC-0030 §8.3) over the link the request arrived on; the reply's dst is that src, so
 * it is routed home M -> A -> client like any other write.
 *
 * Assertions:
 *   - B receives dst shrunk to /sensor and src grown to /a/cli/reply-ep, BYTE-EXACT
 *     (the dst-shrink / src-grow prepend invariant, RFC-0004 §B);
 *   - the client receives a reply write (WRITE, dst /reply-ep, empty src) carrying the EXACT
 *     stored VALUE, whose PATH_REF_REVERSE child is B's PAIR for /sensor with each relay's
 *     PAIR for the link the reply arrived on prepended: A's, then M's, then B's (§8.4 rule 2);
 *   - a forwarded WRITE updates B's LKV and is acknowledged with the empty STATUS;
 *   - an EMPTY src crosses both hops empty, and the terminus then answers nothing;
 *   - a frame with the retired REPLY op byte (3) is dropped at the first forwarding hop and
 *     counted in malformed_rx, never relayed (RFC-0030 §10.1);
 *   - a non-resolvable dst is answered with a top-level ERROR(PATH_NOT_FOUND).
 *
 * Every link of the three nodes is driven on the test's own thread (#3489): no sleeps, and
 * every wait is bounded.
 */

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/ws/transport_ws.hpp"
#include "pumped_io.hpp"
#include "send_tap.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using namespace std::chrono_literals;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::ws_client_transport_t;
using tr::net::ws_server_transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::mailbox_t;
using tr::testing::make_value;
using tr::testing::pump;

// --- wire builders (canonical bytes via the production emit helpers) ---------
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (std::string_view s : segs) {
        (void)tr::wire::emit_path_segment(body, s);
    }
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}
std::vector<std::byte> b_value_u32(std::uint32_t v) {
    std::vector<std::byte> p(4);
    tr::detail::store_le<std::uint32_t>(p, v);
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, p);
    return out;
}
using tr::testing::b_fwd;
using tr::testing::read_reply;

/**
 * @brief What B saw inbound for the last request — captured byte-exact for the dst-shrink / src-
 *        grow assertion (observed on A's link to B).
 */
struct observed_t {
    std::vector<std::byte> dst;
    std::vector<std::byte> src;
    opt_t opt{}; /**< @brief The inbound ROOT's opt — the #1109 / RFC-0025 stamp-carriage arm. */
    /** @brief The inbound ROOT's trailer timestamp, in whichever form `opt.tf` names. */
    std::optional<tr::wire::timestamp_t> ts{};
    std::size_t frames = 0; /**< @brief How many frames B was sent. */
    void set(const tr::wire::tlv_node_t& fwd) {
        ++frames;
        opt = fwd.opt();
        const auto trailer = fwd.trailer();
        ts = trailer ? trailer->ts : std::nullopt;
        // Children 1 and 2 are dst and src; a validated node's bytes are its wire encoding.
        std::size_t i = 0;
        for (const tr::wire::tlv_node_t c : fwd.children()) {
            if (i == 1) dst.assign(c.bytes().begin(), c.bytes().end());
            if (i == 2) src.assign(c.bytes().begin(), c.bytes().end());
            ++i;
        }
    }
    std::vector<std::byte> snap_dst() { return dst; }
    std::vector<std::byte> snap_src() { return src; }
    /** @brief The root opt and trailer timestamp B last saw, snapshotted together. */
    std::pair<opt_t, std::optional<tr::wire::timestamp_t>> snap_stamp() { return {opt, ts}; }
};

using tr::testing::vector_bytes;

constexpr auto kBudget = 5000ms;

}  // namespace

int main() {
    std::printf(
        "Multi-hop FWD over live transport_ws: client -> A -> M (forward) -> B (terminus)\n");

    tr::net::wait_module_t io;  // every link of the four nodes waits here

    // ----- node B: the terminus. /sensor holds a known VALUE; runs a ws server. -
    graph_t graph_b;
    const auto sensor_path = path_t::parse("/sensor");
    tr::graph::vertex_handle_t vB = graph_b.register_vertex(*sensor_path, role_t::STORED_VALUE);
    const std::uint32_t kStored = 0xDEADBEEFu;
    (void)graph_b.write(vB, make_value(b_value_u32(kStored)));

    observed_t b_seen;
    fwd_router_t router_b(graph_b, tr::net::boot_epoch_t{1});
    ws_server_transport_t srv_b(0, {.wait = &io});
    if (!srv_b.ok()) {
        std::fprintf(stderr, "node B: ws server failed to bind\n");
        return 1;
    }
    (void)router_b.attach_link("b-in",
                               srv_b);  // B replies over whatever link a request came in on

    // ----- node M: the second forwarder. ws server (for A) + ws client (to B). ---
    graph_t graph_m;
    fwd_router_t router_m(graph_m, tr::net::boot_epoch_t{1});
    ws_server_transport_t srv_m(0, {.wait = &io});
    if (!srv_m.ok()) {
        std::fprintf(stderr, "node M: ws server failed to bind\n");
        return 1;
    }
    ws_client_transport_t m_to_b("127.0.0.1", srv_b.local_port(), {.wait = &io});
    m_to_b.start_receiving();
    if (!m_to_b.ok() || !pump(io, [&] { return m_to_b.link_up(); })) {
        std::fprintf(stderr, "node M: ws client to B failed to connect\n");
        return 1;
    }
    (void)router_m.attach_link("a", srv_m);  // M's name for the inbound link from A
    // What B receives is what M sends on its link to B, so that link is where it is observed.
    tr::testing::send_tap_t m_up(m_to_b, [&b_seen](std::span<const std::byte> f) {
        if (const auto fwd = tr::wire::tlv_node_t::over(f)) b_seen.set(*fwd);
    });
    (void)router_m.attach_link("up", m_up);  // M's name for the link to B

    // ----- node A: the first forwarder. ws server (for the client) + ws client (to M).
    graph_t graph_a;  // A holds no local data — it only forwards.
    fwd_router_t router_a(graph_a, tr::net::boot_epoch_t{1});
    ws_server_transport_t srv_a(0, {.wait = &io});
    if (!srv_a.ok()) {
        std::fprintf(stderr, "node A: ws server failed to bind\n");
        return 1;
    }
    ws_client_transport_t a_to_m("127.0.0.1", srv_m.local_port(), {.wait = &io});
    a_to_m.start_receiving();
    if (!a_to_m.ok() || !pump(io, [&] { return a_to_m.link_up(); })) {
        std::fprintf(stderr, "node A: ws client to M failed to connect\n");
        return 1;
    }
    (void)router_a.attach_link("cli", srv_a);  // A's name for the inbound client link
    (void)router_a.attach_link("up", a_to_m);  // A's name for the link to M

    // ----- the client: originator. A bare ws client to A; it reads the reply frames
    // itself, off the link its requests left by.
    mailbox_t inbox;
    ws_client_transport_t c_to_a("127.0.0.1", srv_a.local_port(), {.wait = &io});
    c_to_a.set_receiver(
        [](void* ctx, std::span<const std::byte> f) {
            static_cast<mailbox_t*>(ctx)->push(std::vector<std::byte>(f.begin(), f.end()));
        },
        &inbox);
    c_to_a.set_rope_receiver(
        [](void* ctx, tr::view::rope_t f) {
            const tr::view::view_t mat = f.materialize();
            const auto b = mat.bytes();
            static_cast<mailbox_t*>(ctx)->push(std::vector<std::byte>(b.begin(), b.end()));
        },
        &inbox);
    c_to_a.start_receiving();
    if (!c_to_a.ok() || !pump(io, [&] { return c_to_a.link_up(); })) {
        std::fprintf(stderr, "client: ws client to A failed to connect\n");
        return 1;
    }
    // The next reply home, the four nodes driven until it lands.
    const auto next_reply = [&]() -> std::optional<std::vector<std::byte>> {
        if (!pump(io, [&] { return inbox.size() != 0; }, kBudget)) return std::nullopt;
        return inbox.wait(0ms);
    };
    const auto reply_ep = b_path({"reply-ep"});
    const auto dst_sensor = b_path({"up", "up", "sensor"});

    // ===== 1) READ /up/up/sensor -> byte-exact dst-shrink / src-grow + round-trip =
    std::printf("READ forwarded A->M->B; the reply write is routed back:\n");
    c_to_a.send(b_fwd(fwd_op_t::READ, dst_sensor, reply_ep));
    auto r1 = next_reply();
    check(r1.has_value(), "client received a reply for the forwarded READ");
    if (r1) {
        const auto rep = read_reply(*r1);
        check(rep.ok, "the reply is a reply write: WRITE, empty src, one payload, 0x15 last");
        const auto want_dst = tr::wire::decode(reply_ep);
        check(want_dst && std::ranges::equal(rep.dst, want_dst->payload),
              "reply dst fully consumed to /reply-ep at the client");
        check(rep.result() && rep.payload_type == type_t::VALUE && rep.payload_body.size() == 4 &&
                  tr::detail::load_le<std::uint32_t>(rep.payload_body) == kStored,
              "reply payload == the exact stored VALUE u32=0xDEADBEEF (byte-exact end to end)");
        // RFC-0030 §8.4 rule 2: B seeds the reverse child with its PAIR for /sensor; each relay
        // prepends its PAIR for the link the reply arrived on — M's "up", then A's "up".
        constexpr std::size_t kPair = tr::wire::kPathPairRecordBytes;
        check(rep.reverse.size() == 3 * kPair, "the reverse child holds three PAIRs");
        const auto conn_a = graph_a.find(path_t("/up").key());
        const auto conn_m = graph_m.find(path_t("/up").key());
        const auto slot_a = conn_a ? graph_a.vertex_slot(*conn_a) : std::nullopt;
        const auto slot_m = conn_m ? graph_m.vertex_slot(*conn_m) : std::nullopt;
        const auto slot_b = graph_b.vertex_slot(vB);
        const auto e0 = tr::wire::path_pair_at(rep.reverse, 0);
        const auto e1 = tr::wire::path_pair_at(rep.reverse, kPair);
        const auto e2 = tr::wire::path_pair_at(rep.reverse, 2 * kPair);
        check(e0 && slot_a && e0->index == slot_a->index && e0->generation == slot_a->generation,
              "element 0 is A's PAIR for its link toward M (the last hop prepends first)");
        check(e1 && slot_m && e1->index == slot_m->index && e1->generation == slot_m->generation,
              "element 1 is M's PAIR for its link toward B");
        check(e2 && slot_b && e2->index == slot_b->index && e2->generation == slot_b->generation,
              "element 2 is B's PAIR for /sensor (the responder's seed)");
    }
    // The dst-shrink / src-grow proof, observed on the link into B.
    check(b_seen.snap_dst() == b_path({"sensor"}),
          "B saw dst shrunk to /sensor (an 'up' segment stripped at each hop)");
    check(b_seen.snap_src() == b_path({"a", "cli", "reply-ep"}),
          "B saw src grown to /a/cli/reply-ep (each hop's inbound-link NAME prepended)");

    // ===== 2) WRITE /up/up/sensor -> B's LKV updated + the empty STATUS ack =======
    std::printf("WRITE forwarded A->M->B; LKV updated + STATUS ack:\n");
    const std::uint32_t kWritten = 0x12345678u;
    c_to_a.send(b_fwd(fwd_op_t::WRITE, dst_sensor, reply_ep, {}, b_value_u32(kWritten)));
    auto r2 = next_reply();
    check(r2.has_value(), "client received a reply for the forwarded WRITE");
    if (r2) {
        const auto rep = read_reply(*r2);
        check(rep.result() && rep.payload_type == type_t::STATUS && rep.payload_body.empty(),
              "the WRITE is acknowledged with the empty STATUS");
    }
    const auto stored = graph_b.read(vB);
    check(stored.has_value(), "B /sensor readable after forwarded WRITE");
    if (stored) {
        const auto inner = tr::wire::decode((*stored)->only());
        check(inner && inner->type == type_t::VALUE && inner->payload.size() == 4 &&
                  tr::detail::load_le<std::uint32_t>(inner->payload) == kWritten,
              "B /sensor LKV updated to the forwarded value (byte-exact)");
    }

    // ===== 2a) an EMPTY src stays empty across both hops; nothing answers ========
    // RFC-0030 §8.5: an empty src is the no-reply marker, and no hop grows it — a hop that did
    // would turn an unacknowledged write into a request the terminus answers.
    std::printf("unacknowledged WRITE: the empty src crosses both hops, no reply:\n");
    {
        const std::uint32_t kQuiet = 0x0BADF00Du;
        const std::size_t seen = b_seen.frames;
        c_to_a.send(b_fwd(fwd_op_t::WRITE, dst_sensor, b_path({}), {}, b_value_u32(kQuiet)));
        check(pump(
                  io, [&] { return b_seen.frames != seen; }, kBudget),
              "the unacknowledged WRITE reached B");
        check(b_seen.snap_src() == b_path({}), "B saw the src still EMPTY after two hops");
        tr::testing::pump_for(io, 300ms);
        check(inbox.size() == 0, "and the terminus answered nothing");
        const auto now = graph_b.read(vB);
        bool applied = false;
        if (now) {
            const auto inner = tr::wire::decode((*now)->only());
            applied = inner && inner->payload.size() == 4 &&
                      tr::detail::load_le<std::uint32_t>(inner->payload) == kQuiet;
        }
        check(applied, "the write was still applied at B");
        (void)graph_b.write(vB, make_value(b_value_u32(kStored)));
    }

    // ===== 2b) the retired REPLY op byte is dropped at the first hop, counted ======
    std::printf("op byte 3 (retired REPLY): dropped at the forwarding hop, counted:\n");
    {
        const std::size_t seen = b_seen.frames;
        const std::size_t malformed = router_a.drop_stats().malformed_rx;
        c_to_a.send(tr::testing::b_fwd_raw_op(tr::graph::kRetiredReplyOp, dst_sensor, reply_ep, {},
                                              b_value_u32(kStored)));
        check(pump(
                  io, [&] { return router_a.drop_stats().malformed_rx == malformed + 1; }, kBudget),
              "A counted the frame in malformed_rx");
        tr::testing::pump_for(io, 200ms);
        check(b_seen.frames == seen, "the frame was never relayed toward B");
        check(router_m.drop_stats().malformed_rx == 0, "M never saw it");
        check(inbox.size() == 0, "and nothing answered it");
    }

    // ===== 2c) #1109 — a TF=0 origin stamp survives the whole round trip =========
    // client (stamps) -> A, M (forward hops preserve) -> B (terminus ECHOES) -> M, A
    // (reply hops preserve) -> client (reads its own stamp back). This is the
    // ICMP-echo RTT construction end-to-end over live links: it reddens if the
    // forward rebuild drops the trailer, if the terminus strips instead of echoing,
    // or if a reply hop drops it on the way home.
    std::printf("stamped READ: the origin's TS echoes home across every hop:\n");
    constexpr std::int64_t kStampNs = 0x0102030405060708LL;
    {
        std::vector<std::byte> stamped = b_fwd(fwd_op_t::READ, dst_sensor, reply_ep);
        opt_t o = opt_t::decode(std::to_integer<std::uint8_t>(stamped[1]));
        o.ts = true;  // TF stays 0 — the absolute form (#1109 ships TF=0 only)
        stamped[1] = static_cast<std::byte>(o.encode());
        tr::wire::emit_trailer_ts(stamped, /*relative=*/false, kStampNs);
        c_to_a.send(stamped);
    }
    auto r2b = next_reply();
    check(r2b.has_value(), "client received a reply for the stamped READ");
    if (r2b) {
        const auto dec = tr::wire::decode(*r2b);
        check(dec.has_value(), "stamped reply decodes");
        if (dec) {
            check(dec->opt.ts && !dec->opt.tf, "reply outer header carries a TF=0 trailer");
            check(dec->trailer.has_value() && dec->trailer->ts.has_value() &&
                      !dec->trailer->ts->relative && dec->trailer->ts->value == kStampNs,
                  "reply echoes the origin's stamp VERBATIM after the forwarded hops");
        }
        check(read_reply(*r2b).result(), "stamped READ still answers with the value");
    }

    // ===== 2d) RFC-0025 §4.2.1 clause 4 rule 2 — a relay carries TF=1 VERBATIM ===
    // `stream/tf1-reserved`'s relay arm. The vector's own frame is addressed to a TERMINUS
    // (dst=/sensor/temp) because that is where rules 1 and 3 live (op_resolve_test.cpp); a
    // RELAYED frame by definition carries a routed dst, so this arm reuses the chain's
    // address and the vector's TRAILER — asserted byte-identical to its last four
    // bytes, so the two arms cannot drift onto different stamps.
    //
    // What can be false here: the forward rebuild re-heads the frame (dst shrinks, src grows)
    // and re-emits the trailer window from `opt.TS`/`opt.TF`. A hop that normalized the stamp
    // it does not understand — widening TF=1's 4 bytes to 8, or dropping the bit — would still
    // deliver a well-formed frame and still be answered. Only reading what B ACTUALLY SAW
    // catches it. Section 2c above is the TF=0 twin, so the pair together says the hops
    // preserve the trailer in whichever width TF names.
    std::printf("RFC-0025 Q10: a TF=1 root crosses the forwarding hops VERBATIM:\n");
    const auto tf1_vec = vector_bytes("stream/tf1-reserved");
    check(tf1_vec.size() == 42, "the stream/tf1-reserved vector loaded (42 bytes)");
    {
        std::vector<std::byte> rel = b_fwd(fwd_op_t::READ, dst_sensor, reply_ep);
        opt_t o = opt_t::decode(std::to_integer<std::uint8_t>(rel[1]));
        o.ts = true;
        o.tf = true;  // the anchorless root form — reserved grammar, never minted
        rel[1] = static_cast<std::byte>(o.encode());
        tr::wire::emit_trailer_ts(rel, /*relative=*/true, -250000);
        check(std::equal(tf1_vec.end() - 4, tf1_vec.end(), rel.end() - 4),
              "the probe's trailer is the VECTOR's four bytes, not a second stamp");
        c_to_a.send(rel);
    }
    auto r2c = next_reply();
    check(r2c.has_value(), "client received a reply for the TF=1-stamped READ");
    {
        const auto [b_opt, b_ts] = b_seen.snap_stamp();
        check(b_opt.ts && b_opt.tf,
              "B saw the root's TS=1/TF=1 bits SURVIVE the hops — not normalized away");
        check(b_ts.has_value() && b_ts->relative && b_ts->value == -250000,
              "... carrying the same signed 4-byte delta the origin sent (verbatim)");
    }
    if (r2c) {
        const auto dec = tr::wire::decode(*r2c);
        check(dec.has_value(), "the TF=1 reply decodes");
        check(read_reply(*r2c).result(),
              "a TF=1 root is still answered with the value — reserved is carried, not refused");
        if (dec)
            check(!dec->opt.ts && !dec->trailer.has_value(),
                  "and comes home UNSTAMPED: the anchorless root is never echoed (rule 3)");
    }

    // ===== 3) non-resolvable dst -> ERROR(PATH_NOT_FOUND) routed back ============
    std::printf("READ of a non-resolvable dst -> ERROR(PATH_NOT_FOUND) routed home:\n");
    c_to_a.send(b_fwd(fwd_op_t::READ, b_path({"up", "up", "nope"}), reply_ep));
    auto r3 = next_reply();
    check(r3.has_value(), "client received a reply for the non-resolvable READ");
    if (r3) {
        const auto rep = read_reply(*r3);
        // RFC-0030 §8.6: a top-level ERROR{ VALUE u16 LE registered code }, not STATUS-wrapped.
        check(rep.ok && rep.payload_type == type_t::ERROR &&
                  rep.error == static_cast<std::uint16_t>(tr::wire::err_t::PATH_NOT_FOUND),
              "the payload is a top-level ERROR{ VALUE u16=0x0020 tr::path::not_found }");
    }

    return tr::testing::summary("fwd_multihop");
    // RAII teardown: client transport -> A transports -> router_a -> M transports -> router_m
    // -> B transport -> router_b, and the wait module last.
}
