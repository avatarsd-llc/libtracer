# Test & benchmark methodology

> How the numbers on the [results page](performance.md) and the
> [history page](performance-history.md) are taken. Both pages link here rather than
> repeat it.
>
> It describes the experiment behind each chart, never the chart.

libtracer's central claim is a **sub-microsecond, zero-copy dispatch substrate**
that stays byte-exact across three independent native cores. A claim like that is
only worth the harness that keeps it honest, so the harness is treated as a
first-class artifact: every number on the Performance page is **measured on the CI
runner, auto-published on each docs build** ([ADR-0032](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0032-continuous-cross-core-perf-conformance-matrix.md)),
and the ones that matter are **gated** — a regression turns a pull request, or
`main` itself, red.

Two ideas run through everything below:

1. **A value is only comparable within one measurement surface.** The surfaces use
   different harnesses, processes, and units. Nanoseconds from the in-process
   bench are not comparable to nanoseconds from the network bench; bytes from the
   allocator probe are not RSS. Never compare across surfaces.
2. **Absolute numbers are a trend signal; the gate is always a same-runner
   relative comparison.** Shared CI runners vary roughly **2×** in raw speed
   depending on which machine is drawn, so raw chart height is a *direction*, not
   a verdict. Every hard gate compares two builds **measured on the same runner in
   the same pass**, where the machine's speed cancels out.

---

## The measurement surfaces

Every number belongs to exactly one of these. They are deliberately kept separate
so a value is never silently compared against an incomparable one. Which surface a
harness serves, and which chapter it lands in, is the surfaces table on the
[history page](performance-history.md) —
joined from the instrument registry in `cpp/bench/gen_results_page.py`, so it cannot
disagree with the benches on disk.

### 1 · Cross-core conformance (correctness, not speed)

The three native cores — the C++ **golden reference**, and the from-scratch
TypeScript and Rust reimplementations — must agree **byte-for-byte**. A shared set
of versioned conformance vectors (`conformance/vectors/v1`) is decoded and
re-encoded by every enabled core; the driver diffs the results, and a single
`DISAGREE` fails CI
([ADR-0028](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0028-native-cores-kept-consistent-by-conformance-vectors.md)).
This surface measures **truth, not time** — it is what lets every timed surface below
trust that a fast C++ number describes the same protocol the other cores speak.

### 2 · In-process latency & throughput (the dispatch thesis)

`bench_libtracer` exercises the hot path — resolve a vertex, write a value, notify
and deliver to subscribers — entirely in one process, and reports per-operation
**latency** (p50 / p99 / mean nanoseconds) and **throughput** (deliveries or
publishes per second). It sweeps three axes independently:

- **fan-out** — subscribers per write (dispatch amortization);
- **payload** — value size in bytes (copy cost);
- **topic count** — number of registered vertices (registry / resolver pressure).

Several named *modes* isolate distinct costs on the same axes:

- `inproc` — the full write (store + notify + deliver). **Below 1 KiB it includes the
  producer's own work**: each op allocates a segment and copies the payload into it before
  the write. **From 1 KiB it does not**: the values are built ahead and freed afterwards, off
  the clock, and the row times the write alone, so above 1 KiB the row is the library's and
  flat in payload size. The Zenoh rows build their
  payload on the same side of the clock at every size;
- `inproc-borrow` — the loaned-view path: no payload copy, but **not** allocation-free —
  each write allocates a segment header for the borrow and the block the vertex stores;
- `inproc-deliver` — deliver-only (`propagate`), value stored once;
- `inproc-path` — **write-by-path**, resolving the registry on *every* write. This
  is a deliberate **resolver canary**, not a hot pattern: real code resolves a path
  once and writes through the held handle. Judge dispatch cost against `inproc` /
  `inproc-borrow`, never against `inproc-path`.
- `inproc-target-stored` / `inproc-target-handler` — the **path-target** dispatch leg:
  edges carrying a target key instead of a callback, which is what a wire `SUBSCRIBER`
  produces (the callback form is host-SDK sugar). Each delivery resolves the target in
  the registry, passes the fan-in ACL gate, clones the rope nothrow, and applies the
  target's write effects — measured at roughly **10× a callback edge** at fan-out. The
  `stored` / `handler` pair separates the target's own store from the dispatch itself.
- `stream-w1` / `stream-w2` / `stream-w4` — 1, 2 and 4 writer threads on **one** STREAM
  vertex, its single stripe-lock admission under contention; delivery
  is counted at the subscriber. `stream-spill` times a write whose take is wider than the
  in-frame slots (it spills), and `stream-defer` a burst of `assign`s delivered by one
  covering `propagate`; both per cycle, batch-timed.
- `route-handle-egress-mt1` / `-mt2` / `-mt4` — **retired** with the route handle (see
  [Retired series](performance-history.md#retired-series)).
- `seam-class-c1` / `-c8` / `-c32`, `seam-direct`, `seam-fallback` — the allocation seam's
  two decisions: finding a block's size class among C classes, and a full `bump_source_t`
  falling back to its upstream pool (`seam-direct` is that pool alone).
- `seam-values` / `seam-tables` — the shipped host slab pool: one `try_alloc` +
  `release` on the value sub-pool (through the thread's cache) and on the table sub-pool
  (one class lock per request), at every payload-ladder size, at 65552 B and at 65600 B,
  the first request past the last class (64 KiB plus a segment header), which falls
  back to the root. Each row refuses to print if its size's class decision is not the one its label names, or if a timed request was
  refused. Charted, not gated.
- `inproc-pool-batch` — the window-calibrated twin of the heap-view `inproc-pool` rows.

Every mode above except the `inproc-target-*` pair subscribes with an in-process
callback, so a fan-out curve reads the **callback** leg unless its mode says otherwise.

Not every row has a `-batch` twin. The `inproc` fan-out and payload sweeps, `inproc-borrow`
and the `inproc-path` topic sweep publish one beside each per-op row; `inproc-pool` has its
own family for it (`inproc-pool-batch`); the comparison grid, `topics-*`, `inproc-deliver`,
`inproc-target-*`, `eptype-*`, `mixed` and `inproc-mt*` publish the per-op row alone.

This is the surface that carries the microsecond thesis — the zero-copy substrate
([ADR-0016](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0016-substrate-zero-copy-layer-namespaces-no-templates-through-seam.md))
delivering values as loaned `view_t`s — and the one the per-PR gate watches most
closely.

**Process shape.** Each family of the sweep (the fan-out ladder, the payload ladder,
`lkv`, …) runs in its **own fresh process**, under one fixed set of allocator settings
(`GLIBC_TUNABLES`: mmap and trim thresholds, arena count), and records them in its output
as an `ALLOC` line, which the gate prints and every history point carries. No row inherits
a heap aged by the rows ahead of it, so a row's value does not depend on its position in the
sweep. A heap state that matters is a named row instead: `lkv-*-heap` runs on a fresh heap
and `lkv-*-heap-aged` on a deliberately fragmented one.

**Counted, kept and listed once.** Every delivery rate in this sweep is counted at the
receiver, never computed as publishes × fan-out: a STREAM ring that sheds an entry still
lets `write()` succeed, so only a count can show the shed. Timed results that
nothing reads (the `lkv-*` copy, the `path-parse` result) pass through an empty `asm`
clobber so the compiler cannot delete the work. The `dce-canary` family checks that a
timed chain is not deleted: a dependent chain eight times longer must time at least four
times longer, or the run fails. It does not prove the clobber itself is load-bearing. Each
key is emitted once: `inproc/64/1/1` comes from the payload sweep only.

### 3 · Memory footprint (allocations counted, not sampled)

A different instrument entirely. `bench_forward_heap` replaces the global allocator
with a counting wrapper and **arms it around exactly one operation**, so these are
*exact* allocation counts and byte totals — not statistics, not sampling. Bytes are
read from `malloc_usable_size`, so a resident figure is what the allocator really
holds rather than what the caller asked for. A block allocated inside the window is charged
at its request's **exact-fit** usable size (glibc's own rounding: 8 B header, 16 B alignment,
32 B minimum chunk). When glibc hands back a larger leftover chunk whole, `malloc_usable_size`
reads more, and which chunks are left over depends on what ran before the window, so the
same binary would read `vertex_app5_static` as 288 or 295 B/vertex from run to run. The
coarse process-level number beside them
is each family's **RSS delta**: every `bench_libtracer` family runs in its own process and
prints `RSS family=<name> start_kb= peak_kb= delta_kb=`, the high-water mark minus the
resident set the family started from, so it is that family's footprint rather than the
harness's peak. The single-family binaries
`bench_chain_delivery`, `bench_forward_demux` and `bench_store_sweep latency` print the same
line (`chain-delivery`, `forward-demux`, `store-lat`) after their last row. Their start
figure is the process's high-water mark before the first row, one `getrusage` call, because
any read of `/proc` ahead of their rows moves them.

Beside the per-vertex probes, `bench_forward_heap` prints RAM **per callback edge**
(`edge_callback`), **per wire subscriber edge** (`edge_wire`), **per link** (`link`, one
router child) and **per 1 KiB value** (`vertex_value_1k`), each over 256 units and multiplied
by 1000 so a fraction of a block survives the division; the heap blocks **per write** at every
payload-ladder size, from the injected source and from the global heap; the **size classes**
one write selects (`seamclass`: its segment and its record, each rounded to its class in the
host slab pool's `config_t::kSizeClasses`, with the blocks no class serves counted apart); and
the STREAM write's **stripe-lock sections** per write, for one, two and four writers, a
spilling write and a refused spill (counted through `--wrap=pthread_mutex_lock`, the
instrument the STREAM lock test uses).

**Per object, not per slab.** A default graph draws its tables from the host slab pool
(ADR-0083), so a counting window
over a default graph sees whole slabs (64 KiB and up, one per size class a growing table
first reaches), not the object it is pricing. So the gated `vertex`, `vertex_app5`,
`vertex_app5_static`, `edge_callback`, `edge_wire` and `vertex_value_1k` probes run on a graph
injected with
`tr::mem::heap_source()` (and `vertex_value_1k` mints its segments through a backend over
that same source): every block is then its own counted `operator new`, which is what a build
without the slab pool (an MCU) pays per object. The same windows on a default graph are still
printed, ungated, as `RESULT slabfoot <what> live_x1000= blocks_x1000= n=` (the two app-table
rows have no such twin; `slabfoot vertex` already prices a leaf's slabs), so the slab cost
stays visible.

Two invariants sit on this surface, and **the scope of the armed window is part of the
first one**. The steady-state forward hop's *own* work must touch no heap — the two-plane
forwarding model
([ADR-0038](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0038-net-plane-performance-model-two-plane-forwarding-and-buffer-lifetime.md))
requires it — so `bench_forward_heap` arms the counting allocator around one hop and CI
runs it at `ZEROHEAP_MAX=0`: on a **contiguous (single-link)** frame the hop dispatches by
offset, builds its replacement heads in fixed stack buffers and its gather table in a stack
`iov` array, and a single stray `malloc` inside *that* window fails the job.

Two terms sit **outside** that window, so this is not the claim that a forward hop is
heap-free end to end. The gate drives `capture_transport_t`, a stub link that only sums the
spans it is handed, so the shipping transports' `::iovec` table is never assembled —
`transport_udp` and `transport_tcp` each hold 16 spans inline and spill to the heap above
that, measured at **17 caller spans / ~288 B** by `bench_transport_iov`. And the
**multi-link rope** arm gathers into a block array drawn from the injected receive source,
because the sub-span count is the sender's choice and is known only at run time — nothrow,
so an exhausted heap drops the frame rather than aborting, but not allocation-free. Read
the two benches together; neither is sufficient alone. A terminus, by contrast, *may*
allocate
([ADR-0041](https://github.com/avatarsd-llc/libtracer/blob/main/docs/adr/0041-terminus-arena-decode-span-contract.md))
and is measured rather than gated. The per-vertex resident figure is the one the
constrained profile lives or dies by (a ~16 KB RAM budget on the ESP32 target),
which is why it is a series of its own rather than folded into RSS.

### 3b · Routing & delivery (the network plane, per frame)

The in-process surfaces above measure the graph. A separate set of benches measures the
**network plane** — what a frame costs between arriving and being applied — because the two
move independently and an improvement to one can hide a regression in the other. They cover
the three shapes a frame takes: a transit hop that never resolves, a cold terminus resolve,
and the steady-state chain delivery that dominates a running system — a `FWD{WRITE}` addressed by
the subscription edge's chain, which shrinks by one element per hop and needs no state at any hop.

Every bench on this surface reports latency **and** exact allocation counts, and every one
calibrates its own batch size against the host clock rather than hardcoding a number: a
routing operation costs the same order as `clock_gettime`, so timing one operation at a time
measures the clock instead of the code.

The build-to-build history is measured on the bench-only aligned build
(`-falign-functions=64`) from the commit that merges #2188 (the aligned bench build) on,
so every series steps at that commit because of the flag, not a code change (see the
gate's alignment rule below).
`bench_forward_demux` and `bench_chain_delivery` are recorded into the build-to-build
history alongside the in-process series, so a routing or delivery regression shows up as a
trend rather than being noticed later. They emit the same `RESULT` rows as `bench_libtracer`,
so they need no separate aggregation. `bench_chain_delivery` drives every frame through
the child's **receiver ctx**, the way a link's receive thread delivers it, and asserts so
before timing: the public by-name `on_frame` door is one production frames never take. Their transcripts are tolerated-empty — a bench that
fails to run must not cost a commit its whole history point — but an empty one emits a build
warning naming the file, because a silently-empty transcript is otherwise a green job that
recorded nothing.

#### Retired series

COMPACT delivery left the protocol and the router with RFC-0032, which removes RFC-0004
§E.1 (`ADVERTISE`, `COMPACT`, `HANDLE_NACK` and the per-link handle tables), so the series that
measured it have no code left to run. They stay in the build-to-build history as a closed record, and
their rows are not comparable to anything after the cut.

| Series | What it measured | Why it ended |
| --- | --- | --- |
| `compact-forward/*`, `compact-terminus/*` (`bench_compact_delivery`) | the Nth `COMPACT` frame on an already-advertised binding: a forward hop that swaps the label and re-emits, and a terminus that resolves it locally | the frame and its label store were deleted; `bench_chain_delivery`'s `chain-forward/*`, `chain-terminus/*` and `chain-delivery` RSS line took their gate points |
| `route-handle-egress-mt1` / `-mt2` / `-mt4` | producer threads sharing one advertised route-handle flow | the egress reuse read belonged to the handle table |

The delivery every flow takes is chain delivery, a `FWD{WRITE}` addressed by the
subscription edge's chain, which each hop consumes one element of. It holds no state at any hop, so
there is no warm/cold split, no first-frame advertise and no stale-label repair to price. Its
cost is bytes: the frame is larger on every hop but the last, by 11 B per remaining PAIR
element (RFC-0029 §5.2). RFC-0032
(§3) accepts this multi-hop byte cost: the bench **reports** it rather than vetoing it, with `BATCH` (`0x80`) available to the application as the way to
amortise headers on a steady flow. The chain-against-COMPACT comparison behind that is
RFC-0032's evidence (§8), not a series here; the standing rows are `chain-forward/*` and
`chain-terminus/*` (`bench_chain_delivery`) and `fwd-demux-*`. Row-level history of the retired
series stays in the bench history, not in these pages.

### 4 · libtracer vs Zenoh (absolute, best of 3 rounds, same runner)

A side-by-side against [Eclipse Zenoh](https://zenoh.io) (zenoh-c, peer mode). Both are
measured **on the same runner in the same rounds** — libtracer compiled from source at
`-O3`, Zenoh as the upstream prebuilt `zenoh-c 1.10.0` release binary that
`cpp/bench/fetch_zenoh.sh` downloads (we do not build it, so its optimization profile is
upstream's, not ours). The whole grid is swept **3 times** and each point keeps its best
observation across those rounds (`cpp/bench/best_of_rounds.py`): contamination on a shared
runner is one-sided — a busy neighbour can only ever make a round slower — so the best
round is the estimator closest to what the code does, while a median would be an estimate
of how busy the machine was. Both engines are executed in the same loop the same number of
times; giving one arm N tries and the other one shot would be a thumb on the scale rather
than a measurement. The **tail** rows (p999 / max) are deliberately **not** reduced this
way — a minimum p999 would advertise the calmest moment the host ever had as though it
were a worst case — so those are left as measured. And the charts plot **absolute**
throughput / latency / bandwidth — both engines as series on shared axes. There are **no
speed-up ratios**: every point is a measured number you can read off directly. Fairness is
discussed in its own section below, because a naive put-vs-write comparison would be
misleading.

The topic-count rows above 256 topics take **fewer samples**, the same for both engines
(`bench::endpoint_budget`). Each row is capped at 200 000 operations and then scaled by
256 / topics. So 1024 topics gets 50 000 puts and 10 000 latency samples, and 4096 topics
gets 12 500 puts and **2500 latency samples**. Zenoh's put by key resolves against every
declared subscription, so a fixed count cost 33 s per row at 4096 topics and most of the
sweep's wall time. Read the p99 and tail of those rows with that sample count in mind.

### 5 · Cross-core codec (like-for-like across implementations)

Each native core runs the *same* per-vector decode→encode roundtrip over the shared
v1 vectors, reported as the **median across all vectors** (one decode + one encode =
one roundtrip). Because the input is identical for all cores, this is a genuine
like-for-like codec comparison across implementations; a core whose toolchain is
absent in a given build degrades to a note rather than failing the docs build.

---

## The metric taxonomy

Across the surfaces, a measurement is one of the following dimensions. Each has a
distinct instrument, and a distinct rule for *what a "worse" number means*.

| dimension | unit | instrument | direction | status |
| --- | --- | --- | --- | --- |
| **latency** | ns (p50 / p99 / mean) | wall-clock per op, `bench_libtracer` | lower better | gated ✅ per-PR + push |
| **throughput** | deliveries/s, publishes/s | ops / elapsed, `bench_libtracer` | higher better | gated ✅ per-PR + push |
| **alloc bytes** | bytes & count per op | counting allocator, `bench_forward_heap` | lower better | forward hop gated ✅ = 0; other probes tracked |
| **memory footprint** | live bytes / vertex, edge, link; RSS delta per family | `malloc_usable_size` balance + `RSS family=` lines | lower better | gated ✅ per-vertex, edge and link (+2% same-runner); RSS tracked |
| **wire bytes** | encoded frame bytes | TLV frame size over the v1 vectors, codec surface | lower better | being promoted to a first-class series |
| **CPU** | work per op | per-op cost on a pinned core | lower better | latency is today's proxy; dedicated counter planned |

Three notes on reading this table honestly:

- **Latency vs CPU.** Today's per-op cost is measured as **wall-clock latency on a
  quiesced, core-pinned runner**, which on an idle machine is a close proxy for CPU
  work. A dedicated cycles/CPU-time counter is a finer instrument for the same
  dimension; where a chart is labelled "CPU" it means per-op compute isolated from
  I/O and wait.
- **Wire bytes are a codec property, not a dispatch property.** They come from the
  encoded size of a message over the wire (the TLV frame), measured on the same v1
  vectors the codec surface uses — so they are comparable across cores and
  independent of runner speed.
- **Alloc bytes vs footprint.** *Alloc bytes* is the transient heap a single
  operation churns (gated to zero on the forward hop). *Footprint* is the resident
  memory the graph holds at rest (per-vertex live bytes, whole-run RSS). A design can
  be zero-churn yet heavy at rest, or lean at rest yet allocation-happy per op — so
  the two are tracked separately and never summed.

---

## What actually stops a regression

Absolute nanoseconds vary ~2× with the runner drawn, so the gates are all
**same-runner relative** comparisons, where machine speed cancels. Three jobs, three
thresholds, one hard invariant:

| mechanism | when | comparison | threshold | effect |
| --- | --- | --- | --- | --- |
| **per-PR hard gate** ([`perf_gate.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/perf_gate.py)) | every PR | PR build vs `main` build, **one runner, interleaved A/B per family** | per row, **instructions per operation** past **3× the row's A/A spread, floor 0.5%** (cycles and ns reported, never deciding) · per-vertex bytes **+2%** — *and* a bootstrap 95% interval on the median pair ratio that excludes 1; no counter = INCONCLUSIVE | fails the PR |
| **ratchet** | once per landing batch on `main` (one replica) and nightly (three) | HEAD vs the last benched `main` commit, **on the pinned bench host** | same as above | **advisory** — each replica reports (see the tier note below) |
| **forward-hop zero-alloc gate** | every CI run | absolute | `> 0` allocations on the forward hop | fails the build |
| **soft trend alert** | per `main` commit | vs previous point, **one repeat on the pinned bench host** | series drifts past **125%** | a comment, *not* a verdict |

**Verdict tiers.** The comparison is the same wherever it runs; what a caller declares is
whether a breached ratchet may *stop the job*. `perf_gate.py --tier blocking` fails on a
breach, `--tier advisory` prints the identical numbers and the identical verdict line and
exits 0 — with a `::warning::` annotation, so an unenforced breach is never quiet. The tier
is **not** a second, looser threshold set: an advisory run reports exactly what a blocking
run would have said. The per-PR gate is blocking; the ratchet's replicas are advisory,
because a single noisy run should not carry a verdict alone and the ruled escalation
(two of the nightly's three replicas agreeing) is not built yet. A push runs one replica,
which reports and decides nothing alone. Omit the flag and you get
**advisory** — the safe default for a maintainer's own machine, where the bar was never
calibrated; every CI invocation declares its tier explicitly and a unit test fails the
build if one does not.

Details that make these trustworthy:

- **Only a clean run may PASS or FAIL.** Every *timed* bench execution — inside
  `perf_gate.py` and in the transcript steps of both perf workflows — runs through one
  classifier,
  [`bench_conditions.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/bench_conditions.py),
  which samples the conditions around it and records them: the measured CPU's **foreign
  time** (busy time in `/proc/stat` — including irq and hypervisor steal — minus the bench
  process's own CPU time), the bench's **involuntary context switches** (the
  `nonvoluntary_ctxt_switches` counter), and **CPU pressure** over the execution itself
  (the growth of the PSI `some total=` stall counter between start and end, as a share
  of the wall time — not `avg10`, a 10 s moving average a short execution would inherit
  from the run before it). An execution shorter than 0.5 s is too short to measure a
  share on and is judged on foreign time alone, and a multi-threaded execution, which
  raises pressure itself, has its pressure recorded but not scored. The pressure that decides, pinned or not, is the
  **bench slice's** `cpu.pressure` (`/sys/fs/cgroup/bench.slice/cpu.pressure`): the bench
  CPUs are that slice's alone, so host-wide `/proc/pressure/cpu` says nothing about them
  and is recorded for information only (maintainer ruling, 2026-10-26, after host-wide
  pressure dropped every pair of a quiet live A/A). Where a bench slice is expected (a
  pinned run, or `BENCH_SLICE` set) but its `cpu.pressure` cannot be read, the execution is
  contended: the guard fails closed. Only a run where none is expected (unpinned, with
  `BENCH_SLICE` unset, such as a hosted runner) is judged on foreign time alone. An execution is
  **contended** when foreign time exceeds **2 %** of its window or pressure exceeds **5**;
  a contended execution is re-run, up to three attempts, and the first clean one is kept.
  The per-PR gate judges **each family's own window**: a pair whose execution
  stayed contended is dropped for that family, both arms, and the family is judged on its
  other pairs. Only when a family that emits a gated row loses more than two of its pairs
  (and, outside the per-PR gate, when any execution is still contended after its last
  attempt) does the gate print **`PERF: INCONCLUSIVE`** instead of PASS or FAIL — the comparison's numbers still print,
  marked `?` as unverified — and the blocking tier exits 3 so the job is re-run rather than
  merged on an unverified green. On the pinned host the same verdict is stamped next to the
  host descriptor on every recorded point (and so in every chart tooltip), and a contended
  sample carries the `CONTAMINATED` flag: it stays in the store as evidence, but it never
  counts as coverage and never enters the rolling-drift baseline. A host whose load average
  never settles flags its sample the same way rather than skipping it. The trend charts are
  not a gating consumer: on a flagged sample they keep off the line only the rows that failed
  their own A/A check or are outliers against their own neighbours, and draw those
  rows as marked suspect points. GitHub-hosted runners
  cannot be isolated: they run unpinned, their conditions are read over the whole affinity
  set, and the interleaved A/B remains their primary defence. The allocation-count
  instruments (the zero-alloc gate, the memory probes, the RAM censuses) are exempt —
  load cannot move a count.
- **The pinned host's A/A bracket.** Each bench-local sample runs the same
  `bench_forward_demux` binary before and after the measured run, about 45 one-second rows
  (throughput and p50 per point). The whole sample is flagged `CONTAMINATED` when the
  **p75 row** disagrees by more than **6 %** or **any single row** by more than **15 %**
  (`AA_RUN_P75_BAND` and `AA_RUN_ROW_CAP` in
  [`host_guard.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/host_guard.py)),
  and the flag records the measured p75 and max. The worst row alone is not the test: on a
  clean host the median row sits near 0.9 % and two rows of 45 can still exceed 6 %. Rows
  over 6 % are marked one by one for the charts, whatever the sample's verdict.
- The per-PR gate watches **forty canonical points** — a representative slice of the
  fan-out / payload / topic sweeps plus a fold-width point, one per *gated* family
  (`inproc` and `inproc-borrow` share one), so a pullback on any of those legs is caught and
  not just the 1:1 write. They are **not** the whole dispatch surface, and this page should
  not be read as claiming they are: `inproc-deliver`, the `-batch` twins and the `eptype-*`
  sweep's two **lean** arms are measured and charted but **ungated**. A pullback confined to
  those ships without the gate objecting. They are
  `perf_gate.py`'s `POINTS`, named here in full because this page is hand-written and a
  bare count says nothing about what is covered. Every one is decided on instructions per
  operation, its cycles and time reported beside it (#3559). Each is keyed
  `mode/payload/fan-out/endpoints`: `inproc/64/1/1` — the canonical 1:1 write;
  `inproc-borrow/64/1/1` — its zero-copy twin, the same write handed a *borrowed* view
  instead of an owned copy; `inproc/64/1024/1` — the
  1024-subscriber fan-out loop; `inproc-path/64/1/8192` — the resolver canary, one
  registry lookup per write across 8192 registered vertices; `mixed/0/6/128` — the
  composed topology, 128 topics whose fan-out varies 1–16 (mean 6) over payloads of
  1 B–8 KiB, which is why its payload column reads 0; `fold-b4/512/1/1` — the L0
  fold walk, 512 bytes held constant across four rope links and timed over a batch; and
  `lkv-store-heap/64/1/1` + `lkv-store-pool/64/1/1` — the L1 **rope-to-contiguous copy**
  (`rope_t::materialize`: one segment allocated from the backend plus the payload
  `memcpy`), against the default heap and against a pooled backend;
  `lkv-store-heap/1024/1/1` + `lkv-alloc-heap/1024/1/1` — the same copy and the bare
  alloc/free on the default heap at 1 KiB, where the heap backend's segment layout
  changes; and
  `inproc-target-handler/64/8/1` + `inproc-target-stored/64/8/1` — the **path-target**
  dispatch legs at fan-out 8, edges carrying a target key rather than a callback, which
  is the leg a wire `SUBSCRIBER` actually takes; and three **multi-threaded** rows at four
  threads, `inproc-mt4/64/1/4` (parallel dispatch, one graph per thread),
  `acl-inherit-d4-mt4/64/1/4` (ACL-gated reads under a shared ancestor) and
  `poolalloc-mt4/64/1/1` (the thread-safe pool's alloc/free under contention), with the
  pool's one- and two-worker rows `poolalloc-mt1/64/1/1` and `poolalloc-mt2/64/1/1`; and seven
  **16 KiB payload-ladder** rows, one per data-path family: `inproc/16384/1/1`,
  `inproc-borrow/16384/1/1`, `lkv-store-heap/16384/1/1`, `lkv-store-pool/16384/1/1`,
  `eptype-stream/16384/1/1`, `chain-forward/16384/1/1` and `fwd-demux-value/16384/1/1`
  (the forward hop keyed by its VALUE payload rather than its frame size); and eight
  **store-latency** rows from `bench_store_sweep`, the p50 of each of its
  four workload legs — the rope forward hop, a graph write, a composed subtree read, and all
  three — on the NARROW and the WIDE store profile: `store-lat-narrow-net-fwd/32/1/1`,
  `store-lat-narrow-graph-write/32/1/1`, `store-lat-narrow-graph-read/32/1/1`,
  `store-lat-narrow-full/32/1/1`, `store-lat-wide-net-fwd/32/1/1`,
  `store-lat-wide-graph-write/32/1/1`, `store-lat-wide-graph-read/32/1/1` and
  `store-lat-wide-full/32/1/1`. The workload writes a 32 B value, the only size the sweep
  has, so no store row above 1 KiB exists to gate. These rows are batch medians in
  picoseconds; they print their counts per operation over the same windows, and gate on the
  blocking tier like every other point, at the cost of about one second per gate.

  The multi-threaded rows are timed in their own invocation (`--family-set multi`), after
  every single-threaded one, and that invocation is judged on **foreign CPU time only**.
  Their own threads queue behind each other on the pinned CPUs, which raises the bench's own
  CPU pressure with nothing foreign present; scoring that pressure would turn about one gate
  in three INCONCLUSIVE. A real intruder still shows as foreign CPU time and still makes the
  verdict INCONCLUSIVE. Every other invocation is judged on foreign time and pressure.

  The `lkv-store-*` rows are gated because they are downstream of `rope_t::materialize`,
  which every path that flattens a rope takes — branch and field writes, `op_resolve` reads,
  FWD delivery emission, the RX span sink — and no other gated point is. The 1 KiB heap rows
  are gated because the 64 B and 1 KiB rows can move in opposite directions: a 1072 B request
  misses glibc's 1032 B per-thread cache, so a segment layout that speeds up the 64 B row can
  make the 1 KiB one about 2x slower. They are read out of `RESULT` rows the default sweep already emits,
  so they add no wall-clock. Note the name: `lkv-store-*` measures the **copy-store
  allocation**, not the last-known-value slot. Each `lkv-*` row's columns are separate
  measurements of one operation: its **throughput** times the whole loop as one block, and
  its **p50 and mean** come from a second run of the same operation in window-calibrated
  batches, in picoseconds.

  Beside those rows sits the ADR-0060 **pool check**, and it is not a speed ratio. The
  pool's acceptance has one goal: it never takes an allocation from the system heap. The
  **LKV-ROUTE** gate in `bench_forward_heap` checks exactly that. It runs
  the pooled alloc/free loop under the global operator-new counter and requires the pool
  arm to reach the heap **zero** times at 64 B and 1 KiB, with the heap arm as its control
  (it must reach the heap on every cycle, or the probe is blind). CI also runs it with
  `LKV_ROUTE_BREAK=1`, which routes the pool arm to the heap on purpose, and requires it to
  fail. That count is the only blocking pool check; a slower pool path is caught as the
  `lkv-store-pool/64/1/1` row above.

  The timed pool/heap ratio (`lkv-alloc-pool` over `lkv-alloc-heap`) is **printed, and
  never fails**, because it measures the runner: across 254 best-of-3 readings on the CI
  runners with healthy code, the 64 B ratio ran **1.4x–6.5x** (median 3.0x, bimodal), and
  main and an identical candidate read 2.1x and 1.6x in the same session. The per-PR report keeps the pairing so main's same-session
  ratio sits beside the candidate's. `cpp/bench/test_perf_gate.py` pins that no ratio fails.

  The `inproc-target-*` pair is gated at **fan-out 8** and nowhere else, for two measured
  reasons. Fan 8 sits exactly on `vertex_t::kInlineFanout`, the no-heap small-fan-out
  boundary, so it is the width that prices the narrow-fan snapshot path. And a layout control (the same
  source rebuilt at three `-falign-functions` settings) measured this row as the most
  layout-**stable** point of the whole sweep, **0.62%** across placements against ~15% for
  `fold-b4`, so the false-red risk from code placement is near zero here. Both legs are
  gated because `stored` carries the same shape as `handler`, and it reads reliably because
  [`host_guard.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/host_guard.py)
  rejects contaminated windows. Like the
  `lkv-store-*` pair they add **no wall-clock**: the default sweep already emits both rows
  at every fan width, so this is two more keys read out of output already collected. A
  fan-8 row times and counts the whole 8-subscriber publish (~640 ns and ~800 ns p50
  respectively, against per-delivery costs of ~62–80 ns), so its figures are per publish,
  not per delivery.

  `eptype-stream/64/1/1` is on the list too, and the reason it is gated while its two
  siblings are not is the whole point of adding it. `eptype-lean` and `eptype-lean-cached`
  are the `inproc` and `inproc-borrow` code paths *re-emitted* under an endpoint-type
  name — already gated, twice over, so gating them again would buy correlated evidence
  rather than coverage. `eptype-stream` is not a re-emission: it is the only point on the
  list that declares a bounded history depth, and therefore the only one downstream of the
  **`STREAM` role's retention work**. Nothing else on the list touches that path, so without
  it a pullback confined to retention would pass every gate. It costs **no
  wall-clock**: the default sweep already emits the row (about **190 ns** p50 and mean
  over five best-of-rounds on a busy 31-core host).

  **What the row prices.** Under RFC-0025 §4.6.1 Amendment 2 **a producer never queues** —
  the queue belongs to the party that wants depth, so the ring lives on the **receiving**
  vertex and the admission runs *after* the last-known-value publish rather than before
  fan-out. The gated row therefore times the receiver leg of "one 64 B write into a
  depth-16 stream vertex": retire the entry the depth intent pushes out, admit the new one
  by reserving its retained width against that vertex's own injected block source, and
  append.

  **The append-and-admission leg is read as a gap, not as a series of its own.**
  `eptype-stream` and `eptype-lean` are the same write at the same payload, fan-out and
  topic count, emitted from the same pass of the same binary and banked as separate series
  on the *Endpoint-type family* card — so the distance between the two lines is the
  receiver-ring cost, over the whole recorded history, with the runner shared by both arms.
  Two things that leg does **not** price, stated because a reader would otherwise assume
  them covered: a reservation is **handed straight on** when a retiring entry has the shape
  the new one needs, so a steady uniform stream costs its source zero `try_alloc` calls per
  write and this row measures the admission *bookkeeping*, not an allocator round-trip; and
  the resident footprint of the receiver's ring state has no memory probe. A bench for the
  shape-changing admission path — where the carried reservation cannot be reused and
  `try_alloc` fires on every write — **does not exist**, and neither does one for the ring's
  resident bytes. Both are gaps in this page, not numbers it is withholding.

  Seventeen of the forty come from OTHER bench binaries, because a routing or delivery
  pullback moves none of `bench_libtracer`'s rows. They are `chain-forward/64/1/1` and
  `chain-terminus/64/1/1` — a stream delivery's forward hop and its terminus over the PAIR
  chain, from `bench_chain_delivery`; and
  `fwd-demux-fixed/61/1/1` and `fwd-demux-scan/61/64/64` — the fixed-slot and scanning
  arms of the FWD demux, from `bench_forward_demux`; plus the two 16 KiB ladder rows from
  those binaries, named above; the eight store-latency rows from `bench_store_sweep`,
  also named above; and `door-rt-read/64/1/1`, `door-rt-read/16384/1/1` and
  `door-rt-write/64/1/1` — one request round trip through a door, the requester's door,
  token and reply match plus the responder's terminus, from `bench_door_round_trip`. A
  baseline that predates that binary reads those three as not gated. Each `POINTS` entry names the binary that produces it. The chain and
  demux binaries emit the same 12-column `RESULT` format; `bench_store_sweep`'s
  `RESULT_STORE_LAT` row is folded into that shape by the gate. This costs three extra
  processes per arm per pair.

  The points are `mode` values of the benches described above, and the numbers are
  their `size` / `fan-out` / `endpoint` columns. The binaries are run **family by
  family** (`bench_libtracer --family NAME`, and each sibling binary as one step), and
  each family's pairs run back to back, **ABBA** — `A B / B A / A B / …`, eight pairs,
  alternating which one starts — so the two arms of a pair are seconds apart and a slow
  window in the machine is shared by both rather than donated to whichever one holds it.
  A single-threaded family is pinned to **one logical CPU** (the first of `BENCH_CPU`, or
  `BENCH_CPU_SINGLE`; unpinned, the lowest CPU of its mask, which the family picks itself);
  a multi-threaded family runs on the whole `BENCH_CPU` set as its own invocation, sizes its
  thread count from that affinity mask, and runs after every single-threaded one. In the
  advisory **ratchet only**, the single-threaded steps are **sharded** across the four bench
  CPUs (`BENCH_SHARD=4`, #2467): four steps run at once, one per CPU, and each step runs all
  of its pairs, both arms, on its CPU, so the two sides of a comparison always share a core.
  An A/A of the same build, sharded against all on one CPU, moved no row by more than 4.9%
  (p75 0.47%), the rows above 1 KiB included, but the per-pair null spread widened from
  1.00% to 1.48% (median row), so the sharded ratchet is less sensitive than the PR gate,
  which stays serial on CPU 3. Multi-threaded families start only once the
  sharded phase is over, and so still have every bench CPU to themselves. Because
  the baseline is *the same PR's `main` rebuilt on the same runner in the same pass*, the
  comparison is machine-neutral.
- **The gate measures an aligned build (#2175).** Both arms of the PR gate, and both arms of
  the push ratchet, are configured with `-DCMAKE_CXX_FLAGS=-falign-functions=64` (`perf.yml`'s
  `BENCH_CXX_FLAGS`): library and bench binaries alike start every function on a 64 B
  boundary. A change that only moves code (a hot loop that crosses a 64 B boundary because
  something before it grew) then cannot move a row past its threshold. On #2165 such a shift
  failed `inproc/64/1024` at x1.034 against x1.030 with no instruction added to the loop.
  What this does not catch: a layout-only regression *in the shipped build*, which is
  unaligned. That is invisible to the gate by design, as is a layout-only speed-up. A
  regression that adds work, or that changes data layout (a new cache miss, false sharing),
  still moves the aligned build. The flag is bench-only: no `CMakeLists.txt` carries it, the
  shipped and default builds never see it, and `perf-local`'s published series stays on the
  default build. The ratchet's HEAD arm *is* aligned, and it feeds the push history at
  `/dev/bench/`: every series there steps at the commit that merges #2188 (the aligned bench
  build) and from then on describes the aligned build, not the shipped one, so a step at that
  commit is the flag and not a code change. `test_perf_gate.py` checks that every timed arm
  in `perf.yml` takes it.
- **The deciding figure is instructions per operation (#3559).** Every gated row prints a
  `RESULT_PMU` line beside its time: the **user-mode instructions** (`instructions:u`) and the
  **user-mode core cycles** (`cycles:u`) over the same work, divided by its operations, from
  two hardware counters the bench opens with `perf_event_open` (user mode only, so
  `perf_event_paranoid` 2 allows them; pinned, so never multiplexed; inherited by every thread
  the bench starts, so a multi-threaded row counts its workers). A batch row counts its kept
  windows, a quantized row its sample loop (the operation plus the loop's two timer reads and
  sample store, the same code on both arms), and a row whose samples are taken on worker
  threads counts the workers' whole phase. A count does not move with the core clock, and the
  bench host's cores run anywhere from 1.2 to 4.12 GHz, so a time A/B there carries frequency
  noise that is not the code's; the TSC timer (#3558) counts at a fixed reference rate and its
  ticks are not cycles. **Cycles and nanoseconds are printed for every row, with their own
  per-pair ratio, and never decide.**
- A row fails when the **median of the per-pair instruction ratios** candidate/baseline is
  past the row's threshold, a **bootstrap 95% confidence interval** on that median (2 000
  resamples of the pairs, seeded) **excludes 1**, and the arms' **second-best** samples are
  past it too. The threshold is **per row**, from an **A/A run of main against main** on the
  bench host
  ([`cpp/bench/instr_null.json`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/instr_null.json)):
  **3×** the row's worst per-pair |ratio − 1| in that run, **floor 0.5%**; a row the bank does
  not carry yet takes 2% and the report says `unbanked`. The A/A run is a gate run whose two
  arms build the same source (the gate writes every pair's figures with `--samples-out`, and
  `perf_gate.py bank-null` banks them and prints the A/A table: per row, the median and spread
  of instructions, cycles and ns, and the threshold). Re-bank when a gated row is added. A
  re-bank PR names in its body the gate run whose samples it banked, and the reviewer checks
  that run; the file is `bank-null`'s output, unedited. No lint guards the bank: the 2% cap
  below bounds how far a re-bank can widen a threshold (x1.06).
- **A row whose A/A spread is past 2% is UNJUDGEABLE.** Its count is not near-deterministic,
  and a threshold wide enough to hold the noise would pass a real regression (a 7% spread
  would derive x1.21). It never widens the threshold and never passes: the run is
  INCONCLUSIVE. The two gated rows past the cap today, `poolalloc-mt4/64/1/1` and
  `poolalloc-mt2/64/1/1` (four or two workers contend for one pool lock, so the retry count
  spreads 7.0% and 14.6%), are listed in `perf_gate.py`'s `INSTR_REPORT_ONLY`: reported, and
  named on every run, not judged, whether or not the bank carries them yet. Every other row the
  gate's binaries count is a gated point, a ladder sibling of one (the same mode at another
  size, fan-out or endpoint count), or a mode `REPORT_ONLY_MODES` lists with its reason; a
  counted row that is none of these fails the gate by name, so a new row is gated or listed
  in the PR that adds it (#3674). The A/B bench in
  `perf-local.yml` applies the same cap and marks such a row UNJUDGEABLE; any REGRESS row
  makes that step fail.
- **A counter that cannot be opened is INCONCLUSIVE.** A host with no virtual PMU, or a
  `perf_event_paranoid` above 2, prints `unavailable` for every row, and the gate renders
  INCONCLUSIVE (blocking tier: exit 3). It never falls back to time. Only the self-hosted
  bench host has the counters, so only there is the gate blocking; on a hosted VM, which has
  no PMU, it runs at the advisory tier, and its INCONCLUSIVE (no counter, or a TSC that failed
  verification) exits 0. A hosted leg records ns only, and its history carries no count. A candidate that prints
  no count for a gated row fails, like a missing row (#1847); a baseline that predates the
  count, or counted a different span, is named and not gated for that run.
- **A host with no counter can count in software, and that never gates.**
  `cpp/bench/soft_count.py` runs the single-threaded gated rows under callgrind, which counts
  the same on any machine, and `soft-count.yml` does it on a hosted runner for every batch. It
  reports a higher count and never fails on one. Its counts are compared with each other
  only: valgrind presents its own CPU and runs one thread at a time, so the multi-threaded
  rows, cycles, cache effects and contention still need the bench host.
  A push to `main` records its counts in a store of their own, `dev/bench-count/data.js`. The
  recorded value is the instruction count. A row the bench host has timed also shows an
  estimated time, the count multiplied by that row's own picoseconds per instruction
  (`cpp/bench/soft_count_ps.json`, with each row's worst error). One rate for every row does
  not work: a target write and a fold differ by about three times. The estimate moves only
  when the count does, so it is not evidence about time.
- **What instructions give up.** The count is of user-mode instructions only. A slowdown that
  adds none (kernel work, cache misses, an atomic or fence in place of a plain store,
  mispredicts, a slower `memcpy` per byte) does not fail the gate; it shows in the reported
  cycles and ns, and in the trend charts, which record all three figures per row. A
  multi-threaded row's count includes its workers' spin-waits and contended retries, so its
  A/A spread, and with it its threshold, is wider than a single-threaded row's. Sizes of the
  cliff family past the 64 KiB last class are served by the host's malloc, whose state flips a
  process between two instruction counts, so they are reported and not judged.
- **The layout readout.** The timed rows' layout null (`aa_null.json`, the last bank of the
  timed gate, #2906) no longer decides anything. The gate prints it beside a row's time as
  `layout ±x%`, and the
  [step detector](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/step_detect.py)
  applies it to the merge-by-merge history, where a timed step inside it is reported as
  `within layout null`.
- **The payload ladder.**
  Every data-path family is swept over 64 B, 984 B, 985 B, 1 KiB, 4 KiB, 16 KiB and 64 KiB:
  `inproc`, `inproc-borrow`, the four `lkv-*` rows, `eptype-stream`, both `chain-*` arms
  and `fwd-demux-value`, and the pooled-backend `inproc-pool`, `inproc-pool-borrow` and `inproc-pool-batch` rows. The two-process network
  rows sweep every power of two from 64 B to 32 KiB, and 16 B, on both engines; the stream
  transports (`net-tcp`, `net-ws`) add 64 KiB, which UDP cannot carry because a 64 KiB
  datagram is over the IPv4 limit. 984 and 985 B sit either side of the heap's one-block boundary (984 B
  plus the 48 B segment header is glibc's 1032 B per-thread-cache ceiling). Ladder rows run
  after a family's other rows, so they do not move them. Above 8 KiB the
  operation budget shrinks in proportion to the payload, and the `chain-*` and
  `fwd-demux-value` ladder rows run at a quarter of their binary's time budget, so the
  ladder adds seconds to a sweep rather than minutes. Only the 16 KiB rows are gated, and
  not the `inproc-pool*` or network ones.
- **The allocator-cliff family.**
  `cliff-alloc-heap` and `cliff-alloc-pool` time one segment alloc/free, each family in its
  own fresh process, at every size of the cliff ladder: 960–1096 B in steps of 8 plus 985 B,
  and 2^k, 2^k − 48 and 2^k + 48 from 64 B to 64 KiB. They are batch rows (picosecond p50,
  every window at least 20 µs). The gate judges every size against main at the same size on
  instructions per operation, like any other row (sizes past the 64 KiB last class are
  reported only, see above).
  The exact half is the **segment-draw ratchet**: `bench_forward_heap` counts what one heap
  segment asks the allocator for at every ladder size (draws, total bytes, largest block),
  which is `mem_heap_request_size_test` promoted to a gate. No draw may pass the 1032 B
  fast-path ceiling unless the payload alone does, and no count may grow against main.
  A segment that put its header and payload in one block fails it at 985 B (one 1033 B
  draw). The timed rows do not, on this host: with glibc 2.39 a 1033 B request costs about
  as much as two cached draws in a fresh process, so the 2x step the 1 KiB copy-store rows show does not
  appear in an alloc-only row timed this way. The count is what holds the boundary.
- Each arm's own range across the pairs is printed for the deciding figure, and the
  baseline arm's copies that spread past x1.10 on p50 are named as a placement A/A. Neither
  gates.
- The same gate additionally checks **five memory probes** (`perf_gate.py`'s
  `MEM_POINTS`, named here in full because this page is hand-written and a bare count
  rots): `vertex` — a leaf at rest, its tables drawn per object (see *Per object, not per slab*); `vertex_value` — the increment one LKV write
  adds; `vertex_app5` — a leaf carrying a *copied* five-field app-field table, drawn per
  object; `vertex_app5_static` — the *borrowed* twin of that table (ADR-0058), likewise; and `reg_escape` —
  the global-heap blocks a runtime registration takes that the graph's injected
  `memory_resource` never sees (ADR-0039 / RFC-0014), pinned at zero outright
  (`MEM_ZERO_POINTS`: any block or byte fails, whatever the baseline). Each ratchets
  on two quantities: **live bytes** per vertex, tolerant at **+2%** because it is
  host-allocator-dependent, and the **number of heap blocks**, which is host-independent
  and therefore ratchets *exactly* — one extra block is a regression, full stop. All come
  from the counting allocator (`bench_forward_heap`), so they are exact rather than
  sampled and need no repetition at all, with the baseline binary probed same-runner via
  `--baseline-bench-fwd`. Supplying that binary for one arm and not the other **fails**
  the gate as a wiring error; supplying it for neither prints an explicit `SKIP` — a
  probe that cannot run never passes silently.
- The **exact rows** are gated beside them, on counts alone: the four RAM probes
  `edge_callback`, `edge_wire`, `link` and `vertex_value_1k` (`perf_gate.py`'s
  `RAM_POINTS`), the blocks per write, and the STREAM stripe-lock sections. Against main, no
  block or section count may grow at all and live bytes may not grow past the same +2%; a
  row main emits that the candidate does not fails. The STREAM admission's claims are
  checked with no baseline: a steady STREAM write, a spilling one and two or four concurrent writers each
  take **exactly one** stripe-lock section per write, the steady write takes nothing from the
  global heap, and a write whose spill is refused delivers nothing until the next write.
  The `seamclass` rows ratchet the size classes
  each write selects on the host slab pool's table: blocks, requested bytes, class bytes and
  oversize blocks per write may not grow at all, and a write of up to a 64 KiB payload may
  draw no oversize block: the last class holds that payload's segment, header and all.
- A per-vertex cost a **ratified clause already prices** is not a pullback, and the memory
  ratchet has one narrow way to say so: a **charged step** (`perf_gate.py`'s
  `MEM_CHARGED`), declared per probe, in bytes, naming the clause that charges it. A
  charge absorbs *at most* its own bytes — a step of exactly that size passes, one byte
  more fails and the failure names the unpriced remainder — and it is **printed on every
  run**, spent or not, so an allowance can never be a gate that quietly moved. It also
  expires by construction: the paired baseline is built from `main`, so once the step
  lands there the delta is zero, the charge prints as `UNSPENT`, and the entry is deleted.
  It is not a tolerance: it does not scale, does not accumulate, and is not a budget to
  spend later.
- The gate's decision rules have their **own unit tests**
  ([`cpp/bench/test_perf_gate.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/test_perf_gate.py)),
  run in the same CI job before anything is timed, pinning both directions: the recorded
  false-failure sample sets must pass, and the recorded real regressions must still fail.
- The **ratchet** re-runs that gate on the pinned bench host, HEAD against the last benched
  `main` commit, so a reported regression may come from any commit of the landing batch, not
  only its last: one advisory replica per landing batch, three nightly. Its verdict is
  advisory, but a row that regressed on instructions turns the run red and is tracked in one
  issue per row, titled `perf ratchet: <row> instructions`
  ([`ratchet_issue.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/ratchet_issue.py)):
  a later run that sees the same row regress comments on that issue with its numbers instead
  of opening another. Issues are filed on a FAIL only; an INCONCLUSIVE run says so in its
  summary and files nothing. The first passing run closes the open tracking issues. The
  2-of-3 agreement over the nightly's replicas is not built yet.
- **An intended instruction cost is accepted by a re-pin.** The PR that adds the instructions
  raises that row's pin in
  [`cpp/bench/instr_pins.json`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/instr_pins.json)
  in the same diff, with the reason in the PR body, and the reviewer judges it. A pin
  multiplies the row's threshold, on `gate-pr` and in the ratchet, so the first ratchet run
  after the merge passes and closes the row's tracking issue. A pin spends once: it applies
  only against a baseline whose own `instr_pins.json` lacks it (a raised pin, only by the
  increase), so a later PR that adds a second cost to the row fails like any other. Once the
  baseline carries the pin the gate says it is spent, and the entry is deleted. A ratchet run
  that is INCONCLUSIVE is red and closes nothing, so it never becomes the next baseline, and a
  pass against the first-parent fallback closes nothing either. A re-pin is the only way a pin
  moves: `tools/check_instr_pins.py` (the `lint` job) fails a diff that adds or raises a pin
  without changing compiled code in a tree `perf.yml` measures, and a pin without a reason.
- The **forward-hop zero-alloc gate** is the one **absolute** gate: it is a
  structural invariant, not a speed target. Steady-state forwarding must allocate
  nothing, so the threshold is literally zero.
- The **soft alert** compares *across* runners, so it is only a prompt to look at
  the trend, never a merge-blocker.

The per-PR gate never compares against a *recorded* number at all: both binaries are
in hand on the runner, so every sample on both sides is drawn in the same interleaved
rotation, minutes apart at most. Without a baseline binary there is nothing to compare,
and the gate refuses to run.

---

## Fairness in the Zenoh comparison

An honest side-by-side has to account for the two engines doing *different amounts
of work per operation*.

- **Deliveries are counted at the subscriber on both arms.** Neither engine's delivery
  figure is inferred from `publishes x fan-out`. Each side's timed window ends only once
  every delivery it owes has landed, each reports what its subscribers actually received,
  and each prints a warning naming any point that came up short. The two engines reach
  that guarantee differently, and the difference is not a handicap: libtracer dispatches
  inline, so `write()` returns only after the last subscriber callback and its publish
  loop *is* its delivery loop, while the Zenoh harness spins on the receive counter inside
  the window until the backlog drains, so a delivery made on a runtime thread is still
  inside the window. Each Zenoh row is followed by a `NOTE zenoh-runtime` line with its
  runtime threads' CPU time over the window: on the in-process rows it is 0 ns, so
  intra-session delivery happens on the putting thread there, as libtracer's does. This
  matters because the arithmetic form would not merely be imprecise, it would be
  unfalsifiable: libtracer's wide-fan-out snapshot truncates to its inline prefix when its
  overflow reserve fails, and its HANDLER and STREAM legs shed an entire fan-out on a
  clone or ring-append failure — in every one of those cases `write()` still returns
  success, so a `publishes x fan-out` figure would report deliveries that never happened
  and nothing in the harness would contradict it.

  The libtracer-only rows — the `inproc-target-*` pair and `inproc-remote`, which have no
  Zenoh row beside them — are counted on the same terms. `inproc-target-handler` and
  `inproc-remote` count at their consumer like every other row. `inproc-target-stored`
  has no consumer to count at — its delivery terminates in the target's last-known-value,
  and hanging a counting subscriber off each target to see it would add an edge per target
  to the topology being timed — so that one subtracts `graph_t::delivery_drops()` from the
  ceiling instead. That is a measurement rather than a restatement of the arithmetic
  because RFC-0025 §4.4 forbids an unaccounted shed: every leg that drops one of those
  deliveries counts it.

- **Write does strictly more than put.** libtracer's `write` row also **persists**
  the value (it becomes the vertex's last-known-value) and bumps the `await` /
  readiness sequence on every op. Zenoh's `put` is transient delivery only. So the
  libtracer *write* row is charted against a Zenoh row that does **less** semantic
  work — the `inproc-deliver` (`propagate`) series is the apples-to-apples
  counterpart: value stored once, each op only delivers, matching put semantics. Both
  libtracer series are shown so the reader sees the full-work and the like-for-like
  number side by side.
- **The topic-count rows must agree on how the destination is spelled.** libtracer's
  `inproc-path` row writes *by address*, so a registry resolution sits inside every timed
  iteration; a Zenoh row that published through a **declared `Publisher`** — the bound form,
  which resolves nothing per put — would put a resolution term inside one arm and nowhere in
  the other, and any narrowing of the margin along that ladder could not be attributed to
  either engine's topic scaling. The `topics-bound` / `topics-addr` pair
  (`cpp/bench/run_topics.sh`) measures **both** spellings on **both** engines over the same
  ladder — pre-bound handle / declared publisher, and destination resolved inside the
  operation — so the resolution term is visible as its own difference instead of hidden
  inside one arm. What is compared is
  per-operation *resolution*: the `path_t` on one side and the `KeyExpr` on the other are both
  pre-built, because charging one engine for a string parse the other hoisted is the same
  mistake in the other direction. The two-sided result is in *Designated model boundaries*
  below; the short form is that bound against bound both engines are near-flat.
- **Each compared row is matched on four conditions**, and every libtracer-vs-Zenoh chart
  restates them:
  - **One fresh process per engine and family.** Both harnesses run their default sweep as
    families, each in a new child process with pinned allocator tunables, and the Zenoh
    family opens its own session. No row inherits a heap or a session that an earlier family
    aged.
  - **The same pin, runtime threads included.** Both binaries run under one CPU set, which
    Zenoh's runtime threads share with the putting thread, and their CPU time is printed per
    row (above).
  - **Equal payload bytes.** A libtracer write moves the value plus its 4-byte VALUE TLV
    header (6 bytes from 64 KiB), so a Zenoh put carries the same count. Rows stay keyed by
    the value's size.
  - **Resolution against resolution.** Zenoh's `inproc-path` row puts by key, resolved on
    every put, as libtracer's writes by path; the bound pair is `topics-bound`, which both
    default sweeps emit, so the topic-count charts below pair each spelling with its own.
  - **The published grid too.** The charts in chapter 4 come from each engine's `grid` mode, not from the families.
    Each engine runs its grid in one process under the same allocator tunables, so the
    shapes match. Both binaries narrow `grid`, `topics` and `topics-rev` to one logical
    CPU, as a single-threaded family does, and Zenoh's session starts after the pin, so
    its runtime threads inherit it. Zenoh's grid `inproc-path` rows put by key, resolved on
    every put, so the topic-count charts draw both engines, resolution against
    resolution.
- **ACL is disabled in the comparison rows.** No subject resolver is installed, so
  the access gate is a single null check. The *cost of enforcement* is measured
  separately (the `acl-inherit` rows), never hidden inside the comparison.
- **The network throughput comparison is composed throughput** (`cpp/bench/run_compose.sh`,
  charted since #3424). A valid one needs a real subscriber in a second process on **both**
  sides, with deliveries counted at the receiver rather than sends counted at the publisher —
  an engine whose publisher has no peer emits nothing to the wire at all, and a per-send rate
  multiplied by a composition width is arithmetic, not a measurement; the chart that did
  that was withdrawn (#568). This harness runs two processes per engine over real loopback
  UDP and sweeps the composition width K: each group is K values of 64 B, which libtracer
  sends as **one composite datagram** and Zenoh, having no composite send, as **K
  messages**. Every rate is the subscriber's own count over the subscriber's own clock. It
  carries two guards, and reports nothing unless both hold — the receiver emits no row at
  all when it observed no values, any malformed record, or fewer throughput datagrams than
  the sample floor the driver hands it, and a **wire-use audit** runs the publisher under
  `strace` and fails the point below a send-syscall floor (`COMPOSE_SEND_FLOOR`, default
  50), so an engine that has only emitted scouting beacons reports no rate. The docs job
  runs it in the same step and on the same runner as the other comparison rows, after
  `run_net.sh`, once per build (not best of rounds). The chart is drawn only when both
  engines have the same widths, so a failed point never leaves one engine alone on the
  axes. Its caption states each engine's share of the sent values that the receiver counted
  (the harness's `COMPOSE_LOSS` line), because a rate taken over a lossy stream is a rate of
  what arrived. It keeps no history, because the store banks no compose rows.
- **Network latency is the other network comparison**, and it is fair: a
  single-value, two-process, same-clock measurement over the real loopback kernel path,
  identical topology for both engines. **p50**, the **p99 tail** and the **p999 deep
  tail** are charted per transport — for a latency-first substrate the tail is the
  load-bearing number, and it is where transports separate, since an unreliable datagram
  path can win the median and still spike at p99.
- **The p999 has to earn its own publication.** It is the cost of one message in a
  thousand — on a control path, the size of the deadline it misses — and it is the one
  figure on this page whose *publication* is gated rather than only its value. A p999
  read off `n` samples is the order statistic at `floor(0.999·n)`, so only
  `n − 1 − floor(0.999·n)` samples lie above it: **three** at n = 4 000, and **none at
  all** at n ≤ 1 000, where "p999" is the maximum wearing a percentile's name. The
  accumulator records `n` beside every percentile and flags whether it clears its own
  adequacy floor; below the floor the number is **withheld**, and the shortfall is
  named in the transport-coverage note instead of being drawn as a line that moves for
  reasons the code never touched. The sample count, the number of samples above the
  p999, and the worst single message of the pass are printed under the charts,
  computed from the same rows that drew them.

A transport that is **not** charted always says so in the transport-coverage note under
the charts, including when neither engine produced rows for it. WebSocket and QUIC are
the standing cases: the WebSocket transport shows order-of-magnitude single-run p50
jitter under this bench that would make a published chart misleading, and QUIC needs the
optional TLS module. An absent transport must never be readable as a tie.

---

## Designated model boundaries

Three properties of libtracer's model are **designed**, not accidental, and each of them
carries a cost this page measures. They are listed here so that cost can be read for what
it is: the price of a capability that was chosen, not a defect awaiting a fix. Every
comparison on this page — the Zenoh chapter above most of all — has to be read against
them, because a comparison between two engines that solved *different problems* is only
informative once the problems are named. Nothing below proposes a redesign; where a
boundary has a **mitigable constant**, the mitigation is a measurement, and it is linked.

A boundary earns that name only from a measurement that **isolates** it, and the section is
held to that standard in both directions. A number that moves for some other reason is not
evidence for a wall, however convenient the shape of the curve, and a boundary is stated
only on the axis its isolating measurement shows it on.

**1 · Every distinct address is resident state.** A vertex is not a name that a message
happens to carry — it is an object that exists between writes. That is what pays for the
last-known-value (a reader gets the current value without waiting for the next publish),
for `await` (a readiness sequence has to live somewhere), for composed reads across a
subtree, and for the per-vertex ACL. An engine that only *routes* keeps no such object and
so has nothing to scale in the number of addresses.

**What residency costs is bytes.** That is the axis the trade is paid on, and it is
measured rather than derived: the vertex-count decomposition sweep (`bench_scale_sweep`,
`cpp/bench/run_scale_sweep.sh`) reads **132 B of heap and
140 B of RSS per vertex** at 10⁶ vertices, converging from above as the upper tree's fixed
cost amortizes, against a computed ~120 B floor — **+10 %** over the arithmetic. A million
addresses is **132 MB of heap and 140 MB of RSS**. The **O(#addresses) residency is the
model** and no footprint work turns it into O(1); the **constant** in front of it is fair
game and is actively ratcheted on this page, bytes at +2 % and block counts exactly.

This is also where the boundary actually bites the target the project cares most about. On
a **wide** host 132 MB for a million addresses is unremarkable; on the **narrow** end — the
constrained MCU profile living inside a ~16 KB RAM budget — the per-vertex byte figure is
the number that decides how many addresses a node may have at all. Memory, not latency, is
the axis on which "every distinct address is resident state" is a real constraint.

**Residency is NOT a per-operation LATENCY cost, and the control arm that decides this is
unambiguous.** Hold **one million vertices resident and touch exactly one**: a write costs
**90 ns** — the same 90 ns it costs with a thousand resident. Resolving a single hot address
moves 70 → 90 ns across three decades. Descent is population-independent outright
(ADR-0057, verified by this sweep): a fixed-shape probe address resolves in
**60 ns at 10³ and 60 ns at 10⁶** warm, and **90 ns flat** with its lines evicted between
samples. Everything that grows, grows with the **touched** set, not the resident set.

Residency is therefore not a **latency** wall. It is not free either: the bytes above are
the cost, and they are real. A boundary can be genuine on one axis and absent on another,
and saying which is which is the whole job of this section.

**Topic count is not this boundary's evidence.** The `topics-bound` / `topics-addr` pair
(`cpp/bench/run_topics.sh`) measures **both** spellings on **both** engines over one ladder:
64 B payload, fan-1, deliveries counted at the subscriber,
best-of-5-rounds with both arm orders and both engine orders, **two independent ladders**
agreeing to ≤ 2 % on every arm:

| p50 / mean ns per operation | 1 topic | 100 topics | 10 000 topics |
| --- | ---: | ---: | ---: |
| libtracer `topics-bound` | 110 / 116 | 110 / 116 | 110 / 118 |
| Zenoh `topics-bound` | 210 / 214 | 210 / 215 | 220 / 232 |
| libtracer `topics-addr` | 140 / 140 | 170 / 174 | 190 / 196 |
| Zenoh `topics-addr` | 320 / 332 | 1 450 / 1 532 | 221 000 / 226 351 |

Read **bound against bound** — the like-for-like pair, and each engine's own recommended
spelling — libtracer moves **116 → 118 ns (+2 %)** and Zenoh **214 → 232 ns (+8 %)** across
four decades of topic count, so the margin *widens* slightly, 1.84× → 1.97×. Matched,
**neither engine has a topic-count problem in the bound form**.

Read **resolve against resolve**, the growth is on the other side and it is large.
libtracer's per-operation `find()` descent moves **140 → 196 ns (+41 %)** over the same
span. Zenoh's undeclared `Session::put` moves **332 ns → 226 µs**, and it is **a curve, and a
linear one**. From 100 to 10 000 declared keys
the log-log slope is **1.08** — O(N) within the instrument — with a marginal cost of about
**12 ns** per additional declared key over the first decade and **23 ns** over the last two.
It is of course reached by a different code path from `Publisher::put`; that is the arm's
whole purpose. What it is not is an outlier, a congestion effect or a measurement artefact:
inside that path the cost is exactly the linear match a declared publisher exists to hoist.

So: **both engines are near-flat in the bound spelling and both degrade in the
resolve-per-operation spelling — libtracer by 41 % across four decades, Zenoh by a factor of
about 680.** The mitigation is the same on both sides and both APIs already offer it: bind,
or declare, once. There is no axis here on which Zenoh scales better in topic count.

Host, recorded with the numbers: 31 CPUs, no `cc1plus` alive at any 20-second sample of
either ladder, 1-minute load 1.4–3.3 throughout except one ~60–90 s excursion per ladder
(peaks 10.4 and 9.4, unattributed, on a shared desktop). Best-of-rounds is the specific
mitigation for one-sided contamination, and the two ladders' ≤ 2 % agreement on every arm is
the evidence that it worked here.

Two caveats on that decomposition. Its arms are **not gated** — their run-to-run stability
is unmeasured, and `POINTS` is a promise about stability.

And **the `topics-*` arms are not on the generated results page.** One ladder costs about
nine minutes, almost all of it the Zenoh `topics-addr` rung at 10 000 keys, so wiring it
into the documentation job would add roughly twenty minutes to every docs build to
re-derive a result whose interesting content is structural. The table above is the output
of a hand run. Both default sweeps also emit the pair (family `topics`), so the trend
charts carry it on every recorded commit, one round and one arm order per commit; a verdict
on the axis comes from `run_topics.sh`. The residency decomposition above was taken on a quiet box (1-minute load
0.64–1.15, no `cc1plus` alive, 31 CPUs, best of 3 rounds with the arm order flipped on
alternate rounds, two full ladders agreeing to ~2 % at 10⁶).

**2 · Paths are routes, not location-independent names.** A path is resolved from the
vantage point of the graph doing the resolving; the same value can be reachable by
different paths from different places, and a path handed to a peer does not carry a
promise that it means the same thing there. This is the boundary that buys **composition
with no infrastructure**: two graphs are joined by mounting one into the other, and the
join needs no broker, no registry service, no name authority and no agreement between the
parties beyond the mount itself. A location-independent naming scheme would make a path
portable across vantage points, and would need exactly the infrastructure that absence is
the point of not having. Comparisons that assume a global namespace are comparing against
a system that has one.

**3 · The producer's write budget is fixed, fan-out is value-agnostic, and a producer
never queues.** A write costs what it costs regardless of who is listening: fan-out
carries the value without inspecting it, and the depth a consumer wants is the consumer's
own ring on the consumer's own vertex, charged in bytes to a source that vertex injected
(RFC-0025 §4.6.1 Amendment 2). What this buys is the hot write path — the reason a write
is a sub-100 ns operation at all, and the reason its cost does not move when a subscriber
decides it wants history. What it forecloses is symmetric and worth stating: there is no
producer-side buffering to smooth a slow consumer with, no content-dependent routing
decision inside the fan-out loop, and no way for a subscriber to make a producer pay for
its own depth. The budget is instrumented rather than asserted — the write path's compiled
size is ratcheted symbol by symbol (`cpp/bench/symbol_ratchet.json`), and a change that moves
it has to price the move on the bench before the pin is allowed to move with it.

---

## Reading the numbers (noise & variance)

- **Runner lottery.** Shared CI runners vary ~2× in absolute speed. **The tell:** a
  move that hits *every* series at once — including unrelated ones like the L0 rope-walk
  `fold-b*` rows — is the runner; a move confined to one family is the code. Read
  trends across several commits, not the third digit of one point.
- **Per-point noise floor.** Each recorded point is the **median of the repeated
  RESULT rows** one run emits, so per-iteration jitter does not move a series. Until #2433
  points were recorded from the **best of three hosted runner draws** — that runner's whole
  tuple (p50, p99 and throughput from one machine, never a per-metric minimum across
  runners, and never a minimum of p99s). Since then a push records one repeat on the pinned
  bench host. Sub-microsecond points sit on a
  ~10 ns timer grain — do not over-read a 5 ns wiggle.
- **Tail percentiles are published, not gated.** The deeper into a distribution a statistic reaches, the fewer samples
  stand behind it and the more it moves for reasons that are not the code. Running the
  *same binary* against itself and taking the worst ratio between repeats gives the
  floor any threshold on that leg would have to clear before it stopped firing on its
  own noise. On the **in-process gated points** (18 runs, replayed through a best-of-3
  estimator, worst of 15 disjoint pairs — the numbers below are
  a property of the *machine*, not of the estimator, so the interleaved gate inherits
  them unchanged):

  | leg | worst same-binary ratio | threshold it would need | gated |
  | --- | ---: | ---: | --- |
  | p50 | 1.16× | +16 % | yes, at +15 % |
  | mean | 1.22× | +22 % | yes, at +12 % |
  | deliveries/s | 1.36× | −36 % | yes, at −12 % |
  | **p99** | **1.67×** | **+67 %** | **no — published only** |

  A p99 gate would have to sit near **+67 %**, and a regression that large has already
  tripped the +15 % p50 gate several times over: the leg would add no detection while
  adding a new false-fail source on every PR.

  On the **two-process network bench**, the same experiment run at two probe counts
  isolates how much of the tail's instability is simply too few samples (5 repeats each,
  same idle host, only `n` changed):

  | probes per point | p50 | p99 | p999 | worst sample |
  | ---: | ---: | ---: | ---: | ---: |
  | 4 000 | 1.09× | 5.01× | 62× | 21× |
  | **10 000** (published) | **1.09×** | **1.40×** | **17×** | **13×** |

  The median does not care — it is 1.09× either way — while the p99 tightens 3.6× and
  the p999 3.7× purely from sample count. That is why the published run pays for the
  larger count. Even so the deep tail stays **17×** unstable: a loopback p999 is
  dominated by scheduler wake-up, not by either engine's code path. Read the p999 chart
  as the **jitter floor this topology inherits**, and read engine-against-engine on the
  p50 and p99 charts, which at the published probe count are stable enough to carry a
  comparison. (Measured on an idle 24-core host; a shared CI runner is not quieter than
  that, so these are lower bounds.)
- **A throughput pullback with flat latency is a machine, not a regression.** Every
  gated point is measured by two instruments over the same operation — a per-op clock
  (p50, mean) and a bulk timer (deliveries/s) — and a change in what the operation costs
  moves both. When only the bulk timer moves and both latency legs come back
  flat-or-better, the two instruments contradict each other, and the gate reports the
  contradiction rather than failing on it. The guard is deliberately narrow — any
  upward move in either latency leg, of any size, leaves the failure standing.
- **Sign conventions in the history store.** The latency suite is
  smaller-is-better nanoseconds; throughput also appears there **inverted** as
  `ns/delivery` so a slowdown always charts as a *rise*; memory metrics live in that
  same smaller-is-better suite. The throughput suite is bigger-is-better natural
  `deliveries/s`. The same measurement can therefore appear twice, in two units — by
  design, so each suite reads monotonically.
- **A discontinuity in the instrument is annotated; a discontinuity in the code is
  not.** When a commit changes a *bench source* — `bench_libtracer.cpp`,
  `bench_forward_demux.cpp`, the shared harness, the emitter — every series that bench
  feeds is marked at that commit, because points either side of it were taken with
  different rulers and are not comparable. Changes under `cpp/core/**` are deliberately
  **never** marked: a core change moving the line is the signal the series exists to
  show, and marking both would reduce the annotation to "something happened," which is
  worth nothing. Comment- and whitespace-only bench edits are filtered out for the same
  reason — an alert that fires on nothing trains readers to ignore it.
- **Renaming beats reinterpreting.** If a fix changes *what a row measures*, the mode
  string changes too: the old series ends visibly and a new one starts at one point.
  What is never done is keeping the name while changing the meaning, which produces a
  continuous-looking line that silently stops being about the same thing. If a fix only
  makes the *same* quantity more accurately measured, the name is kept and the
  instrument marker carries the discontinuity.
- **Across rounds, take each arm's BEST — never its median — and read the range as a
  contamination diagnostic.** Contamination is one-sided: a busy neighbour can only
  make a round slower, never faster. A low order statistic across an arm's rounds
  therefore rejects a dirty round, while the median merely counts them, and the median
  flips as soon as half the rounds are dirty — which is why an ad-hoc driver
  estimates best-of-N. **The per-PR gate does not:** it runs the two binaries in
  interleaved pairs and judges the **median of the per-pair instruction ratios** with a
  bootstrap interval, as *What actually stops a regression* sets out. Measured on the pinned
  host with one binary against itself: in a window where a
  neighbouring job got busy, median-of-rounds put `fwd-rope-hop` at **−33 % … +54 %**
  while best-of-rounds on the very same samples stayed inside **1.44 %**; quiet, both
  estimators agree inside **±0.5 %**. The `[min..max]` range is what tells the two
  situations apart — a spread near **2×** whose ends sit in two clusters rather than
  spreading smoothly is a contaminated window, and the run must be repeated rather than
  reported, whatever the medians say.
- **The same estimator rule governs the series, and a gap in it is a measurement
  defect.** Points of the fixed-host store are rounds of a slower experiment, so they
  inherit both halves of the rule above. First, a baseline drawn from them is the
  window's **best**, never its median:
  [`store_guard.py`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/bench/store_guard.py)
  compares each banked point with the best of the last 20 **trusted** points, which is
  the comparison benchmark-action's point-to-point `alert-threshold` cannot express —
  five merges of +4 % never trip a 15 % step, and the series ends 22 % slower with no
  alert ever raised. A best is a *floor*, though, so a breach must also land outside
  that window's whole `[min..max]`: on the real store the percentage bar alone reports
  **59** breaches where the range guard leaves **2**. Second, a *flagged* point is not
  a sample — it answers what the machine was doing, not what the code cost — so it
  neither sets the baseline nor counts as coverage. And coverage is itself guaranteed:
  a run that never happens (filtered out, failed, or cancelled while queued) leaves a
  hole nothing notices, and a step inside the hole widens from a commit into a range of
  merges. A daily
  catch-up measures the newest bench-relevant commit whenever the last trusted point is
  more than 8 bench-relevant merges behind `main`, so the guarantee is a **bound on the
  gap** — narrow enough to bisect — rather than a point per commit. It also measures that
  commit when it has no point at all and no push run is still pending for it: a bench
  that is broken on `main` banks nothing, stalls the store only a few commits behind,
  inside the bound, and would otherwise leave the nightly green over a red `main`.
- **A banked series is a TREND instrument; the paired same-runner A/B is the gate.** The
  two stores answer "where has this point been going" across machines and months. They do
  not answer "did this commit cost anything", and reading them as if they did produces
  verdicts the code never earned. For example, the rolling drift check on the banked series warned that `inproc 64B/fan1/1ep` p50 had
  gone to **400 ns against a 100 ns baseline (+300%)**, while the interleaved same-runner
  A/B on the **identical commit** read **1.02×**. Nothing regressed — the banked baseline
  and the banked point were taken on different machines under different load, and the
  quotient of two absolutes across that gap is instrument drift wearing a percentage sign.
  So: a drift warning is a **prompt to measure**, never a verdict; a verdict comes only
  from two arms interleaved on one runner in one session, which is what the per-PR gate
  is and what every ratchet in the table above compares. This holds for every banked
  series on this page, the memory ones included.
- **An absolute without its host is not a measurement, and this page never publishes
  one.** Load alone is worth more than most of the effects anyone argues about: the same
  gated point read **3.6 M deliveries/s while CI was building on the box and 6.0 M/s
  quiet — 1.6×**, no code between the two. Every absolute here therefore names the machine
  and the conditions it was taken under, and a figure that arrives without them is
  unusable rather than merely imprecise. The same rule governs evidence in the spec:
  [RFC-0025](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0025-stream-class-values.md)
  §4.6.2 states its figures as portable premiums and ratios on a host-stamped basis, is
  informative, and sets no normative cap.
- **Record the load context on both sides of every measurement, and wait for
  quiescence first.** `python3 cpp/bench/host_guard.py wait` before the run and
  `/proc/loadavg` either side of it: an absolute figure without its load context cannot
  be re-judged later, and this is the fact that the same pair of binaries reads inside
  ±0.5 % at load average ~2 and up to **+81 %** at load average 16–36. The contaminant
  that matters is **memory-subsystem** contention, not runnable-task count — five pure
  CPU spinners (load average 6.8, just under the guard's bar on the 31-CPU host) cost
  **0.83 %**, while memory-bandwidth neighbours at the same nominal pin cost tens of
  percent.
- **A per-op figure is only as honest as the batch it was timed in.** Timing a batch and
  dividing charges the window's two clock reads (~22 ns on the pinned host) once per
  *sample*, so the batch size is part of the measurement: forcing it on a ~238 ns
  operation reads 260 / 250 / 242 / ~238 ns at batch 1 / 2 / 4 / ≥8. A calibrator that
  picks the batch by comparing two timed quantities therefore lets the machine choose
  the answer, discretely — `bench_common.hpp`'s `calibrate_batch_for_window` doubles
  until the *window* reaches 20 µs instead, so the batch follows the operation's own
  cost and repeats across executions. Every batch row times through one loop
  (`time_batches`): every
  window is **asserted** to be at least 20 µs, each per-op figure is kept in picoseconds
  rather than integer-divided to whole nanoseconds, and no batch row publishes a p99. Each
  run records the host's **clock floor** — the clock's resolution and the measured cost of
  one timed sample — and the bench-local store carries it in every point's tooltip.
- **The timer is the TSC, and a bench checks it before it trusts it.** `bench::now_ns()`
  reads the TSC itself (`rdtscp`, then `lfence`), not the kernel's clocksource. A guest
  whose kernel fell back to `acpi_pm` pays 20–32 µs per `clock_gettime`, which no batch row
  survives. Each bench process measures the TSC reference rate against
  `CLOCK_MONOTONIC_RAW` over three 40 ms windows. It checks that the TSC is synchronised
  across every CPU of its affinity mask and that the windows agree within 0.5 %. At exit it
  checks that the rate over the whole run still agrees. It prints a `TIMER` line for the
  calibration and a `TIMER_EXIT` line for the exit check. The gate, the ratchet and the
  bench-local stamp print both as one verification line. A process that fails a check
  prints `BENCH_CLOCK_REFUSED` and exits 4. The gate then reads INCONCLUSIVE, never PASS.
  When the exit check fails, the rows are already printed, so `bench_conditions.py run`
  drops that transcript and nothing records them. A two-process latency carries the raw
  TSC as its stamp (`wire_stamp`), and the receiver ages it at its own calibrated rate
  (`wire_ns`). It never subtracts two processes' `now_ns()`, whose origins differ. A stamp
  later than its receipt refuses the run. Targets other than x86-64 Linux keep
  `steady_clock` and print no `TIMER` line, so their summary reads "timer not verified".
  Both arms of every A/B build with the candidate's `bench_common.hpp`, so a comparison
  never mixes two timers. The rate it prints is the TSC reference rate, not the core clock:
  the cores run at their own, varying frequency.

**The A/B protocol — what a two-arm comparison may and may not vary.** An A/B of a code change runs two binaries and attributes the difference to the change.
That attribution is only sound if **nothing else** differed. Two things that look
harmless routinely do.

**Build directory: harmless, and measured.** A cross-worktree A/B — build
`origin/main` in one worktree, the change in another, interleave — does not measure
*code layout* instead of code. Building the same commit at two paths of different
lengths produces, on this toolchain,
**byte-identical output**: all 27 `libtracer` object files, `libtracer.a`, and the
`bench_terminus_tier` executable `cmp` equal (one md5 for both arms). There is no
layout to be sensitive to, so no layout lever is warranted, and none ships —
`-falign-functions=64` over the whole bench + library build reads **−1.50 % to
+1.56 %** against stock across 10 interleaved rounds, sign varying by frame size,
i.e. nothing. Re-run at two paths under this protocol the same leg reads **−0.64 % to
+0.87 %** (unpinned) and **−0.64 % to +0.73 %** (pinned), 12 interleaved rounds.

**CPU placement: the real hazard, and it is large.** The reference host is
**heterogeneous** — 4 Zen 5 cores at 5.16 GHz (`cpu0–7`) and 8 Zen 5c cores at
3.29 GHz (`cpu8–23`). The *same binary* on the `terminus-arena` leg reads **+47.0 % to
+53.7 %** slower pinned to a compact core than to a classic one, 5 rounds each, ranges
disjoint and tight within each arm (e.g. 53 B: 308–313 ns vs 474–481 ns). That is the
signature a confounded A/B wears: tight, reproducible, and entirely about the machine.
Even the *choice* of pinning moves the figure — at 53 B, 15 runs each: unpinned median
228 ns, `taskset -c 2` 234 ns, `taskset -c 2,3` 238 ns (**+4.4 %** across pinning
policies, from SMT sharing). A few percent between two arms needs no exotic
explanation on such a host; it needs only that the two arms were placed differently.

So the rules for any latency A/B, on this leg or any other:

1. **Pin both arms identically**, to the same *single* logical CPU on the same core
   class (`taskset -c 2`). Pinning one arm and not the other, or to different core
   classes, is not a comparison.
2. **Interleave** the arms round-robin within one session and report **medians *and*
   ranges** of at least ~10 rounds per arm. A single round per arm cannot separate the
   change from the machine.
3. **Discard the first execution.** A cold process's first measured point on this leg
   reads ~313 ns against a 228 ns steady state (**+37 %**) — it is idle-state wake-up,
   not code.
4. Prefer **same-directory A/B** (`git stash`, rebuild, re-run in one session) when it
   is available; it varies strictly less than a two-worktree run.
5. When the expected effect is **smaller than the leg's own noise floor**, do not
   reach for a stopwatch at all — use **object-file `cmp`** against the baseline tree.
   A change that leaves 25 of 27 objects
   byte-identical has proved more about the unchanged paths than any bench can.

The stack-offset hypothesis was also tested and is negative: sweeping the environment
block from 0 to 4000 bytes (which shifts the initial stack pointer, and with it the
bench's 64 KiB stack slab) moves the leg 2.8–4.4 %, non-monotonically — indistinguishable
from run-to-run noise.

---

## Reproducing locally

The gates are same-runner by construction, so a local reading only means something
against another local reading taken the same way:

```sh
# Build the bench Release (-O3) — same flags CI uses.
cmake -S cpp/bench -B cpp/bench/build -DCMAKE_BUILD_TYPE=Release
cmake --build cpp/bench/build -j

# Pin to a core, take the best of several runs, compare only same-machine numbers.
# The single-threaded families on one CPU, the multi-threaded ones on their own set: they
# size their thread count from the affinity mask, so on CPU 2 alone they run T=1 only.
taskset -c 2 ./cpp/bench/build/bench_libtracer --family-set single   # the sweep matrix
taskset -c 2-5 ./cpp/bench/build/bench_libtracer --family-set multi  # the n-cores rows (T = 1, 2, 4)
taskset -c 2 ./cpp/bench/build/bench_forward_heap        # the allocation probes (zero-alloc gate)

# The network plane (§3b). Each takes a per-point wall-clock budget via
# LIBTRACER_BENCH_SECONDS; longer means tighter percentiles, never a different measurement.
taskset -c 2 ./cpp/bench/build/bench_forward_demux       # forward hop vs registry size
taskset -c 2 ./cpp/bench/build/bench_terminus_tier       # terminus: eager arena vs lazy rope reader
taskset -c 2 ./cpp/bench/build/bench_chain_delivery      # steady-state stream delivery, PAIR chain

# The comparison surface needs Zenoh vendored first:
cpp/bench/fetch_zenoh.sh && cmake --build cpp/bench/build -j
```

Compare a change against its own baseline **on the same machine in the same
session** (`git stash`, rebuild, re-run) — never against a number from a different
host or a different day, and never with one arm pinned differently from the other.
The full two-arm protocol, and the measurements behind each of its rules, is above
under **The A/B protocol**, in *Reading the numbers*. The single-CPU `taskset -c 2` in the commands above is part of the measurement, not
decoration: this host is heterogeneous and an unpinned arm can land on a core class
50 % slower than its partner's.

---

## Provenance & auditability

Because the Performance page is regenerated on every docs build, each render carries
a CI stamp — date, commit, run, and runner OS — so any published figure is auditable
back to the exact deploy that produced it. Every `main` push additionally archives
**all raw benchmark transcripts** as a per-commit CI artifact and records every
`(mode, size, fan-out, endpoints)` point — latency, throughput, and memory — into a
persisted build-to-build history on the machine-maintained `gh-pages` branch. The
numbers on the Performance page are one run; that history is the durable signal, and
it is what the trend charts and the soft alert read from.

The timed history is two stores. **bench-local** (`dev/bench-local/data.js`, one pinned
self-hosted CPU) is the **trend instrument**, and the trend charts open on it: every point
is the same silicon, and both arms of each libtracer-vs-Zenoh point come from the same
pass, so the zenoh ÷ libtracer ratio is computed there and only there. Every run that banks
a libtracer point there also runs the Zenoh control series, best effort: a Zenoh failure
banks the libtracer point with a warning, and the comparison's default pick prefers one with
both engines. A tripwire keeps that from thinning the comparison out silently
(`cpp/bench/zenoh_pairing.py`, #3424). Its own job reads the settled store after the bench
job and counts the newest banked runs without a Zenoh point, from the commits that carry the
tripwire onward, so the store's older nightly-only entries do not count. At three,
perf-local goes red and one tracking issue with a fixed title is opened or updated; the next
paired run closes it. The ratchet store
(`dev/bench/data.js`) kept the best of three GitHub-hosted runners per series until #2433;
their consecutive points swing by up to about 50%, bimodally, so a 2× step in one row is
lost in them. Since #2433 a push records one repeat on the pinned bench host (the nightly
three-replica run reports verdicts and records no point). The series therefore shows a level
shift at the commit that moved it; read across that commit as two series, not as a change in
the code. It stays
one selector away, with no ratio view, because its hosted points' two arms need not come
from the same runner.
