/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "fwd_reply.hpp"

#include <array>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/error.hpp"
#include "libtracer/core/tlv_emit.hpp"

/**
 * @file
 * @brief The one definition of the reply-write grammar and its `ERROR` payload (#887,
 *        RFC-0030 §8.3).
 */

namespace tr::graph {

using view::rope_t;
using view::segment_ptr_t;
using view::view_t;
using wire::opt_t;
using wire::type_t;

namespace {

/**
 * @brief Map an L4 status_t to its registered tr:: error code (RFC-0002 §D registry, wire::err_t) —
 *        the u16 an error reply's `ERROR{VALUE}` identity carries.
 *
 * @section error_code_exhaustive Why there is no fall-through
 *
 * This is the L4→wire cast point, and the two enums either side of it are deliberately separate
 * registries: `err_t` is the WIRE registry (`tr::wire`, L2/L3), `status_t` is L4 graph
 * vocabulary, and L4 does not bind wire values (STYLE.md — dependencies point up the layers
 * only). Keeping them apart means the mapping is hand-written, and a hand-written mapping needs
 * an instrument that notices when it falls behind its input.
 *
 * The instrument is the compiler. The switch carries neither a `default:` label nor a
 * fall-through tail, so `-Wswitch` — an error under the `-Werror=switch` this library compiles
 * with — names this switch the moment an enumerator is added to `status_t` without an arm here.
 * The retired tail was `return wire::err_t::PATH_NOT_FOUND;`, which made an unmapped status a
 * *silent wire mislabel* instead: a future transport-down or version-mismatch status would have
 * gone out as `tr::path::not_found` (0x0020), telling the peer its ADDRESS was wrong and
 * inverting the retry disposition it reads off the registry (#876).
 *
 * @warning @p s must be a `status_t` enumerator, so the end of this function is unreachable by
 *          construction: a status is minted from the enumerators alone, and no path casts an
 *          integer — least of all a wire byte — into one.
 */
[[nodiscard]] wire::err_t error_code(status_t s) noexcept {
    switch (s) {
        case status_t::NOT_FOUND:
            return wire::err_t::PATH_NOT_FOUND;
        case status_t::PERMISSION_DENIED:
            return wire::err_t::ACCESS_DENIED;
        case status_t::INVALID_PATH:
            return wire::err_t::PATH_INVALID;
        case status_t::TYPE_MISMATCH:
            return wire::err_t::SCHEMA_TYPE_MISMATCH;
        case status_t::BACKPRESSURE:
            return wire::err_t::FLOW_BACKPRESSURE;
        case status_t::TIMEOUT:
            return wire::err_t::FLOW_TIMEOUT;
        case status_t::SCHEMA_NOT_FOUND:
            return wire::err_t::SCHEMA_NOT_FOUND;
        case status_t::PATH_IN_USE:
            return wire::err_t::PATH_IN_USE;
        case status_t::TRANSPORT_DOWN:
            return wire::err_t::TRANSPORT_DOWN;
    }
    std::unreachable();
}

constexpr std::size_t kU8ValueLen = 5;  // 4-byte VALUE header + 1 payload byte

/** @brief The reclaimer of a segment placed in caller storage (see @ref caller_store_backend). */
class caller_store_backend_t final : public mem::mem_backend_t {
   public:
    caller_store_backend_t() noexcept : mem_backend_t("caller_store") {}
    /** @brief Ends the segment's lifetime; the storage is the caller's and is not freed. */
    void destroy(view::segment_t* seg) noexcept override { seg->~segment_t(); }
};

}  // namespace

mem::mem_backend_t& caller_store_backend() noexcept {
    static caller_store_backend_t backend;
    return backend;
}

view::segment_t* reply_store_t::alloc(std::size_t size, mem::alloc_hint_t hint) {
    void* at = free_.data();
    std::size_t room = free_.size();
    const std::size_t need = sizeof(view::segment_t) + size;
    if (at == nullptr || std::align(alignof(view::segment_t), need, at, room) == nullptr)
        return overflow_.alloc(size, hint);
    std::byte* const base = static_cast<std::byte*>(at);
    free_ = std::span<std::byte>(base + need, room - need);
    return new (base) view::segment_t(&caller_store_backend(),
                                      std::span<std::byte>(base + sizeof(view::segment_t), size));
}

namespace {

/** @brief The empty `PATH` a reply's `src` always is (RFC-0030 §8.3: a reply asks for none). */
constexpr std::array<std::byte, 4> kEmptyPath{
    static_cast<std::byte>(std::to_underlying(type_t::PATH)), std::byte{0}, std::byte{0},
    std::byte{0}};

/** @brief The reverse child's header over a @p body-byte body (u16 form, or the LL form past
 *         it). */
void reverse_header(emit_cursor_t& out, std::size_t body) {
    const bool ll = body > 0xFFFFu;
    *out.p++ = static_cast<std::byte>(std::to_underlying(type_t::PATH_REF_REVERSE));
    *out.p++ = static_cast<std::byte>(opt_t{.ll = ll}.encode());
    detail::store_le(std::span<std::byte>(out.p, ll ? 4u : 2u), static_cast<std::uint32_t>(body),
                     ll ? 4u : 2u);
    out.p += ll ? 4u : 2u;
}

}  // namespace

rope_t assemble_reply(const reply_route_t& route, std::span<const std::byte> inline_tail,
                      std::span<const view_t> shared, std::size_t shared_len,
                      mem::mem_backend_t& egress, mem::mem_backend_t& tail_src) {
    // The reverse child: a header over the seed `PATH`'s body (RFC-0030 §8.7). The seed is a
    // whole `PATH` TLV at every caller, so its own header says where the body starts. It goes
    // right after the empty `src`, BEFORE the payload: a child is told by its type, never by its
    // position, and there it rides the head segment, so a read's reply stays two links (the
    // head and the value) and its chain stays in the rope's inline links.
    const std::span<const std::byte> rev_body = route.rev_wire.subspan(
        wire::header_bytes(opt_t::decode(std::to_integer<std::uint8_t>(route.rev_wire[1]))));
    const std::size_t rev_len =
        wire::header_bytes(opt_t{.ll = rev_body.size() > 0xFFFFu}) + rev_body.size();
    const std::size_t head_children =
        kU8ValueLen + route.dst_wire.size() + kEmptyPath.size() + rev_len + inline_tail.size();
    // The echo trailer is NOT in body_len: the length field has always excluded the trailer
    // (docs/reference/01-data-format.md §header), which is exactly why the stamp can ride a
    // trailing segment without moving anything else about the frame (#1109).
    const std::size_t body_len = head_children + shared_len;
    const bool ll = body_len > 0xFFFFu;
    const std::size_t ts_len =
        route.echo_ts ? wire::trailer_ts_bytes(route.echo_ts->relative) : std::size_t{0};
    // A reply with no payload views (an error or an ack) carries its echo stamp at the end of its
    // head segment, so it is ONE link and one draw (#2480). A reply with views puts the stamp in
    // a segment of its own after them, and there the echo is a CAPABILITY: a stamp segment the
    // backend refuses leaves the reply un-stamped rather than refused.
    const std::size_t head_ts = shared.empty() ? ts_len : std::size_t{0};
    const bool tail_ts = ts_len != head_ts;
    const std::size_t head_len = wire::header_bytes(opt_t{.ll = ll}) + head_children + head_ts;

    rope_t rope;
    // Reserve the reply chain (head + one link per shared payload view + the stamp) up front so
    // the appends below never spill through a throwing std::vector growth — an abort() under
    // -fno-exceptions on a fragmented heap. On failure return an EMPTY rope; resolve_node's
    // or_backpressure wrapper turns an empty success reply into an addressed BACKPRESSURE.
    if (!rope.try_reserve(1 + shared.size() + static_cast<std::size_t>(tail_ts))) return rope_t{};
    // The stamp segment first, because the head's opt byte must tell the truth about it (#1109).
    segment_ptr_t ts_seg = tail_ts ? view::segment_alloc(tail_src, ts_len) : segment_ptr_t{};
    // The reply head draws from the injected egress backend (#795): a refusal invalidates the
    // WHOLE reply, because the shared payload views without the FWD header are a headerless,
    // unroutable frame. `segment_alloc` is the nothrow form.
    segment_ptr_t seg = view::segment_alloc(egress, head_len);
    if (!seg) return rope_t{};
    const bool echo = head_ts != 0 || ts_seg;
    const wire::opt_t trailer_opt{.ts = echo, .tf = echo && route.echo_ts->relative};
    emit_cursor_t out{seg->bytes.data()};
    out.struct_header(type_t::FWD, ll, body_len, trailer_opt);
    out.u8_value(std::to_underlying(fwd_op_t::WRITE));
    out.tlv_sliced(route.dst_wire);
    out.raw(kEmptyPath);
    reverse_header(out, rev_body.size());
    out.raw(rev_body);
    out.raw(inline_tail);
    // The echo trailer is the frame's LAST bytes — after the whole body — because that is where
    // the grammar's `total = header + length + ts_size` reads it.
    if (echo)
        wire::store_trailer_ts(ts_seg ? ts_seg->bytes : seg->bytes.subspan(head_len - head_ts),
                               route.echo_ts->relative, route.echo_ts->value);
    rope.append(view_t::over(std::move(seg)));
    for (const view_t& v : shared) rope.append(v);  // refcount clone — no byte copy
    if (ts_seg) rope.append(view_t::over(std::move(ts_seg)));
    return rope;
}

std::array<std::byte, kErrorTlvBytes> error_tlv(status_t status) noexcept {
    const std::uint16_t code = std::to_underlying(error_code(status));
    return {
        static_cast<std::byte>(std::to_underlying(type_t::ERROR)),
        static_cast<std::byte>(opt_t{.pl = true}.encode()),
        std::byte{6},
        std::byte{0},  // ERROR length = one 6-byte VALUE identity child
        static_cast<std::byte>(std::to_underlying(type_t::VALUE)),
        std::byte{0},
        std::byte{2},
        std::byte{0},  // VALUE length = 2 (the u16 LE registered code)
        static_cast<std::byte>(code & 0xFFu),
        static_cast<std::byte>(code >> 8),
    };
}

status_t status_of_error_code(std::uint16_t code) noexcept {
    switch (static_cast<wire::err_t>(code)) {
        case wire::err_t::PATH_NOT_FOUND:
            return status_t::NOT_FOUND;
        case wire::err_t::ACCESS_DENIED:
            return status_t::PERMISSION_DENIED;
        case wire::err_t::SCHEMA_TYPE_MISMATCH:
            return status_t::TYPE_MISMATCH;
        case wire::err_t::FLOW_BACKPRESSURE:
            return status_t::BACKPRESSURE;
        case wire::err_t::FLOW_TIMEOUT:
            return status_t::TIMEOUT;
        case wire::err_t::SCHEMA_NOT_FOUND:
            return status_t::SCHEMA_NOT_FOUND;
        case wire::err_t::PATH_IN_USE:
            return status_t::PATH_IN_USE;
        case wire::err_t::TRANSPORT_DOWN:
            return status_t::TRANSPORT_DOWN;
        default:
            // Every other registered code (and one this build does not know) names a request
            // this node cannot act on as sent.
            return status_t::INVALID_PATH;
    }
}

rope_t assemble_error_reply(const reply_route_t& route, status_t status,
                            mem::mem_backend_t& egress) {
    const std::array<std::byte, kErrorTlvBytes> payload = error_tlv(status);
    return assemble_reply(route, payload, {}, 0, egress, egress);
}

}  // namespace tr::graph
