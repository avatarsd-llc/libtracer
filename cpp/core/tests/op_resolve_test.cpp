/**
 * @file
 * @brief RFC-0004 / ADR-0035 — op_resolver_t host tests, over the ADR-0041 terminus arena.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * A node arena-decodes a FWD, resolves it against a LOCAL vertex, applies
 * READ / WRITE / AWAIT (+ a FIELD :field selector), and builds the FWD{REPLY} as
 * a zero-copy rope. The load-bearing check (like graph_test's "read is a clone")
 * is that the reply payload SHARES the vertex's stored segment — proven via
 * use_count + segment-pointer identity on the rope links, before any flatten.
 * The AWAIT cases exercise the waiter/condvar path under TSan. New ADR-0041
 * cases: a CRC-carrying WRITE stores trailer-LESS bytes (§4), and a
 * non-canonical dst PATH still resolves via the path_key re-emit fallback (§3).
 * Input FWDs are built via the codec (round-trip-safe), replies decoded back.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "graph_sinks.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/packed_path.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_await.hpp"
#include "test_support.hpp"
#include "test_values.hpp"
#include "test_vectors.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using namespace std::chrono_literals;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::op_resolver_t;
using tr::graph::path_t;
using tr::graph::reply_kind_t;
using tr::graph::role_t;
using tr::graph::share_hint_t;
using tr::graph::status_t;
using tr::wire::opt_t;
using tr::wire::tlv_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::make_value;

// --- wire builders (canonical bytes via the production emit helpers) ---------
std::vector<std::byte> b_name(std::string_view s) {
    std::vector<std::byte> out;
    tr::wire::emit_name(out, s);
    return out;
}
std::vector<std::byte> b_path(std::initializer_list<std::string_view> segs) {
    std::vector<std::byte> body;
    for (std::string_view s : segs) {
        (void)tr::wire::emit_path_segment(body, s);
    }
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::PATH, opt_t{}, body);
    return out;
}
std::vector<std::byte> b_value(std::span<const std::byte> p) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::VALUE, opt_t{}, p);
    return out;
}
std::vector<std::byte> b_value(std::initializer_list<std::uint8_t> bytes) {
    std::vector<std::byte> p;
    for (std::uint8_t b : bytes) p.push_back(std::byte{b});
    return b_value(p);
}
std::vector<std::byte> b_subscriber(std::initializer_list<std::string_view> target) {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::SUBSCRIBER, opt_t{.pl = true}, b_path(target));
    return out;
}
void append(std::vector<std::byte>& dst, const std::vector<std::byte>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

using tr::testing::b_fwd;

using tr::testing::vector_bytes;

/**
 * @brief Arena-decode + resolve (ADR-0041): mirrors fwd_router_t's terminus wiring — decode_into
 *        from the (default) resource, resolve over the arena.
 */
tr::graph::result_t<tr::view::rope_t> resolve_bytes(op_resolver_t& resolver,
                                                    std::span<const std::byte> fwd,
                                                    std::string_view inbound_link = {}) {
    const auto arena = tr::wire::decode_into(fwd, tr::mem::heap_source());
    if (!arena) return std::unexpected(tr::graph::status_t::INVALID_PATH);
    return resolver.resolve(*arena, inbound_link);
}

/**
 * @brief A decoded reply: the flattened backing view kept alongside the tlv whose spans borrow it
 *        (the tlv must not outlive the view).
 */
struct decoded_reply_t {
    tr::view::view_t flat;
    tlv_t tlv;
};

/** @brief Decode a reply rope (flatten then decode — the one allowed copy, at the consumer). */
decoded_reply_t decode_reply(const tr::view::rope_t& reply) {
    tr::view::view_t flat = reply.flatten();
    const auto dec = tr::wire::decode(flat.bytes());
    return decoded_reply_t{std::move(flat), dec ? *dec : tlv_t{}};
}

std::uint8_t value_u8(const tlv_t& v) { return tr::detail::load_le<std::uint8_t>(v.payload); }

/**
 * @brief The registered u16 error code of a STATUS{ ERROR{ VALUE u16 LE } } payload (RFC-0002 §C) —
 *        0 when the shape doesn't match.
 */
std::uint16_t status_error_code(const tlv_t& status) {
    if (status.type != type_t::STATUS || status.children.size() != 1) return 0;
    const tlv_t& err = status.children[0];
    if (err.type != type_t::ERROR || !err.opt.pl || err.children.empty()) return 0;
    const tlv_t& id = err.children[0];
    if (id.type != type_t::VALUE || id.payload.size() != 2) return 0;
    return tr::detail::load_le<std::uint16_t>(id.payload);
}

// ---------------------------------------------------------------------------
void test_read_zero_copy() {
    std::printf("READ a STORED_VALUE -> reply payload shares the stored segment (zero-copy):\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);

    const std::vector<std::byte> val = b_value({0xD2, 0x04, 0x00, 0x00});  // VALUE u32=1234
    (void)g.write(v, make_value(val));

    // A read now REFERENCES the published rope instead of cloning it, so holding this result
    // does not move the segment's refcount: the LKV's own reference is the only one. (It read
    // `== 2` while a read copied the rope out.)
    const auto stored = g.read(v);
    check(stored.has_value() && (*stored)->only().owner.use_count() == 1,
          "holding a read result does not bump the stored segment");

    const auto fwd = b_fwd(fwd_op_t::READ, b_path({"sensor", "temp"}), b_path({"reply-ep"}));
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "resolve READ produced a reply");

    const auto& links = reply->links();
    check(links.size() == 2, "reply rope = fresh head + 1 roped payload link");
    const tr::view::view_t& payload_link = links.back();
    check(payload_link.owner.get() == (*stored)->only().owner.get(),
          "reply payload link SHARES the stored segment (segment-pointer identity)");
    // The property this test exists for is unchanged and is the one above: the reply's payload
    // link IS the stored segment, not a copy of it. What moved is the arithmetic — the reply
    // rope adds the only additional reference, because the read no longer adds one of its own.
    check((*stored)->only().owner.use_count() == 2,
          "stored segment refcount bumped by the reply rope alone (LKV+reply == 2), no copy");

    const auto dr = decode_reply(*reply);
    const tlv_t& r = dr.tlv;
    check(r.type == type_t::FWD && r.children.size() == 5, "reply decodes to a 5-child FWD");
    check(value_u8(r.children[0]) == static_cast<std::uint8_t>(fwd_op_t::REPLY), "op == REPLY");
    check(r.children[3].type == type_t::VALUE &&
              value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "kind == RESULT");
    // reply dst == request src (/reply-ep); reply src == the target's PAIR (RFC-0029 §6.2).
    check(tr::wire::equal(r.children[1], *tr::wire::decode(b_path({"reply-ep"}))),
          "reply dst == request src (/reply-ep)");
    const auto slot = g.vertex_slot(v);
    check(slot && tr::wire::equal(r.children[2], *tr::wire::decode(tr::testing::b_path_pair(
                                                     slot->index, slot->generation))),
          "reply src == the PAIR for /sensor/temp");
    check(r.children[4].type == type_t::VALUE && r.children[4].payload.size() == 4 &&
              tr::detail::load_le<std::uint32_t>(r.children[4].payload) == 1234,
          "reply payload decodes to the written VALUE u32=1234");
}

void test_write() {
    std::printf("WRITE a VALUE -> reply kind=RESULT, vertex LKV updated:\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);

    const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}), {},
                           b_value({0x2A}));
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "resolve WRITE produced a reply");
    const auto dr = decode_reply(*reply);
    const tlv_t& r = dr.tlv;
    check(r.type == type_t::FWD && r.children.size() == 4, "WRITE reply = 4 children (no payload)");
    check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "WRITE reply kind == RESULT");
    const auto rd = g.read(v);
    check(rd.has_value() && (*rd)->only().bytes().size() == 5 /*VALUE 01 00 01 00 2A*/,
          "vertex LKV updated by the WRITE");
    const auto inner = tr::wire::decode((*rd)->only());
    check(inner && inner->type == type_t::VALUE && value_u8(*inner) == 0x2A,
          "stored value decodes to the written byte 0x2A");
}

void test_await() {
    std::printf("AWAIT -> next write; and a timeout -> ERROR(TIMEOUT):\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);

    // 5s await; a writer thread supplies the next value after a short delay.
    std::vector<std::byte> tobuf(8);
    tr::detail::store_le<std::uint64_t>(tobuf, 5'000'000'000ull);  // 5s
    const auto fwd = b_fwd(fwd_op_t::AWAIT, b_path({"sensor", "temp"}), b_path({"reply-ep"}), {},
                           b_value(tobuf));
    // The AWAIT op resolves through `graph_t::await`, which is EDGE-triggered (it sees a
    // write ordered after it arms), so a write landing before the resolve gets there is never
    // observed — the #1418 defect. The `sleep_for(40ms)` this replaced was a guess about how
    // long that takes. Re-arm from the writer until the resolve is out, under a deadline that
    // exceeds the 5 s await timeout above so a broken wake path still fails rather than hangs.
    // Every re-arm writes the same 0x7B, so the payload assertion is unchanged.
    std::atomic<bool> resolved{false};
    std::thread writer([&] {
        // A BACKSTOP against a resolve that never returns, not a synchronization window: the
        // 5 s await above always releases this loop, so the deadline cannot fire in a real
        // failure. Generous on purpose — giving up while the resolving thread is merely
        // starved would reintroduce the defect this fix removes.
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!resolved.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            (void)g.write(v, make_value(b_value({0x7B})));  // VALUE u8=123
            std::this_thread::sleep_for(2ms);
        }
    });
    auto reply = resolve_bytes(resolver, fwd);
    resolved.store(true, std::memory_order_release);
    writer.join();
    check(reply.has_value(), "resolve AWAIT returned");
    const auto dr = decode_reply(*reply);
    const tlv_t& r = dr.tlv;
    check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "AWAIT reply kind == RESULT");
    check(r.children.size() == 5 && r.children[4].type == type_t::VALUE &&
              value_u8(r.children[4]) == 0x7B,
          "AWAIT reply payload == the next write (VALUE u8=123)");

    // Timeout path, no writer. The `await_timeout` hint (1ms) is the requester's and is not run
    // here (RFC-0004 Amendment 3, #2579): the wait ends when the application's clock door,
    // `graph_t::expire_awaits`, ends it. `kNoDeadline` ends every wait, deadline or not.
    std::vector<std::byte> tbuf(8);
    tr::detail::store_le<std::uint64_t>(tbuf, 1'000'000ull);  // 1ms
    const auto fwd_to =
        b_fwd(fwd_op_t::AWAIT, b_path({"sensor", "temp"}), b_path({"reply-ep"}), {}, b_value(tbuf));
    auto reply_to = tr::testing::with_expiry(
        g, 0, [&] { return resolve_bytes(resolver, fwd_to); }, &tr::testing::end_every_await);
    const auto drto = decode_reply(*reply_to);
    const tlv_t& rto = drto.tlv;
    check(value_u8(rto.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "AWAIT timeout reply kind == ERROR");
    check(status_error_code(rto.children[4]) == 0x0041 /*tr::flow::timeout*/,
          "ERROR payload == STATUS{ ERROR{ VALUE u16=0x0041 tr::flow::timeout } }");
}

/**
 * @brief #585: an AWAIT carrying a FIELD selector answers SCHEMA_NOT_FOUND instead of
 *        silently awaiting the whole vertex.
 *
 * Pre-fix, the selector was decoded, validated, and then DISCARDED, so `await <v>:<anything>`
 * was byte-identical to `await <v>` — a peer asking to be woken on one facet got the vertex,
 * or `tr::flow::timeout`, which it cannot tell from a quiet link.
 *
 * Verified against a build with the guard deleted: exactly TWO assertions flip — the two
 * status-CODE checks, which see 0x0041 `tr::flow::timeout` there instead of 0x0031. Read those
 * two. The `-> ERROR` checks beside them pass on the broken build too (a timeout is also an
 * ERROR reply), and the field-less case is an explicit CONTROL that must pass both ways,
 * pinning that ordinary await is untouched.
 */
void test_await_field_selector_is_enotty() {
    std::printf("AWAIT + :field -> ERROR(SCHEMA_NOT_FOUND), never a silent vertex await:\n");
    graph_t g;
    op_resolver_t resolver(g);
    tr::testing::carry_test_links(resolver);  // a remote subscribe needs its link's pairs (#1941)
    const auto path = path_t::parse("/sensor/temp");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);

    std::vector<std::byte> tbuf(8);
    tr::detail::store_le<std::uint64_t>(tbuf, 1'000'000ull);  // 1ms, so the control is quick

    const auto await_with = [&](const std::vector<std::byte>& sel) {
        const auto f = b_fwd(fwd_op_t::AWAIT, b_path({"sensor", "temp"}), b_path({"reply-ep"}), sel,
                             b_value(tbuf));
        // The synchronous arm runs no deadline (#2579): the suite's clock door ends the wait.
        auto reply = tr::testing::with_expiry(
            g, 0, [&] { return resolve_bytes(resolver, f); }, &tr::testing::end_every_await);
        check(reply.has_value(), "resolve AWAIT returned");
        return decode_reply(*reply);
    };
    const auto field_named = [](const char* name) {
        std::vector<std::byte> out;
        tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, b_name(name));
        return out;
    };

    // A field that does not exist for ANY verb.
    {
        const auto d = await_with(field_named("zzz_no_such_field"));
        const tlv_t& r = d.tlv;
        check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
              "AWAIT :zzz_no_such_field -> ERROR");
        check(status_error_code(r.children[4]) == 0x0031 /*tr::schema::not_found*/,
              "... and the code is SCHEMA_NOT_FOUND, not flow::timeout");
    }

    // A field that DOES exist for read and write. Still ENOTTY: the field is real, the
    // await surface is not (RFC-0010 §C). This is what separates "unknown field" from
    // "await has no field surface" — the fix is the second, not the first.
    {
        const auto d = await_with(field_named("subscribers"));
        const tlv_t& r = d.tlv;
        check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
              "AWAIT :subscribers -> ERROR (the field is real; the await is not)");
        check(status_error_code(r.children[4]) == 0x0031 /*tr::schema::not_found*/,
              "... SCHEMA_NOT_FOUND, though READ/WRITE serve :subscribers fine");
    }

    // The node-scoped census (#1503 step 5, RFC-0010 Amendment 1 §D.6). "Readable, never
    // awaitable" needs NO new guard and mints no new status: counters are not writes
    // and wake no awaiter, so nothing could ever fire such a wait, and the unconditional refusal
    // above already answers it — the amendment CITES this rule rather than adding one.
    // Named here so a future narrowing of that guard fails a test that says `:stats`.
    {
        std::vector<std::byte> sel;
        std::vector<std::byte> levels = b_name("stats");
        const auto mem = b_name("mem");
        const auto control = b_name("control");
        levels.insert(levels.end(), mem.begin(), mem.end());
        levels.insert(levels.end(), control.begin(), control.end());
        tr::wire::emit_tlv(sel, type_t::FIELD, opt_t{.pl = true}, levels);
        const auto d = await_with(sel);
        const tlv_t& r = d.tlv;
        check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
              "AWAIT :stats.mem.control -> ERROR (the census READS fine; the await does not)");
        check(status_error_code(r.children[4]) == 0x0031 /*tr::schema::not_found*/,
              "... SCHEMA_NOT_FOUND, never flow::timeout — a counter can never wake a wait");
    }

    // The `fwd/fwd-await-field-not-found` conformance vector's own bytes (#2731): the same
    // :stats.mem.control selector, with no await_timeout, refused before any wait.
    {
        const auto f = vector_bytes("fwd/fwd-await-field-not-found");
        auto reply = tr::testing::with_expiry(
            g, 0, [&] { return resolve_bytes(resolver, f); }, &tr::testing::end_every_await);
        check(reply.has_value(), "the fwd-await-field-not-found vector resolves");
        if (reply) {
            const auto d = decode_reply(*reply);
            check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR) &&
                      status_error_code(d.tlv.children[4]) == 0x0031 /*tr::schema::not_found*/,
                  "... and answers ERROR{SCHEMA_NOT_FOUND}, as the vector says");
        }
    }

    // CONTROL — passes with or without the fix. Ordinary await must still time out.
    {
        const auto d = await_with({});
        const tlv_t& r = d.tlv;
        check(status_error_code(r.children[4]) == 0x0041 /*tr::flow::timeout*/,
              "control: a field-less AWAIT still answers flow::timeout");
    }
}

/**
 * @brief #2113: the LOCAL `subscribe` and `await` on a `:field` path refuse with the status the
 *        wire AWAIT answers (reference/02 §#585), instead of binding the whole vertex.
 *
 * Pre-fix, both doors resolved `path.key()` and dropped `path.field()`: a callback subscribed to
 * `/x:schema` fired on every value write to `/x`, and an await on it waited on the vertex and
 * timed out. Every selector is refused, `:subscribers` and `:acl` included — the rule is that a
 * field has no notification surface, not that the field is unknown. The status compared against
 * is read from the wire reply, so the two doors cannot drift apart silently.
 */
void test_local_subscribe_await_field_path_matches_remote() {
    std::printf("local subscribe/await on a :field path -> the remote AWAIT's status:\n");
    graph_t g;
    op_resolver_t resolver(g);
    (void)g.register_vertex(*path_t::parse("/x"), role_t::STORED_VALUE);

    std::vector<std::byte> tbuf(8);
    tr::detail::store_le<std::uint64_t>(tbuf, 1'000'000ull);  // 1ms
    std::vector<std::byte> sel;
    tr::wire::emit_tlv(sel, type_t::FIELD, opt_t{.pl = true}, b_name("schema"));
    const auto remote = decode_reply(*resolve_bytes(
        resolver, b_fwd(fwd_op_t::AWAIT, b_path({"x"}), b_path({"reply-ep"}), sel, b_value(tbuf))));
    check(status_error_code(remote.tlv.children[4]) == 0x0031 /*tr::schema::not_found*/,
          "baseline: the remote AWAIT on :schema answers SCHEMA_NOT_FOUND");

    int fired = 0;
    const auto on_value = [](void* c, const tr::graph::value_t&) { ++*static_cast<int*>(c); };
    for (const char* text : {"/x:schema", "/x:acl", "/x:stats", "/x:settings.app.kp",
                             "/x:subscribers", "/x:subscribers[]"}) {
        const path_t p = *path_t::parse(text);
        const auto sub = g.subscribe(p, on_value, &fired);
        check(!sub.has_value() && sub.error() == status_t::SCHEMA_NOT_FOUND,
              (std::string("subscribe(cb) ") + text + " -> SCHEMA_NOT_FOUND"));
        const auto edge = g.subscribe(p, *path_t::parse("/sink"));
        check(!edge.has_value() && edge.error() == status_t::SCHEMA_NOT_FOUND,
              (std::string("subscribe(edge) ") + text + " -> SCHEMA_NOT_FOUND"));
        const auto w = tr::testing::await_within(g, p, std::chrono::milliseconds(1));
        check(!w.has_value() && w.error() == status_t::SCHEMA_NOT_FOUND,
              (std::string("await ") + text + " -> SCHEMA_NOT_FOUND, not flow::timeout"));
    }
    // The edge form's TARGET is checked too: a delivery lands on a vertex, so a `:field`
    // target used to be dropped silently and the edge delivered to the whole `/sink`.
    (void)g.register_vertex(*path_t::parse("/sink"), role_t::STORED_VALUE);
    for (const char* text : {"/sink:schema", "/sink:settings.app.kp", "/sink:subscribers[]"}) {
        const auto edge = g.subscribe(*path_t::parse("/x"), *path_t::parse(text));
        check(!edge.has_value() && edge.error() == status_t::SCHEMA_NOT_FOUND,
              (std::string("subscribe(/x -> ") + text + ") -> SCHEMA_NOT_FOUND"));
    }

    (void)g.write(*path_t::parse("/x"), make_value(b_value({0x07})));
    check(fired == 0, "no refused field subscription fires on a value write to the vertex");
    const auto sink = g.read(*path_t::parse("/sink"));
    check(!sink.has_value() && sink.error() == status_t::NOT_FOUND,
          "no refused edge delivered: /sink was never written");

    // CONTROL — a plain vertex path subscribes and delivers as before.
    const auto plain = g.subscribe(*path_t::parse("/x"), on_value, &fired);
    check(plain.has_value(), "control: subscribe(/x) still succeeds");
    (void)g.write(*path_t::parse("/x"), make_value(b_value({0x08})));
    check(fired == 1, "control: the plain subscription fires once on a value write");
}

/**
 * @brief RFC-0008 Amendment 2 (#1506) — the WIRE face of the await fix: `FWD{AWAIT}` at a
 *        HANDLER vertex answers a RESULT carrying the `on_read`-composed value, not an ERROR.
 *
 * The terminus calls `graph_t::await`, so it inherits the correction with no resolver change at
 * all — which is precisely why the behaviour is wire-visible and the instrument is an
 * amendment. Pre-fix this frame answered `ERROR{ tr::path::not_found }` *after* the awaited
 * write had already reached the handler's `on_write`. The `FWD{READ}` of the same vertex is the
 * positive control: the two ops must answer alike.
 */
void test_await_at_a_handler_replies_with_the_composed_value() {
    std::printf("AWAIT at a HANDLER terminus -> RESULT(on_read value), not ERROR:\n");
    graph_t g;
    op_resolver_t resolver(g);
    // Written on the writer thread's on_write, read in the awaiter's on_read: atomic.
    auto last = std::make_shared<std::atomic<std::uint8_t>>(0);
    tr::graph::handlers_t h;
    auto h_on_write = [last](const tr::graph::value_t& value,
                             const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        const auto dec = tr::wire::decode(value.only());
        if (dec) last->store(value_u8(*dec), std::memory_order_relaxed);
        return {};
    };
    h.on_write = tr::graph::thunk(h_on_write);
    auto h_on_read = [last]() -> tr::graph::result_t<tr::graph::value_ref_t> {
        return tr::graph::value_ref_t::composed(
            make_value(b_value({last->load(std::memory_order_relaxed)})));
    };
    h.on_read = tr::graph::thunk(h_on_read);
    const auto path = path_t::parse("/dev/seam");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::HANDLER, std::move(h));

    // POSITIVE CONTROL: FWD{READ} of the same vertex composes from the seam.
    check(g.write(v, make_value(b_value({0x2A}))).has_value(), "the handler accepts a write");
    {
        const auto f = b_fwd(fwd_op_t::READ, b_path({"dev", "seam"}), b_path({"reply-ep"}), {}, {});
        const auto reply = resolve_bytes(resolver, f);
        check(reply.has_value(), "control — resolve READ returned");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "control — READ at a handler replies RESULT");
        check(d.tlv.children.size() == 5 && value_u8(d.tlv.children[4]) == 0x2A,
              "control — and the payload is the composed VALUE u8=42");
    }

    std::vector<std::byte> tobuf(8);
    tr::detail::store_le<std::uint64_t>(tobuf, 5'000'000'000ull);  // 5s
    const auto fwd =
        b_fwd(fwd_op_t::AWAIT, b_path({"dev", "seam"}), b_path({"reply-ep"}), {}, b_value(tobuf));
    // Edge-triggered, so re-arm the write until the resolve is out (see test_await).
    std::atomic<bool> resolved{false};
    std::thread writer([&] {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (!resolved.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            (void)g.write(v, make_value(b_value({0x5B})));
            std::this_thread::sleep_for(2ms);
        }
    });
    auto reply = resolve_bytes(resolver, fwd);
    resolved.store(true, std::memory_order_release);
    writer.join();
    check(reply.has_value(), "resolve AWAIT returned");
    const auto d = decode_reply(*reply);
    check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "AWAIT at a handler replies RESULT — pre-fix this was ERROR{path::not_found}");
    check(d.tlv.children.size() == 5 && d.tlv.children[4].type == type_t::VALUE &&
              value_u8(d.tlv.children[4]) == 0x5B,
          "and the payload is the on_read-composed VALUE u8=91");
}

/**
 * @brief RFC-0008 Amendment 3 (#2208): a HANDLER registered `deliver_written = false` delivers
 *        only its local owner's writes — own subscribers and ancestors alike — while a peer's
 *        write still runs `on_write` and is still acknowledged.
 */
void test_handler_deliver_written_false() {
    std::printf("RFC-0008 Am.3 — a handler that does not deliver a peer's write:\n");
    graph_t g;
    auto writes = std::make_shared<int>(0);
    tr::graph::handlers_t h;
    auto h_on_write = [writes](const tr::graph::value_t&,
                               const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        ++*writes;
        return {};
    };
    h.on_write = tr::graph::thunk(h_on_write);
    h.deliver_written = false;
    const tr::graph::handlers_t control_h{.on_write = tr::graph::thunk(h_on_write)};
    const tr::graph::vertex_handle_t rv = g.register_vertex(path_t("/r"), role_t::STORED_VALUE);
    const tr::graph::vertex_handle_t hv = g.register_vertex(path_t("/r/h"), role_t::HANDLER, h);
    const tr::graph::vertex_handle_t cv =
        g.register_vertex(path_t("/r/c"), role_t::HANDLER, control_h);

    auto at_h = std::make_shared<int>(0);
    auto at_c = std::make_shared<int>(0);
    auto at_r = std::make_shared<int>(0);
    auto on_h = [at_h](const tr::graph::value_t&) { ++*at_h; };
    auto on_c = [at_c](const tr::graph::value_t&) { ++*at_c; };
    auto on_r = [at_r](const tr::graph::value_t&) { ++*at_r; };
    check(g.subscribe(path_t("/r/h"), on_h).has_value(), "subscribe to the suppressing handler");
    check(g.subscribe(path_t("/r/c"), on_c).has_value(), "subscribe to the default handler");
    check(g.subscribe(path_t("/r"), on_r).has_value(), "subscribe to the common ancestor");

    // The owner's write is the handler's publish path: delivered, own and ancestor.
    check(g.write(hv, make_value(b_value({0x01}))).has_value(), "the owner's write succeeds");
    check(*writes == 1 && *at_h == 1 && *at_r == 1,
          "the OWNER's write runs on_write and delivers to own and ancestor subscribers");

    // A peer's write: accepted, on_write runs, nothing delivered anywhere.
    check(g.write(hv, make_value(b_value({0x02})), "peer-a").has_value(),
          "a PEER's write is still acknowledged as a success");
    check(*writes == 2, "... and on_write still ran");
    check(*at_h == 1, "... but the handler's own subscriber saw nothing");
    check(*at_r == 1, "... and neither did the ancestor's: bubbling is suppressed too");

    // Control: the same peer write at a default handler delivers as it always did.
    check(
        g.write(cv, make_value(b_value({0x03})), "peer-a").has_value() && *at_c == 1 && *at_r == 2,
        "control — a default handler delivers a peer's write, own and ancestor");

    // A branch write by a peer that lands a slice at the suppressing handler: on_write runs,
    // the slice is not delivered at the handler's subscription point.
    std::vector<std::byte> leaf;
    tr::wire::emit_name(leaf, "h");
    append(leaf, b_value({0x04}));
    std::vector<std::byte> root;
    tr::wire::emit_name(root, "r");
    tr::wire::emit_tlv(root, type_t::POINT, opt_t{.pl = true}, leaf);
    std::vector<std::byte> branch;
    tr::wire::emit_tlv(branch, type_t::POINT, opt_t{.pl = true}, root);
    const int root_before = *at_r;
    check(g.write(rv, make_value(branch)).has_value() && *at_h == 2 && *at_r == root_before + 1,
          "control — the OWNER's branch write delivers the handler's slice, and the root's tree");
    const int before = *writes;
    check(g.write(rv, make_value(branch), "peer-a").has_value(),
          "a PEER's branch write over the handler is acknowledged");
    check(*writes == before + 1 && *at_h == 2,
          "... runs the handler's on_write and delivers its slice to nobody there");
    // RFC-0008 Am.3 clause 6: the branch root's own tree is the root's write, so its
    // subscriber still gets it — the slice is not re-encoded out.
    check(*at_r == root_before + 2,
          "... while the branch root's subscriber still receives the root's tree (clause 6)");

    // Visibility: `:schema` reports the flag read-only, and only where it is set.
    const auto has = [](std::span<const std::byte> hay, std::string_view needle) {
        return std::search(
                   hay.begin(), hay.end(), reinterpret_cast<const std::byte*>(needle.data()),
                   reinterpret_cast<const std::byte*>(needle.data()) + needle.size()) != hay.end();
    };
    std::vector<std::byte> facet;
    tr::wire::emit_name(facet, "deliver_written");
    append(facet, b_value({0x00}));
    const auto hs = g.read(path_t("/r/h:schema"));
    const auto cs = g.read(path_t("/r/c:schema"));
    const tr::view::view_t hflat = hs ? (*hs)->flatten() : tr::view::view_t{};
    const tr::view::view_t cflat = cs ? (*cs)->flatten() : tr::view::view_t{};
    check(hs && has(hflat.bytes(),
                    std::string_view(reinterpret_cast<const char*>(facet.data()), facet.size())),
          ":schema of the suppressing handler carries NAME \"deliver_written\" VALUE u8 0");
    check(cs && !has(cflat.bytes(), "deliver_written"),
          "... and a default handler's :schema does not — absent means delivers");
    check(!g.write(path_t("/r/h:schema"), make_value(b_value({0x01}))).has_value(),
          "... and it is read-only: :schema has no write door");
}

/**
 * @brief RFC-0008 Amendment 3 clause 4: a FWD{WRITE} arriving at a suppressing handler as its
 *        terminus is a peer write — acknowledged, applied, and delivered to nobody.
 */
void test_handler_deliver_written_fwd_terminus() {
    std::printf("RFC-0008 Am.3 — FWD{WRITE} at a suppressing handler terminus:\n");
    graph_t g;
    op_resolver_t resolver(g);
    auto writes = std::make_shared<int>(0);
    tr::graph::handlers_t h;
    auto h_on_write = [writes](const tr::graph::value_t&,
                               const tr::graph::write_ctx_t&) -> tr::graph::result_t<void> {
        ++*writes;
        return {};
    };
    h.on_write = tr::graph::thunk(h_on_write);
    h.deliver_written = false;
    (void)g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    (void)g.register_vertex(path_t("/dev/out"), role_t::HANDLER, h);
    auto at_out = std::make_shared<int>(0);
    auto at_dev = std::make_shared<int>(0);
    auto on_out = [at_out](const tr::graph::value_t&) { ++*at_out; };
    auto on_dev = [at_dev](const tr::graph::value_t&) { ++*at_dev; };
    check(g.subscribe(path_t("/dev/out"), on_out).has_value(), "subscribe at the terminus");
    check(g.subscribe(path_t("/dev"), on_dev).has_value(), "subscribe at its ancestor");

    const auto fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"dev", "out"}), b_path({"reply-ep"}), {}, b_value({0x2A}));
    const auto reply = resolve_bytes(resolver, fwd, "peer-a");
    check(reply.has_value(), "resolve WRITE produced a reply");
    const auto dr = reply ? decode_reply(*reply) : decoded_reply_t{};
    check(dr.tlv.children.size() == 4 &&
              value_u8(dr.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "the writer gets its acknowledgement exactly as before (kind=RESULT)");
    check(*writes == 1, "on_write ran at the terminus");
    check(*at_out == 0 && *at_dev == 0,
          "and nothing was delivered: not to the terminus's subscriber, not to its ancestor's");
}

void test_subscribers_field() {
    std::printf(":subscribers[] — WRITE a SUBSCRIBER, then READ the array (rope of slot views):\n");
    graph_t g;
    op_resolver_t resolver(g);
    tr::testing::carry_test_links(resolver);  // a remote subscribe needs its link's pairs (#1941)
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);

    // FIELD :subscribers[] (append): NAME "subscribers", VALUE u8 index_mode=ELEMENT.
    std::vector<std::byte> field_append;
    {
        std::vector<std::byte> body = b_name("subscribers");
        append(body, b_value({0x01}));  // index_mode=ELEMENT, no index => "[]"
        tr::wire::emit_tlv(field_append, type_t::FIELD, opt_t{.pl = true}, body);
    }
    // Two subscribes (distinct targets) to assert slot order.
    for (const char* tgt : {"sub-a", "sub-b"}) {
        const auto wfwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                                field_append, b_subscriber({tgt}));
        auto wr = resolve_bytes(resolver, wfwd);
        const auto dwr = decode_reply(*wr);
        const tlv_t& r = dwr.tlv;
        check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              std::string("subscribe ") + tgt + " => RESULT");
    }

    // Reference handles on the stored slot segments (slot order).
    const auto refsubs = tr::testing::read_subscribers(g, v);
    check(refsubs.has_value() && refsubs->size() == 2, "two populated subscriber slots");

    const auto rfwd =
        b_fwd(fwd_op_t::READ, b_path({"sensor", "temp"}), b_path({"reply-ep"}), field_append);
    auto reply = resolve_bytes(resolver, rfwd);
    check(reply.has_value(), "resolve READ :subscribers[] produced a reply");

    // Rope: [head (incl. POINT wrapper header)] + [slot0 view] + [slot1 view].
    const auto& links = reply->links();
    check(links.size() == 3, "reply rope = head + N=2 roped slot links");
    check(links[1].owner.get() == (*refsubs)[0].owner.get() &&
              links[2].owner.get() == (*refsubs)[1].owner.get(),
          "slot links SHARE the stored SUBSCRIBER segments in slot order (zero-copy)");

    const auto dr = decode_reply(*reply);
    const tlv_t& r = dr.tlv;
    check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          ":subscribers[] read kind == RESULT");
    const tlv_t& wrapper = r.children[4];
    check(wrapper.type == type_t::POINT && wrapper.opt.pl && wrapper.children.size() == 2,
          "payload is a PL=1 wrapper with 2 SUBSCRIBER children");
    check(wrapper.children[0].type == type_t::SUBSCRIBER &&
              wrapper.children[1].type == type_t::SUBSCRIBER,
          "wrapper children are SUBSCRIBER TLVs");
    check(tr::wire::equal(wrapper.children[0], *tr::wire::decode(b_subscriber({"sub-a"}))) &&
              tr::wire::equal(wrapper.children[1], *tr::wire::decode(b_subscriber({"sub-b"}))),
          "slot order preserved: sub-a then sub-b");
}

void test_write_trailer_sliced() {
    std::printf("WRITE with a CRC trailer -> stored bytes are trailer-LESS (ADR-0041 §4):\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);

    // A VALUE carrying a CRC-32C trailer, as a foreign producer might send it.
    tlv_t val;
    val.type = type_t::VALUE;
    val.opt.cr = true;
    const std::array<std::byte, 2> pb{std::byte{0xBE}, std::byte{0xEF}};
    val.payload = pb;
    const std::vector<std::byte> val_bytes = tr::wire::encode(val);
    check(val_bytes.size() == 4 + 2 + 4, "input VALUE carries a 4-byte CRC trailer");

    const auto fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}), {}, val_bytes);
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "resolve WRITE(trailered VALUE) produced a reply");
    const auto dr = decode_reply(*reply);
    check(value_u8(dr.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "trailered WRITE reply kind == RESULT");

    // Stored-at-rest: header + body only (6 bytes), opt trailer bits cleared,
    // and the stored TLV is self-consistent (decodes with no trailer).
    const auto rd = g.read(v);
    check(rd.has_value() && (*rd)->only().bytes().size() == 6,
          "stored LKV excludes the trailer (6 bytes, not 10)");
    const auto inner = tr::wire::decode((*rd)->only());
    check(inner.has_value() && inner->type == type_t::VALUE && !inner->opt.cr &&
              !inner->trailer.has_value() && inner->payload.size() == 2,
          "stored value decodes trailer-less with the CR bit cleared");
}

void test_non_canonical_dst() {
    std::printf("dst PATH spellings: ONE canonical body, and what key context refuses:\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);
    const std::vector<std::byte> val = b_value({0x2A});
    (void)g.write(*g.find(path->key()), make_value(val));

    // RFC-0018 §4: there is now exactly ONE spelling per address. The pre-RFC case this
    // test held — a `dst` whose NAME children carry `opt.LL = 1`, legal wire but not
    // byte-identical to the vertex key, resolved through `path_lookup_key`'s re-emit
    // fallback — is unrepresentable: a packed record has no option byte to widen, so the
    // span-alias is guaranteed rather than tested. What CAN still vary is the PATH's OWN
    // header, so that is what is exercised here: an LL-widened `PATH` header over the
    // identical packed body must resolve, because the body is the key either way.
    std::vector<std::byte> body;
    (void)tr::wire::emit_path_segment(body, "sensor");
    (void)tr::wire::emit_path_segment(body, "temp");
    std::vector<std::byte> dst;
    tr::wire::emit_header(dst, type_t::PATH, opt_t{.ll = true}, body.size());
    dst.insert(dst.end(), body.begin(), body.end());
    const auto fwd = b_fwd(fwd_op_t::READ, dst, b_path({"reply-ep"}));
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "resolve READ with an LL-widened dst PATH header produced a reply");
    const auto dr = decode_reply(*reply);
    check(value_u8(dr.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "the packed body is the key whatever the PATH header's own width (kind == RESULT)");
    check(dr.tlv.children.size() == 5 && value_u8(dr.tlv.children[4]) == 0x2A,
          "reply payload is the stored value (0x2A)");

    // The RFC-0018 §5.4 escape is admissible in a frame path and REFUSED in key context, so
    // a TERMINUS dst carrying one answers `tr::path::invalid` — never a resolved vertex.
    std::vector<std::byte> escaped;
    (void)tr::wire::emit_path_segment(escaped, "sensor");
    (void)tr::wire::emit_path_segment(escaped, "temp");
    escaped.push_back(std::byte{0});                                             // len == 0
    escaped.push_back(static_cast<std::byte>(tr::wire::kPackedEscapeKindPair));  // kind
    escaped.push_back(std::byte{4});                                             // payload len
    for (int i = 0; i < 4; ++i) escaped.push_back(std::byte{0});
    std::vector<std::byte> esc_dst;
    tr::wire::emit_tlv(esc_dst, type_t::PATH, opt_t{}, escaped);
    const auto esc_fwd = b_fwd(fwd_op_t::READ, esc_dst, b_path({"reply-ep"}));
    auto esc_reply = resolve_bytes(resolver, esc_fwd);
    check(esc_reply.has_value(), "a dst carrying the escape still gets an ANSWER");
    const auto esc_dr = decode_reply(*esc_reply);
    check(value_u8(esc_dr.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR) &&
              status_error_code(esc_dr.tlv.children[4]) == 0x0021,
          "the len==0 escape in KEY context answers tr::path::invalid (RFC-0018 §5.4)");
}

/** @brief A block source that counts what it is asked for. */
struct draw_counting_source_t final : tr::mem::block_source_t {
    draw_counting_source_t() noexcept : block_source_t("op-resolve-test") {}
    void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        ++draws;
        return ::operator new(bytes, std::align_val_t{align}, std::nothrow);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    int draws = 0;
};

/**
 * @brief #3563 — the copy-or-share rule applies only where the value is retained. A 64 B value
 *        received in a 1 473 B UDP receive block (`max_frame` + 1), written to a
 *        `retention_t::NONE` vertex:
 *        - released after the write: a subscriber that keeps nothing is handed the receive
 *          block's own bytes, the graph's value source sees 0 draws, and the block is free
 *          (only the frame's own reference left) when the write returns;
 *        - kept: a subscriber that keeps the value (`value_ref_t::keep`) holds one right-sized
 *          inline copy (1 draw), never the receive block, which is again free on return.
 */
void test_non_retaining_write_is_zero_copy() {
    std::printf("a non-retaining WRITE target: released 0 draws, kept one right-sized copy:\n");
    const std::vector<std::byte> tlv = b_value(std::vector<std::byte>(64, std::byte{0x5A}));
    const auto fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"sensor", "relay"}), b_path({"reply-ep"}), {}, tlv);
    constexpr std::size_t kUdpBlock = 1473;
    for (const bool keeps : {false, true}) {
        draw_counting_source_t src;
        graph_t g(src);
        op_resolver_t resolver(g);
        (void)g.register_vertex(path_t("/sensor/relay"), role_t::STORED_VALUE, {},
                                {.retention = tr::graph::retention_t::NONE});
        const std::byte* seen = nullptr;
        std::size_t seen_len = 0;
        tr::graph::value_ref_t kept;
        auto cb = [&](const tr::graph::value_t& val) {
            seen = val.links()[0].bytes().data();
            seen_len = val.total_length();
            if (keeps) kept = tr::graph::value_ref_t::keep(val);
        };
        check(g.subscribe(path_t("/sensor/relay"), cb).has_value(), "the observer subscribes");
        tr::view::view_t udp{tr::view::heap_alloc(kUdpBlock), 0, fwd.size()};
        std::memcpy(udp.owner->bytes.data(), fwd.data(), fwd.size());
        const auto arena = tr::wire::decode_into(udp.bytes(), tr::mem::heap_source());
        const int before = src.draws;
        check(arena.has_value() && resolver.resolve(*arena, {}, &udp).has_value(),
              "the WRITE replied");
        const std::byte* const lo = udp.owner->bytes.data();
        check(seen_len == tlv.size() && seen >= lo && seen < lo + kUdpBlock,
              "0 copies on delivery: the subscriber is handed the receive block's own bytes");
        check(udp.owner.use_count() == 1, "the receive block is free when the write returns");
        if (!keeps) {
            check(src.draws == before, "released: 0 draws from the graph's value source");
        } else {
            check(src.draws - before == 1 && kept && kept->is_inline() &&
                      kept->block_bytes() == tr::graph::value_t::inline_bytes_for(tlv.size()) &&
                      std::memcmp(kept->only().bytes().data(), tlv.data(), tlv.size()) == 0,
                  "kept: 1 draw, one right-sized inline copy, not the receive block");
        }
    }
}

/**
 * @brief RFC-0022 Amendment 3, conformance vector `store/share-hint`: a `COPY` vertex stores a
 *        copy, a `SHARE` vertex stores a reference to its receive block, and a default vertex
 *        takes the class test on every build (shared on a class fit, copied otherwise, #3563).
 *        A trailered payload and a borrowed frame are copied
 *        whatever the hint; a copy lands INLINE in the value's own block (RFC-0028 §5.1).
 */
void test_share_hint_store() {
    std::printf("share_hint — shared vs copied WRITE store (RFC-0022 Amendment 3):\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/blob");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);

    // A 32-byte payload => a 36-byte trailer-less VALUE TLV on the wire.
    std::vector<std::byte> big(32);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::byte>(i);
    const std::vector<std::byte> big_tlv = b_value(big);
    const auto fwd_big =
        b_fwd(fwd_op_t::WRITE, b_path({"sensor", "blob"}), b_path({"reply-ep"}), {}, big_tlv);
    // Resolve @p f as an owning (or, null, borrowed) delivery and say whether the stored value
    // is the frame's own segment.
    const auto store = [&](const std::vector<std::byte>& wire, const tr::view::view_t* f) {
        const auto arena =
            tr::wire::decode_into(f != nullptr ? f->bytes() : wire, tr::mem::heap_source());
        check(resolver.resolve(*arena, {}, f).has_value(), "the WRITE replied");
        return g.read(v);
    };
    const auto holds = [](const auto& rd, std::span<const std::byte> tlv) {
        return rd.has_value() && (*rd)->only().bytes().size() == tlv.size() &&
               std::memcmp((*rd)->only().bytes().data(), tlv.data(), tlv.size()) == 0;
    };
    const auto copied_inline = [](const auto& rd, std::size_t tlv) {
        return rd.has_value() && (*rd)->is_inline() &&
               (*rd)->block_bytes() == tr::graph::value_t::inline_bytes_for(tlv);
    };

    // The frame as an OWNING view in a block of its exact size (what frame ingress draws).
    tr::view::view_t frame = make_value(fwd_big);
    // The same frame at the front of a 16 KiB block: a copy would draw a far smaller class.
    tr::view::view_t loose{tr::view::heap_alloc(16384), 0, fwd_big.size()};
    std::memcpy(loose.owner->bytes.data(), fwd_big.data(), fwd_big.size());

    check(g.share_hint(v) == share_hint_t::DEFAULT, "an undeclared vertex answers DEFAULT");
    {
        const auto rd = store(fwd_big, &frame);
        check(rd.has_value() && (*rd)->only().owner.get() == frame.owner.get(),
              "DEFAULT, exact block => shared on every trait (pointer identity)");
        check(holds(rd, big_tlv), "the shared subview covers exactly the payload TLV");
    }
    {
        const auto rd = store(fwd_big, &loose);
        check(rd.has_value() && (*rd)->only().owner.get() != loose.owner.get(),
              "DEFAULT, oversized block => copied on every build (#3563)");
        check(copied_inline(rd, big_tlv.size()), "... the copy is one inline block");
        check(holds(rd, big_tlv), "... holding the payload TLV bytes");
    }

    // The owner-side declaration is the only door: RFC-0022 §3.B withdrew the
    // `:settings.store_ref_min_bytes` write surface, so a peer's write of it refuses.
    check(!g.write(path_t("/sensor/blob:settings.store_ref_min_bytes"),
                   make_value(b_value({0x08, 0x00, 0x00, 0x00})))
               .has_value(),
          "the removed `:settings.store_ref_min_bytes` write surface refuses");

    (void)g.set_policy(v, {.share_hint = share_hint_t::SHARE});
    check(g.share_hint(v) == share_hint_t::SHARE, "the declaration takes SHARE");
    {
        const auto rd = store(fwd_big, &loose);
        check(rd.has_value() && (*rd)->only().owner.get() == loose.owner.get(),
              "SHARE, oversized block => shared on every trait");
    }
    // Release the frames: the store's refcount keeps the bytes alive.
    loose = tr::view::view_t{};
    check(holds(g.read(v), big_tlv), "the shared store survives the frame's release");

    // A CRC-trailered payload copies whatever the hint: a shared frame's opt byte cannot be
    // patched.
    {
        tlv_t val;
        val.type = type_t::VALUE;
        val.opt.cr = true;
        std::vector<std::byte> pb(32);
        val.payload = pb;
        const std::vector<std::byte> val_bytes = tr::wire::encode(val);
        const auto fwd_crc =
            b_fwd(fwd_op_t::WRITE, b_path({"sensor", "blob"}), b_path({"reply-ep"}), {}, val_bytes);
        tr::view::view_t crc_frame = make_value(fwd_crc);
        const auto rd = store(fwd_crc, &crc_frame);
        check(rd.has_value() && (*rd)->only().owner.get() != crc_frame.owner.get(),
              "SHARE, trailered payload => copied (no reference)");
        const auto inner = tr::wire::decode((*rd)->only());
        check(inner.has_value() && !inner->opt.cr && !inner->trailer.has_value(),
              "trailered fallback stays trailer-sliced at rest (ADR-0041 §4)");
    }
    // A span-delivered (borrowed) frame has no owning segment: nothing to share.
    check(copied_inline(store(fwd_big, nullptr), big_tlv.size()),
          "SHARE, borrowed frame => copied inline");

    (void)g.set_policy(v, {.share_hint = share_hint_t::COPY});
    check(g.share_hint(v) == share_hint_t::COPY, "the declaration takes COPY");
    {
        const auto rd = store(fwd_big, &frame);
        check(rd.has_value() && (*rd)->only().owner.get() != frame.owner.get(),
              "COPY, exact block => copied on every trait");
        check(copied_inline(rd, big_tlv.size()) && holds(rd, big_tlv),
              "... into one inline block holding the payload TLV");
    }
    (void)g.set_policy(v, {.share_hint = share_hint_t::DEFAULT});
    check(g.share_hint(v) == share_hint_t::DEFAULT, "naming the default resets the hint");
}

/**
 * @brief TSan case: concurrent writers replace the LKV while a REFERENCED frame is pinned by a
 *        reader's clone — the frame segment's refcount drop races across threads and the pinned
 *        bytes must stay intact.
 */
void test_store_ref_concurrent() {
    std::printf("referenced store under concurrent writes (TSan — pinned frame stays valid):\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/blob");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);
    (void)g.set_policy(v, {.share_hint = share_hint_t::SHARE});

    std::vector<std::byte> big(64);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::byte>(0xA0 + i);
    const std::vector<std::byte> big_tlv = b_value(big);
    const auto fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"sensor", "blob"}), b_path({"reply-ep"}), {}, big_tlv);
    tr::view::view_t frame = make_value(fwd);
    const auto arena = tr::wire::decode_into(frame.bytes(), tr::mem::heap_source());
    auto reply = resolver.resolve(*arena, {}, &frame);
    check(reply.has_value(), "referenced WRITE produced a reply");

    // Pin the referenced store via a reader clone, then drop the frame view.
    const auto pinned = g.read(v);
    check(pinned.has_value() && (*pinned)->only().owner.get() == frame.owner.get(),
          "reader clone pins the frame segment");
    frame = tr::view::view_t{};

    // Concurrent writers churn the LKV (each replacement drops a segment ref) while
    // readers clone whatever is current. The pinned view must stay byte-stable.
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&g, v, t] {
            for (int i = 0; i < 200; ++i) {
                std::vector<std::byte> p(16, static_cast<std::byte>(t * 16 + (i & 0xF)));
                (void)g.write(v, make_value(b_value(p)));
                const auto r = g.read(v);
                (void)r;
            }
        });
    }
    for (auto& w : workers) w.join();

    check((*pinned)->only().bytes().size() == big_tlv.size() &&
              std::memcmp((*pinned)->only().bytes().data(), big_tlv.data(), big_tlv.size()) == 0,
          "pinned referenced view is byte-stable across 800 concurrent writes");
    const auto rd = g.read(v);
    check(rd.has_value(), "vertex still reads cleanly after the churn");
}

void test_wildcard_and_not_local() {
    std::printf("[*] on a data target -> INVALID_PATH; dst not local -> NOT_FOUND:\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);

    // The fwd-wildcard-reject conformance vector: a valid FWD whose FIELD carries a
    // [*] (index_mode=WILDCARD) on a non-subscriber path => must reject INVALID_PATH.
    const auto wild = vector_bytes("fwd/fwd-wildcard-reject");
    const auto wdec = tr::wire::decode(wild);
    check(wdec.has_value(), "fwd-wildcard-reject vector decodes (codec round-trip-safe)");
    check(tr::wire::encode(*wdec) == wild, "vector re-encodes byte-exactly (3-core machine green)");
    auto wreply = resolve_bytes(resolver, wild);
    check(wreply.has_value(), "wildcard resolve produced a reply (not a hard error)");
    const auto dwild = decode_reply(*wreply);
    const tlv_t& wr = dwild.tlv;
    check(value_u8(wr.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "[*] on a data target => kind=ERROR");
    check(status_error_code(wr.children[4]) == 0x0021 /*tr::path::invalid*/,
          "ERROR payload == STATUS{ ERROR{ VALUE u16=0x0021 tr::path::invalid } }");

    // dst not local: an unregistered path => NOT_FOUND.
    const auto nfwd = b_fwd(fwd_op_t::READ, b_path({"nope", "missing"}), b_path({"reply-ep"}));
    auto nreply = resolve_bytes(resolver, nfwd);
    const auto dnr = decode_reply(*nreply);
    const tlv_t& nr = dnr.tlv;
    check(value_u8(nr.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "non-local dst => kind=ERROR");
    check(status_error_code(nr.children[4]) == 0x0020 /*tr::path::not_found*/,
          "ERROR payload == STATUS{ ERROR{ VALUE u16=0x0020 tr::path::not_found } }");
}

/**
 * @brief #904: an opcode outside the defined 0–3 answers an ADDRESSED error, never silence.
 *
 * `kFwdOpcodeMask` admits 0–63 and RFC-0004 §B defines four values, so 60 opcodes reached
 * `apply_op`'s caseless switch and left by value — which the router turns into a DROP. Every
 * other "your frame says something illegal" verdict (bad selector, malformed path, unknown
 * vertex) got an addressed ERROR; only this one got nothing, and nothing is the single answer
 * an origin cannot act on, being indistinguishable from a dead link.
 *
 * Bits 7–6 are no longer flags at a terminus (#2245): the RFC-0024 mint flag that bit 7 was
 * retired with the flagless chain, so `0x80 | READ` and `0x40 | READ` are undefined opcodes
 * and answer the same addressed ERROR. A forwarder still masks (RFC-0024 §9.3), so a stray bit
 * reaches the terminus that owns the verdict. The CONTROL is a plain defined opcode.
 */
void test_undefined_opcode_answers_addressed_error() {
    std::printf("#904: an undefined FWD opcode -> ERROR(schema::type_mismatch), never a drop:\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);
    (void)g.write(v, make_value(b_value({0x2A, 0x00, 0x00, 0x00})));

    const auto resolve_op = [&](std::uint8_t op_byte) {
        const auto f =
            tr::testing::b_fwd_raw_op(op_byte, b_path({"sensor", "temp"}), b_path({"reply-ep"}));
        return resolve_bytes(resolver, f);
    };

    // 4 is the first undefined opcode; 0x3F is the largest the mask admits. Both are ordinary
    // frames in every other respect — same dst, same src, a registered vertex holding a value —
    // so the only thing under test is the opcode.
    for (const std::uint8_t op_byte :
         {std::uint8_t{4}, std::uint8_t{0x3F}, std::uint8_t{0x80}, std::uint8_t{0x40}}) {
        auto reply = resolve_op(op_byte);
        check(reply.has_value(), "undefined opcode produced a REPLY, not a by-value drop");
        if (!reply) continue;
        const auto d = decode_reply(*reply);
        const tlv_t& r = d.tlv;
        check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
              "undefined opcode => kind=ERROR");
        check(status_error_code(r.children[4]) == 0x0030 /*tr::schema::type_mismatch*/,
              "... and the code is schema::type_mismatch (the format's unknown-code verdict)");
    }

    // The `fwd/fwd-op-*` conformance vectors' own bytes (#2731): opcode 4, and READ with
    // reserved bit 6 or bit 7 set, answer the same addressed ERROR.
    for (const char* name : {"fwd-op-undefined", "fwd-op-reserved-bit6", "fwd-op-reserved-bit7"}) {
        const auto f = vector_bytes(std::string("fwd/") + name);
        auto reply = resolve_bytes(resolver, f);
        check(reply.has_value(), "the fwd-op vector produced a REPLY");
        if (!reply) continue;
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR) &&
                  status_error_code(d.tlv.children[4]) == 0x0030 /*tr::schema::type_mismatch*/,
              "... ERROR{schema::type_mismatch}, as the vector says");
    }

    // CONTROL — a plain defined opcode is untouched.
    {
        auto reply = resolve_op(static_cast<std::uint8_t>(fwd_op_t::READ));
        check(reply.has_value(), "control: plain READ resolves");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "control: a defined opcode still answers RESULT");
    }
}

/**
 * @brief #929: a `TRANSPORT_DOWN` status leaves this seam as `tr::transport::down` (0x0060).
 *
 * `error_code(status_t)` is the L4→wire cast, and the two enums either side of it are separate
 * registries, so the map is hand-written. `-Werror=switch` proves an arm EXISTS for every
 * status; only a wire read proves the arm is the RIGHT one. Before #929 no `status_t` member
 * could reach `err_t::TRANSPORT_DOWN` at all — the transport factories spent `NOT_FOUND` on a
 * link that did not come up, which goes out as `tr::path::not_found` (0x0020), PERMANENT.
 *
 * A HANDLER vertex whose `on_read` refuses is the shortest path from an arbitrary status to
 * the ERROR reply's bytes: the seam's error propagates verbatim (`graph.cpp`'s HANDLER arm),
 * so this asserts the mapping, not the transport.
 */
void test_transport_down_reaches_the_wire() {
    std::printf("#929: status_t::TRANSPORT_DOWN goes out as tr::transport::down (0x0060):\n");
    graph_t g;
    op_resolver_t resolver(g);

    tr::graph::handlers_t down;
    auto down_on_read = []() -> tr::graph::result_t<tr::graph::value_ref_t> {
        return std::unexpected(status_t::TRANSPORT_DOWN);
    };
    down.on_read = tr::graph::thunk(down_on_read);
    (void)g.register_vertex(*path_t::parse("/net/link"), role_t::HANDLER, std::move(down));

    const auto fwd = b_fwd(fwd_op_t::READ, b_path({"net", "link"}), b_path({"reply-ep"}));
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "a refusing HANDLER still produces an addressed reply");
    const auto dec = decode_reply(*reply);
    const tlv_t& r = dec.tlv;
    check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "a TRANSPORT_DOWN status => kind=ERROR");
    check(status_error_code(r.children[4]) == 0x0060 /*tr::transport::down*/,
          "ERROR payload == STATUS{ ERROR{ VALUE u16=0x0060 tr::transport::down } }");
    check(status_error_code(r.children[4]) != 0x0020 /*tr::path::not_found*/,
          "it is NOT tr::path::not_found — the code whose disposition says stop retrying");
}

/** @brief A remote fieldless `WRITE` of `0x5A` to @p path, answered by @p resolver. */
[[nodiscard]] auto remote_write(op_resolver_t& resolver,
                                std::initializer_list<std::string_view> path) {
    const auto fwd =
        b_fwd(fwd_op_t::WRITE, b_path(path), b_path({"reply-ep"}), {}, b_value({0x5A}));
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "a WRITE to a missing path is ANSWERED (addressed reply)");
    return decode_reply(*reply);
}

/** @brief Whether @p dec is an addressed `ERROR` reply carrying `tr::path::not_found`. */
[[nodiscard]] bool is_not_found(const auto& dec) {
    return value_u8(dec.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR) &&
           status_error_code(dec.tlv.children[4]) == 0x0020 /*tr::path::not_found*/;
}

void test_write_to_a_missing_vertex_is_refused() {
    std::printf(
        "RFC-0030 §7.1 (#1945): a data WRITE to a missing vertex is NOT_FOUND and creates "
        "nothing, remote and local alike:\n");
    graph_t g;
    op_resolver_t resolver(g);
    (void)g.register_vertex(path_t("/"), role_t::STORED_VALUE);

    check(is_not_found(remote_write(resolver, {"fresh", "leaf"})),
          "remote fieldless WRITE to a missing path => ERROR tr::path::not_found");
    check(!g.find(path_t::parse("/fresh/leaf")->key()).has_value(), "no target vertex was created");
    check(!g.find(path_t::parse("/fresh")->key()).has_value(), "and no intermediate level either");

    // The local arm gives the same answer now: RFC-0005 Amendment 1's asymmetry is withdrawn.
    const auto local = g.write(path_t("/fresh/leaf"), make_value(b_value({0x5A})));
    check(!local.has_value() && local.error() == status_t::NOT_FOUND,
          "the LOCAL write() to the same missing path is NOT_FOUND too");
    check(!g.find(path_t::parse("/fresh")->key()).has_value(),
          "and the local write created no intermediate level either");

    // A remote FIELD write to a nonexistent path answers the same way, and always did —
    // there is no vertex whose control surface it could address.
    std::vector<std::byte> field_body;
    tr::wire::emit_name(field_body, "settings");
    tr::wire::emit_name(field_body, "priority");
    std::vector<std::byte> field_sel;
    tr::wire::emit_tlv(field_sel, type_t::FIELD, opt_t{.pl = true}, field_body);
    const auto ffwd = b_fwd(fwd_op_t::WRITE, b_path({"other", "leaf"}), b_path({"reply-ep"}),
                            field_sel, b_value({1}));
    auto freply = resolve_bytes(resolver, ffwd);
    check(is_not_found(decode_reply(*freply)),
          "field write keeps tr::path::not_found (no vertex to control)");
    check(!g.find(path_t::parse("/other/leaf")->key()).has_value(), "field write created nothing");
}

/** @brief What the test's creation hook saw, and whether it should refuse. */
struct creation_seen_t {
    graph_t* g = nullptr;    /**< @brief The graph the hook registers into. */
    int calls = 0;           /**< @brief How many times the hook ran. */
    std::size_t payload = 0; /**< @brief The last payload's length in bytes. */
    bool refuse = false;     /**< @brief Refuse instead of creating. */
};

/** @brief The app's creation logic: register the missing child as a stored value. */
tr::graph::result_t<void> create_stored(void* ctx, tr::graph::vertex_handle_t /*parent*/,
                                        std::span<const std::byte> child_key,
                                        std::string_view /*subject*/,
                                        const tr::view::rope_t& payload) {
    auto& seen = *static_cast<creation_seen_t*>(ctx);
    ++seen.calls;
    seen.payload = payload.total_length();
    if (seen.refuse) return std::unexpected(status_t::NOT_FOUND);
    const auto made = seen.g->register_vertex_key(
        std::vector<std::byte>(child_key.begin(), child_key.end()), role_t::STORED_VALUE);
    if (!made) return std::unexpected(made.error());
    return {};
}

void test_write_creates_through_the_parent_hook() {
    std::printf("RFC-0030 §7.2 (#1945): a parent's creation hook opts a missing child in:\n");
    if constexpr (!tr::graph::kCreationHooks) {
        std::printf("  (skipped: this build binds kCreationHooks = false)\n");
    } else {
        graph_t g;
        op_resolver_t resolver(g);
        const auto dev = g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
        creation_seen_t seen{.g = &g};
        check(g.set_creation_hook(dev, {&create_stored, &seen}).has_value(),
              "the app installs a creation hook on /dev");

        const auto remote = remote_write(resolver, {"dev", "ota"});
        check(value_u8(remote.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "a remote WRITE to the missing /dev/ota now succeeds");
        check(seen.calls == 1 && seen.payload > 0, "the hook ran once and saw the payload");
        const auto stored = g.read(path_t("/dev/ota"));
        check(stored.has_value(), "the vertex the hook created serves the written value");

        check(g.write(path_t("/dev/local"), make_value(b_value({0x5A}))).has_value(),
              "a LOCAL write to the missing /dev/local creates through the same hook");
        check(seen.calls == 2 && g.read(path_t("/dev/local")).has_value(),
              "the hook ran again, and the value landed");

        // A miss below a vertex with no hook is still refused: the root carries none.
        check(is_not_found(remote_write(resolver, {"elsewhere"})),
              "a write beside /dev, where no hook opted in, is still NOT_FOUND");

        // The hook's refusal is the writer's NOT_FOUND, and nothing is left behind.
        seen.refuse = true;
        check(is_not_found(remote_write(resolver, {"dev", "nope"})),
              "a refusing hook answers the remote writer NOT_FOUND");
        const auto refused_local = g.write(path_t("/dev/nope"), make_value(b_value({1})));
        check(!refused_local.has_value() && refused_local.error() == status_t::NOT_FOUND,
              "and the local writer NOT_FOUND");
        check(!g.find(path_t::parse("/dev/nope")->key()).has_value(), "nothing was created");
    }
}

/** @brief A block source that counts what it serves, so a test can assert "drew nothing". */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : tr::mem::block_source_t("counting") {}
    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        ++draws;
        return ::operator new(bytes, std::align_val_t{align}, std::nothrow);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        ::operator delete(p, bytes, std::align_val_t{align});
    }
    std::size_t draws = 0; /**< @brief Blocks served since construction. */
};

/**
 * @brief Review of #1999: the parent's CREATE gate runs BEFORE the payload is held. A remote
 *        writer the ACL denies gets PERMISSION_DENIED, the hook never runs, and the graph's
 *        source serves nothing (the span-tier frame would otherwise be copied to show it).
 */
void test_denied_creator_draws_nothing() {
    std::printf("RFC-0030 §7.2 (#1945): a writer denied CREATE draws nothing:\n");
    if (!tr::graph::kCreationHooks) {
        std::printf("  (skipped: this build binds kCreationHooks = false)\n");
        return;
    }
    counting_source_t src;
    graph_t g{src};
    op_resolver_t resolver(g);
    tr::testing::carry_test_links(resolver);  // a remote subscribe needs its link's pairs (#1941)
    const auto dev = g.register_vertex(path_t("/dev"), role_t::STORED_VALUE);
    creation_seen_t seen{.g = &g};
    check(g.set_creation_hook(dev, {&create_stored, &seen}).has_value(), "hook on /dev");
    // Enforcement on for a NAMED caller; /dev grants READ (inherited) but not WRITE, the right
    // a creation needs (RFC-0036).
    g.set_hook(&tr::graph::graph_hooks_t::subject_lookup,
               {[](void*, std::string_view, tr::mem::bytes_t& out,
                   std::uint64_t&) -> std::expected<void, tr::wire::err_t> {
                    return tr::testing::subject_into(out, "u");
                },
                nullptr});
    std::vector<std::byte> everyone;
    for (const char c : std::string_view("EVERYONE@")) everyone.push_back(std::byte(c));
    const std::vector<tr::graph::ace_t> aces{
        {.flags = tr::graph::kAceInherit,
         .subject = everyone,
         .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::READ)}};
    check(g.write(path_t("/dev:acl"), make_value(tr::graph::encode_acl(aces))).has_value(),
          "/dev grants READ, not WRITE");

    const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"dev", "ota"}), b_path({"reply-ep"}), {},
                           b_value({0x5A, 0x5A, 0x5A, 0x5A}));
    // The first gate after an `:acl` write builds /dev's cached ACE merge, and that table is
    // drawn from the graph's source (#2287). Build it here, so the count below is the denied
    // write's own.
    (void)resolve_bytes(resolver, fwd, "peer");
    const std::size_t before = src.draws;
    auto reply = resolve_bytes(resolver, fwd, "peer");
    const std::size_t drawn = src.draws - before;
    check(reply.has_value(), "the denied WRITE is answered");
    const auto dec = decode_reply(*reply);
    check(value_u8(dec.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR) &&
              status_error_code(dec.tlv.children[4]) == 0x0050 /*tr::access::denied*/,
          "the remote writer gets PERMISSION_DENIED, not BACKPRESSURE or NOT_FOUND");
    check(seen.calls == 0, "the hook never ran");
    check(drawn == 0, "the graph's source served nothing for the denied write");
    check(!g.find(path_t::parse("/dev/ota")->key()).has_value(), "nothing was created");

    // §7.1: only a fieldless data write may create. A READ and a `:field` write to a missing
    // child of the same hooked parent are a plain miss, NOT_FOUND, from the same denied subject:
    // neither the hook nor the creation WRITE gate is consulted (a consulted gate would deny).
    std::vector<std::byte> field_append;
    {
        std::vector<std::byte> body = b_name("subscribers");
        append(body, b_value({0x01}));  // index_mode=ELEMENT, no index => "[]"
        tr::wire::emit_tlv(field_append, type_t::FIELD, opt_t{.pl = true}, body);
    }
    const std::vector<std::byte> read_fwd =
        b_fwd(fwd_op_t::READ, b_path({"dev", "gone"}), b_path({"reply-ep"}));
    const std::vector<std::byte> field_fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"dev", "gone"}), b_path({"reply-ep"}), field_append,
              b_subscriber({"sub-a"}));
    for (const auto* f : {&read_fwd, &field_fwd}) {
        auto r = resolve_bytes(resolver, *f, "peer");
        check(r.has_value(), "the non-creating request is answered");
        const auto d = decode_reply(*r);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR) &&
                  status_error_code(d.tlv.children[4]) == 0x0020 /*tr::path::not_found*/,
              "a non-creating remote request to a missing child is NOT_FOUND, not denied");
    }
    const auto local =
        g.write(path_t("/dev/gone:settings.store_ref_min_bytes"), make_value({0x07}));
    check(!local.has_value() && local.error() == status_t::NOT_FOUND,
          "a local :field write to a missing child is NOT_FOUND");
    check(seen.calls == 0, "no non-creating request reached the hook");
    check(!g.find(path_t::parse("/dev/gone")->key()).has_value(), "nothing was created");
}

}  // namespace

void test_out_of_range_index_mode() {
    std::printf(
        "FIELD index_mode byte outside {0,1,2} -> INVALID_PATH (no silent index drop, #437):\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    (void)g.register_vertex(*path, role_t::STORED_VALUE);

    // A FIELD selector: NAME "app-x", VALUE index=5 (u32), VALUE index_mode=3 (u8). Mode 3 is
    // outside {SCALAR=0, ELEMENT=1, WILDCARD=2}; before #437 the selector_to_field switch had no
    // default, so it fell through and silently DROPPED the decoded index (resolving as a plain
    // non-indexed scalar) rather than rejecting the malformed selector.
    std::vector<std::byte> fbody;
    for (const auto& part : {b_name("app-x"), b_value({5, 0, 0, 0}), b_value({3})})
        fbody.insert(fbody.end(), part.begin(), part.end());
    std::vector<std::byte> field;
    tr::wire::emit_tlv(field, type_t::FIELD, opt_t{.pl = true}, fbody);

    const auto fwd = b_fwd(fwd_op_t::READ, b_path({"sensor", "temp"}), b_path({"reply-ep"}), field);
    auto reply = resolve_bytes(resolver, fwd);
    check(reply.has_value(), "malformed-mode resolve produced a reply (soft error, not a crash)");
    const auto dr = decode_reply(*reply);
    const tlv_t& r = dr.tlv;
    check(value_u8(r.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
          "index_mode=3 => kind=ERROR");
    check(status_error_code(r.children[4]) == 0x0021 /*tr::path::invalid*/,
          "ERROR payload == INVALID_PATH (0x0021) — the index is rejected, not dropped");
}

// ---------------------------------------------------------------------------
// The external subscription observer (graph_hooks_t::subscription_observer).
// ---------------------------------------------------------------------------

/** @brief `/a/b` spelled back from a canonical key, so an event is asserted on readable text. */
std::string spell(tr::wire::key_view_t key) {
    std::string out;
    const std::span<const std::byte> b = key.bytes();
    std::size_t i = 0;
    while (i < b.size()) {
        // Packed records (RFC-0018): `[u8 len][bytes]`, and a `len == 0` escape is not a
        // key record at all — spelling stops there, as `key_view_t` does.
        const std::size_t len = static_cast<std::uint8_t>(b[i]);
        if (len == 0 || i + 1 + len > b.size()) break;
        out.push_back('/');
        out.append(reinterpret_cast<const char*>(b.data()) + i + 1, len);
        i += 1 + len;
    }
    return out;
}

/** @brief One observed event, flattened to owned strings (the event's views are call-scoped). */
struct seen_event_t {
    tr::graph::sub_event_t::kind_t kind;
    std::string producer;
    std::string target;
    std::string link;
    std::size_t slot;
    std::string session;
};

/** @brief `ADDED /sensor/temp -> /ui/panel via link-a [0]` — the whole event in one line. */
std::string render(const seen_event_t& e) {
    std::string out = e.kind == tr::graph::sub_event_t::kind_t::ADDED ? "ADDED " : "REMOVED ";
    out += e.producer;
    out += " -> ";
    out += e.target.empty() ? "(none)" : e.target;
    out += " via ";
    out += e.link;
    out += " [" + std::to_string(e.slot) + "]";
    return out;
}

/** @brief FIELD `:subscribers[]` (append) — NAME + index_mode=ELEMENT, no index. */
std::vector<std::byte> b_field_subs_append() {
    std::vector<std::byte> out;
    std::vector<std::byte> body = b_name("subscribers");
    append(body, b_value({0x01}));
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief FIELD `:subscribers[N]` — NAME + index u32 + index_mode=ELEMENT (RFC-0004 §C). */
std::vector<std::byte> b_field_subs_at(std::uint32_t n) {
    std::vector<std::byte> out;
    std::vector<std::byte> body = b_name("subscribers");
    append(body, b_value({static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8),
                          static_cast<std::uint8_t>(n >> 16), static_cast<std::uint8_t>(n >> 24)}));
    append(body, b_value({0x01}));
    tr::wire::emit_tlv(out, type_t::FIELD, opt_t{.pl = true}, body);
    return out;
}

/** @brief The RFC-0009 §D.1 eviction sentinel — an empty STATUS (`09 00 00 00`). */
std::vector<std::byte> b_evict_sentinel() {
    std::vector<std::byte> out;
    tr::wire::emit_tlv(out, type_t::STATUS, opt_t{}, {});
    return out;
}

void test_subscription_observer() {
    std::printf("subscription observer — every door's :subscribers[] mutations (#3447):\n");
    graph_t g;
    op_resolver_t resolver(g);
    tr::testing::carry_test_links(resolver);  // a remote subscribe needs its link's pairs (#1941)
    std::vector<seen_event_t> seen;
    const tr::testing::sub_observer_guard_t observer_guard(
        g, [&seen](const tr::graph::sub_event_t& e) {
            seen.push_back(seen_event_t{e.kind, spell(e.producer), spell(e.target),
                                        std::string(e.link), e.slot, std::string(e.session)});
        });

    tr::graph::vertex_handle_t v =
        g.register_vertex(*path_t::parse("/sensor/temp"), role_t::STORED_VALUE);
    (void)g.register_vertex(*path_t::parse("/ui/panel"), role_t::STORED_VALUE);
    (void)g.register_vertex(*path_t::parse("/ui/other"), role_t::STORED_VALUE);
    (void)g.register_vertex(*path_t::parse("/ui/third"), role_t::STORED_VALUE);

    // --- the local doors report too (#3447, ADR-0076 Amendment 1) ---------------------
    (void)g.subscribe(*path_t::parse("/sensor/temp"), *path_t::parse("/ui/panel"));
    check(seen.size() == 1 && seen.back().kind == tr::graph::sub_event_t::kind_t::ADDED &&
              seen.back().link.empty(),
          "a DIRECT graph_t::subscribe(src, target) fires ADDED, naming no link");
    auto sink = [](const tr::graph::value_t&) {};
    const auto sub = g.subscribe(*path_t::parse("/sensor/temp"), sink);
    check(seen.size() == 2 && seen.back().kind == tr::graph::sub_event_t::kind_t::ADDED,
          "the callback-form subscribe sugar fires ADDED too");
    if (sub)
        check(g.unsubscribe(*sub).has_value() && seen.size() == 3 &&
                  seen.back().kind == tr::graph::sub_event_t::kind_t::REMOVED,
              "the local unsubscribe() fires REMOVED");

    // An op through the RESOLVER with an EMPTY inbound link is the owner's: the same record as
    // slot 0 is a duplicate, which installs nothing and so reports nothing (RFC-0030 §9.7).
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_append(), b_subscriber({"ui", "panel"}));
        (void)resolve_bytes(resolver, fwd);
    }
    const std::size_t local_events = seen.size();

    // --- the external append ------------------------------------------------------------
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_append(), b_subscriber({"ui", "other"}));
        auto reply = resolve_bytes(resolver, fwd, "link-a");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "the external subscribe resolved to RESULT");
    }
    check(seen.size() == local_events + 1, "an external :subscribers[] append fires exactly once");
    const std::string added = seen.empty() ? std::string{} : render(seen.back());
    // The PATH is a place on this node, whoever wrote it (RFC-0021 Amendment 2 rule 1).
    check(added == "ADDED /sensor/temp -> /ui/other via link-a [1]",
          std::string("... ADDED, with producer / target / link / slot (got '") + added + "')");
    check(g.own_subs(v) == 2, "the external append really landed as a second slot");

    // A SUBSCRIBER carrying no PATH at all means its writer: the event names the PATH composed
    // from the arrival link and the request's `src`.
    {
        std::vector<std::byte> bare;
        tr::wire::emit_tlv(bare, type_t::SUBSCRIBER, opt_t{.pl = true}, {});
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_append(), bare);
        (void)resolve_bytes(resolver, fwd, "link-b");
    }
    check(render(seen.back()) == "ADDED /sensor/temp -> /link-b/reply-ep via link-b [2]",
          "a PATH-less SUBSCRIBER reports the target this node composed for it");

    // --- the external CLEAR (RFC-0009 §D.1 eviction sentinel) ---------------------------
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_at(1), b_evict_sentinel());
        auto reply = resolve_bytes(resolver, fwd, "link-a");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "the external :subscribers[1] clear resolved to RESULT");
    }
    check(render(seen.back()) == "REMOVED /sensor/temp -> /ui/other via link-a [1]",
          "the external clear fires REMOVED, naming the DEPARTING edge's target");

    // Clearing an already-empty slot changed nothing and must not be reported.
    const std::size_t before_noop = seen.size();
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_at(1), b_evict_sentinel());
        (void)resolve_bytes(resolver, fwd, "link-a");
    }
    check(seen.size() == before_noop, "re-clearing an empty slot fires nothing");

    // Filling the slot cleared above, by an append, is an ADD and nothing else.
    const std::size_t before_refill = seen.size();
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_append(), b_subscriber({"ui", "other"}));
        (void)resolve_bytes(resolver, fwd, "link-c");
    }
    check(seen.size() == before_refill + 1 &&
              render(seen.back()) == "ADDED /sensor/temp -> /ui/other via link-c [1]",
          "an append that FILLS an empty slot is one ADDED, no REMOVED");

    // --- the external REPLACE (§D.1) is two events, in causal order ---------------------
    // link-c replaces the slot it made (RFC-0036 §3.4).
    const std::size_t before_replace = seen.size();
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_at(1), b_subscriber({"ui", "third"}));
        (void)resolve_bytes(resolver, fwd, "link-c");
    }
    check(seen.size() == before_replace + 2, "a replace of a LIVE slot fires two events");
    check(seen.size() >= 2 &&
              render(seen[seen.size() - 2]) == "REMOVED /sensor/temp -> /ui/other via link-c [1]" &&
              render(seen.back()) == "ADDED /sensor/temp -> /ui/third via link-c [1]",
          "... REMOVED (displaced) then ADDED (incoming), same slot");

    // A replace of a slot another party made (slot 0 is the owner's) takes the same gate as
    // the caller's own (RFC-0036 Amendment 1): with no resolver installed it is admitted, and
    // both events name the caller that made the change, not the party whose edge it was.
    const std::size_t before_foreign = seen.size();
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_at(0), b_subscriber({"ui", "other"}));
        auto reply = resolve_bytes(resolver, fwd, "link-c");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "a third party's replace of the owner's slot 0 is admitted (no resolver)");
    }
    check(seen.size() == before_foreign + 2 &&
              render(seen[seen.size() - 2]) == "REMOVED /sensor/temp -> /ui/panel via link-c [0]" &&
              render(seen.back()) == "ADDED /sensor/temp -> /ui/other via link-c [0]",
          "... and reports REMOVED then ADDED, both attributed to the caller");

    // --- a REFUSED external subscribe reports nothing -----------------------------------
    const std::size_t before_refused = seen.size();
    {
        const auto fwd = b_fwd(fwd_op_t::WRITE, b_path({"sensor", "temp"}), b_path({"reply-ep"}),
                               b_field_subs_at(9999), b_subscriber({"ui", "panel"}));
        auto reply = resolve_bytes(resolver, fwd, "link-c");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
              "a :subscribers[9999] replace is refused (INVALID_PATH)");
    }
    check(seen.size() == before_refused, "a REFUSED external subscribe fires nothing");

    // --- link teardown is documented as SILENT ------------------------------------------
    const std::size_t before_evict = seen.size();
    // `link-b`'s slot is the one whose target routes over a link: the others name vertices of
    // this node, which no departure ends (RFC-0021 Amendment 3 rule 5).
    const std::size_t evicted = g.evict_link_edges("link-b", tr::testing::test_link("link-b"));
    check(evicted > 0 && seen.size() == before_evict,
          "evict_link_edges (link teardown) is SILENT by design — the app's link-down is the "
          "removal signal for the whole link");

    // A build without the session seam charges no session, so no event names one (#3376): not
    // the subscriber's subject, which is what the edge's caller is.
    if constexpr (!tr::graph::kSessionAdmission) {
        const auto any = [&seen](tr::graph::sub_event_t::kind_t k) {
            return std::any_of(seen.begin(), seen.end(),
                               [k](const seen_event_t& e) { return e.kind == k; });
        };
        check(any(tr::graph::sub_event_t::kind_t::ADDED) &&
                  any(tr::graph::sub_event_t::kind_t::REMOVED) &&
                  std::all_of(seen.begin(), seen.end(),
                              [](const seen_event_t& e) { return e.session.empty(); }),
              "without the session seam, a peer's ADDED and REMOVED both name an empty session");
    }
}

/**
 * @brief `subscriber/no-target`: a routed `:subscribers[]` append that names no target means its
 *        writer (RFC-0021 Amendment 2 rule 2, #2016).
 *
 * The vector's targetless `SUBSCRIBER{}` rides a `FWD{WRITE}` in over a link. It is admitted,
 * and the producer's next write reaches the remote sink on that link with the subscribe's `src`
 * as its return route. The ablation writes the same bytes through the local field door, which
 * delivers to a local target and so refuses a record naming none with TYPE_MISMATCH. Without
 * it, the admission would also pass against a door that ignored the record entirely.
 */
void test_routed_append_needs_no_target() {
    std::printf("#2016 subscriber/no-target — a routed append needs no target_path:\n");
    graph_t g;
    op_resolver_t resolver(g);
    tr::testing::carry_test_links(resolver);  // a remote subscribe needs its link's pairs (#1941)
    const tr::graph::vertex_handle_t v =
        g.register_vertex(*path_t::parse("/nt/src"), role_t::STORED_VALUE);
    std::size_t deliveries = 0;
    tr::graph::link_pair_t seen_link{};
    std::vector<std::byte> seen_route;
    const tr::testing::remote_sink_guard_t sink(
        g, [&](const tr::graph::remote_delivery_t& d, const tr::graph::value_t&) {
            ++deliveries;
            seen_link = d.link;
            seen_route.assign(d.return_route.bytes().begin(), d.return_route.bytes().end());
        });
    const auto record = vector_bytes("subscriber/no-target");
    const auto dec = tr::wire::decode(record);
    check(dec.has_value() && dec->type == type_t::SUBSCRIBER && dec->children.empty(),
          "the vector is a SUBSCRIBER with no children: it names no target_path");

    const auto return_route = b_path({"reply-ep"});
    const auto fwd =
        b_fwd(fwd_op_t::WRITE, b_path({"nt", "src"}), return_route, b_field_subs_append(), record);
    const auto reply = resolve_bytes(resolver, fwd, "link-a");
    check(reply.has_value(), "the routed append produced a reply");
    if (!reply) return;
    const auto d = decode_reply(*reply);
    check(d.tlv.children.size() > 3 &&
              value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
          "... RESULT: the targetless record is admitted");
    check(g.own_subs(v) == 1, "... into one slot");

    check(g.write(v, make_value({0x01, 0x00, 0x01, 0x00, 0x42})).has_value(),
          "the producer writes");
    check(deliveries == 1, "... and the write is delivered once, to the remote sink");
    check(seen_link == tr::testing::test_link("link-a"),
          "... over the link the subscribe arrived on");
    check(seen_route == return_route, "... along the subscribe's src: the return route");
    const auto listed = tr::testing::read_subscribers(g, v);
    check(listed && listed->size() == 1 &&
              std::ranges::equal((*listed)[0].bytes(), b_subscriber({"link-a", "reply-ep"})),
          "... and the listing shows the PATH composed from the link and the src");

    // The ablation: the local field door delivers to a local target, and the record names none.
    tr::graph::field_path_t append;
    (void)append.steps.push_back(
        tr::graph::field_step_t{.name = "subscribers", .indexed = true, .append = true});
    const auto local = g.write(v, append, make_value(record));
    check(!local && local.error() == status_t::TYPE_MISMATCH,
          "ablation: the local `:subscribers[]` door refuses the same bytes TYPE_MISMATCH");
    check(g.own_subs(v) == 1, "... and admits no second slot");
}

/**
 * @brief #1109: the reply ECHOES a stamped request's TF=0 trailer timestamp — the ICMP-echo
 *        construction that makes RTT measurable with no request id and no clock sync — and
 *        stays trailer-less for everyone else (absence indistinguishable from ordinary
 *        operation; TF=1 at the root is anchorless and never echoed).
 */
void test_ts_echo() {
    std::printf("#1109 wire-time echo: a stamped request's TS comes back on the reply:\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);
    (void)g.write(v, make_value(b_value({0x2A})));

    /** @brief The frame with a TF=0 absolute stamp: opt.TS patched in, 8 LE ns appended. */
    const auto with_ts = [](std::vector<std::byte> f, std::int64_t ns) {
        opt_t o = opt_t::decode(std::to_integer<std::uint8_t>(f[1]));
        o.ts = true;
        o.tf = false;
        f[1] = static_cast<std::byte>(o.encode());
        tr::wire::emit_trailer_ts(f, /*relative=*/false, ns);
        return f;
    };
    constexpr std::int64_t kNs = 987'654'321'000LL;

    // A stamped READ: kind=RESULT, and the reply's own trailer carries the request's stamp.
    {
        const auto fwd =
            with_ts(b_fwd(fwd_op_t::READ, b_path({"sensor", "temp"}), b_path({"reply-ep"})), kNs);
        auto reply = resolve_bytes(resolver, fwd);
        check(reply.has_value(), "stamped READ resolves");
        const auto d = decode_reply(*reply);
        check(d.tlv.type == type_t::FWD &&
                  value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "stamped READ answers kind=RESULT");
        check(d.tlv.opt.ts && !d.tlv.opt.tf, "the reply's outer header claims a TF=0 trailer");
        check(d.tlv.trailer && d.tlv.trailer->ts && !d.tlv.trailer->ts->relative &&
                  d.tlv.trailer->ts->value == kNs,
              "the reply echoes the request's stamp VERBATIM");
        // The ADR-0041 §4 slice is untouched: the echoed stamp rides the OUTER frame only;
        // the copied route children stay trailer-less.
        check(!d.tlv.children[1].opt.ts && !d.tlv.children[2].opt.ts,
              "the copied route TLVs stay trailer-sliced (no per-child stamp)");
    }

    // A stamped MISS: the addressed kind=ERROR echoes too — RTT is answerable on failure.
    {
        const auto fwd =
            with_ts(b_fwd(fwd_op_t::READ, b_path({"no", "where"}), b_path({"reply-ep"})), kNs);
        auto reply = resolve_bytes(resolver, fwd);
        check(reply.has_value(), "stamped READ of an unknown path resolves to a reply");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::ERROR),
              "... kind=ERROR");
        check(d.tlv.opt.ts && d.tlv.trailer && d.tlv.trailer->ts && d.tlv.trailer->ts->value == kNs,
              "... and the error reply echoes the stamp all the same");
    }

    // An UNSTAMPED request: the reply carries no trailer — a non-stamping peer sees nothing
    // new (the per-frame opt-in precedent the CRC bits set).
    {
        const auto fwd = b_fwd(fwd_op_t::READ, b_path({"sensor", "temp"}), b_path({"reply-ep"}));
        auto reply = resolve_bytes(resolver, fwd);
        const auto d = decode_reply(*reply);
        check(!d.tlv.opt.ts && !d.tlv.trailer.has_value(),
              "an unstamped request gets an unstamped reply (opt-in, both directions)");
    }

    // A TF=1 root stamp is ANCHORLESS (the spec's own MUST-reject case) — never echoed.
    {
        auto fwd = b_fwd(fwd_op_t::READ, b_path({"sensor", "temp"}), b_path({"reply-ep"}));
        opt_t o = opt_t::decode(std::to_integer<std::uint8_t>(fwd[1]));
        o.ts = true;
        o.tf = true;
        fwd[1] = static_cast<std::byte>(o.encode());
        tr::wire::emit_trailer_ts(fwd, /*relative=*/true, -1000);
        auto reply = resolve_bytes(resolver, fwd);
        check(reply.has_value(), "a TF=1-stamped request still resolves");
        const auto d = decode_reply(*reply);
        check(!d.tlv.opt.ts, "an anchorless TF=1 root stamp is not echoed");
    }
}

/**
 * @brief RFC-0025 §4.2.1 (Amendment 1) clause 4 / Q10 — `stream/tf1-reserved` bound to the
 *        terminus: a `TF=1` ROOT is carried, recorded and answered, and never echoed.
 *
 * The harness scores this vector by decoding and re-encoding it, which is the WEAKEST of the
 * four rules clause 4 states: re-emitting the bytes verbatim is precisely what a core that
 * never looked at the `TF` bit would also do, and all three cores score `ok` today whether or
 * not they interpret the flag at all. Two of the four rules can be false here:
 *
 * - **Rule 1 — a decoder MUST record the flag and its delta and SUCCEED.** Asserted on the
 *   DECODED trailer rather than on the round-trip, and the vector's delta is deliberately
 *   NEGATIVE: a core reading the four bytes as `u32` would re-emit the file byte-for-byte and
 *   still record 4294717296. Only the signed read distinguishes them.
 * - **Rule 3 — the reply-echo path MUST DECLINE a `TF=1` root.** The #1109 echo answers a
 *   stamped request by copying its stamp onto the reply so the origin can compute
 *   `RTT = origin_now - echoed_stamp` on its own clock. A relative offset at the root has no
 *   anchor, so echoing it would propagate a meaningless number. Declining is not an error —
 *   the frame still resolves and still answers `RESULT`.
 *
 * The **control** is what stops "no trailer on the reply" from being vacuous: the identical
 * frame with `TF` cleared and an absolute stamp DOES come back echoed, so the silence above is
 * a decision about the `TF` bit and not about this frame, this path, or a resolver that simply
 * never echoes. Rule 2 (a relay carries it verbatim) is bound over live hops in
 * `cpp/core/tests/fwd_multihop_test.cpp`; rule 4 (the writer stays gated) is an absence.
 */
void test_tf1_reserved_root() {
    std::printf("RFC-0025 §4.2.1 Q10: a TF=1 ROOT is reserved grammar — carried, never echoed:\n");
    graph_t g;
    op_resolver_t resolver(g);
    const auto path = path_t::parse("/sensor/temp");
    const tr::graph::vertex_handle_t v = g.register_vertex(*path, role_t::STORED_VALUE);
    (void)g.write(v, make_value(b_value({0x2A})));

    const auto tf1 = vector_bytes("stream/tf1-reserved");
    check(tf1.size() == 42, "the stream/tf1-reserved vector loaded (42 bytes)");

    // Rule 1: decode records the flag AND the signed delta, and succeeds.
    const auto dec = tr::wire::decode(tf1);
    check(dec.has_value(), "a TF=1 root DECODES — reserved grammar is not a reject");
    check(tr::wire::encode(*dec) == tf1, "and re-encodes byte-exactly (3-core machine green)");
    check(dec->opt.ts && dec->opt.tf, "the root's opt records TS=1 and TF=1");
    check(dec->trailer && dec->trailer->ts && dec->trailer->ts->relative,
          "the trailer records the RELATIVE form (a 4-byte field, not an 8-byte one)");
    check(dec->trailer && dec->trailer->ts && dec->trailer->ts->value == -250000,
          "and the delta reads back SIGNED: -250000 ns, not 4294717296");

    // The vector is fwd/fwd-read plus the flag: a one-variable experiment, asserted rather
    // than asserted-in-prose. Everything below is therefore about TF=1 and nothing else.
    const auto plain = vector_bytes("fwd/fwd-read");
    check(plain.size() == 38 && tf1.size() == plain.size() + 4,
          "the vector is fwd/fwd-read + a 4-byte relative trailer");
    check(std::equal(plain.begin() + 4, plain.end(), tf1.begin() + 4),
          "... with a byte-identical body — the whole diff is the opt byte and the trailer");

    // Rule 3: it RESOLVES (not an error), and the reply carries no trailer at all.
    {
        auto reply = resolve_bytes(resolver, tf1);
        check(reply.has_value(), "the TF=1-stamped READ resolves to a reply");
        const auto d = decode_reply(*reply);
        check(value_u8(d.tlv.children[3]) == static_cast<std::uint8_t>(reply_kind_t::RESULT),
              "... and answers kind=RESULT — declining the echo is not refusing the frame");
        check(!d.tlv.opt.ts && !d.tlv.trailer.has_value(),
              "the reply carries NO trailer: an anchorless root stamp is never echoed");
    }

    // The control: TF cleared, absolute stamp, everything else identical => the echo happens.
    // Without this, "no trailer" would also pass on a resolver that never echoed anything.
    {
        std::vector<std::byte> abs(plain);
        opt_t o = opt_t::decode(std::to_integer<std::uint8_t>(abs[1]));
        o.ts = true;
        o.tf = false;
        abs[1] = static_cast<std::byte>(o.encode());
        constexpr std::int64_t kNs = 250'000LL;
        tr::wire::emit_trailer_ts(abs, /*relative=*/false, kNs);
        auto reply = resolve_bytes(resolver, abs);
        check(reply.has_value(), "the CONTROL (same frame, TF=0, absolute) resolves");
        const auto d = decode_reply(*reply);
        check(d.tlv.opt.ts && !d.tlv.opt.tf && d.tlv.trailer && d.tlv.trailer->ts &&
                  !d.tlv.trailer->ts->relative && d.tlv.trailer->ts->value == kNs,
              "... and IS echoed — so the silence above is about TF, not about this path");
    }
}

int main() {
    test_read_zero_copy();
    test_write();
    test_await();
    test_await_field_selector_is_enotty();
    test_local_subscribe_await_field_path_matches_remote();
    test_await_at_a_handler_replies_with_the_composed_value();
    test_handler_deliver_written_false();
    test_handler_deliver_written_fwd_terminus();
    test_subscribers_field();
    test_write_trailer_sliced();
    test_share_hint_store();
    test_non_retaining_write_is_zero_copy();
    test_store_ref_concurrent();
    test_non_canonical_dst();
    test_wildcard_and_not_local();
    test_out_of_range_index_mode();
    test_undefined_opcode_answers_addressed_error();
    test_transport_down_reaches_the_wire();
    test_write_to_a_missing_vertex_is_refused();
    test_write_creates_through_the_parent_hook();
    test_denied_creator_draws_nothing();
    test_subscription_observer();
    test_routed_append_needs_no_target();
    test_ts_echo();
    test_tf1_reserved_root();
    return tr::testing::summary("op_resolve");
}
