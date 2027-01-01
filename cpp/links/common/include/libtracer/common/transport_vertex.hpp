/**
 * @file
 * @brief A transport and each connection inside it as a first-class `/net` vertex (ADR-0027).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * #83 — a transport, and each connection inside it, as a first-class `/` vertex
 * (ADR-0027): connections appear in the graph as `/net/<module>/<conn>` vertices —
 * created by a `SPEC` write to the module's creator endpoint `/net/<module>/conn`
 * (RFC-0014 §2, the ONE wire creation door since S7 retired the `:children[]`
 * spelling), `:settings`-readable, `await`-able for link up/down.
 *
 * The production path is CONFIG-CONSTRUCTED sockets: the SPEC's `config` names a
 * transport `kind` (`udp`, `ws`, or any kind registered via
 * @ref tr::net::transport_vertex_t::register_transport_type), and the connection vertex
 * constructs and OWNS the real socket transport from its parsed
 * @ref tr::net::conn_settings_t, wiring it into the router exactly as a hand-supplied link.
 * @ref tr::net::transport_vertex_t::provide_link remains the test/manual seam (loopback
 * channels, exotic transports) and takes precedence when staged.
 *
 * SOLID / layering: the graph owns the *addressing* and the generic write gate; this
 * `tr::net` seam owns the whole creation semantics behind the creator endpoint — it
 * parses the connection's transport-private `{addr, port, kind}` config, composes the
 * `/net/<module>/<name>` key and wires the transport into the router. L4 (`graph`) never
 * learns what a transport module is; the endpoint is an ordinary `role_t::HANDLER` vertex
 * to it, and the one thing it learns is that a handler may say which ACL right a written
 * payload TYPE costs (RFC-0014 Amendment 2).
 */
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "libtracer/common/transport_factory.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/key_view.hpp"
#include "libtracer/core/link_kind.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_sorted_map.hpp"
#include "libtracer/core/mem_source.hpp"
#include "libtracer/core/mem_string.hpp"
#include "libtracer/core/sync.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/platform/sync.hpp"
#include "libtracer/platform/thread_id.hpp"

namespace tr::net {

class wait_module_t;  // wait.hpp: the node's one wait module (#2147)

class fwd_router_t;
class self_heal_link_t;

/**
 * @brief Tag selecting the SLIM @ref transport_vertex_t ctor — the one that does
 *        NOT auto-register the built-in udp/tcp/ws transport factories.
 *
 * The default ctor is batteries-included: it registers the built-in socket
 * factories so a full node can create udp/tcp/ws connections from a SPEC `kind`.
 * A slim node binds its links DIRECTLY instead — @ref transport_vertex_t::provide_link stages a
 * hand-constructed transport and a creator-endpoint `SPEC` wires it in (the way the
 * device/VB nodes stage their ws and CAN links) — so it never routes creation
 * through the built-in factories. Yet while the ctor hard-references
 * `register_builtin_transports`, the linker must keep udp+tcp+ws (and their
 * factory glue) even on a node that binds none of them: constructing the `/net`
 * vertex pulls all three in. Passing @ref slim_net_t selects a ctor whose
 * translation-unit graph never names `register_builtin_transports`, so on a
 * `--gc-sections` target the unbound factories — and the transport TUs nothing
 * else references — garbage-collect. A slim node re-adds exactly the factories it
 * wants via @ref transport_vertex_t::register_transport_type (or a hand-picked
 * register_*_transport).
 *
 * NON-BREAKING: the default (full-node) ctor is unchanged, so existing consumers
 * keep the auto-registered builtins; only a node that opts in with this tag sheds
 * them. Compile-time (not a runtime flag) precisely so the reference is absent
 * from the slim TU and the GC can fire.
 */
struct slim_net_t {
    explicit slim_net_t() = default;
};
/** @brief The `slim_net_t` tag value a slim node passes to opt out of the builtins. */
inline constexpr slim_net_t slim_net{};

/**
 * @brief The value shape of one catalogued config key — the `dtype` of its `conn:schema`
 *        record, and the one fact the creator endpoint validates a `SPEC` against.
 *
 * Each enumerator names a value spelling the shared config walk (@ref tr::wire::config_reader_t)
 * already reads, so the catalog can describe exactly what a factory will accept and nothing
 * the walk cannot check: a `NAME` text value, or a little-endian unsigned `VALUE` of an
 * EXACT width (the walk ignores any other width, #928). The `:schema` spelling of each is
 * @ref to_string — the RFC-0013 §B `dtype` vocabulary.
 */
enum class conn_dtype_t : std::uint8_t {
    UTF8 = 0, /**< @brief A `NAME` value child (text). `"utf8"`. */
    BOOL = 1, /**< @brief A 1-byte `VALUE`, nonzero ⇒ true (the walk's `flag`). `"bool"`. */
    U8 = 2,   /**< @brief A 1-byte `VALUE`. `"u8"`. */
    U16 = 3,  /**< @brief A 2-byte little-endian `VALUE`. `"u16"`. */
    U32 = 4,  /**< @brief A 4-byte little-endian `VALUE`. `"u32"`. */
};

/** @brief The `conn:schema` `dtype` spelling of a @ref conn_dtype_t (RFC-0013 §B). */
[[nodiscard]] constexpr std::string_view to_string(conn_dtype_t d) noexcept {
    switch (d) {
        case conn_dtype_t::UTF8:
            return "utf8";
        case conn_dtype_t::BOOL:
            return "bool";
        case conn_dtype_t::U8:
            return "u8";
        case conn_dtype_t::U16:
            return "u16";
        case conn_dtype_t::U32:
            return "u32";
    }
    return "utf8";
}

/**
 * @brief One key of a module's creation CATALOG (RFC-0014 §2 / Amendment 3): a config key a
 *        `SPEC` written to the module's creator endpoint may carry, and what it must look like.
 *
 * View-shaped and owning nothing, like @ref tr::graph::app_field_slot_t — a catalog is a
 * `static constexpr` table in the module's own code, and the plane borrows it for its
 * lifetime. That is how kind-PRIVATE keys get described without landing on the shared
 * @ref conn_settings_t (ADR-0043 §5): the vocabulary lives with the module's registration.
 *
 * Served as one RFC-0013 §B per-key record inside the endpoint's `:schema` `SETTINGS` —
 * `NAME <name> SETTINGS{ NAME "dtype" NAME <to_string(dtype)>, [NAME "required" VALUE 01],
 * <descriptor> }` — whose `dtype` and `required` members are PROJECTED from this entry, so the
 * advertised catalog cannot contradict what the endpoint refuses.
 */
struct conn_key_t {
    std::string_view name; /**< @brief The config key, byte-verbatim as a `SPEC` spells it. */
    conn_dtype_t dtype = conn_dtype_t::UTF8; /**< @brief The value shape the key must take. */
    bool required = false;                   /**< @brief Must a `SPEC` carry the key at all? */
    /** @brief Further RFC-0013 §B record members (`label`, `default`, `enum`, owner extras),
     *         as encoded TLVs appended VERBATIM after the projected ones. Never parsed; must
     *         not repeat `dtype` or `required`. Borrowed, like @ref name. */
    std::span<const std::byte> descriptor{};
};

/**
 * @brief A module's creation catalog, BORROWED: the table of @ref conn_key_t a module declares
 *        through @ref transport_vertex_t::register_module.
 *
 * Converts implicitly from a `const conn_key_t[N]` or a `std::array` — the two spellings a
 * `static constexpr` table takes — and deliberately NOT from a `std::vector`, for the reason
 * @ref tr::graph::borrowed_fields_t gives: the table and the bytes its entries point at must
 * outlive the transport plane, and a vector filled at a call site is the classic way not to.
 * Default-constructed it is the EMPTY catalog: the module declares none, its endpoint answers
 * Amendment 3's empty `SETTINGS`, and its `SPEC`s are validated against nothing.
 */
class conn_catalog_t {
   public:
    /** @brief The empty catalog — the module declares none. */
    constexpr conn_catalog_t() noexcept = default;

    /** @brief Borrow a C array of keys; it and the bytes it points at MUST outlive the plane. */
    template <std::size_t N>
    constexpr conn_catalog_t(const conn_key_t (&table)[N]) noexcept  // NOLINT
        : keys_(table, N) {}

    /** @brief Borrow a `std::array` of keys — same contract as the C-array form. */
    template <std::size_t N>
    constexpr conn_catalog_t(const std::array<conn_key_t, N>& table) noexcept  // NOLINT
        : keys_(table.data(), N) {}

    /** @brief The catalogued keys, in declaration (and `:schema`) order. */
    [[nodiscard]] constexpr std::span<const conn_key_t> keys() const noexcept { return keys_; }

    /** @brief True when the module declares no catalog. */
    [[nodiscard]] constexpr bool empty() const noexcept { return keys_.empty(); }

    /** @brief The SAME borrowed table — identity, not content: two declarations of one module
     *         agree on its catalog only by naming the one table. */
    [[nodiscard]] constexpr bool same_table(const conn_catalog_t& other) const noexcept {
        return keys_.data() == other.keys_.data() && keys_.size() == other.keys_.size();
    }

   private:
    std::span<const conn_key_t> keys_{}; /**< @brief The borrowed table. */
};

/**
 * @brief The RESERVED, protocol-owned leaf NAME of a module's CREATOR ENDPOINT —
 *        `<net_root>/<module>/conn` (RFC-0014 §1, S2b).
 *
 * Each module a application declares through @ref transport_vertex_t::register_module gets
 * one endpoint vertex under this name, and a write to it is the connection lifecycle: a
 * `SPEC{ name, config }` CREATES `<net_root>/<module>/<name>`, a `NAME{ <name> }` REMOVES it,
 * and any other payload is refused `TYPE_MISMATCH` (RFC-0014 §2). Both transport and role are
 * POSITIONAL — they are the module — so the SPEC carries neither a `type` nor a `role`.
 *
 * The name is reserved per module in BOTH directions (RFC-0014 §3): a SPEC may not name a
 * connection `conn` (the endpoint vertex already occupies the key), and `NAME{conn}` is
 * refused, so the endpoint cannot be made to destroy itself.
 *
 * It is also **hidden** from `<net_root>/<module>:children[]` (RFC-0014 §3, S4 — the graph's
 * @ref tr::graph::graph_t::hide_from_enumeration seam): that listing returns the module's
 * member CONNECTIONS, and the endpoint is the control that creates them, not one of them.
 * Hidden is not unreachable — `read <module>/conn:schema` is §6's creatability probe, so the
 * endpoint stays addressable precisely because it is unlisted.
 */
inline constexpr std::string_view kConnEndpointName = "conn";

/**
 * @brief Groups connection vertices under `/net` and makes each a `/` vertex (ADR-0027).
 *
 * Construct over a live @ref graph::graph_t and `fwd_router_t`.
 *
 * There is exactly ONE wire creation door: the per-module CREATOR ENDPOINT (RFC-0014 §2,
 * S2b). @ref register_module mints `<net_root>/<module>/conn` (the `%kConnEndpointName`
 * constant), and a `SPEC{ name, config }` written there creates
 * `<net_root>/<module>/<name>` and wires its transport into the router's
 * @ref child_registry_t — the single NAME→link demux table — while a `NAME{ <name> }`
 * removes it. The module in the path fixes both the transport and the role, so the SPEC
 * carries neither a `type` nor a `role`.
 *
 * The superseded global `write /net:children[] += SPEC{type = "client"|"listener", …}`
 * spelling is **retired** (RFC-0014 S7, executing the supersession ADR-0059 ruled): the
 * `client`/`listener` catalog types are no longer registered, so that write now answers
 * `SCHEMA_NOT_FOUND` like any other unregistered type. `/net:children[]` remains a
 * read-only ENUMERATION of this plane's modules.
 *
 * The MODULE is therefore known POSITIONALLY, from the endpoint's own path, before any
 * transport is resolved — which is what the mount, the routing key and the staging key all
 * need, since each is `<module>/<name>` and a NAME alone names none of them (#883). A config
 * `kind`, when present, must be one the module declares (@ref register_module); a kind-less
 * SPEC — the @ref provide_link spelling — takes the module's own declared kind, and a module
 * declared for two kinds is refused `TYPE_MISMATCH` rather than resolved by declaration order.
 *
 * The transport then comes from one of two sources, in precedence order **within that
 * module**:
 *  1. a link staged via @ref provide_link under exactly this `<module>/<name>` (borrowed;
 *     the caller owns it) — the test/manual seam for loopback channels and transports the
 *     catalog doesn't cover;
 *  2. otherwise, the transport-factory catalog: the config's `kind` selects a factory
 *     (built-in `udp`/`tcp`/`ws`, or any registered via @ref register_transport_type), which
 *     CONSTRUCTS the real socket from the parsed @ref conn_settings_t; the connection
 *     vertex OWNS it, and its link state is written up on successful construction.
 *
 * A staging under some OTHER module that happens to share the leaf NAME is a different
 * connection: it is neither used nor consumed here.
 *
 * Destruction semantics: an owned transport lives until its connection is removed or this
 * `transport_vertex_t` destructs. The destructor detaches its connections from the router
 * and graph before closing them, in the order @ref remove_connection uses, then runs the
 * graph's collect, so each link's threads are joined after its name has stopped resolving
 * and before the destructor returns. Declare the `transport_vertex_t` AFTER the graph and
 * router it binds, and after every sink its links deliver into (the usual stack order): all
 * of them must outlive it.
 */
class transport_vertex_t {
   public:
    /**
     * @brief The factory signature a transport kind registers with — the namespace-scope
     *        @ref tr::net::transport_factory_t, kept here so existing spellings still compile.
     */
    using transport_factory_t = net::transport_factory_t;

    /**
     * @brief Whether a control-plane re-entry stops the program in every build type, not only
     *        where `assert` is compiled in (#2596): true on a single-executor build
     *        (`%tr::kSingleExecutor`).
     *
     * A transaction re-entered from inside its own phase 1 or discharge, or the plane destroyed
     * from inside its own operation, is a bug the ownership stamps catch. With the standard
     * locks a release build hangs on the non-recursive mutex there; with the single-executor
     * policy's no-op locks it would run on over half-changed state, so it stops instead.
     */
    static constexpr bool kReentryStops = ::tr::kSingleExecutor;

    /**
     * @brief Bind to @p graph and @p router and register the `client`/`listener` catalog
     *        types under the `/net` parent (which is registered if absent).
     *
     * Also registers the built-in transport factories: `udp` (DIAL: bind an ephemeral
     * port, peer = `addr:port`; LISTEN: bind `port`, peer learned from inbound
     * datagrams) and `ws` (DIAL: `ws_client_transport_t(addr, port)` — a nonblocking
     * connect + RFC 6455 handshake that complete on the wait module, started by the
     * liveness engine on its first DIAL rather than at creation; LISTEN:
     * `ws_server_transport_t(port)` — accepts MANY concurrent inbound peers (#362), with the
     * ws-private `peer_named` / `max_peers` config keys selecting the ADR-0044 bus facet and the
     * admission cap).
     *
     * All three built-ins are registered with `%kBuiltinPointToPointTraits` (#1548), so
     * their DIAL connections are ENGINE-MANAGED: creation constructs no socket, mints the
     * vertex `DORMANT`, and dials on first use. Their LISTEN halves bind eagerly as before.
     * @param net_root   The parent path for connection vertices (default "/net").
     * @param rx_backend The RX memory seam config-constructed view-delivering
     *                   transports draw their inbound frame segments from
     *                   (ADR-0042 §2): the built-in `udp` factory passes it to
     *                   every socket it constructs, so a creator-endpoint-created
     *                   connection participates in owning delivery. Default: the
     *                   process net sub-pool; a bounded host injects its pool over its
     *                   static slab. Must outlive every owned transport, which
     *                   a removal parks until a `graph_t::collect()` that no router frame
     *                   can still be inside it: so it must outlive this object AND that
     *                   `collect()` (or the graph).
     * @param egress_src The EGRESS twin of @p rx_backend (#873 family 1, ADR-0079's
     *                   net-plane failable store): the `block_source_t` every socket
     *                   these built-in factories construct draws its per-send gather
     *                   block from — the base `transport_t::send(iov)` temporary and the
     *                   `iov_table_t` overflow, both sized by the SENDING peer. Sizing it
     *                   is what bounds this node's egress allocation; exhaustion drops the
     *                   frame and counts it, exactly as it already does. It is also
     *                   where this vertex's own tables live. `nullptr` (the default):
     *                   the tables use the process net sub-pool, and each built-in link
     *                   keeps its own default, `mem::io_source()` (#3093). Must outlive every
     *                   owned transport, so this object AND the graph's next
     *                   `graph_t::collect()` after a removal (or the graph). A kind's own factory
     *                   registered later via @ref register_transport_type reaches the same
     *                   store through @ref egress_source.
     * @param link_memory The node-wide LINK MEMORY default (#2574): the `io`, `state` and
     *                   `stack` sources every link the built-in udp, tcp and ws factories
     *                   build draws from, so a deployer bounds or accounts the per-peer
     *                   session state, receive-thread stacks and io memory of SPEC-created
     *                   links without writing a factory of its own. Its `rx` is not read:
     *                   @p rx_backend is the receive plane. A null `io` means @p egress_src,
     *                   a null `state` or `stack` that plane's process default. `io` is
     *                   not null unless written so: its initialiser is `mem::io_source()`,
     *                   so `link_memory_t{.state = ..., .stack = ...}` moves those links'
     *                   egress store from @p egress_src to that source, and only
     *                   `.io = nullptr` keeps @p egress_src (#2612). `nullptr`
     *                   (the default) changes nothing: those links draw from their own
     *                   defaults. A link built by a factory that names its own memory keeps
     *                   it. Read through @ref link_memory. The object and every source it
     *                   names must outlive this vertex and the `graph_t::collect()` that
     *                   frees a removed link, as @p egress_src must.
     * @param wait       The node's wait module (#2147, ADR-0087): every link the built-in
     *                   udp, tcp and ws factories build puts its sockets on it and owns no
     *                   thread, and the application drives it with `wait_module_t::run` on
     *                   the thread it chooses. `nullptr` (the default) gives each such link a
     *                   thread of its own on a host; on a build without link threads
     *                   (`%tr::net::kLinkThreads`: the lwIP adapter's, #2148, a
     *                   single-executor build's, #2596, or any build bound to
     *                   `reclaim_strict_t`, #3383) such a link is refused, so such a node
     *                   names its module here. Read through
     *                   @ref wait_module. Must outlive this vertex and the
     *                   `graph_t::collect()` that frees a removed link.
     *
     * This ctor is defined beside the built-in catalog it registers, in the dispatcher each
     * build generates from `builtin_transports.cpp.in`, so it links with `libtracer`, the
     * library around links/common. The @ref slim_net_t ctor links with links/common alone.
     */
    transport_vertex_t(graph::graph_t& graph, fwd_router_t& router,
                       std::string_view net_root = "/net",
                       mem::mem_backend_t* rx_backend = &mem::net_backend(),
                       mem::block_source_t* egress_src = nullptr,
                       const link_memory_t* link_memory = nullptr, wait_module_t* wait = nullptr);

    /**
     * @brief SLIM ctor (@ref slim_net_t): bind to @p graph / @p router and register
     *        the `client`/`listener` catalog types under `/net`, but DO NOT
     *        auto-register the built-in udp/tcp/ws factories.
     *
     * Identical to the default ctor except it omits the `register_builtin_transports`
     * call, so a node that binds its links directly (@ref provide_link) sheds the
     * unused socket transports on a `--gc-sections` target (see @ref slim_net_t). The
     * composition root registers whatever factories it does want afterward via
     * @ref register_transport_type. Every argument up to the tag is required — the tag
     * keeps its overload-disambiguating position, so the one defaultable argument
     * (@p egress_src) follows it.
     *
     * @param graph      The graph the `/net` subtree is registered on.
     * @param router     The forwarding router connections are wired into.
     * @param net_root   The parent path for connection vertices (e.g. "/net").
     * @param rx_backend The ADR-0042 §2 RX memory seam — as on the default ctor.
     * @param egress_src The ADR-0079 net-plane EGRESS store this vertex REPORTS through
     *                   @ref egress_source (#873). A slim node registers its own factories,
     *                   so nothing here wires it into a link automatically — but the
     *                   accessor is the documented way a factory reaches "this net plane's
     *                   store", and before this parameter existed it answered the process
     *                   heap on a slim node no matter what the composition root had chosen.
     *                   `nullptr` (and the default) means the process net sub-pool
     *                   (#1777). Must outlive this object and, like the default ctor's,
     *                   the `graph_t::collect()` that frees a removed link (or the graph).
     * @param link_memory The node-wide link memory default, as on the default ctor. A slim
     *                   node registers its factories itself, and each built-in
     *                   `register_*_transport` it calls reads this default off the vertex
     *                   through @ref link_memory.
     * @param wait       The node's wait module, as on the default ctor, read the same way
     *                   through @ref wait_module.
     */
    transport_vertex_t(graph::graph_t& graph, fwd_router_t& router, std::string_view net_root,
                       mem::mem_backend_t* rx_backend, slim_net_t,
                       mem::block_source_t* egress_src = nullptr,
                       const link_memory_t* link_memory = nullptr, wait_module_t* wait = nullptr);

    /**
     * @brief Retire the connection handlers and drain in-flight calls, then detach every
     *        connection from the router and graph before closing it.
     *
     * In order: each creator endpoint this plane minted is retired once the calls already
     * inside it have returned, and answers any later write as an absent path; then each
     * connection is removed exactly as @ref remove_connection removes it (un-routed, its
     * engine stopped, its vertex retired, then its socket closed); last, the routed-
     * subscription hold seam (#1816) is uninstalled, so a departure eviction fired by a
     * closing socket still finds it. Before that last step it is its links' join (#2813): it
     * waits until every router frame and dispatch open at that point has left (the leaving
     * thread reports it; nothing polls) and runs @ref graph::graph_t::collect, which destroys
     * the links removed above and joins their threads. So it returns with no callback of its
     * links still running, and the graph, the router and every sink those callbacks reach must
     * outlive it. Destroy it where that collect may run: no direct graph read or write in
     * flight on another thread (the collect's own rule). On a thread that runs link callbacks,
     * or inside a router frame or dispatch, it does not wait, and its collect frees only what
     * is already ripe (nothing, on a callback thread): the embedder's next collect frees the
     * rest. Under @ref tr::graph::reclaim_strict_t it never waits: that policy's precondition
     * leaves no other thread to wait for.
     *
     * Must not run from inside a call through this object (an endpoint write, or a
     * liveness subscriber reached from one of its operations): that is asserted.
     */
    ~transport_vertex_t();

    transport_vertex_t(const transport_vertex_t&) = delete;
    transport_vertex_t& operator=(const transport_vertex_t&) = delete;

    /**
     * @brief Register (or replace) the transport factory for config `kind` @p kind.
     *
     * The transport-factory catalog (the kind selector), not the graph's child-type
     * catalog: a subsequent creator-endpoint SPEC whose config carries `kind = <kind>`
     * constructs its transport via @p factory. An unregistered kind fails creation with
     * `SCHEMA_NOT_FOUND` (the same "unsupported catalog entry" convention the graph's own
     * child-type catalog gives an unknown SPEC `type`). Call at setup, before frames flow
     * (mirrors `%graph::graph_t::register_child_type`'s thread contract).
     *
     * The catalog row is drawn from @ref egress_source (#1780); a store too small to hold it
     * is a sizing bug, so the node stops with a message naming the store (ADR-0056,
     * ADR-0083 Q7), exactly as an exhausted `register_vertex` does.
     * @param kind    The config `kind` selector (e.g. "udp", "quic"), copied.
     * @param factory Builds an owning transport from the parsed universal settings
     *                plus the raw config TLV (for its kind-private keys).
     */
    void register_transport_type(std::string_view kind, transport_factory_t factory);

    /**
     * @brief Register a transport factory WITH its kind capabilities (RFC-0014 §4 S5).
     *
     * The traits overload: identical to the two-argument form, plus the
     * @ref transport_kind_traits_t row that opts the kind's DIAL connections into the
     * S5 liveness engine. The traits-less overload registers `{}` — every existing
     * caller keeps eager construction unchanged.
     * @param kind    The config `kind` selector (e.g. "udp", "quic").
     * @param factory Builds an owning transport from the parsed universal settings plus
     *                the raw config TLV; with `traits.self_heal_dial` set it is re-run
     *                once per dial attempt, off the creation path.
     * @param traits  The kind's capability row — see @ref transport_kind_traits_t.
     */
    void register_transport_type(std::string_view kind, transport_factory_t factory,
                                 transport_kind_traits_t traits);

    /**
     * @brief The factory registered for config `kind` @p kind, empty when there is none.
     *
     * For an application that wants the SPEC key a refusal names (@ref factory_refusal_t,
     * #3551): the creating write answers the status alone, so the application registers a
     * factory of its own that calls this one and reads the refusal's `key`. This is how it
     * reaches a built-in kind's factory, which the constructor registered. A replacement for a
     * built-in point-to-point kind passes that kind's traits again; on a self-healing DIAL the
     * vertex itself refuses a missing `addr` or `port`, before any factory runs.
     * @param kind The config `kind` selector (e.g. "udp", "quic").
     */
    [[nodiscard]] transport_factory_t transport_factory(std::string_view kind) const;

    /**
     * @brief A STANDING binding takes its hold on connection @p name's link (RFC-0014 §4).
     *
     * The S5 refcount seam: a standing subscription routed through the link holds it
     * acquired for its lifetime. The routing plane drives this itself (#1816): on a build
     * with the engine, the constructor installs @ref tr::graph::graph_hooks_t::link_hold, so
     * every remote subscription edge that delivers over a connection — one a peer made
     * over it, or one bound toward a target through its mount — calls this when it is
     * admitted and @ref release_link when it is cleared, replaced or evicted. An embedder
     * may still drive it directly for a binding the graph does not see. An `await` takes no
     * standing hold. While the count is above zero the engine keeps the
     * link's steady-state target `UP` — self-healing on loss with `backoff`, forever —
     * and the last @ref release_link closes the socket back to `DORMANT`. Non-blocking;
     * "bring it up and wait" is `await` on the connection vertex.
     *
     * A connection that is not engine-managed (a provided link, an eagerly-constructed
     * kind, any LISTEN) answers success as a no-op — RFC-0014 §4: a LISTEN link ignores
     * refcount, and a manual link's liveness stays the caller's.
     * @param name The connection's **qualified** key `net/<module>/<name>` (#605).
     * @return NotFound if @p name names no created connection.
     */
    [[nodiscard]] graph::result_t<void> acquire_link(std::string_view name);

    /**
     * @brief The standing binding releases its hold — see @ref acquire_link.
     * @param name The connection's **qualified** key `net/<module>/<name>` (#605).
     * @return NotFound if @p name names no created connection.
     */
    [[nodiscard]] graph::result_t<void> release_link(std::string_view name);

    /**
     * @brief This net plane's EGRESS store — the one the built-in factories wire into every
     *        socket they construct (see the ctor's `egress_src`, #873 / ADR-0079).
     *
     * Exposed so a factory registered through @ref register_transport_type (the out-of-tree
     * kinds — `quic`, `can`, an embedder's own) can hand the SAME store to the link it
     * builds, as its `link_memory_t::io` or through `transport_t::set_egress_source`, rather
     * than silently leaving that kind's gather on the process heap while the built-ins are
     * bounded. A deployer fanning the
     * ADR-0079 NARROW shape ignores this and captures its own per-thread source instead.
     */
    [[nodiscard]] mem::block_source_t& egress_source() const noexcept { return *egress_src_; }

    /**
     * @brief This net plane's node-wide link memory default (the ctor's `link_memory`,
     *        #2574), or `nullptr` when none was given.
     *
     * The built-in udp, tcp and ws registrations read it here, off the vertex they are
     * handed, and build every link with its `io`, `state` and `stack`; a factory registered
     * through @ref register_transport_type may do the same, or name memory of its own.
     */
    [[nodiscard]] const link_memory_t* link_memory() const noexcept { return link_memory_; }

    /**
     * @brief This node's wait module (the ctor's `wait`, #2147), or `nullptr` when none was
     *        given.
     *
     * The built-in udp, tcp and ws registrations read it here and put every link they build
     * on it; a factory registered through @ref register_transport_type may do the same.
     */
    [[nodiscard]] wait_module_t* wait_module() const noexcept { return wait_; }

    /**
     * @brief Declare the MODULE that connections of @p kind and @p role mount under.
     *
     * A creatable *(transport, role)* pair is a self-contained module under the net root
     * (RFC-0014 §1), so a connection vertex lives at `<net_root>/<module>/<name>` and its
     * routing key is that same path (ADR-0061). Modules are **declared-only, by the
     * application** (ADR-0073 §4): the library never derives or auto-registers a module
     * name, so every module segment in the graph traces to an application decision. The
     * mapping is not uniform either: a transport with both a dial and a listen shape is TWO
     * modules (`ws-client`, `ws-server`), while a bus like `can` is ONE for both roles — "a
     * bus has no dial/listen asymmetry" (`%transport_can.hpp`).
     *
     * Built-in transports ship *suggested* module names (e.g. `kWsClientSuggestedModule` in
     * `%transport_ws.hpp`) the application may pass here — but the call is always
     * application code. Registration is a minting boundary, so the shared segment-validity
     * predicate (ADR-0073 §1) gates @p module: a name carrying a reserved character, empty,
     * or over the segment byte cap answers `INVALID_PATH` and registers nothing.
     *
     * **Declaring a module MINTS its creator endpoint** (RFC-0014 §1: "adding a module adds
     * its creator endpoint and catalog"): this registers the `<net_root>/<module>` grouping
     * vertex and, below it, the write-driven `<net_root>/<module>/conn`
     * endpoint whose `SPEC`/`NAME` writes create and remove the module's connections. Both
     * are idempotent — a second declaration naming the same module (a module serving two
     * kinds) finds them and mints nothing. The endpoint is minted HIDDEN from the module's
     * `:children[]` (RFC-0014 §3, S4) — see `%kConnEndpointName`.
     *
     * **The module may declare its creation CATALOG here** (@p catalog, RFC-0014 §2 /
     * Amendment 3) — the config keys a `SPEC` to its endpoint may carry, kind-private ones
     * included, and the shape each must take. It is what `read <net_root>/<module>/conn:schema`
     * answers inside its `SETTINGS`, and the endpoint REFUSES, `TYPE_MISMATCH` and before
     * anything is built, a `SPEC` whose config omits a `required` key or carries a catalogued
     * key in any other shape than the declared one (the config "malformed" of §2). Keys the
     * catalog does not name stay the forward-compatible unknown pairs they always were —
     * ignored, never refused. With no catalog (the default) nothing changes: the endpoint
     * answers Amendment 3's empty `SETTINGS` and validates nothing, and the graph stores
     * nothing for it. The catalog is the MODULE's — one per endpoint — so it is fixed by the
     * declaration that mints the endpoint: a later declaration under the same module may pass
     * the same table again or none, and any other one is refused `PATH_IN_USE`.
     *
     * **A *(kind, role)* pair is declared exactly once.** The declaration is KEYED on that
     * pair — @ref module_for resolves through it — so re-declaring an already-declared pair
     * under a DIFFERENT @p module answers `PATH_IN_USE` and changes nothing. It used to
     * overwrite the recorded name in place, which left the first module's creator endpoint
     * minted and answering while every later resolution pointed at the second name: two live
     * doors, one of them unreachable through the resolver, and no diagnostic. Declaring the
     * SAME triple again is idempotent and still succeeds. One module may serve several pairs
     * (a `can` module for both roles, a module declared for two kinds); what is refused is
     * one pair claimed by two modules.
     * @param module The module segment (e.g. `"ws-client"`, `"can"`); must satisfy
     *               `tr::graph::valid_segment`.
     * @param kind   The config `kind` this module constructs (e.g. `"ws"`).
     * @param role   The role this module fixes positionally.
     * @param catalog The module's creation catalog, BORROWED for this object's lifetime;
     *                empty (the default) declares none.
     * @return `INVALID_PATH` if @p module is not a valid path segment; `PATH_IN_USE` if
     *         *(@p kind, @p role)* is already declared under another module, or @p catalog
     *         contradicts the one @p module's endpoint was minted with (nothing is minted and
     *         nothing is recorded); the graph's own refusal (e.g. `BACKPRESSURE`) if the
     *         endpoint could not be registered — in which case nothing is declared either.
     */
    [[nodiscard]] graph::result_t<void> register_module(std::string_view module,
                                                        std::string_view kind, conn_role_t role,
                                                        conn_catalog_t catalog = {});

    /**
     * @brief The module a connection of @p kind and @p role mounts under (RFC-0014 §1).
     *
     * Declared-only (ADR-0073 §4): a *(kind, role)* pair the application never declared via
     * @ref register_module answers `SCHEMA_NOT_FOUND` — the unsupported-catalog-entry
     * convention an unknown SPEC `type` uses — instead of a library-derived name.
     *
     * @note Thread-safe (#881): this takes the control mutex, so it may run concurrently
     *       with @ref register_module and with wire-driven connection creation. It used to
     *       read the declaration vector with no lock, which a concurrent
     *       @ref register_module could reallocate out from under the walk — the
     *       declare-only-at-setup contract that papered over the gap is WITHDRAWN. The
     *       lock is control-plane; nothing on the forward or delivery path takes it.
     * @return A view of the declared module name. It stays valid for this object's life:
     *         a declaration is never removed and its text never moves (#1780).
     */
    [[nodiscard]] graph::result_t<std::string_view> module_for(std::string_view kind,
                                                               conn_role_t role) const;

    /**
     * @brief Is @p key one of THIS net plane's **structural vertices** — the net root, or a
     *        `<net_root>/<module>` segment — rather than a connection or an application
     *        vertex (#1096)?
     *
     * `transport_vertex_t` mints two vertices nobody asked for: the net root (the
     * `:children[]` ENUMERATION root) and, lazily, each `<net_root>/<module>` segment a
     * connection mounts under. Both are registered `role_t::STORED_VALUE` and carry no
     * descriptor table, so an embedder walking @ref graph::graph_t::for_each_vertex sees
     * them as ordinary value vertices someone forgot to describe — byte-identical `:schema`
     * shape to a real leaf, differing only in the NAME. This predicate is how an embedder
     * tells them apart without re-typing the library's own naming rule.
     *
     * The answer is deliberately scoped HERE and nowhere wider. `graph_t` cannot answer it:
     * an application's own structural vertex (a `/zone` holding nothing but children) is
     * indistinguishable from a connection vertex on every graph-visible surface — same
     * visit, same schema shape, same composed-branch read (RFC-0016) — so a graph-level
     * predicate would be inventing an answer. What the LIBRARY minted, the library can
     * report; what the APPLICATION minted stays the application's business (ADR-0010:
     * libtracer is a transport for application data, not a definer of application
     * semantics). See `docs/reference/11` §structural vertices.
     *
     * @note **Name match, not provenance — a documented false positive.** Creation
     *       deduplicates against `graph_.find`, deliberately keeping no per-module minted
     *       set (commit `221ed983` deleted exactly that state). So a vertex an application
     *       registered at `<net_root>` or `<net_root>/<module>` *before* this object got
     *       there answers `true` here: the predicate says "this key names a structural
     *       position of this net plane", not "this object registered this vertex".
     * @note The RFC-0014 per-module creator endpoint `<net_root>/<module>/conn`
     *       (implemented by S2b) is **not** structural and answers `false`:
     *       it is an addressable control surface — a `role_t::HANDLER` vertex that EXECUTES
     *       the `SPEC`/`NAME` writes reaching it — not a grouping segment, and it sits one
     *       level below the deepest structural position anyway.
     * @param key The canonical PATH-payload key `for_each_vertex` hands its callback (no
     *            handle unwrapping needed — the signature matches).
     * @return true iff @p key is `<net_root>`, or `<net_root>/<module>` for a module of this
     *         plane — one declared through @ref register_module, one staged through
     *         @ref provide_link (which takes the module as data and declares nothing, so a
     *         staging can name a module no declaration ever did), or one carrying a live
     *         connection.
     */
    [[nodiscard]] bool is_structural(wire::key_view_t key) const;

    /**
     * @brief Supply a pre-built transport a subsequent SPEC of connection @p name binds.
     *
     * The test/manual seam: the link is not constructed from the config — it is handed
     * in here (a loopback endpoint, a test channel, a transport the catalog doesn't
     * cover) and wired into the router when the matching creator-endpoint SPEC is created.
     * The caller keeps ownership. Call at setup, before the SPEC write.
     *
     * Lifetime: once its connection is removed, the link must stay valid while a router frame
     * that reached it just before the removal may still be inside it. The plane leaves a
     * borrowed link alone, so the caller may call @ref transport_t::shut_down on it first and
     * then hand its destruction to `graph_t::park_release`, which runs it at the first
     * `graph_t::collect()` no such frame can still be inside.
     *
     * The staging key is `<module>/<name>` in BOTH halves (#883). A creating SPEC reaches
     * this staging when it resolves to the same module — i.e. it carries no `kind` (and no
     * second staging shares @p name), or it carries a `kind` whose @ref register_module
     * declaration for the creation's role names @p module. Then the staged link takes
     * precedence over config construction, and the `kind`'s factory does not run. A `kind`
     * declared under a DIFFERENT module builds its own socket there and leaves this staging
     * untouched — it no longer captures the creation by leaf NAME alone.
     * @param module The module the connection mounts under (`/net/<module>/<name>`). Required
     *               because a staged link may bypass the transport factory, so there is no
     *               `kind` to derive one from — the caller staging the link says where it
     *               mounts (RFC-0014 §1).
     * @param name The connection's NAME (the `/net/<module>/<name>` leaf segment).
     * @param link The transport carrying this connection's bytes.
     *
     * The staging row is drawn from @ref egress_source; exhaustion at this setup call stops
     * the node with a sizing message, as @ref register_transport_type does (#1780).
     */
    void provide_link(std::string_view module, std::string_view name, transport_t& link);

    /**
     * @brief Report a connection's link-liveness state — a write to the vertex value.
     *
     * Writing the 1-byte link_state_t makes `await(/net/<name>)` fire (ADR-0021:
     * `await` is the vertex's `poll`) and delivers to every subscriber (RFC-0008 §D
     * assign-then-deliver). Eagerly-constructed transports are set `UP`/`LISTENING` at
     * creation; this remains the seam for later link events (and the only source for
     * provided links). On an ENGINE-MANAGED connection (a `self_heal_dial` kind's DIAL,
     * RFC-0014 S5) the engine is the sole writer of the DIAL transitions — a manual
     * write here still lands but is advisory-at-best and the next transition overwrites
     * it; drive such a link through @ref acquire_link / @ref release_link instead.
     *
     * @note Thread-safe (#881): this takes the control mutex, so the transport thread
     *       reporting a provided link's liveness may run concurrently with the wire-driven
     *       create/remove that inserts into and erases from the connection table. It used
     *       to look the connection up with no lock, racing that map's rebalance and the
     *       erase of the very node it returned. The vertex write happens inside the locked
     *       section, in the order the class documents (this → router → graph → stripe).
     * @param name  The connection's **qualified** key `net/<module>/<name>` (#605).
     * @param state The link-liveness state to publish (see link_state_t).
     * @return NotFound if @p name names no created connection vertex.
     */
    [[nodiscard]] graph::result_t<void> set_link_state(std::string_view name, link_state_t state);

    /**
     * @brief Remove connection @p name — retire its vertex, un-route it, shut its socket down.
     *
     * The teardown counterpart of creation (#494), in the order the invariants require:
     * `graph.retire()` on the identity vertex first (RFC-0009 §B.6 — the path
     * re-virginizes), the one step that can be refused: a refusal answers `BACKPRESSURE` and
     * leaves the connection exactly as it was, so the removal can be asked again. Then
     * `fwd_router_t::remove_child` (the name stops resolving, so no NEW forward reaches the
     * link) before anything is destroyed, then the owned transport is shut down
     * (@ref transport_t::shut_down, which waits for nothing) and parked: it is destroyed by
     * the first `graph_t::collect()` that no router frame open at the removal is still
     * inside, so a frame (a forward, an origination, a wire listing) that reached it just
     * before the removal always finds a valid object. A connection whose link
     * was staged via @ref provide_link leaves that borrowed link alone (see its lifetime
     * note); only the routing entry and the vertex go.
     *
     * A node whose connections are removed must therefore call `graph_t::collect()` from time
     * to time (any thread outside a link callback; a frame still inside the link keeps it), or
     * every removed link is kept until the graph is destroyed. A removed link's threads, their
     * stacks and its descriptors live until that collect(), which joins, closes and frees them
     * (#2813), whichever thread made the removal.
     *
     * An application liveness subscriber must not create or remove any connection from inside
     * the liveness callback.
     *
     * This is the owner-internal operation the RFC-0014 `NAME`-write removal dispatch
     * (S2b) will call; it is not itself reachable from the wire.
     * @param name The connection's **qualified** key `net/<module>/<name>` — NOT the bare
     *             connection NAME. RFC-0014 S2a re-keyed `conns_` to the qualified form so
     *             the routing address equals the vertex path; these lookups moved with it
     *             and the doc did not, so a caller following the old wording got a silent
     *             `NOT_FOUND` / `nullptr` (#605).
     * @return NotFound if @p name names no created connection.
     * @retval BACKPRESSURE The identity vertex could not be retired (a table could not grow,
     *         or the graph's park is at `kParkEntries`: the retire takes one slot per value
     *         seam in the connection's subtree, and the connection reserved only its own).
     *         Nothing changed. Retire the application's own vertices beneath the connection
     *         first, or call `graph_t::collect()`, and remove again.
     */
    [[nodiscard]] graph::result_t<void> remove_connection(std::string_view name);

    /**
     * @brief A copy of the parsed transport-private settings of connection @p name.
     *
     * The record is copied out under the table lock, so no other connection's create or
     * remove can move it under the caller (#2241): the table is one sorted block (#1780),
     * and a wire-driven creation on another thread shifts it. The copy's text keys (`addr`,
     * `kind`) view this connection's own config block, which no table shift moves; they stay
     * valid until this connection is removed AND a later `graph_t::collect()` frees its
     * parked block. Copy them out to keep them past that.
     * @param name The connection's **qualified** key `net/<module>/<name>` (#605).
     * @return NotFound if @p name names no created connection.
     */
    [[nodiscard]] graph::result_t<conn_settings_t> settings_of(std::string_view name) const;

    /** @brief What @ref with_link calls: the connection's owned link, valid until it returns. */
    using link_fn_t = void (*)(void* ctx, transport_t& link);

    /**
     * @brief Call @p fn with the OWNED transport of connection @p name — the config-constructed
     *        socket — on this thread, inside one router frame bracket.
     *
     * The seam for reaching a SPEC-constructed listener/server after creation, e.g. to
     * enumerate its peers through `link.bus()` or close one with `link.bus()->close_peer(peer)`.
     * The link is valid until @p fn returns, even if the connection is removed meanwhile: a
     * removed link is freed only by a `graph_t::collect()` that no bracket open at its removal
     * is still inside. A pointer kept past @p fn has no such guarantee. @p fn runs without the
     * transport vertex's locks, so it may call back into it.
     * @param name The connection's **qualified** key `net/<module>/<name>` — NOT the bare
     *             connection NAME. RFC-0014 S2a re-keyed `conns_` to the qualified form so
     *             the routing address equals the vertex path; these lookups moved with it
     *             and the doc did not, so a caller following the old wording got a silent
     *             `NOT_FOUND` / `nullptr` (#605).
     * @return false, with @p fn not called, for a connection whose link was staged with
     *         @ref provide_link (the caller already owns that link) and for an unknown NAME.
     */
    [[nodiscard]] bool with_link(std::string_view name, link_fn_t fn, void* ctx) const;

    /**
     * @brief The node's one door for the application's clock (#2481): hand @p now and
     *        @p deadline to every connection's link and answer the earliest next-due time.
     *
     * Calls @ref transport_t::sweep on each OWNED link, on this thread, inside one router frame
     * bracket, so every link it reaches stays valid until it returns even if its connection is
     * removed meanwhile (the removal parks it until a `graph_t::collect()` no open bracket
     * holds back). The table lock is held only to pick each link, never across its call, so a
     * link may call back into this class. Each link present for the whole call is reached
     * exactly once; one created or removed during it may or may not be.
     *
     * The application calls this from its own clock and sleeps until the time it answers, with
     * no idle wakeup; libtracer reads no clock. The answer reflects what is owed at the call: 0
     * means nothing is due now, not never, since a peer that starts owing bytes afterwards (a
     * routed forward, a new peer) can be due within one window. An application that wants
     * frozen peers caught caps its sleep at about one window (`now - deadline`). A link staged with
     * @ref provide_link, or wired by hand (attached only to the router), is not reached here: the
     * application owns it and calls its @ref transport_t::sweep directly.
     *
     * Calls must not overlap each other on one node.
     * @param now      The application's clock, now, in whatever monotonic unit it picks. Each
     *                 kind reads its configured spans in that unit, so a node with self-heal
     *                 links passes milliseconds, the unit of `backoff`.
     * @param deadline The oldest progress the application accepts (at most @p now): the window a
     *                 frozen peer, an auth handshake or a silent peer is judged against.
     * @return The minimum next-due time over every link reached, 0 when none has work.
     */
    std::uint64_t sweep(std::uint64_t now, std::uint64_t deadline);

   private:
    /** @brief Test access to %link_of; defined only by the tests. */
    friend struct transport_vertex_test_access;

    /**
     * @brief The OWNED transport of connection @p name, or nullptr — unbracketed, so test-only
     *        (`transport_vertex_test_access`); the app reaches the link through @ref with_link.
     */
    [[nodiscard]] transport_t* link_of(std::string_view name) const;

    // One connection leaf: the graph identity vertex, its transport-private config, and —
    // when config-constructed — the OWNED transport (`owned` empty for a provided link).
    // The NAME→link routing table is NOT duplicated here — it has one owner, the router's
    // child_registry_t (Brick 3a); `make_connection_locked` registers the link there.
    /**
     * @brief Where a removed connection's link waits, shut down, for the graph's next
     *        `collect()`. Drawn with the connection; defined in `%transport_vertex.cpp`.
     */
    struct conn_park_t;

    struct conn_t {
        graph::vertex_handle_t vertex;  // the /net/<name> identity vertex (set on creation)
        // The SPEC's `config` SETTINGS, re-encoded into a block this connection owns (#1780):
        // the write's own node borrows a rope that is gone once the write returns, and
        // `settings`' text keys are views — they point in here, so they live exactly as long
        // as the connection. Empty when the SPEC carried no config.
        mem::bytes_t config;
        conn_settings_t settings;
        transport_ptr_t owned;  // config-constructed socket (see class docs)
        // The S5 liveness engine, iff this connection is engine-managed (RFC-0014 §4):
        // a non-owning view of `owned` as its concrete type, so acquire/release can reach
        // the refcount and phase 2 can write the states the engine hands back.
        self_heal_link_t* engine = nullptr;
        // The block the link is parked in when the connection goes; see `conn_park_t`.
        conn_park_t* park = nullptr;
    };

    // One declared module: the segment it mounts under, the config `kind` it constructs, and
    // the role it fixes positionally. Declared above the methods that name it because a
    // member function's return type is parsed against the class-so-far.
    struct module_decl_t {
        mem::string_t module;
        mem::string_t kind;
        conn_role_t role;
    };

    /**
     * @brief What a `%ctl_txn_t` is for — which of the two control-plane locks it needs.
     *
     * The distinction IS the S6 discipline (#492). See `ops_m_` and `ctl_m_`.
     */
    enum class ctl_scope_t : std::uint8_t {
        LOOKUP,    /**< @brief The maps only: a reader, or the refcount seam. `ctl_m_`. */
        OPERATION, /**< @brief A whole mutation, phase 1 + phase 2. `ops_m_` then `ctl_m_`. */
    };

    /**
     * @brief The RFC-0014 S6 two-phase control-plane seam (#492): the ONE way either
     *        control-plane lock is taken, and the thing that makes the discharge unskippable.
     *
     * **Phase 1** — construction takes the locks its `%ctl_scope_t` asks for; the decision
     * runs under them and touches only this class's own maps. One step is the exception: a
     * teardown's `%retire` runs in phase 1, with `ctl_m_` released for the call and taken
     * again after it, because its answer decides whether the teardown goes on; `ops_m_` stays
     * held across it, so no other operation changes the maps meanwhile. **Phase 2** — `%discharge`
     * (or, as the backstop, the destructor) drops `ctl_m_` FIRST and only then performs the
     * collected work against the graph, the router and the sockets. Nothing between the two
     * phases can skip the release: there is no hand-written unlock path to forget, and an
     * early `return` out of a decision still discharges.
     *
     * The work collected is exactly the work that can RE-ENTER this class:
     * `%publish` is a `graph_t::write` that fans out to subscribers (a routing-plane
     * subscriber of a connection's own liveness is what S6 wires, and it drives
     * @ref transport_vertex_t::acquire_link — straight back into `ctl_m_`), and
     * `%destroy_link` JOINS threads that may be inside such a
     * fan-out. Held across `ctl_m_`, either one deadlocks a non-recursive mutex.
     *
     * An `OPERATION` keeps `ops_m_` for the WHOLE of both phases, which is what preserves
     * ADR-0063 §3's serialization promise now that the discharge is outside `ctl_m_`: two
     * mutations cannot interleave, so a deferred publish can no longer land on a vertex a
     * concurrent teardown is retiring. `ops_m_` is safe to hold there precisely because the
     * doors a fan-out reaches never take it. A link's own callbacks can take it, though: an
     * operation that arrived on a link runs on that link's receive path. So a teardown drops
     * `ops_m_` too before it shuts down the link it removes, once the mutation itself is done;
     * nothing it changes
     * is left for a concurrent operation to see.
     *
     * A `LOOKUP` that collects nothing is a plain scoped lock — which is the point: every
     * acquisition of either mutex in this class goes through this type, so the re-entrancy
     * checks in the constructor see them all.
     */
    class ctl_txn_t {
       public:
        /**
         * @brief Phase 1 begins: take the locks @p scope asks for and claim them for this
         *        thread.
         *
         * `const`, because the pure readers (`settings_of` / `with_link` / `module_for` /
         * `is_structural`) take `ctl_m_` too — it is `mutable`, as are `ops_m_` and both
         * ownership stamps. Phase 2 still reaches the graph and the router: those are
         * REFERENCE members, so const on the owner does not propagate to them.
         */
        explicit ctl_txn_t(const transport_vertex_t& owner,
                           ctl_scope_t scope = ctl_scope_t::LOOKUP);

        /** @brief The backstop discharge — see `%discharge`; the status is dropped. */
        ~ctl_txn_t();

        ctl_txn_t(const ctl_txn_t&) = delete;
        ctl_txn_t& operator=(const ctl_txn_t&) = delete;

        /** @brief Collect the liveness publish for @p vertex (RFC-0014 §4's 1-byte VALUE). */
        void publish(const graph::vertex_handle_t& vertex, link_state_t state);

        /** @brief Collect `fwd_router_t::remove_child(name)` — the un-route, first in phase 2. */
        void unroute(mem::string_t name);

        /** @brief Collect `self_heal_link_t::born()` on @p engine, with the publish to its
         *         vertex: it runs after that write, and each state it hands back is written
         *         in turn, so the engine reports nothing the write would overwrite (#2353). */
        void born_engine(self_heal_link_t* engine);

        /** @brief Collect the destruction of @p link — JOINS its receive thread — and then of
         *         @p config, the connection's config copy the link's settings view. */
        void destroy_link(transport_ptr_t link, mem::bytes_t config);

        /**
         * @brief `graph_t::retire(vertex, reserved, room)`, run at once with `ctl_m_` down for
         *        the call and taken again after it: the connection's identity goes.
         *
         * A teardown's first step, and the only one that can be refused, so a refusal is
         * known while everything else about the connection is still in place. `ctl_m_` is
         * down because a retirement gives back link holds through the `LOOKUP` doors;
         * `ops_m_` stays held, so no other operation changes `conns_` meanwhile. A creation's
         * rollback passes the @p room it drew before registering the vertex, so its retire
         * draws nothing; a removal passes none.
         */
        [[nodiscard]] graph::result_t<void> retire(graph::vertex_handle_t vertex,
                                                   std::size_t reserved,
                                                   graph::graph_t::retire_room_t* room = nullptr);

        /** @brief Collect @p park: the collected link is shut down into it and it is handed
         *         to the graph to free, instead of the link being destroyed. @p retired says
         *         whether the identity vertex went; if not, the block is kept and its
         *         reservations are given back. */
        void park(conn_park_t* park, bool retired);

        /**
         * @brief Phase 2: drop `ctl_m_`, then run the collected work in teardown order —
         *        un-route, stop the engine, shut the socket down and park it, publish, then
         *        write what an engine hands back.
         *
         * `ops_m_`, if this is an `OPERATION`, is NOT dropped here: it is the destructor's,
         * so the whole mutation stays one serialized step, except before a teardown's waits on
         * its link, whose callbacks may need it.
         *
         * Idempotent (a second call has nothing left to do), so the destructor may run it
         * again harmlessly after an explicit call.
         * @return The status of the collected publish (creation, liveness). A transaction that
         *         collected none, a teardown included, answers success.
         */
        graph::result_t<void> discharge();

       private:
        /** @brief End phase 1: clear the `ctl_m_` stamp, then unlock it. Idempotent. */
        void release_lock();
        /** @brief Clear the `ops_m_` stamp, then unlock it, if this holds it. Idempotent. */
        void release_ops();

        const transport_vertex_t& owner_;
        std::unique_lock<tr::mutex_t> ops_lock_;    /**< @brief Engaged for an `OPERATION`. */
        std::unique_lock<tr::mutex_t> lock_;        /**< @brief `ctl_m_`; dropped by phase 2. */
        mem::string_t unroute_{mem::null_source()}; /**< @brief Empty = no un-route. */
        self_heal_link_t* born_ = nullptr;          /**< @brief Null = no engine to release. */
        transport_ptr_t destroy_;                   /**< @brief Null = nothing to destroy. */
        /** @brief The destroyed connection's config bytes; released after `destroy_`. */
        mem::bytes_t destroy_config_{mem::null_source()};
        // Engaged = collected. `vertex_handle_t` has no default state to spell (ADR-0056 —
        // constructible only by the graph), so the optional IS the armed flag rather than
        // riding beside a synthetic null handle.
        std::optional<graph::vertex_handle_t> publish_; /**< @brief The vertex to write. */
        conn_park_t* park_ = nullptr;  /**< @brief Null = destroy the link here instead. */
        bool park_retired_ = false;    /**< @brief `park_`'s identity vertex was retired. */
        link_state_t publish_state_{}; /**< @brief The value to write. */
    };

    /** @brief True iff THIS thread is inside a `%ctl_txn_t`'s phase 1 — the S6 lock-order
     *         self-check's predicate (see `ctl_owner_`). */
    [[nodiscard]] bool ctl_held_by_this_thread() const noexcept;

    /** @brief True iff THIS thread is inside an `OPERATION` transaction (see `ops_owner_`). */
    [[nodiscard]] bool ops_held_by_this_thread() const noexcept;

    /**
     * @brief Creation's body, for a caller that already holds `ctl_m_` and has already
     *        resolved the MODULE: stage-or-construct the link, mint the vertex, wire the router.
     *
     * The `_locked` split dates from when there were TWO creation doors sharing one body.
     * RFC-0014 S7 retired the other one — the `:children[]` `client`/`listener` catalog types
     * — so the creator endpoint is now the sole wire caller and `%endpoint_create_locked` the
     * sole in-tree one. The split is kept because the module resolution above it is the
     * endpoint's own (positional, from its path) and this half is deliberately ignorant of
     * where the module came from.
     * @param module   The module segment the connection mounts under.
     * @param name     The connection's leaf NAME (already segment-validated).
     * @param config   The SPEC's `config` SETTINGS, for the kind factory's private keys — a node
     *                 over @p config_bytes, or null when the SPEC carried none.
     * @param config_bytes The connection's own copy of that config; the connection keeps it.
     * @param settings The universal keys parsed out of @p config_bytes (their text views
     *                 point into it), with `role` and `kind` already fixed by the module's
     *                 declaration.
     * @param txn      The open transaction — creation's birth liveness (RFC-0014 §4's
     *                 `UP`/`LISTENING`/`DORMANT`) is COLLECTED on it, not published here,
     *                 because publishing fans out to subscribers under `ctl_m_`.
     */
    [[nodiscard]] graph::result_t<graph::vertex_handle_t> make_connection_locked(
        ctl_txn_t& txn, std::string_view module, std::string_view name,
        const wire::tlv_node_t* config, mem::bytes_t config_bytes, conn_settings_t settings);

    /**
     * @brief `remove_connection`'s body, for a caller that ALREADY holds `ctl_m_` — the
     *        plain, NON-RECURSIVE `std::mutex` a public entry acquires (ADR-0063 erratum 1),
     *        so an internal caller cannot reach the public entry without self-deadlocking.
     *
     * The identity vertex is retired first (`%ctl_txn_t::retire`, `ctl_m_` down for that
     * call only). Then the `conns_` entry goes, and the un-route / engine stop / socket
     * shut-down are collected on @p txn for phase 2. A same-name creation cannot slip in
     * between: creation and removal are both `OPERATION`s, and `ops_m_` is held until phase 2
     * has un-routed.
     *
     * @param forced What a refused retire does. `false`: the removal is refused with the
     *        retire's status and the connection is left exactly as it was (entry, route,
     *        link, reservations), so the caller may retry. `true` (a teardown that cannot be
     *        put off: the plane's destructor on its second try, a creation's rollback): the
     *        connection is taken down anyway, its park block kept for the graph's lifetime,
     *        and the `:children[]` listing of the vertex that stays names no link.
     * @param room  The room a creation's rollback drew for the retire (see
     *        @ref graph::graph_t::register_vertex_key), so the retire draws nothing; null for
     *        an ordinary removal.
     * @retval BACKPRESSURE (`forced = false`) the retire was refused; nothing changed.
     */
    [[nodiscard]] graph::result_t<void> remove_connection_locked(
        ctl_txn_t& txn, std::string_view name, bool forced = false,
        graph::graph_t::retire_room_t* room = nullptr);

    /**
     * @brief Register `<net_root>/<module>` and its `conn` creator endpoint, idempotently.
     *
     * Called from @ref register_module under `ctl_m_`. The endpoint is a `role_t::HANDLER`
     * vertex: its `on_write` seam is the RFC-0014 §2 dispatch, so a write is EXECUTED rather
     * than assigned and the vertex stores no value. @p catalog is declared on the endpoint
     * when this call mints it; when the endpoint already exists, a non-empty @p catalog other
     * than the one it was minted with answers `PATH_IN_USE`.
     */
    [[nodiscard]] graph::result_t<void> mint_module_locked(std::string_view module,
                                                           conn_catalog_t catalog);

    /**
     * @brief The creator endpoint's `on_write` body (RFC-0014 §2) — the payload TLV type
     *        selects create vs. remove.
     *
     * `SPEC` ⇒ create, `NAME` ⇒ remove, anything else (including an empty or undecodable
     * payload) ⇒ `TYPE_MISMATCH`. The endpoint never falls through to an ordinary assign.
     * Takes `ctl_m_` itself, so the whole dispatch — parse, module lookup, socket
     * construction, routing — is one control-plane critical section.
     * @param module  The module this endpoint creates into (captured at mint time; the path
     *                IS the module, so it is never re-derived from the payload).
     * @param catalog The module's creation catalog, captured at mint time beside @p module.
     * @param value   The written value, exactly as the graph handed it over (borrowed).
     */
    [[nodiscard]] graph::result_t<void> endpoint_write(std::string_view module,
                                                       conn_catalog_t catalog,
                                                       const graph::value_t& value);

    /** @brief The `SPEC` ⇒ create leg of `%endpoint_write`; runs in @p txn's phase 1, and
     *         refuses a config that does not conform to @p catalog before anything is built. */
    [[nodiscard]] graph::result_t<void> endpoint_create_locked(ctl_txn_t& txn,
                                                               std::string_view module,
                                                               conn_catalog_t catalog,
                                                               const wire::tlv_node_t& spec);

    /** @brief The `NAME` ⇒ remove leg of `%endpoint_write`; runs in @p txn's phase 1. */
    [[nodiscard]] graph::result_t<void> endpoint_remove_locked(ctl_txn_t& txn,
                                                               std::string_view module,
                                                               std::string_view name);

    /**
     * @brief The declaration an endpoint write resolves its (kind, role) through; caller
     *        holds `ctl_m_`.
     *
     * A module's endpoint fixes the role positionally, so the role comes from here and never
     * from the payload. @p kind is the SPEC config's `kind` when it carried one — then the
     * declaration must be THIS module's for that kind, or the kind is not one this endpoint
     * creates (`SCHEMA_NOT_FOUND`). An empty @p kind takes the module's sole declaration;
     * a module declared for two kinds is genuinely ambiguous without one (`TYPE_MISMATCH`),
     * the same refusal an ambiguous staging used to give the retired `:children[]` spelling.
     */
    [[nodiscard]] graph::result_t<const module_decl_t*> declaration_for_locked(
        std::string_view module, std::string_view kind) const;

    /**
     * @brief The `graph::graph_hooks_t::link_hold` thunk (#1816): a routed subscription
     *        edge was established (@ref acquire_link) or torn down (@ref release_link).
     *        A link that names no connection (a bus peer, a provided child) answers
     *        `NOT_FOUND`, which is dropped: only a connection has a count to hold. The link
     *        arrives as its pair (#1941) and is named through the router's registry.
     */
    static void link_hold_thunk(void* ctx, graph::link_pair_t link, bool held);
    /** @brief The router's link-edge observer (#2857): a config-constructed DIAL link with no
     *         engine publishes `UP` when its connection comes up and `DORMANT` when it fails or
     *         is lost. Every other connection's state has its own writer, and is left. */
    static void link_edge_thunk(void* ctx, std::string_view name, bool up);

    /**
     * @brief `set_link_state`'s body, for a caller that ALREADY holds `ctl_m_`.
     *
     * Resolution only: it maps @p name to its connection vertex and COLLECTS the write on
     * @p txn. The write itself is phase 2's, because it fans out to subscribers — see
     * `%ctl_txn_t`. Creation reaches it the same way for its birth liveness, so the two
     * doors publish through one body and one discharge.
     */
    [[nodiscard]] graph::result_t<void> set_link_state_locked(ctl_txn_t& txn, std::string_view name,
                                                              link_state_t state);

    /**
     * @brief A self-healing connection's liveness transition, published by the thread that
     *        drives its engine: resolve the connection whose engine is @p engine and write
     *        @p state to its vertex, or nothing once it is removed.
     *
     * An `OPERATION` of its own, so a publish and a teardown of the same connection never
     * interleave, and no publish lands on a retired vertex.
     * @return False, writing nothing, on a thread inside a control-plane transaction (a
     *         fan-out of its discharge): the engine keeps the state for its next publish.
     */
    bool publish_engine_state(const self_heal_link_t* engine, link_state_t state);

    /** @brief The body of @ref acquire_link ( @p held ) and @ref release_link. */
    [[nodiscard]] graph::result_t<void> hold_link(std::string_view name, bool held);

    /**
     * @brief Serializes every CONTROL-PLANE mutation here (ADR-0063 §3).
     *
     * This class had no synchronization at all, yet a creation writes `conns_` and
     * `pending_links_` while `settings_of` / `with_link` / `remove_connection` traverse `conns_`
     * — and the graph invokes the connection factory OUTSIDE `map_mutex_`, on whichever
     * transport's receive thread delivered the CREATE. Two transports means two such threads,
     * so concurrent `std::map` inserts (and the readers racing their rebalance) were reachable
     * on any ordinary multi-transport node.
     *
     * A plain mutex is deliberate. The guarded section constructs sockets and can block for
     * milliseconds, which rules out an interrupt-disable critical section outright and makes a
     * spinlock a priority-inversion hazard on single-core FreeRTOS (ADR-0063 erratum 1).
     *
     * **Lock order (ADR-0063 §3, erratum 7).** `ops_m_ → this → fwd_router_t::ctl_m_ →
     * graph_t::map_mutex_ → the vertex stripe`, and nothing on the forward or delivery
     * path takes any of them. The order is only half the discipline, though, and the
     * weaker half: an order says which lock may nest inside which, and says nothing about
     * a call that comes back round the outside. The binding rule is the second one:
     *
     * > **`ctl_m_` is NEVER held across a call that can re-enter `transport_vertex_t`** —
     * > a subscriber fan-out (`graph_t::write`) or a thread join (`self_heal_link_t::stop`,
     * > a socket destructor) — and **`ops_m_`, which IS held across those, is never taken
     * > by a door such a call can reach.**
     *
     * Both re-entries were reachable before RFC-0014 S6 (#492), and S6's own wiring is what
     * made them live: a routing-plane subscriber of a connection's liveness drives
     * @ref acquire_link, so a publish made under a single control mutex re-entered a
     * non-recursive lock on its own thread, and a teardown that waited on the thread
     * publishing did the same across two threads. Both now run in phase 2 of a
     * `%ctl_txn_t`, with `ctl_m_` already released. What the class still holds `ctl_m_`
     * across — `graph_t::find` / `register_vertex_key` / `hide_from_enumeration`,
     * `fwd_router_t::add_child` — are structural mutations that dispatch nothing and join
     * nothing, so they cannot come back round.
     *
     * Enforced, not merely documented: `%ctl_txn_t` is the only acquisition of either
     * mutex in the class, the discharge is its destructor's, and the ownership stamps make
     * a re-entry an assertion rather than a hang (`net_lock_order_test`).
     */
    mutable tr::mutex_t ctl_m_;

    /**
     * @brief Serializes whole control-plane OPERATIONS — the outer half of the pair.
     *
     * ADR-0063 §3 promised that a create / remove / liveness publish is serialized "in
     * full", and while one mutex covered the whole operation it was. S6 moves the discharge
     * out of `ctl_m_`, which alone would let one operation's deferred work interleave with
     * another's decision — concretely, `set_link_state`'s deferred `graph_t::write` landing
     * on the vertex a concurrent `remove_connection` is retiring, which is a genuine race
     * (`net_control_plane_race_test` reports it under TSan) and not merely an odd ordering.
     * This mutex restores the promise: an `OPERATION` transaction holds it across BOTH
     * phases.
     *
     * It is therefore held across the fan-out and the joins — and that is safe for exactly
     * one reason, which is the reason it exists as a second mutex rather than as `ctl_m_`
     * held longer: **no door a fan-out can reach takes it.** @ref acquire_link,
     * @ref release_link, @ref with_link, @ref settings_of, @ref module_for and
     * `is_structural` are `LOOKUP` scope. A callback that instead MUTATES the control plane
     * re-entrantly — a liveness subscriber calling @ref remove_connection — is refused by
     * assertion rather than deadlock; that is a restriction, and a deliberate one: a
     * teardown re-entered from inside its own teardown's fan-out has no defined meaning.
     */
    mutable tr::mutex_t ops_m_;

    /**
     * @brief The thread inside a `%ctl_txn_t`'s phase 1 — the S6 lock-order self-check.
     *
     * `%tr::detail::unowned_thread_id()` means "nobody". Written under `ctl_m_` and read from
     * anywhere, hence atomic: the read that matters is a re-entrant one, made by a thread
     * that is about to block on the mutex this same thread holds. Without it that bug is a
     * silent hang wherever the callback happened to be installed; with it, it is a
     * diagnosable assertion at the acquisition site.
     *
     * The identity is `%tr::detail::thread_id_t` and **not** `std::thread::id` (#1532): the
     * latter lowers to `pthread_self()`, which ESP-IDF ASSERTS out of for any task it did not
     * register — the IDF main task included — so v0.15.0 abort-looped at boot on a stamp it
     * could not take. See `%thread_id.hpp` for the mechanism and for why the sentinel and
     * every live value must stay distinguishable.
     */
    mutable std::atomic<tr::detail::thread_id_t> ctl_owner_{};

    /** @brief The same stamp for `ops_m_` — the thread inside an `OPERATION` transaction,
     *         across both its phases. This is the one a re-entrant mutation trips. */
    mutable std::atomic<tr::detail::thread_id_t> ops_owner_{};
    /** @brief A link's down reported on the thread inside an `OPERATION`, which cannot take
     *         `ops_m_` again (#2857): a dial that failed before its router's notifier was in,
     *         replayed by `add_child`. Read, and cleared, by the birth publish of the same
     *         operation; only the `ops_m_` holder touches it. */
    bool down_in_op_ = false;

    graph::graph_t& graph_;
    fwd_router_t& router_;
    mem::mem_backend_t* rx_backend_;  // RX segment source for owned view-delivering sockets
    // TX gather store for owned sockets (#873 / ADR-0079), and since #1780 the store every
    // table below and every factory-built link object is drawn from: this net plane's one
    // injected source (the net sub-pool when nothing is injected, ADR-0083 Q21).
    mem::block_source_t* egress_src_;
    const link_memory_t* link_memory_;  // the node-wide link memory default, or null (#2574)
    wait_module_t* wait_;               // the node's wait module, or null (#2147)
    mem::string_t net_root_;
    // One factory-catalog row: the constructor and the kind's capability declarations
    // (RFC-0014 S5). Traits ride WITH the factory so one lookup answers both.
    struct kind_entry_t {
        transport_factory_t factory;
        transport_kind_traits_t traits;
    };

    // Pre-supplied links awaiting their SPEC, and created connections, both by NAME;
    // the transport-factory catalog by config `kind`.
    mem::sorted_map_t<mem::string_t, transport_t*> pending_links_;
    mem::sorted_map_t<mem::string_t, conn_t> conns_;
    mem::sorted_map_t<mem::string_t, kind_entry_t> transport_types_;
    // Declared modules — see register_module / module_for (declared-only, ADR-0073 §4).
    // A flat vector, not a map: this is written at setup and read once per
    // connection creation, so an rbtree buys nothing a linear scan over a handful of entries
    // does not — and it costs a whole extra container instantiation in flash. Nothing here is
    // on the forward path.
    mem::block_array_t<module_decl_t> modules_;

    /**
     * @brief The creator endpoint's `on_write` context — the hook's `ctx` (RFC-0028 D10).
     *
     * It outlives this object. A retired value seam is freed only at `graph_t::collect`
     * (ADR-0072), so the context the seam names lives as long: it is drawn from the graph's
     * table source and freed by the graph, through `graph_t::park_reserved`, at that same
     * point. Until then a write that arrives finds `kGone` in `calls` and answers `NOT_FOUND`,
     * as the absent path the endpoint now is. The count in `calls` is what the destructor drains
     * (`%tr::park_wait`) before it lets anything go: no lock and no condition variable per
     * endpoint (#3261).
     */
    struct endpoint_ctx_t {
        /** @brief The bit the destructor sets in `calls`: no later call comes in. */
        static constexpr std::uint32_t kGone = 0x80000000U;
        transport_vertex_t* self; /**< @brief The owning transport vertex; alive for a call
                                   *          counted in `calls`, dangling once drained. */
        mem::string_t module;     /**< @brief The module the endpoint creates under. */
        conn_catalog_t catalog;   /**< @brief The module's creation catalog (borrowed; empty ⇒
                                   *          none declared, nothing validated). */
        mem::block_source_t* src; /**< @brief The source this context was drawn from. */
        /** @brief The endpoint vertex the destructor retires; engaged once it is registered,
         *         which every entry of `endpoints_` is. */
        std::optional<graph::vertex_handle_t> vertex{};
        /** @brief Calls inside `endpoint_write` right now, plus `kGone`. */
        std::atomic<std::uint32_t> calls{0};
    };
    /** @brief One context per minted creator endpoint, each in its own block that never moves.
     *         Appended under `ctl_m_`; handed to the graph to free by the destructor. */
    mem::block_array_t<endpoint_ctx_t*> endpoints_;
};

}  // namespace tr::net
