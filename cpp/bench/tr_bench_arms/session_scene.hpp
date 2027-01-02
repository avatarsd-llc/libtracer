/**
 * @file
 * @brief The remote-request scene shared by the field-write (#3284) and dst-spelling (#3186)
 *        arms, on the host (`bench_field_write`, `bench_write_spelling`) and on every target
 *        (field_write_arms.cpp, spelling_arms.cpp) (#3560).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * The node is the one a client meets: a `graph_t` behind a `fwd_router_t` with one link
 * attached. The link (@ref session_link_t) hands each request up whole through the transport's
 * own delivery slot, the way a message-framed server hands up a whole message, so the router
 * takes the contiguous terminus (`wire::decode_into`, then `op_resolver_t::resolve`), and it
 * swallows the replies the router sends back. No socket and no framing are timed.
 *
 * What is here is the arm logic both harnesses share: the link, the requests' bytes, the reply
 * reads that check a row is the row it names, and the ACL grant. Timing is the harness's.
 */
#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include "libtracer/core/frame.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/path_pair.hpp"
#include "libtracer/core/security_acl.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/tracer.hpp"

namespace tr::bench::session {

using bytes_t = tr::mem::bytes_t;

/** @brief The session's link name, which is also the subject an `-acl` row grants. */
inline constexpr std::string_view kLink = "session";
/** @brief The field-write target vertex and its field. */
inline constexpr std::string_view kTarget = "/dev/ctl";
inline constexpr std::string_view kField = "/dev/ctl:settings.app.kp";

/**
 * @brief A session's link: a request goes up through the transport's own delivery slot; the
 *        replies the router sends back are counted, and the last one is kept only when asked.
 *
 * A reply counts as a RESULT when it is exactly as long as the RESULT the row verified before
 * its timed requests (@ref result_bytes): every request of a row is the same frame, and an
 * ERROR reply carries a STATUS a RESULT does not, so the two never share a length. A length
 * compare keeps a parse out of the timed span.
 *
 * With @ref peer it is a FLAT session server's link: every frame is delivered as one writer's,
 * whose subject the link spells `p<slot>~<gen>` as the stream servers do, so the terminus
 * derives a per-writer subject (`op_resolver_t::subject_for`) on every request.
 */
struct session_link_t final : tr::net::transport_t {
    std::uint32_t sends = 0;   /**< @brief Replies sent back. */
    std::uint32_t results = 0; /**< @brief Replies as long as @ref result_bytes. */
    std::size_t result_bytes = 0;
    bool keep = false;                    /**< @brief Keep the last reply in @ref last. */
    bool peer = false;                    /**< @brief Name each frame's writer. */
    bytes_t last{tr::mem::heap_source()}; /**< @brief The last reply, when kept. */

    [[nodiscard]] tr::net::peer_handle_t inbound_peer() const noexcept override {
        return peer ? tr::net::peer_handle_t{{.index = 3, .generation = 1}}
                    : tr::net::peer_handle_t{};
    }
    [[nodiscard]] std::string_view peer_subject(tr::net::peer_handle_t h,
                                                std::span<char> scratch) const override {
        if (!h.valid() || scratch.size() < 2) return {};
        char* const end = scratch.data() + scratch.size();
        scratch[0] = 'p';
        auto r = std::to_chars(scratch.data() + 1, end, h.index);
        if (r.ec != std::errc{} || r.ptr == end) return {};
        *r.ptr = '~';
        r = std::to_chars(r.ptr + 1, end, h.generation);
        if (r.ec != std::errc{}) return {};
        return {scratch.data(), static_cast<std::size_t>(r.ptr - scratch.data())};
    }
    void send(std::span<const std::byte> frame) override {
        ++sends;
        results += frame.size() == result_bytes ? 1 : 0;
        if (!keep) return;
        last.clear();
        (void)last.append(frame.data(), frame.size());
    }
    void send(std::span<const std::span<const std::byte>> iov) override {
        ++sends;
        std::size_t n = 0;
        for (const auto part : iov) n += part.size();
        results += n == result_bytes ? 1 : 0;
        if (!keep) return;
        last.clear();
        for (const auto part : iov) (void)last.append(part.data(), part.size());
    }
    /** @brief Hand one whole request up. */
    bool arrive(std::span<const std::byte> request) {
        return rx_.deliver_rope(
            tr::view::rope_t{tr::view::view_t::over(tr::view::borrow_const(request))});
    }
    /** @brief Hand @p request up once, keeping its reply; @return replies it produced. */
    std::uint32_t arrive_kept(std::span<const std::byte> request) {
        sends = 0;
        keep = true;
        (void)arrive(request);
        keep = false;
        return sends;
    }
};

/** @brief A view owning a copy of @p b, from the platform heap. */
[[nodiscard]] inline tr::view::view_t own(std::span<const std::byte> b) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(b.size());
    if (!seg) return {};
    std::memcpy(seg->bytes.data(), b.data(), b.size());
    return tr::view::view_t::over(std::move(seg));
}

/** @brief A VALUE TLV of @p n bytes, every one @p fill, appended to @p out. */
[[nodiscard]] inline bool value_of(bytes_t& out, std::size_t n, std::uint8_t fill) {
    bytes_t payload(tr::mem::heap_source());
    if (!payload.resize_for_overwrite(n)) return false;
    std::memset(payload.data(), fill, n);
    return tr::wire::emit_tlv(out, tr::wire::type_t::VALUE, {}, tr::mem::as_span(payload));
}

/** @brief What a field-write request asks for. */
enum class request_t : std::uint8_t {
    FIELD_WRITE, /**< @brief `WRITE /dev/ctl :settings.app.kp`, acknowledged. */
    VALUE_WRITE, /**< @brief `WRITE /dev/ctl`, acknowledged: no selector. */
    FIELD_NOACK, /**< @brief The field write with an empty `src`: no acknowledgement. */
    FIELD_READ,  /**< @brief `READ /dev/ctl :settings.app.kp`. */
};

/**
 * @brief `FWD{ op, dst=/dev/ctl, [FIELD settings.app.kp], src=client/q1, [VALUE] }`, the
 *        payload @p n bytes of @p fill; children in wire order.
 */
[[nodiscard]] inline bool field_request(bytes_t& out, request_t kind, std::size_t n,
                                        std::uint8_t fill = 0xAB) {
    const bool read = kind == request_t::FIELD_READ;
    bytes_t dst(tr::mem::heap_source()), names(tr::mem::heap_source()), src(tr::mem::heap_source()),
        body(tr::mem::heap_source());
    const std::byte op{
        static_cast<std::uint8_t>(read ? tr::graph::fwd_op_t::READ : tr::graph::fwd_op_t::WRITE)};
    const bool acked = kind != request_t::FIELD_NOACK;
    const bool field = kind != request_t::VALUE_WRITE;
    return tr::wire::emit_path_segment(dst, "dev") && tr::wire::emit_path_segment(dst, "ctl") &&
           tr::wire::emit_name(names, "settings") && tr::wire::emit_name(names, "app") &&
           tr::wire::emit_name(names, "kp") &&
           (!acked || (tr::wire::emit_path_segment(src, "client") &&
                       tr::wire::emit_path_segment(src, "q1"))) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, {},
                              std::span<const std::byte>(&op, 1)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, tr::mem::as_span(dst)) &&
           (!field || tr::wire::emit_tlv(body, tr::wire::type_t::FIELD, {.pl = true},
                                         tr::mem::as_span(names))) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, tr::mem::as_span(src)) &&
           (read || value_of(body, n, fill)) &&
           tr::wire::emit_tlv(out, tr::wire::type_t::FWD, {.pl = true}, tr::mem::as_span(body));
}

/** @brief `FWD{ op=WRITE, dst=PATH(dst_body), src=client/q1, VALUE of @p n bytes of @p fill }`. */
[[nodiscard]] inline bool write_request(bytes_t& out, std::span<const std::byte> dst_body,
                                        std::size_t n, std::uint8_t fill = 0xAB) {
    bytes_t src(tr::mem::heap_source()), body(tr::mem::heap_source());
    const std::byte op{static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE)};
    return tr::wire::emit_path_segment(src, "client") && tr::wire::emit_path_segment(src, "q1") &&
           tr::wire::emit_tlv(body, tr::wire::type_t::VALUE, {},
                              std::span<const std::byte>(&op, 1)) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, dst_body) &&
           tr::wire::emit_tlv(body, tr::wire::type_t::PATH, {}, tr::mem::as_span(src)) &&
           value_of(body, n, fill) &&
           tr::wire::emit_tlv(out, tr::wire::type_t::FWD, {.pl = true}, tr::mem::as_span(body));
}

/** @brief How a reply write read: not one, a result, or an `ERROR` and its code. */
struct reply_read_t {
    /** @brief -1: not a reply write; 0: a result; 1: an `ERROR`. */
    int kind = -1;
    std::uint16_t code = 0;         /**< @brief `ERROR{code}`'s code; 0 for a result. */
    std::span<const std::byte> rev; /**< @brief Its `PATH_REF_REVERSE` child's body. */

    /** @brief Whether the reply carries a result. */
    [[nodiscard]] bool result() const noexcept { return kind == 0; }
};

/**
 * @brief Read @p reply as a reply write (RFC-0030 §8.3): `op=WRITE`, the `dst`, the empty `src`,
 *        then one payload TLV and a `PATH_REF_REVERSE` child, in either order (a child is told by
 *        its type). An error's payload is a top-level `ERROR{ VALUE u16 code }`.
 */
[[nodiscard]] inline reply_read_t read_reply(std::span<const std::byte> reply) {
    reply_read_t out;
    const auto root = tr::wire::tlv_node_t::over(reply, tr::mem::heap_source());
    if (!root) return out;
    std::size_t i = 0;
    bool shape = true;
    int kind = 0;
    for (const tr::wire::tlv_node_t k : root->children()) {
        const auto p = k.payload();
        const bool rev = k.type() == tr::wire::type_t::PATH_REF_REVERSE;
        if (i == 0)
            shape = p.size() == 1 && std::to_integer<std::uint8_t>(p[0]) ==
                                         static_cast<std::uint8_t>(tr::graph::fwd_op_t::WRITE);
        if (i == 2) shape = shape && k.type() == tr::wire::type_t::PATH && p.empty();
        if (i >= 3 && rev) out.rev = p;
        if (i >= 3 && k.type() == tr::wire::type_t::ERROR) {
            kind = 1;
            for (const tr::wire::tlv_node_t code : k.children())
                if (code.payload().size() == 2)
                    out.code = static_cast<std::uint16_t>(
                        std::to_integer<std::uint16_t>(code.payload()[0]) |
                        std::to_integer<std::uint16_t>(code.payload()[1]) << 8);
        }
        ++i;
    }
    if (shape && i == 5) out.kind = kind;
    return out;
}

/** @brief The PAIR a result acknowledgement's reverse child names, when it names exactly one. */
[[nodiscard]] inline std::optional<tr::wire::path_pair_t> acked_pair(
    std::span<const std::byte> reply) {
    const reply_read_t r = read_reply(reply);
    if (!r.result() || r.rev.size() != tr::wire::kPathPairRecordBytes) return std::nullopt;
    return tr::wire::path_pair_at(r.rev, 0);
}

/** @brief The `-acl` rows' subject lookup: the caller's own bytes are its token. */
[[nodiscard]] inline std::expected<void, tr::wire::err_t> caller_bytes(std::string_view caller,
                                                                       bytes_t& out) {
    if (!out.append(reinterpret_cast<const std::byte*>(caller.data()), caller.size()))
        return std::unexpected(tr::wire::err_t::ACCESS_DENIED);
    return {};
}

/** @brief Store one non-inherited ALLOW of WRITE for the session on @p path's `:acl`. The
 *         caller installs the subject lookup. */
[[nodiscard]] inline bool grant_session(tr::graph::graph_t& g, std::string_view path) {
    const tr::graph::ace_t ace{
        .type = tr::graph::ace_type_t::ALLOW,
        .flags = 0,
        .subject = tr::graph::subject_of(kLink),
        .access_mask = static_cast<std::uint32_t>(tr::graph::acl_right_t::WRITE),
        .expires_ns = 0};
    bytes_t acl(tr::mem::heap_source());
    if (!tr::graph::encode_acl(std::span<const tr::graph::ace_t>(&ace, 1), acl)) return false;
    return g.write(tr::graph::path_t(std::string(path) + ":acl"), own(tr::mem::as_span(acl)))
        .has_value();
}

/** @brief Declare `/dev/ctl` with one read-write application field `kp` on @p g. */
[[nodiscard]] inline bool declare_target(tr::graph::graph_t& g) {
    const auto v = g.register_vertex(tr::graph::path_t(kTarget), tr::graph::role_t::STORED_VALUE);
    return g
        .set_policy(v, {.app_fields =
                            tr::graph::app_fields_decl_t{
                                {.name = "kp", .access = tr::graph::app_access_t::RW}}})
        .has_value();
}

/** @brief True when @p path holds at least @p n bytes ending in @p fill; @p backpressure is set
 *         when the read was refused for want of memory. */
[[nodiscard]] inline bool holds(const tr::graph::graph_t& g, std::string_view path, std::size_t n,
                                std::uint8_t fill, bool* backpressure = nullptr) {
    const auto held = g.read(tr::graph::path_t(path));
    if (!held && backpressure != nullptr && held.error() == tr::graph::status_t::BACKPRESSURE)
        *backpressure = true;
    if (!held) return false;
    const tr::view::view_t flat = held->get()->flatten();
    return flat.bytes().size() >= n && flat.bytes().back() == std::byte{fill};
}

}  // namespace tr::bench::session
