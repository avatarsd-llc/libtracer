# graph — vertices, read/write/await, dispatch (L4)

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone building a node's graph: registering vertices, reading, writing, awaiting and
> subscribing.

```{admonition} In one paragraph
:class: tip
The graph is the node. A **`vertex_t`** is a named, addressable slot holding a value
(a `rope_t` — a contiguous scalar is the single-link case), a bounded history, or a
user handler. The data surface is **`read` / `write` / `await`** over the value, plus
**`assign` / `propagate`** when the state transition and the edge transition are wanted
separately; every control surface (subscriptions, QoS) is a **field-write** to a
`:`-addressed field. `write` fans out to subscribers by **cloning the value** (a refcount
bump, no copy). The last-known-value path takes **no per-vertex mutex**.
```

## What it does

`graph_t` owns the vertex map (keyed on canonical [path](path.md) bytes). Each vertex
has a **role**: *stored-value* (last-writer-wins), *stream* (the CONSUMER's bounded ring —
a producer never queues, so the ring lives on the *receiving* vertex and is bounded in BYTES
by that vertex's own injected `mem::block_source_t` via `vertex_policy_t::ring_source`
([RFC-0025](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0025-stream-class-values.md) §4.6.1) — whose depth the
owner declares host-side with `vertex_policy_t::retention`, and which no peer can read or write —
[RFC-0022](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md) §3.C), or *handler* (`on_read` / `on_write` — covering
computed, proxy, sink, live-MMIO patterns). The last-known-value slot is a one-word
`value_t*` swap under the slot policy ([RFC-0028](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0028-lean-value-path.md) slice 3), so `read` / `write` of the value take **no
per-vertex mutex**; that mutex guards the subscriber list, the history ring and the
`await` waiter accounting, and a per-vertex condvar makes `await` block until the next
write.

What a vertex keeps after a write is one policy, `retention_t { NONE, LAST, N }`
([RFC-0028](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0028-lean-value-path.md) §5.4),
declared owner-side with `vertex_policy_t::retention`. Each role has a default — a handler keeps `NONE`, a
stored value `LAST`, a stream `N` — and a stored value or a stream may be declared `NONE`: the
pure relay, which delivers every write to its subscribers, keeps nothing, and answers `read`
with `NOT_FOUND`. A relay whose subscribers are all callbacks delivers from the writer's stack
and draws no block at all. App fields carry the same enum: a `wo` field is `NONE`, so its
write reaches `on_app_field_write` and is stored nowhere.

The slot is a build-time policy. By default it is `single_writer_slot_t`, whose one wait
is a guard that never spins (#1618): a striped mutex on a host, an interrupt-masked
section on a chip. A host can opt into `hazard_slot_t`, which is lock-free but still pays
one contended increment to promote a read into an owning handle. The claim the code supports is the mutex one, not an absence of
contention; the costs are in [design/concurrency](../design/concurrency/README.md).

**Subscriptions are field-writes, not a verb**
([ADR-0006 — read/write/await API, no connect](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0006-read-write-await-api-no-connect.md)):
subscribing *is* writing a `SUBSCRIBER` TLV into `:subscribers[]`. On each write the
dispatcher clones the value to every subscriber's target vertex and in-process callback.
A delivery **terminates at its target** — store and notify, never a re-dispatch to the
target's own `:subscribers[]` — so a dispatch-level cycle cannot form and there is no
depth cap to tune (`cpp/core/include/libtracer/core/graph.hpp:There is no in-process`;
[ADR-0051 — delivery terminates at target, no dispatch limits](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0051-delivery-terminates-at-target-no-dispatch-limits.md),
[RFC-0007 — delivery terminates at target](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0007-delivery-terminates-at-target.md)).
Propagation past a target is exclusively the target's own logic — a controller
re-emitting on its execution. `:schema` reads return a `POINT` descriptor.

Retention is vertex state. A subscription's latch (`durability_request`) and its `enabled` bit are edge state, separate from retention.

## Interface

```cpp
enum class role_t { STORED_VALUE, STREAM, HANDLER };
enum class retention_t { NONE, LAST, N };  // RFC-0028 §5.4 — per vertex AND per app field
enum class share_hint_t { DEFAULT, SHARE, COPY };  // RFC-0022 Amendment 3 — owner-side
enum class delivery_mode_t { IF_NEWER, UNCONDITIONAL, EXPLICIT };

// There is NO per-vertex settings type. RFC-0022 §3.B deleted `settings_t` outright: four
// of its seven knobs were inert, `durability` became the subscription's (below), and the two
// survivors are construction parameters an OWNER declares — see vertex_policy_t below
// (RFC-0028 §4.12, D12). Nothing is inherited (§3.F).

struct delivery_policy_t {  // ONE subscription's delivery policy (RFC-0022 §3.A) — 2 B packed
    std::uint16_t bits;     // 0-1 reliability | 2-4 priority | 5 durability_request | 6-7 delivery_class
                            // 8 one_shot | 9 suspended | 10 permanent | 11-15 rsvd
};

struct write_ctx_t {         // the per-call context a write carries into on_write (#375)
    std::string_view subject;  // the writer's resolved subject token; EMPTY = the local host
    bool is_local_owner() const noexcept;  // subject.empty()
    const net::link_kind_t* link;  // the arrival link's catalog (kind, role); null = none (#1650)
};                           // BORROWED for the call, like the value beside it — copy if retained

template <class R, class... A>
struct hook_t<R(A...)> {     // THE callback idiom (RFC-0028 D10): {fn, ctx}, 16 B, owns nothing
    R (*fn)(void* ctx, A...);
    void* ctx;               // caller-owned; must outlive the vertex
};
thunk(f);                    // hook over a callable you keep alive (a stateless one: any lifetime)

struct handlers_t {                                       // seven hooks, 112 B on the host
    hook_t<result_t<value_ref_t>()>                               on_read;    // one read type
    hook_t<result_t<void>(const value_t&, const write_ctx_t&)>    on_write;   // BY REFERENCE
    hook_t<result_t<view_t>()>                                    on_children;
    hook_t<admission_t(const value_t&, const write_ctx_t&)>       on_admit;
    hook_t<result_t<view_t>(std::string_view, const view_t&, const write_ctx_t&)>
                                                                  on_app_field_admit;
    hook_t<void(std::string_view, const view_t&)>                 on_app_field_write;
    hook_t<std::optional<value_ref_t>(std::string_view)>          on_app_field_read; // live
};                            // keep a value past on_write/on_admit: value_ref_t::keep(value)

using subscriber_fn_t = void (*)(void* ctx, const value_t& value);
struct subscriber_entry_t { std::uint32_t slot, generation; };  // one :subscribers[] entry
class  subscription_t { /* opaque: producer vertex + its subscriber_entry_t; graph_t is the
                           sole friend. Public: default-construct, copy, operator==, entry(). */ };

template <class Fn> struct graph_hook_t { Fn fn; void* ctx; };  // one graph-wide seam
struct graph_hooks_t {        // the graph-wide seams as ONE aggregate (RFC-0028 D9)
    graph_hook_t<sub_observer_fn_t>     subscription_observer;
    graph_hook_t<remote_delivery_fn_t>  remote_delivery;        // the router installs it
    graph_hook_t<wire_target_fn_t>      wire_target;            // the router installs it
    graph_hook_t<stats_sampler_fn_t>    stats_sampler;          // the router installs it
    graph_hook_t<link_hold_fn_t>        link_hold;              // the transport plane's (#1816)
    graph_hook_t<subject_lookup_fn_t>   subject_lookup;         // ACL enforcement switch
    graph_hook_t<session_admission_fn_t> session_admission;     // per-session subscribe check
                              // + teardown event (#1841); needs config_t::kSessionAdmission
    graph_hook_t<link_name_fn_t>        link_name;              // the router installs it (#1941)
    graph_hook_t<peer_names_fn_t>       peer_names;             // the router installs it (#3513)
};

struct vertex_policy_t {      // everything the OWNER declares about one vertex (RFC-0028 D12)
    std::optional<retention_t> retention;          // unset ⇒ the role's default (§5.4)
    std::uint32_t              depth = 1;          // ring depth under retention_t::N
    share_hint_t               share_hint = share_hint_t::DEFAULT;  // RFC-0022 Am. 3
    mem::block_source_t*       ring_source = nullptr;   // RFC-0025 §4.6.1; null ⇒ graph default
    bool                       ring_reliable = false;   // §4.4 pressure arm
    delivery_mode_t            delivery_mode = delivery_mode_t::IF_NEWER;
    app_fields_decl_t          app_fields;         // owning OR borrowed (RFC-0010 §A)
};

class graph_t {
    explicit graph_t(mem::block_source_t& src = mem::heap_source(), graph_hooks_t hooks = {});

    // registration and removal — the policy is applied WHOLE, at registration
    vertex_handle_t register_vertex(const path_t&, role_t, handlers_t = {},
                                    vertex_policy_t policy = {});
    result_t<vertex_handle_t> try_register_vertex(const path_t&, role_t, handlers_t = {},
                                                  vertex_policy_t policy = {});
    result_t<void> retire(vertex_handle_t, std::size_t reserved = 0);  // logical absence, subtree-wide
    std::uint32_t  retire_generation(vertex_handle_t) const noexcept;  // the vertex's stamp now (diagnostic)
    void           restamp(vertex_handle_t);     // bump the stamp alone, nothing emptied (RFC-0029 §8.2)
    void           collect();                    // free seams parked before the last call — CALLER-timed
    std::size_t    parked_seam_count() const;    // how many await a collect()
    std::size_t    park_capacity() const;        // slots the park's block holds; the collect() after a burst's gives it back
    result_t<void> park_release(retired_callback_t);   // BACKPRESSURE when the park cannot grow
    result_t<void> reserve_park(std::size_t n = 1);    // ... so reserve its slots up front
    void           unreserve_park(std::size_t n = 1) noexcept;
    void           park_reserved(retired_callback_t) noexcept;  // never refused
    template <class T, class... A> T* make_parked(std::size_t slots, A&&...) noexcept;  // a T + its reservations
    template <class T> void drop_parked(T*, std::size_t slots) noexcept;                // undo make_parked
    std::optional<vertex_handle_t> find(std::span<const std::byte> key) const;

    // the node-scoped vertex index — bound-path addressing (RFC-0024 §6.4)
    std::size_t vertex_slot_count() const noexcept;
    std::optional<vertex_slot_t>    vertex_slot(vertex_handle_t) const noexcept;   // mint side
    std::optional<vertex_handle_t>  deref_vertex_slot(std::uint32_t index,
                                                      std::uint32_t generation) const noexcept;
    std::optional<vertex_slot_t>    vertex_slot_at(std::uint32_t index) const noexcept;  // O(1)
    bool allows(vertex_handle_t, std::string_view caller, acl_right_t) const;  // the §6.2 check

    // value plane
    result_t<value_ref_t> read (vertex_handle_t, std::string_view caller = {}) const;
    result_t<void>        write(vertex_handle_t, rope_t, std::string_view caller = {},
                                const net::link_kind_t* link = nullptr);  // #1650
    result_t<value_ref_t> await(vertex_handle_t, std::uint64_t now, std::uint64_t deadline,
                                std::string_view caller = {});      // the app's clock (#2579)
    std::uint64_t         expire_awaits(std::uint64_t now) noexcept;  // ends due awaits
    result_t<void>        assign(vertex_handle_t, rope_t, std::string_view caller = {});
    result_t<void>        propagate(vertex_handle_t);
    result_t<std::size_t> history(vertex_handle_t, std::span<value_ref_t> out) const;  // 0 allocs
    result_t<value_ref_t> read (vertex_handle_t, const field_path_t&,       // ONE read type
                                std::string_view caller = {}) const;        // (RFC-0028 D11)
    // RFC-0008 §E drain cursor — what the stream OWES, and how to say it is paid
    result_t<std::size_t> drain_unflushed(vertex_handle_t,
                                          std::vector<value_ref_t>& out,
                                          std::uint64_t* gap_before = nullptr);
    result_t<void>        mark_flushed(vertex_handle_t);

    // owner-side declarations (RFC-0022 §3.C) — host API only, NO wire surface. ONE verb:
    // only the members the caller names move; an unset member keeps what the vertex holds.
    result_t<void> set_policy(vertex_handle_t, vertex_policy_t);  // SCHEMA_NOT_FOUND if illegal,
                                                                  // NOT_FOUND if not registered
    retention_t   retention             (vertex_handle_t) const noexcept;
    result_t<std::size_t>   ring_reserved_bytes(vertex_handle_t) const;
    result_t<std::uint64_t> stream_gaps        (vertex_handle_t) const;
    share_hint_t  share_hint            (vertex_handle_t) const noexcept;

    // graph-wide seams — one at a time, named by their graph_hooks_t member (#2239)
    void          set_hook  (graph_hook_t<Fn> graph_hooks_t::*, graph_hook_t<Fn>) noexcept;
    void          clear_hook(graph_hook_t<Fn> graph_hooks_t::*, const void* owner) noexcept;
    graph_hook_t<Fn> hook   (graph_hook_t<Fn> graph_hooks_t::*) const noexcept;

    // composed reads — they build a value, so they return a reference to a fresh block
    result_t<value_ref_t> read_children_folded(vertex_handle_t) const;
    result_t<value_ref_t> read_subtree_folded(vertex_handle_t, ...) const;

    // field plane (`:`-addressed)
    result_t<value_ref_t> read (vertex_handle_t, const field_path_t&, ...) const;
    result_t<void>   write(vertex_handle_t, const field_path_t&, rope_t,
                           std::string_view caller = {});
    result_t<value_ref_t> read (const path_t&) const;               // field tail → :schema, …
    result_t<void>        write(const path_t&, rope_t);             // → :subscribers[], :settings.*
    result_t<value_ref_t> await(const path_t&, std::uint64_t now, std::uint64_t deadline);

    // subscriptions
    result_t<subscriber_entry_t> subscribe(const path_t& src, const path_t& target,
                                           delivery_policy_t policy = {});
    result_t<subscription_t> subscribe(const path_t& src, subscriber_fn_t fn, void* ctx,
                                       delivery_policy_t policy = {});
    template <typename F>
    result_t<subscription_t> subscribe(const path_t& src, F& callback);   // lvalue only
    result_t<void>           unsubscribe(const subscription_t&);
    result_t<void>           unsubscribe(const subscription_t&, subscriber_release_fn_t);
    reclaim_refusals_t       reclaim_refusals() const noexcept;
};
```

There is no `std::function` anywhere on the graph's seams (RFC-0028 D10): every hook — the
subscription edge, the six `handlers_t` seams, the child-type catalog — is a `{fn, ctx}` pair,
and a caller keeps the `ctx` alive. A seam that is handed `const value_t&` (a callback edge,
`on_write`, `on_admit`) borrows it for the call; to keep it, take `value_ref_t::keep(value)`,
which shares a published block and copies the links out of a relay's stack storage. There is
no `result_t<void>` callback form. The per-edge sink is a `{fn, ctx}` pair so the per-publish edge snapshot under the fan-out lock
is a trivial copy rather than a `std::function` clone that heap-allocates once captures
exceed the small-buffer size
([ADR-0047 — build-time closed module sets, compile-time seams](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0047-build-time-closed-module-sets-compile-time-seams.md)).
The templated overload binds `callback` **by address**, so it takes an lvalue only — a
temporary lambda does not compile.

Every admitted edge, an owner's local one included, carries a generation beside its slot
([#3429](https://github.com/avatarsd-llc/libtracer/issues/3429)): the target form answers
the entry, and `subscription_t::entry()` reads it off a handle. A handle names that entry alone,
so once it is unsubscribed a later subscribe may reuse the slot, and a second or stale
`unsubscribe`, `set_suspended` or `is_suspended` through the old handle answers `NOT_FOUND`
and leaves the new edge installed. A `:subscribers[N]` clear or replace that carries the
generation lands only on that entry.

One target has one entry: a second subscribe to the same target answers the live entry when its
policy is the same, and replaces it in its slot under a new generation when it is not. An edge to
a vertex on this node stands until it is cleared. An edge through a mount ends when that mount's
link goes down, unless its policy sets `permanent`
([05 §Entry lifetime](../reference/05-protocol-tlvs.md#entry-lifetime)).

```{admonition} `ctx` lives until the reclamation policy's grace point — and the library tells you when
:class: important
`unsubscribe` **deactivates** the slot (`cpp/core/include/libtracer/core/graph.hpp:graph_t::unsubscribe(const subscription_t& sub)`); a
delivery already in flight snapshotted the edge and completes, and the `{fn, ctx}` pair is
the one leg of that snapshot the library owns no copy of. So "when may I free `ctx`?" is answered by this build's **reclamation policy**
([ADR-0080](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0080-reclamation-policy-is-a-build-time-closed-per-target-seam.md),
[reference/17](../reference/17-reclamation-policy.md)), not by a rule you have to keep in
your head — and never by asking you to track in-flight state.

Under the default `reclaim_qsbr`, pass a release hook and be told:

    void on_dead(void* ctx) { delete static_cast<my_sink_t*>(ctx); }
    (void)g.unsubscribe(sub, &on_dead);

The hook runs exactly once, outside every graph lock: **inline, before `unsubscribe`
returns** when no dispatch is live on any thread (the ordinary case), or, when one is, on
whichever dispatching thread completes the grace period, after every snapshot naming the
pair is gone. On a single-threaded node that is before the enclosing `write()` returns. The
hook must therefore be short, thread-safe, non-blocking and `noexcept`. The
one-argument overload retires the edge identically and simply carries no signal — which is
sufficient whenever you unsubscribe from outside a callback, since that call is already
quiescent on return (`cpp/core/include/libtracer/core/graph.hpp:@param ctx Caller-owned` states the bound on `ctx`).
```

```{admonition} No strings on the hot path
:class: important
The hot path is **handle-typed** (the spec's rule,
[reference/03](../reference/03-addressing.md) §static path handles).
A `path_t` encodes the canonical PATH bytes **once** — the `path_t(std::string_view)`
constructor for a known-good literal
([ADR-0054 — path_t parse-once constructor](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0054-path-t-parse-once-constructor.md)),
or the fallible `path_t::parse` for a runtime string; `register_vertex` / `find` resolve a
**`vertex_handle_t`** once; then `write(v, value)` and `write(v, fieldpath, value)` reuse
those handles — **no string crafting, no parse, no map lookup per call**. The
string/`path_t` overloads are init-time conveniences.
```

```{admonition} Injected memory — no allocator baked in
:class: note
`graph_t`'s constructor takes three memory seams, all defaulted to the standard heap (a
host that passes nothing gets zero-churn, byte-identical behavior):

- a `std::pmr::memory_resource*` for the per-write **control objects** — the LKV control
  block and the `rope_t` wrapper
  ([ADR-0039 — pmr memory model, host-aligned allocation](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0039-pmr-memory-model-host-aligned-allocation.md));
- a `mem::mem_backend_t* value_backend` for the durable **value bytes** the write path
  copies into the LKV when a borrowed-delivery transport forces the copy
  ([ADR-0060 — LKV copy store, injected value backend](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0060-lkv-copy-store-injected-value-backend.md)); and
- a `mem::block_source_t* ctl` — the **nothrow** source for allocations a peer can
  provoke, which report exhaustion by value instead of throwing
  ([ADR-0065 — failable allocation gets its own seam, block_source](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0065-failable-allocation-gets-its-own-seam-block-source.md)).
  Read it back with `control_source()`.

The parameters are **appended** in that order, so an existing `graph_t{&mr}` keeps
compiling and picks up the defaults.

A bounded target points all three — and the transport-receive backend — at one static slab;
pool exhaustion surfaces as `BACKPRESSURE`, never a silent heap fallback. See
[reference/09](../reference/09-memory-substrate.md) §the injection points.
```

```cpp
// idiomatic: encode the path once (parse-once ctor), reuse the handle
path_t p("/x:settings.app.setpoint");                    // once — no *-deref
auto v = *g.find(p.key());                               // once — find → optional<vertex_handle_t>
for (...) g.write(v, p.field(), setpoint_tlv);           // hot loop — zero strings
```

## What a read hands back

`read` and `await` return `result_t<value_ref_t>`, not `result_t<rope_t>`
(`cpp/core/include/libtracer/core/graph.hpp:graph_t::read(vertex_handle_t v, std::string_view`,
`cpp/core/include/libtracer/core/graph.hpp:graph_t::await(vertex_handle_t v,` by handle,
`cpp/core/include/libtracer/core/graph.hpp:graph_t::read(const path_t& path)`,
`cpp/core/include/libtracer/core/graph.hpp:graph_t::await(const path_t& path,` by path;
`value_ref_t` at `cpp/core/include/libtracer/core/value.hpp:value_ref_t`). A `value_ref_t` is an
**owning reference** to the value the vertex published: the LKV slot holds one intrusive `value_t*`
— a refcount, the link count and the link chain in a single block drawn from the vertex's
`block_source_t` — so handing that reference back costs one refcount increment instead of
one `segment_ptr_t` clone per link.

The rule, and the reason the API is not uniform:

> **A read of a published value returns a reference to it; a read that composes a new
> value returns the value.**

`read_children_folded` and `read_subtree_folded` compose a
tree no vertex ever published, so there is no object to reference and they still return
`result_t<rope_t>`. The field-read overload likewise serves a control TLV as a `rope_t`.
The rejected alternative was a uniform `rope_t` return: it makes every read of a shared
vertex pay a contended refcount read-modify-write per link, on a cache line every reader
of that vertex shares, so its cost grows with links **and** with readers.

Spelling a read of a single-link value:

```cpp
auto got = g.read(v);                       // result_t<value_ref_t>
if (!got) return got.error();
std::span<const std::byte> b = (*got)->only().bytes();   // (*got) → const rope_t&
```

`operator*` yields the `rope_t`, `operator->` reaches its members; `only()` is the
single-link accessor (zero copy) and `materialize()` the general one. `(*got)->only()`
is the correct spelling — one dereference for the `result_t`, one for the reference.

```{admonition} A held reference pins the value
:class: warning
Holding a `value_ref_t` keeps the value alive, exactly as the reader's own copy did. Under
an **injected `block_source_t`** that is a real obligation rather than a
formality: the value's block was drawn from the graph's source, so an outstanding reference
pins that allocation and defers its reclamation
([ADR-0069 — LKV slot is a compile-time policy, hazard reclamation](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0069-lkv-slot-is-a-compile-time-policy-hazard-reclamation.md)).
A reader that parks a `value_ref_t` in long-lived state holds a bounded pool's block for
that long.
```

A published `value_t` is one block holding a refcount and the written rope's **links**, not the bytes they point into: it is neither a `rope_t` nor a segment. The value is the storage form and a rope stays the write and egress form; a sink that needs a rope clones the links with `value_t::rope`.

## Assign and propagate

`write` is not irreducible. It is `assign` — the **state** transition — followed by
delivery — the **edge** transition
([RFC-0008 — vertex operations, assign and propagate](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0008-vertex-operations-assign-propagate.md) §D).
Splitting them is what makes "update many fields, notify once" expressible without a
notion of a batch:

| Call | State | Edges |
| --- | --- | --- |
| `assign(v, value)` | swaps the LKV, appends to the stream ring, wakes `await`, marks `v` for the next covering sweep | none |
| `propagate(v)` | none | delivers `v`'s current value, plus the qualifying descendants of `v`'s subtree |
| `write(v, value)` | as `assign` | delivers immediately |

`assign` is WRITE-gated like `write` and is **never** gated by `delivery_mode`. A branch
`POINT` decomposes and assigns each descendant, notifying nothing. `propagate` takes no
value — it reads the last-known-value — and always delivers the vertex named, because that
vertex is the explicit target; the mode gates only what an **ancestor's** sweep sweeps up.
Its cost is O((pending + unconditional) in subtree).

**Both verbs require RETENTION** ([RFC-0008](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0008-vertex-operations-assign-propagate.md)
Amendment 2). A `HANDLER` vertex retains nothing — it hands the value to `on_write` and stores
no LKV — so the pair had nothing to carry between the two calls and the sweep delivered silence.
`assign(v, …)` and `propagate(v)` therefore answer `SCHEMA_NOT_FOUND` when `v`'s role retains
nothing (the contract-mismatch status, not `BACKPRESSURE`); use `write`, which dispatches the
seam and delivers in one step. Only the sweep **root** is judged. The same amendment makes
`await` serve its woken value through the **same role dispatch** `read` uses, so a handler
vertex answers an `await` with its `on_read`-composed value instead of `NOT_FOUND`.

`vertex_policy_t::delivery_mode` sets that per-vertex policy, declared at `register_vertex` or
through `set_policy`. It is a wiring-time host declaration, stated alongside retention, the
share hint, the ring source and the app field table — an owner declaration with no wire
surface.

| `delivery_mode_t` | An ancestor's sweep includes this vertex |
| --- | --- |
| `IF_NEWER` (default) | only if it was assigned since the last covering sweep — the structural coalescing flush |
| `UNCONDITIONAL` | always, at the sweep's rate — a sweep-driven keepalive |
| `EXPLICIT` | never; deliverable only by a direct `propagate` on the vertex itself |

The mode is a **structural** filter, not a value filter: nothing here compares bytes, and
a vertex never parses its own bytes. Numeric filtering (a deadband) is an application
filter vertex, never a field here. The protocol half of this model — what a peer sees, and
how coalescing composes across a link — is
[reference/02](../reference/02-graph-model.md).

## Write and fan-out

```{mermaid}
sequenceDiagram
    accTitle: One write fanning out to two subscribers
    accDescr: A publisher writes a rope to /sensor/temp. The graph stores it as the vertex value atomically, with no per-vertex mutex, and snapshots the subscribers under a brief lock. A callback subscriber gets a refcounted clone. A target-vertex subscriber gets the value stored and notified at its target, with no re-dispatch from there. Await waiters are woken, and the write returns OK.
    participant P as publisher
    participant G as graph
    participant V as /sensor/temp
    participant S1 as subscriber (callback)
    participant S2 as subscriber (target vertex)
    P->>G: write(/sensor/temp, rope_t)
    G->>V: atomic LKV store (no per-vertex mutex)
    G->>V: snapshot subscribers (brief lock)
    G-->>S1: fn(ctx, clone)  %% refcount bump
    G-->>S2: store + notify at the target  %% no re-dispatch from there
    Note over V: await waiters woken via condvar
    G-->>P: OK
```

The subscriber snapshot is taken under the per-vertex mutex and the sinks are called
outside it, so a callback may re-enter the graph. Because a delivery landing on a target
does not re-fan from that target, re-entry cannot build a dispatch cycle.

A remote subscriber's delivery does not go on the wire from here: the fan-out hands
`{link, return_route, reverse_route, caller}` and the value to the graph's injected
remote-delivery sink, which is a `tr::net` concern. See
[fwd-router](fwd-router.md) and [transport](transport.md).

### The zero-block local write

A node whose writes only feed in-process callbacks can write without a heap or a pool on the
hot path. Three choices together make a write draw no block from any source:

1. Declare the vertex `retention_t::NONE`. Its write takes the relay arm: it keeps no value
   and no ring, and it delivers from a `value_storage_t` on the writer's stack.
2. Borrow the caller's buffer once with `view::borrow_const` (or `view::borrow`), over a
   `mem::borrowed_backend_t` built on the source the graph draws its values from (its
   `value_source()`). That one call draws the segment's control block; a null segment is the
   source refusing it, and the caller answers BACKPRESSURE. Keep the segment for as long as the
   buffer lives, and declare the backend before the graph: a value still referenced when the
   graph is destroyed returns its control block through the backend.
3. Write `view_t::over(seg)` by handle on each call: `g.write(handle, view_t::over(seg))`.
   Building the view bumps the segment's reference count and draws nothing.

```cpp
tr::mem::borrowed_backend_t borrowed(src, tr::mem::mem_space_t::HOST);  // before the graph
tr::graph::graph_t g(src);
const auto v = g.register_vertex(path, role_t::STORED_VALUE, {},
                                 {.retention = retention_t::NONE});
const auto seg = tr::view::borrow_const(buffer, borrowed);  // one control block, once
if (!seg) return tr::graph::status_t::BACKPRESSURE;         // the source refused it
for (;;) {
    fill(buffer);                                            // the caller's own bytes
    (void)g.write(v, tr::view::view_t::over(seg));           // no draw
}
```

The callbacks, on the vertex itself and on its ancestors, see the caller's bytes in place. The
stack wrapper holds a value of up to eight links, and one borrowed view is a single link; a
longer rope costs one block per write. An admission filter is shown the value the same way,
and a filter that substitutes a value pays for what it builds. `zero_block_write_test` writes
a thousand times through this pattern and counts zero draws after setup.

The pattern ends where something retains the value. A **retaining target** subscriber (a
target vertex that keeps `LAST` or `N`) costs one value block per write, because it keeps a
value the relay did not store. That block's link references the caller's segment, so the
target holds the caller's bytes by reference, not a copy. While such a target holds the value,
refilling the buffer changes what the target answers to a read. That is the borrow contract of
[views](views.md) and [segment](segment.md): the bytes outlive every view over them. If the
vertex has a retaining target, give each write its own bytes (`view::over_bytes` copies), or
keep the buffer unchanged until the target has moved on.

## Status codes

`status_t` (`cpp/core/include/libtracer/core/status.hpp:status_t`) is the error side of every
`result_t`. When the operation arrived over the wire, the FWD resolver maps it to the
registered `tr::` error code the reply write's `ERROR` payload carries (`error_code(status_t)`,
`cpp/core/src/fwd_reply.cpp:error_code` — a private TU under `src/`, not part of the
public API).

The table below is a **total** map, and the compiler keeps it that way: `error_code` is a
`switch` with no `default:` label and no fall-through tail, compiled under `-Werror=switch`,
so a `status_t` gained without a row here is a red build rather than a status that goes out
under some other member's wire code. It reads as a formality only until you notice that the
two enums are deliberately separate registries — `status_t` is L4 vocabulary, `err_t` is the
wire's — which is what makes the mapping hand-written and therefore losable.

| `status_t` | Wire error | What produces it |
| --- | --- | --- |
| `NOT_FOUND` | `PATH_NOT_FOUND` | the path resolves to no live vertex (never registered, or retired), or the vertex holds no last-known-value yet |
| `PERMISSION_DENIED` | `ACCESS_DENIED` | a subject resolver is installed and the target's effective ACL grants the operation's right to no matching, non-expired ACE |
| `INVALID_PATH` | `PATH_INVALID` | `path_t::parse` on a malformed path or a non-UTF-8 `NAME` segment |
| `TYPE_MISMATCH` | `SCHEMA_TYPE_MISMATCH` | a payload whose type the vertex or field cannot take; also `set_identity` with a kind outside the registry or a key length contradicting the kind |
| `BACKPRESSURE` | `FLOW_BACKPRESSURE` | an allocation a peer can provoke could not be served from the injected nothrow control seam, or a per-subscriber queue cap is exceeded |
| `TIMEOUT` | `FLOW_TIMEOUT` | an `await` deadline expired |
| `SCHEMA_NOT_FOUND` | `SCHEMA_NOT_FOUND` | a field read or write on a vertex that exposes no such field — an undeclared app field, `:identity` on a node with no key installed, a `:children[]` `SPEC` whose `type` is unregistered |
| `PATH_IN_USE` | `PATH_IN_USE` | `try_register_vertex` collided with a live vertex at that address |
| `TRANSPORT_DOWN` | `TRANSPORT_DOWN` | a transport-construction failure: a dial refused, a TLS/WebTransport handshake rejected, a listener that could not bind, a CAN interface the kernel would not open |

`BACKPRESSURE` is the allocation-failure and flow-control answer. It is not a
dispatch-depth signal: no depth cap exists.

`TRANSPORT_DOWN` is the only member of this table whose point is the **disposition**, not
the name. Its wire code is TRANSIENT in the registry — *retry may succeed* — while every
other row here is PERMANENT or (for `BACKPRESSURE` / `TIMEOUT`) transient for a reason the
caller can already see.

## Setup-time seams

Five installers configure a graph before frames flow. Each is set once at wiring time,
from one thread. That is the **doctrine**, and it is stated by the API rather
than requested in a comment: the callback seams are `{fn, ctx}` slots of one
`graph_hooks_t` aggregate (RFC-0028 D9) — handed to the constructor, or installed later one
seam at a time with `set_hook` (#2239): a router wired after its graph installs its four and
touches no other, and its destructor clears them with `clear_hook` if they are still its own —
never a `std::function`.

The shape is the enforcement. A `std::function` cannot be handed to a racing reader at
all — assigning one *destroys the old target*, freeing its captures while a reader may be
inside the call — whereas a bare function pointer is one word, so the pair publishes
through a [`sink_slot_t`](fwd-router.md) exactly as the router's five sinks do. A fan-out,
an ACL gate or a subscribe that races an install therefore sees the whole new pair, the
whole old one, or *no sink for that one operation*; it never sees a new `fn` beside a stale
`ctx`, and never a freed capture. The read costs what the null check it replaces cost: one
relaxed load when nothing is installed.

The two remaining seams are not callbacks and the slot does not reach them, so they take a
lock instead — which is free, because both are control-plane cold. The child-type catalog
is a `std::map` whose lookup runs from a **peer's bytes**; the identity record is a buffer
whose read is served **above the READ gate**, to a peer that has authenticated nothing
(RFC-0011 §C), and which install and clear both free. Neither lock touches a read, write or
dispatch path.

The `ctx` pointer is the caller's, and must outlive every operation that can still reach
the seam: clearing a sink does not stop a dispatch already in flight.

| Seam | Effect | Default |
| --- | --- | --- |
| `set_creation_hook(parent, hook)` | opts `parent` into creating a missing child when a data write (local, remote, or a branch write's landing site) names it ([RFC-0030](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §7.2): after the parent's `CREATE` gate, the hook registers the child as the app decides, or refuses (`NOT_FOUND`). Exists in every build; with `config_t::kCreationHooks` off it answers `SCHEMA_NOT_FOUND` | **off — `kCreationHooks = false` on every profile: no hook slot, and every miss is `NOT_FOUND`** |
| `register_child_type(type, factory)` | populates the in-band creation catalog: which `type` selector a `:children[]` `SPEC` write may instantiate. Generic, and still live — but **not** the door to a connection any more: the net plane's `client` / `listener` types were unregistered at RFC-0014 S7, which left `/net/<module>/conn` the only connection-creation surface | only the built-in `stored_value`; an unregistered `type` answers `SCHEMA_NOT_FOUND` |
| `set_identity(kind, key)` / `clear_identity()` | installs the node-scoped record `read <vertex>:identity` serves, byte-identical from every vertex | absent — `:identity` answers `SCHEMA_NOT_FOUND` |
| `graph_hooks_t::remote_delivery` | where the producer fan-out hands each **remote** subscriber's delivery (the router installs it) | **null — remote subscriber slots are stored but never deliver** |
| `graph_hooks_t::subject_lookup` | maps a caller context to a subject token, written into the gate's buffer, and supplies the application's `now` for ACE expiry ([RFC-0037](../spec/rfcs/0037-ace-expiry-takes-the-applications-now.md)), enabling ACL evaluation | **none — enforcement is entirely off; every operation is allowed** |
| `subscribe_wire(v, source, route, link, reverse, caller)` | a `:subscribers[]` append with its return address given apart: a record with no `PATH` binds to `route` over `link`, and a `PATH` is a place on this node (RFC-0021 Amendment 2). One parse, the READ gate, the append, the durability latch the subscriber requested. `caller` is WHO subscribed (empty ⇒ the same as `link`) | — (for an embedder with its own terminus; the FWD resolver writes the field) |

The two defaults in bold are load-bearing and are the two failure modes a node wired by
hand hits first. A graph with no remote-delivery sink accepts remote subscribes and
records them; nothing ever leaves. A graph with no subject resolver is fully open,
whatever `:acl` bytes its vertices carry.

`set_identity` involves no cryptography. The record is a **claim**: the seam stores and
serves the bytes the owner supplies and verifies nothing. Proving a node holds the key is
authentication and lives elsewhere; a claim is nevertheless what a trust-on-first-use peer
pins and what a topology walk deduplicates by. `:identity` resolves **above** the READ
gate, so an unauthenticated peer can fetch it — a narrow, named exemption for that one
field
([RFC-0011 — node identity facet](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0011-node-identity-facet.md)).

A subscriber's `const value_t&` is valid for the call only, and it may be an on-stack `value_storage_t` that a branch write built over a slice it never stored.

## Delivery drops

A delivery can be lost after the write succeeded. `delivery_drops()` returns the only
record of it:

```cpp
struct delivery_drops_t {
    std::uint64_t no_target;          // no live vertex: an edge's target PATH, or a net-plane route
    std::uint64_t denied;             // a WRITE was refused by the target's :acl — on any plane
    std::uint64_t out_of_memory;      // a nothrow delivery clone / edge-view copy could not allocate
    std::uint64_t fan_out_truncated;  // a wide fan-out's snapshot could not be widened past the
                                      // inline prefix — the capacity degrade, kept apart from OOM
};
```

The unit is a **delivery, not an event**: an `assign` whose pending mark cannot be allocated
sheds every subscriber of the vertex, and a truncated snapshot sheds every edge past the inline
prefix, so each counts once per shed delivery (`1` never stands in for `N`).

`denied` counts a refusal on **every plane the value-write path is entered from** — an API
`write`, a `FWD{WRITE}` terminus, and a subscription edge's fan-in gate
— because it is counted at the graph's own WRITE gate rather than once per deliverer (#1068).
It is therefore *refusals*, not *refusals nobody was told about*: an API caller both receives
`PERMISSION_DENIED` and counts here. A number that depended on which door a refusal came
through could not be summed. `assign`, a control-plane field write and a denied READ are each
a different right or a different path, and are deliberately not folded in.

No deliverer outside the graph adds to these counters: a remote delivery is a `FWD{WRITE}` that
meets the graph's own WRITE gate, and the router counts its own losses in `router_stats_t`.

Counted, never enforced: nothing in the library reads them, so a deployment chooses
whether to alarm. They are relaxed monotonic and incremented only **on** a drop, so the
delivering path pays nothing when nothing is dropped. The loads are individually
relaxed rather than one atomic snapshot — making them coherent would put a lock on the
delivery path to serve a diagnostic, and the useful reading of a monotonic counter is "is
this growing", not an instant.

A subscriber whose target was retired, or whose caller lost the WRITE right, silently
stops receiving. There is no other instrument for that.

## Declaring owner fields

Application properties live under `:settings.app.` and are **declared by the owner**, never
invented by a peer. Declaration is a local host call with no wire operation behind it: the
field catalog is device state
([RFC-0010 — owner app fields and schema](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0010-owner-app-fields-and-schema.md) §A.1).
Every undeclared name answers `SCHEMA_NOT_FOUND`.

```cpp
enum class app_access_t { RO, RW, WO };   // constrains REMOTE callers only

struct app_field_t {                      // owning install: views, copied at declaration
    std::string_view           name;       // key below settings.app. ("kp", "wifi.ssid")
    app_access_t               access;
    retention_t                retention;
    std::span<const std::byte> descriptor; // §B.1 record served verbatim inside :schema
    std::span<const std::byte> value;      // optional initial value
};

// declared through vertex_policy_t::app_fields (an app_fields_decl_t), at registration or
// through set_policy — one member, two spellings:
g.set_policy(v, {.app_fields = {app_field_t{...}, ...}});        // owning (copied)
g.set_policy(v, {.app_fields = kFlashTable});                    // borrowed, zero-copy
```

| | owning (a braced list, span or `std::vector` of `app_field_t`) | borrowed (`borrowed_fields_t`) |
| --- | --- | --- |
| Name and descriptor bytes | copied into one block of the declaration, then into the graph | **viewed**, never copied |
| Initial value | may carry one | declaration only; write values afterwards |
| Caller obligation | the viewed bytes outlive the declaration's construction | the table array **and** the bytes it points at outlive the vertex |

`borrowed_fields_t` converts implicitly from the array spellings a `constexpr` table in
flash takes, and **not** from a `std::vector` — so a caller whose storage cannot satisfy
the lifetime rule fails to compile rather than dangling. A runtime-sized table opts out
explicitly via `borrowed_fields_t::unchecked`. For an MCU owner whose table is `constexpr`
in `.rodata`, the borrowed form costs zero declaration RAM
([ADR-0058 — vertex_ext storage classes, borrowed declarations and group split](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0058-vertex-ext-storage-classes-borrowed-declarations-and-group-split.md)).

`access` constrains remote callers only — the owner always reads and writes its own
declared fields. `WO` gives a secret no read surface, so it never mirrors back.

The runtime validates **addressing** only: declared or undeclared, and writability. Range
and dtype checking is the owner's, in `handlers_t::on_app_field_write`, which fires after a
declared field write has stored its bytes, with the field's key and the written TLV. That
seam runs **outside** the vertex lock, so it may re-enter the graph — apply the config,
restructure children, then announce the change with an ordinary data write. An app-field
write never wakes `await` and never propagates; a change consumers should notice is
followed by the owner's own announce write.

## Switching subscriptions: the subscription selector

`libtracer/core/subscription_selector.hpp` is a header-only adapter beside the graph (#2024): a
build that does not include it carries none of it. A `subscription_selector_t<kRefs, kOptions>`
is one vertex whose owner lists existing subscriptions under named options and makes one option
active. A switch suspends what only the old option lists and then resumes what only the new
one lists, through `graph_t::set_suspended`: no unsubscribe, no frame, nothing drawn, and no
double delivery among the refs it lists. The selector owns those refs' suspend bit and does not
watch it, so a peer's (re)subscribe delivers until the owner lists it and switches. A resume
refused for want of memory fails the switch with `BACKPRESSURE` and leaves it partly applied:
the new option is active, `settled()` is false, and selecting it again retries. Two operations
that meet on one instance never wait: the later one answers `BACKPRESSURE` and changes nothing.

The instance's two app fields are its wire surface ([RFC-0034](../spec/rfcs/0034-subscription-selector-fields.md)):
a write of `NAME <option>` to `:settings.app.active` selects (an empty `STATUS` selects none),
and `:settings.app.options` reads back each option's refs as `<producer>:subscribers[N]` with
a `live` / `suspended` / `inert` state. A ref whose subscription is gone stays listed as
`inert`, and switches skip it, until the owner calls `remove` or lists the same address again.

The instance costs a vertex handle and a 16-bit slot per ref and a borrowed name per option,
nothing outside the object: 248 B at the default `<8, 4>` on LP64 (136 B on ILP32), 1,584 B at
`<64, 16>` (936 B). An `options` read renders up to `kRefs × kOptions` ref records with keys of
up to 1 KiB each, staged at about twice that on the graph's table source.

```cpp
tr::graph::subscription_selector_t<> sel(g);  // 8 refs, 4 options: 248 B, no draw
(void)sel.attach(path_t("/route"));
(void)g.subscribe(path_t("/in"), path_t("/out/a"));     // the owner creates each one:
(void)g.subscribe(path_t("/in"), path_t("/out/b"));     // slots 0 and 1 of a fresh /in
auto to_a = g.subscription_at(in, 0);                   // a handle by `/in:subscribers[0]`
auto to_b = g.subscription_at(in, 1);
(void)g.set_suspended(to_b, true);                      // suspended unless active
(void)sel.add("a", to_a);                               // names are borrowed: literals here
(void)sel.add("b", to_b);
(void)sel.select("b");                                  // or write `active` remotely
```

The selector never creates or deletes a subscription and persists nothing: the owner stores the
options and the active one and replays both at boot. A creation hook creates instances through
the creator door by calling `attach(child_key)`.

## Pitfalls

| Rule | The failure mode |
| --- | --- |
| `subscribe(src, F& callback)` binds by address | passing a temporary lambda does not compile — which is the intent; a caller that "fixes" it by storing the lambda in a shorter-lived scope than the graph reintroduces the dangle the signature was shaped to prevent |
| `ctx` is freed at the policy's grace point, not "whenever" | freeing `ctx` on `unsubscribe`'s return is correct **when no dispatch was live on any thread** — and too early when one was, because a live fan-out may still be walking a snapshot that names the pair. Pass a `subscriber_release_fn_t` and let the library say which case you are in; it is the only party that can ([reference/17](../reference/17-reclamation-policy.md)) |
| The release hook may run on another thread | the default `reclaim_qsbr` grace point spans every dispatching thread, so the hook runs on whichever participant completes it — not necessarily the `unsubscribe()` caller. A hook that touches thread-affine state, blocks or throws is a bug. A context that must be released on its own thread is posted there by its hook. `reclaim_strict_t` is not the answer: it is only for bare metal with no preemption and no second core, and it does not detect a violation |
| A deferred unsubscribe needs a table slot | `reclaim_qsbr` holds at most `kDeferredReleaseSlots` (default 16) retired pairs, in one table shared by every thread. Past that a pair is dropped and its hook never runs — a leak, chosen over a use-after-free. That `unsubscribe` answers `BACKPRESSURE` (the edge is gone all the same), and `reclaim_refusals().release_refused` is how an undersized bound shows up before it matters |
| A retaining target holds a borrowed write by reference | a vertex written through one reused `borrow_const` segment, with a target subscriber that keeps `LAST` or `N`, answers reads with whatever the caller's buffer holds now, not what was written: the target adopted the segment, it did not copy the bytes. Copy per write (`view::over_bytes`) when a retaining target is wired, or keep the buffer unchanged while the target holds it ([the zero-block local write](#the-zero-block-local-write)) |
| `read` returns a reference | keeping a `value_ref_t` in long-lived state pins that allocation; under an injected pool, a handful of parked references is a pool that never drains |
| `only()` is the single-link accessor | calling it on a multi-link rope is not the general path; `materialize()` is. A value that arrived as a subview of a frame, or that was written as a rope, has more than one link |
| `retire` parks a value seam; only `collect()` frees it | the seam is read lock-free, so `retire` cannot free it — it parks it on the graph. A vertex bears a seam iff a handler was installed (presence, not role: `STORED_VALUE` + `on_children` parks, `HANDLER` + empty `handlers_t` does not). Nothing frees the park until the embedder calls `collect()` at a point it knows no reader holds a seam. Connection teardown retires the `/net/<module>/<name>` identity vertex, which is seam-bearing only over a **bus** link (`link->bus() != nullptr`: CAN, or a tcp/ws server wired `peer_named = true`) — so a bus node whose connections come and go fills the park until it collects, while a point-to-point deployment parks no seam; `parked_seam_count()` is how that shows up before it matters. The park is bounded at compile time by `kParkEntries` slots: past it a retirement that would park a seam, a reservation and a connection create answer `BACKPRESSURE` (counted in `reclaim_refusals()`), nothing is evicted, and `collect()` makes room. A retire needs one slot per value seam in the subtree, and the transport plane reserves only its own: retire the application's vertices beneath a connection first, or raise the count. The park's block (`park_capacity()`) is given back by peak use, not by emptiness: the `collect()` that drains a burst keeps the block, and the next one, finding at most a quarter of it used, moves the park into a smaller block or returns it ([#576](https://github.com/avatarsd-llc/libtracer/issues/576)). Every connection teardown, point-to-point included, also parks its removed link, shut down, until `collect()` destroys it (`park_reserved`, into the entry `reserve_park` took when the connection was created, so a teardown is never refused its park), so any node whose connections come and go needs a `collect()` point. A call frees a parked entry only once every router frame open when it was parked has left (the router brackets every frame and origination with the QSBR domain's read side), so a removed link is never freed while a frame is inside it |
| No subject resolver means no enforcement | writing `:acl` bytes on vertices and never installing a resolver yields a node that looks protected and is fully open |
| No remote-delivery sink means no remote delivery | remote subscribes are accepted and stored; the `delivery_drops()` counters stay at zero because nothing was dropped — nothing was attempted |
| A `:subscribers[]` read takes the producer's stripe mutex | the copy costs one refcount per populated slot, and on every vertex of the same stripe a subscribe, unsubscribe, clear, suspend or `:subscribers` read waits for it, and so does a write that appends to a history ring or wakes an `await`. A write that only replaces the last value and fans out does not. To watch one edge, use `graph_hooks_t::subscription_observer`, which reports each entry as it is added or cleared, or read `:subscribers[N]` with the entry's generation, which answers `NOT_FOUND` once that entry is gone. The listing is compacted today, so entry *i* is not slot *i*; it becomes positional with [#2092](https://github.com/avatarsd-llc/libtracer/issues/2092) ([RFC-0035 §5.2](../spec/rfcs/0035-subscribers-slot-surface-suspend-and-manage.md#52-subscribers-keeps-slot-positions)) ([#3552](https://github.com/avatarsd-llc/libtracer/issues/3552)) |
| `:acl`, `:subscribers`, `:children` and `:schema` are addressed whole | `:<field>.<anything>`, and `:<field>[N]` on a non-array field, name nothing and answer `ERROR{tr::schema::not_found}`. One shared `field_selector` / `whole_field` classification enforces it; without it a trailing step would fall through to the branch's action (`:children[].bogus` would create a child) and report success. |
| `collect()` is not reclamation | it neither waits for nor detects readers: it frees parked seams at a moment the embedder names, on the caller's thread, after releasing the map lock, so a seam destructor may re-enter the graph. Router frames never need a quiet point (a parked entry waits for them); call it where no in-process reader on another application thread holds a seam. It is not the pattern for the subscriber edge array a `fan_out` reader holds across dispatch. |
| Teardown is only a backstop for parked seams | the park destructs last, after the map lock and the root, so a seam whose destructor re-enters the graph would re-enter a half-destroyed object. Call `collect()` before destroying the graph for any such seam. |

## Consequences

- **Two irreducible operations, not one.** `assign` and `propagate` compose into `write`;
  splitting them expresses "update many, notify once" without a batch API, and keeps the
  coalescing policy on the vertex rather than on the edge.
- **No per-vertex mutex on the value path.** The LKV is an atomic pointer swap; the mutex
  guards the subscriber list, history and `await` accounting. Race-freedom under TSan is
  evidence about data races, not about blocking — the slot's serializing instructions are
  real and measured in [design/concurrency](../design/concurrency/README.md).
- **Zero-copy fan-out.** N subscribers get N refcount clones of one `rope_t`, not N copies.
- **No dispatch limits.** Delivery terminating at the target removes the cycle, so no depth
  counter, no hop budget, and no synthetic constant to tune per deployment.
- **The value is the bytes.** A vertex stores a `rope_t`, so what it holds is exactly what
  goes on the wire.

## API reference

```{doxygenstruct} tr::graph::vertex_policy_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::graph_hooks_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::graph_hook_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::peer_names_seam_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::graph_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::path_object_t
:project: libtracer
:members:
```

```{doxygenvariable} tr::graph::kPathChainCapacity
:project: libtracer
```

```{doxygenclass} tr::graph::vertex_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::acl_merge_t
:project: libtracer
:members:
```

```{doxygenenum} tr::graph::emission_mode_t
:project: libtracer
```

```{doxygenstruct} tr::graph::edge_block_t
:project: libtracer
:members:
```

The receiver-side STREAM ring (RFC-0025 §4.6.1): one lazily-allocated block per receiving
vertex, holding the queued entries, the `block_source_t` their admissions are charged against,
the §4.4 pressure arm and the gap census. Each entry carries the reservation it was admitted
under — admission, not placement: the payload stays where the publish put it.

```{doxygenstruct} tr::graph::ring_state_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::ring_entry_t
:project: libtracer
:members:
```

```{doxygenenum} tr::graph::role_t
:project: libtracer
```

```{doxygenenum} tr::graph::retention_t
:project: libtracer
```

```{doxygenenum} tr::graph::share_hint_t
:project: libtracer
```

### The node-scoped vertex index

`graph_t` keeps one dense, append-only `vertex_t*` slot per vertex ever allocated, in
allocation order, with the structural root at slot 0. It exists so a bound path's `u32`
index means something: the vertex tree is a Composite of non-moving `unique_ptr`
allocations with no dense index of its own, and an element that named a tree position
would have to be a path again.

It costs **4 bytes per vertex on rv32**, 8 on a host — the pointer and nothing else. The
index is stored **chunked** rather than as one growing array for exactly that reason: a
geometrically-growing array holds up to twice the pointers it needs between doublings, which
measured 15 B per vertex on the 512-vertex heap probe against the 8 B the cost model
charges. Fixed blocks make live bytes track the vertex count instead of the last doubling,
and indexing stays O(1) with elements that never move. It is not a route table — its size
tracks the graph, not the traffic — and it introduces no new lifetime rule, because
registration was already insert-only. A slot is appended per **allocation**, not per
registration, which is what keeps the mapping a bijection: retirement revives a vertex by
filling the same object again, and a per-registration slot would give that object two
indices depending on which side of the revive a mint fell.

`deref_vertex_slot` is the hot side and is the whole of the check — a bounds compare and a
generation compare, both under one shared map hold. It authorizes nothing; the operation
that follows re-evaluates the ACL at the vertex it returns.

The generation compare is `bound_generation_matches`, and it refuses a **saturated**
element outright rather than comparing it. Below the ceiling, "generations only move
forward" is the whole guard — a stale element compares lower and can never come back. At
the ceiling the counter stops, so a saturated element would keep matching its slot through
every subsequent retire and revive, with staleness detection permanently dead for that
slot. "Permanently unbindable" therefore has to be enforced on the side that *honours* an
element, not only on the side that issues one.

`vertex_slot_at` is the same read the other way round — index in, generation out, in O(1) —
and it exists for the FORWARDER's mint: a hop mints for the connection vertex of the link a
reply arrived on, an index it recorded once at registration, so paying a scan of the whole
index per forwarded reply to re-derive an index it already holds would be the wrong shape in
the wrong place. It refuses a saturated slot exactly as the scanning form does.

`allows(vertex, caller, right)` publishes the ACL predicate every data op already runs, for
the one caller that reaches a vertex without performing a data op on it: the bound-path
forwarder, whose element dereferences to a **connection** vertex it will egress through
rather than read or write. Nothing is cached, so a revoked right takes effect on the very
next frame over an already-minted binding.

`vertex_slot` is the mint side. It returns the index **and** the generation together, from
one lock hold, because either alone is not a reference: read as two calls they can straddle
a retire, and the pair would then name the successor tenant's vertex while the caller
believes it bound the one its operation reached. It does not scan: each vertex carries the
index of its own slot (#1486), stamped once before the vertex is linked in, and the call
validates it against the index. That memo shares one word with the vertex's name
length, so it costs no byte; the scan remains only for a vertex no graph slotted, or one past
the memo's 23 bits.

### Registration and subscription

```{doxygenclass} tr::graph::vertex_handle_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::subscription_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::subscriber_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::subscriber_remote_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::pub_edge_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::subscriber_fn_t
:project: libtracer
```

```{doxygentypedef} tr::graph::subscriber_release_fn_t
:project: libtracer
```

```{doxygenstruct} tr::graph::remote_delivery_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::delivery_lane_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::sub_event_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::sub_observer_fn_t
:project: libtracer
```

### The `:stats` census seam (RFC-0010 Amendments 1–2)

```{doxygenstruct} tr::graph::stats_counter_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::stats_block_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::stats_sampler_fn_t
:project: libtracer
```

```{doxygentypedef} tr::graph::subject_lookup_fn_t
:project: libtracer
```

### The door seam (#1944)

A host-API read or write whose target is below a connection vertex goes to the router through
this seam, with the caller's pending handle for the reply.

```{doxygentypedef} tr::graph::door_fn_t
:project: libtracer
```

```{doxygenstruct} tr::graph::door_request_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::pending_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::pending_reply_fn_t
:project: libtracer
```

### The session-admission seam (#1841)

Compiled in only with `config_t::kSessionAdmission` (off by default); without it,
`graph_hooks_t::session_admission` is an empty type, and installing a hook does not compile.

The hook is offered every subscription a peer writes as `ADMIT` before the edge exists, and its
`false` refuses with `BACKPRESSURE`. `session` names the connection in the edge's target path; it
is empty for an edge into a vertex of this node, which no departure ends. Every admitted edge is given back exactly once, in one of two ways:

- `RELEASE`, once per edge, when the edge ends by any route other than its session's departure:
  it failed to land, it was cleared, a `[N]` replace displaced it, a route refusal reclaimed it,
  or its producer retired.
- `END`, when the session departs (`evict_link_edges`). A departure that leaves permanent edges in
  place sends `RELEASE` for each edge it takes instead, and those stay charged.

`END` fires **at least once** per departure and is safe to repeat: a bus peer's arrival also
clears its name, and a child link's down notifier and its removal both depart it. No `END` fires
at node teardown. A `RELEASE` may follow `END` for the same session, so an embedder floors the
session's charge at zero.

```{doxygenstruct} tr::graph::session_event_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::session_admission_fn_t
:project: libtracer
```

An edge stores its link as a pair, not a name (#1941), so the session seam asks the transport
plane for the session's name when an edge ends, through `link_name`:

```{doxygentypedef} tr::graph::link_name_fn_t
:project: libtracer
```

### Handlers and delivery policy

```{doxygenstruct} tr::graph::write_ctx_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::hook_t
:project: libtracer
```

```{doxygenstruct} tr::graph::hook_t< R(A...)>
:project: libtracer
:members:
```

```{doxygenfunction} tr::graph::thunk(F &f) noexcept
:project: libtracer
```

A hook is a STORED callback whose context the caller keeps alive. A callback that is only
called before the function taking it returns takes the non-owning `function_ref_t` instead
([ADR-0083](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0083-one-allocation-seam.md) Decision 9,
[#1776](https://github.com/avatarsd-llc/libtracer/issues/1776)): two words, no allocation, and
it binds to a temporary lambda.

```{doxygenclass} tr::function_ref_t
:project: libtracer
```

```{doxygenclass} tr::function_ref_t< R(Args...)>
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::handlers_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::value_handlers_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::delivery_policy_t
:project: libtracer
:members:
```

```{doxygenenum} tr::graph::delivery_mode_t
:project: libtracer
```

```{doxygenclass} tr::graph::value_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::value_ref_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::value_storage_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::rx_loan_source_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::inline_value_backend_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::graph::inline_value_backend
:project: libtracer
```

### Edges

```{doxygenstruct} tr::graph::edge_view_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::edge_snapshot_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::edge_latch_t
:project: libtracer
:members:
```

### Subscription selector

```{doxygenclass} tr::graph::subscription_selector_t
:project: libtracer
:members:
```

### Owner app fields

```{doxygenenum} tr::graph::app_access_t
:project: libtracer
```

```{doxygenstruct} tr::graph::app_field_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::app_field_static_t
:project: libtracer
```

```{doxygenstruct} tr::graph::app_field_slot_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::app_field_group_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::app_field_table_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::app_fields_decl_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::borrowed_fields_t
:project: libtracer
:members:
```

### Lock striping

```{doxygenstruct} tr::graph::vertex_stripe_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::graph::vertex_stripe_index
:project: libtracer
```

```{doxygenfunction} tr::graph::vertex_stripe_at
:project: libtracer
```

A blocking `await` is a stripe waiter with no `fire`; its deadline is the application's (#2579):

```{doxygenvariable} tr::graph::kNoDeadline
:project: libtracer
```

```{doxygenstruct} tr::graph::await_deadline_t
:project: libtracer
:members:
```

## History

:::{dropdown} How the graph got here
- Until #929 the built-in transport factories spent `NOT_FOUND` on a link that did not come up, so a
  refused connect went out as `tr::path::not_found` and a peer reading the disposition off the code
  stopped retrying a link that would have come back. Nothing before #929 could reach
  `err_t::TRANSPORT_DOWN` from this side: the map was total over a `status_t` that had no member for
  it.
- Since #1049 the setup-time doctrine is stated by the API rather than requested in a comment.
- A HANDLER write whose notify clone failed used to be the widest case of a shed delivery;
  [#1505](https://github.com/avatarsd-llc/libtracer/issues/1505) removed the *clone*, so that shed
  is now impossible rather than merely counted.
- The one deliverer outside the graph that added to the drop counters, the COMPACT terminus, was
  deleted with `count_external_drop` (#1951); a remote delivery is now a `FWD{WRITE}`.
- Since #2672 the slot-index memo shares one word with the vertex's name length.
:::

See: [path](path.md), [views](views.md), [status & errors](status.md),
[security & ACL](security-acl.md), [config](config.md),
[interface-map](interface-map.md).
