#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Every third-party import under tools/ is declared or optional (#3398).

The tools tests run in a per-job venv made without --system-site-packages, so a module
nobody installed is simply absent. A test is hermetic when every third-party module the
code under tools/ imports is either

  * DECLARED: listed in tools/requirements-ci.txt with a ``# module: a, b`` note naming the
    modules the package provides, so a job that needs it installs it into its venv; or
  * OPTIONAL: imported inside a ``try:`` whose handler catches ImportError,
    ModuleNotFoundError or Exception, so the test skips with its own named reason. Once a
    file probes a module that way, its other imports of that module count as optional.

Anything else fails here, named by file and line. Standard-library modules and the
repository's own modules (tools/, tools/tests/, tools/hil/, tools/wireshark/, cpp/bench/,
docs/_ext/) need neither. It also checks that the lizard pin agrees with check_ccn.py.
"""

from __future__ import annotations

import ast
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
LOCAL_DIRS = ("tools", "tools/tests", "tools/hil", "tools/wireshark", "tools/wireshark/tests",
              "cpp/bench", "docs/_ext")
GUARDS = {"ImportError", "ModuleNotFoundError", "Exception"}


def declared(text: str) -> dict[str, str]:
    """Module name -> requirement line, from the ``# module:`` notes."""
    out = {}
    for line in text.splitlines():
        m = re.match(r"\s*([A-Za-z0-9_.-]+==\S+)\s+#\s*module:\s*([A-Za-z0-9_, ]+)", line)
        if m:
            for mod in m.group(2).split(","):
                if mod.strip():
                    out[mod.strip()] = m.group(1)
    return out


def guarded(handlers: list[ast.ExceptHandler]) -> bool:
    for h in handlers:
        names = h.type.elts if isinstance(h.type, ast.Tuple) else [h.type]
        if any(isinstance(n, ast.Name) and n.id in GUARDS for n in names):
            return True
    return False


def imports(tree: ast.AST):
    """Yield (module, line, optional) for every absolute import in the tree."""
    def visit(node, optional):
        if isinstance(node, ast.Try):
            inner = optional or guarded(node.handlers)
            for n in node.body:
                yield from visit(n, inner)
            for n in node.handlers + node.orelse + node.finalbody:
                yield from visit(n, optional)
            return
        if isinstance(node, ast.Import):
            for a in node.names:
                yield a.name.split(".")[0], node.lineno, optional
        elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module:
            yield node.module.split(".")[0], node.lineno, optional
        for child in ast.iter_child_nodes(node):
            yield from visit(child, optional)

    yield from visit(tree, False)


def problems(files: list[Path], local: set[str], decl: dict[str, str]) -> list[str]:
    std = set(sys.stdlib_module_names) | {"__future__"}
    out = []
    for f in files:
        found = list(imports(ast.parse(f.read_text(encoding="utf-8"))))
        # A module the file probes with a guarded import is optional throughout the file:
        # its other imports run only after the probe succeeded (wireshark's lupa backend).
        probed = {mod for mod, _, optional in found if optional}
        for mod, line, optional in found:
            if mod in std or mod in local or mod in decl or optional or mod in probed:
                continue
            out.append(f"{f.relative_to(REPO) if f.is_relative_to(REPO) else f}:{line}: imports "
                       f"third-party `{mod}` without declaring it in tools/requirements-ci.txt "
                       f"or guarding it so the test skips")
    return out


def main() -> int:
    req = (REPO / "tools" / "requirements-ci.txt").read_text(encoding="utf-8")
    decl = declared(req)
    local = {p.stem for d in LOCAL_DIRS for p in (REPO / d).glob("*.py")}
    bad = problems(sorted((REPO / "tools").rglob("*.py")), local, decl)
    pin = re.search(r'^LIZARD_VERSION = "([^"]+)"', (REPO / "tools" / "check_ccn.py").read_text(), re.M)
    if pin and decl.get("lizard") != f"lizard=={pin.group(1)}":
        bad.append(f"tools/requirements-ci.txt pins {decl.get('lizard')} but check_ccn.py needs "
                   f"lizard=={pin.group(1)}")
    for b in bad:
        print(f"::error::{b}")
    if not bad:
        print(f"ok: every third-party import under tools/ is declared ({len(decl)} modules) or optional")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
