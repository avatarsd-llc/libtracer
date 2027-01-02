#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Verify every registry entry of an npm lockfile against the registry itself (#3687).

`npm ci` checks a downloaded tarball against the lockfile's `integrity`, but it trusts the
lockfile: a change that rewrites an entry's `resolved` and `integrity` together installs
whatever they name, and regenerating the lockfile keeps the rewritten values. This gate trusts
nothing in the lockfile. For each entry that names a tarball it checks:

1. `resolved` is the registry's canonical tarball URL for that entry's own name and version:
   `https://registry.npmjs.org/<name>/-/<basename>-<version>.tgz`, where the name is the one the
   entry's `node_modules/...` key installs it under. An entry that carries its own `name` (an
   aliased install, which would let the key and the tarball name differ) is refused: this tree
   uses no aliases, and allowing one would let an entry install another package's tarball.
2. `integrity` is a `sha512-` digest.
3. The tarball fetched from that URL hashes to exactly that digest.

Only two kinds of entry are not fetched: an entry whose key has no `node_modules/` segment (the
root `""` and the workspace directories such as `packages/core`), and a `link: true` entry whose
`resolved` is a workspace directory: a key present in the same lockfile that matches one of the
`workspaces` globs of the `package.json` beside the lockfile (never the lockfile's own root
entry, which the same edit could widen), with no `.` or `..` segment, and whose entry's `name` is
the package name the link installs. Every
other entry without a `resolved`, and every other link, is refused, since npm would install it
unchecked. Any failure is printed with its key and the script exits 1. The ts-lockfile workflow runs it on every pull request that touches a
workspace manifest or the lockfile.

Usage:  python3 tools/check_lockfile_integrity.py [typescript/package-lock.json]
Unit tests in `tools/tests/test_check_lockfile_integrity.py`. Standard library only.
"""
from __future__ import annotations

import base64
import fnmatch
import hashlib
import json
import pathlib
import sys
import urllib.request
from concurrent.futures import ThreadPoolExecutor

REGISTRY = "https://registry.npmjs.org/"
DEFAULT_LOCKFILE = pathlib.Path(__file__).resolve().parent.parent / "typescript" / "package-lock.json"
FETCH_TIMEOUT_S = 60
FETCH_LIMIT_BYTES = 64 << 20


def fetch(url: str) -> bytes:
    """GET @p url, refusing a redirect off the registry and a body over FETCH_LIMIT_BYTES."""
    req = urllib.request.Request(url, headers={"User-Agent": "libtracer-lockfile-check"})
    with urllib.request.urlopen(req, timeout=FETCH_TIMEOUT_S) as resp:
        if not resp.geturl().startswith(REGISTRY):
            raise OSError(f"redirected off the registry to {resp.geturl()}")
        body = resp.read(FETCH_LIMIT_BYTES + 1)
    if len(body) > FETCH_LIMIT_BYTES:
        raise OSError(f"tarball over {FETCH_LIMIT_BYTES} bytes")
    return body


def package_name(key: str) -> str:
    """The registry name an entry's key installs: its last `node_modules/` segment."""
    return key.rsplit("node_modules/", 1)[-1]


def expected_url(name: str, version: str) -> str:
    """The registry's canonical tarball URL for @p name at @p version."""
    basename = name.rsplit("/", 1)[-1]
    return f"{REGISTRY}{name}/-/{basename}-{version}.tgz"


def sha512_sri(data: bytes) -> str:
    """The SRI spelling of @p data's SHA-512."""
    return "sha512-" + base64.b64encode(hashlib.sha512(data).digest()).decode("ascii")


def is_workspace_key(key: str) -> bool:
    """A key that names the root or a workspace directory, not an installed package."""
    return "node_modules/" not in key and not key.startswith("node_modules")


def matches_workspaces(path: str, globs: list) -> bool:
    """Whether @p path matches one of the `workspaces` globs, segment by segment (`*` never spans `/`).

    A path or glob with an empty, `.` or `..` segment never matches: either could name a directory
    outside the workspaces while still looking like one.
    """
    bad = ("", ".", "..")
    parts = path.split("/")
    if any(p in bad for p in parts):
        return False
    for glob in globs:
        gparts = str(glob).rstrip("/").split("/")
        if any(g in bad for g in gparts):
            continue
        if len(gparts) == len(parts) and all(fnmatch.fnmatchcase(p, g) for p, g in zip(parts, gparts)):
            return True
    return False


def check_entry(key: str, entry: dict, fetcher=fetch, packages: dict | None = None, globs: list | None = None) -> list[str]:
    """Every problem with one lockfile entry; empty when it verifies.

    @p packages is the whole `packages` map; @p globs the manifest's `workspaces`.
    """
    packages = packages or {}
    globs = globs or []
    if is_workspace_key(key):
        return []
    resolved = entry.get("resolved")
    if entry.get("link"):
        target = packages.get(resolved) if isinstance(resolved, str) else None
        if not (isinstance(resolved, str) and is_workspace_key(resolved) and target is not None and matches_workspaces(resolved, globs)):
            return [f"{key}: a link to {resolved!r}, which is not a workspace directory in this lockfile; refused"]
        if target.get("name") != package_name(key):
            return [f"{key}: links {resolved!r}, whose name is {target.get('name')!r}, not {package_name(key)!r}; refused"]
        return []
    if not resolved:
        return [f"{key}: no resolved tarball, so npm would install it unchecked; refused"]
    problems = []
    if "name" in entry:
        problems.append(f"{key}: carries its own name {entry['name']!r} (an aliased install); refused")
    name, version = package_name(key), entry.get("version", "")
    want = expected_url(name, version)
    if resolved != want:
        problems.append(f"{key}: resolved {resolved!r} is not the registry tarball {want!r}")
    integrity = entry.get("integrity", "")
    if not integrity.startswith("sha512-"):
        problems.append(f"{key}: integrity {integrity!r} is not a sha512 digest")
    if problems:
        return problems
    try:
        got = sha512_sri(fetcher(resolved))
    except OSError as err:
        return [f"{key}: fetching {resolved} failed: {err}"]
    if got != integrity:
        problems.append(f"{key}: the registry tarball hashes to {got}, the lockfile says {integrity}")
    return problems


def check(lock: dict, fetcher=fetch, workers: int = 8, globs: list | None = None) -> list[str]:
    """Every problem in a parsed lockfile, in key order. @p globs are the manifest's `workspaces`."""
    packages = lock.get("packages", {})
    entries = sorted(packages.items())
    with ThreadPoolExecutor(max_workers=workers) as pool:
        results = list(pool.map(lambda kv: check_entry(kv[0], kv[1], fetcher, packages, globs), entries))
    return [p for r in results for p in r]


def main(argv: list[str]) -> int:
    path = pathlib.Path(argv[0]) if argv else DEFAULT_LOCKFILE
    lock = json.loads(path.read_text(encoding="utf-8"))
    manifest = json.loads((path.parent / "package.json").read_text(encoding="utf-8"))
    problems = check(lock, globs=manifest.get("workspaces", []))
    checked = sum(1 for _k, e in lock.get("packages", {}).items() if e.get("resolved") and not e.get("link"))
    for p in problems:
        print(f"error: {p}")
    if problems:
        print(f"{len(problems)} problem(s) in {path}")
        return 1
    print(f"ok: {checked} registry entries in {path} match the registry tarballs")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
