#!/usr/bin/env python3
"""@file ratchet_issue.py
@brief One tracking issue per row the no-pullback ratchet failed on instructions (#3559).

The ratchet (`perf.yml`, job `ratchet`) stays at the advisory tier, but a row that regressed on
instructions per operation turns its run red and is tracked: this script opens ONE issue per
row, titled exactly `perf ratchet: <row> instructions`, or, when an open issue with that exact
title exists, appends a comment to it with the run and the numbers. The title is the dedupe
key, so three nightly replicas and every later run that sees the same regression add comments
to one issue instead of opening more.

  ratchet_issue.py REGRESSIONS.json   # perf_gate.py --regressions-out; needs GH_TOKEN and
                                      # GITHUB_REPOSITORY, GITHUB_SERVER_URL, GITHUB_RUN_ID, GITHUB_SHA

Exits 1 when the file lists any regressed row (after filing), 0 when it lists none.
"""
from __future__ import annotations

import json
import os
import pathlib
import subprocess
import sys

TITLE = "perf ratchet: {row} instructions"


def title(row: str) -> str:
    """@brief The exact title, and dedupe key, of row @p row's tracking issue."""
    return TITLE.format(row=row)


def numbers(r: dict, run_url: str, sha: str) -> str:
    """@brief The neutral record of one regressed row in one run."""
    ci = f", 95% CI [{r['ci'][0]:.4f}..{r['ci'][1]:.4f}]" if r.get("ci") else ""
    return (f"Run: {run_url}\n"
            f"Commit: `{sha}`\n\n"
            f"| row | instructions/op (HEAD) | instructions/op (baseline) | ratio | threshold |\n"
            f"|---|---:|---:|---:|---:|\n"
            f"| `{r['row']}` | {r['cand']:,.3f} | {r['base']:,.3f} | x{r['ratio']:.4f}{ci} "
            f"| x{r['factor']:.4f} ({r['source']}) |\n")


def plan(regressions: list[dict], open_issues: list[dict], run_url: str,
         sha: str) -> list[tuple]:
    """@brief The actions for this run: ("comment", number, body) on the open issue whose title
    is exactly the row's, else ("create", title, body); one action per distinct row."""
    by_title = {}
    for i in sorted(open_issues, key=lambda i: i["number"]):  # the oldest wins a duplicate
        by_title.setdefault(i["title"], i["number"])
    out, seen = [], set()
    for r in regressions:
        t = title(r["row"])
        if t in seen:
            continue
        seen.add(t)
        text = numbers(r, run_url, sha)
        if t in by_title:
            out.append(("comment", by_title[t], text))
        else:
            out.append(("create", t, (
                f"The no-pullback ratchet (`perf.yml`, job `ratchet`) measured more user-mode "
                f"instructions per operation on `{r['row']}` than on the last benched commit, "
                f"past the row's threshold. Later runs that see the same regression add a "
                f"comment here.\n\n" + text)))
    return out


def gh(*args: str) -> str:
    return subprocess.run(["gh", *args], check=True, capture_output=True, text=True).stdout


def main(argv: list[str]) -> int:
    regs = json.loads(pathlib.Path(argv[1]).read_text()) if len(argv) > 1 else []
    if not regs:
        print("ratchet: no row regressed on instructions")
        return 0
    repo = os.environ["GITHUB_REPOSITORY"]
    run_url = (f"{os.environ.get('GITHUB_SERVER_URL', 'https://github.com')}/{repo}/actions/"
               f"runs/{os.environ.get('GITHUB_RUN_ID', '?')}")
    found = json.loads(gh("issue", "list", "--repo", repo, "--state", "open", "--limit", "500",
                          "--search", '"perf ratchet:" in:title', "--json", "number,title"))
    for act in plan(regs, found, run_url, os.environ.get("GITHUB_SHA", "?")):
        if act[0] == "comment":
            gh("issue", "comment", str(act[1]), "--repo", repo, "--body", act[2])
            print(f"ratchet: commented on #{act[1]} ({title_of(act, found)})")
        else:
            url = gh("issue", "create", "--repo", repo, "--title", act[1], "--body", act[2])
            print(f"ratchet: opened {url.strip()} ({act[1]})")
    print(f"::error::{len(regs)} row(s) regressed on instructions per op against the last "
          f"benched commit; tracked in one issue per row")
    return 1


def title_of(act: tuple, found: list[dict]) -> str:
    return next((i["title"] for i in found if i["number"] == act[1]), "?")


if __name__ == "__main__":
    sys.exit(main(sys.argv))
