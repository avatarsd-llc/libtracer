# fwd/fwd-write-value

FWD{ op=WRITE, dst=/sensor/temp, src=/reply-ep/~o00000001000000000001, payload=VALUE u32=1234 }

```
0f404100010001000106000c000673656e736f720474656d7006002000087265706c792d6570167e6f303030303030303130303030303030303030303101000400d2040000
```

```
0F 40 41 00                          FWD, PL = 1, length 65
   01 00 01 00 01                       VALUE op = WRITE
   06 00 0C 00 06 "sensor" 04 "temp"    PATH dst = /sensor/temp
   06 00 20 00 08 "reply-ep"            PATH src = /reply-ep/~o00000001000000000001
               16 "~o00000001000000000001"
   01 00 04 00 D2 04 00 00              VALUE u32 1234
```

69 bytes total. Each `PATH` body is a run of packed segment records, `[u8 len][bytes]`, with
`PL = 0` on the `PATH` itself (annex 05 §`0x06`, RFC-0018).
