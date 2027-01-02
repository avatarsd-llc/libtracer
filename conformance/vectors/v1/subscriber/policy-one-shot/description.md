# subscriber/policy-one-shot

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§10.4: `delivery_policy` **bit 8 (`0x0100`) is `one_shot`**.

```
SUBSCRIBER (PL=1) {
  PATH (PL=0) /log/temp
  SETTINGS (PL=1) {
    NAME "delivery_policy" VALUE u16=0x0100   ; bit 8 = one_shot
  }
}
```

```
04402a0006000900036c6f670474656d700b40190002000f0064656c69766572795f706f6c696379010002000001
```

The word decodes as `one_shot = 1` and every other field 0. Appended to a producer's
`:subscribers[]`, it installs one entry whose target is the local vertex `/log/temp`.

**Behavioural expectation:**

- the producer's next write is delivered to `/log/temp` once, as an ordinary
  `FWD{WRITE, src = <empty>}` when the target is remote, and the entry is removed in the same
  step: `:subscribers[N]` names nothing afterwards, and the entry's generation names nothing either;
- no later write is delivered on it, and of two writes that race, exactly one delivers;
- a `durability_request` bit beside it makes the latched value that one delivery;
- `:subscribers[N]` reads the record back with the bit as written while the entry is live.

This is how `await` is carried (RFC-0030 §10.4): a host-API await below a door appends this
record with no `PATH`, and the first delivery ends the requester's pending handle.

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): every core round-trips the bytes. The
behaviour needs a graph, so it is bound by the C++ suite (the row in HARNESS.md names the test).
The Rust and TypeScript suites check that their builders produce these bytes and their readers
read the target and the policy back.
