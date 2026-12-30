#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# Two-process NETWORK transport comparison: libtracer vs Zenoh over the real loopback
# kernel path, for each transport (UDP / TCP / WebSocket). For every (engine, protocol)
# it launches a separate subscriber and publisher process — the SAME two-process topology
# for both engines, so the comparison is fair — and the subscriber emits the mode-tagged
# `net-<proto>` RESULT line to stdout. Vendor Zenoh first with ./fetch_zenoh.sh.
#
# Emits RESULT lines on stdout, each followed by its RESULT_TAIL companion (p999, worst
# sample, sample count, adequacy flag) — append to the compare sweep or pipe to
# render_compare.py. Diagnostics go to stderr, the publisher's per-size LINK lines among
# them (#2899). Never aborts on one failing transport: every pair runs, and the script exits
# nonzero at the end when any publisher failed (its link went down, or never came up).
set -uo pipefail
cd "$(dirname "$0")"

# Paced latency probes per payload size. The bench's own default is 4000, which is BELOW
# bench::kTailSampleFloor: at n=4000 only three samples sit above the p999, so the figure
# is one of the top few draws rather than an estimate of a tail, the emitter reports
# tail_ok=0, and render_compare.py withholds the p999 chart. This is the run that
# PUBLISHES those numbers, so it is the run that has to pay for them.
#
# The price is small and linear: at the 150 us pacing interval each extra 1000 probes is
# 0.15 s per payload size, so 4000 -> 10000 costs +0.9 s per size: +9.9 s per UDP publisher
# (11 sizes) and +10.8 s per TCP one (12: the 64 KiB row, #1907), about +41 s across the
# four (engine x protocol) pairs this script drives. Each size also costs its throughput
# blast and a 600 ms drain; with 11-12 sizes (#3424) a publisher runs about a minute.
# The `timeout`s below are raised to match with the same headroom they had before.
# Override for a deeper tail — 100000 puts 99 samples above the p999 — but raise the
# timeouts alongside it or the publisher is killed mid-sweep and the last size reports
# nothing at all.
: "${LIBTRACER_BENCH_LAT_MSGS:=10000}"
export LIBTRACER_BENCH_LAT_MSGS

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1 || true
cmake --build build --target bench_transports -j >/dev/null 2>&1 || true
cmake --build build --target bench_zenoh_net -j >/dev/null 2>&1 || true

# run_pair <binary> <proto> <port>: sub (backgrounded, RESULT -> our stdout) then pub, whose
# stderr (its LINK lines) goes to ours. Fails when the publisher failed (#2899): a run whose
# link went down measured nothing after it, and must not read as a short success.
failed=0
run_pair() {
    local bin="$1" proto="$2" port="$3" rc
    [ -x "$bin" ] || return 0
    timeout 300 "$bin" sub "$proto" "$port" &
    local sub=$!
    sleep 0.7
    timeout 270 "$bin" pub "$proto" "$port" >/dev/null
    rc=$?
    wait "$sub" 2>/dev/null || true
    if [ "$rc" -ne 0 ]; then
        echo "run_net.sh: $bin pub $proto exited $rc (link down, never up, or timed out)" >&2
        failed=1
    fi
    return "$rc"
}

lport=48400
zport=48500
# UDP + TCP only: both stable and reproducible over the loopback path. WebSocket is
# built and works for throughput, but libtracer's WS transport shows large single-run
# latency spikes (order-of-magnitude p50 swings) that make a published latency chart
# misleading — held until that jitter is understood. QUIC needs the -DLIBTRACER_WITH_QUIC
# module (msquic + TLS), gated like the dedicated quic CI job.
for proto in udp tcp; do
    echo "[libtracer] net-$proto (sub/pub :$lport)" >&2
    run_pair ./build/bench_transports "$proto" "$lport"
    if [ -x ./build/bench_zenoh_net ]; then
        echo "[zenoh] net-$proto (sub/pub :$zport)" >&2
        run_pair ./build/bench_zenoh_net "$proto" "$zport"
    else
        echo "(zenoh not vendored — run ./fetch_zenoh.sh for the comparison)" >&2
    fi
    lport=$((lport + 10))
    zport=$((zport + 10))
done
exit "$failed"
