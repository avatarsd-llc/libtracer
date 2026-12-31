# Contributing to libtracer

Thanks for your interest. There are several distinct ways to contribute, and they have different processes.

## Quick map

| You want to...                                | Read                                            |
|-----------------------------------------------|-------------------------------------------------|
| Fix a bug or improve the reference impl       | "Code contributions" below                      |
| Propose a wire-format / spec change           | [GOVERNANCE.md](GOVERNANCE.md) — RFC process    |
| Add a new transport binding or integration    | "New integrations" below                        |
| Register an independent implementation        | [docs/implementations.md](../docs/implementations.md)   |
| Build a bridge to a closed protocol           | "Bridges" below                                 |
| Improve docs                                  | Just open a PR; write the page per [the docs-article skill](../.claude/skills/docs-article/SKILL.md) |

## Developer Certificate of Origin

Contributions are accepted under the [Developer Certificate of Origin](https://developercertificate.org/). You certify the DCO by signing your commits:

```sh
git commit -s -m "your message"
```

This adds a `Signed-off-by:` line. Unsigned commits will be asked to be amended.

We use DCO rather than a CLA to keep the contribution barrier low. The maintainers reserve the right to introduce a CLA later if dual-licensing or relicensing becomes necessary; existing DCO contributions remain valid under Apache 2.0 in any case.

## Code contributions

1. Open an issue first if the change is non-trivial. Saves wasted work if the direction is wrong.
2. Fork, branch, push, open a PR.
3. Sign commits (`-s`).
4. CI must be green.
5. For C/C++ changes, run `clang-format` (config in `.clang-format`).
6. Public API changes require a changelog **fragment**: add a file, never edit `CHANGELOG.md`. It goes in `changelog.d/` beside the package's `CHANGELOG.md` (`cpp/core/changelog.d/`, `cpp/platform/esp-idf/libtracer/changelog.d/`, `rust/changelog.d/`, `typescript/changelog.d/`) and is named `<issue>.<kind>.md`, where `<kind>` is the slug of the `### ` heading the entry belongs under: `added`, `changed`, `deprecated`, `removed`, `fixed`, `security`, or one the CHANGELOG already uses (`changed-breaking` for `### Changed (breaking)`, `removed-breaking`, `performance`, ...). The file holds the bullet text exactly as it would appear in the CHANGELOG, starting with `- `; one file may hold several bullets. Two PRs that each add a fragment never conflict. The release folds the fragments in with `tools/changelog_assemble.py` ([RELEASING.md](RELEASING.md)); `tools/changelog_assemble.py --check` prints the assembled sections and refuses a misnamed fragment. The changelog-fragment gate (the `lint` workflow's `check` job) fails a PR that changes a public header (`cpp/core/include/**`, `cpp/links/*/include/**`, `cpp/platform/**/include/**`, `cpp/platform/esp-idf/libtracer/include/**`) with no fragment in that package's `changelog.d/`; reproduce it with `tools/check_changelog_fragment.py` (defaults to `origin/main...HEAD`). A binding has no header tree, so its fragment is a review obligation.
7. **Never commit build output.** The no-binaries gate (the `lint` workflow's `check` job) fails any PR whose diff adds binary content — compiled artifacts, object files, static libraries, stray build trees. The one exception is a conformance vector (`conformance/vectors/vN/<group>/<case>/input.bin`). Reproduce the check locally with `tools/check_no_binaries.py` (defaults to `origin/main...HEAD`); if it fires, delete the build directory and amend rather than adding an ignore rule.

Cutting a release (version bump, tag, registry publishes) follows [RELEASING.md](RELEASING.md).

How CI is run (GitHub-hosted by default with perf gated on the bench host, no CI on fork PRs, a quick set on every
PR push and on `main`, the full matrix on batch PRs, nightly and on tags, docs-only PRs skipping the C++ workflows) is set out in
[`docs/agents/pr-review.md` § How CI runs](../docs/agents/pr-review.md#how-ci-runs-the-standing-rules).

### Pull requests from a fork

CI does not run fork code. Every job on a pull request from a fork is skipped, on
every runner: there is no hosted fallback and no label that turns it on. A fork
PR's checks therefore all read "skipped", and that says nothing about the change.

To test a fork, the maintainer reviews it and pushes its head to a `ci/fork-<N>`
branch in this repository (`<N>` is the PR number), then opens a pull request
from that branch. That pull request is same-repo, so every check runs as trusted
code. **A fork PR is never merged on its own checks**: it merges once the
`ci/fork-<N>` pull request at the same head is green. A push to the fork after
that is reviewed and pushed again before it counts.

### What happens to your PR automatically

Once the newest run of every check on your PR's current head has concluded without failing, a
workflow applies the **`reviewable`** label, and that label dispatches an
automated first-pass review judged against
[`docs/agents/pr-review.md`](../docs/agents/pr-review.md) — the same rubric you
can run on yourself before asking for review.

Three things about that label are not guessable from its name:

- **It does not mean your PR is mergeable.** The branch ruleset decides that
  from named required checks, and a required check served only by a
  path-filtered workflow never reports on a diff outside its paths. The label
  says "CI finished and nothing is red",
  which is a question worth answering separately.
- **Removing it and adding it back is the re-review button.** That is the
  supported way to ask for another pass against your current head. It is not
  free — each one starts a fresh cloud session — so use it when the head has
  actually changed or the review went wrong, not to retry a verdict.
- **A push clears it automatically.** You never need to remove it yourself to
  get your next push reviewed.

The review's inline comments are threads, and **the merge is held until every
thread is resolved** — that is a branch-ruleset setting, not the reviewer's
opinion. Only you or a maintainer can resolve one, so reply on each thread and
press **Resolve conversation** on the ones you have addressed. If you think a
finding is wrong, say so on the thread and leave it open for a maintainer:
resolving it buries the disagreement instead of settling it. An automated
approval is the floor of review, not the ceiling; a maintainer still reads the
diff.

## New integrations

A new integration (a new platform, transport, or framework wrapper) goes under `cpp/integrations/<name>/`. Include:

- A `README.md` explaining what it integrates with and how to use it.
- A minimal example under `cpp/integrations/<name>/examples/`.
- A test that runs in CI, even if it's just a build check.

Integrations may be maintained by sub-maintainers separate from the core team. List them in the integration's `README.md`.

## Bridges (smart-device adapters for incompatible protocols)

Bridges are first-class citizens — translating Modbus, Z-Wave, proprietary vendor X, etc. into libtracer is exactly what this project exists to enable. A bridge can be:

- **In-tree** — under `cpp/integrations/bridges/<protocol>/`. Use this if the bridge has no external dependencies that complicate the core build.
- **Out-of-tree** — your own repo, registered in [docs/implementations.md](../docs/implementations.md). Use this if the bridge depends on a proprietary SDK or has its own release cadence.

Either way, add a row to the registry so users can find it.

## Spec changes

See [GOVERNANCE.md](GOVERNANCE.md) for the RFC process — it is the authority; this is only a pointer.

tl;dr: pick the instrument first. A correction to a normative document that contradicts **already-shipped, already-agreed** behaviour is an **erratum** — an ordinary PR, no comment window, and it may not change the wire surface. A change to the normative surface itself is an **amendment** — open an `rfc`-tagged issue, then a PR under `docs/spec/rfcs/`, and address feedback from registered implementers. The amendment comment window is **at least 14 days when it runs**, but it is **waived by default** while the project is solo-maintained and is invoked explicitly when outside input is wanted; do not defer a correction for a window that is not running. See [Errata, amendments, and the comment window](GOVERNANCE.md#errata-amendments-and-the-comment-window).

## Code of conduct

Be kind. Assume good faith. We don't have a formal CoC document yet; if a situation arises that needs one, email the maintainers and we'll adopt the [Contributor Covenant](https://www.contributor-covenant.org/).
