/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
/*
 * The ONE reply-write assembler (#887, RFC-0030 §8.3). The reply grammar —
 * `FWD{ VALUE op=WRITE, PATH dst=req.src, PATH src=<empty>, <payload>,
 * PATH_REF_REVERSE{responder element} }` — and the error payload, a top-level
 * `ERROR{ VALUE u16 LE code }` (§8.6), are declared here and defined ONCE, in fwd_reply.cpp.
 *
 * They used to live in `op_resolve_walk.hpp`'s anonymous namespace, so the byte
 * layout was compiled THREE times: an internal-linkage copy in each of the walk's two
 * instantiation TUs (op_resolve.cpp, op_resolve_view.cpp) plus a divergent
 * hand-rolled one in `fwd_router.cpp`'s bus-NAME-hop rejection. The router's copy
 * re-encoded its route nodes with `wire::encode`, which PRESERVES trailer bytes,
 * while the resolver's copies trailer-slice them (ADR-0041 §4) — a live drift
 * surface on the one field the two paths did not agree on.
 *
 * The seam is BYTE SPANS, not nodes: a caller hands the route TLVs' whole-TLV,
 * trailer-EXCLUDED wire bytes, so the assembler is decoupled from whichever node
 * model (arena span / lazy view / decoded `tlv_t`) produced them (ADR-0053 §7).
 *
 * NB this is a PRIVATE header — cpp/core/src only, never installed. `status_t` and the wire
 * bytes themselves are the public surface.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <utility>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/status.hpp"
#include "libtracer/core/tlv.hpp"

/**
 * @file
 * @brief The one externally-linked reply-write assembler (#887, RFC-0030 §8.3).
 */

namespace tr::graph {

/**
 * @brief The opt byte an ADR-0041 §4 trailer-sliced copy carries: the structural bits (PL, LL)
 *        survive; the trailer bits (TS, CR, CW, TF) are cleared so the copied TLV — whose bytes
 *        exclude the trailer by construction (`node.wire`) — stays self-consistent and trailer-less
 *        at rest.
 *
 * Cleared through `opt_t` (not a raw
 * `& 0x48` mask) so there is one representation of the opt bitfield.
 */
[[nodiscard]] constexpr std::byte struct_opt(std::byte opt_byte) noexcept {
    return static_cast<std::byte>(
        wire::opt_t::decode(std::to_integer<std::uint8_t>(opt_byte)).without_trailer().encode());
}

/**
 * @brief Byte-identical to the retired `& 0x48` mask for any validated opt byte (0x7E = every non-
 *        reserved bit set → PL|LL == 0x48; a plain opaque VALUE 0x00 → 0x00).
 */
static_assert(struct_opt(std::byte{0x7E}) == std::byte{0x48});
static_assert(struct_opt(std::byte{0x00}) == std::byte{0x00});

/**
 * @brief A tiny cursor writer over a preallocated, exactly-sized head segment — the direct-emit
 *        that replaces the old 4-stage (encode → children → head → segment) staging: every length
 *        is known from the arena spans up front, so the reply head is ONE allocation and each route
 *        byte is copied exactly once.
 *
 * Header-inline, unlike the assembler it serves, because the resolve walk ALSO writes a bare
 * `POINT` wrapper header with it on the `:subscribers[]` read — a payload-framing site, not a
 * reply-grammar one. Inlining there is what keeps that stack-buffer emit free of a call.
 */
struct emit_cursor_t {
    std::byte* p; /**< @brief The write cursor; advanced by every emitter below. */

    /**
     * @brief A structured (PL) header: type, opt, then a u16 (or u32 when @p ll) LE length.
     *
     * @p trailer contributes its TS/TF bits alone (#1109 — the builder can now EXPRESS a
     * trailer, in either form; the caller that sets them owns appending the trailer bytes
     * after the body). CR never crosses: this cursor assembles a fresh body, so any inbound
     * CRC is stale by construction, and no reply computes one today.
     */
    void struct_header(wire::type_t type, bool ll, std::size_t body_len, wire::opt_t trailer = {}) {
        *p++ = static_cast<std::byte>(std::to_underlying(type));
        *p++ = static_cast<std::byte>(
            wire::opt_t{.pl = true, .ts = trailer.ts, .ll = ll, .tf = trailer.ts && trailer.tf}
                .encode());
        detail::store_le(std::span<std::byte>(p, ll ? 4u : 2u),
                         static_cast<std::uint32_t>(body_len), ll ? 4u : 2u);
        p += ll ? 4u : 2u;
    }
    /** @brief A 1-byte `VALUE` TLV — the `op` discriminant. */
    void u8_value(std::uint8_t v) {
        *p++ = static_cast<std::byte>(std::to_underlying(wire::type_t::VALUE));
        *p++ = std::byte{0};
        *p++ = std::byte{1};
        *p++ = std::byte{0};
        *p++ = std::byte{v};
    }
    /** @brief A whole-TLV copy whose opt byte is trailer-sliced on the way in (ADR-0041 §4). */
    void tlv_sliced(std::span<const std::byte> wire) {
        std::memcpy(p, wire.data(), wire.size());
        p[1] = struct_opt(p[1]);
        p += wire.size();
    }
    /** @brief Verbatim bytes (the assembled status tail). */
    void raw(std::span<const std::byte> bytes) {
        if (!bytes.empty()) std::memcpy(p, bytes.data(), bytes.size());
        p += bytes.size();
    }
};

/**
 * @brief Where a reply write goes, what it teaches, and what wire-time it echoes: the request
 *        facts every reply assembly needs, read ONCE per resolve (#1109).
 *
 * @ref dst_wire is the request's `src` PATH as it arrived here (the requester's reply path, grown
 * by every hop's door): the reply's `dst`. @ref rev_wire is a whole `PATH` TLV whose body
 * becomes the reply's `PATH_REF_REVERSE` child (RFC-0030 §8.7): the PAIR of the vertex this
 * node applied the request to, or the request's residual `dst` NAMEs when it cannot issue one
 * (every error reply: a refusal teaches no handle). Both spans are trailer-excluded whole-TLV
 * `wire` bytes. Bundled with @ref echo_ts so the walk's ~twenty assemble sites cannot drift on
 * which replies echo: ALL of them do, error replies included — an origin measuring RTT gets its
 * answer whatever the outcome.
 *
 * @ref echo_ts is the request's OUTER absolute (TF=0) stamp, echoed VERBATIM onto the
 * reply's own trailer — the ICMP-echo construction, no clock read anywhere on the reply
 * path: `RTT = origin_now - echoed_stamp`, entirely on the origin's clock. Empty when the
 * request did not stamp (the reply then carries no trailer — absence stays indistinguishable
 * from ordinary operation) and when the request's root stamp is TF=1 (anchorless at the
 * root; the spec's own MUST-reject case, never propagated).
 */
struct reply_route_t {
    std::span<const std::byte> dst_wire; /**< @brief Reply dst = request src, trailer-excluded. */
    /** @brief A `PATH` whose body seeds the reply's `PATH_REF_REVERSE` child. */
    std::span<const std::byte> rev_wire;
    /** @brief The request's TF=0 outer stamp to echo, if it carried one. */
    std::optional<wire::timestamp_t> echo_ts{};
};

/**
 * @brief Assemble the reply-write rope: one exactly-sized head segment (FWD header + op=WRITE +
 *        dst=req.src + the empty `src` + the responder's `PATH_REF_REVERSE` child +
 *        @p inline_tail) followed by @p shared (refcount clones of the stored payload view(s)).
 *
 * The payload is exactly one TLV (RFC-0030 §8.6): @p inline_tail carries it whole (an `ERROR`,
 * the empty `STATUS`, an entry identity) or carries its header (a `POINT` listing) with
 * @p shared as its body, or @p inline_tail is empty and @p shared is the value TLV itself. The
 * reverse child sits before the payload — a child is told by its type, never by its position —
 * so it rides the head, and a read's reply is two links. The head is the only allocation; the
 * route bytes are copied ONCE (trailer-sliced); @p shared is never copied — RFC-0004 §D /
 * ADR-0035 zero-copy reply rule, ADR-0041 §5 direct emit. Both route spans MUST be whole `PATH`
 * TLVs.
 *
 * @p egress is the byte backend the head segment draws from (#795, ADR-0074). A bounded node
 * points it at its own slab; the default is the global heap. A refusal returns an EMPTY rope,
 * which `resolve_node`'s `or_backpressure` turns into an addressed
 * `ERROR{tr::flow::backpressure}` — exhaustion answered by value, never an abort.
 *
 * When @p route carries an @ref reply_route_t::echo_ts, the reply's outer header sets
 * `opt.TS` and the stamp's bytes follow the body (#1109) — the trailer is outside the length
 * field, so nothing else about the frame moves. A reply with no @p shared payload writes the
 * stamp at the end of its head segment, so it is one link and one draw (#2480). A reply with
 * payload views puts the stamp in a segment of its own after them, drawn from @p tail, and
 * there the echo is a CAPABILITY: a refused stamp segment leaves the reply un-stamped.
 *
 * @param route          The reply's routes and optional wire-time echo (@ref reply_route_t).
 * @param inline_tail    Bytes emitted into the head after the reverse child (see above).
 * @param shared         Payload views roped on after the head — never copied.
 * @param shared_len     Total byte length of @p shared (the header's length field needs it).
 * @param egress         The byte backend the head segment draws from.
 * @param tail           The backend a stamp segment after payload views draws from. The
 *                       terminus passes its reply store (#1658).
 * @return The reply rope, or an EMPTY rope when @p egress refuses.
 */
[[nodiscard]] view::rope_t assemble_reply(const reply_route_t& route,
                                          std::span<const std::byte> inline_tail,
                                          std::span<const view::view_t> shared,
                                          std::size_t shared_len, mem::mem_backend_t& egress,
                                          mem::mem_backend_t& tail);

/**
 * @brief A reply write whose payload is a top-level `ERROR{ VALUE u16 LE code }` (RFC-0030 §8.6,
 *        with the RFC-0002 §C registered-code identity) — a fixed 10-byte payload, built on the
 *        stack.
 *
 * The ONE home of the addressed-error frame: the terminus resolver's refusals and
 * `fwd_router.cpp`'s bus-NAME-hop rejection (ADR-0073 §3 / RFC-0020) both land here, so the
 * two cannot drift on the payload, on the swap order, or on the route bytes' trailer bits.
 *
 * @param route          The reply's routes and optional wire-time echo (@ref reply_route_t).
 * @param status         The L4 outcome; mapped to its registered wire code (RFC-0002 §D).
 * @param egress         The byte backend the reply head draws from.
 * @return The reply rope — always ONE link, the echo stamp at the end of the head segment when
 *         @p route stamps (#2480) — or an EMPTY rope when @p egress refuses.
 */
[[nodiscard]] view::rope_t assemble_error_reply(const reply_route_t& route, status_t status,
                                                mem::mem_backend_t& egress);

/**
 * @brief The egress an acknowledgement reply is built through: segments placed in the CALLER's
 *        storage while they fit, the injected egress backend once they do not (#1658).
 *
 * An acknowledgement (an empty `STATUS` or an entry identity) is a reply head and nothing else, so
 * its head segment was the one allocation an acked remote write still made on the receive side
 * after the ingress loan (RFC-0028 §6.9). The terminus sends the reply before its own frame
 * returns, so the head can live in that frame: @ref alloc places the segment header and its bytes
 * in the storage the caller passed to `op_resolver_t::resolve`, the head is written through the
 * same span-form cursor (@ref emit_cursor_t), and no allocator is reached. A request that does not
 * fit (a long route and an echo in the head) draws from @p overflow, exactly as before, so
 * for an ack the store is a fast path and never a limit. The terminus refusal reply passes
 * @ref caller_store_backend as @p overflow, which refuses every draw: there the store IS the
 * limit, because the reply must not need the memory that just refused (#2480).
 *
 * `fwd_router_t::door` builds its request head through one too, over a stack buffer with
 * the router's egress as overflow (#3441, #3714): the same strategy, for the same reason.
 *
 * Lives on the resolve's own stack frame and is used only during it. The segments it places
 * name @ref caller_store_backend as their reclaimer, never this object, so a reply that is
 * released after the resolve returns does not reach back into a dead frame.
 */
class reply_store_t final : public mem::mem_backend_t {
   public:
    /** @brief A store over @p store, overflowing into @p overflow. */
    reply_store_t(std::span<std::byte> store, mem::mem_backend_t& overflow) noexcept
        : mem_backend_t("reply_store"), free_(store), overflow_(overflow) {}

    /**
     * @brief Place a @p size-byte segment in the caller's storage, or draw it from the overflow
     *        backend when the storage left cannot hold it.
     * @retval nullptr The overflow backend refused.
     */
    [[nodiscard]] view::segment_t* alloc(std::size_t size, mem::alloc_hint_t hint) override;

   private:
    std::span<std::byte> free_;    /**< @brief The caller's storage not yet handed out. */
    mem::mem_backend_t& overflow_; /**< @brief Where a segment that does not fit comes from. */
};

/**
 * @brief The reclaimer of every segment @ref reply_store_t places in caller storage: it ends
 *        the segment's lifetime and frees nothing, because the bytes are the caller's.
 *
 * It allocates nothing either, so as a @ref reply_store_t overflow it refuses every draw.
 */
[[nodiscard]] mem::mem_backend_t& caller_store_backend() noexcept;

/** @brief Byte length of @ref error_tlv — `ERROR{ VALUE u16 }`, two 4-byte headers plus the
 *         2-byte registered code. */
inline constexpr std::size_t kErrorTlvBytes = 10;

/**
 * @brief The `ERROR{ VALUE u16 LE code }` TLV of @p status, as a stack array: an error reply's
 *        whole payload (RFC-0030 §8.6), and the router's bare answer to a retired outer type
 *        (RFC-0032 §6.1). The status code mapping (RFC-0002 §D) has one home.
 *
 * @param status The L4 outcome; mapped to its registered wire code.
 */
[[nodiscard]] std::array<std::byte, kErrorTlvBytes> error_tlv(status_t status) noexcept;

/**
 * @brief The L4 status an error reply's registered wire @p code names (RFC-0002 §D), the
 *        inverse of the mapping @ref error_tlv applies; `NOT_FOUND`'s sibling codes this build
 *        never emits map to the nearest status a requester acts on.
 */
[[nodiscard]] status_t status_of_error_code(std::uint16_t code) noexcept;

}  // namespace tr::graph
