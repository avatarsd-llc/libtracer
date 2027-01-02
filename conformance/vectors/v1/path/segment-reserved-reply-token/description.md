# path/segment-reserved-reply-token

A structurally well-formed PATH whose second segment, `~o00000001000000000001`, begins with the two bytes `~o`:
the reserved reply-token prefix ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.1; reference/03 §Reserved segment prefix). Outer:
type=0x06 PATH, opt=0x00 (PL MUST be 0 under the packed body of RFC-0018), length=31. Two
packed segment records: `07 "display"` (8 bytes), `16 "~o00000001000000000001"` (23 bytes). 35 bytes total.

```
06 00 1F 00 07 64 69 73 70 6C 61 79 16 7E 6F 30 30 30 30 30 30 30 31 30 30 30 30 30 30 30 30 30 30 30 31
```

This is a **codec-tier** vector: a packed path places no constraint on segment bytes, and a reply
path carries exactly this segment on the wire (`fwd/fwd-reply-result`), so every core MUST carry
these bytes across `decode`→`encode` bit-for-bit.

What the vector *pins* is the naming rule (its `expected.json` carries the prefix as
`reserved_prefix`): **any NAME segment that begins with `~o` is reserved** for the reply endpoint's
tokens. No vertex, field step, lasting name, session name or mount may take it, and minting
anything through it is refused. Each tier's **own** host suite must assert that its one segment
predicate (`graph::valid_segment` in C++, ADR-0073 §1) refuses this vector's `~o00000001000000000001` segment
and accepts the `display` control, as it does for `path/path-reserved-brackets`. The character
`~` alone is not reserved: `~x` and `a~o` stay valid segments. The binding tests are listed in
HARNESS.md's behavioural-vector table.
