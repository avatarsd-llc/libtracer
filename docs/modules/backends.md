# backends — the allocator seam (L0)

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone binding libtracer to a heap, an arena, registers or a DMA ring.

```{admonition} In one paragraph
:class: tip
**`tr::mem::mem_backend_t`** is a small, user-implementable interface: subclass it
to bind libtracer to *any* memory — a heap, a fixed arena, live registers, a DMA
ring. libtracer never allocates *payload bytes* on its own; it asks a backend. (Its own
bookkeeping — a rope's spilled link chain, the CAN splitter's window vector —
allocates from the global heap or from an injected
`std::pmr::memory_resource`; those seams are
[failable allocation and backpressure](../design/allocation-and-backpressure.md).) Three backends are
provided: **`mem_heap`** (owns malloc'd bytes), **`mem_borrowed`** (wraps your
bytes, frees nothing), and **`mem_pool`** (a bounded fixed-slab,
`alloc`-or-`null`).
```

## What it does

The protocol treats application *data* as opaque, and `mem_backend_t` extends that
to the *memory plane*: libtracer is a **transparent byte router**
([ADR-0012 — memory binding is a modular spectrum](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0012-modular-memory-binding-transparent-router.md)).
A backend declares its own per-architecture contract (alignment, cache
hooks, ISR-safety) and owns reclamation; the layers above see only `segment_t`s. The
interface deliberately makes allocation *optional* (`alloc` may return `nullptr`)
because many substrates — MMIO, hardware FIFOs — cannot allocate at all.

| Backend | Owns | `destroy` does | Use |
| --- | --- | --- | --- |
| `mem_heap` | malloc'd bytes | frees bytes + control block | hosted targets |
| `mem_borrowed` | nothing (your bytes) | frees only the control block | live/raw, MMIO header, ROM |
| `mem_pool` | a caller slab | returns the slot to a free list | bounded / MCU / deterministic |

A fourth, `mem_cuda`, is **not part of core at all**: it is a module of the linux platform under
[`cpp/platform/linux/cuda/`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/platform/linux/cuda/README.md),
its own CMake project that consumes core
(`cpp/platform/linux/cuda/CMakeLists.txt:add_library(libtracer_cuda STATIC src/mem_cuda.cpp)`). It needs
the CUDA
toolkit and a GPU, so it is never built in CI. Core carries no vendor name and no `#ifdef` for
it — a `DEVICE`-space backend plugs in by **registering a transfer hook** ([below](#the-device-backend-seam)).

`mem_pool` is the bounded "custom allocator": it carves a **caller-owned** slab
into fixed slots with the free list threaded *through the slab* (no auxiliary
heap), and returns `nullptr` when full — the BACKPRESSURE signal. `pool_t` is not
synchronized; `synchronized_pool_t<Sync>`
(`cpp/core/include/libtracer/core/mem_pool.hpp:synchronized_pool_t`)
composes over it and guards the free list with a **compile-time guard**, which is
what any shared seam needs — a segment self-routes its reclaim on whatever thread drops the
last reference, concurrent with a writer's `alloc`. The guard is the
SAME `tr::guard` trait the last-known-value slot uses, and `synchronized_pool_t<>` binds
the build's one `tr::graph::guard_t`: the host `tr::mutex_guard_t` (a bounded spin, then a
nap) or, on FreeRTOS, the interrupt-masked `tr::critical_guard_t`
(`cpp/platform/blocks/freertos/include/libtracer/platform/critical_guard.hpp`; the pool spelling
is `tr::mem::critical_pool_t` — it needs FreeRTOS headers, so it ships with the FreeRTOS
block rather than in `cpp/core/`). The pool is opt-in; no seam defaults to it.

Each concrete backend also carries four compile-time traits the module set reads
without a virtual call — `needs_cache_ops`, `is_isr_safe`, `is_nonblocking`, `owns_bytes`
([ADR-0047 — build-time closed module sets](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0047-build-time-closed-module-sets-compile-time-seams.md) §2).
`owns_bytes` is the one a caller must respect: `mem_borrowed` sets it `false`, so a
segment it produced must not be stored durably.

The seam lives at L0 (`tr::mem`); the segments it produces are owned at L1
(`tr::view`). A backend constructs and reclaims `tr::view::segment_t` — the one
sanctioned L0↔L1 boundary type, and the only `tr::view` symbol the L0 interface is
permitted to name
([ADR-0016 — substrate, zero-copy, layer namespaces](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0016-substrate-zero-copy-layer-namespaces-no-templates-through-seam.md) §2).
`alloc` returns a **raw** `segment_t*` with a refcount of 1; the caller adopts it
with `tr::view::segment_ptr_t::adopt`
(`cpp/core/include/libtracer/core/segment.hpp:segment_ptr_t::adopt`).
The handle-producing conveniences `heap_alloc` / `borrow` / `borrow_const`
therefore live in `tr::view`, not here.

The **backend module set** is a per-target compile-time type list with tag dispatch: a single-member set folds to direct calls, and a multi-member set keeps mixed backends coexisting in one rope (for example heap and GPU).

## Interface

```{doxygenclass} tr::mem::mem_backend_t
:project: libtracer
:members:
```

The DMA/allocation enums the seam uses:

```{doxygenenum} tr::mem::io_dir_t
:project: libtracer
```

```{doxygenenum} tr::mem::alloc_hint_t
:project: libtracer
```

### The failable-block seam — `block_source_t`

The second L0 seam, and a distinct one
([ADR-0065 — failable allocation gets its own seam](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0065-failable-allocation-gets-its-own-seam-block-source.md),
[reference/09](../reference/09-memory-substrate.md)). `mem_backend_t` above vends
refcounted `segment`s for payload bytes; this one vends **raw single-owner blocks**
and reports exhaustion **by value**, because `std::pmr::memory_resource` structurally
cannot — its `allocate` signals failure only by throwing, and on a `-fno-exceptions`
target that lowers to the toolchain's `abort()` stub, which a peer can provoke.

The policy the seam exists to serve — which allocations a peer can reach, which
status each exhaustion answers with, and how to size a bounded source — is described
in [failable allocation and backpressure](../design/allocation-and-backpressure.md).
This page documents only the API.

```{doxygenclass} tr::mem::block_source_t
:members:
:undoc-members:
```

The seam's census block — the one introspection vocabulary every bounded resource
in the tree answers with (`cpp/core/STYLE.md` §Introspection).

```{doxygenstruct} tr::mem::source_stats_t
:members:
```

```{doxygenclass} tr::mem::heap_source_t
:members:
```

```{doxygenfunction} tr::mem::heap_source
```

```{doxygenclass} tr::mem::null_source_t
:members:
```

```{doxygenfunction} tr::mem::null_source
```

```{doxygenclass} tr::mem::bump_source_t
:members:
```

```{doxygenclass} tr::mem::pool_source_t
:members:
```

```{doxygenstruct} tr::mem::size_class_t
:members:
```

The `std::pmr` adapter — one direction only, and outside the library. It lets an
embedder point a `std::pmr` container at an injected `block_source_t`; it does **not**
make that container failable. See
[the memory substrate reference](../reference/09-memory-substrate.md) for when to reach
for it and when to migrate the store instead.

```{doxygenclass} tr::mem::source_resource_t
:members:
:protected-members:
```

The `mem_backend_t` wrapper — the same one-direction relationship on the other seam. Since
[#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 1, `mem_backend_t` is a
wrapper TYPE over the substrate (a source plus the refcount / DMA-hook table) rather than an
injection seam of its own, and this class is that wrapper. A refused block becomes a **null
`segment_t*`**, which is the BACKPRESSURE signal `alloc` already documented — the substrate's
raw `nullptr` translated at this adapter's own boundary and nowhere else.

```{doxygenclass} tr::mem::source_backend_t
:members:
```

The detached variant, `detached_source_backend_t`, keeps the source's address in each block
instead of naming itself as the reclaimer, so a segment it hands out may outlive the adapter.
The router's retained plane uses it
([#2875](https://github.com/avatarsd-llc/libtracer/issues/2875)): a subscription's retained
segment can outlive the router that drew it.

```{doxygenclass} tr::mem::detached_source_backend_t
:members:
```

```{doxygenfunction} tr::mem::detached_reclaimer
```

```{doxygenclass} tr::mem::block_array_t
:members:
```

The owner of one object of a possibly derived class in a block from a `block_source_t`: it
returns the block in the shape `make_poly` drew it, whatever the pointer has since been
converted to, and destroys the object as the class `make_poly` built.

```{doxygenclass} tr::mem::poly_ptr_t
:members:
```

```{doxygenfunction} tr::mem::make_poly
```

The core container set ([ADR-0083](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0083-one-allocation-seam.md) Decision 2,
[#1776](https://github.com/avatarsd-llc/libtracer/issues/1776)): `block_array_t` above is the
vector, and the name/string store and the sorted map below complete it. All three draw every
byte from a `block_source_t`, report a refused growth by value, and leave the container (and
any argument passed by rvalue) unchanged when they do. Nothing has migrated onto them yet.

```{doxygenclass} tr::mem::string_t
:members:
```

```{doxygenclass} tr::mem::sorted_map_t
:members:
```

`sorted_map_t` moves its tail on every insert and erase, which suits a map built at registration
time. For a map written on the value path, `chunked_map_t` keeps the same sorted order in leaves
of a fixed size, so an insert or erase moves at most one leaf, and walks a key range leaf by leaf
([#1886](https://github.com/avatarsd-llc/libtracer/issues/1886)). The graph's two
propagate-sweep sets use it.

```{doxygenclass} tr::mem::chunked_map_t
:members:
```

The bounded reference backend:

```{doxygenclass} tr::mem::pool_t
:project: libtracer
:members:
```

### The host slab pool

On a host build the process default root, `tr::mem::default_root()`, is a size-classed slab
pool (ADR-0083 Decision 6, #1777). It asks the platform heap only for whole slabs, carves them
into the classes of `default_config_t::kSizeClasses`, keeps up to `kSlabClassCap` fully free
slabs per class and returns the rest, and derives three sub-pools: values (with a per-thread
cache), tables and net. A graph built with no source draws from them; a graph given a source
draws from that source alone. A build that binds `kSlabPool = false` (the MCU default, #1783) gets a static arena of
`kArenaBytes` instead, with the same three sub-pools and no heap behind it:

```{doxygenclass} tr::mem::arena_root_t
:members:
```

```{doxygenclass} tr::mem::arena_pool_t
:members:
```

```{doxygenclass} tr::mem::split_pool_t
:project: libtracer
:members:
```

```{doxygenclass} tr::mem::arena_t
:members:
```

```{doxygenclass} tr::mem::slab_pool_t
:project: libtracer
:members:
```

```{doxygenclass} tr::mem::host_root_t
:project: libtracer
:members:
```

```{doxygenclass} tr::mem::host_values_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::mem::slab_class_stats_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::mem::slab_classes_valid
:project: libtracer
```

```{doxygenfunction} tr::mem::host_root
:project: libtracer
```

```{doxygenfunction} tr::mem::default_root
:project: libtracer
```

```{doxygenfunction} tr::mem::value_source
:project: libtracer
```

```{doxygenfunction} tr::mem::table_source
:project: libtracer
```

```{doxygenfunction} tr::mem::net_source
:project: libtracer
```

```{doxygenfunction} tr::mem::stack_source
:project: libtracer
```

```{doxygenfunction} tr::mem::io_source
:project: libtracer
```

```{doxygenvariable} tr::mem::kLinkIoClasses
:project: libtracer
```

```{doxygenfunction} tr::mem::link_io_split
:project: libtracer
```

```{doxygenvariable} tr::mem::kLinkIoCounts
:project: libtracer
```

```{doxygenvariable} tr::mem::kLinkIoBlockBytes
:project: libtracer
```

```{doxygenfunction} tr::mem::net_backend
:project: libtracer
```

### The placement module

One module owns how a segment's header and payload sit in the blocks a backend draws
(ADR-0083 Decision 5, #1775): the header size, the padding rule, a pool slot's stride, the
inline value's layout and the receive-loan reserve. Every backend asks it; none keeps its own
recipe. A segment is one block on every backend: the padded header, then the payload. The heap
backend's blocks come from the host slab pool's size classes, where a 1 KiB value is one class
block and the platform allocator sees only whole slabs, so a large heap segment is never split.

```{doxygenfunction} tr::mem::segment_block_align
:project: libtracer
```

```{doxygenfunction} tr::mem::segment_header_bytes
:project: libtracer
```

```{doxygenfunction} tr::mem::segment_block_bytes
:project: libtracer
```

```{doxygenfunction} tr::mem::inline_block_bytes
:project: libtracer
```

```{doxygenfunction} tr::mem::place_segment
:project: libtracer
```

The same module answers the copy-or-share question for the block source the build composes
(RFC-0022 Amendment 3): whether a stored value may keep the receive block it arrived in, and
whether a receive block takes the loan reserve. Both are compile-time traits of the build, read
off the size-class table; neither is a runtime member.

```{doxygenfunction} tr::mem::class_ceiling
:project: libtracer
```

```{doxygenfunction} tr::mem::share_fits
:project: libtracer
```

```{doxygenfunction} tr::mem::rx_loan_free
:project: libtracer
```

### The heap backend and the space tags

```{doxygenclass} tr::mem::heap_backend_t
:project: libtracer
:members:
```

The borrowed backend wraps bytes the caller already holds and draws only the segment's control
block from the source it is built over; a deployer that injects a graph source builds one over
`graph_t::value_source()` (#2660):

```{doxygenclass} tr::mem::borrowed_backend_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::mem::heap_backend
:project: libtracer
```

```{doxygenenum} tr::mem::mem_space_t
:project: libtracer
```

```{doxygenenum} tr::mem::backend_tag
:project: libtracer
```

```{doxygenfunction} tr::mem::destroy_dispatch
:project: libtracer
```

```{doxygenfunction} tr::mem::transfer
:project: libtracer
```

### Shared pools and their synchronization policy

A pool shared by more than one thread needs a guard, and the guard is a compile-time
parameter rather than a runtime flag so a single-threaded target pays nothing for it.
`synchronized_pool_t<Sync>` takes any `tr::guard` (the one trait the LKV slot
reads too, RFC-0028 §5.6) and defaults to the build's `guard_t`, so
`synchronized_pool_t<>` is the spelling for the common case on every target. A guard that
declares `may_spin` is refused at the instantiation on a build that sets
`kSpinWaitSafe = false`.

The guard vocabulary lives in the layer-neutral `tr` namespace (#1703), because the memory
layer and the graph layer both bind it: `libtracer/core/guard.hpp` is freestanding (the
`tr::lockable` and `tr::guard` concepts, `tr::no_guard_t`, `tr::guard_scope_t` and
`tr::rmw_counter_t`), and `libtracer/core/guard_mutex.hpp` holds the hosted `tr::mutex_guard_t`.

The `pool_source_t` seam takes any `tr::lockable`, defaulting to `tr::no_guard_t`, and has one
deliberate non-answer: `sync_mutex_t` lives in a separate header because the L0 seam is
compiled into a freestanding footprint sentinel where `<mutex>` does not exist,
and because a mutex is the right instrument only for a source shared at *wiring*
frequency. It is not a way to make a per-frame source thread-safe — see
[failable allocation and backpressure](../design/allocation-and-backpressure.md)
for what a shared free list costs under contention.

```{doxygenconcept} tr::guard
:project: libtracer
```

```{doxygenconcept} tr::lockable
:project: libtracer
```

```{doxygenclass} tr::rmw_counter_t
:project: libtracer
:members:
```

```{doxygenclass} tr::mem::synchronized_pool_t
:project: libtracer
:members:
```

```{doxygenclass} tr::mem::sync_mutex_t
:project: libtracer
:members:
```

(the-device-backend-seam)=
### Device memory — the registration seam

Core keeps the *interface*; the vendor backend is the linux platform's
[`cuda`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/platform/linux/cuda/README.md) module.
A `DEVICE`-space backend registers the pair `{backend, transfer hook}` and `tr::mem::transfer`
routes that backend's segments to it — the L0 mirror of
`tr::net::transport_vertex_t::register_transport_type`
([ADR-0024 Amendment 1](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0024-mem-cuda-gpu-backend-heterogeneous-rope.md)).
The key is the **backend object**, not the space tag, so a second vendor (ROCm, an NPU, dmabuf)
plugs in without adding a name — or an enumerator — to core. A backend nobody registered gets a
clean `false`, exactly as every unrecognized device segment did before the registry existed.

```{doxygentypedef} tr::mem::device_transfer_fn_t
:project: libtracer
```

```{doxygenfunction} tr::mem::register_device_backend
:project: libtracer
```

The GPU module's own entry points (built only in that module):

```{doxygenfunction} tr::mem::cuda_backend
:project: libtracer
```

```{doxygenfunction} tr::mem::register_cuda_backend
:project: libtracer
```

```{doxygenfunction} tr::mem::cuda_transfer
:project: libtracer
```

## The seam

```{mermaid}
classDiagram
    accTitle: The memory backend seam
    accDescr: mem_backend_t is the interface, with alloc, destroy, before_io, after_io and alignment. heap_backend_t, borrowed_backend_t, pool_t and your own backend implement it, and a segment_t holds a pointer to its backend. Your backend can bind a DMA ring, an lwIP pbuf or MMIO.
    class mem_backend_t { <<interface>> +alloc() +destroy() +before_io() +after_io() +alignment() }
    mem_backend_t <|-- heap_backend_t
    mem_backend_t <|-- borrowed_backend_t
    mem_backend_t <|-- pool_t
    mem_backend_t <|-- YourBackend
    segment_t --> mem_backend_t : backend*
    note for YourBackend "bind a DMA ring,\nlwIP pbuf, MMIO, …"
```

## Consequences

- The same protocol runs against a heap, a caller-sized MCU slab or a live register,
  because the substrate is selected by binding a backend rather than by a build
  variant of the core.
- Memory use with `mem_pool` is exactly the caller's slab: the free list is threaded
  through the slab, so there is no auxiliary heap allocation, and exhaustion is an
  `alloc` returning `nullptr` rather than an OOM.
- `mem_borrowed` puts a segment over bytes the caller already holds, so live data
  reaches the wire with no copy and no CRC imposed; the cost is that those bytes are
  outside libtracer's lifetime control.
- A substrate that cannot allocate at all is still bindable, because `alloc` is
  permitted to return `nullptr` unconditionally — MMIO windows and hardware FIFOs
  bind as read-only borrowed segments.
- Two seams rather than one means two failure contracts to hold in mind: a
  `mem_backend_t` failure is a refcounted-segment allocation that failed, a
  `block_source_t` failure is a single-owner block that failed. Neither throws.

## Pitfalls

- **A raw `segment_t*` that is never adopted leaks.** `alloc` hands back a pointer at
  refcount 1 and the backend does not track it; the value is only safe once
  `segment_ptr_t::adopt` owns it. The `tr::view` helpers (`heap_alloc`, `borrow`,
  `borrow_const`) exist so that the common paths cannot get this wrong.
- **Borrowed bytes must outlive every segment over them.** `borrowed_backend_t::destroy`
  returns the control block to its block source and nothing else
  (`cpp/core/include/libtracer/core/mem_borrowed.hpp:borrowed_backend_t::destroy`),
  so a borrow over a stack buffer or a scratch frame becomes a dangling read the moment
  that storage goes away. Durable storage of a value wants an owning backend.
- **A borrow on an injected-source graph names that graph's source.** The single-argument
  `view::borrow` and `view::borrow_const` draw their control block from the default value
  source. A graph built over an injected source is written through their seam-taking overloads
  instead, with a
  `mem::borrowed_backend_t` built over `graph_t::value_source()`, so the control block is
  charged to the store the deployer sized (#2660, #2665). A refused control block is a null segment:
  answer BACKPRESSURE and do not write.
- **`bump_source_t` is scope-lifetime only.** Blocks carved from its buffer are never
  individually reclaimed, so a bump source wired as a long-lived seam fills
  monotonically and then refuses everything. Construct it per operation, or `reset` it
  between operations; a long-lived bounded seam wants `pool_source_t`, which recycles.
- **A `bump_source_t` buffer is not a hard bound by default.** Its upstream defaults to
  `default_root()`, so overflow spills to the build's default root (#2288). Passing `null_source()` as
  the upstream is what makes the buffer the limit and turns overflow into a rejection.
- **`source_resource_t` is placement, not failability.** The `std::pmr` adapter draws its
  bytes from an injected `block_source_t`, but `std::pmr`'s only exhaustion signal is a
  throw — so its boundary is `std::bad_alloc`, and `std::abort()` under `-fno-exceptions`.
  Do not move a peer-provoked store onto a `std::pmr` container because the adapter
  exists; migrate it onto `block_array_t` instead. The adapter runs one direction only,
  and the reverse (a `memory_resource` used *as* a `block_source_t`) must never be added.
- **`block_source_t::release` is sized.** The `bytes` and `align` passed to `release`
  must match the originating `try_alloc` call — that is what lets a bump or pool source
  carry no per-block header. A mismatched pair corrupts the source's accounting rather
  than failing loudly.

## History

:::{dropdown} How the backends got here
- Since RFC-0028 slice 10 the guard is the SAME `tr::guard` trait the last-known-value slot uses.
- The standard-`Allocator` face that used to sit here, `source_allocator_t`, was retired in
  [#1783](https://github.com/avatarsd-llc/libtracer/issues/1783): it threw on exhaustion, and
  nothing in core used it once the core containers (`block_array_t` and its siblings) took over its
  sites.
- The #1768 split of a large heap segment into two blocks is deleted (#1777, the host slab-pool
  root).
:::

See: [segment](segment.md), [views](views.md), [interface map](interface-map.md),
[failable allocation and backpressure](../design/allocation-and-backpressure.md).
