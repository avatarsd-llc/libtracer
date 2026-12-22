# fwd/fwd-write-value

FWD{ op=WRITE, dst=/sensor/temp, src=/reply-ep, payload=VALUE u32=1234 }

```
0f402a00010001000106000c000673656e736f720474656d7006000900087265706c792d657001000400d2040000
```

```
0F 40 2A 00                          FWD, PL = 1, length 42
   01 00 01 00 01                       VALUE op = WRITE
   06 00 0C 00 06 "sensor" 04 "temp"    PATH dst = /sensor/temp
   06 00 09 00 08 "reply-ep"            PATH src = /reply-ep
   01 00 04 00 D2 04 00 00              VALUE u32 1234
```

46 bytes total. Each `PATH` body is a run of packed segment records, `[u8 len][bytes]`, with
`PL = 0` on the `PATH` itself (annex 05 §`0x06`, RFC-0018).
