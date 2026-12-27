#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Turn a red scheduled run into an Urgent `nightly-red` issue (ruling 417).

core-ci, esp-idf and quic end with a `nightly-red` job that runs only when the nightly
schedule failed, and calls this script. Since landings run a smaller set, the nightly is
where the moved legs (TSan and ASan WIDE, membarrier, the build-test variants, the extra
ESP chips, quic) find a regression, so a red nightly must reach a person by the morning:

  * the range is the head of the previous successful scheduled run of the same workflow
    up to this run's head, with the PRs merged in it (from the merge commits);
  * the failing jobs of this run, each with its URL. A job that was also red in the
    previous scheduled run is called out as "red again", with a request to escalate;
  * an issue `nightly red: <workflow>` labelled `nightly-red` and `ready-for-agent`, on
    the lowest open `v*` milestone that has open issues (a released milestone left open
    is empty), with Priority Urgent. When one is already open for
    the same workflow, the report is a comment on it instead.

REST only, stdlib only. `--dry-run` reads the API and prints what it would write, and
writes nothing.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import urllib.error
import urllib.request

API = os.environ.get("GITHUB_API_URL", "https://api.github.com")
LABEL = "nightly-red"
PRIORITY_FIELD = 20337321
RED = {"failure", "timed_out"}


def call(method: str, path: str, body: dict | None = None):
    req = urllib.request.Request(
        path if path.startswith("http") else f"{API}{path}",
        method=method,
        data=None if body is None else json.dumps(body).encode(),
        headers={
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {os.environ['GH_TOKEN']}",
            "X-GitHub-Api-Version": "2022-11-28",
        },
    )
    with urllib.request.urlopen(req, timeout=30) as r:
        data = r.read()
    return json.loads(data) if data else None


def red_jobs(repo: str, run_id: int) -> list[dict]:
    jobs, page = [], 1
    while True:
        got = call("GET", f"/repos/{repo}/actions/runs/{run_id}/jobs?filter=latest&per_page=100&page={page}")
        jobs += got["jobs"]
        if len(got["jobs"]) < 100:
            return [j for j in jobs if j["conclusion"] in RED]
        page += 1


def merged_prs(repo: str, base: str, head: str) -> list[str]:
    commits = call("GET", f"/repos/{repo}/compare/{base}...{head}")["commits"]
    out = []
    for c in commits:
        first, *rest = c["commit"]["message"].splitlines()
        m = re.match(r"Merge pull request (#\d+) from ", first)
        if m:
            title = next((line.strip() for line in rest if line.strip()), "no title")
            out.append(f"{m.group(1)} ({title})")
    return out


def version(title: str) -> tuple[int, ...]:
    return tuple(int(x) for x in re.findall(r"\d+", title))


def report(repo: str, run_id: int, verdicts: set[str]) -> tuple[str, str]:
    run = call("GET", f"/repos/{repo}/actions/runs/{run_id}")
    name, wf, head = run["name"], run["workflow_id"], run["head_sha"]
    runs = call("GET", f"/repos/{repo}/actions/workflows/{wf}/runs?event=schedule&per_page=20")["workflow_runs"]
    earlier = [r for r in runs if r["id"] != run_id and r["created_at"] < run["created_at"] and r["status"] == "completed"]
    green = next((r for r in earlier if r["conclusion"] == "success"), None)
    prev = earlier[0] if earlier else None
    prev_red = {j["name"] for j in red_jobs(repo, prev["id"])} if prev and prev["conclusion"] == "failure" else set()

    jobs = red_jobs(repo, run_id)
    lines = [f"The scheduled `{name}` run {run['html_url']} failed on `{head[:12]}`.", ""]
    # A verdict job (core-ci's `build-test`) is red whenever any job is, so it never counts.
    again = [j["name"] for j in jobs if j["name"] in prev_red and j["name"] not in verdicts]
    if again:
        lines += [f"- **red again: {n} (also red in the previous nightly)**, {prev['html_url']}" for n in again]
        lines += ["", "A job red on two nightlies in a row: a maintainer, please escalate.", ""]
    lines += ["Failing jobs:", ""]
    lines += [f"- [{j['name']}]({j['html_url']})" + (" (red again)" if j["name"] in again else "") for j in jobs]
    if not jobs:
        lines.append("- none listed as failed (cancelled or set-up failure); see the run")
    lines.append("")
    if green:
        base = green["head_sha"]
        lines.append(f"Range: `{base[:12]}..{head[:12]}` (since the last green nightly, {green['html_url']}); "
                     f"compare: https://github.com/{repo}/compare/{base}...{head}")
        prs = merged_prs(repo, base, head) if base != head else []
        lines += ["", "PRs merged in the range:", ""] + ([f"- {p}" for p in prs] or ["- none"])
    else:
        lines.append("Range: no successful scheduled run in the last 20; bisect from the oldest.")
    lines += ["", "Opened by the `nightly-red` job (ruling 417). Fix the job, or revert the PR that broke it."]
    return name, "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY"))
    ap.add_argument("--run-id", type=int, default=int(os.environ.get("GITHUB_RUN_ID", "0")))
    ap.add_argument("--verdict", action="append", default=[],
                    help="a job that is red whenever another is; never reported as red again")
    ap.add_argument("--dry-run", action="store_true", help="read only: print the issue, write nothing")
    a = ap.parse_args()
    name, body = report(a.repo, a.run_id, set(a.verdict))
    title = f"nightly red: {name}"
    open_issues = call("GET", f"/repos/{a.repo}/issues?labels={LABEL}&state=open&per_page=100")
    existing = next((i for i in open_issues if i["title"] == title and "pull_request" not in i), None)
    milestones = [m for m in call("GET", f"/repos/{a.repo}/milestones?state=open&per_page=100")
                  if re.match(r"v\d", m["title"]) and m["open_issues"] > 0]
    milestone = min(milestones, key=lambda m: version(m["title"]), default=None)
    if a.dry_run:
        where = f"comment on #{existing['number']}" if existing else (
            f"new issue '{title}', labels {LABEL} + ready-for-agent, milestone "
            f"{milestone['title'] if milestone else 'none'}, Priority Urgent")
        print(f"DRY RUN, would write: {where}\n\n{body}")
        return 0
    if existing:
        n = existing["number"]
        call("POST", f"/repos/{a.repo}/issues/{n}/comments", {"body": body})
        print(f"commented on #{n}")
    else:
        try:
            call("POST", f"/repos/{a.repo}/labels",
                 {"name": LABEL, "color": "b60205", "description": "A scheduled run failed (ruling 417)"})
        except urllib.error.HTTPError as e:
            if e.code != 422:  # 422: the label exists already
                raise
        new = {"title": title, "body": body, "labels": [LABEL, "ready-for-agent"]}
        if milestone:
            new["milestone"] = milestone["number"]
        n = call("POST", f"/repos/{a.repo}/issues", new)["number"]
        print(f"opened #{n}")
    try:
        call("POST", f"/repos/{a.repo}/issues/{n}/issue-field-values",
             {"issue_field_values": [{"field_id": PRIORITY_FIELD, "value": "Urgent"}]})
    except urllib.error.HTTPError as e:
        print(f"::warning::could not set Priority Urgent on #{n}: HTTP {e.code}; set it by hand")
    return 0


if __name__ == "__main__":
    sys.exit(main())
