#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""The followers of the ws_fan_bench example (#3353): N WebSocket clients that dial the board,
subscribe to its `/strip`, and print what they received per payload size.

The board is the server, so run this on a host on the board's own subnet and point it at the
address the board prints (`ws_fan_bench: Wi-Fi joined, ip A.B.C.D, followers dial ws://...`).
Each follower sends one subscribe, a FWD WRITE of SUBSCRIBER{target=/x} into
`/strip:subscribers[]`, the layout of conformance vector `subscriber/append-idempotent`. The
board's server is flat, so the followers' subscribes name one return route and install one
edge, and every write reaches every follower.

The board sweeps 64 B, 1 KiB, 4 KiB and 16 KiB values, 10 s each. Every frame a follower
receives is put in the bucket of the largest swept size it can hold. At the end (after
--seconds, or Ctrl-C) one row per size: frames received per follower, frames per second over
the time that size was arriving, and the gap between consecutive frames (p50 and p99, ms).
The board and the host share no clock, so this is the receive cadence, not a one-way latency.

Needs `pip install websockets` (13 or later).

Usage:
    python3 tools/ws_fan_followers.py ws://192.0.2.10:47380/ --followers 4 --seconds 120
"""

from __future__ import annotations

import argparse
import asyncio
import statistics
import time

SIZES = (64, 1024, 4096, 16384)
"""@brief The payload sizes the board sweeps (ws_fan_bench `kSizes`)."""


def tlv(type_: int, opt: int, body: bytes) -> bytes:
    """@brief One TLV with a u16 length: type, opt, length (little-endian), body."""
    assert len(body) <= 0xFFFF
    return bytes([type_, opt]) + len(body).to_bytes(2, "little") + body


def path(*segs: str) -> bytes:
    """@brief A PATH TLV (0x06): `[u8 len][UTF-8]` per segment."""
    return tlv(0x06, 0, b"".join(bytes([len(s)]) + s.encode() for s in segs))


def subscribe_frame(dst: tuple[str, ...], reply_to: tuple[str, ...]) -> bytes:
    """@brief FWD{op=WRITE, dst, FIELD :subscribers[], src=reply_to, SUBSCRIBER{}}: subscribe me."""
    op = tlv(0x01, 0, b"\x01")
    field = tlv(0x10, 0x40, tlv(0x02, 0, b"subscribers") + tlv(0x01, 0, b"\x01"))
    sub = tlv(0x04, 0x40, b"")
    return tlv(0x0F, 0x40, op + path(*dst) + field + path(*reply_to) + sub)


def bucket(n: int) -> int:
    """@brief The largest swept size a frame of @p n bytes can hold, or 0."""
    fits = [s for s in SIZES if n >= s]
    return fits[-1] if fits else 0


async def follower(url: str, frame: bytes, arrivals: dict[int, list[float]], stop: asyncio.Event) -> None:
    """@brief Dial, subscribe, and record each frame's arrival time in its size's bucket."""
    try:  # imported here, guarded, so --self-test and the tools tests need no install
        import websockets
    except ImportError as err:
        raise SystemExit("ws_fan_followers: needs `pip install websockets` (13 or later)") from err

    async with websockets.connect(url, max_size=None, compression=None) as ws:
        await ws.send(frame)
        while not stop.is_set():
            try:
                msg = await asyncio.wait_for(ws.recv(), timeout=0.5)
            except asyncio.TimeoutError:
                continue
            if isinstance(msg, bytes):
                arrivals.setdefault(bucket(len(msg)), []).append(time.monotonic())


def report(per_follower: list[dict[int, list[float]]]) -> None:
    """@brief One row per size: frames per follower, frames/s, and the gap p50/p99 in ms."""
    print("size,followers,frames_per_follower,frames/s,gap_p50_ms,gap_p99_ms")
    for size in SIZES:
        counts, rates, gaps = [], [], []
        for arr in per_follower:
            t = arr.get(size, [])
            counts.append(len(t))
            if len(t) > 1:
                rates.append((len(t) - 1) / (t[-1] - t[0]))
                gaps.extend(b - a for a, b in zip(t, t[1:]))
        if not any(counts):
            print(f"{size},{len(per_follower)},0,0,,")
            continue
        gaps.sort()
        p50 = statistics.median(gaps) * 1e3 if gaps else 0.0
        p99 = gaps[min(len(gaps) - 1, int(len(gaps) * 0.99))] * 1e3 if gaps else 0.0
        rate = statistics.mean(rates) if rates else 0.0
        print(f"{size},{len(per_follower)},{'/'.join(map(str, counts))},{rate:.0f},{p50:.2f},{p99:.2f}")


async def run(url: str, n: int, seconds: float) -> None:
    """@brief N followers for @p seconds (0: until Ctrl-C), then the report."""
    frame = subscribe_frame(("strip",), ("x",))
    per = [dict() for _ in range(n)]
    stop = asyncio.Event()
    tasks = [asyncio.create_task(follower(url, frame, per[i], stop)) for i in range(n)]
    try:
        if seconds > 0:
            await asyncio.sleep(seconds)
        else:
            await asyncio.Event().wait()
    except asyncio.CancelledError:
        pass
    finally:
        stop.set()
        await asyncio.gather(*tasks, return_exceptions=True)
        report(per)


def self_test() -> None:
    """@brief The encoder reproduces a routed append of conformance vector subscriber/no-target."""
    want = bytes.fromhex(
        "0F403700010001000106000C000673656E736F720474656D70104014000200"
        "0B007375627363726962657273010001000106000200017804400000")
    got = subscribe_frame(("sensor", "temp"), ("x",))
    assert got == want, got.hex()
    assert bucket(1030) == 1024 and bucket(63) == 0 and bucket(16500) == 16384
    print("ws_fan_followers: self-test ok")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("url", nargs="?", help="ws://<board-ip>:47380/")
    ap.add_argument("--followers", type=int, default=4)
    ap.add_argument("--seconds", type=float, default=120.0, help="0 runs until Ctrl-C")
    ap.add_argument("--self-test", action="store_true", help="check the subscribe encoding and exit")
    a = ap.parse_args()
    if a.self_test:
        self_test()
        return
    if not a.url:
        ap.error("url is required")
    try:
        asyncio.run(run(a.url, a.followers, a.seconds))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
