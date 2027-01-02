# subscriber/no-target

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 2, rule 2: **a `SUBSCRIBER` with no `PATH` means the writer.** The producer composes the
target from the request's return address.

```
SUBSCRIBER (PL=1) { }                  ; no children: no target_path
```

```
04400000
```

**Behavioural expectation.** Carried as the payload of a routed subscribe, a
`FWD{ op=WRITE, dst=<producer>, FIELD :subscribers[], src=<return route>, SUBSCRIBER{} }`
arriving over a link:

- the append is admitted and answered with a reply write carrying the entry's identity;
- the target is the producer's own name for the arrival link (the mount run, and the peer segment on
  a peer-named link), followed by the `src` as it arrived;
- a later write at the producer is delivered as `FWD{WRITE}` over that link, with `dst` = the
  accumulated `src` of the subscribe;
- a `:subscribers[N]` read shows the composed `PATH`, not an empty record;
- the same write with that `PATH` spelled names the same entry.

A routed `:subscribers[N]` write of these bytes replaces slot N's entry with one that delivers to the
writer. The bytes name no target only when there is no return address: an owner's write in process,
or a routed write with an empty `src`, is refused `ERROR{tr::schema::type_mismatch}` (`0x0030`).

## What this vector gates, and where the behaviour is bound

Codec only, per [HARNESS.md](../../../../HARNESS.md): these 4 bytes are a well-formed TLV, so
every core round-trips them. The admission is bound in `cpp/core/tests/op_resolve_test.cpp`,
`test_routed_append_needs_no_target`: the routed append answers `RESULT`, the producer's next
write reaches the remote sink on the arrival link with the subscribe's `src` as its return
route, and the ablation writes the same bytes through the local field door and gets
`TYPE_MISMATCH`. The bindings check that their SUBSCRIBER target reader finds no target in
these bytes, and that their builders for a writer's own subscribe produce them.
