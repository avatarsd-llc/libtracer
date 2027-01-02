# subscriber/target-unresolved

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 2, rule 3: **a peer's append whose target names nothing on the producer is refused, and no
entry is added.**

```
FWD { op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x,
      SUBSCRIBER { PATH /control/missing } }
```

```
0f404b00010001000106000c000673656e736f720474656d701040140002000b0073756273637269626572730100010001060002000178044014000600100007636f6e74726f6c076d697373696e67
```

**Behavioural expectation.** The producer has `/sensor/temp` and no vertex `/control/missing`, and
the path routes through no mount. A peer sends this frame over a link:

- the append answers a reply write carrying a top-level `ERROR{tr::path::not_found}` (`0x0020`);
- `:subscribers[]` lists no entry, and the next write to `/sensor/temp` is delivered nowhere, the
  writer included: binding the entry to the writer instead is the silent fallback §4.F forbids.

The owner may still name a vertex that does not exist yet, so the same record written in process is
admitted. [`target-local`](../target-local/description.md) is the same append with a target that
exists.

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
