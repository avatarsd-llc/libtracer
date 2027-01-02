/**
 * @file
 * @brief ADR-0043 Phase B — webtransport_transport_t tests (a consumer of the separate
 *        libtracer_webtransport module target; configured only with LIBTRACER_WITH_QUIC).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Self-contained end-to-end coverage WITHOUT a browser: the module's DIAL mode
 * implements the client half of the minimal H3 handshake, so a C++
 * WebTransport client establishes a real session (SETTINGS exchange, extended
 * CONNECT, 200, the 0x41 frame channel) against the C++ server over localhost
 * and runs the FWD READ round-trip. The module-private H3/QPACK subset
 * (src/wt_h3.hpp) is additionally pinned against RFC vectors — including the
 * RFC 7541 Huffman examples, since our own encoder never emits Huffman (a
 * browser's does). Run under TSan (setarch -R) and ASan+UBSan.
 *
 * The well-behaved DIAL client cannot express a MISBEHAVING peer, so the
 * classifier's two contracts get a raw msquic H3 client of their own
 * (raw_wt_client_t): #919's three 0x41-adoption guards (session-gated,
 * id-checked, single) and #920's unknown/GREASE frame skip.
 */

#include <msquic.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "../../quic/tests/reaccept_cycles.hpp"
#include "../src/wt_h3.hpp"
#include "ctor_egress.hpp"
#include "factory_refusal.hpp"
#include "fwd_frame_builder.hpp"
#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/tlv_emit.hpp"
#include "libtracer/platform/router_release.hpp"
#include "libtracer/platform/wait.hpp"
#include "libtracer/tracer.hpp"
#include "libtracer/webtransport/transport_webtransport.hpp"
#include "link_edge_log.hpp"
#include "link_teardown_table.hpp"
#include "raw_wt_client.hpp"
#include "test_support.hpp"
#include "tlv_tree.hpp"  // host-only owning tree (#1829)
#include "transport_vertex_test_access.hpp"

namespace {

/** @brief The session's `:path` as a string (the transport writes it into a caller buffer). */
std::string path_of(const tr::net::webtransport_transport_t& t) {
    std::array<char, 512> buf{};
    const std::size_t n = t.session_path(buf);
    return std::string(buf.data(), std::min(n, buf.size()));
}

static_assert(!tr::graph::default_config_t::kAllowInsecureTls,
              "the shipped default must refuse the SPEC `insecure` key");

using namespace std::chrono_literals;
using tr::graph::graph_t;
using tr::graph::path_t;
using tr::graph::role_t;
using tr::net::webtransport_dial_tls_t;
using tr::net::webtransport_transport_t;
using tr::view::view_t;
using tr::wire::opt_t;
using tr::wire::type_t;

using tr::testing::check;
using tr::testing::frame_sink_t;
// The raw msquic H3 client below crosses the same non-TSan-instrumented library boundary
// transport_webtransport.cpp does: restate msquic's StreamSend -> SEND_COMPLETE and
// callback-serialization happens-before edges for TSan (the matching annotations and their
// rationale are in src/msquic_endpoint.hpp). No-ops outside a TSan build.
using tr::testing::tsan_acquire;
using tr::testing::tsan_cb_guard_t;
using tr::testing::tsan_release;

// The raw peer and the byte builders its vectors are written in (raw_wt_client.hpp — shared
// with the out-of-process driver, #1182).
using tr::testing::wt::connect_frame;
using tr::testing::wt::grease_frame;
using tr::testing::wt::grease_type;
using tr::testing::wt::payload;
using tr::testing::wt::raw_wt_client_t;
using tr::testing::wt::record;
using tr::testing::wt::wt_preamble;

/** @brief Dev cert paths — generated once in main() by tools/gen-dev-cert.sh. */
std::string g_cert;
std::string g_key;
/** @brief A SECOND, unrelated self-signed certificate — never served by anything.
 *         The wrong-CA-bundle vector that proves the `ca` config key is genuinely
 *         consulted rather than merely accepted and ignored (#918). */
std::string g_other_cert;
/**
 * @brief The app's TLS profile table the SPEC-driven tests register their factory with:
 *        `dev` trusts and serves the dev pair, `wrongca` trusts only the unrelated
 *        certificate. Filled in main() once the files exist; the views point into the
 *        path globals above, which outlive every transport.
 */
std::array<tr::net::tls_profile_t, 2> g_profiles{};

webtransport_dial_tls_t dev_tls() {
    return webtransport_dial_tls_t{.ca_file = {}, .insecure_no_verify = true};
}

/**
 * @brief Block until @p t reports its session up, or the budget expires.
 *
 * A dial returns before its handshake (#2306), so a test that drives a dialed
 * session awaits it here first, from the test's own clock.
 */
[[nodiscard]] bool wait_session(const webtransport_transport_t& t,
                                std::chrono::milliseconds budget = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!t.session_up()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

/** @brief The SPEC-created WebTransport link named @p name, or null. */
[[nodiscard]] webtransport_transport_t* wt_link(tr::net::transport_vertex_t& net,
                                                std::string_view name) {
    return dynamic_cast<webtransport_transport_t*>(tr::testing::link_of(net, name));
}

/** @brief The SPEC-created link named @p name exists and its session comes up. */
[[nodiscard]] bool comes_up(tr::net::transport_vertex_t& net, std::string_view name) {
    const webtransport_transport_t* const l = wt_link(net, name);
    return l != nullptr && wait_session(*l);
}

/** @brief Poll until @p t's dial has ended (its handshake refused, #2306), or the budget
 *         expires. */
[[nodiscard]] bool wait_ended(const webtransport_transport_t& t,
                              std::chrono::milliseconds budget = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (!t.dial_ended() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    return t.dial_ended();
}

/** @brief The SPEC-created link named @p name exists, and its dial ended without a session. */
[[nodiscard]] bool stays_down(tr::net::transport_vertex_t& net, std::string_view name) {
    const webtransport_transport_t* const l = wt_link(net, name);
    return l != nullptr && wait_ended(*l) && !l->session_up();
}

std::vector<std::byte> test_frame(std::size_t len, std::uint8_t seed) {
    std::vector<std::byte> f(len);
    for (std::size_t i = 0; i < len; ++i) f[i] = static_cast<std::byte>(seed + i);
    return f;
}

std::vector<std::uint8_t> from_hex(std::string_view hex) {
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const auto nib = [](char c) -> std::uint8_t {
            if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
            return static_cast<std::uint8_t>(c - 'a' + 10);
        };
        out.push_back(static_cast<std::uint8_t>((nib(hex[i]) << 4) | nib(hex[i + 1])));
    }
    return out;
}

// ---- the module-private H3/QPACK subset, pinned against RFC vectors ----

void test_wt_h3_varint() {
    std::printf("wt_h3 — QUIC varint codec (RFC 9000 §16 round-trips):\n");
    bool ok = true;
    for (const std::uint64_t v :
         {std::uint64_t{0}, std::uint64_t{63}, std::uint64_t{64}, std::uint64_t{16'383},
          std::uint64_t{16'384}, std::uint64_t{0x2b603742}, std::uint64_t{0xc671706a},
          std::uint64_t{0x3fff'ffff'ffff'ffff}}) {
        std::vector<std::uint8_t> buf;
        tr::net::wt_h3::append_varint(buf, v);
        const auto r = tr::net::wt_h3::read_varint(buf);
        if (!r || r->value != v || r->consumed != buf.size()) ok = false;
    }
    check(ok, "varints round-trip across all four length classes");
    // RFC 9000 Appendix A.1 example: 0x9d7f3e7d decodes to 494878333.
    const auto rfc = from_hex("9d7f3e7d");
    const auto r = tr::net::wt_h3::read_varint(rfc);
    check(r && r->value == 494878333 && r->consumed == 4, "RFC 9000 A.1 vector decodes");
    check(!tr::net::wt_h3::read_varint(std::span<const std::uint8_t>(rfc).first(2)),
          "a truncated varint reports need-more");
}

void test_wt_h3_huffman() {
    std::printf("wt_h3 — Huffman decoding (RFC 7541 Appendix C vectors):\n");
    const auto dec = [](std::string_view hex) {
        const auto bytes = from_hex(hex);
        std::string out(tr::net::wt_h3::huffman_max_decoded(bytes.size()), '\0');
        const auto n =
            tr::net::wt_h3::huffman_decode_into(bytes, std::span<char>(out.data(), out.size()));
        if (!n) return std::optional<std::string>{};
        out.resize(*n);
        return std::optional<std::string>{out};
    };
    const auto v1 = dec("f1e3c2e5f23a6ba0ab90f4ff");
    check(v1 && *v1 == "www.example.com", "C.4.1: 'www.example.com'");
    const auto v2 = dec("a8eb10649cbf");
    check(v2 && *v2 == "no-cache", "C.4.2: 'no-cache'");
    const auto v3 = dec("25a849e95ba97d7f");
    check(v3 && *v3 == "custom-key", "C.4.3: 'custom-key'");
    const auto v4 = dec("25a849e95bb8e8b4bf");
    check(v4 && *v4 == "custom-value", "C.4.3: 'custom-value'");
    const auto bad = dec("25a849e95bb8e8b4b0");  // broken padding (not an EOS prefix)
    check(!bad, "invalid padding is rejected");
}

void test_wt_h3_field_sections() {
    std::printf("wt_h3 — QPACK static-subset field sections:\n");
    // Our own extended CONNECT encoding decodes back to its five pseudo-headers.
    tr::net::wt_h3::field_section_t store;
    std::vector<std::uint8_t> req;
    tr::net::wt_h3::encode_connect_field_section(req, "robot.local:4433", "/");
    const auto hdrs = tr::net::wt_h3::decode_field_section(req, store);
    bool ok = hdrs.has_value();
    std::string method, scheme, authority, path, protocol;
    if (ok) {
        for (const auto& h : *hdrs) {
            if (h.name == ":method") method = h.value;
            if (h.name == ":scheme") scheme = h.value;
            if (h.name == ":authority") authority = h.value;
            if (h.name == ":path") path = h.value;
            if (h.name == ":protocol") protocol = h.value;
        }
    }
    check(ok && method == "CONNECT" && protocol == "webtransport" && scheme == "https" &&
              authority == "robot.local:4433" && path == "/",
          "encode_connect_field_section round-trips through the decoder");

    // A Huffman-encoded literal-name field line (what a browser emits), built
    // from the RFC 7541 C.4.3 vectors: custom-key: custom-value.
    std::vector<std::uint8_t> sec{0x00, 0x00};
    sec.push_back(0x2f);  // 001 N=0 H=1, 3-bit len prefix saturated (7)
    sec.push_back(0x01);  // + 1 => name length 8 (Huffman bytes)
    const auto hk = from_hex("25a849e95ba97d7f");
    sec.insert(sec.end(), hk.begin(), hk.end());
    sec.push_back(0x89);  // value: H=1, length 9
    const auto hv = from_hex("25a849e95bb8e8b4bf");
    sec.insert(sec.end(), hv.begin(), hv.end());
    tr::net::wt_h3::field_section_t lit_store;
    const auto lit = tr::net::wt_h3::decode_field_section(sec, lit_store);
    check(lit && lit->size() == 1 && (*lit)[0].name == "custom-key" &&
              (*lit)[0].value == "custom-value",
          "a Huffman literal-name field line (browser shape) decodes");
    // #1305 — the decode is NON-OWNING: a Huffman literal views the store's
    // scratch, a raw literal the input buffer itself.
    check((*lit)[0].name.data() >= lit_store.scratch.data() &&
              (*lit)[0].name.data() < lit_store.scratch.data() + lit_store.scratch.size(),
          "a Huffman literal name views the caller's scratch, not the heap");
    std::string_view raw_authority;
    if (hdrs) {
        for (const auto& h : *hdrs)
            if (h.name == ":authority") raw_authority = h.value;
    }
    check(raw_authority.data() >= reinterpret_cast<const char*>(req.data()) &&
              raw_authority.data() < reinterpret_cast<const char*>(req.data() + req.size()),
          "a raw literal value views the caller's input buffer");

    // The 200 response section decodes to :status 200.
    const auto resp_bytes = tr::net::wt_h3::encode_status_200_field_section();
    tr::net::wt_h3::field_section_t resp_store;
    const auto resp = tr::net::wt_h3::decode_field_section(resp_bytes, resp_store);
    check(resp && resp->size() == 1 && (*resp)[0].name == ":status" && (*resp)[0].value == "200",
          "the 200 response section decodes to :status=200");

    // Dynamic-table use (Required Insert Count != 0) is out of subset.
    const std::array<std::uint8_t, 3> dyn{0x02, 0x00, 0xc1};
    check(!tr::net::wt_h3::decode_field_section(dyn, store),
          "RIC != 0 (dynamic table) is rejected");

    // A Huffman literal larger than the scratch is refused, not amplified.
    {
        std::vector<std::uint8_t> big{0x00, 0x00};
        const std::size_t huff_len = tr::net::wt_h3::kMaxFieldSectionScratch;
        // 001 N=0 H=1 + a 3-bit-prefix length: a literal NAME, Huffman-coded.
        tr::net::wt_h3::detail::append_prefixed_int(big, huff_len, 3, 0x28);
        // All-zero bits: '0' is a 5-bit code, so this is the widest expansion.
        big.insert(big.end(), huff_len, 0x00);
        check(!tr::net::wt_h3::decode_field_section(big, store),
              "a Huffman literal past the scratch ceiling is refused");
    }

    // #1305 — the header-count ceiling. One-byte Indexed Field Lines are the
    // cheapest input per element, so the BYTE cap on a field section does not
    // bound the decoder's cost; the element ceiling does.
    const auto indexed_lines = [](std::size_t n) {
        std::vector<std::uint8_t> s{0x00, 0x00};
        for (std::size_t i = 0; i < n; ++i)
            s.push_back(static_cast<std::uint8_t>(0xc0 | 15));  // :method: CONNECT
        return s;
    };
    const auto exactly = indexed_lines(tr::net::wt_h3::kMaxFieldSectionHeaders);
    const auto at_ceiling = tr::net::wt_h3::decode_field_section(exactly, store);
    check(at_ceiling && at_ceiling->size() == tr::net::wt_h3::kMaxFieldSectionHeaders,
          "a section exactly at the header ceiling still decodes");
    const auto one_over = indexed_lines(tr::net::wt_h3::kMaxFieldSectionHeaders + 1);
    check(!tr::net::wt_h3::decode_field_section(one_over, store),
          "one field line past the ceiling is refused");
    const auto flood = indexed_lines(16'000);
    check(!tr::net::wt_h3::decode_field_section(flood, store),
          "16 KiB of one-byte indexed lines is refused, not amplified");
}

// ---- end-to-end: the C++ WebTransport client against the C++ server ----

void test_session_and_raw_duplex() {
    std::printf("WebTransport — session establishment + raw frames both ways:\n");
    // Sinks + named receiver lambdas BEFORE the transports: the slot binds the
    // callable by address, and the transport dtor drains msquic callbacks.
    frame_sink_t at_listener, at_dialer;
    auto listener_rx = [&](std::span<const std::byte> f) { at_listener.push(f); };
    auto dialer_rx = [&](std::span<const std::byte> f) { at_dialer.push(f); };
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    check(listener.ok(), "listener started (ALPN h3, ephemeral port, dev cert)");
    webtransport_transport_t dialer("127.0.0.1", listener.local_port(), "/", dev_tls());
    check(wait_session(dialer), "the dialed session comes up");
    check(dialer.ok(), "the dial started (it returns before its handshake, #2306)");
    check(wait_session(dialer), "dialer reports the WebTransport session up (200 received)");
    check(dialer.link_up(), "dialer reports link up (CONNECTED)");

    // The server flips session_up when it validates the CONNECT — await it.
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!listener.session_up() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    check(listener.session_up(), "server reports the session up (CONNECT validated, 200 sent)");

    listener.set_receiver(listener_rx);
    dialer.set_receiver(dialer_rx);
    dialer.start_receiving();

    const auto f1 = test_frame(5, 0x10);
    dialer.send(f1);
    check(at_listener.wait_for_count(1, 3000ms), "dialer->listener frame received");
    check(at_listener.count() == 1 && at_listener.at(0) == f1, "received bytes are identical");

    const auto f2 = test_frame(9, 0x40);
    listener.send(f2);
    check(at_dialer.wait_for_count(1, 3000ms), "listener->dialer frame received");
    check(at_dialer.count() == 1 && at_dialer.at(0) == f2, "reply bytes are identical");
}

/**
 * @brief #2835 — the link is up once its SESSION is, and the notifier says so then: a
 *        listener reads up, then down when its peer leaves, agreeing with `link_up()` at
 *        each edge.
 */
void test_up_at_every_session() {
    std::printf("WebTransport — the link-state notifier reports an up at every session (#2835):\n");
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    check(listener.ok(), "listener started");
    const tr::testing::link_edge_log_t log(listener);
    {
        webtransport_transport_t first("127.0.0.1", listener.local_port(), "/", dev_tls());
        const tr::testing::link_edge_log_t dial_log(first);
        check(wait_session(first) && log.wait_for("U", 3000ms),
              "the listener's first session is one up, and link_up() agrees");
        // The dial returns before its handshake (#2306); a missed up is not replayed.
        const std::string d = dial_log.seq();
        check(d == "U" || (d.empty() && first.link_up()),
              "the dialer's session is its one up, when its notifier was in place for it");
    }
    // The dialer's teardown aborts the frame stream before its connection closes; the
    // listener reports the down on that loss, without waiting for a close that a peer
    // closing at once may never send.
    check(log.wait_for("UD", 5000ms) && !listener.link_up(), "the peer leaving is one down");
}

/** @brief #3031: a listener whose session left accepts the next one, one up for each. */
void test_reaccept() {
    std::printf("WebTransport — a listener re-accepts after each session leaves (#3031):\n");
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    check(listener.ok(), "listener started");
    tr::testing::check_reaccept(listener, [&](std::optional<webtransport_transport_t>& link) {
        link.emplace("127.0.0.1", listener.local_port(), "/", dev_tls());
    });
}

void test_big_frame_chunking() {
    std::printf("WebTransport — a big frame arrives through many RECEIVE chunks:\n");
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    listener.set_receiver(rx);
    webtransport_transport_t dialer("127.0.0.1", listener.local_port(), "/", dev_tls());
    check(wait_session(dialer), "the dialed session comes up");

    const auto small1 = test_frame(3, 0x07);
    const auto big = test_frame(300 * 1024, 0x11);
    const auto small2 = test_frame(11, 0xC0);
    dialer.send(small1);
    dialer.send(big);
    dialer.send(small2);

    check(sink.wait_for_count(3, 5000ms), "all three frames delivered");
    check(sink.count() == 3 && sink.at(0) == small1, "small frame before the big one intact");
    check(sink.count() == 3 && sink.at(1) == big, "300 KiB frame byte-identical (reassembled)");
    check(sink.count() == 3 && sink.at(2) == small2, "small frame after the big one intact");
}

/**
 * @brief Both send overloads produce the SAME on-wire record (#890).
 *
 * `send(span)` and `send(iov)` differ only in how they FILL the one owned send
 * buffer — the length prefix, the locked frame-stream read and the
 * ownership-transfer hand-off to msquic are one shared submit path
 * (msquic_endpoint_t::submit_frame / ::submit). This pins that: the same
 * payload delivered whole and delivered as three gathered spans must arrive as
 * two byte-identical frames, so a prefix or gather-offset that only one
 * overload got right cannot pass. quic_test covers the gather for the `quic`
 * kind; the `webtransport` kind had no iov coverage at all.
 */
void test_send_overload_parity() {
    std::printf("WebTransport — span and scatter-gather sends agree on the wire:\n");
    frame_sink_t sink;
    auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    listener.set_receiver(rx);
    webtransport_transport_t dialer("127.0.0.1", listener.local_port(), "/", dev_tls());
    check(wait_session(dialer), "the dialed session comes up");

    // One 9-byte payload, sent twice: whole, then split 2 + 0 + 7 (the empty
    // span is skipped by the gather, never by the length).
    const auto whole = test_frame(9, 0x30);
    const std::span<const std::byte> p0(whole.data(), 2);
    const std::span<const std::byte> p1(whole.data() + 2, 0);
    const std::span<const std::byte> p2(whole.data() + 2, 7);
    const std::array<std::span<const std::byte>, 3> iov{p0, p1, p2};

    dialer.send(whole);
    check(sink.wait_for_count(1, 3000ms), "the single-span frame arrived");
    dialer.send(std::span<const std::span<const std::byte>>(iov));
    check(sink.wait_for_count(2, 3000ms), "the gathered frame arrived");
    check(sink.count() == 2 && sink.at(0) == whole,
          "single-span send delivers the payload byte-identically");
    check(sink.count() == 2 && sink.at(1) == whole,
          "gathered send delivers the SAME payload byte-identically");
    check(sink.count() == 2 && sink.at(0) == sink.at(1),
          "both overloads framed the record identically");
    check(listener.drop_stats().malformed_rx == 0 && listener.drop_stats().dropped_rx == 0,
          "neither record desynced the length-prefix reassembler");
    // The counting half of #932 that a peerless link cannot show: a send that
    // REACHED the wire must not count. Both overloads delivered above, so an
    // over-counting egress is caught here rather than inflating the metric.
    check(dialer.drop_stats().dropped_tx == 0,
          "a delivered send counts no TX drop, on either overload");
}

/**
 * @brief WebTransport's egress shed counter (#932) — the same shed classes as the
 *        QUIC transport, since both derive the counting from `msquic_endpoint_t`.
 *
 * Driven WITHOUT a peer so neither assertion depends on handshake timing; the
 * paired positive (a delivered send counts nothing) is asserted in
 * @ref test_send_overload_parity.
 */
void test_tx_drop_counters() {
    std::printf("WebTransport — outbound sheds are counted (#932):\n");
    webtransport_transport_t idle(std::uint16_t{0}, g_cert, g_key);
    check(idle.drop_stats().dropped_tx == 0, "a fresh link has shed nothing");

    const auto small = test_frame(4, 0x41);
    idle.send(small);
    check(idle.drop_stats().dropped_tx == 1, "a send with no peer session counted one TX drop");

    std::vector<std::byte> huge(webtransport_transport_t::kMaxFrame + 1, std::byte{0xCD});
    idle.send(std::span<const std::byte>(huge));
    check(idle.drop_stats().dropped_tx == 2, "an oversize frame counted a TX drop");

    const tr::net::transport_t& generic = idle;
    check(generic.drop_stats().dropped_tx == 2,
          "drop_stats() reports the TX drops, not a hardcoded zero");
}

// A heap-delegating backend that RECORDS every segment it hands out (segment
// identity) and can FAIL its first `fail_first` allocations (backpressure).
class recording_backend_t final : public tr::mem::mem_backend_t {
   public:
    explicit recording_backend_t(int fail_first = 0)
        : mem_backend_t("rec_heap"), fail_remaining_(fail_first) {}

    tr::view::segment_t* alloc(std::size_t size,
                               tr::mem::alloc_hint_t hint = tr::mem::alloc_hint_t::NONE) override {
        if (fail_remaining_.fetch_sub(1, std::memory_order_relaxed) > 0) return nullptr;
        tr::view::segment_t* const seg = tr::mem::heap_backend().alloc(size, hint);
        if (seg != nullptr) {
            const std::lock_guard lock(m_);
            segments_.push_back(seg);
        }
        return seg;
    }
    void destroy(tr::view::segment_t* seg) noexcept override {
        tr::mem::heap_backend().destroy(seg);
    }

    [[nodiscard]] std::vector<tr::view::segment_t*> segments() const {
        const std::lock_guard lock(m_);
        return segments_;
    }

   private:
    std::atomic<int> fail_remaining_;
    mutable std::mutex m_;
    std::vector<tr::view::segment_t*> segments_;
};

// ADR-0042 — owning view delivery over the WebTransport frame stream, plus the
// backpressure drain (framing sync survives an exhausted backend).
void test_view_delivery_and_backpressure() {
    std::printf("WebTransport — owning view delivery (ADR-0042) + backpressure drain:\n");
    recording_backend_t rec;
    std::promise<tr::view::view_t> got;
    auto fut = got.get_future();
    auto rope_rx = [&](tr::view::rope_t f) {
        if (f.link_count() == 1) got.set_value(f.links()[0]);  // single-link: the trivial rope
    };
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key, {.memory = {.rx = &rec}});
    check(listener.delivers_ropes(), "webtransport_transport_t::delivers_ropes() is true");
    webtransport_transport_t dialer("127.0.0.1", listener.local_port(), "/", dev_tls());
    check(wait_session(dialer), "the dialed session comes up");

    listener.set_rope_receiver(rope_rx);

    const auto frame = test_frame(48, 0x21);
    dialer.send(frame);
    const bool arrived = fut.wait_for(3s) == std::future_status::ready;
    check(arrived, "owning frame received on the peer");
    if (arrived) {
        const tr::view::view_t v = fut.get();
        check(static_cast<bool>(v.owner), "frame view OWNS a refcounted segment");
        const auto bytes = v.bytes();
        check(bytes.size() == frame.size() &&
                  std::memcmp(bytes.data(), frame.data(), frame.size()) == 0,
              "owning frame bytes are identical");
        const auto segs = rec.segments();
        check(!segs.empty() && v.owner.get() == segs.front(),
              "the frame segment IS the backend's segment (one copy off the msquic chunks)");
        check(v.owner && v.owner->bytes.size() == frame.size(),
              "the segment was allocated at exactly the frame length");
    }
    check(listener.drop_stats().dropped_rx == 0, "no backpressure drops on the healthy backend");

    // Backpressure: the first two allocations fail; the third frame delivers.
    recording_backend_t starved(2);
    frame_sink_t sink;
    auto rope_rx2 = [&](tr::view::rope_t f) { sink.push(f.links()[0].bytes()); };
    webtransport_transport_t listener2(std::uint16_t{0}, g_cert, g_key,
                                       {.memory = {.rx = &starved}});
    listener2.set_rope_receiver(rope_rx2);
    webtransport_transport_t dialer2("127.0.0.1", listener2.local_port(), "/", dev_tls());
    check(wait_session(dialer2), "the dialed session comes up");
    const auto d1 = test_frame(8192, 0x01);
    const auto d2 = test_frame(16, 0x50);
    const auto d3 = test_frame(24, 0xA0);
    dialer2.send(d1);
    dialer2.send(d2);
    dialer2.send(d3);
    check(sink.wait_for_count(1, 4000ms), "the third frame still delivers after two drops");
    check(listener2.drop_stats().dropped_rx == 2,
          "both exhausted frames counted as backpressure drops");
    check(sink.count() == 1 && sink.at(0) == d3,
          "framing sync survived the drained frames (byte-identical delivery)");
    check(listener2.drop_stats().malformed_rx == 0,
          "no malformed prefixes — the stream never desynced");
}

// FWD{ op=READ, dst, src } — a remote read whose REPLY source-routes back.
std::vector<std::byte> fwd_read(std::initializer_list<std::string_view> dst,
                                std::initializer_list<std::string_view> src) {
    return tr::testing::b_fwd(tr::graph::fwd_op_t::READ, tr::testing::b_path(dst),
                              tr::testing::b_path(src));
}

view_t owned(std::span<const std::byte> bytes) {
    tr::view::segment_ptr_t seg = tr::view::heap_alloc(bytes.size());
    if (!bytes.empty()) std::memcpy(seg->bytes.data(), bytes.data(), bytes.size());
    return view_t::over(std::move(seg));
}

// The #92 shape, kept entirely in C++: a WebTransport CLIENT reaches a node's
// graph — FWD{READ dst=/b/temp} crosses the session's frame stream to B's
// terminus and the FWD{REPLY} source-routes back over the same session.
void test_fwd_read_round_trip() {
    std::printf("Two nodes over WebTransport — FWD READ round-trip (the #92 shape):\n");
    graph_t node_a, node_b;
    tr::platform::released_router_t router_a(node_a);
    tr::platform::released_router_t router_b(node_b);
    // A's reply sink, declared BEFORE the transports and therefore destroyed AFTER them
    // (#1489). The router-vs-transport half of the contract was already documented here;
    // the SINK half was not. msquic's callback thread lives inside `ta`, and only
    // `~webtransport_transport_t` drains it — so a promise declared "just above first
    // use" would have its shared state freed while a late or duplicate reply could still
    // be mid-`set_value`. `test_view_delivery_and_backpressure` already gets this right.
    std::promise<std::vector<std::byte>> got;
    auto fut = got.get_future();

    // Transports AFTER the routers (destruct first — drain msquic callbacks
    // before the routers die), the quic_test declaration-order contract.
    webtransport_transport_t tb(std::uint16_t{0}, g_cert, g_key);  // B serves WebTransport
    webtransport_transport_t ta("127.0.0.1", tb.local_port(), "/", dev_tls());
    check(wait_session(ta), "the WebTransport session to B is up");

    (void)node_b.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
    std::vector<std::byte> tv;
    const std::byte tbyte{0x2A};
    tr::wire::emit_tlv(tv, type_t::VALUE, opt_t{}, std::span<const std::byte>(&tbyte, 1));
    (void)node_b.write(path_t("/sensor/temp"), owned(tv));

    router_a.attach_link("b", ta);
    router_b.attach_link("a", tb);
    ta.start_receiving();

    router_a.on_reply(
        [](void* ctx, const tr::view::rope_t& reply) {
            try {
                const tr::view::view_t mat = reply.materialize();
                const auto b = mat.bytes();
                static_cast<std::promise<std::vector<std::byte>>*>(ctx)->set_value(
                    std::vector<std::byte>(b.begin(), b.end()));
            } catch (...) {
            }
        },
        &got);

    router_a.on_frame("self", fwd_read({"b", "sensor", "temp"}, {"reply-ep"}));
    const bool replied = fut.wait_for(4s) == std::future_status::ready;
    check(replied, "the READ reached B over WebTransport and the REPLY returned");
    if (replied) {
        const std::vector<std::byte> reply_bytes = fut.get();  // owns; decode borrows
        const auto dec = tr::wire::decode(reply_bytes);
        bool has_value = false;
        if (dec && dec->type == type_t::FWD)
            for (const auto& c : dec->children)
                if (c.type == type_t::VALUE && c.payload.size() == 1 &&
                    c.payload[0] == std::byte{0x2A})
                    has_value = true;
        check(has_value, "the REPLY carries B's stored /sensor/temp value");
    }
}

/**
 * @brief SPEC{ NAME "name" <name>, SETTINGS "config"{ port, kind=webtransport
 *        [, addr] [, tls] [, insecure] [, path] } }, written to a module's creator
 *        endpoint.
 *
 * `kind = "webtransport"` bound into the library's public SPEC builder (#902), including the
 * `tls` profile name (the SPEC never carries a file path), the DIAL-side `insecure` (#918)
 * and the DIAL-side extended CONNECT `:path` (#1023). The role no longer travels in the
 * SPEC — the `/net/<module>/conn` segment the write addresses carries both kind and role.
 */
view_t wt_conn_spec(std::string_view name, std::uint16_t port, std::string_view addr = {},
                    std::string_view tls = {}, std::string_view hijack_tls = {},
                    std::optional<bool> insecure = std::nullopt, std::string_view wt_path = {}) {
    tr::net::conn_spec_t spec(name);
    spec.port(port).kind("webtransport");
    if (!addr.empty()) spec.addr(addr);
    // The kind-private keys go through the generic pair setters (ADR-0043 §5).
    if (!tls.empty()) spec.text("tls", tls);
    if (!hijack_tls.empty()) {
        // #927: a forward-compat pair a node that predates `hint` must skip WHOLE. Its
        // string VALUE spells `tls`, so an every-offset scan would re-read it as a key and
        // bind the FOLLOWING child as the profile name, last-match-wins overriding the
        // legitimate one above. Two ordinary pairs on the wire — the builder emits pairs,
        // so the vector is still expressible without a hand-rolled emit.
        spec.text("hint", "tls").text(hijack_tls, "pem");
    }
    if (insecure) spec.flag("insecure", *insecure);
    if (!wt_path.empty()) spec.text("path", wt_path);
    return spec.view();
}

void test_config_constructed_webtransport() {
    std::printf("Config-constructed endpoints: kind=webtransport from creator-endpoint SPECs:\n");
    graph_t node_a;
    graph_t node_b;
    tr::platform::released_router_t router_a(node_a);
    tr::platform::released_router_t router_b(node_b);
    tr::net::transport_vertex_t net_a(node_a, router_a);
    tr::net::transport_vertex_t net_b(node_b, router_b);
    // The module plugs into the catalog through the extension seam — the core
    // has no `webtransport` builtin.
    net_a.register_transport_type("webtransport",
                                  tr::net::webtransport_transport_factory(g_profiles));
    net_b.register_transport_type("webtransport",
                                  tr::net::webtransport_transport_factory(g_profiles));
    // ADR-0073 §4 (declared-only): the module names are minted HERE, by the application —
    // an external kind no longer inherits a library-derived "<kind>-client" name.
    (void)net_a.register_module("webtransport-client", "webtransport", tr::net::conn_role_t::DIAL);
    (void)net_b.register_module("webtransport-server", "webtransport",
                                tr::net::conn_role_t::LISTEN);

    // B: a webtransport LISTENER on an EPHEMERAL localhost port (#1362: `port = 0`
    // on a LISTEN SPEC means "let the OS grant one" — the 47xxx block sits inside
    // net.ipv4.ip_local_port_range, so a fixed literal races the kernel's ephemeral
    // allocator and loses at bind(2)), its dev cert/key handed in as the
    // kind-PRIVATE `cert`/`key` config keys.
    const auto wb =
        node_b.write(path_t("/net/webtransport-server/conn"), wt_conn_spec("a", 0, {}, "dev"));
    check(wb.has_value(), "B: SPEC{kind=webtransport, port, cert, key} constructs the listener");
    check(router_b.registry().by_name("net/webtransport-server/a") != nullptr,
          "B: the endpoint is wired into the router");
    // Read the granted port back off the owned link — the dialer below names it.
    auto* const srv_a = dynamic_cast<webtransport_transport_t*>(
        tr::testing::link_of(net_b, "net/webtransport-server/a"));
    check(srv_a != nullptr, "B: the SPEC-constructed listener is reachable via link_of");
    const std::uint16_t srv_port = (srv_a != nullptr) ? srv_a->local_port() : std::uint16_t{0};
    check(srv_port != 0, "B: the OS granted the ephemeral listener a port");

    // A missing cert/key on a webtransport LISTEN is a TYPE_MISMATCH. The refusal is
    // about the CREDENTIALS, not the port: `port = 0` has been the legal EPHEMERAL
    // spelling on a LISTEN since #1362.
    const auto bad = node_b.write(path_t("/net/webtransport-server/conn"), wt_conn_spec("bad", 0));
    check(!bad.has_value(), "B: a webtransport listener without cert/key fails creation");

    // #927 against the REAL `tls` read, over the REAL wire path (a creator-endpoint
    // SPEC → the module's factory). `parse_wt_config` kept a hand-rolled every-offset copy
    // of the SETTINGS walk after the other parsers moved to wire::config_reader_t. The
    // hijack target names no registered profile, so a listener that adopted it would be
    // refused; the observable is that the listener still comes up on the REAL profile.
    const auto hj = node_b.write(path_t("/net/webtransport-server/conn"),
                                 wt_conn_spec("hj", 0, {}, "dev", "nope"));
    check(hj.has_value(),
          "B: a forward-compat `hint=\"tls\"` pair does NOT re-point the profile (#927)");
    check(router_b.registry().by_name("net/webtransport-server/hj") != nullptr,
          "B: the hijack-vector listener is wired in — it serves the REAL dev profile");

    // A: a webtransport CLIENT dialing B — a session from config, awaited (#2306).
    // The dial VERIFIES B's certificate (#918): B serves the self-signed dev cert,
    // so this names that very file as its `ca` bundle. Without a trust key the
    // session would be refused — asserted in test_spec_dial_trust_keys.
    const auto wa = node_a.write(path_t("/net/webtransport-client/conn"),
                                 wt_conn_spec("b", srv_port, "127.0.0.1", "dev"));
    check(wa.has_value() && comes_up(net_a, "net/webtransport-client/b"),
          "A: SPEC{kind=webtransport, addr, port, ca} constructs the dialing endpoint");
    const auto s = net_a.settings_of("net/webtransport-client/b");
    check(
        s.has_value() && s->kind == "webtransport" && s->addr == "127.0.0.1" && s->port == srv_port,
        "A: the parsed :settings carry kind/addr/port");
}

/**
 * @brief #918 — the webtransport mirror of the quic trust-key gate.
 *
 * The listeners serve the self-signed dev certificate (it chains to nothing in
 * the system trust store), and every leg asserts the HANDSHAKE outcome, not a
 * round-tripped config value. Five listeners because a webtransport listener
 * holds ONE session at a time.
 */
void test_spec_dial_trust_keys() {
    std::printf("SPEC dial certificate validation (#918):\n");
    graph_t node_a;
    graph_t node_b;
    tr::platform::released_router_t router_a(node_a);
    tr::platform::released_router_t router_b(node_b);
    tr::net::transport_vertex_t net_a(node_a, router_a);
    tr::net::transport_vertex_t net_b(node_b, router_b);
    net_a.register_transport_type("webtransport",
                                  tr::net::webtransport_transport_factory(g_profiles));
    net_b.register_transport_type("webtransport",
                                  tr::net::webtransport_transport_factory(g_profiles));
    (void)net_a.register_module("webtransport-client", "webtransport", tr::net::conn_role_t::DIAL);
    (void)net_b.register_module("webtransport-server", "webtransport",
                                tr::net::conn_role_t::LISTEN);

    // Each listener binds EPHEMERALLY (#1362) and the dialer names the port the OS granted,
    // read back off the owned link — so no cross-file port constraint remains and two
    // concurrent copies of the binary cannot collide.
    bool listening = true;
    std::map<std::string_view, std::uint16_t> ports;
    for (const std::string_view nm : {"l1", "l2", "l3", "l4", "l5"}) {
        const auto w =
            node_b.write(path_t("/net/webtransport-server/conn"), wt_conn_spec(nm, 0, {}, "dev"));
        auto* const link = dynamic_cast<webtransport_transport_t*>(
            tr::testing::link_of(net_b, std::string("net/webtransport-server/").append(nm)));
        ports[nm] = (link != nullptr) ? link->local_port() : std::uint16_t{0};
        listening = listening && w.has_value() && ports[nm] != 0;
    }
    check(listening, "B: five self-signed dev-cert listeners are up on OS-granted ports");

    // 1. No trust key: verification is the default, the dev cert validates against
    //    nothing, the session is REFUSED. This write SUCCEEDED before the fix.
    const auto plain = node_a.write(path_t("/net/webtransport-client/conn"),
                                    wt_conn_spec("verify", ports["l1"], "127.0.0.1"));
    check(plain.has_value() && stays_down(net_a, "net/webtransport-client/verify"),
          "A: a SPEC dial carrying no trust key never comes up — the peer cert does not validate");

    // 2. `insecure = 1` — the DEV-ONLY opt-out. Honoured only on a build that binds
    //    config_t::kAllowInsecureTls; on the default build the SPEC is refused at creation
    //    with PERMISSION_DENIED and counted, never silently turned into a verifying dial.
    const std::uint64_t refused_before = tr::net::webtransport_insecure_refusals();
    const auto insec = node_a.write(path_t("/net/webtransport-client/conn"),
                                    wt_conn_spec("insec", ports["l2"], "127.0.0.1", {}, {}, true));
    if constexpr (tr::net::kAllowInsecureTls) {
        check(insec.has_value() && comes_up(net_a, "net/webtransport-client/insec"),
              "A: `insecure = 1` connects to that same unvalidatable peer");
        check(tr::net::webtransport_insecure_refusals() == refused_before,
              "A: a build with kAllowInsecureTls counts no refusal");
    } else {
        check(!insec.has_value() && insec.error() == tr::graph::status_t::PERMISSION_DENIED,
              "A: `insecure = 1` is REFUSED (PERMISSION_DENIED) without kAllowInsecureTls");
        check(router_a.registry().by_name("net/webtransport-client/insec") == nullptr,
              "A: the refused SPEC leaves no endpoint behind");
        check(tr::net::webtransport_insecure_refusals() == refused_before + 1,
              "A: the refusal is counted");
        // The key is refused on the LISTEN role too — it is never silently ignored.
        const auto listen_insec = node_b.write(path_t("/net/webtransport-server/conn"),
                                               wt_conn_spec("linsec", 0, {}, "dev", {}, true));
        check(!listen_insec.has_value() &&
                  listen_insec.error() == tr::graph::status_t::PERMISSION_DENIED,
              "B: a LISTEN SPEC carrying `insecure = 1` is REFUSED as well");
        check(tr::net::webtransport_insecure_refusals() == refused_before + 2,
              "B: that refusal is counted too");
    }

    // 3. `ca = <the peer's own cert>` — verification stays ON, against a private bundle.
    const auto with_ca = node_a.write(path_t("/net/webtransport-client/conn"),
                                      wt_conn_spec("ca", ports["l3"], "127.0.0.1", "dev"));
    check(with_ca.has_value() && comes_up(net_a, "net/webtransport-client/ca"),
          "A: `ca = <the peer's cert>` connects with verification ON");

    // 4. `insecure = 0` is the explicit "verify" spelling, not a weaker opt-out.
    const auto zero = node_a.write(path_t("/net/webtransport-client/conn"),
                                   wt_conn_spec("zero", ports["l4"], "127.0.0.1", {}, {}, false));
    check(zero.has_value() && stays_down(net_a, "net/webtransport-client/zero"),
          "A: `insecure = 0` passes the capability gate and still verifies — never up");

    // 5. `ca = <an UNRELATED bundle>` — the bundle is genuinely consulted, not
    //    merely accepted: one that does not certify this peer still refuses.
    const auto wrong_ca =
        node_a.write(path_t("/net/webtransport-client/conn"),
                     wt_conn_spec("wrongca", ports["l5"], "127.0.0.1", "wrongca"));
    check(wrong_ca.has_value() && stays_down(net_a, "net/webtransport-client/wrongca"),
          "A: `ca = <an unrelated CA>` never comes up — the bundle is applied");
}

/**
 * @brief A creation SPEC cannot name the node's TLS files: `ca`, `cert` and `key`
 *        are not config keys of this kind.
 *
 * A SPEC reaches the creator endpoint from any writer, a remote one included, so
 * a value it carries must never become a filesystem path. The dial leg aims a
 * `ca` at the self-signed certificate an app-constructed listener serves: were
 * the key honoured, it would become the trust anchor and the handshake would
 * succeed. The listen leg hands over a `cert`/`key` pair the node can read: were
 * it honoured, the node would serve TLS under it. Both must be refused, and
 * neither may leave a connection behind.
 */
void test_spec_cannot_name_tls_files() {
    std::printf("SPEC cannot name TLS files (ca/cert/key are not config keys):\n");
    graph_t node;
    tr::platform::released_router_t router(node);
    tr::net::transport_vertex_t net(node, router);
    net.register_transport_type("webtransport",
                                tr::net::webtransport_transport_factory(g_profiles));
    (void)net.register_module("webtransport-client", "webtransport", tr::net::conn_role_t::DIAL);
    (void)net.register_module("webtransport-server", "webtransport", tr::net::conn_role_t::LISTEN);

    webtransport_transport_t served(std::uint16_t{0}, g_cert, g_key);
    check(served.ok(), "an app-constructed listener serves the self-signed dev cert");

    tr::net::conn_spec_t dial("dial");
    dial.port(served.local_port()).kind("webtransport").addr("127.0.0.1").text("ca", g_cert);
    const auto d = node.write(path_t("/net/webtransport-client/conn"), dial.view());
    check(!d.has_value() && d.error() == tr::graph::status_t::SCHEMA_NOT_FOUND,
          "a SPEC `ca` path is REFUSED with SCHEMA_NOT_FOUND, never a trust anchor");
    check(router.registry().by_name("net/webtransport-client/dial") == nullptr,
          "the refused dial leaves no connection behind");

    tr::net::conn_spec_t listen("listen");
    listen.port(0).kind("webtransport").text("cert", g_cert).text("key", g_key);
    const auto l = node.write(path_t("/net/webtransport-server/conn"), listen.view());
    check(!l.has_value() && l.error() == tr::graph::status_t::SCHEMA_NOT_FOUND,
          "a SPEC `cert`/`key` pair is REFUSED with SCHEMA_NOT_FOUND, never a credential");
    check(router.registry().by_name("net/webtransport-server/listen") == nullptr,
          "the refused listen leaves no listener behind");

    // A SPEC can NAME a profile, and only one the app registered. An unknown name is a
    // config error on both roles, answered before any file is opened.
    const auto ud = node.write(path_t("/net/webtransport-client/conn"),
                               wt_conn_spec("unknown-d", served.local_port(), "127.0.0.1", "nope"));
    check(!ud.has_value() && ud.error() == tr::graph::status_t::TYPE_MISMATCH,
          "a DIAL naming an unregistered profile is refused with TYPE_MISMATCH");
    const auto ul = node.write(path_t("/net/webtransport-server/conn"),
                               wt_conn_spec("unknown-l", 0, {}, "nope"));
    check(!ul.has_value() && ul.error() == tr::graph::status_t::TYPE_MISMATCH,
          "a LISTEN naming an unregistered profile is refused with TYPE_MISMATCH");
    check(router.registry().by_name("net/webtransport-client/unknown-d") == nullptr &&
              router.registry().by_name("net/webtransport-server/unknown-l") == nullptr,
          "neither refusal leaves a connection behind");
}

/**
 * @brief The app's default profile (the one named `""`) applies to a SPEC that names none.
 *
 * The app-supplied path still works end to end: a listener created from a SPEC with no
 * `tls` key serves the default profile's credential, and a dialer created the same way
 * verifies the peer against the default profile's CA bundle — with verification ON.
 */
void test_app_default_profile() {
    std::printf("App default TLS profile (no `tls` key):\n");
    const std::array<tr::net::tls_profile_t, 1> defaults{tr::net::tls_profile_t{
        .name = "", .ca_file = g_cert, .cert_file = g_cert, .key_file = g_key}};
    graph_t node;
    tr::platform::released_router_t router(node);
    tr::net::transport_vertex_t net(node, router);
    net.register_transport_type("webtransport", tr::net::webtransport_transport_factory(defaults));
    (void)net.register_module("webtransport-client", "webtransport", tr::net::conn_role_t::DIAL);
    (void)net.register_module("webtransport-server", "webtransport", tr::net::conn_role_t::LISTEN);

    const auto l = node.write(path_t("/net/webtransport-server/conn"), wt_conn_spec("srv", 0));
    check(l.has_value(), "a LISTEN with no `tls` key serves the app's default credential");
    auto* const srv = dynamic_cast<webtransport_transport_t*>(
        tr::testing::link_of(net, "net/webtransport-server/srv"));
    const std::uint16_t port = (srv != nullptr) ? srv->local_port() : std::uint16_t{0};
    check(port != 0, "the default-profile listener is up on an OS-granted port");

    const auto d =
        node.write(path_t("/net/webtransport-client/conn"), wt_conn_spec("cli", port, "127.0.0.1"));
    check(d.has_value() && comes_up(net, "net/webtransport-client/cli"),
          "a DIAL with no `tls` key verifies against the default profile's CA");

    // A stale config still carrying a retired key is REFUSED even where a usable
    // default profile exists: skipping `ca` would silently re-anchor the dial. Any
    // value type counts, and the value is never opened (it names no real file).
    for (const std::string_view retired : {"ca", "cert", "key"}) {
        tr::net::conn_spec_t stale("stale");
        stale.port(port).kind("webtransport").addr("127.0.0.1").text(retired, "/nonexistent.pem");
        const auto s = node.write(path_t("/net/webtransport-client/conn"), stale.view());
        check(!s.has_value() && s.error() == tr::graph::status_t::SCHEMA_NOT_FOUND,
              "a DIAL SPEC carrying a retired TLS path key is REFUSED with SCHEMA_NOT_FOUND");
    }
    tr::net::conn_spec_t stale_u8("stale-u8");
    stale_u8.port(0).kind("webtransport").u8("cert", 1);
    const auto su = node.write(path_t("/net/webtransport-server/conn"), stale_u8.view());
    check(!su.has_value() && su.error() == tr::graph::status_t::SCHEMA_NOT_FOUND,
          "a LISTEN SPEC carrying a retired key under any value type is REFUSED");
    check(router.registry().by_name("net/webtransport-client/stale") == nullptr &&
              router.registry().by_name("net/webtransport-server/stale-u8") == nullptr,
          "no stale-key refusal leaves a connection behind");
}

/**
 * @brief #1023 — the DIAL-side `path` key carries the extended CONNECT `:path`.
 *
 * The observable is the path THAT REACHED THE SERVER, read off the listener's
 * accepted CONNECT (`session_path()`), not the config value round-tripped back
 * out of the dialer: the defect was that the factory hard-coded `"/"` into the
 * constructor, so every SPEC-created dialer requested the root whatever its
 * config said, and a server serving its session anywhere else was unreachable
 * without abandoning the creation SPEC for `provide_link`.
 *
 * The listeners are constructed DIRECTLY (not from a SPEC) because the test has
 * to HOLD the server object to interrogate it; the dialer — the thing under
 * test — goes through the real creator-endpoint SPEC wire path every time. One
 * listener per leg: a webtransport endpoint carries one session at a time.
 *
 * Legs 4 and 5 are #1039: the value the key carries must be origin-form, and
 * one that is not is refused at creation instead of put on the wire.
 */
void test_spec_dial_connect_path() {
    std::printf("SPEC dial extended-CONNECT :path (#1023):\n");
    graph_t node_a;
    tr::platform::released_router_t router_a(node_a);
    tr::net::transport_vertex_t net_a(node_a, router_a);
    net_a.register_transport_type("webtransport",
                                  tr::net::webtransport_transport_factory(g_profiles));
    (void)net_a.register_module("webtransport-client", "webtransport", tr::net::conn_role_t::DIAL);

    webtransport_transport_t served(std::uint16_t{0}, g_cert, g_key);
    check(served.ok(), "a directly-constructed listener is up");
    check(path_of(served).empty(), "no session yet — the listener has accepted no CONNECT");

    // 1. `path = "/tracer"` — the key reaches the wire. Verification stays ON
    //    (`ca` = the peer's own self-signed cert), so this is a real session.
    const auto named = node_a.write(path_t("/net/webtransport-client/conn"),
                                    wt_conn_spec("named", served.local_port(), "127.0.0.1", "dev",
                                                 {}, std::nullopt, "/tracer"));
    check(named.has_value() && wait_session(served),
          "A: SPEC{..., path=\"/tracer\"} constructs the dialer");
    check(path_of(served) == "/tracer",
          "the CONNECT that reached the server named /tracer — the SPEC key is on the wire");

    // 2. No `path` key: the "/" default the factory used to hard-code is preserved.
    webtransport_transport_t defaulted(std::uint16_t{0}, g_cert, g_key);
    const auto plain =
        node_a.write(path_t("/net/webtransport-client/conn"),
                     wt_conn_spec("plain", defaulted.local_port(), "127.0.0.1", "dev"));
    check(plain.has_value() && wait_session(defaulted),
          "A: a SPEC with no `path` key still constructs the dialer");
    check(path_of(defaulted) == "/", "a SPEC with no `path` key dials the / default");

    // 3. The empty-string normalisation the factory leans on (an absent key
    //    parses to an empty string, which the constructor turns into "/").
    webtransport_transport_t empty_path(std::uint16_t{0}, g_cert, g_key);
    webtransport_transport_t dialer("127.0.0.1", empty_path.local_port(), "", dev_tls());
    check(wait_session(dialer) && wait_session(empty_path),
          "a direct dial with an EMPTY path establishes its session");
    check(path_of(empty_path) == "/", "an empty path is normalised to / before the CONNECT");

    // 4. #1039 — a non-empty `path` that is not origin-form. RFC 9114 §4.3.1 /
    //    RFC 9113 §8.3.1: an `https` request's `:path` is non-empty and, in
    //    origin-form, begins with "/". `"tracer"` therefore cannot be right,
    //    and the factory refuses it at creation beside the empty-`addr` /
    //    zero-`port` preconditions instead of emitting it.
    //
    //    THIS LISTENER CANNOT SEE THE DEFECT: its accept arm validates
    //    `:method`/`:protocol` and serves every resource, so before the fix the
    //    malformed CONNECT SUCCEEDED here — measured on unmodified main, the
    //    write returned a value and the listener reported `session_path` =
    //    "tracer", `session_up` = 1. All three checks below redden there.
    //
    //    The "no socket was opened" observable is the listener's: a dialer that
    //    was never constructed cannot handshake, so this fresh listener has
    //    accepted no CONNECT and reports no session.
    webtransport_transport_t untouched(std::uint16_t{0}, g_cert, g_key);
    check(untouched.ok(), "a fresh listener for the refusal leg is up");
    const auto bare = node_a.write(path_t("/net/webtransport-client/conn"),
                                   wt_conn_spec("bare", untouched.local_port(), "127.0.0.1", "dev",
                                                {}, std::nullopt, "tracer"));
    check(!bare.has_value() && bare.error() == tr::graph::status_t::TYPE_MISMATCH,
          "A: SPEC{..., path=\"tracer\"} is REFUSED with TYPE_MISMATCH");
    check(path_of(untouched).empty() && !untouched.session_up(),
          "the refused creation dialled nothing — the listener accepted no CONNECT");
    check(router_a.registry().by_name("net/webtransport-client/bare") == nullptr,
          "A: the refused creation leaves no endpoint behind");

    // 5. The rule is the leading "/", not the spelling of leg 1: a deeper
    //    origin-form path still reaches the wire untouched.
    webtransport_transport_t deep(std::uint16_t{0}, g_cert, g_key);
    const auto nested = node_a.write(
        path_t("/net/webtransport-client/conn"),
        wt_conn_spec("deep", deep.local_port(), "127.0.0.1", "dev", {}, std::nullopt, "/a/b"));
    check(nested.has_value() && wait_session(deep),
          "A: SPEC{..., path=\"/a/b\"} still constructs the dialer");
    check(path_of(deep) == "/a/b", "the origin-form path reached the server verbatim");
}

// ---- LISTEN-side classifier vectors: the raw peer lives in raw_wt_client.hpp ----

/** @brief A delivered frame against the raw octets that were sent — BYTE
 *         identity, not just length: interleaving two streams into one
 *         reassembler can produce a same-length frame of the wrong bytes. */
[[nodiscard]] bool same(const std::vector<std::byte>& got, const std::vector<std::uint8_t>& want) {
    return got.size() == want.size() && std::memcmp(got.data(), want.data(), want.size()) == 0;
}

/**
 * @brief #919 — which 0x41 stream may become the frame channel.
 *
 * One vector per guard (the mutation-sweep rule: a combined misbehaviour cannot
 * tell which guard fired), each on its OWN listener + connection. Separate
 * connections are not cosmetic: the server grants a peer four concurrent
 * bidirectional streams and never closes a refused handle before teardown, so a
 * refused stream keeps its credit and a single connection would starve.
 */
void test_frame_stream_adoption_gate() {
    std::printf("WebTransport — 0x41 adoption is session-gated, id-checked and single (#919):\n");

    // Guard 1: a 0x41 stream BEFORE the extended CONNECT — the handshake bypass.
    {
        frame_sink_t sink;
        auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        listener.set_receiver(rx);
        raw_wt_client_t cli(listener.local_port());
        check(cli.ok, "raw msquic h3 client connected (SETTINGS + QPACK streams sent)");

        auto* early = cli.open_bidi();
        cli.write(early, wt_preamble(0));
        cli.write(early, record(payload(6, 0x70)));
        check(raw_wt_client_t::wait_aborted(early, 3000ms),
              "guard 1: a 0x41 stream opened BEFORE the CONNECT is aborted");
        check(!cli.shut.load(std::memory_order_relaxed),
              "guard 1: refusal is STREAM-scoped — the connection stays up");
        check(!listener.session_up(), "guard 1: no session was bypassed into existence");

        // The same connection still establishes a legitimate session afterwards.
        auto* connect = cli.open_bidi();
        cli.write(connect, connect_frame("127.0.0.1:0"));
        check(wait_session(listener, 3000ms), "guard 1: the extended CONNECT still succeeds after");
        auto* frames = cli.open_bidi();
        cli.write(frames, wt_preamble(connect->id));
        const auto good = payload(7, 0x31);
        cli.write(frames, record(good));
        check(sink.wait_for_count(1, 3000ms), "guard 1: the legitimate frame channel is adopted");
        check(sink.count() == 1 && same(sink.at(0), good),
              "guard 1: exactly the legitimate frame arrived — the refused stream fed nothing");
    }

    // Guard 2: a 0x41 stream naming a session id that is not the CONNECT stream's.
    {
        frame_sink_t sink;
        auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        listener.set_receiver(rx);
        raw_wt_client_t cli(listener.local_port());
        auto* connect = cli.open_bidi();
        cli.write(connect, connect_frame("127.0.0.1:0"));
        check(wait_session(listener, 3000ms), "guard 2: the session is up");

        auto* wrong = cli.open_bidi();
        cli.write(wrong, wt_preamble(connect->id + 4));  // a valid, different stream id
        cli.write(wrong, record(payload(6, 0x90)));
        check(raw_wt_client_t::wait_aborted(wrong, 3000ms),
              "guard 2: a 0x41 stream naming the WRONG session id is aborted");
        check(listener.session_up(), "guard 2: the established session survives the refusal");

        auto* frames = cli.open_bidi();
        cli.write(frames, wt_preamble(connect->id));
        const auto good = payload(9, 0x44);
        cli.write(frames, record(good));
        check(sink.wait_for_count(1, 3000ms), "guard 2: the correctly-addressed stream IS adopted");
        check(sink.count() == 1 && same(sink.at(0), good),
              "guard 2: only the correctly-addressed stream's frame arrived");
    }

    // Guard 3: a SECOND 0x41 stream after adoption — the framer-corruption arm.
    {
        frame_sink_t sink;
        auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        listener.set_receiver(rx);
        raw_wt_client_t cli(listener.local_port());
        auto* connect = cli.open_bidi();
        cli.write(connect, connect_frame("127.0.0.1:0"));
        check(wait_session(listener, 3000ms), "guard 3: the session is up");

        auto* first = cli.open_bidi();
        cli.write(first, wt_preamble(connect->id));
        const auto r1 = payload(5, 0x11);
        const auto r2 = payload(13, 0x22);
        cli.write(first, record(r1));
        cli.write(first, record(r2));
        check(sink.wait_for_count(2, 3000ms), "guard 3: the first frame channel is adopted");

        // A second, equally well-formed 0x41 stream injecting its own records.
        auto* second = cli.open_bidi();
        cli.write(second, wt_preamble(connect->id));
        cli.write(second, record(payload(4, 0xDE)));
        check(raw_wt_client_t::wait_aborted(second, 3000ms),
              "guard 3: a SECOND 0x41 stream is refused — the first adoption wins");
        check(listener.session_up(), "guard 3: the live session survives the second stream");

        // Framer integrity: the shared reassembler saw stream one and nothing else.
        const auto r3 = payload(21, 0x33);
        cli.write(first, record(r3));
        check(sink.wait_for_count(3, 3000ms), "guard 3: the adopted stream keeps delivering");
        std::this_thread::sleep_for(250ms);  // let any injected record land if it were adopted
        check(sink.count() == 3, "guard 3: exactly three frames — the refused stream fed nothing");
        check(sink.count() == 3 && same(sink.at(0), r1) && same(sink.at(1), r2) &&
                  same(sink.at(2), r3),
              "guard 3: the three frames are the first stream's, byte-identical and in order");
        check(listener.drop_stats().malformed_rx == 0,
              "guard 3: the length-prefix reassembler never desynced (no interleaving)");
    }
}

/**
 * @brief A non-CONNECT request HEADERS frame: `:method` GET, no `:protocol`.
 *
 * `wt_h3` encodes only the extended-CONNECT shape (it is all this endpoint ever sends), so
 * the one field line here is hand-built: an Indexed Field Line naming static entry 17
 * (`:method: GET`) after the two-byte QPACK field-section prefix.
 */
[[nodiscard]] std::vector<std::uint8_t> get_headers_frame() {
    const std::array<std::uint8_t, 3> section{0x00, 0x00, static_cast<std::uint8_t>(0xc0 | 17)};
    std::vector<std::uint8_t> out;
    tr::net::wt_h3::append_h3_frame(out, tr::net::wt_h3::kFrameHeaders,
                                    std::span<const std::uint8_t>(section));
    return out;
}

/**
 * @brief #1410 — a SECOND extended CONNECT on a live session is REFUSED, and the first
 *        session survives intact.
 *
 * The HEADERS arm had no "session already up" guard, so a peer that had already been
 * answered could open a second bidirectional stream, send a second extended CONNECT, and
 * have the endpoint answer 200 again, overwrite `path`, and RE-ARM `connect_stream_id`
 * from the new stream's id. That last one is the sharp end: `connect_stream_id` is guard 2
 * of the strict `0x41` check ("the session-id varint must name THAT CONNECT stream"), so a
 * second CONNECT let the peer move the goalposts on its own identity check before the frame
 * channel was claimed. It also made `session_path()` — an observation a host may act on —
 * silently mutable by an already-answered peer.
 *
 * The refusal is STREAM-scoped with no HTTP status, reusing the existing bad-request code.
 * `session` is a one-way latch and `path`/`connect_stream_id` are derived slots written
 * once under it, so there is no successor state a second CONNECT could move the endpoint
 * into; it is the same class as guard 3 of the `0x41` check ("the FIRST valid one wins"),
 * which aborts rather than answers; and answering would cost the one owned send buffer
 * msquic borrows until SEND_COMPLETE, per hostile stream — the pre-auth amplification #934
 * removed from this path.
 *
 * `refused_sessions()` must NOT move: that counter is #934's count-then-close for "we could
 * not afford to answer". This is a peer-conformance refusal, not the node shedding work.
 */
void test_second_connect_is_refused() {
    std::printf("WebTransport — a second extended CONNECT on a live session is refused (#1410):\n");

    {
        frame_sink_t sink;
        auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        listener.set_receiver(rx);
        raw_wt_client_t cli(listener.local_port());
        check(cli.ok, "raw msquic h3 client connected");

        auto* first = cli.open_bidi();
        cli.write(first, connect_frame("127.0.0.1:0", "/first"));
        check(wait_session(listener, 3000ms), "the first extended CONNECT established a session");
        check(path_of(listener) == "/first", "and it is the FIRST request's resource");

        auto* second = cli.open_bidi();
        cli.write(second, connect_frame("127.0.0.1:0", "/second"));
        check(raw_wt_client_t::wait_aborted(second, 3000ms),
              "the SECOND extended CONNECT is refused — the stream is aborted");
        check(listener.session_up(), "the established session survives the refusal");
        check(!cli.shut.load(std::memory_order_relaxed),
              "refusal is STREAM-scoped — the connection stays up");
        check(path_of(listener) == "/first",
              "session_path() still reports the FIRST resource — an answered peer cannot "
              "rewrite it");
        check(listener.refused_sessions() == 0,
              "a peer-conformance refusal is NOT #934's count-then-close");

        // `connect_stream_id` is not directly observable, so it is read through the guard it
        // feeds: a 0x41 channel naming the FIRST CONNECT stream must still be adopted. If the
        // second CONNECT had re-armed the id, this preamble would name the wrong stream and
        // guard 2 would refuse it.
        auto* frames = cli.open_bidi();
        cli.write(frames, wt_preamble(first->id));
        const auto good = payload(9, 0x5C);
        cli.write(frames, record(good));
        check(sink.wait_for_count(1, 3000ms),
              "a 0x41 channel naming the FIRST CONNECT stream is still adopted — the id was "
              "not re-armed");
        check(sink.count() == 1 && same(sink.at(0), good), "and its record arrives byte-identical");
        check(listener.drop_stats().malformed_rx == 0,
              "the length-prefix reassembler never desynced");
    }

    // The consequence of putting the guard BEFORE the field-section decode, pinned rather
    // than left incidental: while a session is live, ANY request HEADERS on a fresh peer bidi
    // stream is nonconforming for this endpoint, so a non-CONNECT one is stream-scoped too
    // where it used to be connection-fatal. That is strictly the #919 direction — the
    // alternative placement would leave a valid second CONNECT costing one stream while an
    // invalid one cost the whole session.
    {
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        raw_wt_client_t cli(listener.local_port());
        auto* first = cli.open_bidi();
        cli.write(first, connect_frame("127.0.0.1:0", "/first"));
        check(wait_session(listener, 3000ms), "companion: the session is up");

        auto* getter = cli.open_bidi();
        cli.write(getter, get_headers_frame());
        check(raw_wt_client_t::wait_aborted(getter, 3000ms),
              "companion: a non-CONNECT HEADERS on a second stream is aborted");
        check(listener.session_up() && !cli.shut.load(std::memory_order_relaxed),
              "companion: it is STREAM-scoped now — the session and the connection both live");
        check(path_of(listener) == "/first", "companion: and the resource is untouched");
    }
}

/**
 * @brief #920 — an unknown/GREASE H3 frame is skipped by its length, not fatal.
 *
 * The deliberate opposite pull from #919 above: identity is pinned, unknown
 * extensions are ignored (RFC 9114 §7.2.8), because §9 has conformant peers
 * emit reserved types precisely to catch endpoints that treat them as errors.
 */
void test_unknown_h3_frames_skipped() {
    std::printf("WebTransport — unknown/GREASE H3 frames are skipped (RFC 9114 §7.2.8, §9):\n");

    // Chrome's real shape: reserved frames ahead of the extended CONNECT.
    {
        frame_sink_t sink;
        auto rx = [&](std::span<const std::byte> f) { sink.push(f); };
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        listener.set_receiver(rx);
        raw_wt_client_t cli(listener.local_port());
        check(cli.ok, "raw msquic h3 client connected");

        auto* connect = cli.open_bidi();
        std::vector<std::uint8_t> bytes = grease_frame(0, 5);  // type 0x21, 1-byte varint
        const auto g2 = grease_frame(8, 0);                    // type 0x119, 2-byte varint, empty
        bytes.insert(bytes.end(), g2.begin(), g2.end());
        const auto hdr = connect_frame("127.0.0.1:0");
        bytes.insert(bytes.end(), hdr.begin(), hdr.end());
        cli.write(connect, bytes);
        check(wait_session(listener, 3000ms),
              "GREASE frames before the extended CONNECT are skipped — the session establishes");
        check(!cli.shut.load(std::memory_order_relaxed), "the connection was NOT torn down");
        check(raw_wt_client_t::wait_rx(connect, 1, 3000ms),
              "the 200 response really came back on the wire (not just a flipped flag)");

        // A post-CONNECT GREASE frame on the request stream changes nothing.
        cli.write(connect, grease_frame(3, 7));
        auto* frames = cli.open_bidi();
        cli.write(frames, wt_preamble(connect->id));
        const auto good = payload(12, 0x61);
        cli.write(frames, record(good));
        check(sink.wait_for_count(1, 3000ms), "frames flow across the skipped GREASE frames");
        check(sink.count() == 1 && same(sink.at(0), good), "the frame is byte-identical");
        check(listener.session_up(), "a post-CONNECT GREASE frame leaves the session alone");
    }

    // Ignoring the TYPE is obligatory; buffering an arbitrary body is not. The
    // pair is what makes the bound observable — a kilobyte-scale GREASE body is
    // skipped, and only the declared length beyond the cap is refused. Without
    // the first leg "refused" would also be satisfied by refusing everything.
    {
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        raw_wt_client_t cli(listener.local_port());
        auto* connect = cli.open_bidi();
        std::vector<std::uint8_t> big = grease_frame(5, 8'000);  // under the cap
        const auto hdr = connect_frame("127.0.0.1:0");
        big.insert(big.end(), hdr.begin(), hdr.end());
        cli.write(connect, big);
        check(wait_session(listener, 3000ms),
              "an 8 KiB unknown frame is skipped whole — the session still establishes");
    }
    {
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        raw_wt_client_t cli(listener.local_port());
        auto* s = cli.open_bidi();
        std::vector<std::uint8_t> huge;
        tr::net::wt_h3::append_varint(huge, grease_type(5));
        tr::net::wt_h3::append_varint(huge, 100'000);  // beyond the handshake cap
        cli.write(s, huge);
        check(cli.wait_shutdown(3000ms),
              "an unknown frame declaring more than the handshake cap is refused");
    }

    // A truncated unknown frame parks classification; the rest completes it.
    {
        webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
        raw_wt_client_t cli(listener.local_port());
        auto* connect = cli.open_bidi();
        const auto whole = grease_frame(2, 16);
        const std::size_t cut = whole.size() - 9;
        cli.write(connect, std::span<const std::uint8_t>(whole).first(cut));
        std::this_thread::sleep_for(250ms);
        check(!listener.session_up() && !cli.shut.load(std::memory_order_relaxed),
              "a truncated unknown frame neither completes nor kills the connection");
        std::vector<std::uint8_t> rest(whole.begin() + static_cast<std::ptrdiff_t>(cut),
                                       whole.end());
        const auto hdr = connect_frame("127.0.0.1:0");
        rest.insert(rest.end(), hdr.begin(), hdr.end());
        cli.write(connect, rest);
        check(wait_session(listener, 3000ms),
              "classification resumes once the skipped frame's bytes arrive");
    }
}

/**
 * @brief #1408 — the pre-auth H3 handshake ceiling MOVES with the configured budget.
 *
 * The bound used to be a file-local `constexpr std::size_t kMaxHandshakeBytes = 16'384`, which is
 * a real bound but the wrong spelling: under the no-synthetic-limits rule a bound comes from an
 * injected resource or per-target config, never from a magic constant. So the acceptance
 * criterion is NOT "16 KiB is refused" — a test that re-asserts the literal passes on the
 * unfixed build. Every leg is therefore a PAIR: the same bytes against a TIGHTENED listener and
 * against a DEFAULT one, and only the pair distinguishes "the budget is honored" from "the
 * endpoint refuses everything" (the #920 vectors' own shape).
 *
 * Each leg gets its own listener + client: the refusals here are CONNECTION-fatal (over-budget is
 * a statement about the peer, unchanged by this issue), so a shared connection could not carry a
 * second leg.
 */
void test_the_handshake_budget_is_the_configured_one() {
    std::printf("WebTransport — the handshake budget is the CONFIGURED one (#1408):\n");
    constexpr std::size_t kTight = 2048;

    // Leg 1, tightened: an unknown/GREASE frame DECLARING 4096 bytes — under the 16 KiB
    // default, over a 2048-byte budget. Only the two varints are written, so nothing but the
    // declared length can decide this.
    {
        webtransport_transport_t tight(std::uint16_t{0}, g_cert, g_key, {.max_handshake = kTight});
        check(tight.ok(), "leg 1: the 2048-byte-budget listener is up");
        raw_wt_client_t cli(tight.local_port());
        auto* s = cli.open_bidi();
        std::vector<std::uint8_t> declared;
        tr::net::wt_h3::append_varint(declared, grease_type(5));
        tr::net::wt_h3::append_varint(declared, 4096);
        cli.write(s, declared);
        check(cli.wait_shutdown(3000ms),
              "leg 1: a frame DECLARING 4096 bytes is refused under a 2048-byte budget");
    }
    // Leg 1, default budget: the SAME declaration, and the whole 4096-byte body behind it, is
    // skipped and the session still establishes. Without this arm "refused" above would also be
    // satisfied by an endpoint that refuses everything.
    {
        webtransport_transport_t wide(std::uint16_t{0}, g_cert, g_key);
        raw_wt_client_t cli(wide.local_port());
        auto* s = cli.open_bidi();
        std::vector<std::uint8_t> bytes = grease_frame(5, 4096);
        const auto hdr = connect_frame("127.0.0.1:0");
        bytes.insert(bytes.end(), hdr.begin(), hdr.end());
        cli.write(s, bytes);
        check(wait_session(wide, 3000ms),
              "leg 1: the same 4096-byte frame is skipped whole under the default budget");
        check(!cli.shut.load(std::memory_order_relaxed),
              "leg 1: and the default-budget connection was never torn down");
    }

    // Leg 2, tightened: the ACCUMULATOR, not the declaration. The frame declares exactly the
    // budget (2048 — legal, the check is strictly greater), but type + length + body is 2052
    // bytes on the wire, so `accumulate` passes the budget while the declared-length check
    // does not. That is the byte-copy bound rather than the announcement bound.
    {
        webtransport_transport_t tight(std::uint16_t{0}, g_cert, g_key, {.max_handshake = kTight});
        raw_wt_client_t cli(tight.local_port());
        auto* s = cli.open_bidi();
        cli.write(s, grease_frame(5, kTight));
        check(cli.wait_shutdown(3000ms),
              "leg 2: accumulating past the budget is refused even though the DECLARED length "
              "is within it");
    }
    // Leg 2, default budget: the same 2052 bytes are accumulated, skipped whole, and the
    // CONNECT behind them establishes the session.
    {
        webtransport_transport_t wide(std::uint16_t{0}, g_cert, g_key);
        raw_wt_client_t cli(wide.local_port());
        auto* s = cli.open_bidi();
        std::vector<std::uint8_t> bytes = grease_frame(5, kTight);
        const auto hdr = connect_frame("127.0.0.1:0");
        bytes.insert(bytes.end(), hdr.begin(), hdr.end());
        cli.write(s, bytes);
        check(wait_session(wide, 3000ms),
              "leg 2: the same 2052 accumulated bytes are fine under the default budget");
    }

    // Leg 3: the readback, and that the key is TIGHTEN-ONLY.
    {
        webtransport_transport_t tight(std::uint16_t{0}, g_cert, g_key, {.max_handshake = kTight});
        check(tight.effective_max_handshake() == kTight,
              "leg 3: a tightened budget is honored verbatim");
        webtransport_transport_t wide(std::uint16_t{0}, g_cert, g_key, {.max_handshake = 1u << 20});
        check(wide.effective_max_handshake() == webtransport_transport_t::kMaxHandshakeBytes,
              "leg 3: a 1 MiB request is CLAMPED — a config key never raises a pre-auth bound");
        webtransport_transport_t unset(std::uint16_t{0}, g_cert, g_key);
        check(unset.effective_max_handshake() == webtransport_transport_t::kMaxHandshakeBytes,
              "leg 3: 0 means the built-in default");
        check(webtransport_transport_t::handshake_cap(0) ==
                      webtransport_transport_t::kMaxHandshakeBytes &&
                  webtransport_transport_t::handshake_cap(64) == 64 &&
                  webtransport_transport_t::handshake_cap(1u << 20) ==
                      webtransport_transport_t::kMaxHandshakeBytes,
              "leg 3: handshake_cap() itself is 0-means-default, tighten-only");

        // The DIAL half, without hand-rolling an H3 server: the wrong-CA dialer of #918 fails
        // at TLS, so it never comes up — and must still report the budget it was built with,
        // because the resolution happens before the dial.
        webtransport_transport_t peer(std::uint16_t{0}, g_cert, g_key);
        webtransport_transport_t dead("127.0.0.1", peer.local_port(), "/",
                                      webtransport_dial_tls_t{.ca_file = g_other_cert},
                                      {.max_handshake = 4096});
        check(wait_ended(dead) && !dead.link_up(), "leg 3: the wrong-CA dial did not come up");
        check(dead.effective_max_handshake() == 4096,
              "leg 3: a DIAL that never came up still reports its own budget");
    }
}

/**
 * @brief #1163 — a peer that opens and closes streams must not grow the endpoint forever.
 *
 * The leak: `impl_t::ctxs` gained one entry per peer stream and had no `erase` anywhere in the
 * TU. The only frees were two WHOLESALE harvests — peer replacement and endpoint teardown — so
 * every finished stream kept its `stream_ctx_t`, its `acc` buffer and its unreleased msquic
 * handle for the life of the SESSION, and the peer chooses how many that is.
 *
 * Why the msquic caps do not already bound it: `PeerUnidiStreamCount = 8` limits how many
 * streams may be open AT ONCE, not how many may be opened over a session's life. The vector
 * below therefore CYCLES — open, close, repeat — because a test that opens N streams once
 * proves nothing: a single generation stays under the concurrency cap and leaks invisibly.
 *
 * Non-vacuity, and why it is not the usual "assert it grew" shape: with the reclamation
 * reverted, a closed stream's handle is never released, so its flow-control credit is never
 * returned either. After the 8th cycle the client cannot start another stream, `live_streams()`
 * stays pinned at its post-handshake baseline + 8, and the settle loop below times out. The
 * assertion reds rather than hanging because it never waits on the CLIENT to make progress —
 * only on the server's count to come back down.
 */
void test_peer_stream_cycling_is_bounded() {
    std::printf("WebTransport — cycling peer streams does not grow the endpoint (#1163):\n");
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    raw_wt_client_t cli(listener.local_port());

    // Establish the session first, so the baseline includes the H3 face and the CONNECT
    // stream and the cycled streams are the only thing that can move the count.
    auto* connect = cli.open_bidi();
    cli.write(connect, connect_frame("127.0.0.1:0"));
    check(wait_session(listener, 3000ms), "session established (baseline is now stable)");

    const std::size_t base = listener.live_streams();
    check(base > 0, "the live session holds its own streams (a zero baseline would be vacuous)");

    // 40 cycles is 5x the concurrency cap: enough that a leak cannot hide inside the credit
    // window, and enough that the pre-fix build is starved long before the last round.
    constexpr int kCycles = 40;
    std::size_t peak = base;
    for (int i = 0; i < kCycles; ++i) {
        raw_wt_client_t::wt_stream_t* const s = cli.open_stream(true);
        // One byte of an unknown unidirectional stream type: enough to make the server
        // classify and hold a ctx, without pretending to be a stream it would adopt.
        const std::uint8_t kGreaseType = 0x21;
        cli.write(s, std::span<const std::uint8_t>(&kGreaseType, 1));
        std::this_thread::sleep_for(10ms);
        peak = std::max(peak, listener.live_streams());
        cli.close_stream(s);
    }

    // Reclamation is a callback on an msquic worker, so settle rather than sample once.
    const auto deadline = std::chrono::steady_clock::now() + 5000ms;
    while (listener.live_streams() > base && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(10ms);

    const std::size_t after = listener.live_streams();
    std::printf("  baseline=%zu peak=%zu after=%zu over %d cycles\n", base, peak, after, kCycles);
    check(after <= base, "every cycled stream was reclaimed — the count returned to baseline");
    check(peak < base + kCycles, "the count never accumulated one entry per stream ever opened");
    check(listener.session_up(), "and the session survived the cycling (stream-scoped, not fatal)");
}

/**
 * @brief #1101 — a DIAL link delivers NOTHING until start_receiving(), so a frame
 *        the server pushes the instant the session comes up cannot land in an empty sink.
 *
 * The window is `transport_vertex_t::make_connection`: it installs the receiver several steps
 * after the link object exists, and this transport owns no receive thread to withhold —
 * msquic's worker drives every RECEIVE, and the DIAL constructor opens the frame channel
 * itself, so a server writing back on it reaches `rx->deliver` before the constructor even
 * returns. An empty `receiver_slot_t` drops that frame silently: no `drop_stats().dropped_rx`, no
 * `drop_stats().malformed_rx`, a healthy-looking session.
 *
 * The hold is msquic's own per-stream receive window (ADR-0081 §2) — nothing is parked
 * library-side, which is the standing no-library-internal-buffers commitment (ADR-0042 §2).
 *
 * The guard does not race the window, and it is not vacuous:
 *
 *  - the dialer's sink is installed IMMEDIATELY after construction, so the silence below can
 *    only be the un-armed link, never a missing sink;
 *  - the server pushes only AFTER a frame has travelled dialer→server, which is proof the
 *    server has ADOPTED the frame channel (that frame arrives through the very ctx that sets
 *    `frame_stream`) — so its push cannot be a send dropped for want of a stream;
 *  - SILENCE for a generous window, with both counters still 0;
 *  - the FRAME once `start_receiving()` runs — the positive control that keeps the silence
 *    from being vacuous: the bytes were really there, held in msquic's window, and really
 *    decodable.
 *
 * Reverting the gate (constructing with `rx_held` clear, or removing the zero-byte drain
 * in `on_stream_rx`) reddens this in one run: the pushed frame is delivered inside the
 * silence window instead of after the arming.
 */
void test_push_on_session_waits_for_start_receiving() {
    std::printf("WebTransport — a push-on-session frame waits for the sink (#1101):\n");
    // The sinks outlive the transports that deliver to them (this file's destruction idiom).
    frame_sink_t at_server, at_dialer;
    auto server_rx = [&](std::span<const std::byte> f) { at_server.push(f); };
    auto dialer_rx = [&](std::span<const std::byte> f) { at_dialer.push(f); };

    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    check(listener.ok(), "listener started (ALPN h3, ephemeral port, dev cert)");
    listener.set_receiver(server_rx);
    {
        webtransport_transport_t dialer("127.0.0.1", listener.local_port(), "/", dev_tls());
        check(wait_session(dialer), "the dialed session comes up");
        check(dialer.ok(), "the deferred dialer still completed CONNECT + 200 in its constructor");
        check(dialer.session_up(),
              "the H3 handshake ran to completion while delivery was held (the gate is on "
              "delivery, never on the state machine)");
        // Installed BEFORE the window: what holds the push back below is the closed gate.
        dialer.set_receiver(dialer_rx);

        // Adoption proof: the server's send() drops until it has adopted the 0x41 stream, so
        // one frame the other way first — it arrives through that very ctx.
        const auto ping = test_frame(4, 0x01);
        dialer.send(ping);
        check(at_server.wait_for_count(1, 3000ms),
              "a dialer->server frame arrived: the server has adopted the frame channel");

        const auto pushed = test_frame(11, 0x70);
        listener.send(pushed);

        // Orders of magnitude more than msquic needs to indicate a frame already on the wire.
        std::this_thread::sleep_for(500ms);
        check(at_dialer.count() == 0,
              "the deferred link delivered NOTHING for the whole window: the bytes wait in "
              "msquic's flow-control window");
        check(dialer.drop_stats().dropped_rx == 0 && dialer.drop_stats().malformed_rx == 0,
              "and they were not shed under another name either (both counters still 0)");

        dialer.start_receiving();
        check(at_dialer.wait_for_count(1, 4000ms),
              "after start_receiving() the pushed frame was DELIVERED, not dropped");
        check(at_dialer.count() == 1 && at_dialer.at(0) == pushed,
              "carrying the pushed frame's own bytes");
        check(dialer.drop_stats().dropped_rx == 0 && dialer.drop_stats().malformed_rx == 0,
              "delivered with both counters still 0");

        // Idempotent: a second arming on an armed link leaves it delivering.
        dialer.start_receiving();
        const auto after = test_frame(7, 0x90);
        listener.send(after);
        check(at_dialer.wait_for_count(2, 3000ms),
              "a second start_receiving() is inert — the link keeps delivering");
        check(at_dialer.count() == 2 && at_dialer.at(1) == after, "and the second frame is intact");
    }
}

/**
 * @brief #1101 — `start_receiving()` is inert on every link that has no gate to open.
 *
 * `transport_vertex_t::make_connection` calls it unconditionally on every link it wires, so
 * the three shapes with no gate left to open must all be safe: an ARMED dialer (armed
 * twice), a LISTENER (its peer's frame channel is not gated), and a dial that NEVER CAME UP
 * (no frame stream to re-enable — the ADR-0081 idempotence requirement).
 */
void test_start_receiving_is_inert_where_it_must_be() {
    std::printf("WebTransport — start_receiving() is inert where it must be (#1101):\n");
    frame_sink_t at_server, at_dialer;
    auto server_rx = [&](std::span<const std::byte> f) { at_server.push(f); };
    auto dialer_rx = [&](std::span<const std::byte> f) { at_dialer.push(f); };

    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key);
    listener.set_receiver(server_rx);
    listener.start_receiving();  // a LISTEN link: nothing to arm
    listener.start_receiving();
    {
        // An armed dialer, armed twice: the second call finds the gate already open.
        webtransport_transport_t dialer("127.0.0.1", listener.local_port(), "/", dev_tls());
        check(wait_session(dialer), "the dialed session comes up");
        check(dialer.ok(), "dialer up");
        dialer.set_receiver(dialer_rx);
        dialer.start_receiving();
        dialer.start_receiving();

        const auto f1 = test_frame(5, 0x21);
        dialer.send(f1);
        check(at_server.wait_for_count(1, 3000ms),
              "the twice-armed dialer still delivers upstream");
        const auto f2 = test_frame(6, 0x22);
        listener.send(f2);
        check(at_dialer.wait_for_count(1, 3000ms),
              "and the armed listener still delivers downstream");
        check(at_dialer.count() == 1 && at_dialer.at(0) == f2, "with the frame intact");
    }
    // A dial that NEVER CAME UP: the wrong-CA vector (#918) refuses the session, so this link
    // has no frame stream at all. Arming it must be a safe no-op, not a null-handle call.
    // Its own listener — a webtransport endpoint carries ONE session at a time, the reason
    // test_spec_dial_trust_keys stands up one listener per leg.
    webtransport_transport_t listener2(std::uint16_t{0}, g_cert, g_key);
    webtransport_transport_t dead("127.0.0.1", listener2.local_port(), "/",
                                  webtransport_dial_tls_t{.ca_file = g_other_cert});
    check(wait_ended(dead) && !dead.link_up(),
          "the wrong-CA dial did not come up (no session, no frame stream)");
    dead.start_receiving();
    dead.start_receiving();
    check(!dead.session_up(), "arming a link that never came up changed nothing");
}

/** @brief #3602: either role's constructor points the base's egress store at `memory.io`. */
void test_ctor_wires_the_base_egress() {
    std::printf("webtransport — the base's egress store is the link's memory.io (#3602):\n");
    tr::testing::counted_io_t io;
    webtransport_transport_t listener(std::uint16_t{0}, g_cert, g_key, {.memory = {.io = &io}});
    check(listener.ok(), "the listener came up");
    tr::testing::check_ctor_wires_egress(listener, io);
    // No peer, so the dialer's own handshake threads draw nothing from the counted store.
    tr::testing::counted_io_t dial_io;
    webtransport_transport_t dialer("127.0.0.1", 9, "/", dev_tls(), {.memory = {.io = &dial_io}});
    tr::testing::check_ctor_wires_egress(dialer, dial_io);
}

/** @brief #3551: the factory's refusal names the key that caused it. */
void test_factory_refusal_names_the_key() {
    std::printf("the webtransport factory names the SPEC key it refuses (#3551):\n");
    using tr::graph::status_t;
    const auto factory = tr::net::webtransport_transport_factory(g_profiles);
    const auto dial = tr::testing::whole_settings(tr::net::conn_role_t::DIAL);
    const auto listen = tr::testing::whole_settings(tr::net::conn_role_t::LISTEN);
    for (const std::string_view key : {"ca", "cert", "key"})
        tr::testing::check_refusal(factory, dial, tr::net::conn_spec_t("x").text(key, "/none.pem"),
                                   status_t::SCHEMA_NOT_FOUND, key);
    tr::testing::check_refusal(factory, dial, tr::net::conn_spec_t("x").text("tls", "nope"),
                               status_t::TYPE_MISMATCH, "tls");
    tr::testing::check_refusal(factory, listen, tr::net::conn_spec_t("x"), status_t::TYPE_MISMATCH,
                               "tls");
    auto no_port = listen;
    no_port.port_set = false;
    tr::testing::check_refusal(factory, no_port, tr::net::conn_spec_t("x").text("tls", "dev"),
                               status_t::TYPE_MISMATCH, "port");
    auto no_addr = dial;
    no_addr.addr = {};
    tr::testing::check_refusal(factory, no_addr, tr::net::conn_spec_t("x"), status_t::TYPE_MISMATCH,
                               "addr");
    tr::testing::check_refusal(factory, dial, tr::net::conn_spec_t("x").text("path", "tracer"),
                               status_t::TYPE_MISMATCH, "path");
    if constexpr (!tr::net::kAllowInsecureTls)
        tr::testing::check_refusal(factory, dial, tr::net::conn_spec_t("x").flag("insecure", true),
                                   status_t::PERMISSION_DENIED, "insecure");
}

}  // namespace

/** @brief The teardown table's WebTransport rig (#2813): the listener under test, a dialled
 *         session sending it frames; msquic's threads run its callbacks. */
struct wt_rig_t {
    static constexpr const char* name = "webtransport";
    wt_rig_t() {
        link_.emplace(std::uint16_t{0}, g_cert, g_key);
        peer_.emplace("127.0.0.1", link_->local_port(), "/", dev_tls());
        up_ = wait_session(*peer_);
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (up_ && !link_->session_up() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
        up_ = up_ && link_->session_up();
    }
    bool ok() { return up_; }
    tr::net::transport_t& link() { return *link_; }
    void poke() { peer_->send(test_frame(5, 0x10)); }
    void destroy_link() { link_.reset(); }
    /** @brief The dialer saw the connection shut down. */
    bool peer_saw_close() { return !peer_->link_up(); }
    std::optional<webtransport_transport_t> link_;
    std::optional<webtransport_transport_t> peer_;
    bool up_ = false;
};

/** @brief #2751, #2813: WebTransport against the one teardown table. */
void test_teardown_table() {
    tr::testing::teardown::run_table<wt_rig_t>(
        [](bool ok, std::string_view what) { check(ok, what); });
}

int main() {
    // Generate the self-signed dev pair once (tools/gen-dev-cert.sh) — the
    // LISTEN-side credential every test below serves.
    char tmpl[] = "/tmp/libtracer-wt-XXXXXX";
    const char* dir = ::mkdtemp(tmpl);
    if (dir == nullptr) {
        std::printf("FAIL: mkdtemp\n");
        return 1;
    }
    const std::string cmd = std::string("sh ") + LIBTRACER_DEV_CERT_SCRIPT + " " + dir;
    if (std::system(cmd.c_str()) != 0) {
        std::printf("FAIL: gen-dev-cert.sh\n");
        return 1;
    }
    g_cert = std::string(dir) + "/cert.pem";
    g_key = std::string(dir) + "/key.pem";
    // A second, unrelated pair for the wrong-CA-bundle vector (#918).
    const std::string other_dir = std::string(dir) + "/other";
    const std::string cmd2 = std::string("sh ") + LIBTRACER_DEV_CERT_SCRIPT + " " + other_dir;
    if (std::system(cmd2.c_str()) != 0) {
        std::printf("FAIL: gen-dev-cert.sh (second pair)\n");
        return 1;
    }
    g_other_cert = other_dir + "/cert.pem";
    g_profiles = {tr::net::tls_profile_t{
                      .name = "dev", .ca_file = g_cert, .cert_file = g_cert, .key_file = g_key},
                  tr::net::tls_profile_t{
                      .name = "wrongca", .ca_file = g_other_cert, .cert_file = {}, .key_file = {}}};

    test_wt_h3_varint();
    test_wt_h3_huffman();
    test_wt_h3_field_sections();
    test_session_and_raw_duplex();
    test_up_at_every_session();
    test_reaccept();
    test_big_frame_chunking();
    test_send_overload_parity();
    test_tx_drop_counters();
    test_view_delivery_and_backpressure();
    test_fwd_read_round_trip();
    test_config_constructed_webtransport();
    test_spec_dial_trust_keys();
    test_spec_cannot_name_tls_files();
    test_app_default_profile();
    test_spec_dial_connect_path();
    test_frame_stream_adoption_gate();
    test_second_connect_is_refused();
    test_unknown_h3_frames_skipped();
    test_the_handshake_budget_is_the_configured_one();
    test_peer_stream_cycling_is_bounded();
    test_push_on_session_waits_for_start_receiving();
    test_start_receiving_is_inert_where_it_must_be();
    test_ctor_wires_the_base_egress();
    test_factory_refusal_names_the_key();
    test_teardown_table();
    return tr::testing::summary("webtransport");
}
