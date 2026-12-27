# Step 2: a handler vertex

**What you'll build:** a vertex `/heater/setpoint` that fronts a device. A write to it runs
your code, which changes the device; a read of it asks the device. The graph stores nothing
for this vertex.

**Time:** 10 minutes. **You need:** [step 1](ladder-pubsub.md).

CI builds and runs this program as `example_ladder_handler`.

## The code

```{literalinclude} /cpp/core/examples/ladder_handler.cpp
:language: cpp
:linenos:
```

## The code, step by step

**The device.** `heater_t` stands in for hardware: a register, a driver, a remote API. The
handlers reach it through a pointer, so it is declared before the graph and outlives it.

**The write seam.** `heater_write` receives the written value, borrowed for the call, and the
writer's context. It acts on the device and returns a result: a device that rejects a value
returns an error, and the writer gets that error from `write`.

```{literalinclude} /cpp/core/examples/ladder_handler.cpp
:language: cpp
:start-at: "// The write seam"
:end-before: "// The read seam"
```

**The read seam.** `heater_read` is called on every read and returns a fresh value.
`value_ref_t::copy` puts the eight bytes into one block, which the reader holds until it lets
go.

**Registration.** A handler is a pair: a plain function and a pointer it is called with
(`{heater_write, &heater}`). `role_t::HANDLER` tells the graph that a write runs `on_write`
instead of storing the value. Nothing on the wire shows the role: a peer reads and writes
`/heater/setpoint` exactly as it would a stored value.

```{literalinclude} /cpp/core/examples/ladder_handler.cpp
:language: cpp
:start-at: "tr::graph::handlers_t handlers;"
:end-before: "const auto before"
```

## Expected output

```text
read: /heater/setpoint = 18
heater: setpoint -> 21 (command 1)
read: /heater/setpoint = 21
```

## Where to go from here

A subscription delivers by writing, so pointing [step 1's](ladder-pubsub.md)
`subscribe(src, target)` at a handler vertex runs the handler on every delivery. The roles and
what each one means are in [reference 11](../reference/11-vertex-roles-and-aggregation.md).

## Next

[Step 3: a memory source](ladder-memory.md) bounds a node by its buffer.
