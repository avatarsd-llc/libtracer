# fwd/op-await-retired

FWD{ op=0x02, dst=/sensor/temp, src=/~o00000001000000000001 }: the **retired `AWAIT` opcode**, sent by a requester that wants a reply.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §10.1 and §18 Q7: `AWAIT` (op `2`) is retired; the one-shot subscription replaces remote
await. A terminus that receives op `2`:

- with a **non-empty `src`** answers one reply write carrying `ERROR{tr::schema::type_mismatch}`
  (`0x0030`), so an old requester learns why (the manifest's `answer`);
- with an **empty `src`** drops it and emits no frame (§8.5).

A forwarding hop carries it on unchanged: hops never read `op` (§8.4).

## The request

`0x0F FWD`, `opt.PL=1`, 52 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 30 00` | FWD, PL=1, body length 48 |
| 4 | `01 00 01 00 02` | VALUE u8 `0x02` — `op = 0x02 (retired AWAIT)` |
| 9 | `06 00 0C 00` | PATH `dst`, PL=0, body length 12 |
| 13 | `06 "sensor"` | NAME 1 |
| 20 | `04 "temp"` | NAME 2 |
| 25 | `06 00 17 00` | PATH `src`, PL=0, body length 23 |
| 29 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |

## The answer

The reply write, as the terminus puts it on the link the request arrived on (its own door run
consumed by its walk):

66 bytes.

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 3E 00` | FWD, PL=1, body length 62 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 17 00` | PATH `dst`, PL=0, body length 23 |
| 13 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 36 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 40 | `15 00 0C 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 12 |
| 44 | `06 "sensor"` | the request's residual `dst`, NAME 1 |
| 51 | `04 "temp"` | NAME 2 |
| 56 | `08 40 06 00` | ERROR, PL=1, body length 6 |
| 60 | `01 00 02 00 30 00` | VALUE u16 LE `0x0030` — `tr::schema::type_mismatch` |

## Why this is an `input.bin` case

The frame decodes, and only a terminus refuses it. The manifest declares `"malformed_input": true`,
because op `2` is no longer a defined operation and the C++ legality pre-pass refuses it.

```
0f403000010001000206000c000673656e736f720474656d7006001700167e6f3030303030303031303030303030303030303031
```
