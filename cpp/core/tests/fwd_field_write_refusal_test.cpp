/**
 * @file
 * @brief An acknowledged 16 KiB field write whose draw the node's source refuses is answered
 *        by exactly one frame: an addressed `FWD{REPLY, kind=ERROR, STATUS{BACKPRESSURE}}`.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The node is the on-target field-write bench's (#3284): a `graph_t` behind a `fwd_router_t`
 * with one link, which hands each request up whole through its own delivery slot, so the
 * router takes the contiguous terminus (`wire::decode_into`, then `op_resolver_t::resolve`).
 * The request is `FWD{ op=WRITE, dst=/dev/ctl, FIELD settings.app.kp, src=client/q1, VALUE }`
 * with a 16 KiB payload. Graph and router draw from one counting source, as a node built on
 * one default root does.
 *
 * Two cases:
 *
 * - the bench's own shape: the source refuses every draw of 16 KiB or more, the size of the
 *   field's copy of the payload. The write is answered by one ERROR carrying
 *   `tr::flow::backpressure`, `kp` keeps its prior bytes, and the same write lands with one
 *   RESULT once the source serves again;
 * - every refusal point: the source serves `n` draws and refuses every later one, for
 *   `n = 0, 1, 2, ...` until the write completes. At every `n` the requester gets exactly one
 *   frame, a RESULT when the write landed and the addressed BACKPRESSURE ERROR when it did not.
 */

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/error.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)

namespace {

using tr::graph::app_access_t;
using tr::graph::fwd_op_t;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::reply_kind_t;
using tr::graph::role_t;
using tr::net::fwd_router_t;
using tr::net::transport_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::b_fwd;
using tr::testing::b_path;
using tr::testing::check;

/** @brief `tr::flow::backpressure` (RFC-0002 §C). */
constexpr std::uint16_t kBackpressureCode = std::to_underlying(tr::wire::err_t::FLOW_BACKPRESSURE);

/** @brief The payload the bench's refused row carried. */
constexpr std::size_t kPayload = 16384;

/** @brief The target vertex and its field. */
constexpr std::string_view kTarget = "/dev/ctl";
constexpr std::string_view kField = "/dev/ctl:settings.app.kp";

/**
 * @brief A source that serves from the heap and counts, refusing once armed: every draw of at
 *        least @ref refuse_from bytes, or every draw after @ref serve more were served.
 */
class counting_source_t final : public tr::mem::block_source_t {
   public:
    counting_source_t() noexcept : tr::mem::block_source_t("test_counting") {}

    [[nodiscard]] void* try_alloc(std::size_t bytes, std::size_t align) noexcept override {
        if (armed_ && (bytes >= refuse_from_ || serve_ == 0)) {
            ++refused;
            return nullptr;
        }
        if (armed_) --serve_;
        ++live;
        return tr::mem::heap_source().try_alloc(bytes, align);
    }
    void release(void* p, std::size_t bytes, std::size_t align) noexcept override {
        --live;
        tr::mem::heap_source().release(p, bytes, align);
    }

    /** @brief Refuse every draw of @p bytes or more; serve the rest. */
    void refuse_from(std::size_t bytes) noexcept {
        armed_ = true;
        refuse_from_ = bytes;
        serve_ = SIZE_MAX;
        refused = 0;
    }
    /** @brief Serve @p n more draws, then refuse every later one. */
    void serve(std::size_t n) noexcept {
        armed_ = true;
        refuse_from_ = SIZE_MAX;
        serve_ = n;
        refused = 0;
    }
    /** @brief Serve everything again. */
    void disarm() noexcept { armed_ = false; }

    std::size_t refused = 0; /**< @brief Draws refused since the last arm. */
    long live = 0;           /**< @brief Blocks served and not returned. */

   private:
    bool armed_ = false;
    std::size_t refuse_from_ = SIZE_MAX;
    std::size_t serve_ = SIZE_MAX;
};

/** @brief The session's link: hands a request up whole and records every frame sent back. */
class session_link_t final : public transport_t {
   public:
    void send(std::span<const std::byte> frame) override {
        frames.emplace_back(frame.begin(), frame.end());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        std::vector<std::byte>& f = frames.emplace_back();
        for (const std::span<const std::byte> part : iov)
            f.insert(f.end(), part.begin(), part.end());
    }
    /** @brief Hand one whole request up through the link's own delivery slot. */
    void arrive(std::span<const std::byte> request) {
        (void)rx_.deliver_rope(
            tr::view::rope_t{tr::view::view_t::over(tr::view::borrow_const(request))});
    }
    std::vector<std::vector<std::byte>> frames; /**< @brief Every frame the router sent. */
};

/** @brief The node: graph and router on one source, one link attached. */
struct node_t {
    explicit node_t(counting_source_t& src) : graph(src), router(graph, {.rx = &src}) {
        (void)router.attach_link("session", link);
        const auto v = graph.register_vertex(*path_t::parse(kTarget), role_t::STORED_VALUE);
        // A registration that cannot be served stops at init, so the handle is always live.
        ready = graph
                    .set_policy(v, {.app_fields =
                                        tr::graph::app_fields_decl_t{
                                            {.name = "kp", .access = app_access_t::RW}}})
                    .has_value();
    }
    graph_t graph;
    session_link_t link;  // before the router, so the router is destroyed first
    fwd_router_t router;
    bool ready = false;
};

/** @brief `FWD{ op=WRITE, dst=/dev/ctl, FIELD settings.app.kp, src=client/q1, VALUE }`. */
std::vector<std::byte> field_write(std::size_t n, std::uint8_t fill) {
    std::vector<std::byte> names;
    tr::wire::emit_name(names, "settings");
    tr::wire::emit_name(names, "app");
    tr::wire::emit_name(names, "kp");
    std::vector<std::byte> selector;
    tr::wire::emit_tlv(selector, type_t::FIELD, opt_t{.pl = true}, names);
    const std::vector<std::byte> payload(n, std::byte{fill});
    std::vector<std::byte> value;
    tr::wire::emit_tlv(value, type_t::VALUE, opt_t{}, payload);
    return b_fwd(fwd_op_t::WRITE, b_path({"dev", "ctl"}), b_path({"client", "q1"}), selector,
                 value);
}

/** @brief What one reply frame says. */
struct reply_t {
    bool parsed = false;
    std::uint8_t kind = 0xFF;
    std::uint16_t code = 0; /**< @brief The ERROR's registered code; 0 for a RESULT. */
};

/** @brief Read @p frame as `FWD{REPLY, dst, src, kind[, STATUS{ERROR{code}}]}`. */
reply_t read_reply(std::span<const std::byte> frame) {
    reply_t r;
    const auto dec = tr::wire::decode(frame);
    if (!dec || dec->type != type_t::FWD || dec->children.size() < 4) return r;
    const auto& c = dec->children;
    if (c[0].payload.size() != 1 ||
        std::to_integer<std::uint8_t>(c[0].payload[0]) != std::to_underlying(fwd_op_t::REPLY) ||
        c[3].payload.size() != 1)
        return r;
    r.parsed = true;
    r.kind = std::to_integer<std::uint8_t>(c[3].payload[0]);
    if (c.size() == 5 && c[4].type == type_t::STATUS && c[4].children.size() == 1 &&
        c[4].children[0].type == type_t::ERROR && c[4].children[0].children.size() == 1 &&
        c[4].children[0].children[0].payload.size() == 2)
        r.code = tr::detail::load_le<std::uint16_t>(c[4].children[0].children[0].payload);
    return r;
}

/** @brief True when @p r is the addressed BACKPRESSURE ERROR. */
bool is_backpressure(const reply_t& r) {
    return r.parsed && r.kind == std::to_underlying(reply_kind_t::ERROR) &&
           r.code == kBackpressureCode;
}

/** @brief True when @p r is a RESULT. */
bool is_result(const reply_t& r) {
    return r.parsed && r.kind == std::to_underlying(reply_kind_t::RESULT);
}

/** @brief True when `kp` holds @p n bytes whose last is @p fill. */
bool kp_holds(const graph_t& g, std::size_t n, std::uint8_t fill) {
    const auto held = g.read(*path_t::parse(kField));
    if (!held) return false;
    const tr::view::view_t flat = held->get()->flatten();
    return flat.bytes().size() >= n && flat.bytes().back() == std::byte{fill};
}

/** @brief The bench's shape: the field's 16 KiB copy is refused, and answered once. */
void test_refused_field_copy_is_one_error() {
    std::printf("a refused 16 KiB field copy is answered by one BACKPRESSURE ERROR:\n");
    counting_source_t src;
    {
        node_t node(src);
        check(node.ready, "setup: /dev/ctl declares kp");
        // Control: a small write lands with one RESULT, so `kp` holds prior bytes below.
        node.link.arrive(field_write(64, 0x11));
        check(node.link.frames.size() == 1 && is_result(read_reply(node.link.frames.back())),
              "control: a 64 B field write is answered by one RESULT");
        check(kp_holds(node.graph, 64, 0x11), "control: kp holds the 64 B payload");

        const std::vector<std::byte> request = field_write(kPayload, 0xAB);
        src.refuse_from(kPayload);
        node.link.arrive(request);
        src.disarm();
        check(src.refused > 0, "instrument: a draw of 16 KiB or more was asked for and refused");
        check(node.link.frames.size() == 2, "exactly one frame answered the refused write");
        check(is_backpressure(read_reply(node.link.frames.back())),
              "and it is FWD{REPLY, kind=ERROR, STATUS{tr::flow::backpressure}}");
        check(kp_holds(node.graph, 64, 0x11), "kp keeps its prior bytes");

        node.link.arrive(request);
        check(node.link.frames.size() == 3 && is_result(read_reply(node.link.frames.back())),
              "served again, the same write is answered by one RESULT");
        check(kp_holds(node.graph, kPayload, 0xAB), "and kp holds the 16 KiB payload");
    }
    check(src.live == 0, "the node gives back every block it drew");
}

/** @brief Every refusal point of the write answers exactly one frame. */
void test_every_refusal_point_is_one_frame() {
    std::printf("every refusal point of a 16 KiB field write answers exactly one frame:\n");
    const std::vector<std::byte> request = field_write(kPayload, 0xAB);
    std::size_t refusals = 0;
    bool one_frame = true, right_kind = true, completed = false, no_leak = true;
    for (std::size_t n = 0; n < 256 && !completed; ++n) {
        counting_source_t src;
        {
            node_t node(src);
            if (!node.ready) {
                check(false, "setup: /dev/ctl declares kp");
                return;
            }
            src.serve(n);
            node.link.arrive(request);
            src.disarm();
            one_frame = one_frame && node.link.frames.size() == 1;
            const reply_t r =
                node.link.frames.size() == 1 ? read_reply(node.link.frames.front()) : reply_t{};
            if (src.refused == 0) {
                completed = is_result(r);
                right_kind = right_kind && completed && kp_holds(node.graph, kPayload, 0xAB);
            } else {
                ++refusals;
                right_kind =
                    right_kind && is_backpressure(r) && !kp_holds(node.graph, kPayload, 0xAB);
            }
        }
        no_leak = no_leak && src.live == 0;
    }
    std::printf("  refused at %zu budget(s)\n", refusals);
    check(completed && refusals > 0, "the write draws from the source and completes with room");
    check(one_frame, "every budget answered the write with exactly one frame");
    check(right_kind, "a RESULT when the write landed, the BACKPRESSURE ERROR when it did not");
    check(no_leak, "every node gave back every block it drew");
}

}  // namespace

int main() {
    test_refused_field_copy_is_one_error();
    test_every_refusal_point_is_one_frame();
    return tr::testing::summary("fwd_field_write_refusal");
}
