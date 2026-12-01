#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Check a libtracer consumption manifest against YOUR application's budgets.

The manifest reports what one libtracer release measurably consumes. The budgets are your
application's own: how much stack its receive task has, how much flash it gives the library.
This script fails your CI when a library upgrade would no longer fit them.

    python3 consumption_budget_check.py consumption-manifest.json budgets.json

budgets.json maps a manifest section to {figure id: your budget, in the figure's unit}:

    {"stack": {"esp_ws_client_link_t::recv_loop, owning delivery": 8192},
     "flash": {"full_node: libtracer component": 200000}}

A budgeted figure the manifest does not carry fails too, so a renamed figure cannot pass
unnoticed. Stdlib only; exit 0 = every budgeted figure fits.
"""
import json
import sys


def main(manifest_path: str, budgets_path: str) -> int:
    with open(manifest_path, encoding="utf-8") as f:
        manifest = json.load(f)
    with open(budgets_path, encoding="utf-8") as f:
        budgets = json.load(f)
    if manifest.get("schema_version") != 1:
        print(f"unsupported manifest schema_version {manifest.get('schema_version')!r}")
        return 1
    failed = 0
    for section, wanted in budgets.items():
        figures = {fig["id"]: fig for fig in manifest.get(section, [])}
        for fig_id, budget in wanted.items():
            fig = figures.get(fig_id)
            if fig is None:
                print(f"MISSING {section}: {fig_id!r} is not in the {manifest['release']} manifest")
                failed += 1
                continue
            fits = fig["value"] <= budget
            failed += not fits
            print(f"{'ok  ' if fits else 'OVER'} {section}: {fig_id}: {fig['value']} "
                  f"{fig['unit']} (budget {budget}, {fig['config']['target']})")
    return 1 if failed else 0


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1], sys.argv[2]))
