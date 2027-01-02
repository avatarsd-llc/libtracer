# subscriber/duplicate-refreshes-way-back

FWD{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/display/temp/~o00000001000000000001, SUBSCRIBER{}, 0x15{<pair 4:2>, display, temp, ~o00000001000000000001} }: a subscribe for the writer's own `/display/temp`, relayed by a hop whose session to the writer came back under the same name.

## The rule this pins

[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendment 5, refining Amendment 3 rule 7: an append whose target and options equal a live
entry's, but whose way back differs (its reverse chain, return route or arrival link), refreshes the
entry's way back **in place**: the slot, the generation and the subject are kept, the refresh is
counted (`subscription_refreshes`), and the answer is the entry's identity, as for any duplicate.
It does so only when the append passes the gate a new entry would, and its subject is the entry's.
From another subject it is refused `tr::access::denied` and the entry keeps its old chain.
A node that judges no subject is open access, so any writer refreshes.

The live entry here was made by the same writer through the hop's earlier session, whose element
was `<pair 4:1>`. Before this amendment the duplicate answered the identity and kept `<pair 4:1>`,
which the hop refuses, so the writer's deliveries stopped.

The codec harnesses check the round-trip. The behaviour is bound by the C++ suite
`cpp/core/tests/edge_eviction_test.cpp` (`test_duplicate_refreshes_its_way_back`,
`test_reverse_mint_closes_the_disclosure`), because the subject is not on the wire.

```
0f408c00010001000106000c000673656e736f720474656d701040140002000b00737562736372696265727301000100010600240007646973706c61790474656d70167e6f30303030303030313030303030303030303030310440000015002f00001608040000000200000007646973706c61790474656d70167e6f3030303030303031303030303030303030303031
```
