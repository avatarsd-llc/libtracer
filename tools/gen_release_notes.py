#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Build the GitHub Release body for a libtracer tag.

Emits (to stdout) the verbatim release section of **every package changelog in the
tree** — core, the Rust binding, the TypeScript packages and the ESP-IDF component —
each under its own heading. One tag publishes all of them in lockstep (`release.yml`), so one
release body has to speak for all of them: before the 2026-08-01 ruling only
``cpp/core/CHANGELOG.md`` was read, which is why a TS-only BREAKING entry (#676) was
invisible to the npm consumers it was written for.

Per package the tool takes the ``## [X.Y.Z]`` section if the file already carries
one, and otherwise falls back to its ``## [Unreleased]`` section — consolidation
is the last pre-tag commit and only core is expected to have had it, so a binding
whose entries are still under ``Unreleased`` at tag time is the normal case, not a
mistake.

Usage::

  tools/gen_release_notes.py --version X.Y.Z \\
      [--changelog cpp/core/CHANGELOG.md --changelog rust/CHANGELOG.md ...] > body.md
  tools/gen_release_notes.py --version X.Y.Z --existing-body old.md > merged.md

``--changelog`` is repeatable and also accepts several paths at once; it defaults to
the four package changelogs.

``--existing-body`` is for a tag whose release page already exists (written by hand,
say). The output is that body, unchanged, followed by a separator and the CHANGELOG
sections. The output is EMPTY when there is nothing to add: the body already carries this version's changelog heading, or no package has a
section.

The body is capped at ``--max-chars`` (see ``GITHUB_BODY_LIMIT``). A release body over
GitHub's limit is rejected with ``HTTP 422: body is too long``, which is how the v0.9.0
release object failed **after all four package registries had already published** — an
un-retryable half-published state. The cap is therefore the script's job, not the
workflow's: only the script knows where an entry ends.
"""
import argparse
import os
import re
import sys

# GitHub rejects a release body over 125 000 characters (HTTP 422). We stop short of
# it: a few hundred characters of drift between what we count and what the API counts
# must not cost a release.
GITHUB_BODY_LIMIT = 120_000

# Every publishable package's changelog. Keep in step with `release.yml`'s publish
# jobs: a package that ships under the tag must speak in the release body.
DEFAULT_CHANGELOGS = [
    "cpp/core/CHANGELOG.md",
    "cpp/platform/linux/ros2/CHANGELOG.md",
    "rust/CHANGELOG.md",
    "typescript/CHANGELOG.md",
    "cpp/platform/esp-idf/libtracer/CHANGELOG.md",
]

# Display name per package directory. A path not listed here falls back to its
# directory, so adding a package changelog needs no edit here to work.
PACKAGE_LABELS = {
    "cpp/core": "cpp/core — C++ reference implementation",
    "cpp/platform/linux/ros2": "cpp/platform/linux/ros2 — the `rmw_tracer` stub (source-only, not published to any registry)",
    "rust": "rust — the `libtracer` crate",
    "typescript": "typescript — the `@avatarsd-llc/libtracer-*` npm packages",
    "cpp/platform/esp-idf/libtracer": "cpp/platform/esp-idf — the ESP component",
}


def package_label(changelog_path):
    """Return the release-body heading for one package changelog."""
    directory = os.path.dirname(changelog_path.replace(os.sep, "/")).strip("/")
    return PACKAGE_LABELS.get(directory, directory or changelog_path)


def _section(text, version):
    """Return the body of the `## [version]` section (excludes the heading)."""
    # Match from the version heading to the next top-level `## ` heading (or EOF).
    pat = re.compile(
        r"^##\s*\[?" + re.escape(version) + r"\]?.*?$\n(?P<body>.*?)(?=^##\s|\Z)",
        re.MULTILINE | re.DOTALL,
    )
    m = pat.search(text)
    return m.group("body").strip() if m else ""


def extract_changelog(changelog_path, version):
    """Return the release section for `version`, falling back to `Unreleased`.

    The fallback is deliberate: only `cpp/core/CHANGELOG.md` is consolidated and renamed
    in the last pre-tag commit, so at tag time a binding's entries legitimately still
    live under `## [Unreleased]`. Without the fallback those packages contribute an
    empty section and their users learn nothing from the release.
    """
    try:
        with open(changelog_path, encoding="utf-8") as fh:
            text = fh.read()
    except OSError:
        return ""
    return _section(text, version) or _section(text, "Unreleased")


def collect_sections(changelog_paths, version):
    """Return `[(label, section), ...]` for every changelog that has content."""
    out = []
    for path in changelog_paths:
        section = extract_changelog(path, version)
        if section:
            out.append((package_label(path), section))
        else:
            print(f"gen_release_notes: no section in {path}", file=sys.stderr)
    return out


def render_sections(sections, budget=None):
    """Render the per-package changelog sections as one markdown block.

    With a @p budget (characters), every package is trimmed to a max-min FAIR share
    rather than first-come-first-served: core is an order of magnitude larger than the
    bindings, so a running cut would spend the whole budget on core and publish the
    npm/crates/ESP sections as nothing at all — which is #676's failure exactly, the
    one this tool exists to prevent. Returns ``(text, truncated)``.
    """
    if budget is not None:
        overhead = sum(len(f"#### {label}\n\n\n") for label, _ in sections)
        sections = share_budget(sections, max(budget - overhead, 0))
    truncated = any(t for _, _, t in sections) if budget is not None else False
    out = []
    for label, section, *_ in sections:
        out.append(f"#### {label}")
        out.append("")
        out.append(section)
        out.append("")
    text = "\n".join(out).strip()
    return (text, truncated) if budget is not None else text


def share_budget(sections, budget):
    """Max-min fair share of @p budget across @p sections.

    Smallest first: each package may take an equal share of what is left, and a
    package that needs less than its share hands the surplus to the ones still
    hungry. The result is that the small binding changelogs always survive whole and
    only the largest package (core) is cut.

    Returns ``[(label, text, truncated), ...]`` in the input order.
    """
    order = sorted(range(len(sections)), key=lambda i: len(sections[i][1]))
    out = [None] * len(sections)
    left = budget
    for n, i in enumerate(order):
        label, text = sections[i]
        share = left // (len(order) - n)
        kept, cut = trim_to_entry_boundary(text, share)
        out[i] = (label, kept, cut)
        left -= len(kept)
    return out


def changelog_links(changelog_paths, version):
    """Return a markdown link per package changelog, pinned to this release's tag."""
    slug = os.environ.get("GITHUB_REPOSITORY", "avatarsd-llc/libtracer")
    base = f"https://github.com/{slug}/blob/v{version}/"
    return [f"[{package_label(p)}]({base}{p.replace(os.sep, '/')})" for p in changelog_paths]


def trim_to_entry_boundary(section, budget):
    """Trim @p section to at most @p budget characters, ending on a whole entry.

    Cutting mid-entry would publish half a sentence as if it were the whole change, so
    the cut walks back to the last line that OPENS something — a heading or a
    top-level bullet — and drops that line too, since everything from it on is the
    partial entry. Returns ``(text, truncated)``; ``truncated`` is False when the
    section already fits.
    """
    if len(section) <= budget:
        return section, False
    # Split into blocks first and ACCUMULATE, rather than slicing to the budget and
    # walking back: only the block list knows whether the entry straddling the cut
    # ended just after it or ran on for another paragraph.
    blocks = []
    for line in section.split("\n"):
        if not blocks or line.startswith("#") or line.startswith("- "):
            blocks.append([line])
        else:
            blocks[-1].append(line)
    kept, used = [], 0
    for block in blocks:
        text = "\n".join(block)
        cost = len(text) + (1 if kept else 0)
        if used + cost > budget:
            break
        kept.append(text)
        used += cost
    while kept and kept[-1].lstrip().startswith("#"):  # no heading over an empty list
        kept.pop()
    return "\n".join(kept).rstrip(), True


def changelog_heading(version):
    """Return the heading that marks a release body as carrying this changelog."""
    return f"### Changelog — {version}"


def changelog_block(sections, paths, version, max_chars):
    """Return the headed changelog, trimmed (with a notice) to at most @p max_chars."""
    heading = changelog_heading(version)
    notice = (
        "> **Truncated** — the full release body exceeded GitHub's 125 000-character "
        "limit. Nothing is missing from the repository; the complete changelogs for "
        "this tag: " + ", ".join(changelog_links(paths, version)) + "."
    )
    budget = max_chars - len("\n".join([heading, "", "", notice, ""]))
    section, truncated = render_sections(sections, max(budget, 0))
    out = [heading, "", section]
    if truncated:
        out += ["", notice]
        print("gen_release_notes: body over the cap — changelog truncated", file=sys.stderr)
    return "\n".join(out)


def merge_release_body(existing, sections, paths, version, max_chars=GITHUB_BODY_LIMIT):
    """Return @p existing with the changelog appended, or None if there is nothing to add.

    The existing text is kept as it is: only its trailing whitespace is replaced by
    the separator. The cap applies to the merged body, so only the changelog is trimmed.
    """
    present = re.search(
        r"^" + re.escape(changelog_heading(version)) + r"[ \t\r]*$", existing, re.MULTILINE
    )
    if present or not sections:
        return None
    kept = existing.rstrip()
    prefix = kept + "\n\n---\n\n" if kept else ""
    return prefix + changelog_block(sections, paths, version, max_chars - len(prefix) - 1) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True)
    ap.add_argument(
        "--changelog",
        action="extend",
        nargs="+",
        default=None,
        help="package changelog path(s); repeatable. Default: every package changelog.",
    )
    ap.add_argument("--existing-body", help="body of the release page that already exists")
    ap.add_argument(
        "--max-chars",
        type=int,
        default=GITHUB_BODY_LIMIT,
        help=f"cap the emitted body at this many characters (default {GITHUB_BODY_LIMIT}).",
    )
    args = ap.parse_args()

    paths = args.changelog or DEFAULT_CHANGELOGS
    sections = collect_sections(paths, args.version)
    if args.existing_body:
        with open(args.existing_body, encoding="utf-8") as fh:
            existing = fh.read()
        merged = merge_release_body(existing, sections, paths, args.version, args.max_chars)
        sys.stdout.write(merged or "")
        return
    if sections:
        body = changelog_block(sections, paths, args.version, args.max_chars - 1)
    else:
        body = f"libtracer {args.version}."
    sys.stdout.write(body + "\n")


if __name__ == "__main__":
    main()
