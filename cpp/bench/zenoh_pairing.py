#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief The Zenoh pairing tripwire on the bench-local store (#3424).

Every run that banks a libtracer point on bench-local also runs the Zenoh control series,
best effort: a failed Zenoh fetch, build or run banks the libtracer point with a warning,
and the comparison page's default pick prefers a pass with both engines. Best effort must
not thin the comparison out silently, so this reads the banked history itself and trips when the newest
THREE banked runs carry no Zenoh point.

No new state. The streak is counted off the store: the entries of the latency suite, newest
first, until one carries a `zenoh ...` row. This run's own banked rows (the emitter's output
file, which is exactly what the run pushed) stand in for its store entry, because the store
read back over the network can race the push and be one entry stale.

On a trip the run goes red and ONE tracking issue, titled exactly @ref TITLE, is opened, or
commented on when it is already open; the title is the dedupe key, as in the ratchet's
tracking issues. A run whose own point is paired closes that issue.

    zenoh_pairing.py --data DATA.js --banked benchmark_output.json --sha SHA [--file-issue]

`--file-issue` needs GH_TOKEN and GITHUB_REPOSITORY (GITHUB_SERVER_URL, GITHUB_RUN_ID for the
link). Exits 1 when the streak reached @ref LIMIT, else 0.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import store_load  # noqa: E402

TITLE = "perf-local: banked runs without a Zenoh comparison point"
LIMIT = 3
SUITE = "latency"


def paired(benches: list[dict]) -> bool:
    """@brief Does one banked run carry a Zenoh point (any row of the `zenoh` system)?"""
    return any(str(b.get("name", "")).startswith("zenoh ") for b in benches)


def streak(entries: list[dict], banked: list[dict], sha: str) -> int:
    """@brief Consecutive banked runs without a Zenoh point, newest first.

    @p entries is the store's latency suite in banking order; @p banked is this run's own
    rows, which replace any store entry for @p sha (the push may or may not be visible yet).
    """
    runs = [e["benches"] for e in entries if e.get("commit", {}).get("id") != sha]
    runs.append(banked)
    n = 0
    for benches in reversed(runs):
        if paired(benches):
            break
        n += 1
    return n


def latency_suite(doc: dict) -> list[dict]:
    """@brief The bench-local latency suite's entries (the suite every banked run writes)."""
    for name, entries in doc.get("entries", {}).items():
        if SUITE in name:
            return entries
    return []


def gh(*args: str) -> str:
    return subprocess.run(["gh", *args], check=True, capture_output=True, text=True).stdout


def file_issue(n: int, sha: str) -> None:
    """@brief Comment on the open tracking issue (exact title), or open it."""
    repo = os.environ["GITHUB_REPOSITORY"]
    run = (f"{os.environ.get('GITHUB_SERVER_URL', 'https://github.com')}/{repo}/actions/runs/"
           f"{os.environ.get('GITHUB_RUN_ID', '?')}")
    text = (f"Run: {run}\nCommit: `{sha}`\n\nThe newest {n} banked bench-local runs carry no "
            f"Zenoh point. The comparison page's history has no Zenoh line at those passes, so it "
            f"thins out until the Zenoh control series banks again; the run log's "
            f"Zenoh steps say why it did not.\n")
    found = json.loads(gh("issue", "list", "--repo", repo, "--state", "open", "--limit", "100",
                          "--search", f'"{TITLE}" in:title', "--json", "number,title"))
    same = sorted(i["number"] for i in found if i["title"] == TITLE)
    if same:
        gh("issue", "comment", str(same[0]), "--repo", repo, "--body", text)
        print(f"zenoh pairing: commented on #{same[0]}")
    else:
        url = gh("issue", "create", "--repo", repo, "--title", TITLE, "--body", text)
        print(f"zenoh pairing: opened {url.strip()}")


def close_issue(sha: str) -> None:
    """@brief Close the open tracking issue, if any: this run banked a paired point."""
    repo = os.environ["GITHUB_REPOSITORY"]
    found = json.loads(gh("issue", "list", "--repo", repo, "--state", "open", "--limit", "100",
                          "--search", f'"{TITLE}" in:title', "--json", "number,title"))
    for n in sorted(i["number"] for i in found if i["title"] == TITLE):
        gh("issue", "close", str(n), "--repo", repo, "--comment",
           f"Commit `{sha}` banked a Zenoh point with its libtracer point again.")
        print(f"zenoh pairing: closed #{n}")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--data", required=True, help="the mirrored bench-local data.js")
    ap.add_argument("--banked", required=True, help="this run's emitted latency rows (JSON)")
    ap.add_argument("--sha", required=True, help="the commit this run banked a point for")
    ap.add_argument("--file-issue", action="store_true", help="open/comment/close the issue")
    a = ap.parse_args(argv)
    banked = json.loads(pathlib.Path(a.banked).read_text())
    n = streak(latency_suite(store_load.load_path(a.data)), banked, a.sha)
    if n < LIMIT:
        print(f"zenoh pairing: {n} consecutive banked run(s) without a Zenoh point "
              f"(trips at {LIMIT})")
        if n == 0 and a.file_issue:
            close_issue(a.sha)
        return 0
    print(f"::error::the newest {n} banked bench-local runs carry no Zenoh point; "
          f"the comparison's history is thinning out")
    if a.file_issue:
        file_issue(n, a.sha)
    return 1


if __name__ == "__main__":
    sys.exit(main())
