# config — the build's named traits type

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone choosing a build's compile-time knobs and policies.

```{admonition} In one paragraph
:class: tip
Every compile-time knob a libtracer build has is a member of **one named type**,
`tr::graph::default_config_t` — sizes, padding widths, and the two *policies* the
build selects (which ACL evaluator, which last-known-value slot). An application
picks its configuration by making `tr::graph::config_t` name its own traits type,
once, app-wide; every loose spelling in the library is derived from that alias.
A second reader, `tr::wire::config_reader_t`, is the runtime counterpart: typed
accessors over a `config` SETTINGS TLV that arrived from a peer.
```

## What it does

Two different things are called "configuration" here, and keeping them apart is
the point.

**Build configuration** is `default_config_t`. It is not a set of macros and not
a template parameter: it is a struct whose members are `static constexpr` values
and nested type aliases, bound once by an alias. Being one named entity is what
makes a configuration diffable, passable to a test, and assertable on — a scatter
of independent `#define`s can only be read one at a time. It is bound per build
rather than threaded through the API because threading it through produces
byte-identical machine code while forking the process-global stripe and hazard
tables, which costs exactly the RAM the configuration exists to save.

The knob-by-knob narrative — what each knob costs on which target, and which ones
are optimization rather than correctness — is
[the configuration space](../design/config/00-configuration-space.md). This page
is the API surface.

**Runtime configuration** is `config_reader_t`. A connection's settings arrive as
a SPEC `config` SETTINGS TLV: positional NAME-key / value pairs, string values as
`NAME` children and integers as `VALUE` children. All six transport-side consumers
— the universal keys plus the tcp, ws, can, quic and webtransport factories — walk it through
this one class. Unknown keys are ignored so
a newer peer can send more than a receiver understands, a key whose value child
has the wrong type is ignored, and a repeated key resolves to its last
well-formed occurrence. Each factory still reads only *its own* keys — what is
shared is the walk, not the vocabulary.

The walk is **pair-consuming**: it advances a whole `(key, value)` pair at a
time, so an unknown key is skipped *together with its value*. That is what lets
the tolerance coexist with positional pairing. Scanning every offset instead made
the grammar ambiguous — a pair whose string value textually equalled a known key
(`link_hint = "addr"`) had that value re-read as a key, binding the following
child as `addr` and, under last-wins, destroying a legitimate earlier one. A
child that is not a `NAME` where a key belongs desynchronizes the stream and the
walk stops there rather than guessing a resync.

Which keys those factories actually read — the universal set and each kind's private
one, with the wire value each takes — is [connection config](connection-config.md).
This page is the walk; that page is the vocabulary.

`config_reader_t` is the one home for the pair walk itself, everywhere it is read
tolerantly. It lives in `tr::wire`
([#985](https://github.com/avatarsd-llc/libtracer/issues/985)) — the layer that owns
the grammar — and the transport plane names it there too, so
`graph_t::create_child` (the creation SPEC) and the SUBSCRIBER QoS `SETTINGS` parse at
L4 read through the same type rather than carrying hand-written copies of the rule.
The one deliberate exception is `graph::parse_acl`
([#906](https://github.com/avatarsd-llc/libtracer/issues/906)) — the same mechanics
under the opposite unknown-key ruling, which is to reject: an ACL is a security
document, and the two duplicate-key families
([#995](https://github.com/avatarsd-llc/libtracer/issues/995)) must not share code
that could drift one toward the other.

## Declaring your own build configuration

Inherit, override what differs, and bind the alias in a header your build puts
ahead of `libtracer/config.hpp` on the include path:

```cpp
struct my_node_config_t : tr::graph::default_config_t {
    static constexpr std::size_t kCacheLineBytes = 0;   // single-core: no false sharing
    using guard_t = my_rtos_critical_section_t;         // interrupt-masked, never spins
    using lkv_slot_t = tr::graph::single_writer_slot_t;
};
using config_t = my_node_config_t;
```

Inheriting rather than copying means a knob added later inherits its new default
instead of failing to compile.

## The two policies

A policy is a *type* the configuration selects, not a runtime flag, so the branch
it removes is not on the hot path at all.

**ACL policy** — `acl_policy_t` picks how an access decision is evaluated.
`allow_only_policy_t` is the MCU profile: ALLOW entries only, no ordering
question to answer. `full_acl_policy_t` is the host profile: ordered
first-match-per-bit, DENY included. See [security & ACL](security-acl.md) for
what the entries mean.

**LKV slot policy** — `lkv_slot_t` picks how a vertex publishes and reads its
last-known value. `single_writer_slot_t` is the default: a plain `shared_ptr`
swapped and copied inside `guard_t` (an interrupt-masked critical section
on a chip, the address-striped `mutex_guard_t` on a host), with no registry and a
publish that cannot fail.
`hazard_slot_t` is the lock-free opt-in for a WIDE many-core host with many
readers of one hot vertex: an `atomic<node_t*>` reclaimed
with hazard pointers, which costs a fixed registry sized by `kHazardReaderSlots`,
a heap node per published value, and a publish that can fail under memory
exhaustion. A single core gains almost nothing from it and publishes slower, so
NARROW and MID builds keep `single_writer_slot_t`. Every
policy returns an *owning* handle from `load()` and declares `may_spin`, and a
build whose `kSpinWaitSafe` is `false` refuses a policy that can spin. No policy
wraps `std::atomic<std::shared_ptr>`, because libstdc++ spin-locks it.

**Reclamation policy** — `reclaim_policy_t` picks when a retired subscription's
`{fn, ctx}` pair is freed ([reference/17](../reference/17-reclamation-policy.md)).
`reclaim_qsbr_t` is the default on every target, a single-core RTOS included:
preemption alone reproduces the use-after-free it prevents, and on a unicore build
it costs about 22 instructions per publish and no fence. `reclaim_strict_t` is the
opt-out, and its precondition is a hard rule: NARROW bare metal with no preemption
and no second core, such as a superloop on a single-core Cortex-M. It cannot detect
a violation.

This axis and the LKV slot axis are independent. `hazard_slot_t` (WIDE) and
`reclaim_strict_t` (NARROW bare metal) are parallel opt-ins, and neither one
supersedes the other.

## Pitfalls

- **Bind the alias, do not edit the struct.** Overriding `config_t` is a
  supported target-configuration change; editing `default_config_t` in place puts
  your build on a fork of the library.
- **`kCacheLineBytes = 0` is a legal value.** It means "this target has no second
  core to false-share with", and it is an optimization knob in both directions —
  never a correctness one.
- **A `config_reader_t` borrows.** The reader and every `std::string_view` it
  returns point into the bytes its `tlv_node_t` borrows; both die with those bytes.
- **Ignoring an unknown key is deliberate.** A reader that rejects settings it
  does not recognize breaks forward compatibility with a newer peer. This is the
  *opposite* ruling from `parse_acl`, which rejects an unknown key: an ACL is a
  security document, where silently dropping an attribute widens access. The
  tolerance is safe here only because the skip takes the whole pair.

## API reference

```{doxygenstruct} tr::graph::default_config_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::graph::config_t
:project: libtracer
```

```{doxygenstruct} tr::std_sync_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::mutex_t
:project: libtracer
```

```{doxygentypedef} tr::shared_mutex_t
:project: libtracer
```

```{doxygentypedef} tr::condvar_t
:project: libtracer
```

```{doxygenvariable} tr::graph::kVertexLockStripes
:project: libtracer
```

```{doxygenvariable} tr::graph::kCacheLineBytes
:project: libtracer
```

```{doxygenvariable} tr::graph::kGuardStripes
:project: libtracer
```

```{doxygenvariable} tr::graph::kHazardReaderSlots
:project: libtracer
```

```{doxygenvariable} tr::graph::kInlineFanout
:project: libtracer
```

```{doxygenvariable} tr::graph::kInstrumentCounters
:project: libtracer
```

```{doxygenvariable} tr::graph::kFaultInjection
:project: libtracer
```

```{doxygentypedef} tr::graph::acl_policy_t
:project: libtracer
```

```{doxygentypedef} tr::graph::lkv_slot_t
:project: libtracer
```

```{doxygentypedef} tr::graph::guard_t
:project: libtracer
```

```{doxygentypedef} tr::graph::reclaim_policy_t
:project: libtracer
```

```{doxygenvariable} tr::graph::kDeferredReleaseSlots
:project: libtracer
```

```{doxygenvariable} tr::graph::kQsbrParticipants
:project: libtracer
```

The derived constants that are *not* in `tr::graph`: the memory layer and the transport
plane read their own spellings, so that neither L0 nor `tr::net` has to name an L4 type.

```{doxygenvariable} tr::mem::kSpinWaitSafe
:project: libtracer
```

```{doxygenvariable} tr::mem::kDeviceBackendSlots
:project: libtracer
```

```{doxygenvariable} tr::net::kBusLinks
:project: libtracer
```

```{doxygenvariable} tr::net::kSelfHealLinks
:project: libtracer
```

```{doxygenvariable} tr::net::kAllowInsecureTls
:project: libtracer
```

```{doxygenvariable} tr::net::kSelfHealWorkerStackBytes
:project: libtracer
```

```{doxygenvariable} tr::net::kRxDrainFrames
:project: libtracer
```

```{doxygenvariable} tr::net::kRxDrainBytes
:project: libtracer
```

### The selectable policies

```{doxygenstruct} tr::graph::allow_only_policy_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::full_acl_policy_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::single_writer_slot_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::basic_single_writer_slot_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::basic_mutex_guard_t
:project: libtracer
:members:
```

```{doxygentypedef} tr::mutex_guard_t
:project: libtracer
```

```{doxygenstruct} tr::no_guard_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::reclaim_strict_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::reclaim_qsbr_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::graph::retired_callback_t
:project: libtracer
:members:
```

```{doxygenclass} tr::graph::hazard_slot_t
:project: libtracer
:members:
```

### The runtime settings reader

```{doxygenclass} tr::wire::config_reader_t
:project: libtracer
:members:
```

See: [the configuration space](../design/config/00-configuration-space.md) (what
each knob costs), [security & ACL](security-acl.md),
[graph](graph.md), [fwd-router](fwd-router.md) (which consumes the settings
reader).

## History

:::{dropdown} How the configuration got here
- All six transport-side consumers used to hand-roll the same walk of a connection's config before
  `config_reader_t` became their one home.
- `kSingleWriter`, the one-publisher-per-vertex promise an RTOS build used to state, was removed in
  [#1718](https://github.com/avatarsd-llc/libtracer/issues/1718) (drop `kSingleWriter`): no code
  read it.
- The refcount slot `sp_atomic_slot_t` was removed because libstdc++ spin-locks it (#1618, drop the
  `atomic<shared_ptr>` slot).
:::
