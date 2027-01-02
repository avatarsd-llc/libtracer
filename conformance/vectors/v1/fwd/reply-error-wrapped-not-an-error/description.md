# fwd/reply-error-wrapped-not-an-error

FWD{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001, src=<empty>, 0x15{sensor, temp}, STATUS{ ERROR{ VALUE u16=0x0020 } } }: the `fwd/fwd-reply-error` frame with its `ERROR` inside a `STATUS`.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.6: the one error spelling of a reply write is a **top-level** `ERROR`. The requester
reads the payload against the op its own pending record holds (§9.2 condition 3):

- to a recorded `WRITE`, the result is the empty `STATUS` or an 8-byte identity `VALUE`; a
  non-empty `STATUS` is neither, so the reply does not match, changes nothing and is counted
  `reply_unmatched`;
- to a recorded `READ`, any one TLV is the value read, so this `STATUS` is the result, not a
  failure.

In neither case does a reader surface `0x0020` as the request's error. The codec round-trips the
bytes; the refusal is the reader's. Emitters never produce it.

## Provenance

This replaces `fwd/reply-error-bare-ignored`, which pinned the opposite half of the old rule
(RFC-0004 erratum 2026-10-08: a bare `ERROR` was not a reply error). Under RFC-0030 the bare
`ERROR` is the canonical form (`fwd/fwd-reply-error`) and the wrapped one is the odd spelling out.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 111 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 6B 00` | FWD, PL=1, body length 107 |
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
| 81 | `15 00 0C 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 12 |
| 85 | `06 "sensor"` | the request's residual `dst`, NAME 1 |
| 92 | `04 "temp"` | NAME 2 |
| 97 | `09 40 0A 00` | STATUS, PL=1, body length 10 — the old wrapped spelling |
| 101 | `08 40 06 00` | ERROR, PL=1, body length 6 |
| 105 | `01 00 02 00 20 00` | VALUE u16 LE `0x0020` — `tr::path::not_found` |

Per [HARNESS.md](../../../../HARNESS.md), the codec only. The reader rule is bound in the C++ matching tests and in the Rust
and TypeScript reply readers.

```
0f406b00010001000106004000036e657408646f776e6c696e6b0161036e657408646f776e6c696e6b03636c69087265706c792d6570167e6f30303030303030313030303030303030303030310600000015000c000673656e736f720474656d7009400a0008400600010002002000
```
