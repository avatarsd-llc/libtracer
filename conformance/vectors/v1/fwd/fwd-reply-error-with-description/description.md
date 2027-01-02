# fwd/fwd-reply-error-with-description

FWD{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001, src=<empty>, 0x15{sensor, temp}, ERROR{ VALUE u16=0x0020, DESCRIPTION 'no such vertex' } }: the `fwd/fwd-reply-error` frame with a `DESCRIPTION` after the identity.

## The rule this pins

RFC-0002 §C and reference/05 §`0x08`: an `ERROR`'s **first child is the identity**, selected by its
type (`VALUE` for a registered code, `NAME` for the string form); later children are optional
detail. A reader of a reply write ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.6) takes the code from child 0 and ignores the
detail: here it reads `0x0020` (`tr::path::not_found`) and treats the `DESCRIPTION` as text only.
A reader that takes the last child, or requires exactly one child, loses the identity.

Emitters stay canonical: the reference terminus sends the code-only `ERROR` of `fwd/fwd-reply-error`.
This vector is what a reader must **accept**, not a licence to emit detail.

## Provenance

This replaces `fwd/fwd-reply-error-after-description`, which put a `DESCRIPTION` before the `ERROR`
inside a `STATUS` payload. A reply's error is no longer a `STATUS` child (§8.6), so that rule has
nothing left to apply to.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 125 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 79 00` | FWD, PL=1, body length 121 |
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
| 97 | `08 40 18 00` | ERROR, PL=1, body length 24 |
| 101 | `01 00 02 00 20 00` | VALUE u16 LE `0x0020` — `tr::path::not_found` |
| 107 | `03 00 0E 00` | DESCRIPTION, length 14: `'no such vertex'` |

Per [HARNESS.md](../../../../HARNESS.md), the codec only; the reader rule is bound in the Rust and TypeScript suites.

```
0f407900010001000106004000036e657408646f776e6c696e6b0161036e657408646f776e6c696e6b03636c69087265706c792d6570167e6f30303030303030313030303030303030303030310600000015000c000673656e736f720474656d700840180001000200200003000e006e6f207375636820766572746578
```
