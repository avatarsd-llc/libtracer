# The application saves permanent subscriptions itself, through two optional hooks

<!-- status: proposed -->

Status: **PROPOSED (2026-12-30).** Reopens the maintainer ruling of 2026-10-23 on
[#2255](https://github.com/avatarsd-llc/libtracer/issues/2255#issuecomment-6372680986) (app-owned
persistence); the original request is
[#1931](https://github.com/avatarsd-llc/libtracer/issues/1931) (persist flag through a storage
seam). Nothing here is in force, and no code is written, until the maintainer approves this text.
It would amend
[ADR-0076](0076-external-subscription-mutations-are-observable-at-the-admission-door.md) (the
subscription observer). It depends on
[RFC-0021](../spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendment 2
([#3517](https://github.com/avatarsd-llc/libtracer/issues/3517), one meaning for `PATH`; accepted)
and on its Amendment 3 ([#3460](https://github.com/avatarsd-llc/libtracer/issues/3460), permanent
and temporary records; accepted, landing in
[PR #3617](https://github.com/avatarsd-llc/libtracer/pull/3617)).

**Why an ADR and not an RFC.** It changes the C++ host API only. No wire byte, normative clause or
conformance vector changes, and a peer cannot tell whether a node saves its records
([GOVERNANCE.md](../../.github/GOVERNANCE.md), reference-implementation domain).

## Context

RFC-0021 Amendment 3 lets a subscriber record say that it is permanent. Such an entry survives a
dropped connection, but not a restart of the producer: "Permanent is not persistent." An
application that wants it back after a restart has to save it.

The October ruling says the application does that with what exists: read `:subscribers[]`, store
the bytes, write them back at boot. The write half works. The read half has a gap:

- The subscription observer says *that* an entry changed, but its event does not carry the record.
- The observer must not call back into the graph, so the application cannot read the record there.
  It has to queue the event and read the slot later, when the entry may already be gone or
  replaced.
- Without that, it re-reads every vertex on a timer, which is the polling #1931 set out to remove.

## Decision

**libtracer stores nothing.** It tells the application what changed, and it accepts the records
back. The application owns the storage, the format around the record, and the timing.

### Hook 1: a record was written or cleared

This is the existing `subscription_observer` with one new field in its event:

```cpp
struct sub_event_t {
    // ... the fields it has today ...
    /** The SUBSCRIBER TLV the entry holds, or held for REMOVED. Borrowed for the call. */
    std::span<const std::byte> record;
};
```

- `record` is the stored record, the same bytes a `:subscribers[N]` read returns while the entry
  is not suspended. After #3517 that includes a `PATH` the producer filled in.
- It is empty for an in-process callback, which has no record and cannot be saved.
- A replace stays two events, `REMOVED` with the old record and then `ADDED` with the new one. A
  repeated identical append changes nothing and reports nothing.
- The event reports temporary entries too, as today. The application keeps the ones whose
  `permanent` bit is set. A small free function reads the policy word out of a record; it is
  linked only into an application that calls it.

What the application saves per entry is three values from the event: `producer`, `record` and
`subject` (who wrote it).

### Hook 2: give the records back at boot

This is the existing field write, called once per saved record:

```cpp
g.write(producer, subscribers_append, record, /*caller=*/subject);
```

It needs no new library code. What this decision adds is a contract, held by tests:

1. **The same entry comes back:** the same target, options and subject. The slot and generation
   may differ.
2. **Access is checked again,** under the saved subject, exactly as for a live write. A refusal is
   returned for that record, so the application can report it and decide whether to drop it.
3. **Giving a record back twice leaves one entry.**
4. **A permanent record is accepted while its connection is down.** It starts paused and delivers
   the next write once the connection is up. Amendment 3 says this for a connection that drops
   later, and does not spell it out for a record written while the connection is already down.
   **Approving this ADR confirms that reading.**
5. **A given-back entry belongs to no session,** so no connection's departure removes it. Today
   one whose subject equals a connection's name is removed when that connection closes.

Points 1 to 3 hold today. Points 4 and 5 come with #3460 and become acceptance tests for this
work. Amendment 3 rules 1 and 5 already settle point 5.

**Order at boot:** connections, then vertices, then ACLs, then records. The order matters: today a
record whose connection vertex does not exist yet is accepted as a local entry and never delivers,
even after the connection appears. #3517 refuses that for a peer's record. An owner's record is
still accepted, because the owner may name a target that does not exist yet.

## The reasons it was refused, and what answers them

| Reason, and where | Answer |
| --- | --- |
| A saved table inside the graph is a second list of the same edges ([#1623](https://github.com/avatarsd-llc/libtracer/issues/1623), durable subscriptions) | There is no table in the graph. `:subscribers[]` stays the only live list, and the saved copy is the application's. |
| Restoring wanted state is a reconciler, which is tooling ([#58](https://github.com/avatarsd-llc/libtracer/issues/58), network manifest) | Nothing here compares wanted with actual, retries or runs on a schedule. |
| What to keep is the application's behaviour (#2255) | It still is. The library reports; the application chooses. |
| libtracer adds no storage seam and no journal hook (#2255) | No storage seam is added. Hook 1 is close to a journal hook, and **this is the part of the ruling that changes**: the event gains the bytes it already had in hand. |
| libtracer already gives the application everything it needs (#2255) | True for giving records back, so hook 2 adds no code. Not true for saving, for the gap in Context. |
| A policy bit "neither persists nor re-arms anything" ([RFC-0028](../spec/rfcs/0028-lean-value-path.md) §5.4) | Still true. The bit says how long the entry lives in memory. The application may use it to choose what to save. |

Two things are new since October: a record now says whether it is meant to last (#3460), and its
`PATH` always means the same place (#3517). Before that, a saved record could name a path that
only made sense to its writer.

## Cost

Measured on 2026-12-30 with a throwaway patch that is not part of this change: `graph.cpp`,
`graph_fields.cpp` and `fwd_router.cpp` at `fc431910c`, built for rv32imac (ESP32-C6 class) with
`riscv32-esp-elf-g++` 15.3.0, `-Os`, comparing object sizes. The linked-image pins and the symbol
ratchet still have to confirm it in the implementation PR.

| | Application without the hooks | Application with them |
| --- | --- | --- |
| Flash, hook 1 | **+18 B**, all in `graph_t::notify_subscription` | the same, plus its own code |
| Flash, hook 2 | 0 B: no new code | its own loop |
| RAM per graph | 0 B: the observer's 12 B slot already exists | 0 B |
| RAM per entry | 0 B | 0 B |
| Stack | none for the event, which is not built | the event grows from 52 to 60 B |
| Work per subscribe or clear | unchanged: the one check for an installed observer | the callback |
| Work per published value | none | none |

So it is "almost nothing", not zero: 18 B of flash. A build option could remove them, but it would
cost a configuration key and another build to test, so none is proposed.

The behaviour was checked on a host build of the same patch: the event's bytes equalled the
read-back for a peer's, a named caller's and the owner's entry; the records given back twice to a
fresh graph left one identical entry each; a saved subject without the right was refused
`PERMISSION_DENIED` with no entry left; and a given-back entry delivered.

## What the application must handle

- **Do not write flash in the callback.** It runs on the thread that serves the peer's write,
  before the reply. Copy the three values, and save them from the application's own task.
- **A reply does not mean saved.** Power lost between the reply and the save loses that change.
  The observer cannot refuse an entry, so full storage means a live entry that is not saved.
- **Limit what peers can make you write.** A peer with the rights can add and clear permanent
  records repeatedly, and each change would reach flash. Merge changes before saving, skip a save
  that changes nothing, and bound the count.
- **Removing a vertex reports nothing.** `retire` drops the entries on it with no `REMOVED`, as
  today. Only the application or its own handlers call it, so the caller deletes the saved records
  under that path. A record left behind is answered `NOT_FOUND` at boot, unless a new vertex took
  the name.
- **A dropped connection reports nothing.** That is right for saving: it ends only temporary
  entries. The same holds for a stale route once #3460 lands, whose rule is that only a clear, a
  replace, a `one_shot` delivery or the vertex's removal ends a permanent entry. That `one_shot`
  removal has to report `REMOVED` when it is built.
- **Suspending reports nothing.** Only the host can suspend an entry today
  (`graph_t::set_suspended`), so the application knows when it does.
  [RFC-0029](../spec/rfcs/0029-one-path-primitive.md) §7.3 says a saved entry includes that state,
  so the application saves it beside the record. When the wire form of
  [RFC-0035](../spec/rfcs/0035-subscribers-slot-surface-suspend-and-manage.md) is built, that
  change has to report it. A trial of reporting it now cost a further 204 B.
- **A subject that is only a connection's name** may mean another peer after a restart. Save
  records from authenticated subjects, or decide deliberately to keep the others.

## Alternatives rejected

- **The storage seam of #1931 and #2255's first version** (load and store callbacks, a record
  format, restore inside the library). The library would own the format, the timing and the
  failure handling, which the October ruling rejected for good reason.
- **A separate hook for permanent records only.** A second 12 B slot in every graph and a second
  firing site, for a test the application can make on one bit.
- **A restore callback the library calls at boot.** The library does not know when boot is
  finished, and would need a new entry point to be told. A loop over the existing write does the
  same.
- **Leaving it as documentation only** (the October scope). It keeps the queue-and-read-later
  race, or the polling.

## If accepted

- Target v0.27.0, the milestone #2255 already has. v0.26.0 does not wait for it.
- One PR adds the field, the policy reader and the tests for the five points above, with a
  changelog fragment and a pointer in ADR-0076.
- #2255 keeps its guide and its two examples (ESP-IDF NVS and a host file), now written on these
  hooks.
- Connections have the same need, tracked in
  [#2298](https://github.com/avatarsd-llc/libtracer/issues/2298) (connection observer). It is not
  decided here.
