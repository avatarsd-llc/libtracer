# subscriber/policy-bits-6-7-reserved

[RFC-0025](../../../../../docs/spec/rfcs/0025-stream-class-values.md) Amendment 7 — **bits 6–7 of
the delivery policy are reserved**, like bits 8–15:

```
SUBSCRIBER (PL=1) {
  PATH (PL=0) { 06 "client" }
  SETTINGS (PL=1) {
    NAME "delivery_policy" VALUE u16=0x00C0   ; bits 6-7 set, nothing else
  }
}
```

`0x00C0` decodes ([RFC-0022](../../../../../docs/spec/rfcs/0022-delivery-policy-is-per-subscription-vertex-keeps-storage.md)
§3.A, as amended) as `reliability = 0` (bits 0–1), `priority = 0` (bits 2–4),
`durability_request = 0` (bit 5), and two set reserved bits.

A sender MUST write bits 6–7 as `0`. A word that sets them is what a sender that predates the
amendment may still emit, so a conforming receiver MUST accept the subscribe and MUST ignore
the two bits: it may not reject the frame, and it may not read them as any field. The bits are
carried verbatim, so the subscription reads back from `:subscribers[]` unchanged.

[`subscriber/policy-reserved-bits`](../policy-reserved-bits/description.md) sets every reserved
bit at once; this vector isolates the two that Amendment 7 returned to the range.

```
044028000600070006636c69656e740b40190002000f0064656c69766572795f706f6c69637901000200c000
```
