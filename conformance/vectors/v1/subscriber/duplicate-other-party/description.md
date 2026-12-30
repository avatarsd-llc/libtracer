# subscriber/duplicate-other-party

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 2 (its example) and Amendment 3, rule 7: **the creator is not part of an entry's identity.** The
same record from two parties answers one identity.

```
FWD { op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x,
      SUBSCRIBER { PATH /net/ws-client/client1/control/input } }
```

```
0f405f00010001000106000c000673656e736f720474656d701040140002000b00737562736372696265727301000100010600020001780440280006002400036e65740977732d636c69656e7407636c69656e743107636f6e74726f6c05696e707574
```

**Behavioural expectation.** The producer has `/sensor/temp` and a link mounted at
`/net/ws-client/client1`. Two peers on two other links each send this frame:

- both appends answer `REPLY{kind=RESULT}` with the same slot and generation;
- `:subscribers[]` lists one entry;
- the next write to `/sensor/temp` sends one `FWD{WRITE}` over the mounted link, with
  `dst=/control/input`, and none to either writer.

The node behind the mount writes the same entry when it subscribes for itself: a `SUBSCRIBER` with no
`PATH`, sent over that link from `src=/control/input`, composes this target (Amendment 2, rule 2) and
answers the same identity. A clear by either party removes the entry for both.

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
