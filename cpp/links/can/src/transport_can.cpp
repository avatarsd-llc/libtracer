/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */

#include "libtracer/can/transport_can.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstring>
#include <optional>
#include <utility>

#include "libtracer/core/byteorder.hpp"
#include "libtracer/core/config.hpp"
#include "libtracer/core/config_reader.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/segment.hpp"
#include "libtracer/core/view.hpp"

namespace tr::net {

// CAN is a BUS by construction (ADR-0030): `can_transport_t::bus()` returns `this`
// unconditionally, its peers are an announce census, and its whole addressing model is
// peer-named. So a build that closed the bus module out and then compiles this module is a
// contradiction, not a smaller node — the transport would come up and its peers would be
// unaddressable. Refuse it here, where the module list and the configuration first meet,
// rather than let it link (#375 deliverable 3).
static_assert(kBusLinks,
              "LIBTRACER_TRANSPORT_CAN needs the bus module: a CAN link is peer-named by "
              "construction, and kBusLinks is false by default since v0.17.0. Either bind "
              "`static constexpr bool kBusLinks = true;` in libtracer/config_override.hpp "
              "(ESP-IDF: CONFIG_LIBTRACER_BUS_LINKS=y), or configure "
              "-DLIBTRACER_TRANSPORT_CAN=OFF.");

namespace {

/**
 * @brief The canonical bus-peer name (ADR-0044): 'n' + the node id in decimal, no leading zeros —
 *        deterministic, collision-safe within the bus, and small enough for a stack buffer (13-bit
 *        node => at most 4 digits).
 */
struct peer_name_buf_t {
    std::array<char, 8> buf{};
    std::size_t len = 0;
    [[nodiscard]] std::string_view view() const noexcept {
        return std::string_view(buf.data(), len);
    }
};

[[nodiscard]] peer_name_buf_t format_peer_name(std::uint16_t node) {
    peer_name_buf_t out;
    out.buf[0] = 'n';
    const auto [end, ec] = std::to_chars(out.buf.data() + 1, out.buf.data() + out.buf.size(), node);
    out.len = ec == std::errc{} ? static_cast<std::size_t>(end - out.buf.data()) : 0;
    return out;
}

/**
 * @brief The exact inverse of format_peer_name: nullopt for anything non-canonical (wrong prefix,
 *        empty digits, leading zero, non-digit, out of the node range).
 */
[[nodiscard]] std::optional<std::uint16_t> parse_peer_name(std::string_view name) {
    if (name.size() < 2 || name.front() != 'n') return std::nullopt;
    const std::string_view digits = name.substr(1);
    if (digits.size() > 1 && digits.front() == '0') return std::nullopt;  // non-canonical
    std::uint32_t v = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10u + static_cast<std::uint32_t>(c - '0');
        if (v > can::kNodeMax) return std::nullopt;
    }
    return static_cast<std::uint16_t>(v);
}

/**
 * @brief Reassembly identity for a group is derived purely from the CAN ID: the `node` sub-field
 *        becomes the 16-byte origin and the group's base endpoint becomes the `ts`.
 *
 * Both peers compute it the same way from the same id, so no per-frame origin/ts rides the
 * bus. The base endpoint RECURS (12-bit wrap): see `invalidate_overlapping`'s rule (#909).
 */
tr::net::can_origin_id_t origin_of(std::uint16_t node) {
    tr::net::can_origin_id_t o{};
    o[0] = static_cast<std::uint8_t>(node & 0xFFu);
    o[1] = static_cast<std::uint8_t>((node >> 8) & 0xFFu);
    return o;
}

tr::net::reassembly_key_t key_of(std::uint16_t node, std::uint16_t base_endpoint) {
    return tr::net::reassembly_key_t{origin_of(node), static_cast<std::uint64_t>(base_endpoint)};
}

/**
 * @brief The monotonic stamp the reassembly buffer ages groups against: steady-clock
 *        milliseconds, the same unit `rx_ttl` is expressed in.
 *
 * The buffer holds no clock of its own (it is a pure framing primitive), so the
 * transport — which already reads `steady_clock` once per inbound frame for the
 * ADR-0044 last-heard table — feeds it this.
 */
[[nodiscard]] std::uint64_t stamp_ms(std::chrono::steady_clock::time_point t) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch());
    return static_cast<std::uint64_t>(ms.count());
}

}  // namespace

// socketcan_link_t lives in its OWN translation unit (the socketcan block's
// socketcan_link.cpp on Linux; the esp-idf platform's stub on a chip) — platform selection is a
// build-system concern, never an in-source #ifdef. This TU stays 100% portable:
// the transport talks only to the can_link_t seam.

can_transport_t::can_transport_t(mem::poly_ptr_t<can_link_t> link,
                                 const transport_can_config_t& config)
    : link_(std::move(link)),
      cfg_(config),
      // The node's OWN path is configuration, not peer-provoked state, so it is not drawn
      // from the receive source: a receive store that refuses from the start must shed
      // inbound frames (counted), never stop the node from being built.
      path_(mem::net_source()),
      // The injected-bound seam the reassembly buffer was built around, finally
      // reached (#912): before this it was default-constructed, so max_groups was
      // 0 and its evict-oldest never fired. Every RX table draws from the same
      // injected source — the RX thread never reaches the global heap.
      reasm_(rx_source(config), cfg_.max_groups, cfg_.max_message, cfg_.rx_inflight_bytes),
      learned_(rx_source(config)),
      nodes_(rx_source(config)),
      pending_(rx_source(config)),
      peers_(rx_source(config)) {
    // The advertised path is held here, not borrowed from the caller (a setup call:
    // exhaustion is a sizing bug, ADR-0083).
    if (!path_.assign(config.path)) mem::exhausted_at_init(mem::net_source(), "can path");
    cfg_.path = path_.view();
    // The RX staleness window is derived, not invented: left at zero it tracks the
    // configured peer liveness window, since RX state a peer would have completed
    // is dead once that peer is itself considered gone.
    if (cfg_.rx_ttl <= kCanRxTtlFromPeerTtl) cfg_.rx_ttl = cfg_.peer_ttl;
    // ...and a window that is still non-positive after the derivation means the
    // peer window is itself zero, i.e. NOTHING is live. Normalize it to zero here
    // so all three consumers read one value and read it the same way: the peer
    // enumeration (`now - last_heard > peer_ttl`), the group sweep
    // (`sweep_stale(0)`), and `expire_pending` each then retain only what arrived
    // this instant. Before this, zero meant "instantly expired" to the enumeration
    // and "never expire" to the pending age-out, so a configured `peer_ttl_ms=0`
    // silently disabled the one bound that holds under the default `max_pending=0`
    // — the exact unbounded growth #912 exists to close. A negative window was
    // worse than inconsistent: `static_cast<std::uint64_t>` of it made
    // `sweep_stale` compare against ~1.8e19 and reclaim nothing at all.
    if (cfg_.rx_ttl < std::chrono::milliseconds::zero()) {
        cfg_.rx_ttl = std::chrono::milliseconds::zero();
    }
    // Resolve the slice-byte seam ONCE (#911). `nullptr` means the process net sub-pool
    // (the static arena on an MCU build, not the heap); resolving here rather than
    // branching per slice keeps the RX path at one indirect call either way.
    rx_backend_ = cfg_.rx_backend != nullptr ? cfg_.rx_backend : &tr::mem::net_backend();
    link_->on_receive([this](const can_frame_data_t& f) { on_rx(f); });
    // ...and only NOW does the link begin reading (#1186). The seam is two-phase
    // precisely so this order is expressible: the receiver is installed first, so
    // no inbound frame can reach a transport that has no sink registered yet.
    link_->start();
    // Announce presence at join (ADR-0044): a hello advertise (slice_count == 0)
    // seeds every listener's last-heard table before any data flows, so a fresh
    // node is enumerable immediately. Liveness thereafter refreshes with traffic.
    emit_hello();
}

void can_transport_t::shut_down() {
    // Delivery stops here: every receiver is dropped, so a frame the CAN link still reads is
    // decoded into nothing. The link's own thread is joined when this object is destroyed —
    // `can_link_t` has no stop short of that — and it touches only this valid object. A send
    // after this still reaches the bus: shutting it down stops delivery, not transmission.
    peer_rx_.set(nullptr, nullptr);
    peer_rx_.set_rope(nullptr, nullptr);
    rx_.set(nullptr, nullptr);
    rx_.set_rope(nullptr, nullptr);
}

can_transport_t::~can_transport_t() {
    // Drop the receivers first (both the peer-named slot and the flat fallback);
    // then releasing the link stops its receive thread, which can no longer
    // re-enter a half-destroyed transport.
    peer_rx_.set(nullptr, nullptr);
    peer_rx_.set_rope(nullptr, nullptr);
    rx_.set(nullptr, nullptr);
    rx_.set_rope(nullptr, nullptr);
    link_.reset();
    // Only now is every sender the owner cannot reach gone: a delivery on the receive thread
    // (a router answering the frame it just got) sends through this transport, and only the
    // release above waits that delivery out (#2783). A group still in flight here is the
    // owner's own sender, a teardown-order bug. Asserts-on builds only, and no wait (#2403).
    assert([this] {
        const std::lock_guard lock(tx_m_);
        return tx_in_flight_ == 0;
    }() && "~can_transport_t with a send in flight: quiesce senders first");
    for (const auto& entry : peers_) mem::drop_in(rx_source(cfg_), entry.value);
}

std::optional<can::advertise_t> can_transport_t::learned_binding(std::uint32_t base_can_id,
                                                                 std::span<char> path_out) const {
    const std::lock_guard lock(const_cast<tr::mutex_t&>(rx_m_));
    const binding_t* const b = learned_.find(base_can_id);
    if (b == nullptr) return std::nullopt;
    can::advertise_t adv = b->adv;
    const std::size_t n = std::min(path_out.size(), b->path.size());
    if (n != 0) std::memcpy(path_out.data(), b->path.c_str(), n);
    adv.path = std::string_view(path_out.data(), n);
    return adv;
}

std::uint64_t can_transport_t::dropped_groups() const {
    // reasm_ is plain (non-atomic) RX-thread state, so its counter is read under
    // the ingress lock — introspection, never a hot path.
    const std::lock_guard lock(const_cast<tr::mutex_t&>(rx_m_));
    return reasm_.dropped_groups();
}

std::size_t can_transport_t::pending_slices() const {
    const std::lock_guard lock(const_cast<tr::mutex_t&>(rx_m_));
    return pending_.size();
}

/** @brief The receive state of @p node, created on first use; null when the RX store
 *         refused a new node's entry. Requires `rx_m_` held. */
can_transport_t::node_rx_t* can_transport_t::node_rx(std::uint16_t node) noexcept {
    if (node_rx_t* const known = nodes_.find(node)) return known;
    return nodes_.try_emplace(node, rx_source(cfg_)).value;
}

// --- the bus capability (ADR-0044) -------------------------------------------

void can_transport_t::touch_peer(std::uint16_t node, std::chrono::steady_clock::time_point now) {
    const std::lock_guard lock(peers_m_);
    // Insert-only, one entry per DISTINCT node id ever heard (unlike learned_, which
    // retires overlapping runs — #909): growth tracks the bus population, structurally
    // bounded by the 13-bit id space, never per-frame; an existing entry only refreshes.
    if (peer_entry_t* const* const known = peers_.find(node)) {
        (*known)->last_heard = now;
        return;
    }
    // A new peer: its entry is one block from the RX store. Refused ⇒ the peer simply
    // stays unenumerated until a later frame finds room (receiver pays, counted).
    peer_entry_t* const fresh = mem::make_in<peer_entry_t>(rx_source(cfg_));
    if (fresh == nullptr || !peers_.try_emplace(node, fresh).inserted) {
        if (fresh != nullptr) mem::drop_in(rx_source(cfg_), fresh);
        drops_.count_dropped_rx();
        return;
    }
    fresh->last_heard = now;
    fresh->endpoint.owner_ = this;
    fresh->endpoint.node_.store(node, std::memory_order_relaxed);
}

void can_transport_t::enumerate_peers(const peer_visitor_t& visit) const {
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard lock(peers_m_);
    for (const auto& entry : peers_) {
        if (now - entry.value->last_heard > cfg_.peer_ttl) continue;  // expired = inaudible
        const peer_name_buf_t name = format_peer_name(entry.key);
        visit(name.view());
    }
}

/**
 * @brief Resolve `n<node-id>` to that peer's directed endpoint — IDENTITY-scoped, so
 *        the slot-recycling hazard of @ref bus_link_t::peer_link cannot arise here
 *        (#1153).
 *
 * The name is the peer's own bus node id, not a position: `parse_peer_name` is the exact
 * inverse of `format_peer_name`, the table is keyed by that same node id, and
 * `touch_peer` stamps `endpoint.node_` once on first insert. Name, key and endpoint are
 * therefore one identity that no other peer can ever inherit, and the table is
 * INSERT-ONLY — expiry hides an entry from resolution but never frees or reassigns it.
 * A cached pointer keeps addressing the node it was resolved for, even across an
 * expiry and a later return of that node.
 *
 * What resolution still answers is LIVENESS, not identity: a peer silent past
 * `peer_ttl` stops resolving, and a pointer cached before that keeps sending into a bus
 * nobody is listening on. That is a delivery question, never a misdelivery.
 */
transport_t* can_transport_t::peer_link(std::string_view peer) {
    const std::optional<std::uint16_t> node = parse_peer_name(peer);
    return node ? peer_link_of(peer_handle_t{*node, kAnnouncedPeerGeneration}) : nullptr;
}

transport_t* can_transport_t::peer_link_of(peer_handle_t peer) {
    // The handle's index IS the node id the table is keyed by (`peer_name` is the pure
    // re-formatting of it), so the lookup is the table's own: no name is rendered or parsed on
    // a delivery (#2237). Every handle this bus mints carries `kAnnouncedPeerGeneration`, so
    // any other generation, the invalid handle's zero included, names no peer of this bus.
    if (peer.generation != kAnnouncedPeerGeneration || peer.index > can::kNodeMax) return nullptr;
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard lock(peers_m_);
    peer_entry_t* const* const e = peers_.find(static_cast<std::uint16_t>(peer.index));
    if (e == nullptr || now - (*e)->last_heard > cfg_.peer_ttl) return nullptr;
    return &(*e)->endpoint;
}

std::string_view can_transport_t::peer_name(peer_handle_t peer, std::span<char> scratch) const {
    // A pure re-formatting of the node id the handle's index IS — no `peers_` lookup and no
    // TTL check, deliberately: this answers "what is this handle's NAME", not "is that peer
    // still audible", which is `peer_link`'s question. A generation this bus never mints
    // (the invalid handle's zero included) names no peer of it (#2237).
    if (peer.generation != kAnnouncedPeerGeneration || peer.index > can::kNodeMax) return {};
    const peer_name_buf_t name = format_peer_name(static_cast<std::uint16_t>(peer.index));
    const std::string_view view = name.view();
    if (view.empty() || view.size() > scratch.size()) return {};
    std::copy(view.begin(), view.end(), scratch.begin());
    return std::string_view(scratch.data(), view.size());
}

void can_transport_t::peer_endpoint_t::send(std::span<const std::byte> frame) {
    const std::span<const std::byte> one[1] = {frame};
    owner_->send_impl(one, node_.load(std::memory_order_relaxed));
}

void can_transport_t::peer_endpoint_t::send(std::span<const std::span<const std::byte>> iov) {
    owner_->send_impl(iov, node_.load(std::memory_order_relaxed));
}

std::optional<std::uint16_t> can_transport_t::alloc_base(std::size_t slice_count,
                                                         std::unique_lock<tr::mutex_t>& lock) {
    // Everything here stays in std::size_t. The u16 this used to narrow to was the
    // silent half of #910: a >65535-slice group wrapped `span` (65536 became 0), the
    // reservation then trivially "fit", and the manifest advertised the same wrapped
    // count — a group of 65536 slices announced as a hello. The width the endpoint
    // field can actually hold is asserted below, not assumed by a cast.
    const std::size_t span = slice_count == 0 ? 1 : slice_count;
    // A group occupies CONSECUTIVE slots [base, base+span-1], so one wider than the
    // whole data-endpoint window fits at no base and no wrap rescues it. Refuse it
    // here so the caller never advertises a count it cannot deliver.
    if (span > kCanMaxGroupSlices) return std::nullopt;
    while (static_cast<std::size_t>(next_base_) + span - 1u > can::kEndpointMax) {
        // THE LAP FENCE (#2262). Slices go out without tx_m_, so a group of this lap may
        // still be on its way. Re-issuing its ids before its last slice is out would let
        // the new group's advertise retire its binding mid-group, and its tail would weld
        // onto the new one. So a wrap waits until no group is in flight. It is the only
        // place a sender waits for another one, at most once per lap of the endpoint window.
        // The wait releases tx_m_ and is woken by a group going out: no clock, no timer.
        // The loop re-tests the fit on every wake, so a waiter that finds the allocator
        // already wrapped by another one takes the next base instead of wrapping again.
        if (tx_in_flight_ == 0) {
            next_base_ = kCanFirstDataEndpoint;  // wrap, leaving the control slot free
        } else {
            tx_fence_waits_.fetch_add(1, std::memory_order_relaxed);
            tx_drained_.wait(lock);
        }
    }
    const std::uint16_t base = next_base_;
    next_base_ = static_cast<std::uint16_t>(static_cast<std::size_t>(base) + span);
    return base;
}

void can_transport_t::emit_advertise(const can::advertise_t& adv) {
    // The advertise rides the control ID as an in-order byte stream, sliced into
    // CLASSIC (≤8B, exact-length) windows so no CAN-FD DLC padding can perturb the
    // stream decoder on the far side.
    //
    // It NEVER needed a contiguous buffer (#848): the slicing below walks the stream 8
    // bytes at a time, so it walks TWO sources in order — the 18-byte STACK header, then
    // this node's own `cfg_.path` IN PLACE, with a window free to straddle the join.
    // `emit_advertise` is unconditional in `send_impl`, so the `std::vector` this replaces
    // was a per-send abort() risk under `-fno-exceptions`. Zero allocation, zero drop:
    // 18 bytes of stack and a view of a string this transport already owns for its life.
    std::array<std::byte, can::kAdvertiseHeaderSize> header{};
    if (!can::encode_advertise_header(header, adv, cfg_.path)) {
        // Over-long: emit nothing. Without the manifest no peer can bind the group,
        // so the whole send is lost — counted, not silent (#912).
        drops_.count_dropped_tx();
        return;
    }
    const std::span<const std::byte> parts[2] = {
        std::span<const std::byte>(header),
        std::as_bytes(std::span<const char>(cfg_.path.data(), cfg_.path.size()))};

    emit_windows(parts, {cfg_.version, cfg_.node, kCanControlEndpoint}, 0,
                 tr::net::can::kCanClassicMaxData, false);
}

void can_transport_t::emit_windows(std::span<const std::span<const std::byte>> parts,
                                   const can::can_id_fields_t& fields, std::size_t stride,
                                   std::size_t step, bool fd) {
    // ONE cursor cuts both the advertise and a group's data slices (#2679). It walks the parts
    // in order and fills each window from as many of them as it takes: a join between two
    // parts is not a window boundary, so the wire is byte for byte what a contiguous cut gives
    // (`can::can_frame_at`, the tests' oracle). The memcpy into the frame record is the wire
    // fill, the medium's own; nothing else copies the payload, and nothing is allocated.
    std::size_t part = 0;  // which part the next byte comes from
    std::size_t off = 0;   // read cursor within that part
    for (std::size_t i = 0;; ++i) {
        can_frame_data_t out;
        out.fd = fd;
        std::size_t n = 0;
        while (n < step && part < parts.size()) {
            if (off == parts[part].size()) {
                ++part;
                off = 0;
                continue;
            }
            const std::size_t take = std::min(step - n, parts[part].size() - off);
            std::memcpy(out.data.data() + n, parts[part].data() + off, take);
            n += take;
            off += take;
        }
        if (n == 0) return;  // the stream ended exactly on a window boundary
        // Window i rides endpoint `fields.endpoint + i * stride`: stride 0 keeps the advertise
        // on the control id, stride 1 walks the group's reserved run. Out of range is
        // unreachable (alloc_base reserved the run before the manifest went out); it is kept
        // as a hard, COUNTED stop, so a broken reservation reports the group lost, never
        // half-delivered against a manifest that promised all of it.
        const std::optional<std::uint32_t> id = can::slice_can_id(fields, i * stride);
        if (!id) {
            drops_.count_dropped_tx();
            return;
        }
        out.id = *id;
        // FD rounds the length up to a legal DLC. The pad bytes are already zero (data{} is
        // value-initialized), and the peer trims to group_total_len, so they never reach the
        // delivered frame.
        out.len = static_cast<std::uint8_t>(fd ? tr::net::can::can_fd_dlc_round_up(n) : n);
        link_->write_raw(out);
    }
}

void can_transport_t::emit_hello() {
    // The presence form (ADR-0044): slice_count == 0 binds nothing and precedes no
    // data — it only says "this node is on the bus" and carries its identity path.
    can::advertise_t hello;
    hello.can_id = can::encode_can_id({cfg_.version, cfg_.node, kCanControlEndpoint});
    hello.group = false;
    hello.group_total_len = 0;
    hello.slice_count = 0;
    // `hello.path` stays empty on purpose: emit_advertise announces cfg_.path in place, so
    // filling it here would buy nothing but a per-hello std::string allocation.
    const std::lock_guard lock(tx_m_);
    emit_advertise(hello);
}

void can_transport_t::send(std::span<const std::byte> frame) {
    const std::span<const std::byte> one[1] = {frame};
    send_impl(one, can::kCanBroadcastNode);
}

void can_transport_t::send(std::span<const std::span<const std::byte>> iov) {
    send_impl(iov, can::kCanBroadcastNode);
}

void can_transport_t::send_impl(std::span<const std::span<const std::byte>> iov,
                                std::uint16_t target) {
    std::size_t total = 0;
    for (const std::span<const std::byte>& s : iov) total += s.size();
    if (total == 0) return;

    // The slices are cut straight from the caller's spans (#2661, #2679). Every slice is
    // written inside this call, so the bytes need no owner beyond the caller's: no gather, no
    // owned copy, no draw from any store. A routed frame used to take the base gather (one
    // block from the egress store) and then a value-pool copy, two payload copies per frame.
    const std::size_t step = tr::net::can::can_max_data(cfg_.mode);
    const std::size_t count = (total + step - 1) / step;

    // RESERVE FIRST, then advertise (#910). The manifest is a promise of `slice_count`
    // slices, and it used to be emitted before the loop that discovers the endpoint
    // window is too small — so a group over the window advertised N and sent N-1, and
    // every receiver on the bus pinned a reassembly group that could never complete.
    // Reserving here makes the promise checkable before it is made. The alternative
    // shape — advertise, then retract — was declined: a retraction is a SECOND wire
    // concern (a new control-frame semantic every peer must implement, and one that
    // is itself lossy on the medium that lost the tail slices), where the capacity is
    // a purely local fact the sender already holds.
    //
    // tx_m_ covers ONLY the reservation and the advertise (#2262). Those two are what
    // must not interleave: the advertise is one byte stream on this node's single control
    // id, and the reservation is the allocator. The data slices below go out WITHOUT the
    // lock: each group owns a disjoint run of slice ids, so another sender's frames between
    // two of its slices cannot be mistaken for one of them. Holding tx_m_ across the loop
    // made every other sender on this transport wait out the whole group's driver
    // back-pressure, about 2,050 frames for a 16 KiB classic group.
    std::unique_lock lock(tx_m_);
    const std::optional<std::uint16_t> base_ep = alloc_base(count, lock);
    if (!base_ep) {
        drops_.count_dropped_tx();  // whole group refused, nothing said
        return;
    }
    const can::can_id_fields_t base_fields{cfg_.version, cfg_.node, *base_ep};

    // The manifest carries the exact total length (so the peer trims FD padding),
    // the slice count (totality opt-in → trailing-drop detection), and — for a
    // per-peer directed send (ADR-0044) — the target node id.
    can::advertise_t adv;
    adv.can_id = can::encode_can_id(base_fields);
    adv.group = count > 1;
    adv.group_total_len = static_cast<std::uint32_t>(total);
    adv.slice_count = static_cast<std::uint16_t>(count);
    adv.target = target;
    // `adv.path` stays empty: emit_advertise walks cfg_.path in place. Copying it here
    // would put a std::string allocation back on EVERY send — the very thing #848 removes.
    emit_advertise(adv);
    ++tx_in_flight_;  // this group's slice run stays reserved until its last slice is out
    lock.unlock();

    emit_windows(iov, base_fields, 1, step, cfg_.mode == tr::net::can::can_frame_mode_t::FD);
    lock.lock();
    --tx_in_flight_;
    tx_drained_.notify_all();  // a fence waiter re-tests its own predicate
}

void can_transport_t::on_rx(const can_frame_data_t& frame) {
    const auto fields = can::decode_can_id(frame.id);
    if (!fields) return;
    // Discovery-layer versioning (ADR-0030): a distinct version prefix is a
    // disjoint protocol band — frames outside ours are not ours to interpret.
    if (fields->version != cfg_.version) return;
    // Self-echo guard (e.g. CAN_RAW_RECV_OWN_MSGS, or a second local socket):
    // our own frames neither feed the map nor make us our own peer.
    if (fields->node == cfg_.node) return;
    // One clock read per inbound frame, shared by the ADR-0044 last-heard table and
    // the RX age-out below — the RX path's only notion of "now".
    const auto now = std::chrono::steady_clock::now();
    // ANY valid same-version frame from another node is a liveness signal —
    // the last-heard table (ADR-0044) is refreshed before the payload is parsed.
    touch_peer(fields->node, now);

    const std::lock_guard lock(rx_m_);
    rx_now_ = now;
    reasm_.set_now(stamp_ms(now));
    // Age out parked slices on EVERY inbound frame, not just on a park: a bus that
    // stops emitting unmatched data must still shed what it already parked.
    expire_pending();
    if (fields->endpoint == kCanControlEndpoint) {
        // Accumulate the per-node advertise byte stream and pop every complete frame.
        node_rx_t* const node = node_rx(fields->node);
        const std::span<const std::byte> in = frame.bytes();
        if (node == nullptr || !node->control.append(in.data(), in.size())) {
            // The RX store refused the control stream's growth: this frame's bytes are
            // lost, which the resync below recovers from like any lost control frame.
            drops_.count_dropped_rx();
            return;
        }
        mem::bytes_t& buf = node->control;
        // Every decoded advertise is learned (its path copied) before the stream moves, so
        // the consumed prefix is dropped once, after the loop.
        std::size_t off = 0;
        while (off < buf.size()) {
            const std::span<const std::byte> rest(buf.data() + off, buf.size() - off);
            const auto decoded = can::decode_advertise(rest);
            if (decoded) {
                learn_advertise(decoded->first, frame.id);
                off += decoded->second;
                continue;
            }
            // Not decodable from the front. A plausible prefix just needs more
            // bytes; anything else is a fragment (a mid-stream join saw the tail
            // of an in-flight advertise, or a lost control frame tore one) —
            // resynchronize by dropping bytes up to the next plausible boundary,
            // or the stream wedges permanently on the garbage prefix.
            if (can::advertise_prefix_plausible(rest)) break;
            std::size_t skip = 1;
            while (skip < rest.size() &&
                   std::to_integer<std::uint8_t>(rest[skip]) != can::kAdvertiseMagic) {
                ++skip;
            }
            off += skip;
        }
        const std::size_t kept = buf.size() - off;
        if (kept != 0 && off != 0) std::memmove(buf.data(), buf.data() + off, kept);
        while (buf.size() > kept) buf.pop_back();
        return;
    }
    process_data(frame);
}

void can_transport_t::learn_advertise(const can::advertise_t& adv, std::uint32_t carrier_id) {
    // The on-advertise stale-group sweep (#912). Every group is created by an
    // advertise, so this is the cadence that sees every group. `erase` is reached
    // only after `is_complete`, so a group a lost advertise or a lost data slice
    // left permanently incomplete is pinned until something ages it out — this.
    reasm_.sweep_stale(static_cast<std::uint64_t>(cfg_.rx_ttl.count()));

    // The hello/presence form (slice_count == 0) binds nothing — its liveness
    // effect already landed in touch_peer on the frame that carried it.
    if (adv.slice_count == 0) return;
    // A node advertises only its own data slots, in its own version band, on its own control
    // ID (#2203): the advertised id's `version | node` bits must be the carrying frame's. One
    // compare refuses another node's or another version's slots and an id no CAN frame could
    // carry (>29 bits) alike, each counted. The carrier is a decoded 29-bit id of our version,
    // so after it `base` is always engaged.
    if ((adv.can_id >> can::kEndpointBits) != (carrier_id >> can::kEndpointBits)) {
        drops_.count_dropped_rx();
        return;
    }
    // Decoded BEFORE the insert: the endpoint run the invalidation below is computed from it.
    const auto base = can::decode_can_id(adv.can_id);
    // A directed group addressed to another node (ADR-0044) is learned so its
    // data slices are recognized and CONSUMED, but never reassembled/delivered.
    const bool deliver = adv.target == can::kCanBroadcastNode || adv.target == cfg_.node;
    // THE LAP TEST (#1011). `alloc_base` hands out strictly ascending bases and wraps
    // to kCanFirstDataEndpoint when a reservation runs off the end of the window, so a
    // base that does NOT exceed the last one this node placed is proof its allocator
    // came round. Keyed on the advertised id's node, which the check above made the
    // carrying frame's too, so it matches exactly what process_data resolves against.
    //
    // `<=` rather than `<` on purpose: within one lap the next base is the previous
    // one plus a slice count of at least 1, so equality is unreachable from a
    // conforming producer and can only mean a full revolution (or a duplicate frame).
    // The spurious direction is safe — a false lap only retires OLDER bindings, and
    // the fresh one is cleared of the mark right after, so it always starts current.
    //
    // The endpoint space wraps by design, so this base has been used before (#909).
    // Retire whatever still claims these slots BEFORE the fresh binding lands. A binding under
    // this very id is left in its slot, its group discarded, and is rewritten below.
    const bool kept = invalidate_overlapping(*base, adv.slice_count);
    // The binding owns its path: `adv.path` views the control stream, which moves on. A
    // refusal of the node's entry, the binding or its path binds nothing, and is counted.
    // A NEW binding past the link's cap is refused the same way, never evicting (#2203); the
    // slot kept for this very id above is a rewrite, so the cap never refuses a re-issue.
    node_rx_t* const node = node_rx(base->node);
    const bool at_cap = learned_.size() - kept >= graph::config_t::kCanLearnedBindings;
    binding_t* const bound =
        at_cap
            ? nullptr
            : learned_
                  .try_emplace(adv.can_id, binding_t{adv, mem::string_t(rx_source(cfg_)), deliver})
                  .value;
    if (node == nullptr || bound == nullptr || !bound->path.assign(adv.path)) {
        (void)learned_.erase(adv.can_id);
        dropped_binding_cap_.fetch_add(at_cap, std::memory_order_relaxed);
        drops_.count_dropped_rx(!at_cap);
        return;
    }
    // Rewritten whether the entry is new or the reused slot above (a no-op for a new one).
    bound->adv = adv;
    bound->deliver = deliver;
    if (base->endpoint <= node->last_base) mark_prior_lap(base->node);
    node->last_base = base->endpoint;
    bound->adv.path = bound->path.view();
    bound->prior_lap = false;  // the fresh binding is current, whatever the lap test marked
    // Admit the group: ONE segment of the advertised total, drawn from this link's own receive
    // backend (#2258), so the receiver pays for the size its peer announced, within this link's
    // `max_message` and `rx_inflight_bytes`. A classic link
    // takes classic slice widths only, so an FD-sized claim on one is refused like any geometry
    // that cannot carry its total. A refusal (geometry, backend or table) ticks dropped_groups;
    // the group's slices then find no group and tick dropped_rx.
    // The endpoint slots left from the base bound the count: a run past the window can never
    // be filled, so it is refused rather than drawn.
    if (deliver)
        (void)reasm_.open_group(key_of(base->node, base->endpoint), adv.slice_count,
                                adv.group_total_len, can::can_max_data(cfg_.mode),
                                can::kEndpointMax + 1u - base->endpoint, *rx_backend_);

    // A data frame may have arrived ahead of its manifest (cross-ID arbitration);
    // re-drive any now-matchable pending slices. Compact in place and lift only the
    // matches into one batch drawn from the SAME injected source — the old two-vector
    // rebuild reallocated the whole queue from the global heap on every advertise. The
    // batch is reserved up front; a refused reservation sheds the matches, counted.
    mem::block_array_t<pending_slice_t> ready(pending_.source());
    (void)ready.reserve(pending_.size());  // one block; a refusal leaves push_back to try
    std::size_t keep = 0;
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        const pending_slice_t& p = pending_[i];
        // In the advertised run: the same `version | node` bits as the advertise, and one
        // unsigned compare on the endpoint covers both ends (below the base wraps past the
        // count). A parked frame's id was decoded on arrival, so it is a 29-bit id.
        if ((p.frame.id >> can::kEndpointBits) == (adv.can_id >> can::kEndpointBits) &&
            p.frame.id - adv.can_id < adv.slice_count) {
            // A refused lift sheds that slice, counted.
            drops_.count_dropped_rx(static_cast<std::size_t>(!ready.push_back(p)));
        } else {
            pending_[keep++] = p;
        }
    }
    while (pending_.size() > keep) pending_.pop_back();
    for (const auto& p : ready) process_data(p.frame);
}

/**
 * @brief Retire every same-node binding whose endpoint run overlaps the one a fresh
 *        advertise claims — and the reassembly group each was feeding (#909).
 *
 * The endpoint sub-field is 12 bits and `alloc_base` wraps it back to
 * @ref kCanFirstDataEndpoint when the window is exhausted, so a base RECURS after the
 * space is consumed — routine, not exceptional. Before this, `learned_` was written
 * only via `operator[]` on the exact base id and never erased, which aliased two ways
 * once a run was reused:
 *
 *  1. **The stale binding shadowed the live one.** `process_data` takes the FIRST
 *     `learned_` entry (ascending base order) whose `[base, base + slice_count)`
 *     contains the slice's endpoint, so a wider stale range with a lower base won the
 *     scan and filed the slice under the wrong group at the wrong index — bytes of one
 *     payload landing inside another.
 *  2. **The reassembly key collided.** The group key is `(origin, base endpoint)`, so a
 *     recurring base merged slices left over from an incomplete group into the fresh
 *     one. `is_complete` could then be satisfied by a MIX of old and new slices and a
 *     byte-corrupted frame was delivered as valid — silent, not a crash.
 *
 * Both close on one invariant, enforced here: **at most one binding may claim an
 * endpoint slot of a node, and a reassembly group lives exactly as long as the binding
 * that feeds it.** A group is only ever fed through a live binding (`process_data`
 * resolves one before it touches the buffer) and its key is derived from that binding's
 * base, so two groups can share a key only if two bindings share a base — which this
 * makes impossible. No epoch, no generation, and no bound that is not the wire's: the
 * overlap test is arithmetic on the CAN ID's own endpoint field.
 *
 * A second advertise over a range is, by construction, a NEW group: this transport
 * emits one manifest per `send`, so the same run is only re-announced after the
 * allocator has come round again. The stale group's buffered slices are therefore
 * unreachable — nothing will ever resolve to them — and @ref can_reassembly_t::discard
 * reclaims them and counts them on `dropped_groups`, exactly as an `rx_ttl` age-out or
 * a `max_groups` eviction does.
 *
 * @param base        The fields of the fresh binding's base id (its endpoint is slot 0).
 * @param slice_count The fresh binding's slice count; never 0 (hello returns earlier).
 * @return Whether a binding under the fresh run's own id was kept for rewriting in place.
 * @note Requires `rx_m_` held.
 */
bool can_transport_t::invalidate_overlapping(const can::can_id_fields_t& base,
                                             std::uint16_t slice_count) {
    // Half-open runs in the endpoint field's own units. Widened to u32 only so the
    // upper edge of a non-conforming peer's over-long slice_count cannot wrap the u16
    // it is compared in; the values themselves are the wire's.
    const std::uint32_t lo = base.endpoint;
    const std::uint32_t hi = lo + slice_count;
    // Only this node's runs from just below `lo` up to `hi` can overlap, and they are one
    // contiguous range of the map: the id is `version | node | endpoint`, so a node's bindings
    // sort by base endpoint. Its runs never overlap one another (this function keeps it so),
    // so at most ONE run starting below `lo` reaches into it, the nearest one. The walk is
    // bounded by the fresh run's length, not by the table (#2049).
    const std::uint32_t lo_id = can::encode_can_id(base);
    std::size_t i = learned_.lower_bound(lo_id);
    i -= static_cast<std::size_t>(i != 0);
    bool kept = false;
    while (i < learned_.size() && learned_.at(i).key < lo_id - lo + hi) {
        const auto stale = can::decode_can_id(learned_.at(i).key);
        // A different node's slots are a different address space entirely — the node
        // sub-field is part of the id, so only THIS node's runs can be aliased.
        if (!stale || stale->node != base.node) {
            ++i;
            continue;
        }
        const std::uint32_t s_lo = stale->endpoint;
        const std::uint32_t s_hi = s_lo + learned_.at(i).value.adv.slice_count;
        if (s_hi <= lo || hi <= s_lo) {  // disjoint runs — untouched
            ++i;
            continue;
        }
        // Ordered discard-then-erase: the key is derived from the entry being erased.
        // `discard` is a no-op returning false when the binding never accumulated a
        // group (a directed group addressed elsewhere, or one whose slices are all
        // still in flight), so nothing is counted that was not actually reclaimed.
        reasm_.discard(key_of(stale->node, stale->endpoint));
        // A binding under the fresh run's own id keeps its slot: learn_advertise rewrites it
        // in place. That is the steady state (a lapped allocator re-issues the same base), and
        // an erase plus a re-insert shifted every binding above it twice per advertise (#2049).
        if (learned_.at(i).key == lo_id) {
            kept = true;
            ++i;
            continue;
        }
        learned_.erase_at(i);  // index `i` now holds the next binding
    }
    return kept;
}

/**
 * @brief Mark every binding of @p node as belonging to a PRIOR lap of its endpoint
 *        allocator — the half of the aliasing that overlap arithmetic cannot see (#1011).
 *
 * @ref invalidate_overlapping closes the case where a re-issued run *overlaps* a stale
 * binding. It deliberately skips DISJOINT runs, and correctly so: a run nobody has
 * re-issued is not aliased. But "not aliased" is not "still live". Once the allocator
 * has lapped, a binding it skipped over is a promise about slices that were emitted a
 * whole revolution ago and, being incomplete, never will be. Data frames for the groups
 * now occupying nearby slots carry no manifest of their own once their advertise is lost
 * on the bus — a data frame is `version|node|endpoint` and nothing else — so they resolve
 * first-match to that survivor and complete its stale group with foreign bytes.
 *
 * The lap is the smallest state that makes "no advertise in this lap" decidable, and it
 * is derived rather than invented: the producer's `alloc_base` is monotone within a lap
 * and resets to @ref kCanFirstDataEndpoint at the wrap, so a base that fails to advance
 * IS the wrap, observed. No generation on the wire (ADR-0077 option 1, still declined —
 * the 29 bits are spent), no epoch framework, no clock. One `std::uint16_t` per node
 * remembers where the allocator was; one flag per binding remembers which side of the
 * revolution it fell on, in padding the struct already carried.
 *
 * A marked binding is NOT erased. Erasing it would send its slices to the pending park
 * instead, where a later advertise for that run could re-drive them into a fresh group —
 * the parked-slice residue, a distinct mechanism this change is explicitly not
 * conflating with. Keeping the binding makes every stale slice resolve, be refused, and
 * be COUNTED, one tick each.
 *
 * @note Requires `rx_m_` held.
 */
void can_transport_t::mark_prior_lap(std::uint16_t node) {
    for (auto& entry : learned_) {
        const auto fields = can::decode_can_id(entry.key);
        if (fields && fields->node == node) entry.value.prior_lap = true;
    }
}

void can_transport_t::process_data(const can_frame_data_t& frame) {
    const auto fields = can::decode_can_id(frame.id);
    if (!fields) return;

    // Find the binding whose [base, base+slice_count) endpoint range owns this id. A node's
    // runs never overlap (invalidate_overlapping) and sort by base, so the only candidate is
    // the nearest binding at or below this id: one binary search, where the scan it replaces
    // walked every binding of every node on every data frame (#2049).
    const std::size_t at = learned_.lower_bound(can::encode_can_id(*fields) + 1);
    const binding_t* binding = nullptr;
    std::uint16_t base_ep = 0;
    if (const auto base = at == 0 ? std::nullopt : can::decode_can_id(learned_.at(at - 1).key);
        base && base->node == fields->node &&
        static_cast<std::uint32_t>(fields->endpoint - base->endpoint) <
            learned_.at(at - 1).value.adv.slice_count) {
        binding = &learned_.at(at - 1).value;
        base_ep = base->endpoint;
    }
    if (!binding) {
        park_pending(frame);  // hold until its advertise lands — bounded and aged
        return;
    }
    // A directed group addressed to another node (ADR-0044): recognized, consumed,
    // dropped — no reassembly buffer is spent on a neighbour's traffic.
    if (!binding->deliver) return;

    const tr::net::reassembly_key_t key = key_of(fields->node, base_ep);
    // REFUSE RATHER THAN WELD (#1011). The binding this slice resolved to was learned
    // before the producer's endpoint allocator came round, so no advertise of the
    // current lap stands behind it: whatever manifest governed these slots is a
    // revolution old, and the slice in hand belongs to some group whose own advertise
    // was lost. Completing the stale group would deliver two payloads welded into one
    // frame, trimmed to the length the STALE manifest promised — byte-corrupt at
    // exactly the size the receiver expects, which is why it has to be refused here
    // rather than detected downstream.
    //
    // The disposition is the one already chosen for the fabricated-empty-slice and
    // DLC-0 cases: drop the WHOLE group (its surviving slices can never be completed
    // into anything true) and count. `discard` is a no-op returning false when the
    // binding never accumulated one, so `dropped_groups` moves once per group while
    // this counter moves once per refused slice. The binding is left in place
    // deliberately — see mark_prior_lap.
    //
    // Common-path cost: one test of a bool that shares a cache line with the
    // `deliver` flag read on the line above. No lookup, no clock, no allocation.
    if (binding->prior_lap) {
        reasm_.discard(key);
        dropped_stale_binding_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const std::uint32_t index = static_cast<std::uint32_t>(fields->endpoint - base_ep);
    // The slice is copied into the group's one segment, at its place. A slice the group cannot
    // take truthfully is refused: no group admitted (a refused or never-sent advertise), an
    // index past the count, or a data field shorter than its place, which includes the DLC-0
    // frame a non-conforming peer could send (#911). A refusal drops the WHOLE group, since its
    // surviving slices can never be completed into anything true: the slice ticks dropped_rx
    // and `discard` ticks dropped_groups. Never fabricate.
    if (!reasm_.add_slice(key, index, frame.bytes())) {
        reasm_.discard(key);
        drops_.count_dropped_rx();
        return;
    }
    // The learned binding is kept: the identity↔path map persists past delivery and is
    // retired only when a fresh advertise claims its endpoint run (#909). `take` frees only the
    // group: the bytes reached the receiver, so nothing was lost and nothing is counted. The
    // value is already trimmed to the advertised total, so CAN-FD DLC padding never reaches it.
    std::optional<tr::view::view_t> whole = reasm_.take(key);
    if (whole) deliver(fields->node, tr::view::rope_t(*std::move(whole)));
}

/**
 * @brief Park a data slice whose advertise has not landed — bounded in count, counted on drop.
 *
 * The unbounded park this replaces was reachable by any bus peer: a data frame on a
 * never-advertised endpoint was appended and, since the only drain is the
 * covered-range re-drive in @ref learn_advertise, never reclaimed (#912). The count
 * ceiling is the injected `max_pending`, never a magic number; the age ceiling is
 * @ref expire_pending.
 */
void can_transport_t::park_pending(const can_frame_data_t& frame) {
    // Evict the OLDEST parked slices to make room — append order is arrival order,
    // so the front is oldest. A newly arrived slice is the one most likely to have
    // its advertise still in flight, so it is the one worth keeping.
    if (cfg_.max_pending != 0 && pending_.size() >= cfg_.max_pending) {
        const std::size_t over = pending_.size() + 1 - cfg_.max_pending;
        pending_.erase_front(over);
        drops_.count_dropped_rx(over);
    }
    // A refused park is the same counted drop an evicted one is (receiver pays).
    if (!pending_.push_back(pending_slice_t{frame, rx_now_})) drops_.count_dropped_rx();
}

/**
 * @brief Drop parked slices older than `rx_ttl` — the age-out that holds under the
 *        shipped default config, where the count caps are opt-in.
 *
 * A parked slice waits for an advertise that, on a bus that drops control frames,
 * may never come. Arrival order is insertion order, so every stale entry is a
 * contiguous prefix and the scan stops at the first live one.
 */
void can_transport_t::expire_pending() {
    // No `rx_ttl <= 0` early-out. The constructor normalized the window to
    // non-negative, and zero here means the same thing it means to the peer
    // enumeration and to `sweep_stale(0)`: nothing but this instant is retained.
    // Disabling the sweep on zero was how a configured `peer_ttl_ms=0` re-opened
    // unbounded RX growth under the default `max_pending=0`.
    if (pending_.empty()) return;
    const auto cutoff = rx_now_ - cfg_.rx_ttl;
    std::size_t stale = 0;
    while (stale < pending_.size() && pending_[stale].arrived < cutoff) ++stale;
    if (stale == 0) return;
    pending_.erase_front(stale);
    drops_.count_dropped_rx(stale);
}

void can_transport_t::deliver(std::uint16_t src_node, tr::view::rope_t frame) {
    // The sender's bus name becomes the FWD hop's inbound NAME (ADR-0044), so a
    // reply routes back to exactly that peer, directed. The slot performs the
    // tier select (ADR-0053 §5): a rope sink takes the reassembled rope as-is,
    // zero-copy; a span-only sink pays the single materialize into the heap
    // backend (its borrowed span must be contiguous — the legitimate
    // bridge-boundary copy).
    //
    // Precedence per the bus_link_t contract: the peer-named slot when any peer
    // sink is installed; otherwise the flat transport_t slot (the frame without
    // its peer name) — a single-peer consumer needs no bus facet. A frame the
    // slot could not hand up (a span-only sink whose materialize was refused,
    // #2504) is a `dropped_rx`.
    if (peer_rx_.has_any()) {
        // The HANDLE, not the name (#1294): a CAN peer's identity is its node id, so the
        // handle is that id at the announce-census constant generation and the name the
        // router grows into `src` is resolved back from it by `peer_name`.
        drops_.count_dropped_rx(static_cast<std::size_t>(!peer_rx_.deliver_rope(
            peer_handle_t{src_node, can_transport_t::kAnnouncedPeerGeneration}, std::move(frame))));
        return;
    }
    if (rx_.has_any()) {
        drops_.count_dropped_rx(static_cast<std::size_t>(!rx_.deliver_rope(std::move(frame))));
        return;
    }
    // Neither slot holds a sink: the #1103 sink-install window — the transport
    // exists (link receiving, RX callback registered) but `make_connection` has
    // not reached `add_child` yet, and on a bus any bystander traffic lands in
    // that span unprovoked. ADR-0081 §4's drop arm: dropped HERE with its own
    // named counter, never parked in the library, and ingestion is never gated
    // (on_rx keeps running, so `last_heard` and both sweeps stay live). A sink
    // cleared in the has_any→deliver_rope gap (teardown's sink clear) ticks
    // `dropped_rx` above instead; the frame is dropped and counted either way.
    dropped_presink_.fetch_add(1, std::memory_order_relaxed);
}

// --- the `can` catalog factory (ADR-0027 / ADR-0043 §5 / ADR-0044) -----------

transport_factory_t can_transport_factory(mem::block_source_t* reasm_src,
                                          mem::mem_backend_t* rx_backend, wait_module_t* wait) {
    return [reasm_src, rx_backend, wait](const conn_settings_t& /*settings*/,
                                         const wire::tlv_node_t* raw_config,
                                         mem::block_source_t& src) -> transport_result_t {
        // Every CAN-private key is parsed HERE from the raw config TLV (the
        // ADR-0043 §5 leanness ruling): nothing CAN-shaped lands in the shared
        // conn_settings_t. The shared config_reader_t walk, CAN's own keys.
        // Both views borrow the raw config, which outlives this call; the transport
        // and the link copy what they keep.
        std::string_view ifname;
        transport_can_config_t cfg;
        const wire::config_reader_t reader(raw_config);
        if (const auto v = reader.name("ifname")) ifname = *v;
        if (const auto v = reader.name("path")) cfg.path = *v;
        const auto node = reader.u16("node");  // required: its absence is refused below
        cfg.node = node.value_or(0);
        if (const auto v = reader.u8("version")) cfg.version = *v;
        if (const auto v = reader.flag("fd"))
            cfg.mode =
                *v ? tr::net::can::can_frame_mode_t::FD : tr::net::can::can_frame_mode_t::CLASSIC;
        if (const auto v = reader.u32("peer_ttl_ms")) cfg.peer_ttl = std::chrono::milliseconds(*v);
        // The ingress bounds (#912). Without these keys the reassembly buffer's
        // evict-oldest seam was unreachable from production config at all — the
        // buffer was default-constructed with max_groups == 0. The RX source
        // cannot ride a config TLV (it is a pointer, not a wire value), so it is
        // injected at factory-registration time instead (null = the net sub-pool).
        cfg.reasm_src = reasm_src;
        // Same reasoning one seam over (#911): the slice-byte backend is a pointer, so
        // it rides the factory registration, not the config TLV. nullptr = process net sub-pool.
        cfg.rx_backend = rx_backend;
        if (const auto v = reader.u32("max_groups")) cfg.max_groups = static_cast<std::size_t>(*v);
        if (const auto v = reader.u32("max_pending"))
            cfg.max_pending = static_cast<std::size_t>(*v);
        if (const auto v = reader.u32("rx_ttl_ms")) cfg.rx_ttl = std::chrono::milliseconds(*v);
        if (ifname.empty()) return refuse_key(graph::status_t::TYPE_MISMATCH, "ifname");
        if (!node || cfg.node > can::kNodeMax)
            return refuse_key(graph::status_t::TYPE_MISMATCH, "node");
        if (cfg.version > can::kVersionMax)
            return refuse_key(graph::status_t::TYPE_MISMATCH, "version");
        // The link and the transport are drawn from `src`, the receiving vertex's
        // store (#1780).
        mem::poly_ptr_t<socketcan_link_t> link =
            mem::make_poly<socketcan_link_t>(src, ifname, std::size_t{0}, wait);
        if (!link) return std::unexpected(graph::status_t::BACKPRESSURE);
        // The kernel would not open the interface — the link is down, not the address
        // wrong (#929). So is one given no wait module on a build without link threads
        // (#3384): it opened nothing.
        if (!link->ok()) return std::unexpected(graph::status_t::TRANSPORT_DOWN);
        mem::poly_ptr_t<can_transport_t> t =
            mem::make_poly<can_transport_t>(src, mem::poly_ptr_t<can_link_t>(std::move(link)), cfg);
        if (!t) return std::unexpected(graph::status_t::BACKPRESSURE);
        return transport_ptr_t(std::move(t));
    };
}

}  // namespace tr::net
