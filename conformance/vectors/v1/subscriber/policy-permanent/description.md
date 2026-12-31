# subscriber/policy-permanent

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 3, rules 1 and 4: `delivery_policy` **bit 10 (`0x0400`) is `permanent`**.

```
SUBSCRIBER (PL=1) {
  PATH (PL=0) /net/ws-client/b/control/input
  SETTINGS (PL=1) {
    NAME "delivery_policy" VALUE u16=0x0400   ; bit 10 = permanent
  }
}
```

```
04403f0006001e00036e65740977732d636c69656e74016207636f6e74726f6c05696e7075740b40190002000f0064656c69766572795f706f6c696379010002000004
```

The word decodes as `permanent = 1` and every other field 0. It is a board-to-board link: the target
routes through the producer's link `/net/ws-client/b`.

**Behavioural expectation:**

- when that link's connection closes, the entry stays. It keeps its slot, generation, target and
  options, and a write made while the connection is down is neither delivered nor queued;
- when the connection is up again, the next write is delivered;
- `:subscribers[N]` reads the record back with the bit as written.

The same record without the bit is temporary: the producer removes the entry when that connection
closes (rule 3).

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
