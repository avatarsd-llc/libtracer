#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
#
# tools/precheck.sh [base]: run every lint gate CI runs that needs no build, against the
# diff from <base> (default: the merge base with origin/main), and name each one that fails.
# Run it before you push, and again after a rebase: a gate that landed on main since the
# branch was approved fails here in seconds instead of in a landing batch an hour later.
#
# Lint only: no cmake, no compiler, no tests. What needs a build or cmake stays CI's: ctest,
# the esp size and stack pins, the symbol ratchet, check_builtin_transports and gen_ci_paths.
# A gate whose tool is missing here (lizard for the CCN ratchet, clang-format-18) is reported
# as SKIPPED, never as passed. Install the CI versions with
# `pip install -r tools/requirements-ci.txt` in a venv of your own.
set -u
cd "$(git rev-parse --show-toplevel)" || exit 2
base=${1:-$(git merge-base HEAD origin/main)} || exit 2
failed=() skipped=()

gate() {  # gate <name> <command...>
    local name=$1; shift
    if out=$("$@" 2>&1); then
        echo "ok      $name"
    else
        echo "FAILED  $name"; echo "$out" | tail -n 20 | sed 's/^/        /'
        failed+=("$name")
    fi
}
skip() { echo "SKIPPED $1 ($2)"; skipped+=("$1"); }

mapfile -t cxx < <(git diff --name-only --diff-filter=d "$base" -- '*.c' '*.h' '*.cpp' '*.hpp' '*.cc' '*.hh')
if command -v clang-format-18 >/dev/null; then
    if [ ${#cxx[@]} -gt 0 ]; then gate clang-format-18 clang-format-18 --dry-run --Werror "${cxx[@]}"
    else echo "ok      clang-format-18 (no C/C++ file changed)"; fi
else skip clang-format-18 "not installed; CI runs 18.1.3"; fi

if python3 -c 'import lizard' 2>/dev/null; then gate check_ccn python3 tools/check_ccn.py --base "$base"
else skip check_ccn "lizard not installed"; fi

gate check_changelog_fragment python3 tools/check_changelog_fragment.py --base "$base" --head HEAD
gate check_instr_pins python3 tools/check_instr_pins.py --base "$base" --head HEAD
gate check_no_binaries python3 tools/check_no_binaries.py --base "$base" --head HEAD
gate changelog_assemble python3 tools/changelog_assemble.py --check
for t in check_ci_image_tag check_ci_workspace_cleanup check_config_keys \
         check_diagram_contrast check_doc_citations check_iram_fragment check_private_rulings check_public_std \
         check_source_list check_test_deps check_type_names; do
    gate "$t" python3 "tools/$t.py"
done
gate check_docs_style python3 tools/check_docs_style.py --gate
for t in gen_capability_matrix gen_file_map gen_record_index; do
    gate "$t" python3 "tools/$t.py" --check
done

echo
[ ${#skipped[@]} -eq 0 ] || echo "skipped (not checked here): ${skipped[*]}"
if [ ${#failed[@]} -gt 0 ]; then echo "precheck FAILED: ${failed[*]}"; exit 1; fi
echo "precheck ok (base $(git rev-parse --short "$base"))"
