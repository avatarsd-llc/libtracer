# The first program

**What you'll build:** one program, about 60 lines, that creates a node, gives it a vertex,
writes and reads that vertex, shows where the memory came from, and then links a second node
that sees the value arrive. It has no threads, no sleeps, no clock, and no frame built by hand.

**Time:** 10 minutes. **You need:** a C++23 compiler and CMake; the
[getting started](../getting-started.md) page has the build steps.

CI builds this program and runs it on every change, as the ctest test `example_first`, so the
code below is the code that runs.

## The code

```{literalinclude} /cpp/core/examples/first.cpp
:language: cpp
:linenos:
```

The program's entry is `example_main()`. The platform supplies the rest, which on Linux is
[`cpp/core/examples/platform/linux/main.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/examples/platform/linux/main.cpp):

```{literalinclude} /cpp/core/examples/platform/linux/main.cpp
:language: cpp
:start-at: int example_main();
```

## The code, step by step

**The value.** A vertex stores bytes, and the library does not interpret them. This program
stores one VALUE TLV, eight bytes, because a VALUE TLV is also what a link carries: the value
does not change shape when step 7 sends it to another node. The layout is in
[v1 §3](../spec/v1.md#3-wire-format).

```{literalinclude} /cpp/core/examples/first.cpp
:language: cpp
:start-at: "// A value is one VALUE TLV"
:end-before: "// An in-process link"
```

**1. Memory.** A `pool_source_t` serves blocks from a buffer you own and recycles them by size.
When the buffer is full it answers with a refusal, and the call that needed the block returns
`BACKPRESSURE`. It does not abort, throw or fall back to the heap. Each node here gets 16 KiB.

```{literalinclude} /cpp/core/examples/first.cpp
:language: cpp
:start-at: "// 1. Memory."
:end-before: "// 2. A node is a graph."
```

**2. A node is a graph.** `graph_t node_a(mem_a)` builds a node that draws every block from
`mem_a`. `register_vertex` creates `/sensor/temp` and returns a handle. Later calls use the
handle, so the path is parsed once, here.

**3. Write.** `over_bytes` copies the eight bytes into one block from the node's own memory;
`write` publishes that block as the vertex's value. Both can refuse, and both say so in their
result.

**4. Read.** `read` returns a reference to the published value. Nothing is copied. The
reference must not outlive the graph.

**5. Memory, again.** `stats()` is the pool's census: the bytes carved from the buffer so far,
its capacity, and how many requests it refused.

**6. A second node, and a link.** `fwd_router_t` is the part of a node that talks to other
nodes. `attach_link("b", a_to_b)` tells router A that the link `a_to_b` leads to something it
will call `b`. The link here is `wire_t`, eight lines: when one end sends, the other end
receives, in the same call. A real link (UDP, TCP, WebSocket, CAN) has the same shape;
[step 4](ladder-two-nodes.md) swaps one in.

```{literalinclude} /cpp/core/examples/first.cpp
:language: cpp
:start-at: "// An in-process link"
:end-before: "int example_main()"
```

**7. Use the link.** Node B is now reachable from node A under `/b`, so B's `/mirror/temp` is
`/b/mirror/temp` to A. `graph_t::subscribe` binds A's vertex to that address: every later write
of `/sensor/temp` is delivered to B and stored there. No frame is built by hand; the router
encodes the delivery.

```{literalinclude} /cpp/core/examples/first.cpp
:language: cpp
:start-at: "// 7. Node B"
:end-before: "const auto seen"
```

## Expected output

```text
node A: /sensor/temp = 21
node A: 1632 of 16384 bytes carved, 0 refused
node B: /mirror/temp = 22
```

The output above is from the default Linux build in CI. The number of bytes carved depends on
the build configuration; the other two lines do not.
The program returns 0 only if node B read 22.

## Two things to know

- **The router is in node A's 16 KiB too.** A router's link state, receive scratch and egress
  come from the source of the graph it is bound to unless the application passes other sources
  in `router_planes_t`. [Step 3](ladder-memory.md) covers sources.
- **The two path literals are parsed into the process's table source.** To keep a path's
  block in the node's own buffer, parse it with `path_t::parse(text, node_a.table_source())`,
  as [step 3](ladder-memory.md) does.

## On other platforms

The program is the same file on every platform; only the entry differs.

- **Linux and other hosted builds:** the `main` shown above.
- **ESP-IDF:** [`cpp/platform/esp-idf/examples/ladder`](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/platform/esp-idf/examples/ladder)
  builds this same source with an `app_main` entry. CI builds it for the ESP32-C6 and runs it
  on the ESP-IDF `linux` target:

  ```console
  $ cd cpp/platform/esp-idf/examples/ladder
  $ idf.py -B build/first -D LIBTRACER_LADDER_STEP=first set-target esp32c6 build flash monitor
  ```

- **Bare metal:** not yet. The bare-metal platform is
  [#3260](https://github.com/avatarsd-llc/libtracer/issues/3260) (baremetal platform: lwip-raw
  and inline, driven from the application's main loop), and this program is meant to be its
  first user.

## Next

[Step 1: in-process publish and subscribe](ladder-pubsub.md) reacts to a write instead of
reading after it.
