# Size a node's pool from its own blocks (L0 substrate)

A platform allocator charges every block a header: ESP-IDF's TLSF adds 4 bytes. A node with many
small vertices pays that on each one. [`pool_source_t`](mem-pool-source.md) has no headers, so the
same node fits in less memory if you give it a slab sized for the blocks it really draws. This
recipe measures those blocks and derives the slab.

## The recipe

1. **Measure.** Run the node on a source that counts, per `(bytes, align)` shape, how many blocks
   were alive at once.
2. **Add up.** The slab is the sum, over the shapes, of peak count times block size. The class
   table has one slot per shape.
3. **Inject.** Build the graph on a `pool_source_t` over that slab and run the same load.
   `refused()` and `overflowed()` must both read 0.

Measure on the target you ship: block sizes depend on the pointer width and on the build's
configuration. Drive the load you size for, because a shape the measuring run never drew has no
room in the slab.

## Which blocks a node draws

The rv32 sizes are computed from the type layout for that target. They have not been measured on
a board; [#3532](https://github.com/avatarsd-llc/libtracer/issues/3532) (RAM per vertex) tracks
the measurement.

| Class | rv32, computed | x86-64 | How many to count |
| --- | ---: | ---: | --- |
| vertex | 40 B | 64 B | one per registered address, and one per parent above it |
| value copied into one block | 44 B + the TLV's bytes | 80 B + the TLV's bytes | one per value size and vertex, plus one spare per concurrent writer |
| extension block | 28 B | 48 B | one per vertex with handlers, an ACL, a ring, app fields or a policy |
| handler block | 28 B | 56 B | one per vertex with handlers, plus those retired and not yet collected |
| name block chunk | 128 B | 128 B | as measured: the names of many vertices share a chunk |
| lists that grow | varies | varies | as measured: a parent's child list and the index draw a larger block before they return the old one |

## What to notice

- **A write needs a spare.** The new value's block is drawn before the old one goes back. With 20
  vertices written one at a time, the census shows 21 value blocks.
- **A value can be more than one block.** The example publishes bytes it copied into a segment,
  so each value is a segment block and a value block. A value the graph copies is one block.
- **Growth leaves blocks behind.** A list that doubled leaves its smaller blocks on their free
  lists, and no other shape can use them. The measured peak already includes them.
- **The slab has a little slack.** The example rounds each size up to the largest alignment it
  saw, so the order in which blocks are carved cannot make the slab too small.
- **Pick the pool's lock.** `pool_source_t<>` has none. If two tasks reach the graph, give the
  pool a `Sync` policy ([backends](../modules/backends.md)).
- **The MCU default needs none of this to lose the headers.** The static arena behind an MCU
  build's default root keeps no header either. It rounds each request up to a size class; an
  exact pool does not. The recipe pays most on a build whose root is the platform heap.

## Source

```{literalinclude} /cpp/core/examples/mem_exact_pool.cpp
:language: cpp
:linenos:
```

See also: [a long-lived seam has to recycle](mem-pool-source.md) ·
[classes do not share](mem-size-classes.md) ·
[backpressure and sizing](../reference/22-backpressure-and-sizing.md) ·
[sizing the ESP-IDF arena](esp-idf-arena-sizing.md).
