/**
 * @file
 * @brief The built-in `ws` kind and its DIAL half (#2816).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Every build that has WebSocket compiles this TU; the LISTEN half is its own TU,
 * builtin_transport_ws_listen.cpp, which a build compiles only where the core WS server is the
 * one it serves (the host; a chip target serves WebSocket through its own server link until
 * #2152). The generated register_builtin_transports() calls register_ws_listen_transport
 * first, when that TU is listed, and then this, so a build without the listen TU carries no
 * reference to ws_server_transport_t and answers a `ws` LISTEN with SCHEMA_NOT_FOUND, the
 * answer any kind it does not serve gets. See builtin_transports.hpp.
 */
#include <cstddef>
#include <utility>

#include "libtracer/builtin_transports.hpp"
#include "libtracer/config_reader.hpp"
#include "libtracer/transport_vertex.hpp"
#include "libtracer/transport_ws.hpp"

namespace tr::net {

void register_ws_dial_transport(transport_vertex_t& vertex, mem::mem_backend_t* rx_backend,
                                mem::block_source_t* egress_src, const ws_halves_t& ws) {
    // Built-in `ws`: DIAL = ws_client_transport_t(addr, port) — a nonblocking TCP connect +
    // RFC 6455 opening handshake that complete on the wait (#2857), started on the engine's first
    // dial rather than at creation (see the S5 note below); LISTEN = ws_server_transport_t(port),
    // serving MANY concurrent inbound peers (#362), built by the listen half in @p ws when this
    // build has one (#2816). `keepalive` is ignored by both (PING/PONG is handled at the ws
    // protocol layer).
    //
    // Both halves take the SAME (rx_backend, max_frame) seam tcp/quic/webtransport take,
    // in the same position (#872): every reassembled message fragment is drawn from
    // rx_backend, and `max_frame` — the universal `:settings` key parsed centrally into
    // conn_settings_t — is the declared-length bound a peer may not exceed. Passing
    // `s.max_frame` through is what makes the honored cap the CONFIGURED one; a literal
    // here would be the synthetic limit the doctrine forbids.
    //
    // The two LISTEN-side ws-private keys are parsed HERE from the raw config TLV — the
    // ADR-0043 §5 leanness ruling (as `quic` does for tls/insecure and `can` for ifname/node):
    // neither lands in the shared conn_settings_t, because neither is universal across
    // kinds. Both are ignored on a DIAL (a client has exactly one peer, itself):
    //  - `peer_named` (VALUE u8, nonzero = true; default false) exposes the bus_link_t
    //    facet (ADR-0044), so each inbound peer gets its own return-route identity and
    //    the connection's `:children[]` synthesizes the live peer listing. WITHOUT it a
    //    SPEC-created listener has a null bus() and is a broadcast link — send() fans out
    //    to every open peer and no peer enumeration is reachable in-band at all, which
    //    left ADR-0044's peer-listing story creatable only by direct construction (#408).
    //    On a target that closed the bus module out (`kBusLinks = false`, #375 deliverable
    //    3) asking for it is REFUSED below, not quietly served as FLAT: the key would
    //    otherwise be accepted and mean nothing, which is the silent mode flip the null
    //    `bus()` contract exists to deny.
    //  - `max_peers` (VALUE u32) is the concurrent-peer admission cap (RFC-0006), enforced
    //    as given: a newcomer past it is refused, no admitted peer is evicted. An omitted
    //    key (0) takes kDefaultMaxPeers, never "unbounded".
    // One more ws-private key, honored on BOTH halves:
    //  - `max_handshake` (VALUE u32, bytes; default 0 = kMaxHandshakeBytes, 16 KiB) — the
    //    PRE-AUTH opening-handshake request budget (#934). TIGHTEN-ONLY through
    //    ws_server_transport_t::handshake_cap: a config-writable key may narrow what a host
    //    that has done nothing but complete a TCP connect can make this node buffer, and
    //    must never widen it. Kind-private: an HTTP Upgrade budget is a property of the WS opening
    //    handshake, not of every kind, so it does not belong in the shared conn_settings_t
    //    (ADR-0043 §5 leanness).
    // ws has both a dial and a listen shape, so it is TWO modules (RFC-0014 §1) — but the
    // library registers NEITHER (ADR-0073 §4): the application declares each module under a
    // name IT chooses via register_module (kWsClientSuggestedModule / kWsServerSuggestedModule
    // in transport_ws.hpp are the suggested defaults).
    // RFC-0014 §4 S5 (#1548): `ws` is a POINT-TO-POINT kind, so its DIAL connections are
    // engine-managed — see `kBuiltinPointToPointTraits` for the whole reasoning, including
    // why `self_heal_dial` is build-conditioned. The connect + RFC 6455 opening
    // handshake described above therefore no longer happens at CREATION: creation mints the
    // vertex DORMANT and this thunk runs on the engine's worker, once per dial attempt —
    // which is also what makes a ws client survive a server restart without the connection
    // vertex being torn down and re-created.
    // RE-RUNNABILITY: the thunk captures three raw pointers that outlive the vertex, re-parses
    // its kind-private keys from the raw config bytes the engine kept a copy of, and
    // constructs a FRESH `ws_client_transport_t` per run — including a fresh masked-frame
    // buffer bound to `egress` at construction, so every healed socket is as bounded as
    // the first. As on `tcp`, the engine calls `start_receiving()` once it has wired the
    // socket's sinks.
    // The LISTEN arm never reaches the engine (a LISTEN link binds eagerly, RFC-0014 §4),
    // which is also why the `peer_named` bus facet is unaffected by this flip — it exists
    // only on the listener.
    // #2574: `node` is the vertex's node-wide link memory default, or null; every link this
    // thunk builds draws its io, state and stack from it (`builtin_link_memory`). #2147:
    // `wait` is the node's wait module, or null; every link this thunk builds puts its
    // sockets on it and owns no thread of its own.
    vertex.register_transport_type(
        "ws",
        [rx_backend, egress = builtin_egress(egress_src, vertex.link_memory()), v = &vertex,
         listen = ws.listen](const conn_settings_t& s, const wire::tlv_node_t* raw_config,
                             mem::block_source_t& src) {
            // Four pointers, the factory's inline capacity: the vertex stands in for its
            // node link memory and wait module, both fixed at its construction, which leaves
            // room for the listen half (#2816). The vertex is pinned (non-copyable, so not
            // movable) and owns this factory, so it outlives every run.
            const link_memory_t* node = v->link_memory();
            wait_module_t* wait = v->wait_module();
            const wire::config_reader_t cfg(raw_config);
            const bool peer_named = cfg.flag("peer_named").value_or(false);
            // The bus-module refusal (#375 deliverable 3). TYPE_MISMATCH, the status this
            // factory family already answers an unhonourable `:settings` with — a PERMANENT
            // "this node cannot serve that configuration", not the TRANSIENT TRANSPORT_DOWN a
            // failed bind gets, because no retry will make this build grow a bus facet.
            if constexpr (!kBusLinks)
                if (peer_named)
                    return graph::result_t<transport_ptr_t>(
                        std::unexpected(graph::status_t::TYPE_MISMATCH));
            const auto max_peers = static_cast<std::size_t>(cfg.u32("max_peers").value_or(0));
            const auto max_handshake =
                static_cast<std::size_t>(cfg.u32("max_handshake").value_or(0));
            auto link = dial_or_listen(
                s,
                [&] {
                    // DEFERRED recv thread (#1025): the connection is dialled and handshaken here,
                    // but `transport_vertex_t::make_connection` only wires the receiver a few
                    // steps later (register the vertex, then `fwd_router_t::add_child`). A server
                    // that pushes its state the instant our connect completes has that message in
                    // flight through that whole window, and a recv thread running inside it would
                    // decode it into an empty sink and drop it with no counter moving. The vertex
                    // calls `start_receiving()` once the link is fully wired.
                    //
                    // The egress store goes in HERE, not through `with_egress_source` below:
                    // the client's masked-frame buffer is a `block_array_t` member that binds
                    // its source at construction (#873), so a setter applied afterwards would
                    // leave that one buffer on the process heap. `with_egress_source` still
                    // runs — it is what wires the LISTEN arm and the base gather — and this
                    // argument is what makes the DIAL arm's own buffer agree with it.
                    link_memory_t memory = builtin_link_memory(rx_backend, egress, node);
                    memory.io = egress;
                    return make_checked<ws_client_transport_t>(
                        src, s.addr, s.port,
                        ws_client_config_t{.memory = memory,
                                           .max_frame = s.max_frame,
                                           .wait = wait,
                                           .max_handshake = max_handshake});
                },
                [&]() -> graph::result_t<transport_ptr_t> {
                    if (listen == nullptr)
                        return std::unexpected(graph::status_t::SCHEMA_NOT_FOUND);
                    return listen(
                        ws_listen_args_t{.src = src,
                                         .settings = s,
                                         .memory = builtin_link_memory(rx_backend, egress, node),
                                         .wait = wait,
                                         .max_peers = max_peers,
                                         .peer_named = peer_named,
                                         .max_handshake = max_handshake});
                });
            // The ADR-0079 egress store, wired before the link is handed to the router
            // (#873).
            return with_egress_source(std::move(link), egress);
        },
        kBuiltinPointToPointTraits);
}

}  // namespace tr::net
