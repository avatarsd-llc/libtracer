# subscriber/target-local

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 2, rule 3 (§4.G.2, reinstated): **a target that names a vertex on the producer delivers into
that vertex, whoever wrote the record.**

```
FWD { op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x,
      SUBSCRIBER { PATH /control/input } }
```

```
0f404900010001000106000c000673656e736f720474656d701040140002000b00737562736372696265727301000100010600020001780440120006000e0007636f6e74726f6c05696e707574
```

**Behavioural expectation.** The producer has the vertices `/sensor/temp` and `/control/input`, and
a peer sends this frame over a link:

- the append answers a reply write carrying the new entry's 8-byte identity;
- the next write to `/sensor/temp` is written into `/control/input`;
- the peer that sent the append receives no delivery: its `src` `/x` is only the route of the reply;
- `:subscribers[N]` reads back a `SUBSCRIBER` whose `PATH` is `/control/input`.

The target has no connection in its path, so the entry also stays when that peer's connection closes
(Amendment 3, rule 5).

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
