# subscriber/permanent-named-peer

[RFC-0031](../../../../../docs/spec/rfcs/0031-bus-session-anchors-are-children-of-their-door.md)
Amendment 1, rule 8: **a peer with a lasting name takes a permanent entry**, and the entry follows the
name.

```
FWD { op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x,
      SUBSCRIBER { SETTINGS { NAME "delivery_policy" VALUE u16=0x0400 } } }
```

```
0f405400010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106000200017804401d000b40190002000f0064656c69766572795f706f6c696379010002000004
```

The bytes are those of [permanent-unnamed-peer](../permanent-unnamed-peer/description.md): the
listener that carries them decides.

**Behavioural expectation.** The record names no `PATH`, so its target is the writer
([RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendment
2, rule 2). A peer whose lasting name is `cam` sends this frame over the listener `/net/hall`:

- the append answers a reply write carrying the entry's 8-byte identity, and `:subscribers[]` lists the
  target `/net/hall/cam/x`;
- when the peer leaves, the entry stays and nothing is delivered, also not to another peer that takes
  the connection's place;
- when a peer named `cam` arrives again, on any connection, the next write to `/sensor/temp` is
  delivered to it through the same entry.

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes.
