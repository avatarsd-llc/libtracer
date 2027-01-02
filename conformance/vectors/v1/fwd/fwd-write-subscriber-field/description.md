# fwd/fwd-write-subscriber-field

FWD{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/reply-ep/~o00000001000000000001, SUBSCRIBER{ target=/reply-ep } } — subscribe is a field-write

The `PATH` of the record is a place on the producer (RFC-0021 Amendment 2, rule 1), so `/reply-ep` here
names a vertex of the node that serves `/sensor/temp`. A consumer that subscribes for itself omits the
`PATH` ([`subscriber/no-target`](../../subscriber/no-target/description.md)). This vector pins the
frame's shape only.

```
0f406200010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106002000087265706c792d6570167e6f303030303030303130303030303030303030303104400d0006000900087265706c792d6570
```
