# fwd/pair-stale-generation-not-found

The answer a node gives a PAIR it **cannot validate** ([RFC-0029](../../../../../docs/spec/rfcs/0029-one-path-primitive.md) §6 step 2, §6.3), as a reply write
([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.3):

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 65 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 3D 00` | FWD, PL=1, body length 61 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 17 00` | PATH `dst`, PL=0, body length 23 |
| 13 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 36 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 40 | `15 00 0B 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 11 |
| 44 | `00 16 08 03 00 00 00 01 00 00 00` | PAIR 3:1 — the refused element: the request's residual `dst`, echoed as it arrived |
| 55 | `08 40 06 00` | ERROR, PL=1, body length 6 |
| 59 | `01 00 02 00 20 00` | VALUE u16 LE `0x0020` — `tr::path::not_found` |

`tr::path::not_found` (`0x0020`), a top-level `ERROR` (§8.6) — nothing forwarded, nothing applied,
nothing repaired. The reply's `dst` is the request's `src` (the requester's token alone, the
request having arrived in one hop), its `src` is empty, and its `0x15` child is seeded with the
request's residual `dst` as it arrived: the refused PAIR, echoed verbatim. A refusal seeds what
the requester sent, never a PAIR of its own, so it discloses no slot (§8.7).

**One answer for every way the dereference fails**: the index is out of range, the generation
moved (the vertex was retired, or its slot re-tenanted), the generation saturated, or the slot
holds a placeholder. RFC-0024 §5.3's drop-never-mis-route and RFC-0027 §7.2's `NOT_FOUND` are one
rule here; a multi-element **forward** refusal answers too, rather than dropping silently.

The origin's recovery is the canonical string it still holds: it clears its cached chain and
re-sends the string, and the reply to that re-teaches the chain (§6.3). **One failed operation is
the entire cost** — no withdraw frame, no lease, no TTL, no repair.

## What this vector gates

The codec. That the production router answers a stale pair with exactly these bytes (modulo the
echoed pair's value, which is whichever the owner refused) is bound by
`cpp/core/tests/path_pair_test.cpp` — `vectors` and `refusals` (moved generation, out-of-range index,
stale hop element, saturated generation, retired vertex).

## Provenance

Re-authored for #1946 (RFC-0030 §15.2): this was `FWD{op=REPLY, dst=/reply-ep, src=<pair 3:1>,
kind=ERROR, STATUS{ERROR}}`. The echoed pair moved from `src` to the `0x15` child, the `ERROR`
is top level, and the reply endpoint segment is the requester's token.

```
0f403d00010001000106001700167e6f30303030303030313030303030303030303030310600000015000b00001608030000000100000008400600010002002000
```
