# fwd/reply-0x15-forward-chain-name

FWD{ op=WRITE, dst=/~o00000001000000000001, src=<empty>, 0x15{net/uplink/b<pair 3:1>}, VALUE u32=1234 } — the **NAME run arm** of the forward-chain learning, as a relaying hop forwards a reply write.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.4 rule 2 and §8.7 (amending [RFC-0029](../../../../../docs/spec/rfcs/0029-one-path-primitive.md) §6.2): every node that receives a frame carrying a
`0x15` child prepends its element for the door it arrived through: the door's PAIR when it can issue
one, its NAME run when it cannot, **never nothing**. On a reply write that chain is the way back to
the responder, which is the forward chain the requester learns. Here the hop prepends its NAME run `net/uplink/b`, because it can issue no PAIR for that link (its connection vertex retired under it).

The rule is opcode-agnostic: the hop does not know this `WRITE` is a reply. It stamps `src` by the
same rule, and an empty `src` stays empty (§8.5). The elements behind the hop's own are relayed as
they arrived. The twin [`reply-0x15-forward-chain-pair`](../reply-0x15-forward-chain-pair/description.md)
differs only in the hop's element; the full two-hop chain is `fwd/reply-0x15-forward-chain`.

## Provenance

This replaces `fwd/reply-src-accumulates-forward-route-name`: the same elements, moved from the
reply's `src` into its `0x15` child (§8.7: "the bytes are equal, apart from the 4-byte `0x15`
header"), with the `kind` child gone and the reply endpoint segment now the requester's token.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 76 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 48 00` | FWD, PL=1, body length 72 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 17 00` | PATH `dst`, PL=0, body length 23 |
| 13 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 36 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 40 | `15 00 18 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 24 |
| 44 | `03 "net"` | the hop's NAME run for that link, segment 1 |
| 48 | `06 "uplink"` | segment 2 (module) |
| 55 | `01 "b"` | segment 3 (connection name) |
| 57 | `00 16 08 03 00 00 00 01 00 00 00` | PAIR 3:1 — the responder's seed, relayed as it arrived |
| 68 | `01 00 04 00 D2 04 00 00` | VALUE u32 LE `1234` — the served value |

Per [HARNESS.md](../../../../HARNESS.md), the codec only; the stamping is bound byte-exactly against the production router in
the C++ suite (HARNESS.md's behavioural table).

```
0f404800010001000106001700167e6f30303030303030313030303030303030303030310600000015001800036e65740675706c696e6b0162001608030000000100000001000400d2040000
```
