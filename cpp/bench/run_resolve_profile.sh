#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# The #3284 profile: one acknowledged field WRITE through the terminus, split by phase in
# instructions retired, under callgrind.
#
#   run_resolve_profile.sh <bench-build-dir> [writes] [out-dir]
#
# Runs `bench_field_write <arm> <bytes> <writes>` under callgrind with collection toggled on
# `measured_writes` alone, so the profile holds exactly <writes> requests (default 1000) and no
# set-up, for every arm the bench names at 64 B, 1 KiB, 4 KiB and 16 KiB, plus an A/A repeat of
# `field` at 64 B (it must match its first run to the instruction, or the split is noise).
# Writes there:
#
#   cg-<arm>-<bytes>.out   the raw profile (callgrind_annotate --inclusive=yes --tree=both)
#   split.txt              per-phase instructions per write, one column per profile
#
# Instruction counts do not move with host load, so this needs no quiet host and no pinning.
# It needs symbols: configure the bench build with -DCMAKE_CXX_FLAGS=-g (-g does not change
# the code an -O3 build emits).
#
# COPIES. Valgrind counts every iteration of a `rep movsb` as one instruction, and glibc's
# memcpy uses one for large copies, so a payload copy shows up as about one instruction per
# byte, where the hardware counter (`bench_field_write` with no arguments) retires it as a
# handful. The rows that grow with the payload therefore count bytes copied, not host cost.
# That still ranks them for a target whose memcpy is a word loop, but it is not a host figure.
#
# The phases are INCLUSIVE costs of named functions, read off the profile's call graph by
# caller and callee, so a function reached from two places is charged where each call is
# made. A row's children are indented under it; what the children do not cover is the
# parent's own work (parsing, the walk, inlined helpers). Helpers the optimiser inlined, such
# as `link_token_seam_t::ask`, have no function of their own: their out-of-line callees are
# the rows (`link_id_of` is what `ask` calls).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="${1:?bench build dir (e.g. cpp/bench/build)}/bench_field_write"
WRITES="${2:-1000}"
OUT="${3:-$HERE/resolve-profile-$(date -u +%Y%m%d)}"

[ -x "$BIN" ] || { echo "missing $BIN — build the bench_field_write target first" >&2; exit 2; }
command -v valgrind >/dev/null || { echo "valgrind not found" >&2; exit 2; }
mkdir -p "$OUT"

PROFILES=()
profile() {  # <arm> <bytes> <tag>
    valgrind --tool=callgrind --collect-atstart=no --toggle-collect='*measured_writes*' \
        --callgrind-out-file="$OUT/cg-$3.out" "$BIN" "$1" "$2" "$WRITES" 2>"$OUT/cg-$3.log"
    PROFILES+=("$OUT/cg-$3.out")
}

for bytes in 64 1024 4096 16384; do
    for arm in field value field-noack field-peer; do
        profile "$arm" "$bytes" "$arm-$bytes"
    done
done
profile field 64 field-64-aa

python3 - "$WRITES" "${PROFILES[@]}" >"$OUT/split.txt" <<'PY'
import collections, re, sys

writes, paths = int(sys.argv[1]), sys.argv[2:]


def load(path):
    """Self cost and caller->callee inclusive cost per function, from a callgrind file."""
    names, selfc = {}, collections.Counter()
    calls = collections.defaultdict(collections.Counter)
    fn = cfn = None
    pending = False
    for raw in open(path):
        line = raw.rstrip("\n")
        if not line:
            continue
        if line[0].isdigit() or line[0] in "+-*":
            parts = line.split()
            cost = int(parts[1]) if len(parts) > 1 else 0
            if pending:
                calls[fn][cfn] += cost
                pending = False
            else:
                selfc[fn] += cost
            continue
        key, _, val = line.partition("=")
        if key in ("fn", "cfn"):
            m = re.match(r"\((\d+)\)(?:\s+(.*))?$", val)
            if m:
                if m.group(2) is not None:
                    names[m.group(1)] = m.group(2)
                val = names.get(m.group(1), val)
            if key == "fn":
                fn = val
            else:
                cfn = val
        elif key == "calls":
            pending = True
    return selfc, calls


def cost(selfc, calls, caller_rx, callee_rx=None):
    """Inclusive cost of the callee(s) matching callee_rx called from caller(s) matching
    caller_rx; with no callee_rx, the inclusive cost of the caller itself."""
    total = 0
    for f in set(selfc) | set(calls):
        if f is None or not re.search(caller_rx, f):
            continue
        if callee_rx is None:
            total += selfc[f] + sum(calls[f].values())
        else:
            total += sum(v for g, v in calls[f].items() if g and re.search(callee_rx, g))
    return total


TERMINUS = r"fwd_router_t::resolve_terminus\("
RESOLVE = r"op_resolver_t::resolve\("
APPLY = r"apply_op<"
DECODE = r"wire::decode_into\("
# (row, caller regex, callee regex or None). Indentation is the nesting.
PHASES = [
    ("total: request in, ack out", r"measured_writes", None),
    ("  router ingress to the terminus", r"measured_writes", None),  # total - terminus
    ("  terminus (resolve_terminus)", TERMINUS, None),
    ("    wire::decode_into (TLV arena)", TERMINUS, DECODE),
    ("      arena node-table growth", r"wire::decode_into\(", r"block_array_t<.*>::(grow|regrow)"),
    ("    op_resolver_t::resolve", TERMINUS, RESOLVE),
    ("      dst lookup (graph_t::find)", RESOLVE, r"graph_t::find\("),
    ("      subject_for (peer subject)", RESOLVE, r"peer_subject"),
    ("      apply_op", RESOLVE, APPLY),
    ("        link token ask x2 (link_id_of)", APPLY, r"link_id_of"),
    ("        share_or_copy_tlv", APPLY, r"share_or_copy_tlv"),
    ("        stored-value release", APPLY, r"value_t::destroy|destroy_dispatch"),
    ("        graph_t::write", APPLY, r"graph_t::write\("),
    ("          field_write", r"graph_t::write\(", r"graph_t::field_write"),
    ("        vertex_slot (ack src PAIR)", APPLY, r"graph_t::vertex_slot"),
    ("        reply assembly", APPLY, r"assemble_reply|or_backpressure"),
    ("    arena release", TERMINUS, r"slab_pool_t<.*>::release|tlv_arena_t::~"),
    ("    reply egress (iov + send)", TERMINUS, r"gather_reply_iov|::send\(|reply_to_asker"),
]

cols = [p.rsplit("/cg-", 1)[1][:-4] for p in paths]
table = {}
for path, col in zip(paths, cols):
    selfc, calls = load(path)
    vals = [cost(selfc, calls, a, b) / writes for _, a, b in PHASES]
    vals[1] = vals[0] - vals[2]
    table[col] = vals

print(f"# inclusive instructions per write, {writes} writes per profile")
width = max(len(c) for c in cols) + 2
for start in range(0, len(cols), 4):
    chunk = cols[start:start + 4]
    print(f"{'phase':<42}" + "".join(f"{c:>{width}}" for c in chunk))
    for i, (row, _, _) in enumerate(PHASES):
        print(f"{row:<42}" + "".join(f"{table[c][i]:>{width}.0f}" for c in chunk))
    print()
aa = [c for c in cols if c.endswith("-aa")]
for c in aa:
    base = c[:-3]
    if base in table:
        print(f"A/A {base}: total {table[base][0]:.0f} vs {table[c][0]:.0f}")
PY
cat "$OUT/split.txt"
echo "raw profiles in $OUT"
