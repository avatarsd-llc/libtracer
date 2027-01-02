# subscriber/append-composed-target-drops-token

FWD{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/display/temp/~o00000001000000000001, SUBSCRIBER{} }: a subscribe for the writer's own `/display/temp`, as it arrives at the producer over link `mem/a`.

## The rule this pins

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendment 4, refining Amendment 2 rule 2: a `SUBSCRIBER` with no `PATH` names
the writer, and the producer composes the target from the request's return address (the arrival
door's run followed by the `src` as it arrived). When the return address's **last** segment matches
the reserved reply-token grammar (a NAME that begins `~o`, [RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.1), the producer strips
**exactly that one segment**; nothing else is ever stripped.

| | bytes |
| --- | --- |
| `src` as it arrives | `/display/temp/~o00000001000000000001` |
| return address at the producer (door run `net/mem/a` stamped, §8.4) | `/net/mem/a/display/temp/~o00000001000000000001` |
| stored and listed target (`:subscribers[0]`) | **`/net/mem/a/display/temp`** |
| ack `dst`, as the producer addresses it | `/net/mem/a/display/temp/~o00000001000000000001` |
| ack `dst` on the link `mem/a` (the walk consumed the door run) | `/display/temp/~o00000001000000000001` |

The append's ack goes to the **full** `src`, token included, and the requester matches it by the
token (§9.2). Later deliveries go to the stripped target, `/display/temp` on the requester, and never
carry the token. A `:subscribers[0]` read lists the composed `PATH` `/net/mem/a/display/temp`.

## The request

`0x0F FWD`, `opt.PL=1`, 93 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 59 00` | FWD, PL=1, body length 89 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 0C 00` | PATH `dst`, PL=0, body length 12 |
| 13 | `06 "sensor"` | NAME 1 |
| 20 | `04 "temp"` | NAME 2 |
| 25 | `10 40 14 00` | FIELD `:subscribers[]`, PL=1, body length 20 (NAME `subscribers`, VALUE index_mode `0x01` ELEMENT append) |
| 49 | `06 00 24 00` | PATH `src`, PL=0, body length 36 |
| 53 | `07 "display"` | the requester's delivery target, NAME 1 |
| 61 | `04 "temp"` | NAME 2 |
| 66 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 89 | `04 40 00 00` | SUBSCRIBER, PL=1, no children: no `PATH` (the writer is the target) |

## The answer

The ack (the manifest's `answer`): a reply write carrying the new entry's 8-byte identity (§9.7
item 1), slot 0, generation 1:

80 bytes.

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 4C 00` | FWD, PL=1, body length 76 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 24 00` | PATH `dst`, PL=0, body length 36 |
| 13 | `07 "display"` | the requester's delivery target, NAME 1 |
| 21 | `04 "temp"` | NAME 2 |
| 26 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 49 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 53 | `15 00 0B 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 11 |
| 57 | `00 16 08 02 00 00 00 00 00 00 00` | PAIR 2:0 — `/sensor/temp`, the vertex the append was applied to |
| 68 | `01 00 08 00 00 00 00 00 01 00 00 00` | VALUE 8 bytes — entry identity: u32 slot `0`, u32 generation `1` |

Per [HARNESS.md](../../../../HARNESS.md), the codec only; the composition, the strip and the ack are bound in the C++ suite
(HARNESS.md's behavioural table).

```
0f405900010001000106000c000673656e736f720474656d701040140002000b00737562736372696265727301000100010600240007646973706c61790474656d70167e6f303030303030303130303030303030303030303104400000
```
