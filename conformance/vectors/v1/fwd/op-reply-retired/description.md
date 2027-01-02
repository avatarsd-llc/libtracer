# fwd/op-reply-retired

FWD{ op=0x03, dst=/net/downlink/a/net/downlink/cli/reply-ep, src=<pair 3:1>, kind=RESULT, VALUE u32=1234 }: the **retired `REPLY` opcode**. These are exactly the bytes `fwd/fwd-reply-result` carried before #1946.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §10.1: `REPLY` (op `3`) is retired; a reply is a `WRITE` (§8.3). Any receiving node, hop or
terminus, that reads op `3` **drops** the frame, emits **no frame** in response (the manifest's
`"answer": {"frames": 0}`) and counts it as malformed (`malformed_rx`). Unlike a retired `AWAIT`,
it is never answered: a reply requests no reply, and answering one could loop between two nodes.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 82 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 4E 00` | FWD, PL=1, body length 78 |
| 4 | `01 00 01 00 03` | VALUE u8 `0x03` — `op = 0x03 (retired REPLY)` |
| 9 | `06 00 29 00` | PATH `dst` = `/net/downlink/a/net/downlink/cli/reply-ep`, body length 41 |
| 54 | `06 00 0B 00` | PATH `src`, body length 11: PAIR 3:1 |
| 69 | `01 00 01 00 00` | VALUE u8 `0x00` — the retired `kind = RESULT` child |
| 74 | `01 00 04 00 D2 04 00 00` | VALUE u32 LE `1234` |

## Why this is an `input.bin` case

The frame decodes. The manifest declares `"malformed_input": true`, because op `3` is no longer a
defined operation and the C++ legality pre-pass refuses it.

```
0f404e00010001000306002900036e657408646f776e6c696e6b0161036e657408646f776e6c696e6b03636c69087265706c792d657006000b000016080300000001000000010001000001000400d2040000
```
