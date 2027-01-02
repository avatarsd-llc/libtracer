# fwd/write-error-value-refused

FWD{ op=WRITE, dst=/sensor/temp, src=/~o00000001000000000001, ERROR{ VALUE u16=0x0020 } }: a **data write of an `ERROR`**.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.6 (normative, new): a data write (a `WRITE` with no `FIELD`) whose top-level payload
TLV is `ERROR` (`0x08`) MUST be refused with `tr::schema::type_mismatch`, except when it is a reply
write, whose `dst` ends in a reply token at the node reading it. This is ADR-0010's closed error
boundary made a gate, and it is what lets a requester read a reply's outcome with no `kind` child:
an `ERROR` at top level is always a failure, never a value. `STATUS` stays writable as data
(RFC-0004 §D's keepalive and liveness writes). The vertex keeps its value.

## The request

`0x0F FWD`, `opt.PL=1`, 62 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 3A 00` | FWD, PL=1, body length 58 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 0C 00` | PATH `dst`, PL=0, body length 12 |
| 13 | `06 "sensor"` | NAME 1 |
| 20 | `04 "temp"` | NAME 2 |
| 25 | `06 00 17 00` | PATH `src`, PL=0, body length 23 |
| 29 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 52 | `08 40 06 00` | ERROR, PL=1, body length 6 |
| 56 | `01 00 02 00 20 00` | VALUE u16 LE `0x0020` — `tr::path::not_found` |

## The answer

The reply write to the request's `src` (the manifest's `answer`):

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

Per [HARNESS.md](../../../../HARNESS.md), the codec only; the refusal and the reply-endpoint exception are bound in the C++
suite (HARNESS.md's behavioural table).

```
0f403a00010001000106000c000673656e736f720474656d7006001700167e6f303030303030303130303030303030303030303108400600010002002000
```
