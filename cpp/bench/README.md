# libtracer ↔ Zenoh benchmark

A side-by-side **speed and latency** comparison of libtracer and
[Eclipse Zenoh](https://zenoh.io), swept across a parameter **matrix** (payload
size × subscriber fan-out × topic count) plus a mixed workload — so the result is a
*response surface*, not a single point.

The live numbers + interactive **absolute-value** charts are auto-generated in CI on
every docs build and published on the
**[Performance page](https://avatarsd-llc.github.io/libtracer/docs/performance.html)** — no
committed figures, no speed-up ratios. This README is the methodology; run `./grid.sh`
for a local `preview.html` of the same charts.

> **Never commit a bench build tree.** Everything below builds in-tree, and PR #1356
> managed to commit 34 compiled ELFs (~49 MB) from one. The `no-binaries` CI job
> (`tools/check_no_binaries.py`) now fails any PR whose diff adds binary content, with the
> conformance vectors as the sole exemption; run it locally before pushing if you have
> built here.

## Harnesses

| script | what it measures |
| --- | --- |
| `run.sh` | **in-process** sweep: dispatch + (optionally) serialization cost, on one process. |
| `run_net.sh` | **network**: two processes over real localhost **UDP** (the kernel path). |
| `run_compose.sh` | **composition throughput**: values a *subscriber process* observes per second as the composition width K grows — libtracer ships a K-link rope as one `sendmsg(iovec)`, an engine with no composite send needs K messages. Two processes on both sides, deliveries counted at the receiver, publisher audited for wire use — see [what it measures](#run_composesh--composition-throughput-two-processes-both-sides). |
| `grid.sh` | **response-surface grid** for both engines → a self-contained `preview.html` of the absolute-value comparison charts (the same ones CI publishes, via `render_compare.py`). |
| `bench_forward_heap` | **16KB-RAM zero-heap gate**: a global `operator new` counter measures how many heap allocations one FWD *forward hop* costs (ADR-0038). Drives a **stub** link — see [what it does not cover](#bench_forward_heap--the-16kb-ram-zero-heap-forward-gate-adr-0038). |
| `bench_transport_iov` | **the term the zero-heap gate cannot see**: at what scatter-gather width does a *real* transport start allocating per frame? Measured spill: 17 caller spans / ~288 B, against a structural `kFwdMaxIov` of 9. |
| `bench_fanout_clone_storm` | **many-core refcount contention**: T threads clone+release one shared segment — the per-subscriber fan-out primitive under wide fan-out (ADR-0032 128-core row). |
| `bench_await_wakeup_storm` | **many-core await fan-in**: one writer storms writes while W threads `await` one vertex — condvar/notify_all + vertex-lock scaling (ADR-0032 128-core row). |
| `bench_chain_delivery` | **steady-state stream delivery over the PAIR chain** (#1951): the Nth `FWD{WRITE}` of an established stream resolved at its terminus (`chain-terminus`) or forwarded one hop (`chain-forward`), over the payload ladder to 64 KiB, plus the per-link state a hop keeps (`mode=link-state`). Gated: `chain-forward` 64 B and 16 KiB, `chain-terminus` 64 B. |
| `bench_conn_ram` | **per-connection RAM census**: what one connection costs on each transport (TCP / WS / UDP / CAN) — link base, per-connection bytes, what a peer keeps after a 16 KiB frame, what survives teardown, and what one remote subscription costs per link kind. **Gated (warn)** on the pinned host — see [the RAM censuses in CI](#the-ram-censuses-in-ci-1228). |
| `bench_peer_counts` | **the counted-metrics ledger's WIDE rows** (#2137): copies, libc-interposed syscalls and task switches per relayed frame at 64 B to 16 KiB over TCP and WS, and from UDP into every egress kind, and idle wakeups per second with 32 peers. Counts, not times. **Gated (fail) on every PR** — see [the counted-metrics ledger](#the-counted-metrics-ledger-2137). |
| `bench_ram_census_tcp` | **whole-node RAM census**: the heap a 100-vertex graph (values 4..64 B, mixed int / array / STREAM) holds, staged from an empty `graph_t` through a `/net:children[]`-created TCP listener to steady state under a real remote peer **process**. **Trend-only** on the pinned host. |
| `bench_forward_rope` | **the forward hop over a MULTI-LINK ROPE** (`on_frame_rope`, ADR-0053 §5), swept over link count — the only bench that instantiates `rope_cursor_t`, the specialisation `symbol_ratchet.json` pins. Diagnostic, not gated; quote it only off a quiescent host — see [its A/A null](#bench_forward_rope--the-rope-forward-hop-and-what-its-aa-null-is-worth-1358). |
| `bench_rx_source_topology` | **RX failable-source topology**: T receive threads forwarding rope frames through a shared heap, one shared pool, or one pool per child — the measurement behind [ADR-0067](../../docs/adr/0067-bounded-recycling-source-and-per-owner-topology.md) §3. |
| `bench_pin_ratio` (`run_pin_ratio.sh`) | **RFC-0022 §6, the LATENCY half**: the WRITE store leg over a (payload × segment) grid, every arm rotating inside ONE process. Answered §8 Q3 → Amendment 2 (the on-by-default flip does not land). Its arms were `K` ratios then, then RFC-0028 D3 copy-or-share thresholds; since RFC-0022 Amendment 3 (#2143) they are the copy-or-share hints (`B-copy` control, `D-default` the build's trait, `C-share`). Collated by `collate_pin.py`. |
| `bench_pin_net` (recipe below) | **RFC-0022 §6, the RAM half**: two processes over real UDP, deliveries counted by the RECEIVER, receiver backed by a **bounded RX pool** whose free-slot floor and `drop_stats().dropped_rx` are the occupancy instrument. Sweeps the live-vertex count across the slot count — the axis on which a pin's borrow starves receive. See [receive-pool occupancy](#bench_pin_net--rfc-0022-6-receive-pool-occupancy-760). |
| `bench_store_sweep` + `bench_store_escape` (`run_store_sweep.sh`) | **ADR-0079's per-configuration allocation-store sweep (#941)**: H-baseline / WIDE / MID / NARROW over ONE whole-node workload that draws all four ADR-0079 channels, reporting latency by leg, fan-out throughput across T={1,2,4,8,16,24}, deterministic store high-water, and what still escapes to the process heap. Collated by `collate_store_sweep.py`. Its two **deterministic** columns are **banked per `main` push**, and the occupancy column **fails on growth** on the pinned host; the T-sweep and the escape high-water are **never** gated — see [what it resolves, and what it cannot](#bench_store_sweep--the-adr-0079-per-configuration-store-sweep-941) and [which columns are gated](#which-columns-are-gated-and-which-can-never-be-1428). |
| `bench_subscribe_index` (`run_subscribe_index.sh`) | **#1266's subscriber-index interning A/B**: what keying `link_index_` by an interned token instead of a link NAME costs and saves, in latency and in bytes at rest, over 4/8/16/32/65 links. Five index arms in one binary — including `idx-token-carry`, the shape #1417 shipped, which pays for obtaining the token — plus the live `subscribe_wire` path and the name-door cost, and the A/A null is collected in the same window. Collated by `collate_subscribe_index.py`. See [what it resolves](#bench_subscribe_index--link-identity-interning-1266). |
| `bench_scale_sweep` (`run_scale_sweep.sh`) | **#1485's vertex-count scaling sweep**: registered-vertex population over 10³/10⁴/10⁵/10⁶, built to **decompose** the topic-count growth #1480 measured rather than reproduce it — bound-handle delivery, resolution alone, a fixed-shape probe address (the ADR-0057 flatness claim), and a working-set control that keeps N resident while touching one. Plus `register_vertex_key` descent, the O(N) `vertex_slot` scan, `for_each_vertex`, and a **measured** bytes-per-vertex census. Diagnostic, never gated — see [what it decomposed](#bench_scale_sweep--the-vertex-count-scaling-sweep-1485). |
| `bench_source_role` + `bench_source_role_alloc` | **#1505's retention-role write asymmetry**: the same write at a vertex that RETAINS a last-known-value (`STORED_VALUE`) and at one that retains nothing (`HANDLER`), swept over subscriber width 0/1/4 and value link count 1/4. The axis `inproc-target-*` does not cover — that pair sweeps the role of the delivery TARGET, this one the role of the vertex being WRITTEN, which is where the notify clone a `HANDLER` built before storing was paid — #1505 removed that clone, and these rows are the before/after. Fan-out **zero** is the isolating arm. The `_alloc` twin counts what each write allocates, which is what turned the shed-on-OOM exposure into a number; it is a separate binary for the reason `bench_store_escape` gives. Diagnostic, never gated — see [what it prices](#bench_source_role--the-retention-role-write-asymmetry-1505). |
| `run_topics.sh` | **the topic-count comparison, in both address spellings on both engines** (#1485 addendum C): `topics-bound` (pre-bound handle / declared `Publisher`) and `topics-addr` (destination resolved inside every operation), over `kTopicLadder` = 1/100/10 000. Exists because the previous comparison put libtracer's resolve-per-write row against Zenoh's declared-publisher row — see [the asymmetry it removes](#run_topicssh--the-topic-count-comparison-both-spellings-both-engines-1485). |

### `bench_forward_heap` — the 16KB-RAM zero-heap forward gate (ADR-0038)

A minimal node has ~16KB of RAM: the FWD *forward path* must allocate **zero** heap per
hop (offset-dispatch + pooled segment heads + stack iov — [ADR-0038](../../docs/adr/0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md)
invariants #1/#2/#5). The gate is **measured, not asserted**: this bench replaces the
global `operator new`/`delete` (all variants — the aligned-nothrow form `heap_alloc`
uses *and* the plain form STL uses) with a counting wrapper, brackets exactly one
forward hop, and reports `allocs` / `frees` / `bytes`. Single-threaded by construction
(the synchronous-substrate model: a 16KB CAN node forwards inline on its receive).

```sh
./build/bench_forward_heap              # report-only: prints the current per-hop alloc count
ZEROHEAP_MAX=0 ./build/bench_forward_heap   # hard gate: exit 1 if allocs > 0 (LIVE in perf.yml)
```

**Three canaries run first, and they can fail the binary on their own (exit 2).** Every row
this bench prints rests on the global escape counter being able to see anything at all, and
the `reg_escape` row additionally rests on its two columns being *disjoint*. Neither held by
construction until [#1420](https://github.com/avatarsd-llc/libtracer/issues/1420): the probe's
injected `std::pmr::memory_resource` forwarded to `get_default_resource()`, which is
`::operator new` in the very form this TU overrides, so a seam-served block was charged to the
escape column too. `canary_seam_only` fills a `std::pmr::vector` over the injected seam and
requires `escaped=0`; `canary_heap_escape` fills the identical vector over the process heap and
requires `escaped>0`. Both are shown failing on their own mutants in #1420's PR — with the
override blinded and the canaries removed, this bench prints `allocs=0` on **every** row and
exits 0, which is exactly the free pass they exist to deny. Their rows lead with `mr_served=`
rather than `allocs=`, so `perf_emit_benchmark.py` and `perf_gate.py` do not pick them up as a
series to chart or ratchet: a canary is a structural verdict, not a number with a history.

The third, `canary_prewindow_free`, guards the **live-bytes** column: a block allocated before
the window and freed inside it must leave the window's balance at 0. The window never charged
it, so its free takes nothing off. Until this canary, a free subtracted the block's usable size
whatever window it came from, so a caller-owned buffer the measured code freed could cancel
bytes the code really kept. That is why `reg_escape` read **0 B** on main while one 24 B block
per registration (the spill of a name record longer than 16 B) escaped the seam:
the probe's moved-in key vector was freed inside the window. With the fix it read 24 B, a known
debt tracked in [#1991](https://github.com/avatarsd-llc/libtracer/issues/1991), which paid it:
the spill was then drawn from the graph's injected source, and since #2672 every name lives in
the graph's name block on that source, and
`reg_escape` reads **0 blocks / 0 B**. `perf_gate.py` pins that row at zero outright
(`MEM_ZERO_POINTS`), on top of the paired ratchet. The canary's row carries no `allocs=` field,
so it is not charted or ratcheted either.

**Current: 0 allocs / 0 B per forward hop — the gate PASSES and is enforced in CI**
(`perf.yml`, `ZEROHEAP_MAX=0`). What that buys, precisely: on a **contiguous (single-link)**
frame the hop's *own* work allocates nothing — offset dispatch (no `wire::decode`), fixed
stack header buffers + a stack `iov` array (no `std::vector`), views straight into the
untouched inbound frame.

**What the gate does NOT cover.** It drives `capture_transport_t`, a stub link that only sums
the span sizes it is handed (`bench_forward_heap.cpp:What this gate does NOT cover`). Two terms sit outside the armed
window, so **"the forward hop is heap-free by construction" is false as stated**:

- **The shipping transports' `::iovec` table.** `transport_udp.cpp` (`kMaxInlineIov = 16`) and
  `transport_tcp.cpp` (`prefixed_iov_t::kMaxInlineIov = 16`, `+1` for the length prefix) both
  spill to the heap above a fixed inline width. `bench_transport_iov` measures the boundary at
  **17 caller spans / ~288 B**; headroom from the structural `kFwdMaxIov` (9) is 8 regions, and
  a rope source may split any region further. The stub never runs that code, so `allocs=0` says
  nothing about it (`cpp/links/tcp/src/transport_tcp.cpp:prefixed_iov_t`).
- **The multi-link rope arm.** A rope source's sub-span count is the sender's choice and is
  known only at run time, so that arm gathers into a `mem::block_array_t` drawn from the
  injected receive source (`cpp/core/src/fwd_router.cpp:fwd_router_t::route_fwd_forward`). Nothrow (ADR-0065 — exhaustion
  drops the frame rather than aborting), but **not** allocation-free.

Read `bench_forward_heap` and `bench_transport_iov` together; neither is sufficient alone.

| Stage | allocs / hop | bytes / hop | how |
| --- | --- | --- | --- |
| Stage-1 baseline | 24 | 2044 | full-decode every frame + rebuild headers with `std::vector` |
| Brick 1 (offset dispatch) | 15 | 220 | forward hop stops decoding — the tree it discarded is gone |
| **Brick 2 (stack heads + iov)** | **0** | **0** | the four per-hop `std::vector`s → stack buffers |

The counter overrides **every** `operator new` variant (the aligned-nothrow form
`heap_alloc` uses *and* the plain STL form), so a `pmr` resource that falls through to
the heap is caught too ([ADR-0039](../../docs/adr/0039-pmr-memory-model-host-aligned-allocation.md)).
"Zero" is the *steady-state* hop — init / terminus / the host application allocate
freely, out of the armed window.

```sh
./fetch_zenoh.sh   # vendors prebuilt zenoh-c 1.10.0 + zenoh-cpp (x86_64 linux; not committed)
./run.sh           # in-process matrix — side-by-side terminal table
./grid.sh          # sweep both engines → preview.html (absolute-value charts, no extra deps)
ROUNDS=5 ./grid.sh # …over more rounds; best-of-rounds per point, both engines
```

Without `fetch_zenoh.sh`, only the libtracer numbers appear.

`grid.sh` sweeps both the **in-process** axes and the **network transports** (UDP / TCP
over the loopback kernel path) via `run_net.sh`, which launches a two-process pub/sub pair
— `bench_transports` (libtracer) and `bench_zenoh_net` (Zenoh) — for each engine and
protocol, the **same two-process topology** so the comparison is fair; each subscriber
emits `net-<proto>` RESULT rows. The payloads are 16 B and every power of two from 64 B to
32 KiB, plus 64 KiB on the stream transports (TCP, WebSocket; `bench::net::sizes_for`, #1907): a 64 KiB datagram
is over the IPv4 UDP limit, so neither engine's UDP run carries it. (WebSocket is built but held: libtracer's WS transport
shows order-of-magnitude single-run latency jitter under this bench. QUIC needs msquic + a
TLS cert and the `-DLIBTRACER_WITH_QUIC` module, gated like the dedicated `quic` CI job.)

### `run_compose.sh` — composition throughput, two processes both sides

The claim: libtracer batches by **composition**, not by a timer. A composite endpoint's
value is a **K-link rope already in memory**, and the transport lowers that rope to its
native scatter-gather form — one `sendmsg(iovec)` carrying K values. An engine with no
composite send issues K messages for the same K values. So the separating quantity is
**values delivered per message**, and the prediction is that libtracer's per-value cost
stays flat as K grows.

That claim was published once on a harness that could not test it, and the numbers were
withdrawn ([#568](https://github.com/avatarsd-llc/libtracer/issues/568)): the Zenoh side
declared a publisher with **no subscriber and no peer**, so `put()` never reached the wire
— 5 `sendto` and 10 `write` for 520 000 puts, and the five were multicast scouting beacons
— while the libtracer side reported a `sendmsg` rate multiplied by K, egress-only, with
nothing counting deliveries. Both K-curves were computed, not measured.

**What this harness measures.** The number of values a **separate subscriber process**
observed arriving over a real loopback UDP socket, per second, at each K; the number of
messages those values arrived in; and the one-way latency of a whole K-value group
(stamped in the group's first record, taken when its last lands, so a per-value engine is
timed on when its group *completed*, not on its first value). Every published figure is
the receiver's own count over the receiver's own clock. The publisher's send count is
captured only to report **loss**.

**What it does not measure.** Any in-process graph cost — there is no `graph_t`, no vertex
and no subscription on either side; this is the transport seam and the kernel path, which
is where the one-datagram-per-K property lives. Nor what a composite costs to *build*: the
K records and the iovec over them are constructed **once, before the timed loop**, because
the value is supposed to be a rope that already exists. (The withdrawn bench rebuilt its
iovec inside the timed loop and understated libtracer by 33–58% — in libtracer's own
disfavour, and still not a measurement of what it claimed.) And it does not measure a
receiver fanning K values out to K consumers: the subscriber walks the datagram's records
and counts them.

**What each timed loop still allocates.** The harness does *not* claim an allocation-free
timed loop — an earlier revision of this section did, and it was wrong on both arms. What
it claims is that no allocation left in either loop is one the *harness* added:

* libtracer's arm gathers into a stack `::iovec` array up to `kMaxInlineIov = 16`
  (`cpp/core/include/libtracer/core/iov_table.hpp`) and takes **one nothrow heap block per
  datagram** above it. Counted with a replaced global `operator new` over 1 000 sends per
  width: K = 1, 8, 16 → **0 per send**; K = 17, 64, 256 → **exactly 1 per send**. Of the
  four default widths (`1 8 64 256`) that is `64` and `256` paying it. The spill is inside
  `udp_transport_t::send`, it is on the shipping forward path too, `bench_transport_iov`
  is the in-tree instrument that located the boundary, and it is deliberately left visible.
* the per-value arm must not pay a **staging copy** the composite arm does not:
  `Bytes(const std::vector<uint8_t>&)` selects `z_bytes_copy_from_buf`, which the vendored
  API documents as converting "by copying" — inside the blast loop that is every payload
  byte copied per put, harness overhead on one side of a comparison.
  `bench_zenoh_compose.cpp` therefore aliases the staging buffer into the payload with the
  documented non-copying twin (`z_bytes_from_buf`, NULL deleter) instead. That difference
  is the vendored API's contract, not something measured here; whatever an engine then
  allocates internally is its own cost and this harness makes no claim about it.

**The sample budget.** `LIBTRACER_BENCH_COMPOSE_VALUES` is a *value* budget, so the
datagram count `VALUES / K` falls by K — at the default that is 400 000 datagrams at K=1
but 1 562 at K=256, and K=256 is exactly where "per-value cost stays flat" gets read off.
The driver therefore floors the group count at `COMPOSE_MIN_GROUPS` (default 20 000), and
hands the receiver a floor of a quarter of that to enforce on what it actually *observed*
(the quarter is loss headroom; loss itself is reported separately). The floor is a
datagram count, not a duration: how long they take is a property of the host.

**Two guards, and a number is published only if both hold.**

1. **The receiver refuses to report.** A point that observed no values, no throughput
   window, any malformed record, or fewer throughput datagrams than the sample floor emits
   **no `RESULT` row at all** and exits non-zero. A record carries a magic word, its own K,
   and the driver's **per-point nonce** — the nonce being the part that matters on a shared
   host, because the magic is a compile-time constant and the K is the swept parameter, so
   without it a *concurrent run of this same harness at the same K* on the same
   deterministic port walk would have been folded into the rate rather than rejected.
2. **The wire-use audit** (`syscall_guard.py`) runs a short pass of the same pub/sub pair
   with the publisher under `strace -c`, and fails the point if it issued fewer
   send-family syscalls than `COMPOSE_SEND_FLOOR` (default **50**). Both ends of that
   default are measured, not guessed: a **peerless** publisher — the original defect,
   reproduced — issued **3 `sendto` / 8 `write` for 4 000 puts**, while a publisher with a
   live subscriber **batches**, turning 3 200 puts into **479** `sendto`. So the floor
   cannot be "one send per message" without failing honest batching, and `write` cannot
   count toward it at all, because in a `-c` summary a socket write and a `printf` are the
   same row. The audit is its own pass because tracing costs tens of microseconds per
   syscall; the measured pass is untraced. No `strace`, no ptrace permission, or an
   unparseable summary all **fail** — a guard that downgrades itself to "not checked" is
   the defect it exists to prevent, wearing a passing badge.

```sh
bash cpp/bench/fetch_zenoh.sh          # the comparison arm; libtracer's arm needs nothing
./run_compose.sh ./build           # RESULT / RESULT_COMPOSE / SYSCALL_AUDIT / COMPOSE_LOSS rows
python3 test_compose_guard.py      # the wire-use guard's own tests, both directions
./build/test_compose_record        # the receiver's guards: the nonce and the sample floor
```

**Where it is charted.** The script prints rows and stops. `docs.yml`'s comparison step runs
it after `run_net.sh`, on the same runner, and appends its rows to the comparison file;
`render_compare.py` draws the `compose-udp` RESULT rows as the composed-throughput chart (x =
K, y = values per second at the receiver), only when both engines have every width
([#3424](https://github.com/avatarsd-llc/libtracer/issues/3424)). perf.yml's `compose-audit`
leg runs the audit pass alone (`COMPOSE_AUDIT_ONLY=1`) and takes no rate.

## Many-core contention microbenchmarks (Wave 0e, ADR-0032)

The 128-core scaling review left two data-plane questions to *measurement, not
redesign* (the 2026-07-04 architecture review, "128-core scaling", in git history): segment-refcount cacheline contention under wide fan-out, and
`await`/condvar wakeup scaling. These two benches answer them. Both are **diagnostic**
— thread-contention numbers are hardware-dependent, so they are deliberately **not**
wired into `perf.yml`'s regression gate; run them on the real many-core target (the
nightly row), not a shared CI runner.

```sh
cmake -S cpp/bench -B cpp/bench/build -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/bench/build --target bench_fanout_clone_storm bench_await_wakeup_storm -j
./cpp/bench/build/bench_fanout_clone_storm   # RESULT mode=clone_storm, fanout=T threads
./cpp/bench/build/bench_await_wakeup_storm   # RESULT mode=wake_storm,  fanout=W waiters
```

- **`bench_fanout_clone_storm`** parks T threads on one shared value view and has each
  clone+release it (`view_t copy = hot;` — a `segment_ptr_t` inc/dec) in a time-boxed
  loop. `pub_per_s` is per-thread clone+release throughput; `deliv_per_s` is aggregate.
  The contention signature is **aggregate plateauing while per-thread collapses ~1/T** —
  the single refcount cacheline saturating. (A 24-core run: aggregate holds ~30–56 M
  ops/s from T=2 up, while per-thread falls 90 M → 0.25 M and per-op climbs 11 ns → ~4 µs.)
- **`bench_await_wakeup_storm`** runs one writer storming writes while W threads `await`
  the same vertex, in steady state. `pub_per_s` is writer throughput (falls as `notify_all`
  + the contended vertex lock get costlier — a 24-core run: ~2.1 M writes/s at W=1 down to
  ~39 k at W=128, i.e. 0.47 µs → ~26 µs per write); `deliv_per_s` is aggregate wakeups/s.
  Steady-state throughput is used over single-shot latency so no fragile "all W parked"
  barrier is needed — the bench is not flaky.

### `bench_ram_census_tcp` — what a 100-vertex node costs over TCP

```sh
cmake --build cpp/bench/build --target bench_ram_census_tcp -j
./cpp/bench/build/bench_ram_census_tcp                    # RESULT arm=<mix> metric=<stage>
./cpp/bench/build/bench_ram_census_tcp --reps=9 --ops=5000 --arm=mixed
```

`bench_conn_ram` prices one **connection**; this prices the **node** around it. A counting
`operator new` (all variants — sized, array, aligned, **nothrow**), plus a counting wrapper on
every memory seam the node injects (the `bench_conn_ram` wrapper of #2134, counted at the slab
class), reads the LIVE balance at five points: an empty `graph_t`, +100 vertices registered,
+their values written once, +the `fwd_router_t` / `transport_vertex_t` / SPEC-created TCP
listener, +a peer **process** connected over loopback, and +steady state after N mixed FWD
read/write ops from that peer. The listener is created the way the wire creates one — `write
/net/tcp-server/conn <- SPEC{name, config{kind=tcp, port}}`, the RFC-0014 creator endpoint — so
no byte is counted on a hand-wired path.

The counted seams are the graph's source, the router's four planes, the transport vertex's
receive backend and egress store, and all four `link_memory_t` planes of the listener. The
listener is built by the built-in `tcp` factory, registered on a slim transport vertex whose
node-wide link memory default (#2574) is counted, so the per-peer session (`state`), the
thread boot record (`stack`) and the link's `io` land on the counted source. Injecting the graph's
source makes the census graph an **injected-root** graph: it builds no table pool of its own
(#1882) and draws values from the injected root. S_A..S_E therefore price an injected-root
node, and `S_A_default_bytes` keeps the default graph's floor visible — a plain `graph_t`,
read by the `operator new` counter, which sees its own pool's slabs.

Three arms differing in exactly one variable (every value 4 B, the 4..64 B mix, every value
64 B) give the value-size sensitivity. A NULL arm is printed with the rest and must read 0;
the first repetition is discarded. The figures are near-deterministic — a spread wider than a
few bytes means an unwaited thread or a broken instrument, not noise.

Not a `perf.yml` gate: it runs on the **pinned host** (`perf-local.yml`), where it is
**trend-only** — see below. It does not count pthread stacks (`mmap`ed, invisible to any
`operator new` counter) or static RAM — the footprint sentinel prices those.

**Recorded points before #2542 are known-blind (S_B1..S_E).** Until #2542 the census counted
only through `operator new`, and on the default slab root (ADR-0083) the graph, router and
link draw their blocks from slabs that never reach it. Every `node-census` series from S_B1
to S_E therefore read flat (S_C = S_D = S_E = S_B1, `per_vertex_val` 0) up to and including
the last recorded point before the fix, 2026-10-23. Those points are not a trend; the
series restarts at the #2542 instrument marker. S_A also changes meaning at that marker:
before it, S_A priced a default graph with its own table pool; after it, an injected-root
graph, so the two sides cannot be compared.

### The RAM censuses in CI (#1228)

Steady-state RAM is the axis that decides whether a node fits the 16 KB target, and it used
to be the only cost axis measured **exclusively by hand** — latency, allocations, code size
and flash all had a gate or a recorded trend. Both censuses now run on every main push in
[`perf-local.yml`](../../.github/workflows/perf-local.yml), on the fixed pinned host, and
publish into the **same** `dev/bench-local` store on the same commit axis as the latency
trend (`cpp/bench/ram_census.py emit` merges them into the file `perf_emit_benchmark.py` just
wrote — one collation and publish pipeline, not two). Series names are
`conn-ram <arm> <metric>` and `node-census <arm> <metric>`, in bytes (or `blocks` for the
allocator block counts); a row whose median is **0** is not recorded, because the store
trends a ratio and a ratio against zero can never alert.

| instrument | in CI | why |
| --- | --- | --- |
| `bench_conn_ram` (per-connection) | published **+ gated (warn)** | its per-connection columns are byte-stable run to run |
| `bench_ram_census_tcp` (whole node) | published, **trend-only** | it gains a ratchet only after the per-connection one has proven quiet |

**Trend-only is not gated.** The whole-node census has **no pins at all** — nothing about it
fails or warns today. It forks and reaps its own remote peer process, and a peer that fails
to come up costs that commit its census point with a `::notice::`, never the job.

**The warn-first ratchet.** `cpp/bench/ram_census.py gate` compares the per-connection figures
against **measured** pins in [`ram_census_pins.json`](ram_census_pins.json) — the same shape
as the flash-footprint drift check: a pin, a band, a warning annotation, and a re-pin that
only ever happens in a PR. It is never auto-ratcheted. The band is **±8 B or ±0.5%,
whichever is larger**, and that comes from measurement, not from taste: over 4 process
invocations × 9 repetitions on a quiet host every pinned row's median was **byte-identical**
(0 B, 0.00% cross-run) and the widest within-run `[min..max]` on any pinned row was **4 B**
(`tcp-server per_conn`, 280..284). 8 B is 2× that worst observed spread — the same
2×-observed-noise rule the Cortex-M0 drift check adopted. The 0.5% term exists only for the
two ~64 KB `link_base` rows, where an allocator/libc packaging change can move the overhead
term without any design regression. The **high-water** columns are deliberately unpinned:
`tcp-server hw_peak` moved 66% across runs and ~41 KB within one, so a band on it would fire
on a transient buffer rather than on a connection's cost.

**What it counts on the default build (#2134).** The host default root is the slab pool
(ADR-0083), which asks the platform heap for whole 256 KiB slabs only, so a counting
`operator new` alone read 0 per connection, or one slab. Each arm therefore hands its link a
`link_memory_t` whose `rx`, `io` and `state` are counting wrappers over the default net
sub-pool (the value sub-pool for the UDP rope arm's heap backend): the link draws from where
it would by default, each block is charged at its `kSizeClasses` row, and the slab draws
underneath are not counted. Anything that still goes through `operator new` is counted at
its usable size, as before.

A **failure to measure is not a budget verdict** (#982's precedent): a missing or unparsable
transcript, a drifting NULL arm, or a pinned row the run does not produce fails the gate in
**either** mode. And because the warn path is invisible by construction, every pinned-host
run re-proves it with a doctored baseline — if a 4 KB induced growth does not produce a
warning annotation, that step reds the job.

```sh
cmake --build cpp/bench/build --target bench_conn_ram -j
./cpp/bench/build/bench_conn_ram --no-can --reps=5 | tee conn.txt   # CI's exact invocation
python3 cpp/bench/ram_census.py gate --conn-raw conn.txt --pins cpp/bench/ram_census_pins.json
```

**Re-pinning** (growth that is understood and accepted, or a shrink — a pin left above the
truth makes the next growth free):

```sh
python3 cpp/bench/ram_census.py gate --conn-raw conn.txt \
    --pins cpp/bench/ram_census_pins.json --emit-pins > /tmp/pins.json
cp /tmp/pins.json cpp/bench/ram_census_pins.json     # then commit it, with the reason, in a PR
```

Take the transcript on the **pinned host** where the gate runs. These figures contain the
`sizeof` of every transport, so they are compiler- and allocator-bound: measured on a
toolchain other than the one recorded in the pin file, the gate still reports drift but
enforces in **warn** mode only — an unattributable difference must never red main.

**Activation.** The flip from `--mode warn` to `--mode fail` in `perf-local.yml` is a
deliberate PR edit, and its criterion lives in the pin file (`activation`), next to the pins
it governs, rather than in a comment that would rot: **20 consecutive pinned-host samples
banked with no unexplained warning, and the pins re-taken on the bench host's own
toolchain**. That is about a release's worth of main pushes here. A threshold picked before
the noise is known is the unreachable-budget failure mode this repo already hit once.

### The counted-metrics ledger (#2137)

The peer-path work (#2136) is judged by counts, not times: user-space copies, socket syscalls
and task switches per relayed frame, RAM per peer, and idle wakeups per second. Each family
has one pin file under [`ledger/`](ledger/), and each row is pinned for one target:

- **WIDE** (x86 host) rows are measured. `bench_peer_counts` relays paced `FWD{WRITE}` frames
  of 64 B, 1 KiB, 4 KiB and 16 KiB from a writer process through node B to a remote
  subscriber, over TCP and WS, with B forwarding over a client link (`-cli`) or a server link
  (`-srv`), and from UDP into each egress kind (`udp-relay-<out>`). It counts B's
  `memcpy`/`memmove` bytes and the syscalls of B's link threads by interposing the libc
  wrappers in the executable (the set is listed in `ledger/syscalls.json`; futex is not
  counted, since glibc issues it inline from pthread), and the voluntary switches of B's
  threads from `/proc`. It then counts idle wakeups per second with 32 peers and no traffic.
  The WIDE RAM rows that `ram_census_pins.json` pins (`bench_conn_ram`) take its value, band
  and mode from there; the others (a remote subscription's bytes and blocks per link kind,
  what a peer keeps after a 16 KiB frame) are measured rows read from the `bench_conn_ram`
  transcript.
- **MID** (ESP32-C6) rows are static counts read from the code, with the reading in `basis`.

Every row also carries its goal from #2136 (`null`: the spec gives no number, the row holds)
and the change that last moved it (`moved_by`).

[`counted-ledger.yml`](../../.github/workflows/counted-ledger.yml) runs on every PR:

- `counted_ledger.py diff --base <base>`: a pin may not rise without a new `waiver`, may not
  move without a new `moved_by`, and may not disappear. For a MID row this is the gate.
- `counted_ledger.py gate --mode fail`: a measured row past its pin fails, and so does a row
  below it (re-pin it: `counted_ledger.py pins --raw <peer transcript> --conn-raw <conn
  transcript> --write`, then name the change in `moved_by`). A run on another toolchain only
  warns. The RAM rows that `ram_census_pins.json` pins are gated in its activation block's
  mode, which reads `fail` since #2827, so they fail like the measured RAM rows pinned in the
  ledger. The census's own ratchet in `perf-local.yml` runs after the merge and stays warn.

[`perf-local.yml`](../../.github/workflows/perf-local.yml) banks one point per row on every
merge to main (`counted_ledger.py emit`), and the perf page's ledger chapter is generated
from the pins and that history (`counted_ledger.py render`).

The relay rows are paced (one frame in flight), so every receive reads one whole frame and a
count does not depend on how the kernel batched bytes. That is why the WS copy rows read
lower than the peer-cost study's: there, the stream buffer sometimes held a second frame's
tail when it compacted.

### The perf gate's verdict tiers (#1251)

`perf_gate.py` makes the **same** comparison wherever it runs — same points, same
thresholds, same interleaved A/B rules. What the caller declares is whether a breached
ratchet may **stop the job**:

| tier | a breached ratchet | declared by |
| --- | --- | --- |
| `--tier blocking` | fails the job (exit 1) | `perf.yml` → `gate-pr`, the per-PR gate |
| `--tier advisory` | printed, annotated `::warning::`, exit 0 | `perf.yml` → `ratchet`: one replica per main push, three nightly |

Since #2433 both run on the pinned bench host's CPUs (`bench-local`, `BENCH_CPU`); no perf
comparison runs on a GitHub-hosted runner. The tiers are what still tells the two apart.
The ratchet runs one replica per push to main and three in the
nightly schedule, one at a time (`max-parallel: 1`). The history records the push's single
replica, so a `dev/bench` point is one repeat on that host, and the series shows a level
shift at the commit that moved it off hosted runners.

This lived in a `perf.yml` comment for its whole life before #1251, and the gate had no
tier concept at all — so "the pinned host blocks, the GitHub runners warn" described a
mechanism that did not exist, and a policy that cannot be violated cannot be obeyed either.

**The tier is not a threshold.** An advisory run reports exactly what a blocking run would
have said; it must never quietly measure something weaker, or the two tiers stop being
comparable and the advisory output stops being worth reading.

**Why the ratchet replicas are advisory.** Three replicas each rendered an independent
blocking verdict, so any one of them could red `main` alone — stronger than the ruled
policy, and the shape behind a CI failure later traced to the runner environment rather
than to any commit (#1261). The replicas were then three hosted VMs; they are now repeats
on the pinned host, and the reasoning holds for repeats as it did for VMs. A push now runs
one replica: it reports its verdict, with the `::warning::` on a breach, and decides nothing
alone. The ruled escalation applies to the nightly's three. The ruled escalation is **2-of-3 agreement**, which needs an
aggregation job the matrix does not have yet; until it exists a replica *reports*. Nothing
is lost pre-merge: `gate-pr` already gated that commit against the same `main` baseline,
blocking, before it could land.

**The default is `advisory`.** A forgotten flag then under-enforces *loudly* — the breach
is still printed and still annotated — rather than false-failing on a machine whose noise
floor the bar was never calibrated against, which is what an unpinned laptop is. That is
only safe because every CI invocation names its tier and `test_perf_gate.py`'s
`WorkflowsDeclareTheirTier` reds the build if one does not.

**A flagged sample cannot fail a PR.** `--sample-note` takes `host_guard.py bracket`'s
verdict for the sample this run is about; if the sample is flagged `CONTAMINATED`, the
blocking tier refuses to render a verdict on it and downgrades to advisory. That is the
consumer half of the guard's rule — a suspect sample is flagged, never deleted, and the
flag only means something if the gating consumer stops believing it. The predicate is
imported from `host_guard.py`, not re-derived, so writer and reader cannot drift apart.

**`perf-local.yml` runs no comparison gate.** It records the absolute trend and invokes
`perf_gate.py` nowhere. The comparisons that do run on the pinned host come from `perf.yml`:
`gate-pr` (blocking) and `ratchet` (advisory). The `--sample-note` seam that would let a
`host_guard.py` verdict gate the trend exists and is tested; no step in `perf-local.yml`
uses it.

### The banked series' own validity (#1301)

`host_guard.py` guards the conditions **one sample** is taken under. `store_guard.py`
guards the **series** those samples form, which is where the #1173 investigation found
the last two ways a regression hides. Both run out of `perf-local.yml`; neither measures
anything, so both are fully testable off a fixture store (`test_store_guard.py`).

```sh
python3 cpp/bench/store_guard.py density   --data data.js --shas-file main.txt --max-gap 8
python3 cpp/bench/store_guard.py drift     --data data.js --window 20 --threshold 15
python3 cpp/bench/store_guard.py toolchain --data data.js
```

**A gap is a measurement defect, and the guarantee bounds it.** Push-to-`main` behind a
`paths:` filter publishes nothing when the run does not happen — filtered out, failed,
skipped by the quiescence guard, or cancelled while *queued* (GitHub keeps one queued run
per concurrency group, and `cancel-in-progress: false` protects only in-progress ones).
Sixteen consecutive merges once banked nothing, which is how the compact-forward +41 %
step became a range rather than a commit. A daily `schedule:` now asks `density` how far
the store lags the bench-relevant history of `main` and measures HEAD when the gap exceeds
**8** merges. What is guaranteed is the **bound on the gap**, not a point per commit: any
regression range stays narrow enough to bisect in three builds.

**A contaminated point is not coverage.** The gap is counted in *trusted* points only. A
sample the A/A pair flagged records what the machine was doing, not what the code cost, so
letting it close the gap would satisfy the guarantee with exactly the points it exists to
distrust — and a density guarantee that raised the sample count while lowering the trust
per sample would buy nothing.

**The rolling comparator sees the staircase the 115 % bar sleeps through.**
benchmark-action compares each point with the one immediately before it, so five merges of
+4 % never trip a 15 % step and the series ends 22 % slower with no alert raised. `drift`
compares the newest trusted point with the **best** of the last 20 trusted points — the
estimator [`docs/methodology.md`](../../docs/methodology.md) makes normative, because
contamination is one-sided across points of a fixed-host series for the same reason it is
across rounds of one measurement. Its output prints both figures side by side, so a
staircase reads as a large baseline delta beside a small point-to-point one.

**A best-of-window baseline is a floor, so a breach must clear the whole range.** Measured
against the best alone, ordinary run-to-run spread breaches 15 % constantly: on the real
store, **59** metrics do, and an alert that fires on nothing trains the reader to ignore
it. Requiring the point to fall outside the window's entire `[min..max]` — the same
disjoint-ranges criterion an A/B must satisfy before it may be believed — leaves **2**.
A step-change therefore alerts **once** and then stops, because the step is inside the
range it established.

**Warn-only, and proved live every run.** The drift leg never fails the job; the hard
verdicts stay with `perf.yml`'s interleaved gates. A warn-only comparator is invisible when
it is right and equally invisible when it is broken, so — as with the RAM ratchet above —
each run doctors the newest point by half a step in the *worse* direction for that suite's
sign and fails if no warning comes out.

**The compiler stamp finally has a reader.** `host_guard.py stamp --compiler` has written
the toolchain onto every point since #1301's item 3; `toolchain` reads it back, prints
every recorded transition and how many points predate the stamp, and `drift` marks any
alert whose baseline window crosses a bump as not attributable to code.

### `bench_rx_source_topology` — where a bounded RX source may sit (ADR-0067 §3)

```sh
cmake --build cpp/bench/build --target bench_rx_source_topology -j
./cpp/bench/build/bench_rx_source_topology   # RESULT mode=rx_source_<topology>, fanout=T threads
```

ADR-0067 §3 rules that a `pool_source_t` on a per-frame path is owned by **one** thread.
This bench is the evidence for that rule at the seam it governs: T receive threads each
drive a multi-link rope through their own inbound child to their own egress sink — so the
source is the only object two threads can contend on — under three wirings. The two pool
configurations are given **equal total slab**, so what is compared is topology, not budget.

The signature to look for is the shared pool's per-thread rate collapsing while the heap
and the per-child pool both scale. On a 12-core / 24-thread host the shared pool falls to
**~1/67** of its own single-thread rate by T=24 (244 ns → 16.4 µs per forward) while
per-child tracks the heap within run-to-run spread. Peak slab is reported on stderr:
**128 B per child, one size class**, independent of T.

Diagnostic, **not** a `perf.yml` gate, for the same reason as the two storms above. Run it
at least three times before drawing a conclusion — a single run of this workload showed a
27 % single-thread pool win that three runs deleted.

It measures **one** seam. The whole-node instrument — four allocation channels, four arms,
rounds, a carried A/A null and a memory column — is
[`bench_store_sweep`](#bench_store_sweep--the-adr-0079-per-configuration-store-sweep-941)
below. The two are not rivals: this one isolates the router's `rx` seam, that one composes
the node the seam sits in.

### `bench_store_sweep` — the ADR-0079 per-configuration store sweep (#941)

```sh
cmake -S cpp/bench -B cpp/bench/build -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/bench/build --target bench_store_sweep bench_store_escape -j
python3 cpp/bench/host_guard.py wait --timeout 900
bash cpp/bench/run_store_sweep.sh cpp/bench/build 13 2 > /tmp/store.tsv
python3 cpp/bench/collate_store_sweep.py /tmp/store.tsv

# The CI scope: the two DETERMINISTIC columns only, ~4 s, safe to pin to one CPU.
STORE_SWEEP_SCOPE=deterministic bash cpp/bench/run_store_sweep.sh cpp/bench/build 13 2 > /tmp/det.tsv
python3 cpp/bench/store_sweep_gate.py gate --sweep-raw /tmp/det.tsv \
  --pins cpp/bench/store_sweep_pins.json --mode fail
```

ADR-0079 §Verification commissions "a three-configuration sweep (WIDE / MID / NARROW) over the
same workload, reporting per config: alloc hot-path latency, fan-out throughput at increasing
thread counts, and peak resident / store high-water-mark". This is that instrument, and #873's
substrate train names it as the acceptance gate each family car should have been read against.

**Four arms, not three** — the baseline is the point:

| arm | graph `mr` | graph `ctl` | router `link_src`/`rx` | transport egress |
| --- | --- | --- | --- | --- |
| `H-baseline` | `std::pmr::get_default_resource()` | `heap_source()` | `heap_source()` | `heap_source()` |
| `WIDE` | one slab (via #1401's pmr adapter) | the one slab | the one slab | the one slab |
| `MID` | graph store | graph store | net store | net store |
| `NARROW` | graph store | graph store | **per-child** store | **per-link** store |

Total slab **bytes** are held equal across WIDE / MID / NARROW (`bench_rx_source_topology`'s
rule), so what is compared is topology, not budget. `value_backend` stays `heap_backend()` in
every arm: ADR-0079 keeps need C (payload segments) separate on purpose, and varying it would
make the sweep measure two substrates at once.

The workload has three legs, timed separately so no channel can hide behind another —
`net-fwd` (a 4-link rope FWD forward hop: the router `rx` draw plus the base
`transport_t::send(iov)` gather, which reaches the **egress** store only because the sink
declines to override the gather form), `graph-write` (the `std::pmr` `mr` channel), and
`graph-read` (a composed subtree read, the `ctl` channel) — plus `full`, which is all three and
is what the throughput arm runs.

#### The honest limitation, stated before any number

`vertex_t` placement is **still** `std::make_unique<vertex_t>` on the global heap. That is
ADR-0079 **Stage 2** (#843, gated on #1285) and it has not landed. So the graph half of what
this sweep varies is **descent stacks and the `std::pmr` control-block channel only**, not
vertex placement — and the process-heap escape is consequently **non-zero in every arm**. That
number is the deliverable, not a defect in it: it is what "bounded node" currently delivers.

#### Two windows, and the rule that keeps them apart

`latency`, `hwm` and the escape census run under `taskset -c 2`. `throughput` runs
**unpinned**, because a 24-thread arm on one logical CPU measures the scheduler. They emit
under different RESULT tags and the collator renders them in separate tables with separate null
bands. Latency verdicts use the same-window A/A band (`collate_subscribe_index.py`'s rule);
throughput verdicts use the paired per-round sign test (`collate_pin.py`'s rule) — one sign
flip anywhere prints `indistinguishable`.

#### Non-vacuity — `calibrate`, in both binaries, exit non-zero

`bench_store_sweep calibrate` asserts each of the four channels is drawn from (`blocks > 0`) in
WIDE and each per-lane store in NARROW; a channel wired to a store nothing draws from is an arm
that silently measures nothing. `bench_store_escape calibrate` carries the half that needs the
`operator new` override: the escape canary (a `block_array_t` over `heap_source()` **must** be
seen to escape, or the override is blind), the disjointness canary (the counting decorator
serves from `std::aligned_alloc`, never `::operator new` — the #1402 defect), and a null arm
reading exactly 0. `run_store_sweep.sh` runs both before **and** after the transcript.

#### Measured, 2026-08-20, pinned host (31 CPUs), 13 rounds x 2 tags, g++ 13.3.0 `-O3`

Load average 5.11 before / 10.15 after — the "after" reading is taken immediately behind the
last **unpinned 24-thread** point and therefore includes the sweep's own load; the pinned
window's own A/A null is the certificate that matters, and it reads **0.87 %**. No orphaned
busy-loops; `host_guard.py wait` cleared at 5.47 against a 7.75 bar.

**Latency, best-of-rounds ns/op, null band 0.87 %:**

| leg | H-baseline | WIDE | MID | NARROW |
| --- | ---: | ---: | ---: | ---: |
| `net-fwd` | 242.73 | 240.47 (FASTER, marginal) | 233.44 (FASTER) | **220.39 (FASTER, −9.2 %)** |
| `graph-write` | 59.20 | 58.75 (within-null) | 58.44 (FASTER) | 58.50 (FASTER) |
| `graph-read` | 296.33 | 297.81 (within-null) | 295.15 (within-null) | 296.41 (within-null) |
| `full` | 715.94 | 719.38 (within-null) | 718.44 (within-null) | **707.81 (FASTER)** |

**Fan-out throughput, best-of-rounds ops/s per thread, unpinned:**

| leg | arm | T=1 | T=4 | T=8 | T=16 | T=24 | T=1→24 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `net-fwd` | H-baseline | 3,865,331 | 3,655,568 | 3,293,369 | 2,384,886 | 1,750,859 | 0.45x |
| `net-fwd` | WIDE | 3,550,139 | 606,367 | 214,020 | 60,962 | 43,697 | **0.01x** |
| `net-fwd` | MID | 3,538,013 | 744,588 | 200,382 | 55,272 | 43,585 | **0.01x** |
| `net-fwd` | NARROW | 4,353,219 | 3,951,587 | 3,443,077 | 2,750,488 | 2,002,368 | 0.46x |
| `full` | H-baseline | 1,303,295 | 1,095,874 | 970,905 | 629,604 | 486,689 | 0.37x |
| `full` | WIDE | 1,259,554 | 256,400 | 79,581 | 23,224 | 17,486 | 0.01x |
| `full` | MID | 1,259,121 | 373,375 | 165,867 | 41,178 | 29,562 | 0.02x |
| `full` | NARROW | 1,306,096 | 497,616 | 164,145 | 43,672 | 32,812 | 0.03x |

**Store high-water (`used()`), deterministic**, at T=24: WIDE **2,808 B** in one store, MID
**2,933 B** in two, NARROW **6,678 B** in 49 — so NARROW's measured per-store slack over WIDE
on this workload is **3,870 B**, or ~161 B per lane, with the per-lane stores at 128 B (rx) and
36 B (egress) each and one size class apiece. Zero overflow and zero refusals in every cell.
ADR-0079's ~14 KB NARROW-slack figure is an MCU-target estimate over a different channel set;
this is the first measured number of its kind and does not contradict it, it sits beside it.

**Process-heap escape**, per node: `build` 5,200 B live on H-baseline against 5,096 B on all
three injected arms — i.e. injecting the whole ADR-0079 substrate moves **104 bytes** of node
construction off the global heap, because vertex placement is Stage 2. `steady`, per 256
workload iterations: 5,376 allocations on H-baseline against 4,352 on each injected arm — the
four channels capture exactly **4 allocations per iteration**, which independently corroborates
the per-channel table (65 blocks over 64 iterations per channel). Peak transient 744 B in every
arm.

#### What this run says, including the parts that are not flattering

1. **NARROW is the only injected composition that survives a fan-out.** On the net leg it
   tracks the platform heap's scaling curve (0.46x vs 0.45x from T=1 to T=24) while being
   ~9 % faster per hop at T=1. The collator still prints `indistinguishable` at T=24 against
   the baseline, because the paired sign test flipped in at least one round — the rule is
   enforced rather than argued around.
2. **MID collapses just as hard as WIDE.** ADR-0079 §Considered-options rejects WIDE as the
   default on "the ×16.6 host contention" and keeps MID as the default. On this workload MID's
   net-plane store is a single `pool_source_t<sync_mutex_t>` shared by every receive thread, so
   it reproduces the ADR-0060-erratum-1 signature to within noise of WIDE: **0.01x** of its own
   single-thread rate by T=24, against a platform heap that scales. The ADR's own non-vacuity
   clause asks for "a deliberately mis-wired WIDE build ... must show the contention the
   MID/NARROW builds do not" — half of that is confirmed and half is contradicted, and the
   contradiction is the finding.
3. **No composition currently delivers a scalable whole node.** On the `full` leg every
   injected arm, NARROW included, falls to 0.01–0.03x of its single-thread rate, because the
   graph plane is one locked store in all three of them: ADR-0079's fan is a *net-plane* fan,
   and the per-vertex placement that would fan the graph plane is Stage 2.
4. **Nor a bounded one.** See the escape figures above.

None of that is an argument against the substrate — at T=1, the MCU shape ADR-0079 is written
for, every injected arm is at least as fast as the heap and NARROW is measurably faster. It is
an argument about what the *composition default* buys on a many-core host, and it is now
argued from CI-reproducible numbers rather than from memory, which is what §Verification asked
for.

#### Which columns are gated, and which can never be (#1428)

ADR-0079 §Verification asks for "a standing bench so a regression in any configuration is
visible, and so a future change to the composition default is argued from CI numbers, not
memory". The sweep landed diagnostic-only, which satisfied that partially; `perf-local.yml`
now banks its **deterministic half**, and only that half.

| column | tag | where it lands |
| --- | --- | --- |
| store `used()` per (arm, T) | `RESULT_STORE_HWM` | **banked** as a series **and** pinned — fails above each cell's `ceiling`, today's measurement owed to #3156 (attribute and reduce store occupancy growth); `value` is the target, `cpp/bench/store_sweep_pins.json` |
| store COUNT per (arm, T) | `RESULT_STORE_HWM` | **pinned exactly**, not trended (a constant series can never alert) |
| T=1 latency per (arm, leg) | `RESULT_STORE_LAT` | **banked** as a series; watched by `store_guard.py drift`, never pinned. **Gated per PR** on the NARROW and WIDE arms, p50 of each leg, as `store-lat-<arm>-<leg>/32/1/1` POINTS in `perf_gate.py` ([#1869](https://github.com/avatarsd-llc/libtracer/issues/1869)) |
| fan-out throughput, T ≥ 2 | `RESULT_STORE_TPUT` | **never gated** |
| process-heap escape | `RESULT_STORE_ESCAPE` | **never gated** |

**Why those two are excluded, in measurements rather than in taste.** The unpinned
throughput window's own A/A null in the #941 banked run read **58.9 %** (the pinned window's
read 0.87 % in the same run — the difference IS the exclusion), and standing
in-tree practice is that thread-contention benches are DIAGNOSTIC-not-gated
(`bench_rx_source_topology` and `bench_fanout_clone_storm` both
decline the gate on that ground). `cpp/bench/ram_census_pins.json` records a `tcp-server hw_peak`
moving **66 %** across runs and ~41 KB within one, which is why `ram_census.py` already keeps
high-water columns out of its pins. A gate over either would be a flaky red, and a flaky red
teaches everyone to ignore the gate.

The exclusion is a **mechanism**, not a sentence: `STORE_SWEEP_SCOPE=deterministic` does not
run those two arms at all, `store_sweep_gate.py` **fails** on a pin naming either column
(`test_store_sweep_gate.py` pins both directions), and every excluded row it does read is
counted and announced as dropped in the CI log.

**Why the occupancy is pinned and the latency is not.** Occupancy came back byte-identical
across **eight** invocations on 2026-08-20 — five at a 1-minute load average of **32.7** and
three at **4.2–4.9** — so it is not merely quiet, it is deterministic by construction, and its
band is **0 B**. The latency cell's best-of-13-rounds figure moved up to **1.19 %** across
three consecutive windows with a same-window A/A null of **1.30 / 1.46 / 2.03 %**; an exact
pin on a column with a ~1–2 % floor would red on the host rather than on the code, so it is
banked and left to the rolling best-of-window comparator this repo already owns.

**The gate has been watched failing.** A gate nobody has seen go red is not a gate. Adding
one `std::size_t` to the composed read's collect-stack element (`work_t` in
`cpp/core/src/graph.cpp`, the `block_array_t` over the injected `ctl_`) widened that channel's
block from 128 B to 192 B, and the ratchet reddened on **all 18** occupancy pins —
`+64 B` on MID and NARROW, `+192 B` on WIDE, whose single shared store retains a whole extra
free-list class — exiting **1** under `--mode fail` and **0-with-`::warning::`** under the
shipped `--mode warn`. Reverted; the clean tree passes in `--mode fail`. The workflow's own
negative control (a pin file doctored 64 B low) was run against a clean transcript and
produced its 18 annotations, so the invisible warn path is proven live on every run rather
than at authoring time only.

Two knobs that did **not** move it are worth recording, because they say what the column
prices: widening the VALUE payload (`kValueBytes` 32 → 48) and widening the rope
(`kRopeLinks` 4 → 6, which moved the `net-fwd` latency cell from ~248 ns to ~485 ns) both
left every occupancy pin byte-identical. Payload bytes come from `value_backend`, which
ADR-0079 holds outside this substrate on purpose, and the gather draws one fixed-class block
whatever the iov width. This column prices what the node ASKS the store for, not how much
work it does — the T-sweep and the latency cell are the columns that see the second thing.

**Warn-first, with the next step pre-declared.** The ratchet ships `--mode warn` on
`cpp/bench/ram_census_pins.json`'s precedent, and the criterion for flipping it lives in the pin
file next to the pins it governs. So does the one growth already priced: ADR-0079 **Stage 2**
(#843, gated on #1285) moves vertex placement onto the injected store, and every `used_total`
pin will step up by the vertex population's worth. The answer there is a re-pin from a fresh
transcript (`--emit-pins`), quoted in that PR — never a widened band.

### `bench_pin_net` — RFC-0022 §6 receive-pool occupancy (#760)

```bash
cmake -S cpp/bench -B cpp/bench/build -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/bench/build --target bench_pin_net -j
python3 cpp/bench/host_guard.py wait
# sub <port> <hint> <payload> <slot> <slots> <window_ms> <V> <label>; pub <port> <payload> <count> <V>
# four arms rotated every round; B2-null is the in-band A/A null collate_pin.py needs
bash -c 'for P in 512 64; do port=47300
  for r in $(seq 0 11); do for V in 1 8 24 32 48; do
    arms=(B-copy:2 B2-null:2 D-default:0 C-share:1)
    for j in 0 1 2 3; do IFS=: read -r L K <<<"${arms[$(((r+j)%4))]}"; port=$((port+2))
      cpp/bench/build/bench_pin_net sub $port $K $P 1024 24 6000 $V $L & sleep 0.25
      cpp/bench/build/bench_pin_net pub $port $P 200000 $V >/dev/null; wait
    done; done; done > /tmp/pinnet-$P.tsv
done'
python3 cpp/bench/collate_pin.py /tmp/pinnet-512.tsv /tmp/pinnet-64.tsv
```

RFC-0022 §6 recorded a hazard it declared out of scope: pinning refcounts the **inbound receive**
segment, so a long-held value holds a receive buffer for as long as it lives, and on a small fixed
pool that is receive capacity gone for the value's lifetime. #760 is that hazard, and the
maintainer ruling gated its fix — copy-on-retain — on this measurement: build the relocate-on-
retain mechanism **iff** realistic workloads starve the pool *even under* the sentinel posture the
library ships.

**Geometry is taken, not invented.** `slot = 1024`, `slots = 24` are the ESP32-C6 profile's own RX
pool constants (`cpp/platform/esp-idf/examples/pin_bench/main/app_main.cpp`, `kSlotBytes`/`kSlots`
— "deliberately small: that is §6's premise"). `pool_t` carves 29 slots from the slab the bench
sizes from them, which is the `pool slots` column. **The vertex count is the RAM axis**: one
STORED_VALUE vertex holds one value, so pinning it holds one slot however large the segment; the
held quantity is `live pinned values × segment_bytes`. `VERTEX_SET` therefore spans the slot count
— below it the pool absorbs the borrow, above it the transport must refuse datagrams.

#### The A/A null, quoted first

`collate_pin.py`'s paired sign test covers only the **store-leg** table; `RESULT_PINNET` carries no
round index, so the net table is unpaired min/med/max and per-round pairing is unavailable on this
leg. The null is therefore an **in-band duplicate arm**: `B2-null` is byte-for-byte `B-sentinel`
(same `K = 0`, same binary, same pool, same transport) rotated through the same interleave, and the
`B-sentinel`-vs-`B2-null` spread per cell *is* the instrument's null.

| verts | payload B | `B-sentinel` med d/s | `B2-null` med d/s | spread | free-slot floor S/N | rx drops S/N |
| ---: | ---: | ---: | ---: | ---: | :---: | :---: |
| 1 | 64 | 107 946 | 106 312 | −1.5 % | 28 / 28 | 0 / 0 |
| 1 | 512 | 103 556 | 98 894 | −4.5 % | 28 / 28 | 0 / 0 |
| 8 | 64 | 108 776 | 109 240 | +0.4 % | 28 / 28 | 0 / 0 |
| 8 | 512 | 109 974 | 101 688 | −7.5 % | 28 / 28 | 0 / 0 |
| 24 | 64 | 99 658 | 105 824 | +6.2 % | 28 / 28 | 0 / 0 |
| 24 | 512 | 109 676 | 99 746 | **−9.1 %** | 28 / 28 | 0 / 0 |
| 32 | 64 | 107 600 | 108 032 | +0.4 % | 28 / 28 | 0 / 0 |
| 32 | 512 | 107 430 | 108 952 | +1.4 % | 28 / 28 | 0 / 0 |
| 48 | 64 | 106 818 | 104 694 | −2.0 % | 28 / 28 | 0 / 0 |
| 48 | 512 | 110 430 | 104 212 | −5.6 % | 28 / 28 | 0 / 0 |

So: **±9.1 % on delivered throughput; exactly 0 on the free-slot floor and 0 on rx drops.** No
throughput delta narrower than 9.1 % may be quoted off this instrument. The RAM axis, by contrast,
has a null of *zero* — twenty identical cells, floor 28 and drops 0 in every one — which is what
makes it the discriminating axis rather than the throughput column.

#### What the run says

12 interleaved rounds × 5 vertex counts × 7 arms × 2 payloads = 840 process pairs, 60 balanced
cells per arm, on a quiescent host (`host_guard.py wait`: load 0.77–1.35 against a bar of 7.75 on
31 CPUs; no orphaned busy-loops).

| leg | arm(s) | result |
| --- | --- | --- |
| **1 — does the shipped posture starve?** | `B-sentinel`, `K = kPinNever` | **No.** Free-slot floor **28 / 29** and **zero** rx drops at *every* vertex count to 48, both payloads; ~100 k deliveries/s throughout. `pins = 0`, so no RX slot is ever retained by a stored value — the ADR-0041 one-copy trailer-sliced store branch, by construction. |
| **2 — can the instrument redden?** | `C-pin-always`, `D16`, `D2`/`D4`/`D8` @ 512 B | **Yes, violently.** All report `pins > 0`. Floor decays 28 → 27 (1 vertex) → 20 (8) → **4** (24) → **0** (32 and 48), and at 32 vertices delivery collapses from ~107 k/s to **72/s** with **~10⁶** dropped datagrams. |
| **3 — is the ratio bound the remedy?** | the `D` sweep at fixed payload | **No.** At 512 B *every* `K` that pins — 2, 4, 8, 16, ∞ — produces the identical collapse (floor 0, ~10⁶ drops, 348 delivered over 12 rounds) at 32 and 48 vertices. Exactly RFC-0022 Amendment 2: "every `K` that pins the deployed workload collapses the pool identically". |

The 64 B rows make the predicate legible on their own: `payload × K ≥ segment` means a 64 B payload
needs `K ≥ 16` at a 1 KiB slot, so `D2`/`D4`/`D8` **never pin** there and track the sentinel exactly
(floor 28, zero drops) while `D16` collapses with the rest. `K` is doing precisely what RFC-0022
§3.D says it does — bounding waste *per value* — and precisely nothing about the *number* of
retained values, which is the quantity that empties the pool.

The collapsed cells are worth reading exactly: **348 delivered over 12 rounds is 29 per round, the
pool's whole capacity.** The pool fills once, every slot is borrowed by a live pinned value, and
the transport never receives again — not degraded throughput, a **latched** dead node. That is the
failure mode #760 named, reproduced at the C6 geometry, and it is why the borrow is documented as
an occupancy budget rather than as a performance trade.

**Verdict: the gate PASSES on the sentinel arm, so copy-on-retain is NOT built.** The shipped
posture (then `config_t::kPinPayloadRatio = kPinNever` on both targets; since RFC-0028 slice 5 the
copy-or-share threshold `config_t::kShareThresholdBytes`, which the ESP-IDF component bound to
`SIZE_MAX`, copy always; since RFC-0022 Amendment 3, #2143, a trait of the block source plus a
per-vertex `share_hint`, with receive blocks drawn at the frame's exact length) already bounds occupancy, and
the deliverable is the borrow contract in the docs — see
[02 §"The pin is a BORROW, and the application owns the budget"](../../docs/reference/02-graph-model.md).
The failing arms are the evidence for the class guidance, not a defect: they are what a deployment
that sets a non-sentinel `K` on a retain-heavy NARROW node is buying.

#### Two properties of the runner worth knowing

**Reachability is measured as an OUTCOME.** The `pins`/`copies` columns come from segment-pointer
identity between the stored value and the segments `recording_pool_t` handed out — available with
or without the decision-site counters (armed by `kInstrumentCounters`, the
`-DLIBTRACER_INSTRUMENT_COUNTERS=ON` preset; the old `LIBTRACER_PIN_INSTRUMENT` switch was folded
into it in #1722). An arm that intends to pin and reports zero pins **invalidates its own row**;
that check is not optional, and a Leg-1 pass proves nothing without it.

**Bind failures are retried, not fatal.** A full sweep burns two UDP ports per pair and wraps the
port window several times, so it will eventually land on a port the kernel has not released. That
used to abort the sweep mid-round under `set -e` — and because the arms are interleaved, a
truncated transcript is also an **unbalanced** one. `run_cell` now retries on the next port (five
consecutive failures still stops the run loudly) and checks *both* ends, since a publisher that
failed to bind would otherwise leave the subscriber to emit a zero-delivery row that reads as
starvation but is a bind error.

### `bench_subscribe_index` — link-identity interning (#1266)

```
cmake -S cpp/bench -B cpp/bench/build -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/bench/build --target bench_subscribe_index -j
python3 cpp/bench/host_guard.py wait --timeout 900
bash cpp/bench/run_subscribe_index.sh cpp/bench/build 13 2 > /tmp/sidx.tsv
python3 cpp/bench/collate_subscribe_index.py /tmp/sidx.tsv
```

`graph_t::index_link_vertex` used to key the per-link departure index by the link's NAME: a
hash, a map find, and a `std::pmr::string` key copy on a miss, all under `link_index_mutex_`.
#1266 asked whether keying it by an interned token instead is worth doing. Two attempts
stalled for want of an instrument — #1290 measured an interned probe table with a
purpose-built variant that was then discarded, and #1366 recorded *"Measurement: not taken.
No checked-in A/B harness for the subscribe path exists."*

**Five index arms in ONE binary**, because this host's cross-build layout sensitivity runs to
+9.8 % on an untouched leg (below) — larger than part of the effect being hunted, so a
two-build A/B could not resolve it:

| arm | what it is |
| --- | --- |
| `S-sentinel` | the driver loop with no index operation — the control every delta is taken against |
| `idx-string` | the HISTORICAL baseline: the string-keyed map the index was before #1417, transcribed line-for-line from that revision. Every saving below is quoted against this column |
| `idx-token` | interning with the token **already in hand**: no hash, no map, no key copy, and **no key stored at all** |
| `idx-token-intern` | the **graph-only re-key**: the name still arrives as a `string_view`, so the hash is still paid and the token vector is paid on top |
| `idx-token-carry` | **what ships** (#1417): one dense slot vector with the name stored INSIDE the slot, and the token obtained through an indirect call to a supplier modelling both router tiers |
| `sub-wire` | the live `graph_t::subscribe_wire`, for proportion — never compared to the control |

`idx-token` deliberately charges **nothing** for obtaining the token and stores **no name at
all**, so `idx-string − idx-token` is the **ceiling** on what interning could ever save, not
an estimate of it. The shipped index cannot be that shape: the NAME door is load-bearing
(`link_down(name)` and `evict_link_edges(name)` enter by name, and
`cpp/core/tests/edge_eviction_test.cpp` calls
`link_edge_candidates("cli")` on a bare `graph_t` with no router and no token), and a dense
vector PLUS a name→token map is byte-for-byte `idx-token-intern` — *worse* than the map it
replaces. `idx-token-carry` is the forecast: it stores the name exactly once, in the slot, and
it pays for the token.

`idx-token-carry` charges the carry's real per-subscribe price inside the timed window — an
**indirect call** to a supplier that models both tiers (FLAT: one relaxed atomic load off a
`child_rx_ctx_t`-shaped struct; BUS: a direct-mapped lookup by `peer_handle_t::index` with a
tag compare and a miss branch, because an announce-census bus never announces and its peers
must be minted lazily) plus the token validation, which includes the **name compare** that
makes a wrong token harmless rather than merely unlikely.

A fourth table, `RESULT_SIDX_DOOR` (`--door`), reports what the **name door** costs in each
shape. That is the half of the trade that got slower — a hash-and-find per SUBSCRIBE becomes a
linear scan per PEER HANGUP — and it is reported rather than gated, because a curve showing
only the half that improved would be advocacy.

#### The faithfulness oracle — why the transcription can be trusted

A `graph_t` draws **nothing** from its injected `std::pmr::memory_resource` during
construction or vertex registration (measured: 0 bytes, 0 allocations after a ctor plus eight
`register_vertex` calls — vertex storage comes from the `ctl` block source and the global
heap). In this workload the counted arena therefore sees exactly one structure: `link_index_`
itself. So the live arm's byte count **is** the shipped index's byte count, and `--calibrate`
asserts on every invocation that the arm claiming to be **today's** shape reproduces it
**byte-for-byte and allocation-for-allocation** at 4, 8 and 65 links. A transcription that
drifts from the code it claims to transcribe fails the run rather than quietly mis-reporting
it.

Which arm is under oath moved with the shipped index. Before #1417 it was `idx-string`, at
746 B / 23 allocs, 1388 / 45 and 11467 / 361; it is now `idx-token-carry`, at **512 / 20,
1024 / 40 and 8320 / 325**. `idx-string` is retained as the historical baseline so the two
shapes can be compared under one binary's layout.

#### What the harness can and cannot resolve

It **can** price the index operation itself to well under a nanosecond, separate the lookup
from the list maintenance and the mutex, and report bytes at rest on the same axis.

It **cannot** answer whether the carry is affordable. It measures what a carried token would
be worth *at the index*; the cost of minting one per admitted link and threading it through
the router's per-link state is a different measurement against different code.

It also does **not** measure a name-digest probe table. #1290 built one and recorded the
hazard: real link names share long prefixes (`p0`, `p1`, …, `192.168.4.N:PORT`), so a digest
that folds the tail without mixing strands the entropy and degrades the table to a full scan.
The link names this bench generates carry that prefix structure deliberately, so any future
probe-table arm added here is measured against names that can expose it.

#### The estimator, and the two calibration rules it rests on

Best-of-rounds on the per-round p50, never median (`docs/methodology.md`). The batch is sized
by **window** (`calibrate_batch_for_window`), never by plateau: the plateau rule compares two
timed quantities, so the machine votes on which batch is latched, and `bench_common.hpp`
records same-binary A/A differences of up to ~8 % from nothing but that lottery — which would
eat the entire effect. Arms rotate their order every round inside one process, on the
`run_pin_ratio.sh` template.

The **A/A null is carried in the run**, not quoted from history: each round executes the same
binary twice under tags `A` and `B`, ABBA-interleaved, and the collator takes the widest
per-cell excursion as the band. Any delta below it prints `within-null`.

#### Measured, 2026-08-20, pinned host, `taskset -c 2`, 13 rounds x 2 tags

Load average 6.87 before / 5.34 after; no orphaned busy-loops; no `perf-local` run queued.
Null band **0.89 %**. **Four** independent windows were taken across two source revisions and
a `clang-format` reflow, and every one reproduced the table below to ~0.2 % — which also says
the in-binary comparison is insensitive to the layout term that defeats a cross-build one.

The window quoted here was taken while the host's 5-minute load average was still decaying
from 17.9, and it is quoted anyway **because its own A/A null certifies it**: at 0.89 % it is
tighter than a window taken at load 0.82 (2.23 %). That is the point of carrying the null in
the run rather than asserting quiescence from `uptime` — the instrument, not the operator,
decides whether the window was clean.

ns per index operation, best-of-rounds, at 8 vertices:

| links | sentinel | `idx-string` | `idx-token` | `idx-token-intern` | ceiling | verdict | graph-only | verdict | whole subscribe |
| ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: | --- | ---: |
| 4 | 3.39 | 13.74 (+10.35) | 5.82 (+2.43) | 13.78 (+10.39) | +7.92 | FASTER | −0.04 | within-null | 389 |
| 8 | 3.39 | 14.77 (+11.38) | 5.82 (+2.42) | 14.80 (+11.41) | +8.95 | FASTER | −0.03 | within-null | 471 |
| 16 | 3.39 | 16.05 (+12.65) | 5.83 (+2.43) | 16.09 (+12.70) | +10.22 | FASTER | −0.04 | within-null | 788 |
| 32 | 3.39 | 15.44 (+12.05) | 5.82 (+2.42) | 15.61 (+12.22) | +9.63 | FASTER | −0.17 | **SLOWER** | 1417 |
| 65 | 3.39 | 16.70 (+13.31) | 5.81 (+2.42) | 16.79 (+13.39) | +10.89 | FASTER | −0.08 | within-null | 2378 |

At 32 vertices: ceiling +8.36 → +11.12 ns, graph-only `within-null` at all five points
(−0.04 … +0.10).

Note the graph-only column: `within-null` at nine of the ten cells and **SLOWER** at the
tenth. It never wins anywhere. Parenthesised figures are net of the control.

Note also that `idx-token` is **flat in link count** — 5.82 ns at 4 links, 5.81 ns at 65 —
while both name-keyed arms climb ~21 % across the sweep. That flatness states the interning
result structurally rather than statistically: a vector subscript does not care how many links
exist, and a hash over a set of long-shared-prefix names does.

Bytes at rest, 8 vertices — and these are the SHIPPED index's bytes, per the oracle above:

| links | `idx-string` | `idx-token` | `idx-token-intern` |
| ---: | ---: | ---: | ---: |
| 4 | 746 | 416 | 778 |
| 65 | 11467 | 6760 | 11987 |
| **per link** | **175.8 B** | **104.0 B** | **183.8 B** |

**Three findings.**

1. **A carried token is worth having.** It removes 7.9–11.1 ns of a 13.7–17.9 ns operation —
   77 % of the index's cost net of the control at 4 links, 82 % at 65 — and 41 % of its bytes,
   at every one of the ten cells, far outside the null band.
2. **A graph-only re-key is worth nothing.** `idx-token-intern` is `within-null` at nine of the
   ten cells and measurably **SLOWER** at the tenth, negative-signed at eight, and it wins
   nowhere: the hash does not go away, the token vector is paid on top, and the footprint goes
   **up** (175.8 → 183.8 B/link). The saving is entirely in the carry, not in the keying.
3. **Read against a whole subscribe, the latency win is small.** `subscribe_wire` costs
   389 ns at 4 links and 2378 ns at 65, so the ceiling is **2.0 % of a subscribe at 4 links
   falling to 0.46 % at 65** — the whole-subscribe cost grows ~6x across the sweep while the
   index saving grows ~1.4x. The RAM figure, not the latency figure, is what this change is
   worth on a user-pinned arena.

   That ~6x is itself worth recording: it is not the index (whose whole contribution is
   ~13 ns). It is a larger effect than the one #1266 is about, and it is
   [explained below](#where-the-whole-subscribe-growth-goes-1436).

Diagnostic, **not** a `perf.yml` gate: the arms are four spellings in one binary, not two
builds, and nothing here is banked to the perf store.

#### Where the whole-subscribe growth goes (#1436)

The `sub-wire` column above grows ~6x across the sweep and the table alone does not say why —
which is what #1436 asked. It is **not** the index, **not** the TLV decode, **not** the ACL
gate and **not** the RFC-0005 listener bubble. It is `vertex_t::try_publish_edges`, and the
axis it grows on is not the link count as such but **the number of subscriber edges already
live on the vertex being subscribed to**.

That distinction is the first thing the sweep itself proves. `sub-wire` is measured at 8 and
at 32 vertices with the link count held against both, and the two columns agree to ~5 % at
every point (2461 ns vs 2676 ns at 65 links). Four times the vertices, four times the edges in
the graph, no change. What *does* change is that one pass installs one edge per (link, vertex)
pair, so a vertex ends the pass holding `links` edges — and each admission is charged for the
ones already there.

**How it was measured.** Two instruments, because they answer different halves.
`valgrind --tool=callgrind --collect-atstart=no --toggle-collect='*run_cell*'` gives exact,
deterministic, host-noise-free instruction attribution, and the toggle collects the latency
path only — `calibrate` and `--ram` never reach `run_cell`, so the calibration pass executes
uncounted. `--links=` / `--verts=` restrict the run to one grid cell so the three profiles are
of one cell each rather than of the whole sweep. `perf record -e cycles:u` then cross-checks
that the instruction attribution is also the *cycle* attribution, which matters here because
the term under suspicion is allocator traffic and instruction counts flatter it.

```sh
# the curve, one cell at a time (390 / 798 / 2461 ns p50 at 4 / 16 / 65 links, 8 vertices)
taskset -c 2 ./cpp/bench/build/bench_subscribe_index --arms=sub-wire --links=65 --verts=8 --rounds=3

# who it is, exactly
valgrind --tool=callgrind --collect-atstart=no --toggle-collect='*run_cell*' \
  --callgrind-out-file=cg.65 \
  ./cpp/bench/build/bench_subscribe_index --arms=sub-wire --links=65 --verts=8 --rounds=1
callgrind_annotate --inclusive=yes --tree=both cg.65

# and that it is cycles, not just instructions
taskset -c 2 perf record -F 4999 -e cycles:u -- \
  ./cpp/bench/build/bench_subscribe_index --arms=sub-wire --links=65 --verts=8 --rounds=20
```

`--links=` / `--verts=` refuse a value that is not on the swept axis rather than inventing an
off-curve cell, and they leave the default sweep — the one `run_subscribe_index.sh` drives —
untouched. `run_cell` is `[[gnu::noinline]]` for the same reason the toggle names it: at `-O3`
it was inlined into `main`, and the first profiling attempt collected zero events.

Callgrind, instructions retired per subscribe, 8 vertices, inclusive of callees, g++ 13.3.0
`-O3`, `e376ba78`:

| depth | node | @4 links | @16 | @65 | Δ(65−4) | share of Δ |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 0 | `graph_t::subscribe_wire` | 5 493 | 10 960 | 37 933 | +32 440 | 100 % |
| 1 | `graph_t::admit_subscriber` | 3 285 | 8 691 | 35 514 | +32 230 | 99.4 % |
| 2 | `vertex_t::add_edge` | 2 356 | 7 622 | 33 041 | +30 685 | **94.6 %** |
| 3 | `vertex_t::try_publish_edges` | 1 388 | 4 717 | 23 699 | +22 311 | **68.8 %** |
| 4 | — of it: `link` + `caller` string copies | 611 | 2 528 | 10 663 | +10 052 | 31.0 % |
| 4 | — of it: nothrow `operator new` (`pub_remote_t`) | 623 | 1 244 | 9 044 | +8 420 | 26.0 % |
| 3 | `scan_retired_edges` (the matching frees) | 565 | 2 093 | 8 572 | +8 008 | **24.7 %** |
| 2 | `graph_t::index_link_vertex` | 560 | 700 | 2 105 | +1 545 | 4.8 % |
| 1 | `tr::wire::decode` | 850 | 851 | 852 | +2 | 0.0 % |
| 1 | `parse_subscriber_tlv` | 351 | 376 | 474 | +123 | 0.4 % |
| 2 | `graph_t::acl_allows` | 28 | 28 | 28 | 0 | 0.0 % |
| 2 | `graph_t::notify_subscription` | 26 | 26 | 26 | 0 | 0.0 % |
| 2 | `bump_subtree_listeners` (RFC-0005) | 4 | 4 | 4 | 0 | 0.0 % |

`perf` agrees in cycles at 65 links: `try_publish_edges` 25.6 % self, `scan_retired_edges`
15.2 %, `_int_malloc` 17.2 %, `malloc_consolidate` 10.1 %, `malloc` 4.1 %, `unlink_chunk`
3.3 %, the two `std::string` legs 4.5 % — ~82 % of user cycles in the republish, its frees and
the allocator serving them. `subscribe_wire`'s own body is 0.97 % and
`admit_subscriber`'s 0.45 %. At 4 links the same profile is flat and broad (decode 5.8 %,
`segment_ptr_t::reset` 7.8 %, `try_publish_edges` 13.8 %): the term does not dominate until
the fan-out is wide.

**The mechanism, in one paragraph.** #635 made the dispatch side of a vertex an immutable
published array (`edge_pub_t`) that a publisher copies out under an edge pin with no lock, so
every control-plane mutation must publish a WHOLE NEW array and retire the old one. Appending
the k-th subscriber therefore rebuilds k+1 entries and destroys k. That much is arithmetic.
What makes each of those entries expensive is that a REMOTE edge's cold half is deep-copied:
`try_publish_edges` does `new (std::nothrow) pub_remote_t` plus `try_assign` of the `link` and
`caller` strings **per pre-existing entry, per admission**, and `scan_retired_edges` frees all
of them again. The call counts say it exactly — at 65 links, 14 264 admissions issue 928 528
string assignments (2 per entry × 32.6 mean entries) and 478 528 nothrow `operator new`s (1 per
entry). Measured per pre-existing edge per admission: **~940 instructions**, of which the
rebuild loop's own body is ~119 and the retire scan's own body ~39.

**Verdict: the O(n) walk is inherent; ~83 % of its constant is not.** The walk is a real
obligation — an immutable published array cannot be appended to in place, and #635 bought
lock-free fan-out with exactly this trade. The deep copy is not: on a republish every
pre-existing entry's cold half is byte-identical to the one being retired, and the slot never
mutates `remote->` after admission (every reference in `graph.cpp` and `vertex.hpp` is a
read). A refcount-shared immutable cold half would make the per-entry cost a pointer copy and
an increment — the same move `target_key_t` already made one field over, and for the same
reason its doc-comment gives ("a malloc + free per edge per delivery"). Taking ~940 down to
~158 instructions per entry would cut the 65-link cell to roughly a third and flatten the
slope ~6x.

It was deliberately **not** done here. `subscriber_t` and `subscriber_remote_t` carry pinned
`sizeof` assertions (80 B / 120 B), `pub_edge_t`'s width was measured at **+23 % on the
fan-out-1024 publish** when it last grew, and a `std::shared_ptr` would widen both — so the
shape has to be an intrusive 8-byte refcount, on the dispatch hot path, under the #477 nothrow
discipline. That is a core refactor with its own measurement, not a rider on a profiling run.
It was filed as #1442; this section is the profile that justified it, and the next section is
what happened.

**Two things this finding is bounded by.** It applies to REMOTE (wire) subscriptions only —
`try_publish_edges` skips the cold half outright for an in-process edge (a null `remote`), so a
purely local graph pays the array rebuild and none of the allocator traffic.
And the bench's link names are half short (`p0`, `p2`, …) and half over the SSO boundary
(`192.168.4.N:9000`, 16 chars), which is why only ~half the string assignments reach the
allocator — a deployment naming links `host:port` sits on the expensive side of that by
default.

#### What #1442 did to it — the shared cold half, measured

The cold half is now **one refcount-shared, immutable record** (`subscriber_remote_t` behind
the intrusive `remote_ptr_t`), named by the slot and by every published array that mirrors it.
A republish copies a pointer and takes an increment where it used to allocate a record and copy
two strings; the retire scan decrements where it used to free them.

Both pinned widths are **unchanged**: the handle is one pointer, as the `std::unique_ptr` was,
and the 4-byte counter fits `subscriber_remote_t`'s pre-existing tail padding (`caller` ends
at offset 112 in a 120-byte, 8-aligned record). Nothing was paid for out of `pub_edge_t`.

**Latency.** `bench_subscribe_index`, `sub-wire`, best-of-rounds over 9 rounds × 2 tags, two
runs per binary interleaved `B N N B` in one window, `taskset -c 2`. Each leg carries its own
A/A null: **0.70 % / 1.66 % / 1.94 % / 1.35 %** — every delta below is an order of magnitude
outside the widest of them.

| verts | links | before (ns) | after (ns) | delta | |
| ---: | ---: | ---: | ---: | ---: | --- |
| 8 | 4 | 388 | 308 | −20.8 % | ×1.26 |
| 8 | 8 | 478 | 335 | −29.9 % | ×1.43 |
| 8 | 16 | 793 | 460 | −41.9 % | ×1.72 |
| 8 | 32 | 1450 | 623 | −57.0 % | ×2.33 |
| 8 | 65 | 2463 | 868 | **−64.8 %** | ×2.84 |
| 32 | 4 | 421 | 338 | −19.6 % | ×1.24 |
| 32 | 8 | 508 | 374 | −26.4 % | ×1.36 |
| 32 | 16 | 802 | 520 | −35.1 % | ×1.54 |
| 32 | 32 | 1445 | 634 | −56.1 % | ×2.28 |
| 32 | 65 | 2589 | 871 | **−66.3 %** | ×2.97 |

The growth SLOPE over the 4→65 span goes from **34.0 to 9.2 ns/link** at 8 vertices and 35.6 to
8.7 at 32 — a **3.7–4.1x flattening**. The projection in the section above was "roughly a third
at 65 links, slope ~6x": the cell figure landed (×2.84 / ×2.97), the slope did not — a 3.9x
flattening, not 6x. The projection assumed the whole ~940 → ~158 per-entry saving showed up as
slope; what is left in the slope is the O(n) walk itself plus the index, which is inherent.

**Attribution.** Same callgrind invocation as above, both binaries, instructions retired per
subscribe (inclusive), 8 vertices, g++ 13.3.0 `-O3`:

| node | @4 before | after | @16 before | after | @65 before | after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `graph_t::subscribe_wire` | 2 900 | 2 143 | 8 958 | 4 074 | 35 954 | **6 998** |
| `graph_t::admit_subscriber` | 1 734 | 974 | 7 103 | 2 102 | 33 662 | 4 465 |
| `vertex_t::add_edge` | 1 244 | 484 | 6 230 | 1 228 | 31 318 | **2 700** |
| `operator new` (all sites) | 722 | 501 | 2 625 | 1 155 | 13 438 | 1 567 |

Per pre-existing edge, taken as the 4→65 slope over the mean pre-existing edge count: whole
subscribe **1 084 → 159 Ir/edge**. That is the ~940-against-a-~158-floor prediction landing
almost exactly on the floor — the residual 159 is the array rebuild, the slot walk and the link
index, and there is no allocator left in it.

**RAM, first per the 2026-08-14 ruling.** `bench_subscribe_index --ram` measures the *index*
arena (the injected `ctl` resource) and is unchanged at 16.0 B/link — correct, and the reason it
cannot see this: the cold half is drawn from the global heap. Measured instead with a global
`operator new`/`delete` byte accountant over `subscribe_wire` (links named `192.168.4.N:9000`,
callers `peerN`), live bytes at rest with the published array installed:

| edges | before | after | per edge before | after | delta |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 2 392 B | 1 788 B | 598.0 B | 447.0 B | **−151 B** |
| 8 | 4 728 B | 3 520 B | 591.0 B | 440.0 B | −151 B |
| 16 | 9 406 B | 6 990 B | 587.9 B | 436.9 B | −151 B |
| 32 | 18 766 B | 13 934 B | 586.4 B | 435.4 B | −151 B |
| 65 | 43 111 B | 33 296 B | 663.2 B | 512.2 B | −151 B |

−151 B per remote edge at rest, **−25.3 %**, flat in the edge count: the 120-byte published
copy plus its link string, gone. A second live array (a retired one not yet scanned) used to
cost another 151 B/edge and now costs zero.

**The delivery path did not regress.** `vertex_t::snapshot_edges` is byte-identical (923 B,
`cpp/bench/symbol_ratchet.json`), and `try_copy_published`'s source is untouched — but the out-of-line
`copy_published` that carries the actual copy loop moved **4 157 → 3 554 B (−603, 866 → 761
instructions)** on an inlining-heuristic shuffle, and it was not pinned. It is now. Priced on
`bench_libtracer fan`, best-of-3 rounds per binary, `B N N B` interleaved: fan-out 1 and 8 are
within their A/A nulls, and every fan-out from 16 up is **FASTER** — `inproc` throughput
+2.9 / +4.1 / +4.1 / +6.2 / +5.1 / +6.8 / +5.3 / +5.8 % at 16 / 32 / 64 / 128 / 256 / 512 / 1024 /
8192 against nulls of 0.6–4.7 %, with p50 and p99 moving the same way.

**Not taken here, deliberately.** #1442's second arm — letting `edge_view_t` hold the same
shared pointer so `try_copy_published` stops copying two strings **per delivery** — is a change
to the delivery path itself, and this PR's bar was that the delivery path not move. It stays
open, and it is the larger prize on a wide remote fan-out.

### `bench_forward_rope` — the rope forward hop, and what its A/A null is worth (#1358)

```sh
cmake --build cpp/bench/build --target bench_forward_rope -j
taskset -c 24 ./cpp/bench/build/bench_forward_rope   # RESULT mode=fwd-rope-hop, fanout = link count
```

The multi-link arm of the forward hop (`on_frame_rope`, ADR-0053 §5), swept over link count
at a fixed frame and registry. It is **the only bench that instantiates `rope_cursor_t`** — the
specialisation `symbol_ratchet.json` pins `route_fwd_forward<tr::wire::grammar::rope_cursor_t>`
against — so it is the instrument any change to that symbol has to be priced on.

**It was measured at a +0.99…+7.23 % p50 A/A null with bimodal ranges** during #1325 car 5,
which would make it unable to resolve anything smaller than its own noise. That figure is
now accounted for, and it was two independent causes, neither of them the rope path:

- **The host, and it is the larger term.** Re-measured on the pinned host, 11 interleaved
  ABBA rounds of the same binary against itself at `LIBTRACER_BENCH_SECONDS=0.3`, the null is
  **±0.34 % p50 median-of-rounds / ±0.42 % best-of-rounds** with unimodal ranges (worst
  max/min 1.06) when the 1-minute load average is quiet. Inject a memory-bandwidth neighbour
  (`stress-ng --vm 24 --vm-bytes 256M`, load average 16–36) and the SAME pair of binaries
  reads **+17 % … +81 %**, with ranges that split into two clusters about **2× apart** —
  `[238..492]` at one link, decaying to `[4290..6055]` (1.4×) at 64. That two-cluster shape is
  the signature car 5 recorded (`[245..497]`), reproduced on demand. It is **not** a property
  of this bench: `bench_compact_delivery`, run in the same windows, degraded further
  (**+30 % … +46 %**) from **±0.00 %** quiet. Pure *CPU* neighbours are harmless by
  comparison — five spinners, load average 6.8–7.1, just under `host_guard.py`'s 7.75 bar on
  this 31-CPU host, left the null at **±0.83 % / ±0.27 %**. What poisons the rope hop is
  memory-subsystem contention, and the existing quiescence bar does separate the two.
- **The batch calibrator, worth up to ~8 % on its own.** The plateau rule stops doubling at
  the first batch that is not `kBatchPlateau` better than the last, which is a comparison
  between two *timed* quantities — so the machine picks the batch, and the batch moves the
  number, because the sample's two `now_ns()` reads (~22 ns here) are charged per SAMPLE.
  Forcing the batch on the one-link point measures **260 / 250 / 242 / ~238 ns at batch
  1 / 2 / 4 / ≥8**, and repeated executions of one binary were seen latching 2, 4, 8, 16 and
  32 on that point. Two arms could therefore differ by ~8 % with nothing but the calibrator
  between them — discretely, in clusters, exactly the reported shape. This bench now calls
  `bench_common.hpp`'s `calibrate_batch_for_window`, which doubles until the *window* reaches
  20 µs instead: the batch becomes a function of the hop's own cost, lands on
  128 / 64 / 32 / 32 / 16 / 16 / 8 across the sweep, and repeats. Against the plateau-built
  binary the change reads **−1.44 % … +0.08 %** best-of-rounds — it removes the clock term it
  was measuring, and does not step the series.

**Preconditions for quoting this bench, all three of which car 5 was missing.** Run
`python3 cpp/bench/host_guard.py wait` first and record `/proc/loadavg` either side of the
measurement — a number without its load context is not evidence here. Estimate each arm with
the **best (or 25th-percentile) of its rounds, never the median of its rounds**: contamination
is one-sided, so a low order statistic rejects a dirty round while the median simply counts
them. On a run this car took while a neighbouring agent got busy — load average 13 → 21, not
injected — median-of-rounds put a binary against itself at **−33 % … +54 %** while
best-of-rounds on the same samples stayed inside **1.44 %**. And read the `[min..max]` range
as a *diagnostic*, not decoration: a spread near 2× with the two ends clustered means the
window was contaminated and the run must be repeated, whatever the medians say.

**The band.** On a quiescent host this instrument's A/A null is **inside ±0.5 % p50**, so it
resolves effects at the ~1 % level and up — enough to price its pinned symbol. It is a
**diagnostic, not a `perf.yml` gated point**: adding it to `perf_gate.py`'s `POINTS` is a
separate decision about wall-clock and about shared-runner variance, which is a different and
looser noise regime than the pinned host measured above.

### `bench_forward_demux` axis 3 — the RFC-0018 falsifier, and what may be quoted off it (#1346)

```sh
cmake --build cpp/bench/build --target bench_forward_demux -j
python3 cpp/bench/host_guard.py wait && taskset -c 24-30 ./cpp/bench/build/bench_forward_demux
```

Axis 3 splits the fixed hop into `fwd-demux-resolve` (what a resolve-once cache could remove)
and `fwd-demux-rebuild` (what it could not), and alongside them runs
**`fwd-demux-resolve-legacy`** — the retired pre-RFC-0018 `NAME`-child resolve leg, kept in
this bench and nowhere else so RFC-0018 falsifier 1 is an **in-binary** comparison rather than
a comparison against a remembered number.

**That arm is only worth its faithfulness, and the first one was not faithful.** It was a
cleaned-up walk: no `PATH_REF` arm on the gate, three `dst` segments walked where
`dst_seg_walk_t::prefill` walks four, and `pos += h->total` in registers instead of the walker.
Ablated in one binary on the quiet pinned host — best-of-12 rounds, `calibrate_batch_for_window`,
**A/A null 0.0 %** — those cost **+13 / +4 / +14 ns** respectively, so the arm read `25 ns`
where the retired code reads `56 ns`. Taken at face value that arm had the packed leg *losing*
(32 vs 25 ns); it only ever "passed" because the retired plateau calibrator inflated it. It is
now a line-for-line transcription of `peek_fwd_dst_any` + `dst_seg_walk_t` at `5e7659e3`,
verified against a build of that actual commit at **56 vs 56 ns** in one binary. **Do not tidy
`legacy_peek_fwd_dst_any` or `legacy_dst_seg_walk_t`** — every branch, store and
`std::optional` in them is what the arm claims to be.

**Quote the in-binary delta, never a cross-binary one.** This leg is unusually layout-sensitive:
with the executed source held **byte-identical** (`read_fwd_header`, `grammar.hpp` and
`fwd_pre_t` all diff-clean between `5e7659e3` and today's `main`), the same transcription reads
**44 ns in one binary and 56 ns in another**, and merely adding an unrelated function to the
translation unit moved the untouched `fwd-demux-resolve` leg from **51 to 56 ns (+9.8 %)**. That
is the #1235 mechanism, and it is the same size as the effects axis 3 is asked to resolve. The
`FALSIFIER-1` line the bench prints brackets the packed arm either side of the legacy one and
reports their spread for exactly this reason: a delta smaller than that spread is not a result.

### `bench_target_binding` — what `target_binding_t` buys, and why both arms are shipped code (#830)

```sh
# The ablation reads graph_t::target_canonical_resolves(), compiled out of a default build
# (config_t::kInstrumentCounters, #1664): the target exists only in an instrumented bench build.
cmake -S cpp/bench -B cpp/bench/build-instr -DCMAKE_BUILD_TYPE=Release -DLIBTRACER_INSTRUMENT_COUNTERS=ON
cmake --build cpp/bench/build-instr --target bench_target_binding -j
python3 cpp/bench/host_guard.py wait && taskset -c 24-30 ./cpp/bench/build-instr/bench_target_binding
```

#1174 landed `graph::target_binding_t` and #830 stayed open because nothing measured it: the
`+21.3 ns/segment` and `flat 11 ns` in its changelog are #830's own prior measurement of
`find_ptr` and `deref_vertex_slot` **in isolation**, not of the shipped delivery leg, and not
taken on this host.

**Both arms are the same function in the same binary, and neither is hand-written.**
`dispatch_edge_target` already carries both spellings and picks per edge, so the in-binary form
costs nothing to arrange: what selects the arm is the shipped mint rule in `admit_subscriber` —
*a target that does not exist yet stays unbound and keeps the canonical spelling*. Registering
the target **before** the subscribe produces a bound edge; registering it **after** produces a
canonical one. Everything downstream of the resolve (the fan-in ACL gate, the nothrow rope
clone, `store_value`) is byte-identical between them. That removes the #1346 unfaithful-control
hazard at the root: there is no transcription whose faithfulness has to be argued, because the
control arm **is** the shipped fallback leg reached through the shipped mint rule — and which
leg each point took is **counted** by `graph_t::target_canonical_resolves()`, per point, not
assumed. A point whose count disagrees with its own name prints `ablation=FAIL` and is excluded
from every summary line.

**The one asymmetry is priced, not waved away.** The canonical arm pays the relaxed `fetch_add`
on `target_canonical_resolves()`, which the pre-#1174 code did not have, so it INFLATES the
canonical arm and the raw delta overstates the win. The `tgt-bind-ctr` / `tgt-bind-noctr` legs
measure that atomic in the same binary — **4.70 ns** on this host — and the summary prints the
corrected delta beside the raw one. Only the corrected figure is a claim.

**Measured** on the quiet pinned host, best-of-12 rounds (`taskset -c 24-30`, load average
2.05 → 3.91 across the window, every round far under the 7.75 bar; per-arm `max/min` 1.013–1.082,
unimodal — no two-cluster shape), `calibrate_batch_for_window`, zero ablation failures in
12 × 14 arms:

| target-key depth | bound (deref) | canonical (`find_ptr`) | corrected delta | A/A null |
| --- | --- | --- | --- | --- |
| 1 | 154 ns | 162 ns | **+3.3 ns (2.1 %)** | 0.00 % |
| 4 | 154 ns | 171 ns | **+12.3 ns (8.0 %)** | 0.00 % |
| 12 | 154 ns | 212 ns | **+53.0 ns (34.3 %)** | 0.65 % |

The bound leg is **flat at 154 ns across depth 1 → 12**, which is the claim the binding was built
on, and the canonical leg's slope is **4.5 ns per segment** — the same order as the
+5.75 ns/segment #830 measured on `find_ptr` alone before any of this shipped.

**Both arms register `/src` first, not just the canonical one.** `find_ptr` walks the ROOT's
child table on its first segment, so if the arms disagreed about whether `src` or the target
subtree was inserted there first, the canonical arm would carry an insertion-order term with
nothing to do with the binding. It is not a hypothetical: an earlier revision that registered
the target first on the bound arm read the deep point **5.6 ns high** (+58.6 against +53.0 ns).
Registering `/src` up front in both arms makes the root's table identical and removes the term
outright rather than bounding it.

**The A/A null, by four constructions.** Each depth runs three arms of the *identical* bound
construction — two `tgt-bind-bound` readings bracketing the canonical one, plus an adjacent
`tgt-bind-bound-aa` — and best-of-12 they span **0.00 % / 0.00 % / 0.65 %** at depths 1 / 4 / 12,
under a nanosecond, an order of magnitude below the shallowest effect. The fourth is the campaign
repeated: independent best-of-12 runs of this binary agree to **≤ 1 ns on every one of the
fourteen arms**, including one taken in a visibly busier window (one-minute load 7.47 decaying
from a five-minute 15.28) that best-of-rounds absorbed to within 1 ns. Read the `bracket_ns`
column the bench prints as the error bar — a delta inside it is not a result.

**A diagnostic, not a gated point.** No perf workflow runs this binary, so it banks no series;
promoting it to `perf_gate.py`'s `POINTS` would be a separate decision about wall-clock and about
which arm a gate should watch.

**A discarded warm-up arm runs first, and it is load-bearing.**
`calibrate_batch_for_window` warms each arm's caches but cannot warm the PROCESS — lazy statics,
the first heap growth, the first touch of the delivery leg's code pages. Left in the sweep that
cost showed up as a **24 ns bracket spread at the first depth and nowhere else**, an A/A null
twenty times worse than the 1 ns the later depths read, which would have swallowed the shallow
arm's entire effect.

**What this bench does NOT answer.** A with-#1174 against without-#1174 comparison is
cross-binary and is therefore not quoted here at all, on this host's own evidence (see the
`bench_forward_demux` section above). The per-edge cost of the binding is instead stated as a
byte count, which is exact and needs no timing: `pub_edge_t` **48 → 56 B** and `edge_view_t`
**152 → 160 B**, i.e. the 8 B lands in real storage rather than in existing padding.

### The #504 reply-spread must-not-regress arm, and the honest limit of it (#830)

#830's acceptance gate carries the #504 rejection precedent: *a memo that wins one shape but
moves the four-link reply spread is a REJECT*. `bench_reply_leg`'s `reply-spread` mode is that
shape — the same fan-out rotated over `kSpreadLinks` (4) destinations, so consecutive deliveries
never repeat a link. Best-of-8 rounds on the quiet host (load average 2.55 → 3.74, every round
under the bar; `max/min` 1.012–1.017 on the spread arm):

| fan-out (w=32) | `reply-last` ×2 | `reply-spread` ×2 | spread A/A null | spread − last |
| --- | --- | --- | --- | --- |
| 8 | 625 / 622 ns | 657 / 660 ns | 0.46 % | +5.61 % |
| 64 | 3950 / 3960 ns | 4240 / 4230 ns | 0.24 % | +7.08 % |

**What that is and is not.** The bench interleaves `LAST, SPREAD, LAST, SPREAD`, so the two
readings of each arm are an in-binary A/A null and the spread−last figure is an in-binary delta.
What it is **not** is a with-#830 against without-#830 comparison: that is cross-binary, and this
harness does not quote cross-binary deltas. Rather than dress one up, the mechanism is closed
off directly, in two facts that need no timing at all:

- **`dispatch_edge_remote` never reads `e.binding`.** Its `remote_delivery_t` is built from
  `link`, `return_route`, `reverse_route` and `caller`, and nothing else.
  There is no code path by which the binding can enter this leg.
- **The only residual mechanism is bytes streamed, and it has no headroom here.** The fan-out
  loop streams `F × sizeof(pub_edge_t)`, which the binding grew 48 → 56 B. At this gate's widest
  arm that is **3584 B against 3072 B** — both L1-resident on this host, which is why the arm
  the suite relies on to catch a per-edge bytes defect is the wide `inproc` ladder at fan
  1024/8192 (`kFanoutsMid`, #844 / #841), not a four-link spread that tops out at 64.

### `bench_source_role` — the retention-role write asymmetry (#1505)

```
cmake --build cpp/bench/build --target bench_source_role bench_source_role_alloc -j
./cpp/bench/build/bench_source_role        # timing:  RESULT / RESULT_TAIL rows
./cpp/bench/build/bench_source_role_alloc  # heap:    ROLE_ALLOC rows
```

**The question, as it stood when this bench was built.** A `HANDLER` vertex is the sanctioned
"callbacks only, nothing stored" mode. `graph.cpp`'s write path gave it a shape the retaining
roles do not have: because it publishes no last-known-value, it had no stored pointer to deliver,
so it built a nothrow `try_clone_rope(notify, value)` **before** `store_value` and delivered from
that. The retaining roles deliver `**stored` — the pointer the store just published — and reclone
nothing. So the non-retaining choice paid an extra copy on the hot write path, and on clone OOM
shed its **entire** fan-out (counted at own-subs width) while the write still returned success.

**#1505 answered it and the clone is gone.** `store_value`'s HANDLER leg only READS `value` and
returns the null "consumed" sentinel, so the caller's rope is still live and is delivered
directly. These two binaries stay as the standing instrument for the role axis — the numbers
below are recorded on both sides of that change, base first and candidate second.

**Why an existing row could not answer it.** `inproc-target-stored` / `inproc-target-handler`
sweep the role of the delivery TARGET — the far end of a path-target edge, whose leg has a
per-edge clone of its own in `dispatch_edge_target` that swamps the term in question. Nothing
swept the role of the vertex being WRITTEN. This bench does, and subscribes by CALLBACK so the
target leg's clone stays out of the measurement.

**Fan-out ZERO is the isolating arm** and the reason the sweep starts there rather than at 1:
a retaining vertex with no subscribers dispatches nothing at all, while a `HANDLER` used to pay
the notify clone in full before discovering there was nobody to notify. Whatever separated the
two arms at fan 0 was the clone and little else — which is what made the term a per-WRITE cost
rather than a per-delivery one, and is the finding that corrected the sizing guide.

**The `ep` column carries the LINK COUNT**, not an endpoint count. That is the axis that
decides the answer: the rope's inline capacity is small, and a clone that fits inside it
touches no allocator and cannot fail, while one past it grows a `std::vector<view_t>` on every
write. The `_alloc` twin walks the link ladder until the per-write allocation count moves, so
the knee is measured rather than asserted against a private constant.

**What the answer turned out to be** (this host, best-of-5, idle CI, p50 ns per write —
`base` is the clone shape, `now` is the shipped one):

| links | fan | `STORED_VALUE` | `HANDLER` (base) | `HANDLER` (now) |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 0 | 80 | 70 | **60** |
| 1 | 4 | 120 | 110 | **100** |
| 4 | 0 | **130** | 170 | **110** |
| 4 | 4 | **170** | 210 | **150** |

The asymmetry was real but **link-count-gated, not universal**: while the value fit the rope
inline the clone was free and the `HANDLER` was already the CHEAPER role, because it skips the
LKV publish the retaining roles pay for (one allocation per write, per the `_alloc` twin). The
penalty appeared only once the value spilled, where the clone cost a heap block and ~40 ns —
flat in fan-out, so a fan-0 handler paid it in full.

**#1505 removed it.** With the value delivered directly the `HANDLER` is cheaper than
`STORED_VALUE` at every point above, and the `_alloc` twin reads exactly one block per write
fewer at every link count (1/2/4/5/9 against 2/3/5/6/10 for 1/2/3/4/8 links). The mode ordering
now matches what the role system advertises: the non-retaining choice is the cheap one.

### `bench_publish_leg` + `bench_writer_fanin` — re-banking RFC-0025 §4.6.2 (#1485, #1495)

§4.6.2 quoted a **53 ns / 71 ns** baseline write at 0 / 1 subscribers and **4.59 vs 1.73 M/s**
for four writers on one vertex, from a harness that was never committed. Its 2026-08-24 erratum
demoted both to a host-stamped basis and filed the follow-up these two benches discharge: the
same legs, from instruments a reader can re-run.

```sh
cmake --build cpp/bench/build --target bench_publish_leg bench_writer_fanin -j
./cpp/bench/run_publish_leg.sh cpp/bench/build 5 4    # 5 rounds, publish leg pinned to cpu 4
```

- **`bench_publish_leg`** separates the two halves of a write. `publish-assign` is
  `graph_t::assign` — RFC-0008's state transition, which sends nothing and is the public verb
  that reaches the private `vertex_t::store`; `publish-write` is `assign` then deliver. Each at
  fan 0 and fan 1. `deliv/s` is **0** on every row that delivers nothing (the #553 latency-only
  convention): publishing a store rate in a column named "deliveries" is precisely the
  definitional confusion the erratum corrects. Two more `write` rows deliver to one local
  target vertex instead of a callback (#3185 (on-chip per-delivery profile)):
  `publish-target` with ACL enforcement off and `publish-target-acl` with it on; the second
  minus the first is the gate's price per delivery. They share their graph set-up
  (`tr_bench_arms/delivery_scene.hpp`) with the per-write arms every target runs, below.
- **`bench_writer_fanin`** runs 1/2/4/8 writers at one vertex, plain against a STREAM with a
  bounded history, the two arms back to back at each width so the ratio is same-run. It prices
  **today's** receiving-vertex retention, not the producer-side ring §4.6.2 priced and PR #1490
  deleted.
- **`run_publish_leg.sh`** waits for a quiet host, runs both best-of-rounds (never median),
  reduces through `best_of_rounds.py`, and stamps every emitted point with `host_guard.py`
  provenance — the host descriptor, the compiler identity and the contamination note.

Studio host, best of 5, GCC 13.3.0: `assign` fan 0 **69 ns p50** (14.2 M ops/s), `write` fan 1
**91 ns p50** (10.9 M ops/s) — a **1.32x** 1-subscriber premium against the original pair's
1.34x, so the ratio reproduces while both absolutes read ~1.3x higher than the 2026-08-20 host's.
The four-writer ratio ran **0.08x–0.42x across five rounds** (aggregate 7.1–14.1 M/s lock-free
against 1.1–3.2 M/s STREAM); T = 1 is the tight arm at **0.54x–0.56x**.

**Neither is a perf gate.** Every `bench_publish_leg` arm is a subset of the already-gated
`inproc/64/1/1`, so it would buy correlated evidence rather than coverage; and a many-thread
aggregate rate is a property of the host — the same reason every other `scaling`-surface harness
here is diagnostic. Quote the ratio, with the stamp, and never a bare absolute.

### Noise link harness — `bench_noise_link`, `bench_zenoh_link` (#2065)

The Noise link binding (reference/23 as RFC-0038 amends it: XXpsk3 first contact, IKpsk2
link-up and rekey, #3336) is measured by two binaries over one driver (`link_harness.hpp`):

- **`bench_noise_link`**: libtracer's link arms. `udp` is the plain UDP link, the baseline.
  `noise` and `noise-xxpsk3` are the Noise link (`transport_noise.hpp`) over the same UDP
  carrier, by IKpsk2 link-up and by XXpsk3 first contact, compiled
  with `-DLIBTRACER_BENCH_NOISE_LINK=ON` and a backend (`-DLIBTRACER_NOISE_CRYPTO=openssl`, the
  fastest on a host). `make_noise_pair` is the one function that names it. The Noise link
  carries only complete Tracer frames, so this arm sends each payload behind a 4-byte VALUE
  header (its largest payload is 65478 B: the IPv4 bound less 25 B of transport overhead and
  that header), and the harness drives the link's deadlines with `poll(now)` while it waits.
- **`bench_zenoh_link`**: the Zenoh arms through the same driver. `udp` is the counterpart of
  libtracer's `udp`. `tls` (over TCP) and `quic` are the counterpart of `noise`: **different
  security protocols, same goal: authenticated encryption.** TLS 1.3 authenticates the server
  with a certificate over a reliable stream; the Noise binding authenticates both ends by their
  static keys, behind a fleet PSK, over datagrams. The run makes a throwaway CA and server certificate with the `openssl`
  command and skips both arms (saying so) without it.
**One session, warm, on both engines.** Each arm builds one pair and completes one exchange
before any clock starts, then keeps that pair for every size. Setup is its own row: a fresh pair
timed to its first reply, so the handshake is never amortized into the per-frame rows. The
Noise link has two arms so that its two handshakes each get a setup row: `noise`, an IKpsk2
link-up (the dialer holds the server's static key), and `noise-xxpsk3`, an XXpsk3 first contact
on every pair (it holds none); each includes the verifier call on both sides. Run every arm in its
own fresh process (`--arm=`; the #1809 rule), pinned to one CPU set.

**Link against session: the streaming rows compare different shapes.** A libtracer arm is a
**libtracer link, unbatched**: one `send` is one frame, one datagram, one syscall. A Zenoh arm
is a **Zenoh session, batched**: its default publisher packs small puts into one transport
frame. So the 64 B streaming gap is batching, not framing cost, and no network throughput
comparison between the two is published from these rows; the composed-graph comparison is
`run_compose.sh`'s. The `stream-batch` row is the libtracer link batched the way an
application batches (`compose_batch`, K values per send), which also shows one send's fixed
cost (a syscall; on the Noise arm, one seal) spread over K values. Request/reply rows use
Zenoh's **express** publishers, which skip batching, and neither engine copies a frame on send
or receive, so the RTT rows are one frame per send on both sides.

| Row | What | Columns |
| --- | --- | --- |
| `link-<arm>-rr` | one request and its echo, one outstanding | RTT p50/p99/mean ns; exchanges/s; request MB/s |
| `link-<arm>-stream` | blast for the window, 1 frame in 64 stamped | one-way p50/p99 under load; sent/s, delivered/s, MB/s; `NOTE` loss |
| `link-<arm>-stream-batch` | the stream with K values per send (`compose_batch`), libtracer only | as `stream`, counted per value; `fanout` = K |
| `link-<arm>-setup` | fresh pair to first reply (the handshake); `link-noise-setup` is an IKpsk2 link-up, `link-noise-xxpsk3-setup` an XXpsk3 first contact; quantized below ~100 µs by the harness's re-send grain | ns |
| `LINK_RAM` | around the arm's first pair | heap kept by the window's own blocks (#1420 rule), RSS delta, threads |

Sizes are 64 B, 1 KiB, 4 KiB, 16 KiB and the IPv4 datagram bound (65507 B, or 65491 B of
plaintext under a 16-byte tag).

```sh
cmake -S cpp/bench -B cpp/bench/build -DCMAKE_BUILD_TYPE=Release \
      -DLIBTRACER_NOISE_CRYPTO=openssl -DLIBTRACER_BENCH_NOISE_LINK=ON
cmake --build cpp/bench/build --target bench_noise_link bench_zenoh_link -j
# each binary's --list names its arms; 3 rounds, best of rounds, on the bench CPUs under the bench lock
flock ../bench.lock sh -c 'for r in 1 2 3; do
  for b in bench_noise_link bench_zenoh_link; do [ -x cpp/bench/build/$b ] || continue
    for a in $(cpp/bench/build/$b --list | grep -E "^[a-z0-9-]+$"); do taskset -c 2-6 cpp/bench/build/$b --arm=$a; done; done
done' | python3 cpp/bench/best_of_rounds.py
```

**On the chip.** The ESP32-C6 figures (the per-frame cost, each handshake's cycles and wall
time with the verifier call included, and the RAM a link holds at rest and per handshake slot)
are the Noise arm of `cpp/platform/esp-idf/examples/delivery_bench`, built and run by
`esp-idf.yml`. **Diagnostic, not a gate.**

### `tr_bench_arms/` — one arm source for every target (#3560)

The per-operation arm sets (delivery, write spelling, field write, plain value, control) are written once,
in `tr_bench_arms/`, and run unchanged on the host (`bench_arms`) and on an MCU (the
`tr_bench_arms` ESP-IDF component, which the `delivery_bench` example prints). Two layers:

- **Scenes** (`*_scene.hpp`): the graph set-up, requests and checks of one operation. The host
  benches that time the same operation in batches (`bench_publish_leg`, `bench_write_spelling`,
  `bench_field_write`, `bench_plain_value`) include the same scene, so the two harnesses cannot
  drift apart, and their RESULT rows are unchanged.
- **Arm sets** (`*_arms.cpp`): one operation bracketed by two reads of the target's counter,
  p50, p99 and both maxima per row (`sampler.hpp`), written as a Markdown table plus one result
  line per row into a caller's buffer (`table.hpp`). The sets run in the order `sets.cpp` lists.

**The shim** (`target.hpp`, one `target_impl.hpp` per target on the include path) is everything
an arm set knows about the machine:

| Function | Host (`host/`) | ESP-IDF (`esp-idf/`) |
| --- | --- | --- |
| `read()` | PMU `cycles:u` read with `rdpmc` from the perf mmap page (`pmu_read.hpp`) when the kernel allows it, otherwise the TSC | `esp_cpu_get_cycle_count()` (RISC-V `mcycle` on the C6) |
| `unit()` | `cyc` (PMU), or `tsc` (TSC ticks, a reference clock, NOT core cycles) | `cyc` |
| `ticks_per_us()` | 0: the host prints no ns (`-`) and never reads the wall clock, so #3558's clock check cannot end a run | the CPU MHz the ROM reports |
| `cpu_mhz()` | 0: no trustworthy CPU clock (headers print `cpu MHz -`, budgets read `inconclusive`) | the CPU MHz the ROM reports |
| `chip()`, `platform()`, `heap_name()` | `x86_64-host` (one token, as the result line needs), the compiler, `malloc` | `ESP32-C6`, `ESP-IDF <version>`, `multi_heap` |
| `placement()` | `n/a` | `iram` or `flash`: where libtracer's core code runs, read from a function's address |
| `yield()` | `sched_yield()` | `vTaskDelay(1)` |
| `heap_free()`, `heap_min_free()` | 0 | `heap_caps_get_free_size` / `_minimum_free_size` |
| `heap_counted()`, `heap_draws()` | yes: `bench_arms` replaces the global `operator new` with one that counts | with `CONFIG_HEAP_USE_HOOKS=y`: `esp_heap_trace_alloc_hook` counts; without it, not counted |

A Cortex-M target supplies the same functions over DWT `CYCCNT`. The instruction count is not in
the shim: the C6 counts one performance event at a time, and the host's per-batch
`instructions:u` already comes from `instr_count.hpp`.

**The result line.** Every row prints one line in one format on every target, so two runs
compare line by line and a parser reads nothing else:

```text
TRB1 target=ESP32-C6 rev=<commit> placement=flash mhz=160 set=plain-value row=over-1024 unit=cyc p50=<n> p99=<n> max=<n> allocs=0.00 frees=0.00 copies=0.00 heap=- limit=zero-alloc-copy verdict=pass
TRB1 target=ESP32-C6 rev=<commit> placement=flash mhz=160 set=control row=chain-4-64-arena unit=cyc p50=<n> p99=<n> max=<n> allocs=0.00 frees=0.00 copies=0.00 heap=0.00 limit=zero-alloc-copy+no-heap+budget-20000cyc verdict=pass
...
TRB1-END target=ESP32-C6 rev=<commit> mhz=160 rows=<n> fail=<n>
```

`rev` is stamped when the component is configured: a preset `-D LIBTRACER_BENCH_REV=<sha>` on
the `idf.py` or `cmake` line wins (CI passes the commit it checked out, because git refuses a
checkout another user owns inside a container), else `git -C` on its directory: with a
submodule that is the pinned libtracer commit; with a copy vendored into the consumer's own
repository it is the consumer's commit, and `unknown` without git. It goes stale if HEAD moves
without a reconfigure. `max` is the slowest operation of every round. `allocs`, `frees` and `copies` are per
operation, `-` where a set does not measure them; `heap` is platform-heap draws per operation
(`heap_draws()`), `-` where the set or the target does not count them. **The limits ship with the
rows**, joined by `+` in `limit=`, and the run judges them itself:

- `zero-alloc` (the two call arms of the delivery set) and `zero-alloc-copy` (every plain-value
  row; the control set's relay rows, `hdl-cb-1` and `chain-4`) are hard: any allocation, free or
  copy, or a figure not measured, is `verdict=fail`.
- `no-heap` (every control row over the pool and the arena) is hard: one platform-heap draw in
  the timed writes fails the row. Where the target does not count draws, or one probe draw
  before the first row does not move the count (a hook not linked in), it reads
  `verdict=inconclusive`. Every per-operation count is rounded up, so one event in a row's
  2000 timed writes prints 0.01 and fails its limit (`test_result_line` in census-gate).
- A refused row fails always. A delivery row whose proof columns (`tick_resolve`,
  `ancestor_walks`, `dropped`) are not 0 counts as refused.
- `budget-<N>cyc` is a design budget on `max`, in CPU cycles: the row's budget in µs times the
  CPU clock, which the run reads (`mhz=` on every line). Perf is reported in cycles, not time.
  The control set's `chain-4`, one write relayed through four edges, carries one 125 µs pass at 8 kHz,
  so it prints `budget-20000cyc` on a 160 MHz ESP32-C6, and the right figure on any other clock.
  Where the counter is not core cycles at a known clock (TSC ticks, or a host's PMU cycles,
  whose clock boosts), the row prints `budget-125us verdict=inconclusive` instead of inventing a
  cycle figure.
- `-` is reported only (`verdict=report`), until the row has a history.

`bench_arms` exits 1 when any row fails. The core-ci `census-gate` job runs it, and so does
perf.yml's `gate-pr` on the bench host, where `cycles:u` is readable. Its cycle figures are
printed, never gated.

**The control set** (`control_arms.cpp`, #3562) prices a control loop in which every hop is a
libtracer edge: gyro, filter, controller, mixer, motor, four edges plus the maths in 125 µs at
8 kHz on the ESP32-C6. Each arm times one owner write by handle, at 16 B and 64 B, over three
block sources injected as the graph's one source: `heap` (the platform heap), `pool` (a
`pool_source_t` over its own slab) and `arena` (an `arena_root_t` on the build's class table,
the MCU default's shape). The value is lent: one segment built before the row, and each write
hands the graph a share of it, so a copy shows as a delivery whose bytes lie outside that
segment, and the callbacks and `on_write` seams check every one.

| Arm | The write | Limit |
| --- | --- | --- |
| `relay-0` | a `retention_t::NONE` vertex (a pure relay), no subscriber | `zero-alloc-copy` |
| `relay-cb-1` | the relay with one callback edge | `zero-alloc-copy` |
| `hdl-cb-1` | a HANDLER vertex (`on_write`, `deliver_written` on) with one callback edge | `zero-alloc-copy` |
| `write-hdl-1` | a storing vertex (`LAST`) with one edge into a HANDLER target | reported |
| `relay-hdl-1` | the relay with one edge into a HANDLER target | `zero-alloc-copy` |
| `chain-4` | four relays in a row: three callbacks re-emit (`value_t::rope()`) to the next relay, the fourth edge is the terminal callback | `zero-alloc-copy`, `budget-125us` in cycles |
| `chain-4-obs` | `chain-4` plus an edge from the first and the third relay into a STREAM target each | reported |

Every pool and arena row also ships `no-heap`. The rows are named `<arm>-<B>-<source>`
(`chain-4-64-arena`). The per-step table subtracts means, per size and source:

| Step | Subtraction |
| --- | --- |
| fan-out entry (what the first edge adds) | `relay-cb-1` - `relay-0` |
| one more edge | (`chain-4` - `relay-cb-1`) / 3 |
| one pass of the loop | `chain-4` |
| per edge of the loop | `chain-4` / 4 |
| two observers | `chain-4-obs` - `chain-4` |

The pool's slab and the arena are 32 KiB each on a 32-bit target and 64 KiB on a 64-bit one,
drawn from the platform heap once before the first row and given back after the last; a census
line after the tables says how much of each was carved and whether any draw was refused.

**Running the arms on your own board.** A consuming ESP-IDF project builds the bench from a pinned
libtracer checkout, with its own `sdkconfig` and memory placement, and copies no bench source.
Name the two component directories in the project's top-level `CMakeLists.txt`:

```cmake
set(LIBTRACER_SRC "${CMAKE_CURRENT_LIST_DIR}/third_party/libtracer")  # pinned: a submodule at a tag
set(EXTRA_COMPONENT_DIRS
    "${LIBTRACER_SRC}/cpp/platform/esp-idf/libtracer"
    "${LIBTRACER_SRC}/cpp/bench/tr_bench_arms")
```

then call `tr_bench_delivery_run(buf, sizeof buf)` (`include/tr_bench_delivery.h`) from a task
with an 8 KiB stack and write `buf` to the console, as the example's `main/app_main.cpp` does.
Or build the example itself against your own configuration:

```sh
idf.py -C third_party/libtracer/cpp/platform/esp-idf/examples/delivery_bench -B build-bench \
    -D SDKCONFIG="$PWD/build-bench/sdkconfig" \
    -D SDKCONFIG_DEFAULTS="sdkconfig.defaults;$PWD/my_board.defaults" set-target esp32c6 build
```

The bench prints only to the serial console, needs no network (the Noise set talks over lwIP's
loopback interface), and never writes NVS or any other flash partition. Set
`CONFIG_LIBTRACER_INSTRUMENT_COUNTERS=y`: without it the delivery rows' proof columns read 0 by
construction and prove nothing, and the table says so. The Noise set needs
`CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` and the PSA key-slot sizing the example's top-level
`CMakeLists.txt` adds (`main/psa_slots.h`); without them its rows are refused.

**Flashing the images CI builds.** A project that builds nothing can flash the images CI
builds. esp-idf.yml's `delivery-bench-images` job builds the `delivery_bench` example for
esp32c6 twice per commit: once with libtracer's write and delivery path in flash (the default),
and once in IRAM (`CONFIG_TR_BENCH_LIBTRACER_IRAM`, the example's own linker fragment
`main/libtracer_iram.lf`). It uploads them as `delivery-bench-esp32c6-flash` and
`delivery-bench-esp32c6-iram` (kept 30 days). Each artifact holds `bootloader/bootloader.bin`,
`partition_table/partition-table.bin`, `delivery_bench.bin`, `flasher_args.json` (the
offsets), the `sdkconfig` it was built with, `libtracer-commit.txt` and `image.json`. The job
runs on every push to `main` that touches the image's sources, and on an image-build dispatch
of the example. Flash an artifact with `python3 tools/hil/hil_flash.py flash --image <dir>
--port <port>`, or with esptool and `flasher_args.json`. The `placement=` field of every
`TRB1` line says which variant ran.

Those images are flashed onto boards that carry other data, so each respects two limits, and
the job fails, naming the limit and the figure, when either is broken
(`tools/check_bench_image.py`, #3720; an image-build dispatch of the example runs the same
check). The app ends below `0x1e0000`: `0x10000` plus the size of `delivery_bench.bin`. And no
image touches NVS. The example's own table (`partitions.csv`, table at `0x8000`) declares the
app alone, at `0x10000` with size `0x1d0000` (`0x10000`–`0x1dffff`), with no `nvs` or
`phy_init` partition and nothing in `0x9000`–`0xefff` or from `0x1e0000` up; no file the
flasher writes touches those ranges either; and the app ELF links no `nvs_*` symbol. The
example is a minimal IDF build (`MINIMAL_BUILD`), so `nvs_flash` is not a build component, and
with `CONFIG_MBEDTLS_FS_IO` off mbedTLS links no PSA key storage. `image.json` records
`app_end`, `nvs: none` and the declared partitions, so a flash request can quote them.

**The text buffer.** 80 KiB (81,920 B), in `main/app_main.cpp` and `host/bench_arms.cpp`. It is
an upper bound, computed rather than guessed: every `out.put` format with each number at its
widest (10 digits; 20 for a 64-bit mean or difference) and each name at 24 characters (the Noise
set's refusal reason at its own length), times the rows that print it. Before #3562 that was
46,693 B for five sets (delivery 15,740, field write 8,978, plain value 9,269, spelling 6,732,
Noise 5,840, end line 134). #3562 adds the control set, 23,947 B (its 42 `TRB1` lines 14,334 B,
its table 7,722 B, the per-step table 1,042 B, headers and census 849 B), and a ` heap=-` of
7 B on each of the 48 other lines (336 B); the delivery set's `chain-4` row, which moved, is
left in the figure, so the bound is at most 70,976 B. 80 KiB leaves 10,944 B (13.4 %) over it,
so no figure can truncate the text. A real `TRB1` line is about 240 B. Against the 48 KiB buffer
of #3560 the example's `.bss` grows by 32,768 B; the buffer is the bench image's, not the
library's. A set that adds rows restates this paragraph; a smaller buffer still works, and its
text ends with a `[TRUNCATED: ...]` line saying the size it needed.

## What is measured

The swept axes (`bench_common.hpp`): payload **1..8192 B**, fan-out
**1/8/128/1024/8192** subscribers per endpoint, endpoints **1..8192** topics. To
keep the comparison fair and the wall-clock bounded, each run targets a roughly
constant number of *deliveries* (high fan-out does proportionally fewer publishes).

The `inproc` fan-out sweep additionally runs the **mid arms 16/32/64/256/512**
(`kFanoutsMid`, #844), appended after every other row. A publish costs about
`fixed + F x marginal` (~118 ns + ~16 ns per delivery on this host), and two arms already
determine a straight line — so extra arms pay for themselves only where the line KINKS.
The dispatch path kinks at **`vertex_t::kInlineFanout` (8)**: fan-8 is the last width that
snapshots into the raw stack buffer and fan-9 is the first that spills to the overflow
vector. The coarse ladder samples that boundary from below and then jumps 16x past it, and
a cost paid only on the overflow path decays as 1/F — so it is **largest at the first width
past the boundary and already amortized toward noise by fan-128**.

Measured, against a build with the per-publish overflow allocation deliberately
reintroduced (#844's non-vacuity check — 15 interleaved pairs, alternating start, pinned;
an A/A null in the same window spans 0.955x..1.041x on the mean with coin-flip pair counts):

| fan | 1 | 8 | **16** | **32** | 64 | 128 | 256 | 512 | 1024 | 8192 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mean | 0.980x | 1.003x | **1.101x** | **1.068x** | 1.011x | 0.974x | 0.992x | 1.002x | 0.968x | 0.956x |
| 1/throughput | 0.966x | 1.010x | **1.077x** | **1.070x** | 1.010x | 0.993x | 0.989x | 1.020x | 0.970x | 0.970x |
| pairs worse (mean) | 3/15 | 4/15 | **12/15** | **11/15** | 9/15 | 6/15 | 5/15 | 7/15 | 3/15 | 2/15 |

Both instruments move together at 16 and 32 and a majority of pairs breach on their own;
every arm the coarse ladder already had reads inside the A/A null with a coin-flip pair
count. **Fan-16 and fan-32 are the arms that resolve this shape — fan-64 does not** (+1.1 %,
9/15), which is worth recording because a single fan-64 point was the original proposal.
The other three arms are included on a stated rationale rather than a measured one: they
make the 8 -> 128 and 128 -> 1024 octaves resolvable at <= 2x steps, so a wide-band step can
be *located* instead of only detected — #841's regression was a bytes-streamed defect in the
band where `F * sizeof(edge_view_t)` outgrows L1, and the gate saw it as one number at
fan-1024 with no neighbour to place it against.

The arms are **charted, not gated**. An 8-10 % step is inside the gate's noise-calibrated
thresholds (+15 % p50 / +12 % mean / -12 % deliveries) and the run above never produced
disjoint [min..max] ranges, so a gated arm here would add a false-fail surface without
adding detection. `bench_libtracer fan` runs the whole ladder (coarse + mid, ascending) in
about 1.7 s, which is the mode to A/B anything that touches dispatch width.

### `bench_scale_sweep` — the vertex-count scaling sweep (#1485)

The #1480 fairness audit measured libtracer's `inproc-path` p50 moving **140 → 190 ns (+36 %)
across 1 → 8192 topics** against Zenoh's 220 → 230 ns (+5 %), narrowing the margin 1.57× → 1.21×
with the trend still closing at the end of the ladder. That was a **curve with no explanation**,
and a sweep that reproduced it would have added nothing. So this bench does not publish "cost at
N topics". It measures each candidate leg **in isolation** against the same population, in one
process, and lets the growth be attributed.

`./run_scale_sweep.sh` executes one population per process (the RSS column is only valid for the
first population a process builds — pages go back to the allocator, not to the kernel), refuses
to run with any `cc1plus` alive or a 1-minute load above 4, and echoes the load it measured
under into the output. **The five self-hosted CI runners live on this box**, so a quiet-looking
moment can be a compile fleet, and the same gated point has read 3.6 M/s loaded and 6.0 M/s
quiet — a factor of 1.6.

#### What it measured

Taken at `loadavg 0.64–1.15`, `cc1plus = 0`, `nproc = 31`, best-of-3 rounds with the arm order
flipped on alternate rounds, 64 B payload, bulk shape `/scale/g<a>/h<b>/v<c>` (depth 4, per-level
fan-out = ⌈N^⅓⌉). **p50 ns**, each figure carrying the instrument's ~22 ns per-sample clock cost:

| arm | what it isolates | 10³ | 10⁴ | 10⁵ | 10⁶ |
| --- | --- | ---: | ---: | ---: | ---: |
| `scale-find-fixed` | descent over a **fixed-shape** address (ADR-0057) | **60** | **60** | **60** | **60** |
| `scale-find-fixed-cold` | the same, cache polluted between samples | **90** | **90** | **90** | **90** |
| `scale-store-one` | N resident, **1 touched** — the working-set control | 90 | 90 | 90 | 90 |
| `scale-resolve-one` | resolution, N resident, **1 touched** | 70 | 80 | 80 | 90 |
| `scale-store` | bound-handle write, **N touched** | 90 | 100 | 210 | 340 |
| `scale-resolve` | `find()` alone, **N touched** | 130 | 190 | 290 | 1010 |
| `scale-write-key` | resolve **+** bound write, N touched | 210 | 270 | 430 | 1160 |
| `scale-register` | `register_vertex_key` descent at population N | 130 | 140 | 140 | 150 |
| `scale-vertex-slot` | the known O(N) reverse scan | 450 | 3 510 | 35 350 | 410 649 |
| `scale-enumerate` | `for_each_vertex`, **per vertex** | 69 | 83 | 109 | 137 |

Two runs of the whole ladder agreed to within ~2 % at 10⁶ on every arm.

#### What that says

- **`find_ptr` is flat, and the ADR-0057 claim survives contact with an instrument.** A
  fixed-depth, fixed-fan-out address resolves in **60 ns at 10³ and 60 ns at 10⁶** — a 1000×
  population change moves it by *zero*. The cold twin is flat too, at 90 ns. Descent cost is
  population-independent, measured, not assumed.
- **Residency is not what costs.** This is the decisive arm and it is unambiguous: hold **one
  million** vertices resident and touch **one** of them, and a write costs 90 ns — the same 90 ns
  it costs with a thousand resident. The "every distinct address is resident state" trade buys
  LKV / `await` / composed reads / vertex-ACL and, on this evidence, it is **not** paid for in
  per-operation latency. **No `Designated model boundaries` claim about a residency wall may cite
  this curve** — the measurement refutes it.
- **Everything that grows, grows with the TOUCHED set.** Every `-one` arm is flat and every
  wide arm climbs. At 10⁶ the wide/one gap is 340 vs 90 ns on the bound write and 1010 vs 90 ns
  on resolution. That is the memory hierarchy meeting a working set that outgrew it, which is a
  cost of the *traffic*, not of the model.
- **Descent shape contributes ~20 ns of that; the rest is cache.** `scale-resolve-one` walks the
  *same* depth and the *same* per-level fan-out as `scale-resolve` at each N — the only
  difference is that its target stays hot. It moves 70 → 90 ns across three decades while the
  wide arm moves 130 → 1010. So the extra `lower_bound` comparisons a wider tree costs are worth
  about **20 ns**, and the other **~920 ns** is cold-line traffic.
- **A subscriber roughly doubles the per-vertex working set.** With one edge per vertex,
  `scale-store` at 10⁵ reads **380 ns**; with no subscribers anywhere it reads **210 ns** on the
  same population. Anything that adds bytes to the touched set shows up here directly.
- **`vertex_slot` is exactly O(N), and now has a number.** 450 ns → 410 µs across the ladder,
  ~×10 per decade, i.e. **~0.4 ns per vertex scanned**. At 10⁶ a single binding mint pays
  **410 µs under a shared `map_mutex_` hold**. This is the figure [#1486](https://github.com/avatarsd-llc/libtracer/issues/1486)
  was waiting on; the ruling on whether to memoize it is that issue's, and nothing is proposed
  here.
- **Registration is population-independent.** 130 → 150 ns p50 across three decades.
- **`for_each_vertex` doubles per vertex** (69 → 137 ns) and at 10⁶ a full enumeration is
  **137 ms**. The "control-plane only" label on `graph.hpp` is correct and cheap to breach.

#### Measured RAM per vertex

`mallinfo2` live-balance delta across the registration bracket **only** — every key the harness
holds is built before the baseline is read, so this is graph-side bytes:

| N | heap bytes / vertex | RSS bytes / vertex |
| ---: | ---: | ---: |
| 10³ | 155 | 290 |
| 10⁴ | 140 | 165 |
| 10⁵ | 135 | 146 |
| 10⁶ | **132** | **140** |

Measured, not computed. Against the ~96 B `vertex_t` plus a ~24 B slot/parent/header floor
(120 B), the real steady-state figure is **132 B**, converging from above as the fixed cost of
the upper tree amortizes — **+10 % over the floor**, which is the child vectors, the slot deque
and the allocator's size-class rounding. At 10⁶ vertices the graph holds **132 MB** of heap and
**140 MB** of RSS.

#### What could not be measured

- **The fan-1 `scale-deliver` arm does not run at 10⁶.** It needs an edge block per vertex, and
  the largest population in any other bench in this tree is **100**. `SCALE_SUB_MAX_N` gates it
  and the binary says so on stderr rather than emitting a row that describes a different
  topology. Where both ran, `scale-deliver` tracked `scale-store` within ~10 %, so the fan-0 arm
  carries the axis.
- **`find_ptr` and `register_vertex_key_span` are private**, so the timed calls are the public
  `find(span)` / `register_vertex_key(vector)` wrappers, which `graph.hpp` documents as wrapping
  those bodies once at the boundary. The wrapper is a constant, and a constant cannot produce a
  slope — but the absolutes carry it.
- **`scale-register` gets no round flip.** It is the one measurement that mutates the population
  it measures, so it is sampled over the tail of the build instead of as a round-robin arm; it
  is one observation window per N (up to 20 000 samples) rather than a best-of-3.

### `run_topics.sh` — the topic-count comparison, both spellings, both engines (#1485)

The published topic-count comparison compared **two different operations**. libtracer's
`inproc-path` row writes *by address* — a registry resolution inside every timed iteration —
while `bench_zenoh`'s row of the same name published through a **declared `Publisher`**
(until #1809 in the default sweep and #1910 in the grid), which is the bound form and resolves
nothing per put. A resolution term therefore sat inside one arm
and nowhere in the other, and the narrowing of the margin across the ladder could not be
attributed to either engine's topic scaling.

Both engines now emit both spellings over the same `kTopicLadder` (1 / 100 / 10 000):
`topics-bound` (pre-bound `vertex_handle_t` / declared `Publisher`) and `topics-addr`
(destination resolved inside the operation — pre-parsed `path_t` on one side, pre-built
`KeyExpr` on the other, so what is compared is per-operation *resolution* and not per-operation
*string parsing*). `run_topics.sh` alternates the engines, runs **both arm orders**
(`topics` / `topics-rev`), gives both engines the same number of rounds in the same loop,
reduces with `best_of_rounds.py`, and **fails loudly if `bench_zenoh` was not built** — a
missing opponent must never be reachable by a silent CMake `STATUS` line.

### Selecting a sweep (`bench_libtracer [mode]`)

Run with **no argument** for the full default sweep — that is what CI, `perf_gate.py` and
the gh-pages history store consume, and its row set is the one nothing may reorder. A
single recognised mode name runs that sweep **alone**, announcing itself on stderr as
`MODE <name>` before its first row so an A/B driver can assert it got the arm it asked
for. Anything else is **refused**: the binary prints the mode list to stderr and exits
non-zero without emitting a `RESULT` row.

That refusal is a measurement guard, not a courtesy (#1040). An unrecognised argument used
to fall through into the default sweep and exit 0 — so in an A/B against a binary built
from a commit that predates a mode, the candidate ran one axis for seconds while the
baseline ran every axis for minutes, both emitting well-formed rows under the same
`(mode, size, fan, ep)` keys for the harness to join on. A typo (`taget`) did the same.
`cpp/bench/test_bench_cli.py` pins it.

#### The payload ladder (#1806)

Every data-path family runs over `bench::kPayloadLadder` — 64, 984, 985, 1024, 4096, 16384 and
65536 B: `inproc` and `inproc-borrow` (the sizes `kSizes` lacks, after its rows), the four
`lkv-*` rows, `eptype-stream`, both `chain-*` arms and `fwd-demux-value` (the forward hop,
one link, keyed by its VALUE payload), and, since #1907, `inproc-pool`, `inproc-pool-borrow`
and `inproc-pool-batch` (the ladder sizes `kSizes` lacks, after their rows). 984 / 985 B straddle the heap's one-block boundary.
Above 8 KiB the operation budget shrinks in proportion to the payload
(`bench::ladder_budget`), and the `chain-*` / `fwd-demux-value` ladder rows take a quarter
of their binary's time budget each. The 16 KiB row of each family is a gated point, except
the three `inproc-pool*` families, which are charted and not gated.

#### Process shape: one fresh process per family, fixed allocator state (#1803)

The default sweep is no longer one process. It is a list of **families** (`kFamilies` in
`bench_libtracer.cpp` — `inproc-fan`, `inproc-size`, …, `lkv`, `lkv-aged`, `cliff-heap`,
`cliff-pool`), and the no-argument
run starts each one as its own child process, `bench_libtracer --family <name>`, in the
historical order, so the transcript keeps every row, ordinal and line shape. Every bench
process — the driver, each family, an isolated mode such as the `lkv` ratio report's, and
`bench_chain_delivery` / `bench_forward_demux` — first re-executes itself under one fixed
`GLIBC_TUNABLES` string (`bench_process.hpp`: mmap threshold 128 KiB, trim threshold 32 MiB,
8 arenas), because glibc otherwise slides those thresholds while a run is in progress.
`bench_store_sweep latency` (the gated `store-lat-*` rows) does the same. Each of those
processes records what it ran under as a stdout line ahead of its rows, `ALLOC <pinned|unpinned>
<GLIBC_TUNABLES>` (#1903): `perf_gate.py` prints it under the verdict, and `host_guard.py stamp`
writes it onto every history point beside the clock floor.

Why: every row used to share one process heap, aged by every row ahead of it in a fixed order,
so a row's value partly reflected its POSITION in the sweep. The 1 KiB regression appeared in
the full sweep and not in isolation for exactly that reason. Now each family starts from the
same empty heap whatever ran before it. A heap state that is wanted is built on purpose and
named: the `lkv-*-heap` rows are the **fresh** variant and `lkv-*-heap-aged` the **aged** one.
Every latency collector is also reserved and touched before its timed loop, so neither a
vector growth nor its page faults land inside a sample.

Each family is also tagged SINGLE- or MULTI-threaded (`bench_libtracer --families`).
When both arms support it, `perf_gate.py` times the two sets as separate invocations and
compares both A/B: every `--family-set single` run first, judged on foreign CPU time and
bench-slice pressure, then every `--family-set multi` run, judged on foreign CPU time only. A
MULTI family (`inproc-mt*`, `acl-inherit-d4-mt4`, `*alloc-mt*`) queues the bench's own
threads on the pinned CPUs, and the bench-slice pressure that raised turned gates INCONCLUSIVE
with 0% foreign load. A real intruder still shows as foreign CPU time on either set. The
gated MULTI points are `inproc-mt4/64/1/4`, `acl-inherit-d4-mt4/64/1/4`,
`poolalloc-mt1/64/1/1`, `poolalloc-mt2/64/1/1` and `poolalloc-mt4/64/1/1`.

The set also places the process (#1906). A SINGLE family narrows itself to one logical CPU,
the lowest of the mask it was started with (`bench::pin_to_one_cpu`), however it was started.
A MULTI family keeps the whole mask and sizes T from it (`bench::usable_cpus`), so it needs
its own invocation on the CPUs its threads should have: `perf-local` runs `--family-set
single` on CPU 2 and `--family-set multi` on CPUs 2-5, and `gate-pr` gives MULTI families
3-6. A whole sweep pinned to one CPU emits the MULTI rows at T=1 only.

`LIBTRACER_BENCH_FAMILY_SEED=<n>` runs the families in a seeded shuffled order (printed on
stderr as `FAMILY-ORDER`). It exists to check the isolation: a shuffled run must leave every row
inside its A/A spread. Each family also prints its own RSS delta on stdout, `RSS family=<name>
start_kb= peak_kb= delta_kb=` (#1808): the high-water mark minus the resident set it started
from, which replaces the whole-run `/usr/bin/time -v` max RSS (the harness's peak).
`bench_chain_delivery`, `bench_forward_demux` and `bench_store_sweep latency` print the same
line after their last row (`chain-delivery`, `forward-demux`, `store-lat`). Their start
figure is the high-water mark before the first row (`bench::peak_rss_kb`, one `getrusage`):
a `fopen`, or even an `open`/`read` of `/proc/self/statm`, ahead of their rows moved them
(#1908).

What each in-process row publishes as its delivery figure is pinned the same way, by
`cpp/bench/test_delivery_count` (`cmake --build build --target test_delivery_count`). It drives
`delivery_count.hpp` against a path-target topology with one edge naming a vertex that was
never registered — a quarter of the deliveries lost, with every `write()` still returning
success — and requires the counted figure to come out strictly below `publishes x fan-out`
and land exactly on what arrived. The healthy twin must then agree with the arithmetic, so
a regression to the derived figure fails the first case instead of passing both. A test
that only built a working topology would guard nothing: on an idle host the two figures are
identical at every width the sweep runs. The rows that count at a subscriber are held the same
way: the `eptype-stream`, `mixed` and `inproc-mt` topologies live in `delivery_count.hpp`, and
the test builds each one over a source it then makes refuse, and requires the counted rate to
fall below the publish rate (#1805, #1905).

Module compositions are surfaced as distinct `mode`s — "different approaches to
craft libtracer":

| mode | what it exercises |
| --- | --- |
| `inproc` | **write (store+notify+deliver)**: `write` → subscriber callback. Per message this pays one segment alloc + one memcpy (the owned view) + one LKV `value_t` block store + the await/readiness sequence bump, then delivers. *Not* zero-copy per message — that is `inproc-borrow`. **Below 1 KiB the segment alloc + memcpy is the producer's and sits inside the timed op; from 1 KiB (`bench::kProducerUntimedFrom`) the producer's buffers (`bench::kStagedBuffers` of them) are built before and freed after the timed region, each write takes a reference to the next one, and every phase of the row (throughput, per-op latency, `-batch` twin) times the write alone** ([#1905](https://github.com/avatarsd-llc/libtracer/issues/1905)). The free is kept out too because a window that freed its batch of large blocks back to back measured glibc coalescing them (2-3x the write at 4-16 KiB), which a producer building one value at a time never triggers. So from 1 KiB the row is flat in payload size, and it steps down at 1 KiB by the producer's share. The same rule holds for every row `run_inproc` emits (`inproc-path`, `inproc-pool`, the grid) and for `bench_zenoh`'s `Bytes` (shallow clones of buffers built once), so the payload charts compare like with like. |
| `inproc-deliver` | **deliver-only (`propagate`)**: the value is stored once, then each op is `graph_t::propagate(v)` — deliver the current LKV to the subscribers, no per-op store/alloc/copy. The semantic analogue of Zenoh's transient put (RFC-0008 edge transition). |
| `inproc-borrow` | the **loaned path** — a borrowed view: the producer copies no payload, but the bytes are lent, so the retaining vertex copies them once into the block it stores ([#3563](https://github.com/avatarsd-llc/libtracer/issues/3563)): the borrowed segment's header (`borrow_const`), the inline block and one S-byte copy per write. The row steps up with payload size from #3563 on; that step is the honest cost, not a regression. libtracer-only semantics: Zenoh's matched rows use its copying put. |
| `inproc-reused` | the **owned twin of `inproc-borrow`** ([#3563](https://github.com/avatarsd-llc/libtracer/issues/3563)): one owning segment built before the clock and written again and again. One link block per write and no copy at any size, so it is flat in payload size. A new series from #3563, with no history before it. |
| `inproc-path` | write **by path** (registry hash + lookup per publish) — the "many topics" cost. |
| `inproc-target-stored` / `inproc-target-handler` | the **path-target dispatch leg** — edges carrying a `target_key` (what a wire `SUBSCRIBER` produces) instead of a callback. Each delivery resolves the target in the registry, passes the fan-in ACL gate, clones the rope nothrow, then applies the target's own write effects: **~10x a callback edge** at fan-out. `stored` lands in a `STORED_VALUE`'s LKV, `handler` in a `HANDLER`'s `on_write`; the gap between them is the target's store. Every row above subscribes by callback, so read these against `inproc` at the same fan-out. `bench_libtracer target` runs the pair alone. Deliveries are **counted, never derived** ([#1481](https://github.com/avatarsd-llc/libtracer/issues/1481)): `handler` reads its own counter, and `stored` — whose delivery terminates in the target's LKV with nothing to count at — subtracts `graph_t::delivery_drops()` from the ceiling, which this leg needs more than any other because it drops on an unresolvable target, a denied fan-in gate and a failed nothrow clone, all with `write()` returning success. |
| `inproc-remote` | the **remote-subscriber dispatch leg** — edges admitted through `subscribe_wire` over `192.168.x.y:9000`-named links, delivered through an injected counting sink. The third of `dispatch_edge`'s legs and, until [#1448](https://github.com/avatarsd-llc/libtracer/issues/1448), the one no fan-out row touched: `inproc` subscribes callbacks whose cold half is null, and `inproc-target-*` names a local PATH whose cold half is null too. So the link NAME, the stored return route and the fan-in caller — everything a real deployment's subscription carries — were invisible to every published fan-out curve, and both #1442 and #1448 had to be priced elsewhere. Reached ONLY as `bench_libtracer fan-remote`, or as `fan-remote-size` (fan-out 8 and 1024 over the payload ladder, [#1941](https://github.com/avatarsd-llc/libtracer/issues/1941)), never in the default sweep: `perf_gate.py` and the history store join on the default run's keys and a new row there is a series with no history. Read it against `inproc` at the same fan-out. The sink's tally **is** the published delivery figure ([#1481](https://github.com/avatarsd-llc/libtracer/issues/1481)); it used to publish `publishes x fan-out` and then refuse to emit the row at all unless the tally matched, which deleted the point from the series over precisely the event a reader wants to find in it. A short count now lowers the figure and warns. |
| `inproc-pool` / `inproc-pool-borrow` | the same 1:1 write, but through an **injected `std::pmr::unsynchronized_pool_resource`** as `mr_` instead of the global heap — the pooled-vs-heap LKV persist, swept over payload at fan=1. Measured on this host the pool is ~19 ns **slower** (~104 vs ~85 ns/op): it is a determinism / bounded-ceiling lever, not a latency one, and the inversion flips only on an MCU allocator. Its no-heap claim is gated by the LKV-ROUTE count in `bench_forward_heap`; the `lkv` same-run throughput ratio (`perf_gate.py lkv_ratio_report`) is reported only, and no latency percentile gates it. |
| `inproc-mt{1,2,4,8}` | **n-cores (parallel-dispatch) axis**: T threads, each driving its *own* `graph_t` + endpoint over the zero-copy in-process path, measured for aggregate throughput + per-op latency under load. Each thread reuses one borrowed view over a stable per-thread buffer, so the producer allocates nothing; the write itself still allocates the stored-value block, from each thread's own heap arena. Thread counts are clamped to the CPUs in the affinity mask (`bench::usable_cpus`), so a narrow pin emits fewer rows. Deliveries are counted at each thread's subscriber (#1805). `ep` carries the thread count. |
| `acl-inherit-d4` / `acl-inherit-d4-mt4` | ACL-gated reads with inheritance (ADR-0050 cached effective-ACE merge) at depth 4 — the uncontended gate cost, and the shared-ancestor contended case at 4 threads. |
| `lkv-alloc-heap` / `lkv-alloc-pool` | **the segment allocation alone** — `backend.alloc` + `backend.destroy`, no payload moved. Like `lkv-store-*`, each column is its own measurement ([#1905](https://github.com/avatarsd-llc/libtracer/issues/1905)): throughput is the whole loop timed as one block, and p50 and mean come from a second, window-calibrated batch run of the same operation (picoseconds, every window at least 20 µs, p99 0), taken after the bulk loop. The ADR-0060 pooled-vs-heap ratio `perf_gate.py` reports (never gates), and a *null control* for the pair below: it shares their loop and their binary but never flattens, so an arm that moves while these stay at 1.00x is the flatten and not the host. |
| `lkv-store-heap` / `lkv-store-pool` | **the rope-to-contiguous copy** — `rope_t::materialize` over a 2-link rope (backend alloc + payload `memcpy`), pooled backend vs the default heap. Gated points since [#1250](https://github.com/avatarsd-llc/libtracer/issues/1250). **The name is misleading and is kept anyway:** the "store" is the *copy-store allocation*, NOT the LKV slot — there is no `graph_t`, no vertex and no last-known-value publish in this loop. A rename would end the `gh-pages` history series keyed on these names (the `fold-n*` → `fold-b*` precedent below), so the meaning is documented instead. Read it as "`materialize` got slower", never as "the LKV store got slower" — #1250 was triaged the wrong way round for exactly that reason. |
| `lkv-alloc-heap-aged` / `lkv-store-heap-aged` | the two `lkv-*-heap` operations again, on an **aged heap**: the `lkv-aged` family first fragments its process heap from a fixed seed (16384 blocks of 16–2063 B, every other one freed, the rest held live), then runs the same loops. The un-suffixed `lkv-*-heap` rows are the **fresh-heap** variant — they run first thing in their own process. Both heap states are chosen, not inherited from sweep order ([#1803](https://github.com/avatarsd-llc/libtracer/issues/1803)). No pool twin: the pool carves a static slab and never touches the heap. |
| `cliff-alloc-heap` / `cliff-alloc-pool` | **the allocator-cliff family** ([#1806](https://github.com/avatarsd-llc/libtracer/issues/1806)): one segment `alloc` + `destroy`, as `lkv-alloc-*`, but timed as a batch row (`bench::time_batches`, picosecond p50, every window at least 20 µs) at every size of `bench::cliff_sizes`: 960–1096 B in steps of 8 plus 985 B, and 2^k, 2^k − 48, 2^k + 48 from 64 B to 64 KiB. Families `cliff-heap` and `cliff-pool`, each in its own fresh process; the pool has one 64 KiB slot so its row should be flat. `perf_gate.py` judges each size against main and against its smaller neighbour (a new step over 1.75x fails when the row right of it is also slower than main). The exact half is `bench_forward_heap`'s `RESULT segdraw` rows: what one heap segment asks the allocator for at the same sizes, ratcheted exactly and checked against the 1032 B fast-path ceiling. |
| `stream-w1` / `-w2` / `-w4` | 1, 2 and 4 writer threads on ONE STREAM vertex (depth 16, one counting subscriber), #1713's single-lock admission under contention ([#1808](https://github.com/avatarsd-llc/libtracer/issues/1808)). Family `stream-mt` (MULTI), T capped by the affinity mask. Delivery counted at the subscriber after a covering sweep. |
| `stream-spill` / `stream-defer` | batch-timed per CYCLE (#1808): six `assign`s then one `write` whose take spills past `ring_take_t::kInline`; four `assign`s then one covering `propagate`. Family `stream`. The refused-spill deferral is an exact row in `bench_forward_heap` (`RESULT streamlock defer`). |
| `seam-class-c1` / `-c8` / `-c32`, `seam-direct`, `seam-fallback` | the allocation seam (#1808): 64 B `try_alloc` + `release` on a `pool_source_t` whose 64 B class is the last of C; and a full `bump_source_t` falling back to its upstream pool, against that pool alone. Family `alloc-seam`. |
| `seam-values` / `seam-tables` | the shipped host slab pool ([#1908](https://github.com/avatarsd-llc/libtracer/issues/1908)): `try_alloc` + `release` on `tr::mem::host_root()`'s value sub-pool (through the thread's cache) and table sub-pool (one class lock per request), at 64, 984, 985, 1024, 4096, 16384, 65536 and 65552 B and at 65600 B, the first request past the last class (64 KiB plus a segment header, [#1990](https://github.com/avatarsd-llc/libtracer/issues/1990)), which falls back to the root. Batch rows after the #1808 seam rows in family `alloc-seam`. Each refuses (exit 2) if its size's class decision is not the one the label names, or if a timed request was refused. Charted, not gated. The exact half is `bench_forward_heap`'s gated `RESULT seamclass` rows: the classes one write's segment and record select at each payload-ladder size. |
| `inproc-pool-batch` | the window-calibrated twin of the heap-view `inproc-pool` rows (#1808), in its own family so the quantized pool rows did not move. |
| `topics-bound` / `topics-addr` | the topic-count pair over `kTopicLadder` (1 / 100 / 10 000 topics): a write through a pre-bound handle, and a write by pre-parsed path. Family `topics`, last in the default sweep since #1809 so the Zenoh topic charts have their libtracer rows in every run; `run_topics.sh` still runs both arm orders for a verdict. Charted, not gated. |
| `mixed` | 128 topics, varied fan-out + payloads. |
| `net` | two processes over real UDP (`run_net.sh`). |
| `eptype-lean` | ep-type axis: minimal sink (see below). |
| `eptype-lean-cached` | ep-type axis: loaned / `out_cache` read (see below). |
| `eptype-stream` | ep-type axis: `STREAM`-role vertex (see below). |
| `fold-b1` … `fold-b8` | n-layer-folded axis: same total bytes folded across N segments (see below). |

> **Retired: `loopback` and `routers-h{1,2,4,8}`.** Both benchmarked the ROUTER-flood
> `bridge_t` envelope, deleted with the bridge itself in
> [ADR-0040](../../docs/adr/0040-net-plane-is-explicit-source-routed-only.md) — the net plane is
> explicit-source-routed `FWD` only. Neither mode is emitted today
> (`bench_libtracer.cpp:inproc is the zero-copy graph dispatch`, `bench_libtracer.cpp:benchmarked the ROUTER-flood`); `bridge_t`, `router_wrap`, `router_unwrap`, `kMaxHops`,
> `export_vertex` and `run_routers` survive in `cpp/core/` and `cpp/bench/` only inside comments
> and `cpp/core/CHANGELOG.md`'s record of their removal — not one declaration, definition or
> call of any of them is left (`grep -rn` over both trees, 2026-08-08), and the
> two-process `bench_libtracer_net` was retired with them (`cpp/bench/CMakeLists.txt:# bench_libtracer_net (two-process`). FWD
> forward cost is now measured by `bench_forward_heap` + `bench_transport_iov` + the `fwd_*`
> tests; multi-hop end-to-end delivery is the `net` harness.

### ep-type (endpoint-dispatch-class) axis (#96 / ADR-0032)

A fourth axis over the *dispatch class* a write takes to an endpoint, measured on one
fixed workload (**64 B, fan-out 1, 1 endpoint**) so the three classes are directly
comparable. Each emits a `RESULT` line whose `mode` names the class (same 12-field
shape, so `collate.py` / `perf_gate.py` still parse). **The names are provisional**
(the class boundaries are what matter); the map to the underlying paths is:

| ep-type | maps to | what it exercises |
| --- | --- | --- |
| `eptype-lean` | minimal sink (`inproc`) | plain write+deliver to a `STORED_VALUE` vertex, heap view per publish. |
| `eptype-lean-cached` | loaned / `out_cache` (`inproc-borrow`) | the loaned path — a borrowed view: no payload copy, but a segment header and a stored-value block per write. |
| `eptype-stream` | `STREAM` role | each write appends to the bounded history ring (retention work) *then* fans out — strictly more work than lean. Deliveries are counted at the subscriber, so a shed entry lowers the rate (#1805). |

Expected cost ordering: **lean-cached** (fastest: no payload copy) < **lean** < **stream**
(heaviest — pays history retention on every write). lean / lean-cached reuse the
existing `inproc` / `inproc-borrow` code paths, re-emitted under the `eptype-*` tag (the
original lines still print).

### n-layer-folded (fold-depth) axis (#96 / ADR-0032)

The **last** axis, over the L0/L1 zero-copy *composition* itself (ADR-0016): how does
the cost scale with the **fold depth** — how many memory layers / segments a value is
**folded across**? A `rope_t` is a chain of views over segments, so the "same" value
can live as one flat segment or as a rope of N links. We sweep the fold depth
**N ∈ {1, 2, 4, 8}** while holding the **total bytes constant (512 B)**: at N=1 the value
is one flat 512 B segment, at N=8 it is an 8-link rope of 64 B segments — identical
bytes, different fold depth. Per op we serialize the folded value for egress the way a
transport does — build the scatter-gather descriptor (`rope_t::to_iovec`, spans into the
N segments, no copy) and walk it. Because only the fold depth varies, the delta isolates
the **view-chain walk / scatter-gather** cost.

| mode | fold depth | what it exercises |
| --- | --- | --- |
| `fold-b1` | 1 (flat) | a single contiguous segment — one link to walk. |
| `fold-b2` | 2 | a 2-link rope of the same total bytes. |
| `fold-b4` | 4 | a 4-link rope of the same total bytes. |
| `fold-b8` | 8 | an 8-link rope of the same total bytes — most scatter-gather work. |

Expected trend: cost **rises** with fold depth — more folds ⇒ more links to gather/walk
⇒ higher per-op time and lower throughput, even though the byte count is fixed. (This is
the cost the rope *trades for* zero-copy composition; the win is that those bytes are
never copied.) **The naming "n-layer-folded" /
"fold depth" is provisional** (the depth sweep is what matters); each line keeps the
12-field shape so `collate.py` / `perf_gate.py` still parse. `size` carries the constant
total bytes (512); `fan` and `ep` are 1.

The `b` in `fold-b*` is **batch-amortized**, and the rename was not cosmetic. The rows
were `fold-n*` and timed ONE ~11 ns operation between two `steady_clock` reads, so all
four widths published `p50=30` — the chart was four identical flat lines and the fold
cost it exists to show was invisible. The batch form resolves them (~1 / 2 / 4 / 6 ns).
The old series were ended rather than continued, because the number means something
different now.

#### Batch rows: picosecond figures, a 20 µs window floor, and the clock floor (#1804)

Every batch row — `fold-b*`, the `-batch` twins, `path-parse`, `chain-*`, `fwd-demux-*` and
`bench_store_sweep`'s `store-lat-*` rows (#1904) — times through one loop, `bench::time_batches`
in `bench_common.hpp`:

- the batch is sized by **window** (`calibrate_batch_for_window`, aimed at 40 µs), never by
  the plateau rule, and **every** kept window is at least 20 µs. A shorter one means a stall
  misled the calibration into too small a batch, so the batch doubles and the samples restart
  (the NOTE line counts these as `recalibrations`). Only a short window at the largest batch
  aborts the run, because then the compiler deleted the work or the harness is broken;
- each sample is `window / batch` kept as a `double` in **picoseconds**, never integer-divided,
  and the RESULT row prints p50 and mean in ns with three decimals. The integer division it
  replaces stepped a 3–20 ns row in whole nanoseconds, a 5–30 % grain;
- the p99 column is 0: a percentile of batch means measures interference between batches, not
  the tail of one operation.

The `lkv-*` rows time their whole loop as one block, so they have exactly one measurement:
**throughput** (also charted as ns/delivery). Their p50 and mean columns read 0; they used to
repeat `1e9 / ops` truncated to whole ns, which the gate counted as three legs agreeing. The
ungated bulk-window benches follow the same rule (#1904): `bench_fanout_clone_storm`,
`bench_await_wakeup_storm`, `bench_rx_source_topology`,
`bench_writer_fanin` and `bench_hazard_node` print their rate and 0 in every latency column,
and `bench_hazard_node` no longer follows its rows with a `RESULT_TAIL`. `test_perf_gate.py`
fails any bench source that builds a `Summary` from one figure repeated, any gated binary that
calls the plateau calibrator, and any gated binary that does not print its clock floor.

Each run also prints its **clock floor** ahead of its rows: `CLOCK <res_ns> <sample_ns>`, the
clock's `clock_getres` resolution and the measured cost of the pair of clock reads one timed
sample pays. Every RESULT parser skips the line; `perf_gate.py` prints it under its verdict, and
on bench-local `host_guard.py stamp --clock-from` writes it into every point's host descriptor,
which the Performance page shows in each point's tooltip.

- **Throughput** — back-to-back publishes; `deliveries / elapsed`, where the deliveries
  are **counted at the subscriber on both sides**, never inferred from `publishes x
  fan-out`. Each engine's timed window therefore ends only once every delivery it owes has
  landed, and each prints a stderr warning naming any point that came up short. The two
  engines reach that same guarantee differently and the difference is not a handicap:
  libtracer dispatches inline (`write()` returns after the last subscriber callback), so
  its publish loop *is* the delivery loop. The Zenoh harness spins on the receive counter
  inside the window until the backlog drains, which covers a delivery made on a runtime
  thread; the `NOTE zenoh-runtime` line after each Zenoh row shows how much the runtime
  threads actually ran (#1809). On the in-process rows they ran for 0 ns in every window
  measured: intra-session delivery happens on the putting thread, as libtracer's does.
- **Latency** — one publish at a time (publish, wait for receipt, repeat); p50/p99/mean.
- **Best-of-rounds, both engines.** The published comparison runs the whole grid several
  times and keeps each point's best observation (`best_of_rounds.py`). Contamination on a
  shared runner is one-sided — a busy neighbour can only make a round slower — so the best
  round is the estimator closest to what the code does, while a median is an estimate of
  how busy the host was. Both engines are executed in the same loop the same number of
  times: giving one arm N tries and the other one shot would be a thumb on the scale.
  The **tail** rows (p999 / max) are deliberately *not* best-of-ed — see the tail note on
  the results page.
- libtracer builds at **`-O3`** (Release); Zenoh is the upstream **prebuilt** zenoh-c
  release binary, so "both at `-O3`" was never quite true — both are optimized builds
  measured in one pass, which is what parity actually rests on. Neither side gets
  `-march=native` or LTO. Both run under `bench_conditions.py` with the same CPU pin, which
  Zenoh's runtime threads share with the putting thread.
- **Matched semantics (#1809).** Every compared row is produced the same way on both sides:
  - **One fresh process per engine and family.** `bench_zenoh` runs its default sweep as
    families (`inproc-fan`, `inproc-size`, `inproc-path`, `inproc-fan-mid`, `topics`), each
    in its own child process under the pinned allocator tunables and with a session of its
    own, as `bench_libtracer`'s families of the same names run. Each family prints an
    `RSS family=zenoh-<name>` line beside libtracer's `RSS family=<name>`.
  - **Equal payload bytes.** A Zenoh put carries `bench::value_wire_bytes(S)` bytes: the
    `S`-byte value plus the 4-byte VALUE TLV header libtracer writes (6 bytes from 65 536 B).
    `bench_libtracer` aborts if its encoder ever disagrees with that function. Rows are still
    keyed by `S`, and MB/s still counts `S`.
  - **Resolution against resolution.** Zenoh's `inproc-path` puts through `Session::put` on
    a pre-built `KeyExpr`, as libtracer's writes by a pre-parsed path; until #1809 it used a
    declared `Publisher`. The bound pair is `topics-bound`, now in both default sweeps, so
    the `topics-bound` / `topics-addr` charts need no separate run.
  - Every row of the compared families has its match, the payload ladder above 1 KiB
    (984 / 985 / 4096 / 16 384 / 65 536 B) and the mid fan-outs (16 to 512) included.
  - **The `grid` mode matches the same way (#1910)**, and it is the one the docs build
    publishes. Each engine runs its grid in ONE process, under the pinned allocator
    tunables, so the two shapes are the same. Both binaries narrow `grid`, `topics` and
    `topics-rev` to one logical CPU, as a single-threaded family does; `bench_zenoh` does it
    before its session starts, so the runtime threads inherit the pin. Zenoh's grid
    `inproc-path` rows put by key, resolved on every put, like its family rows; until
    #1910 they used a declared `Publisher`, so the published topic-count pair compared
    libtracer's per-write resolution with Zenoh's bound handle.
- **Where the remaining asymmetries point.** Two are worth naming because they run
  *against* libtracer, not for it. The charted `inproc` row does strictly more work than
  the Zenoh row beside it — it persists the value as the last-known-value and bumps the
  await/readiness sequence, neither of which Zenoh's transient put does (`inproc-deliver`
  is the closer semantic match and is charted separately). And Zenoh runs a multi-threaded
  runtime against libtracer's single thread, so a loaded host taxes the Zenoh arm harder.
  Against those: Zenoh is a *routing* engine being measured on its intra-session shortcut,
  and it carries session and key-expression machinery in the window that an in-process
  graph write has no analogue for. Discovery is the one thing the harness does equalize —
  multicast scouting is switched off, because libtracer runs no discovery subsystem at all
  and leaving it on would put a background thread and real multicast traffic inside the
  timed window on one side only.

## Results

The comparison is **generated in CI on every docs build** and published — with
interactive **absolute-value** charts (throughput / latency / bandwidth vs fan-out,
payload, and topic count, libtracer and zenoh-c as two series on shared axes) — on the
**[Performance page](https://avatarsd-llc.github.io/libtracer/docs/performance.html)**. No
numbers or figures are committed here on purpose: absolute values are runner-dependent,
so the only honest snapshot is the one CI just measured, stamped with its commit + runner.
Run `./grid.sh` to reproduce the same charts locally in `preview.html`.

## How to read the numbers

- **Absolute, not ratios.** Both engines are measured in the same pass on the same
  runner, so the two curves are directly comparable; you read the real numbers off the
  axes rather than trusting a single speed-up figure. Shared-runner variance is real —
  read trends and orders of magnitude, not the third digit.
- **In-process, what each mode actually does:** the charted `inproc` row is libtracer's
  `write` — per message it heap-allocates one segment, memcpys the payload into it,
  stores it as the last-known-value (one `make_shared`), bumps the await/readiness
  sequence, then delivers. It is **not** a zero-byte publish. The zero-copy claims are
  the *other* modes, each measured separately: `inproc-borrow` hands off a borrowed
  view (no payload copy, but a borrowed-segment header and a stored-value block per
  write), and fan-out beyond 1 clones views by
  refcount (subscribers share the segment — no per-subscriber copy). `inproc-deliver`
  (`propagate`) moves no bytes per op because the value is already stored — the
  semantic match for Zenoh's transient put, which runs its full sample machinery but
  neither persists the value nor bumps a readiness sequence. The differences show up
  most on the **fan-out** axis; on the **topic-count** axis the engines are close —
  the charts show exactly where each holds.
- **Network transports:** CI also publishes a **UDP** and **TCP** comparison — a separate
  publisher and subscriber **process** per engine over the real loopback path (the same
  two-process topology for both, so it is fair). **WebSocket** is built but held out of the
  published charts: libtracer's WS transport shows order-of-magnitude single-run latency
  jitter under this bench. **QUIC** needs the `-DLIBTRACER_WITH_QUIC` module (msquic + TLS).
- **Caveats:** single machine; absolute numbers are representative of the runner.
