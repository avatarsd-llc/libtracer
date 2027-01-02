# subscriber/permanent-unnamed-peer

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 3, rule 6: **a permanent entry needs a target that can come back.** One whose target routes
through a peer with no name lasting beyond its connection is refused.

```
FWD { op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x,
      SUBSCRIBER { SETTINGS { NAME "delivery_policy" VALUE u16=0x0400 } } }
```

```
0f405400010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106000200017804401d000b40190002000f0064656c69766572795f706f6c696379010002000004
```

**Behavioural expectation.** The record names no `PATH`, so its target is the writer (Amendment 2,
rule 2). A peer of a flat listener sends this frame:

- the append answers a reply write carrying a top-level `ERROR{tr::path::invalid}` (`0x0021`);
- `:subscribers[]` lists no entry, and the next write to `/sensor/temp` sends that peer nothing.

A peer whose name the listener made up for one connection is refused the same way: `p0~7`, and
`ip-10-0-0-5~41` as much, because a name that shows an address promises no more
([RFC-0031](../../../../../docs/spec/rfcs/0031-bus-session-anchors-are-children-of-their-door.md)
Amendment 1). A peer with a lasting name is not
([permanent-named-peer](../permanent-named-peer/description.md)). Two controls are admitted: the same frame with the bit clear, which makes a temporary entry, and the same frame over a
link whose name outlasts its connection.

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
