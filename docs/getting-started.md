# Getting started (C++ reference implementation)

> Build the reference node, register a vertex, wire up pub/sub, then send a value
> between two nodes over a wire — about ten minutes. Every snippet below is the real
> API. The programs under `cpp/core/examples/` compile and self-check under `ctest`;
> [Examples](examples/index.md) catalogues them.

New here? Start with [the first program](examples/first.md): one file that CI builds and runs.

A libtracer node is a **graph of addressable vertices**. A vertex is addressed by a
**path** (`/sensor/temp`), resolved **once** to a handle, then read/written/awaited on
that handle. A stored value is opaque bytes behind a zero-copy **`view_t`**; the same
bytes are what travel on the wire when two nodes are connected.

```{mermaid}
flowchart LR
    accTitle: One vertex and its three kinds of subscriber
    accDescr: A publisher writes a view to the vertex /sensor/temp. The vertex delivers to a callback subscriber, wakes a thread waiting in await, and for a remote subscriber sends FWD through a transport to a peer node.
    P["publisher<br/>write(v, view_t)"] --> V(("vertex<br/>/sensor/temp"))
    V --> C["callback subscriber"]
    V --> A["thread in await()"]
    V -. remote subscriber .-> W["FWD → transport → peer node"]
```

## 1. Build it

```sh
git clone https://github.com/avatarsd-llc/libtracer
cmake -S cpp/core -B cpp/core/build -DBUILD_TESTING=ON
cmake --build cpp/core/build -j
ctest --test-dir cpp/core/build
```

C++23 (GCC 13+ / Clang 16+). The example programs drop out of the same build:

```sh
./cpp/core/build/examples/in_process_pubsub      # §3–§4 below
./cpp/core/build/examples/two_node_fwd           # §5 below
```

### Build options

The default build is the full node — modularity is opt-out. Four options matter on a
first build; the rest of the module set is enumerated in
[Reference 10 — module catalog](reference/10-module-catalog.md).

| option | default | what it selects |
| --- | --- | --- |
| `BUILD_TESTING` | unset (off) | compiles `cpp/core/tests` and registers the example programs as `example_*` smoke tests (`cpp/core/CMakeLists.txt:if(PROJECT_IS_TOP_LEVEL AND BUILD_TESTING AND EXISTS`) |
| `LIBTRACER_BUILD_EXAMPLES` | on when libtracer is the top-level project | compiles the programs under `cpp/core/examples/` (`cpp/core/CMakeLists.txt:option(LIBTRACER_BUILD_EXAMPLES`) |
| `LIBTRACER_NET_PLANE` | `ON` | the FWD routing plane — `op_resolve`, `fwd_router_t`, `transport_vertex` (`cpp/core/CMakeLists.txt:option(LIBTRACER_NET_PLANE`) |
| `LIBTRACER_WITH_QUIC` | `OFF` | configures the linux platform's `libtracer_quic` and `libtracer_webtransport` targets; needs msquic installed (`cpp/core/CMakeLists.txt:option(LIBTRACER_WITH_QUIC`) |

The examples that need the routing plane, `two_node_fwd` among them, are built and
registered only under `LIBTRACER_NET_PLANE`, so `ctest -R example_` runs fewer of them
when the net plane is off (`cpp/core/examples/CMakeLists.txt:if(BUILD_TESTING)`).

Sizes and policy types — the axes that decide a node's static RAM — are a separate
kind of knob from the module set, and they are not visible from the integrator's CMake
line. [The configuration space](design/config/00-configuration-space.md) enumerates all
three axis kinds and what each costs on a given target.

## 2. Use it as a dependency

`cpp/core/` installs as a CMake package, so a downstream project links libtracer without
vendoring and gets one namespaced target, `libtracer::libtracer`, however it was pulled
in.

**Installed, via `find_package`:**

```sh
cmake -S cpp/core -B cpp/core/build -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/core/build -j
cmake --install cpp/core/build --prefix /usr/local   # any prefix on CMAKE_PREFIX_PATH
```

```cmake
find_package(libtracer 0.24 REQUIRED)             # the minor in VERSION; 0.24 ≠ 0.25 (pre-1.0)
target_link_libraries(app PRIVATE libtracer::libtracer)
```

The package version file is written with `COMPATIBILITY SameMinorVersion`
(`cpp/core/CMakeLists.txt:write_basic_package_version_file(`): pre-1.0, a minor bump may break the C++ API, so a
request for one minor never silently accepts another. Ask for the minor in the
repository's `VERSION` file (`cat VERSION`); a request for any other minor fails to
configure.

The installed static archive is `libtracer.a`, so a non-CMake build links it with the
conventional `-ltracer`.

**In-tree, via `FetchContent` (no install step):**

```cmake
include(FetchContent)
FetchContent_Declare(libtracer
    GIT_REPOSITORY https://github.com/avatarsd-llc/libtracer
    GIT_TAG        main            # pin a commit — protocol v1 is DRAFT
    SOURCE_SUBDIR  cpp/core)
FetchContent_MakeAvailable(libtracer)
target_link_libraries(app PRIVATE libtracer::libtracer)   # same target either way
```

**Embedded / platform:** consume a prebuilt integration rather than building the core
directly — the [ESP-IDF managed component](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/platform/esp-idf)
(`REQUIRES libtracer`)
or [PlatformIO](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/platform/esp-idf/platformio).

## 3. A first node — register, write, read

```cpp
#include <array>
#include <cstddef>
#include <optional>
#include <span>

#include "libtracer/tracer.hpp"
using tr::graph::graph_t, tr::graph::path_t, tr::graph::role_t;

graph_t g;
// Resolve the path ONCE to a vertex_handle_t — the hot-path token, no strings after.
// register_vertex is infallible on a literal: it returns the handle, with no deref.
const tr::graph::vertex_handle_t temp =
    g.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);

// A value is opaque bytes owned by a refcounted segment. over_bytes copies the input
// once and reports allocation failure as an empty optional — the caller's BACKPRESSURE.
const std::array<std::byte, 4> le23{std::byte{23}, std::byte{0}, std::byte{0}, std::byte{0}};
std::optional<tr::view::view_t> value = tr::view::over_bytes(le23);
if (!value) return;                    // allocation failure

(void)g.write(temp, *value);           // view_t converts implicitly to the stored rope_t

auto got = g.read(temp);               // result_t<value_ref_t>
if (got) {
    std::span<const std::byte> bytes = (*got)->only().bytes();
    // … 23, little-endian, the wire order …
}
```

**The one idea that matters:** `register_vertex` returns a **`vertex_handle_t`**, and
the hot path — `write(v, …)` / `read(v)` — takes that handle. No string formatting, no
parse, no map lookup per call ([Reference 03 — addressing](reference/03-addressing.md)
§static path handles). The `path_t("…")` constructor parses the literal once
([ADR-0054](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0054-path-t-parse-once-constructor.md));
a runtime string uses the fallible `path_t::parse`. The infallible-register rule is
[ADR-0056](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0056-vertex-handle-infallible-register.md);
a path whose collision is a genuine runtime outcome uses `try_register_vertex` instead.

`tr::view::over_bytes`
(`cpp/core/include/libtracer/core/mem_heap.hpp:over_bytes(std::span<const std::byte> bytes)`) is the
one audited place that turns a byte span into an owned `view_t`. A hand-rolled
`heap_alloc` + `memcpy` + `view_t::over` triplet is the pattern it replaces, and it
loses the allocation-failure signal that `std::optional` carries.

**`read` returns a reference, not a copy.** `graph_t::read` and `graph_t::await` return
`result_t<value_ref_t>`
(`cpp/core/include/libtracer/core/graph.hpp:graph_t::read(vertex_handle_t v, std::string_view caller`, `cpp/core/include/libtracer/core/graph.hpp:graph_t::await(vertex_handle_t v, std::uint64_t now`), so `(*got)` is a
`value_ref_t` and `(*got)->…` reaches the referenced `value_t`. The rule: *a read of a
published value returns a reference to it; a read that composes a new value returns a
reference to a fresh block* — so `read_children_folded`, its siblings and a handler's
`on_read` answer the same `value_ref_t` (RFC-0028 D11: one read type).
Under an injected `std::pmr::memory_resource` an outstanding `value_ref_t` **pins** the
value it names (`cpp/core/include/libtracer/core/value.hpp:value_ref_t`), so a long-lived reference
holds the graph's memory; take the bytes and drop it.

```{note}
`rope_t::only()` has a precondition — `link_count() == 1`, debug-asserted
(`cpp/core/include/libtracer/core/rope.hpp:rope_t::only`). It is the consumer's explicit "this value
is one segment", correct for a scalar written as above. A consumer that cannot promise
contiguity calls `materialize()` instead, which returns the single link when there is
one and pays a single flatten copy otherwise.
```

## 4. Pub/sub — subscribe and fan out

A write fans out to every subscriber. Three delivery styles, all on the same vertex:

```cpp
// (1) an in-process callback, fired inline on each write with the delivered value_t.
//     The callback is bound BY ADDRESS: it must be a named lvalue, and it and any
//     state it captures must outlive every delivery.
auto on_temp = [](const tr::graph::value_t& v) { /* … use v.only().bytes() … */ };
(void)g.subscribe(path_t("/sensor/temp"), on_temp);

// (2) a spec-faithful target vertex (a write re-dispatches the value to /log/temp)
(void)g.subscribe(path_t("/sensor/temp"), path_t("/log/temp"));

// (3) a thread blocking on the next write (the single-shot primitive). The deadline is on
//     the application's clock, which libtracer never reads: the wait ends on the write, or
//     when the app passes a `now` at or past `deadline` to g.expire_awaits(now).
const std::uint64_t now = app_now_ms();  // the application's own monotonic clock
const std::uint64_t deadline = now + 2000;
auto r = g.await(temp, now, deadline);

(void)g.write(temp, *value);           // → (1) and (2) fire; (3) wakes
```

The callback form is sugar over the primitive
`subscribe(const path_t&, subscriber_fn_t fn, void* ctx)` with
`subscriber_fn_t = void (*)(void* ctx, const value_t& value)`
(`cpp/core/include/libtracer/core/subscriber.hpp:subscriber_fn_t`). The sugar takes the callable as
`F&`
(`cpp/core/include/libtracer/core/graph.hpp:graph_t::subscribe(const path_t& src, F&`), so a
temporary lambda written inline at
the call site does not compile — and would dangle if it did. **Lifetime obligation:**
the bound callable is the `ctx`, and `ctx` must outlive every possible delivery;
`unsubscribe` only deactivates the edge slot, and a delivery already in flight
completes against it.

Full program: [`in_process_pubsub.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/examples/in_process_pubsub.cpp)
(walked through in [in-process pub/sub](examples/in-process-pubsub.md)); it also
declares the STREAM ring depth owner-side with `vertex_policy_t::retention` and reads the vertex
shape back through `:schema`.

## 5. Two nodes over a wire

Two nodes each own a `graph_t`; a **`fwd_router_t`** on each node routes **`FWD`**
frames between its local graph and a set of *named transport links*. A `FWD` frame
carries its own route: `dst` is the explicit source route to the target (one NAME per
hop), and each hop **strips the segment it consumed** and **prepends its name for the
inbound link to `src`** — so when the frame lands, the accumulated `src` is the exact
way back for the reply. No per-request state lives on any hop
([ADR-0040](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0040-net-plane-is-explicit-source-routed-only.md),
[RFC-0004 §D](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0004-remote-operation-addressing.md)).

```{mermaid}
flowchart LR
    accTitle: A write from node A to a subscriber on node B
    accDescr: Node A's graph writes /b/sensor/temp, finds no local vertex there and hands the write to the door /b. Router A peeks the first dst segment, finds link b, strips b and sends over the transport. Router B sees dst /sensor/temp as a local terminus, writes /sensor/temp on node B, and the subscriber on B is delivered the value.
    CA["node A: node_a.write(/b/sensor/temp)"] --> RA["router A (door /b)<br/>peek first dst seg → link b"]
    RA -->|"strip b"| T(["transport (wire)"])
    T --> RB["router B<br/>dst=/sensor/temp → local terminus"]
    RB --> M(("node B: /sensor/temp")) --> S["B's subscriber"]
```

```cpp
// Declaration order is load-bearing: the channel is declared LAST so it destructs
// FIRST — its receive threads join before the routers they call into are gone.
graph_t node_a, node_b;
// Each router takes a boot epoch that differs across boots (an NVS counter, the RTC, an RNG).
tr::net::fwd_router_t router_a(node_a, tr::net::boot_epoch_t{1});
tr::net::fwd_router_t router_b(node_b, tr::net::boot_epoch_t{1});
tr::net::loopback_channel_t channel;               // an in-process dev "wire"

// B owns the target vertex and a subscriber; A knows its link to B as "b".
(void)node_b.register_vertex(path_t("/sensor/temp"), role_t::STORED_VALUE);
// attach_link registers each link together with its connection vertex (/b, /a).
(void)router_a.attach_link("b", channel.a());   // a dst starting with /b routes over the wire
(void)router_b.attach_link("a", channel.b());   // B's name for the inbound link (the way back)

auto on_temp = [](const tr::graph::value_t& v) { /* … v.only().bytes() … */ };
(void)node_b.subscribe(path_t("/sensor/temp"), on_temp);   // named lvalue, as in §4

// A cross-node value is ONE complete VALUE TLV, so the peer decodes it structurally.
std::vector<std::byte> value_tlv;
tr::wire::emit_tlv(value_tlv, tr::wire::type_t::VALUE, tr::wire::opt_t{}, le23);

// An ordinary write on A. A has no /b/sensor/temp: the path crosses the connection vertex
// /b, so A's router builds FWD{ op=WRITE, dst=/b/sensor/temp, src=<empty>, payload }, strips
// "b" and forwards /sensor/temp across the wire; B's terminus writes it and, because src is
// empty, answers nothing. No vertex is made on A.
const auto temp_on_b = node_a.make_path("/b/sensor/temp");
(void)node_a.write(*temp_on_b, *tr::view::over_bytes(value_tlv));
// node B's subscriber receives 23 — the bytes made a full trip over the wire.

// To hear B's answer, pass a pending handle; it must outlive the request: it is disarmed
// by the reply, by slot.cancel(), or by its destructor. B answers with a write back to A's
// reply token: out.error is empty on success, or holds the status B's ERROR carried.
auto on_ack = [](void*, const tr::graph::pending_outcome_t& out) { /* out.error, out.payload */ };
tr::graph::pending_t slot(on_ack, nullptr);
(void)node_a.write(*temp_on_b, *tr::view::over_bytes(value_tlv), slot);
```

```{note}
A read or write on a path below a connection vertex reaches the remote
([#1944](https://github.com/avatarsd-llc/libtracer/issues/1944)), and so does a subscription
toward a remote vertex through `graph_t::subscribe`. A remote read needs the asynchronous
form, which takes a `pending_t`: the synchronous read answers only for local vertices until
[#1946](https://github.com/avatarsd-llc/libtracer/issues/1946). Do not build `FWD` bytes by
hand and feed them to `on_frame` under a made-up link name: that is the pattern the door
replaces ([fwd-router](modules/fwd-router.md)). The
[`two_node_fwd.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/examples/two_node_fwd.cpp)
example still feeds a hand-built frame; [#3419](https://github.com/avatarsd-llc/libtracer/issues/3419) replaces it with a first program that links two nodes the supported way.
```

**Going to a real socket is a one-line swap:** replace the loopback endpoints with two
**`udp_transport_t`** instances — `tr::net::udp_transport_t(bind_port, "127.0.0.1",
peer_port)` — and the routers and graphs above are unchanged. That exact swap is
[`udp_test.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/tests/udp_test.cpp)'s
two-node test, and the two-*process* UDP version powers the
[network benchmark](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/bench). Measured
hop and end-to-end figures are on the generated
[performance page](performance.md).

Two properties of this net plane are worth knowing from the first frame:

- **A forward hop of a contiguous frame allocates nothing of its own.** The router reads
  three headers by offset, builds the shrunk-`dst` and grown-`src` heads on the stack, and
  scatter-gathers them with untouched views of the inbound frame. `bench_forward_heap`
  CI-gates *that arm* at zero allocations — but the gate covers the hop's own work against a
  **stub link**, not the shipping transport's `iovec` table, which spills to the heap above
  16 spans (`bench_transport_iov` measures the spill at 17 caller spans / ~288 B). And a
  **multi-link rope** frame draws its scatter-gather table from the injected receive source,
  because the sub-span count is the sender's choice and is known only at run time: nothrow,
  not allocation-free. See [04 §multi-hop FWD forwarding](reference/04-communication-flows.md).
- **Routes cannot loop.** `dst` only ever shrinks — by a whole mount run per hop, never by
  nothing — so a route is
  finite and a physical cycle is harmless per-op: there is no revisit check and none is
  needed. No dedup tables, no hop counters — loop-freedom is by construction.

## Where to go next

- **[Examples](examples/index.md)** — the compile-tested programs, each with a
  walkthrough.
- **[Module guide](modules/index.md)** — every module, its interface, and how they
  compose (start at the [interface map](modules/interface-map.md)).
- **[Wire walkthrough](modules/wire-format-bits.md)** — the exact bytes, annotated.
- **[Reference](reference/00-overview.md)** — the descriptive six-layer model.
- **[Specification](spec/v1.md)** — the normative v1 wire protocol.
