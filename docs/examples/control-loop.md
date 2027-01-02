# A control loop with a test signal

This page builds a control loop out of four in-process subscriptions, injects a test signal into
it, and records every pass so the loop's frequency response can be computed afterwards. Each
stage writes the next vertex by handle and no loop vertex keeps a value, so a pass draws no
memory block on the loop.

The loop is one header,
[`control_loop.hpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/examples/control_loop.hpp),
and two programs include it:

- the **host twin**,
  [`control_loop.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/examples/control_loop.cpp),
  which CI runs as the `example_control_loop` test;
- the **ESP-IDF app**,
  [`examples/control_loop/`](https://github.com/avatarsd-llc/libtracer/tree/main/cpp/platform/esp-idf/examples/control_loop),
  which runs a pass on every tick of a high-priority task. CI builds it for `esp32c6`.

```{mermaid}
flowchart LR
  accTitle: The control loop's five vertices and four edges
  accDescr: The pass task writes the test signal to /loop/stimulus. Four callback edges run in turn. The first computes the error and writes /loop/error, the second runs the controller and writes /loop/drive, the third steps the plant and writes /loop/response, and the fourth appends one record to the stream vertex /loop/capture. A lower-priority drain task takes the records out of /loop/capture.
  P(["pass task"]):::app
  S("/loop/stimulus"):::vertex
  E("/loop/error"):::vertex
  D("/loop/drive"):::vertex
  R("/loop/response"):::vertex
  C("/loop/capture"):::vertex
  Q(["drain task"]):::app
  P -- "write" --> S
  S -- "compare" --> E
  E -- "control" --> D
  D -- "actuate" --> R
  R -- "capture: assign" --> C
  C -- "drain" --> Q
```

Rounded boxes are vertices, stadiums are the application's two tasks, and the four arrows
between vertices are the callback edges.

## Rules for the loop vertices

Follow these on every vertex between the stimulus and the response. Each one removes something
that would otherwise draw a block, take a lock or make the pass unbounded.

| Rule | What it avoids |
| --- | --- |
| Resolve each vertex once and write by handle | a path lookup, under the vertex map's lock, on every pass |
| Register it with `retention_t::NONE` | the block a kept value needs |
| Write one view, lent from memory the loop owns | a block for the value's bytes |
| Subscribe callbacks only, not a target vertex | the block the target's stored copy needs |
| Subscribe nothing above it (`/loop`, `/`) | the walk to the ancestors on every write |
| Subscribe no remote peer to it | link I/O inside the pass |
| Bound each callback, and never let it keep the value | a pass of unknown length, and bytes that change under a reader |

The callbacks nest: the write to `/loop/stimulus` returns after all four edges have run, on the
writer's thread and stack. Size that stack for four nested writes. The ESP-IDF app prints how
much of it was never used.

Two situations bring a lock back even when every rule is met, because the library's lock table is
shared by all vertices:

- a thread waits in `await` on any vertex that shares the loop vertex's lock;
- more threads read edges at once than the build has pin slots (`config_t::kEdgePinSlots`).

Check the first for the whole application, not only for the loop.

## 1. Lend one value per stage

A stage's value is eight bytes in the loop's own memory: a TLV header and an `f32`. The segment
in front of them is made once at start-up. A pass overwrites the bytes and writes the same view
again.

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "class lent_value_t {"
:end-before: "/** @brief The `f32` in a delivered"
```

Overwriting is sound only because nothing holds the previous pass's value. If a vertex on the
loop retained its value, or a callback kept a reference, the reader would see the bytes change.
The library does not check this for you.

## 2. Register the vertices and make the edges

The four loop vertices retain nothing. The capture is a `STREAM` vertex with a declared depth.

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "explicit loop_t(tr::mem::block_source_t& root)"
:end-before: "/** @brief One pass: inject"
:dedent: 4
```

Each callback computes one stage and writes the next vertex:

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "/** @brief Write @p value to loop vertex @p i by handle"
:end-before: "// The capture is not one of"
:dedent: 4
```

Replace `plant_.step(drive)` with the actuator write and the sensor read, and `control` with
your controller.

## 3. Inject a test signal from the pass counter

The signal is a stepped sine whose phase comes from the pass number, so neither the loop nor the
library reads a clock. The caller of `pass()` keeps the period.

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "/** @brief The sine's phase at pass"
:end-before: "// --- The plant and the controller"
```

A chirp or a pseudo-random binary sequence is another function of the same counter. The stepped
sine is used here because every frequency completes whole cycles in its measured half, so one
correlation gives the response at that frequency.

## 4. Capture every pass

The fourth edge appends one record, `{seq, stimulus, response}`, in the same pass that produced
it. It uses `assign`, which stores without delivering. A `write` would deliver the record on the
spot and leave the drain nothing to take.

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "void capture(float response) {"
:end-before: "// Declared in the order"
:dedent: 4
```

**The capture is outside the rules above.** The ring keeps the record, so each append draws
blocks from the graph's source and takes the capture vertex's lock, and both happen inside the
pass. The drain takes the same lock while it copies references out. If your loop cannot afford
that, leave the fourth edge out when you are not measuring.

A lower-priority task empties the ring into uniform batches: one base time, one fixed period,
and the packed records. A batch never spans a missing record.

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "template <class Sink>"
:end-before: "private:"
:dedent: 4
```

The period in the batch is the nominal one. The capture does not record when a pass really ran,
so a late pass does not show. Capture times for samples that are not uniform are
[#2491](https://github.com/avatarsd-llc/libtracer/issues/2491).

## 5. Accept a run only if it is complete

A full ring drops its oldest record on the next append and refuses nothing, so the writer cannot
tell. The record's `seq` can. A run counts only if no write was refused, no `seq` is missing and
the last `seq` is the last pass:

```{literalinclude} /cpp/core/examples/control_loop.hpp
:language: cpp
:start-at: "[[nodiscard]] inline bool complete("
:end-before: "/** @brief Print one finished run"
```

If a run is not valid, drain more often or raise `kDepth`, and give the graph's source room for
that many records. On the host the pass thread waits for the drain, so a busy machine makes the
run slower and not incomplete. The ESP-IDF app does not wait, as a real loop would not.

## What the host twin checks

The plant is a known second-order system, so the closed loop's response can be calculated
without the simulation. The test compares the two at five frequencies, to within 0.5 percent:

```text
capture: 5000 passes, 0 records lost, 0 writes refused: complete
blocks drawn: 0 on the four loop vertices, 10065 on the capture
   2 Hz: gain 0.5094, expected 0.5094; phase   -2.96 deg, expected   -2.96: ok
   6 Hz: gain 0.5970, expected 0.5970; phase  -10.67 deg, expected  -10.67: ok
  10 Hz: gain 0.8696, expected 0.8696; phase  -27.84 deg, expected  -27.84: ok
  14 Hz: gain 1.2543, expected 1.2543; phase  -84.70 deg, expected  -84.70: ok
  30 Hz: gain 0.1385, expected 0.1385; phase -160.91 deg, expected -160.91: ok
```

The second line comes from a block source that counts every request the graph makes. The test
fails if the loop vertices draw one block, and a second run with a drain that comes five passes
too late must be reported as not valid.

This page gives no timing figures: how long a pass takes was not measured on a chip.

## When a stage is on another node

A stage whose vertex is on another node is written through a path object below the connection
vertex, the same `write` call. The request goes straight to the door's link, with no allocation
and no lock. Once one acknowledged request through that path object has been answered, every
unacknowledged write after it leaves on the chain the reply taught, so the pass does not walk the
path at all ([A request through a door](../modules/fwd-router.md#a-request-through-a-door)).

An unacknowledged write is never answered, so a stream of them cannot notice that the far side
re-routed: its writes are dropped there, and nothing comes back. The stream re-binds on the next
acknowledged request, so the loop sends one every N ms of its own clock. The library keeps no
timer for it.

```cpp
const auto motor = g.make_path("/net/ws-client/drive/motor").value();
tr::graph::pending_t rebind{&on_ack, &acks};           // the loop's own record
std::uint64_t next_rebind = 0;
std::uint64_t rebind_deadline = 0;

void pass(std::uint64_t now_ms, tr::view::rope_t drive) {
    if (rebind.armed() && now_ms >= rebind_deadline)
        (void)rebind.cancel();                         // no answer in time: try again later
    if (now_ms >= next_rebind && !rebind.armed()) {   // acknowledged: re-binds the chain
        (void)g.write(motor, std::move(drive), rebind);
        next_rebind = now_ms + kRebindMs;
        rebind_deadline = now_ms + kRebindDeadlineMs;
        return;
    }
    (void)g.write(motor, std::move(drive));           // unacknowledged: on the chain
}
```

N trades the samples a re-route can lose against one round trip every N ms. The first pass
takes the acknowledged branch, which binds the chain to begin with. The deadline is what keeps a
reply that never comes (a frozen peer, a reply lost on a link that reports no departure) from
holding the record armed, and the stream unbound, for good. A cancel that answers `IN_FLIGHT`
means the reply is being delivered; the record is free once `armed()` reads false.

A door write is deeper than a local one. On the ESP32-C6 (GCC 15.2, `-Os`) the door's frame is
512 bytes, and below it the hop's is 112 bytes on a learned chain or 240 bytes on the canonical
descent, then the link's own send. Size a stage's task stack for that plus the link's send path,
once per door write the stage makes from inside a delivery.

## Build and run

On the host:

```console
$ cmake -S cpp/core -B build -DBUILD_TESTING=ON
$ cmake --build build --target control_loop
$ ctest --test-dir build -R example_control_loop --output-on-failure
```

On a board, which needs nothing attached because the plant is simulated:

```console
$ cd cpp/platform/esp-idf/examples/control_loop
$ idf.py set-target esp32c6 build
$ idf.py flash monitor        # board-only
```

The app needs `CONFIG_FREERTOS_HZ=1000`, which its `sdkconfig.defaults` sets, so that one tick is
one pass. It runs on chips only. Its `app_main.cpp` says why the ESP-IDF `linux` target is out.

See also: [a STREAM vertex](graph-stream.md) · [one batch, four spellings](graph-batch.md) ·
[borrow: the app's own bytes](view-borrow.md) · [threads](../concepts/concurrency/threads.md).
