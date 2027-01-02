<!--
SPDX-License-Identifier: Apache-2.0
SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
-->

# ESP32-C6 hardware-in-the-loop runner

Everything the on-silicon CI plane needs, except the three acts that require hands
on a device (#1557). Nothing here runs until a runner labelled `hil-esp32c6` exists
**and** `HIL_ENABLED` is `true`; installing the pieces below on a host is dormant
until both hold.

The workflow is `.github/workflows/hil-esp32c6.yml`. It is **dormant**: until a
runner labelled `hil-esp32c6` exists and the repository variable `HIL_ENABLED` is
set to `true`, the nightly skips every job before a runner is allocated, and a
dispatch is a green no-op with a notice explaining why. It never runs on a push or
a pull request (#3745). Nothing hangs, nothing queues, nothing reds `main`.

## Why a device at all

Hosted runners cross-compile the ESP plane, link it, read its objects and census
its flash (`esp-idf.yml`). None of that executes an instruction on the chip, and a
growing set of issues is blocked on exactly that — #1532 (the boot repro), #1502,
#1494, #1504 §3.1, the rv32 `HANDLER` sentinel, #183. See #1557 for the full list.

## What the first slice proves

`full_node` built for `esp32c6` with **no Wi-Fi SSID configured** — the CI default
— runs its whole self-proof on the chip, over lwIP's loopback netif; the radio is
not needed (it joins only a network whose station config the board's NVS already holds).
ESP-IDF's own log output is switched off before Wi-Fi starts, because it names networks, so
a capture shows only the example's lines; IDF warnings do not appear on the console.

* the node reaches `app_main` and brings up a `/sensor/temp` vertex;
* the UDP listener is created **in band**, by a `SPEC` write to the module's
  creator endpoint — the production path;
* an in-process host peer dials it over **real datagrams** and drives a
  `FWD{READ}` round trip, a `:subscribers[]` subscribe write, a durability latch
  and a producer fan-out observed with `graph.await`.

So the console line `full_node self-proof: OK (0 failures)` is the boolean #1532
is held open for: the node booted **and answered a write over the wire**.
`hil_monitor.py` renders it, and fails separately on a boot loop (the #1532
signature — a SILENT-level IDF assert prints nothing at all, so the only evidence
is a second ROM banner), on a panic, on a node that never reached `app_main`, and
on a self-proof that failed a named leg.

## The pieces

| file | what it is |
| --- | --- |
| `99-libtracer-hil.rules` | udev rule: a stable `/dev/hil-esp32c6` owned by the runner user, so no CI step needs root |
| `register_hil_runner.sh` | installs the rule and the drop-in, downloads and registers the runner as a systemd service, and proves the self-heal grant |
| `hil_flash.py` | `stage` packages a build's flashable image; `flash` drives esptool from the build's own manifest |
| `hil_monitor.py` | captures the console, renders the verdict, exits non-zero with the reason |
| `../tests/test_hil_monitor.py` | the verdict rules and the flash-argument derivation, tested without hardware |

Build and flash are **different jobs on different runners**: a hosted
`container: espressif/idf` job builds and stages, the device job downloads the
staged image. The machine with the hardware never installs ESP-IDF — its whole
dependency is `esptool` from pip.

## Remaining human steps

Three physical acts, in this order.

### 1. Plug the devkit in

An ESP32-C6 devkit on the studio host's USB. Prefer the board's **USB** port (the
chip's built-in USB-Serial/JTAG) over the UART bridge port: no bridge chip, and
esptool drives reset and boot mode over the same CDC control lines.

### 2. Install the udev rule

```sh
sed 's/github-runner/<runner user>/' tools/hil/99-libtracer-hil.rules \
  | sudo tee /etc/udev/rules.d/99-libtracer-hil.rules
sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=tty
ls -l /dev/hil-esp32c6      # must exist, owned by the runner user
```

The workflow asserts this before it flashes anything: a missing or root-only
device path fails with the rule's path in the annotation, not with an esptool
traceback. Set the repository variable `HIL_PORT` if the symlink must be named
something else (a `/dev/serial/by-id/...` path works and is equally stable).

### 3. Register the runner and arm the plane

Mint a registration token (valid one hour) and run the script **as the runner
user**:

```sh
gh api -X POST repos/avatarsd-llc/libtracer/actions/runners/registration-token --jq .token
tools/hil/register_hil_runner.sh --token <TOKEN>
```

It installs the udev rule (skip with `--skip-udev`), unpacks the runner into
`~/actions-runner-hil` — **a separate directory from any existing runner**;
re-registering inside one replaces it — labels it `hil-esp32c6`, and installs it
as a systemd service.

A separate runner rather than a label on the bench runner, deliberately: the bench
runner's validity rests on the host being quiet (`perf-local.yml`'s quiescence
guard), and minutes of USB traffic inside a bench window is a contaminated sample.

It also gives the runner user Docker access and then **proves** it — see the next
section. A host that cannot run the self-heal command fails registration loudly,
with the fix in the error, rather than deferring the discovery.

Then arm the plane:

```sh
gh variable set HIL_ENABLED --body true --repo avatarsd-llc/libtracer
gh workflow run hil-esp32c6.yml --repo avatarsd-llc/libtracer     # smoke it
```

To disarm — device unplugged, host rebuilt, board wedged — set `HIL_ENABLED` to
anything else. Everything goes back to a green no-op.

## The self-heal step, and why registration insists on Docker access

The workflow repairs its workspace before checkout, and every host job's last step
does the same, with no sudo (#2348):

```sh
docker run --rm -v "$GITHUB_WORKSPACE:/w" -v "$RUNNER_TEMP:/t" \
    ghcr.io/avatarsd-llc/libtracer-ci:<pinned tag> chown -R "$(id -u):$(id -g)" /w /t \
    || echo "::warning::could not hand root-owned workspace files back to the runner user; ..."
```

It reclaims root-owned files a **container** job left in the shared `_work` tree.
That is #1538's failure mode: the next `actions/checkout` dies in its clean step,
and it reads as a breakage of whatever job happened to run next rather than of the
container job that caused it.

`|| true` swallows a failure, so a runner user without Docker access runs the
repair as a **silent no-op** and the leftovers resurface hours later somewhere
unrelated (#1586). `register_hil_runner.sh` therefore adds the runner user to the
`docker` group, restarts the service so it picks the group up, and **proves** the
step by running the workflow's own command against the workflow's own paths. It
dies with the fix in the message if that fails. Pass `--skip-docker-group` if the
host grants Docker access some other way; the proof still runs.

Docker access is root-equivalent on the host, the same trust the `ci-local`
runners hold. It is acceptable because no fork code reaches this runner: every HIL
workflow runs only on a dispatch or the nightly, and both run a branch of this
repository.
An older registration's `/etc/sudoers.d/libtracer-hil` is no longer used and can
be removed with `sudo rm /etc/sudoers.d/libtracer-hil`.

## Running it against a PR

Dispatch the workflow on the PR's branch:

```sh
gh workflow run hil-esp32c6.yml --repo avatarsd-llc/libtracer --ref <branch>
```

There is no pull request trigger: it used to start a hosted `guard` job on every
push even while the plane was dormant (#3745). Fork branches cannot be dispatched
here, so fork code never reaches the hardware host, and there is no hosted
fallback for a job whose whole purpose is a USB cable.

## Reading a failure

Every run uploads `hil-transcript.txt` (the raw console) and `hil-result.json`
(the machine-readable verdict), on success and on failure, for 90 days. Re-judge
an uploaded transcript with no hardware in the loop:

```sh
python3 tools/hil/hil_monitor.py --analyse-file hil-transcript.txt
```

## Cold-recovering a wedged board

The auto-reset lines recover an application that crashed. They do not recover a
board whose USB stack is gone. #1557 budgets for a switchable USB hub or a relay
on the devkit's power line as the fallback; nothing in this tree assumes one
exists, and adding it is a separate change — the workflow's per-job timeout is
what keeps a wedged board from holding the queue in the meantime.
