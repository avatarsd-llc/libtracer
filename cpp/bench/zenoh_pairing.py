#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""@brief The Zenoh pairing tripwire on the bench-local store (#3424).

Every run that banks a libtracer point on bench-local also runs the Zenoh control series,
best effort: a failed Zenoh fetch, build or run banks the libtracer point with a warning,
and that pass then has no Zenoh line in the comparison's history. Best effort must not thin
the comparison out silently, so this reads the banked history itself and trips when the
newest THREE eligible banked runs carry no Zenoh point.

No new state. It runs in its own job after the bench job, so it reads the settled store: the
latency suite's entries, newest first, are counted until one carries a `zenoh ...` row. Only
entries banked for a commit that already contains this file are eligible (`--since-path`):
the store's older entries predate per-run pairing (Zenoh ran nightly only), and counting
them would trip on the first failed Zenoh leg after this landed. The test is on the commit's
tree, not its sha, so a rebase before merging does not move the cutoff. A backfill of a
commit older than the tripwire is not eligible either, so it ends the streak.

On a trip the job goes red and ONE tracking issue, titled exactly @ref TITLE, is opened, or
commented on when it is already open; the title is the dedupe key. A paired newest entry
closes that issue; a `gh` error on that path only warns, so it never reds a healthy run.

    zenoh_pairing.py --data DATA.js [--since-path cpp/bench/zenoh_pairing.py] [--file-issue]

`--since-path` needs the entries' commits in the local clone (a blob-less fetch is enough).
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
from typing import Callable

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import store_load  # noqa: E402

TITLE = "perf-local: banked runs without a Zenoh comparison point"
LIMIT = 3
SUITE = "latency"


def paired(benches: list[dict]) -> bool:
    """@brief Does one banked run carry a Zenoh point (any row of the `zenoh` system)?"""
    return any(str(b.get("name", "")).startswith("zenoh ") for b in benches)


def streak(entries: list[dict], eligible: Callable[[str], bool] = lambda sha: True) -> int:
    """@brief Consecutive eligible banked runs without a Zenoh point, newest first.

    @p entries is the store's latency suite in banking order, one entry per banked run (a
    commit banked twice, by a push and by its tag, is two runs). An entry whose commit is
    not @p eligible ends the count: everything older predates per-run pairing.
    """
    n = 0
    for e in reversed(entries):
        if not eligible(e.get("commit", {}).get("id", "")) or paired(e.get("benches", [])):
            break
        n += 1
    return n


def latency_suite(doc: dict) -> list[dict]:
    """@brief The bench-local latency suite's entries (the suite every banked run writes)."""
    for name, entries in doc.get("entries", {}).items():
        if SUITE in name:
            return entries
    return []


def has_path(path: str) -> Callable[[str], bool]:
    """@brief Is @p path in the commit's tree? (Unknown commits are not eligible.)"""
    def check(sha: str) -> bool:
        # rev-parse answers from trees alone; `cat-file -e` would fetch the blob in a
        # blob-less clone and read a failed fetch as "not eligible".
        return bool(sha) and subprocess.run(
            ["git", "rev-parse", "-q", "--verify", f"{sha}:{path}"],
            capture_output=True).returncode == 0
    return check


def gh(*args: str) -> str:
    return subprocess.run(["gh", *args], check=True, capture_output=True, text=True).stdout


def open_issues(repo: str) -> list[int]:
    found = json.loads(gh("issue", "list", "--repo", repo, "--state", "open", "--limit", "100",
                          "--search", f'"{TITLE}" in:title', "--json", "number,title"))
    return sorted(i["number"] for i in found if i["title"] == TITLE)


def file_issue(n: int, sha: str) -> None:
    """@brief Comment on the open tracking issue (exact title), or open it."""
    repo = os.environ["GITHUB_REPOSITORY"]
    run = (f"{os.environ.get('GITHUB_SERVER_URL', 'https://github.com')}/{repo}/actions/runs/"
           f"{os.environ.get('GITHUB_RUN_ID', '?')}")
    text = (f"Run: {run}\nNewest banked commit: `{sha}`\n\nThe newest {n} banked bench-local "
            f"runs carry no Zenoh point, so the comparison's history has no Zenoh line at "
            f"those passes. The bench-local job's Zenoh steps say why it did not bank.\n")
    same = open_issues(repo)
    if same:
        gh("issue", "comment", str(same[0]), "--repo", repo, "--body", text)
        print(f"zenoh pairing: commented on #{same[0]}")
    else:
        url = gh("issue", "create", "--repo", repo, "--title", TITLE, "--body", text)
        print(f"zenoh pairing: opened {url.strip()}")


def close_issue(sha: str) -> None:
    """@brief Close the open tracking issue, if any; a failure here only warns."""
    try:
        repo = os.environ["GITHUB_REPOSITORY"]
        for n in open_issues(repo):
            gh("issue", "close", str(n), "--repo", repo, "--comment",
               f"Commit `{sha}` banked a Zenoh point with its libtracer point again.")
            print(f"zenoh pairing: closed #{n}")
    except (KeyError, OSError, subprocess.CalledProcessError, ValueError) as exc:
        print(f"::warning::zenoh pairing: could not check or close the tracking issue ({exc})")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--data", required=True, help="the mirrored bench-local data.js")
    ap.add_argument("--since-path", help="count only commits whose tree has this path")
    ap.add_argument("--file-issue", action="store_true", help="open/comment/close the issue")
    a = ap.parse_args(argv)
    entries = latency_suite(store_load.load_path(a.data))
    n = streak(entries, has_path(a.since_path) if a.since_path else lambda sha: True)
    newest = entries[-1].get("commit", {}).get("id", "?") if entries else "?"
    if n < LIMIT:
        print(f"zenoh pairing: {n} consecutive banked run(s) without a Zenoh point "
              f"(trips at {LIMIT})")
        if n == 0 and entries and paired(entries[-1].get("benches", [])) and a.file_issue:
            close_issue(newest)
        return 0
    print(f"::error::the newest {n} banked bench-local runs carry no Zenoh point; "
          f"the comparison's history is thinning out")
    if a.file_issue:
        file_issue(n, newest)
    return 1


if __name__ == "__main__":
    sys.exit(main())
