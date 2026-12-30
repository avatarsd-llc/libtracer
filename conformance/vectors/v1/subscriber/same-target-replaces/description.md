# subscriber/same-target-replaces

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 3, rule 7: **one entry per target; the last write wins.** An append that names a live entry's
target with another `delivery_policy` replaces that entry in its slot.

```
FWD { op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x,
      SUBSCRIBER { PATH /control/input
                   SETTINGS { NAME "delivery_policy" VALUE u16=0x0001 } } }   ; reliability = 1
```

```
0f406600010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106000200017804402f0006000e0007636f6e74726f6c05696e7075740b40190002000f0064656c69766572795f706f6c696379010002000100
```

**Behavioural expectation.** The producer first admitted [`target-local`](../target-local/description.md),
the same append with no policy. Then this frame arrives, from the same peer or another:

- it answers `REPLY{kind=RESULT}` with the same slot and a new generation;
- `:subscribers[]` lists one entry, which carries `delivery_policy = 0x0001`;
- the next write to `/sensor/temp` reaches `/control/input` once;
- a clear guarded by the first generation answers `tr::path::not_found` and clears nothing;
- the same frame sent again changes nothing and answers the new generation.

The comparison leaves out bit 9 (`suspended`): a record that differs only there is a duplicate, not a
replace.

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
