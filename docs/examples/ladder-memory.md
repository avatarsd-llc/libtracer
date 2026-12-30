# Step 3: a memory source

**What you'll build:** a node with an 8 KiB budget. The program adds vertices and values until
the buffer is full, shows that the library refuses the next request by returning a status, and
reads the census that tells you how big the buffer should have been.

**Time:** 10 minutes. **You need:** [the first program](first.md).

CI builds and runs this program as `example_ladder_memory`.

## The code

```{literalinclude} /cpp/core/examples/ladder_memory.cpp
:language: cpp
:linenos:
```

## The code, step by step

**1. The budget.** A `pool_source_t` serves blocks from the 8 KiB `slab` and keeps one free
list per block size in `classes`, so a released block is reused for the next request of the
same size. Both arrays are the application's; the library holds no buffer of its own for this
node. `graph_t g(mem)` hands the source to the node, and every block the node needs from then
on comes from it.

```{literalinclude} /cpp/core/examples/ladder_memory.cpp
:language: cpp
:start-at: "// 1. The node's whole budget"
:end-before: "// 2. Fill it"
```

**2. Fill it.** Each round needs memory four times: the path (parsed with the node's
`table_source()`, so its block is in the buffer too), the vertex, the value's copy and the
stored value. Each of those calls can refuse, and each refusal is a value the caller checks:
a `result_t` holding `BACKPRESSURE`, or an empty `optional` from `over_bytes`. Which call
refuses first depends on what is left in the buffer at that moment.

```{literalinclude} /cpp/core/examples/ladder_memory.cpp
:language: cpp
:start-at: "// 2. Fill it"
:end-before: "std::printf(\"stored"
```

**3. The census.** `stats()` returns a `source_stats_t`: the bytes carved, the capacity, how
many requests were refused, and the size of the largest refused request. The last number is
the one to size a deployment by: a buffer that fits the largest refused request plus what is
carved would have served this load.

**4. Still a working node.** A refusal changes nothing that was stored. `/log/0` reads back,
and the next request that fits is served.

## Expected output

```text
stored 14 values; round 15 refused at 'write': backpressure
census: 8192 of 8192 bytes carved, 1 refused, largest refused 40 bytes
/log/0 still reads back: 256 bytes
```

This is the default Linux build in CI. Here the value's copy still fitted and the 40-byte
block the write needed did not. The counts depend on the build configuration (size classes,
guard type, platform), so expect different numbers on another target. The program checks only
that something was stored, that a request was refused, and that the refusal was
`BACKPRESSURE`; `to_string` spells it in lower case.

## Memory the graph does not hold

A router has its own memory planes. Each one you leave unset in `router_planes_t` comes from
the graph the router is bound to: over a source of your own, `graph_t g(mem); fwd_router_t
r(g);` puts the router's link state, receive scratch and egress in `mem` too, so the node fits
one buffer. A router on a default graph draws them from the process-wide net pool. Pass a plane
only to keep it out of the graph's source. The census of each pool is also readable over the
wire, at the node's `:stats` field; see
[reading the sub-pools' `:stats`](esp-idf-stats-subpools.md).

## Next

[Step 4: two nodes over a link](ladder-two-nodes.md) replaces the first program's in-process
link with UDP.
