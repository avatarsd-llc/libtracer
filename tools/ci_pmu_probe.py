#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Report whether this runner exposes the CPU's hardware counters to a user process.

The perf workflows run a hosted leg beside the studio-bench leg (perf.yml, perf-local.yml).
A GitHub-hosted runner is an Azure VM, and whether its hypervisor passes the PMU through
is not something the job can assume. This probe opens the two counters the benches read,
user-mode instructions and cycles, with perf_event_open(2), counts a short loop, and says
what it found. It decides nothing: the hosted leg records nanoseconds either way and adds
cycles/instructions only where this says they are available, and its summary says which.

Output (stdout and, when set, $GITHUB_OUTPUT / $GITHUB_STEP_SUMMARY):
    pmu=available | absent
    pmu_detail=<one line: counts read, or the errno each counter failed with>

Linux x86_64 and aarch64 only (the syscall number is per architecture); anything else
reports `absent` with the reason. Stdlib only, like every tools/ check.
"""

from __future__ import annotations

import ctypes
import errno
import os
import platform
import struct
import sys

SYSCALL_PERF_EVENT_OPEN = {"x86_64": 298, "aarch64": 241}
PERF_TYPE_HARDWARE = 0
COUNTERS = {"cycles": 0, "instructions": 1}  # PERF_COUNT_HW_CPU_CYCLES, _INSTRUCTIONS
PERF_ATTR_SIZE = 112  # PERF_ATTR_SIZE_VER5; every field this probe sets is inside it
# perf_event_attr bitfield (offset 40): disabled=bit 0, exclude_kernel=bit 5, exclude_hv=bit 6
FLAGS = (1 << 0) | (1 << 5) | (1 << 6)
IOC_ENABLE, IOC_DISABLE, IOC_RESET = 0x2400, 0x2401, 0x2403


def _attr(config: int) -> bytes:
    """The perf_event_attr for one user-mode hardware counter, zero-padded."""
    head = struct.pack("=IIQQQQ", PERF_TYPE_HARDWARE, PERF_ATTR_SIZE, config, 0, 0, 0)
    return (head + struct.pack("=Q", FLAGS)).ljust(PERF_ATTR_SIZE, b"\0")


def count(name: str) -> tuple[int | None, str]:
    """Open counter @p name on this thread, count a short loop; (count, note)."""
    nr = SYSCALL_PERF_EVENT_OPEN.get(platform.machine())
    if nr is None:
        return None, f"no perf_event_open number for {platform.machine()}"
    libc = ctypes.CDLL(None, use_errno=True)
    buf = ctypes.create_string_buffer(_attr(COUNTERS[name]), PERF_ATTR_SIZE)
    fd = libc.syscall(nr, buf, 0, -1, -1, 0)  # this thread, any CPU, no group, no flags
    if fd < 0:
        e = ctypes.get_errno()
        return None, errno.errorcode.get(e, str(e))
    try:
        libc.ioctl(fd, IOC_RESET, 0)
        libc.ioctl(fd, IOC_ENABLE, 0)
        s = 0
        for i in range(200_000):
            s += i
        libc.ioctl(fd, IOC_DISABLE, 0)
        value = struct.unpack("=Q", os.read(fd, 8))[0]
    finally:
        os.close(fd)
    return value, "ok" if value > 0 else "opened but counted 0"


def main() -> int:
    paranoid = "?"
    try:
        with open("/proc/sys/kernel/perf_event_paranoid") as f:
            paranoid = f.read().strip()
    except OSError:
        pass
    found = {name: count(name) for name in COUNTERS}
    ok = all(v is not None and v > 0 for v, _ in found.values())
    detail = ", ".join(f"{n}: {v if v is not None else 'unavailable'} ({note})"
                       for n, (v, note) in found.items())
    detail += f"; perf_event_paranoid={paranoid}"
    pmu = "available" if ok else "absent"
    print(f"pmu={pmu}")
    print(f"pmu_detail={detail}")
    if out := os.environ.get("GITHUB_OUTPUT"):
        with open(out, "a") as f:
            f.write(f"pmu={pmu}\npmu_detail={detail}\n")
    if summ := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(summ, "a") as f:
            f.write(f"**Hardware counters on this runner: {pmu}.** {detail}\n\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
