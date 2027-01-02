# fwd/reply-0x15-forward-chain

FWD{ op=WRITE, dst=/reply-ep/~o00000001000000000001, src=<empty>, 0x15{<pair 5:1><pair 7:1><pair 3:1>}, VALUE u32=1234 } — the **forward chain a reply write carries home**.

## The point this frame depicts

[`fwd/fwd-reply-result`](../fwd-reply-result/description.md) after both hops have relayed it, as A
puts it on its link to the client:

```
client ◀──(A: 5:1)── A ◀──(B: 7:1)── B ◀──────── C  [/sensor/temp = 3:1]
   │
   └── this vector: the frame the client receives
```

| Node | Receives over | Prepends to `0x15` ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.4 rule 2) | `dst` it forwards |
| --- | --- | --- | --- |
| C | — (responder) | seeds `<pair 3:1>`, the vertex it served (§8.7) | `/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` |
| B | its link to C | `<pair 7:1>` | `/net/downlink/cli/reply-ep/~o00000001000000000001` |
| A | its link to B | `<pair 5:1>` | `/reply-ep/~o00000001000000000001` |
| client | its link to A | its own element for that door | (reply endpoint) |

## The rule this pins

§8.7: at the reply endpoint the `0x15` child holds the **complete forward chain, head-first, from
the requester's root**, once the requester has prepended its own element for the door the reply
arrived through (the door the request left by). A **matched** reply installs it in the path object's
chain cache (§5.2); an unmatched one teaches nothing. Learning rides `0x15`, not `src`, which is
what lets every node stamp without knowing whether a `WRITE` is a reply (§8.4). The reply's `src`
stays empty across every hop (§8.5).

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 94 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 5A 00` | FWD, PL=1, body length 90 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 20 00` | PATH `dst`, PL=0, body length 32 |
| 13 | `08 "reply-ep"` | the requester's reply endpoint |
| 22 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 45 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 49 | `15 00 21 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 33 |
| 53 | `00 16 08 05 00 00 00 01 00 00 00` | PAIR 5:1 — A's connection vertex for its link to B (prepended by A) |
| 64 | `00 16 08 07 00 00 00 01 00 00 00` | PAIR 7:1 — B's connection vertex for its link to C (prepended by B) |
| 75 | `00 16 08 03 00 00 00 01 00 00 00` | PAIR 3:1 — the served vertex at C (C's seed) |
| 86 | `01 00 04 00 D2 04 00 00` | VALUE u32 LE `1234` — the served value |

Per [HARNESS.md](../../../../HARNESS.md), the codec only; the chain learning is bound in the C++ suite (HARNESS.md's
behavioural table).

```
0f405a00010001000106002000087265706c792d6570167e6f3030303030303031303030303030303030303031060000001500210000160805000000010000000016080700000001000000001608030000000100000001000400d2040000
```
