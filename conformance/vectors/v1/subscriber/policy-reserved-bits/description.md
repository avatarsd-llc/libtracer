# subscriber/policy-reserved-bits

[RFC-0022](../../../../../docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md)
§5.3 — **reserved bits are ignored, not an error**:

```
SUBSCRIBER (PL=1) {
  PATH (PL=0) { 06 "client" }
  SETTINGS (PL=1) {
    NAME "delivery_policy" VALUE u16=0xFFC1   ; bits 6-15 all set, plus reliability=1
  }
}
```

`0xFFC1` decodes as:

| bits | field | value here | assigned by |
| ---: | --- | --- | --- |
| 0–1 | `reliability` | 1 | RFC-0022 §3.A |
| 2–4 | `priority` | 0 | RFC-0022 §3.A |
| 5 | `durability_request` | 0 | RFC-0022 §3.A |
| 6–7 | `delivery_class` | 3, **stream** | [RFC-0025](../../../../../docs/spec/rfcs/0025-stream-class-values.md) §4.1 |
| 8 | `one_shot` | 1 | [RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §10.4 |
| 9 | `suspended` | 1 | [RFC-0035](../../../../../docs/spec/rfcs/0035-subscribers-slot-surface-suspend-and-manage.md) §3 |
| 10 | `permanent` | 1 | [RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendment 3 |
| 11–15 | reserved | all set | — |

**The bytes are unchanged.** Each of those RFCs took bits out of the reserved range, and a `0` there
keeps the behaviour of a sender that predates the assignment. This vector's word always carried `1`
in all of them, so each assignment only narrows what the vector says is reserved: bits 6–15 at
first, **bits 11–15** now.

A conforming receiver MUST accept the subscribe and MUST ignore bits 11–15 — it may not
reject the frame, and it may not let those bits leak into the fields below them. The bits are
carried verbatim, so the subscription reads back from `:subscribers[]` unchanged: a node that
predates a bit's meaning round-trips it rather than erasing it. For the same reason a read-back does
not prove that the producer honours an assigned bit.

```
044028000600070006636c69656e740b40190002000f0064656c69766572795f706f6c69637901000200c1ff
```
