# fwd/empty-src-preserved-across-hop

FWD{ op=WRITE, dst=/net/uplink/c/sensor/temp, src=<empty>, VALUE u32=1234 }: an **unacknowledged write in flight**, one hop in.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.5 (folding #1502, amending RFC-0004 Amendment 2): a `FWD` whose `src` is the empty
`PATH` requests no reply, and a forwarding hop **MUST NOT grow an empty `src`** (§8.4 rule 1). The
marker therefore survives any number of hops, and the terminus applies the write and emits no
frame, on success, refusal and denial alike.

```
client ──▶ A ──(net/uplink/b)──▶ B ──(net/uplink/c)──▶ C  /sensor/temp
                                   │
                                   └── this vector: the frame A puts on its link to B
```

| Hop | Node | Registry match | `dst` after | `src` after |
| --- | --- | --- | --- | --- |
| origin | client | — | `/net/uplink/b/net/uplink/c/sensor/temp` | empty |
| 1 | A | `net/uplink/b` | **`/net/uplink/c/sensor/temp`** | **empty** |
| 2 | B | `net/uplink/c` | `/sensor/temp` | empty |
| — | C | terminus | applies, emits nothing | — |

Under the old rule a hop prepended its door run to every `src`, so a multi-hop empty `src` arrived
non-empty and drew a reply (RFC-0004 Amendment 2's single-hop scope boundary). §8.5 resolves that
boundary. The single-hop form is `fwd/fwd-write-unacknowledged`.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 50 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 2E 00` | FWD, PL=1, body length 46 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 19 00` | PATH `dst`, PL=0, body length 25 |
| 13 | `03 "net"` | B's mount (the next hop), segment 1 |
| 17 | `06 "uplink"` | segment 2 (module) |
| 24 | `01 "c"` | segment 3 (connection name) |
| 26 | `06 "sensor"` | residual, NAME 1 |
| 33 | `04 "temp"` | residual, NAME 2 |
| 38 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 42 | `01 00 04 00 D2 04 00 00` | VALUE u32 LE `1234` — the served value |

Per [HARNESS.md](../../../../HARNESS.md), the codec only; that the hop leaves `src` empty and the terminus emits nothing is
bound in the C++ suite (HARNESS.md's behavioural table).

```
0f402e00010001000106001900036e65740675706c696e6b01630673656e736f720474656d700600000001000400d2040000
```
