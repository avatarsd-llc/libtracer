# fwd/fwd-reply-result

FWD{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001, src=<empty>, 0x15{<pair 3:1>}, VALUE u32=1234 } — the **successful reply exactly as the terminus emits it**: a reply write ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.3), not a fourth opcode.

## The point this frame depicts

The terminus C of `fwd/fwd-routed-two-mount`'s route, the instant it has served a `READ` of
`/sensor/temp` and put the reply on its link back toward B, before any forwarder has consumed a
mount run from it. `fwd/fwd-reply-error` depicts the same point of the same route on the error side.

```
client ◀── A ◀──(net/downlink/cli)── B ◀──(net/downlink/a)── C  [/sensor/temp]
                                                             │
                                                             └── this vector: the frame C emits
```

The requester seeded `src` with its reply path, its reply endpoint `/reply-ep` followed by its token (`/reply-ep/~o00000001000000000001`, §8.2), the `src` `fwd/fwd-routed-two-mount` carries. A and B each
prepended their arrival door's NAME run (§8.4 rule 1), and C, a receiver like any other, prepended its
own (`net/downlink/b`, `fwd/terminus-stamps-arrival-door`). C answers with one reply write:

| | request, as stamped at C | reply, as C emits it |
| --- | --- | --- |
| `op` | `READ` | `WRITE` |
| `dst` | `/sensor/temp` | `/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` |
| `src` | `/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` | empty |
| payload | — | the value TLV (§8.6) |
| `0x15` | — | `<pair 3:1>`, the served vertex (§8.7) |

C walks the reply's `dst` from its own root: the head is its own door run, which the walk consumes,
so the frame on C's link starts at B's run. On the wire the `dst` equals the `REPLY` `dst` this
vector carried before, apart from the token (§8.4). There is no `kind` child: the requester reads an
`ERROR` at top level as a failure and anything else as the result of the op it recorded (§8.6).

## How it gets home

| Hop | Node | Registry match | `dst` after | `0x15` after |
| --- | --- | --- | --- | --- |
| — | C emits | its own door run (consumed) | `/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` | `<pair 3:1>` |
| 1 | B | `net/downlink/a` | `/net/downlink/cli/reply-ep/~o00000001000000000001` | `<B's element for its door to C><pair 3:1>` |
| 2 | A | `net/downlink/cli` | `/reply-ep/~o00000001000000000001` | `<A's element for its door to B><B's …><pair 3:1>` |
| — | client | `~o00000001000000000001` is a reply token at its reply endpoint | (a reply write, matched by token, §9.2) | the client prepends its own door element and learns the chain |

Every hop stamps opcode-agnostically: the reply's `src` is empty and stays empty (§8.5), and its
`0x15` child grows by one element per receiving node (§8.4 rule 2). The chain the client ends with
is `fwd/reply-0x15-forward-chain`.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 104 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 64 00` | FWD, PL=1, body length 100 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 40 00` | PATH `dst`, PL=0, body length 64 |
| 13 | `03 "net"` | B's mount run for its link to A, segment 1 |
| 17 | `08 "downlink"` | segment 2 (module) |
| 26 | `01 "a"` | segment 3 (connection name) |
| 28 | `03 "net"` | A's mount run for its link to the client, segment 1 |
| 32 | `08 "downlink"` | segment 2 (module) |
| 41 | `03 "cli"` | segment 3 (connection name) |
| 45 | `08 "reply-ep"` | the requester's reply endpoint |
| 54 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 77 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 81 | `15 00 0B 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 11 |
| 85 | `00 16 08 03 00 00 00 01 00 00 00` | PAIR 3:1 — the served vertex `/sensor/temp` at C (the responder's seed) |
| 96 | `01 00 04 00 D2 04 00 00` | VALUE u32 LE `1234` — the served value |

## What this vector does and does not gate

Per [HARNESS.md](../../../../HARNESS.md), a vector gates the **codec** only. The stamping, the walk and the homeward descent
are behavioural claims bound in the C++ suite (HARNESS.md's behavioural table): the terminus's reply
is pinned byte-exactly against the production router.

```
0f406400010001000106004000036e657408646f776e6c696e6b0161036e657408646f776e6c696e6b03636c69087265706c792d6570167e6f30303030303030313030303030303030303030310600000015000b00001608030000000100000001000400d2040000
```
