// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Launched processes: argv only, never a shell; the working folder and the environment
 * from the config; a wall-clock timeout, a concurrency cap and a bounded capture of stdout and
 * stderr (the tail is kept, drops counted); the whole process group killed on stop, timeout or
 * exit; under bubblewrap when it works; and every launch and refusal logged.
 *
 * A `gst-launch-1.0` pipeline is first parsed by GStreamer's own parser (`gst-check.py`, under
 * the same sandbox and environment) and checked with {@link checkPipeline}; nothing runs on a
 * refusal.
 */

import { execFile, spawn, spawnSync } from 'node:child_process';
import type { ChildProcess } from 'node:child_process';
import { lstatSync, readlinkSync } from 'node:fs';
import { basename, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import type { Caps } from './config.js';
import { CapError } from './errors.js';
import { ALWAYS_BUILT, BRIDGE_DIR, GST_LAUNCH_OPTIONS, NETWORK_ELEMENT, networkRefusal, refuseText, splitGstArgs } from './stream-policy.js';
import type { GstElement, StreamPolicy, Wiring } from './stream-policy.js';

/** @brief Log entries {@link Runs} keeps; the oldest goes first. */
export const RUN_LOG_ENTRIES = 64;
/** @brief Finished runs {@link Runs} keeps for `run_status`. */
export const FINISHED_RUNS = 16;
/** @brief How long the pipeline check may take, in ms. */
export const CHECK_DEADLINE_MS = 15000;
/** @brief How long a run's pipes stay open after it exits, in ms, for what it wrote last. */
export const STDIO_LINGER_MS = 2000;

/** @brief The last bytes of a stream, with a count of the bytes dropped before them. */
export class Tail {
  private chunks: Buffer[] = [];
  private size = 0;
  private readonly cap: number;
  /** @brief Bytes dropped from the front. */
  dropped = 0;

  /** @brief An empty tail of at most @p cap bytes. */
  constructor(cap: number) {
    this.cap = cap;
  }

  /** @brief Append @p b, dropping from the front past the cap. */
  push(b: Buffer): void {
    this.chunks.push(b);
    this.size += b.length;
    while (this.size > this.cap) {
      const over = this.size - this.cap;
      const first = this.chunks[0];
      const cut = Math.min(over, first.length);
      this.chunks[0] = first.subarray(cut);
      if (this.chunks[0].length === 0) this.chunks.shift();
      this.size -= cut;
      this.dropped += cut;
    }
  }

  /** @brief The kept bytes as UTF-8 text. */
  text(): string {
    return Buffer.concat(this.chunks).toString('utf8');
  }
}

/** @brief One log entry: a launch, its end, or a refusal. */
export interface RunLogEntry {
  /** @brief When, ISO 8601. */
  readonly at: string;
  /** @brief `refused`, `started` or `exited`. */
  readonly event: 'refused' | 'started' | 'exited';
  /** @brief The run id, when it started. */
  readonly run: string | null;
  /** @brief The program and its arguments, as asked. */
  readonly argv: readonly string[];
  /** @brief The refusal, for `refused`. */
  readonly reason?: string;
  /** @brief The exit code, for `exited`. */
  readonly code?: number | null;
  /** @brief The signal that ended it, for `exited`. */
  readonly signal?: string | null;
  /** @brief How long it ran, for `exited`, in ms. */
  readonly durationMs?: number;
}

/** @brief One launched process. */
export class Run {
  /** @brief The run id. */
  readonly id: string;
  /** @brief The program and its arguments, as asked. */
  readonly argv: readonly string[];
  /** @brief The child. */
  readonly child: ChildProcess;
  /** @brief Its stdout tail, or `null` when stdout is on a bridge. */
  readonly stdout: Tail | null;
  /** @brief Its stderr tail. */
  readonly stderr: Tail;
  /** @brief The bridges on its stdio. */
  readonly bridges: string[] = [];
  /** @brief The exit, once it exited. */
  exit: { code: number | null; signal: string | null; durationMs: number } | null = null;
  /** @brief It was killed by its timeout. */
  timedOut = false;
  /** @brief It was killed by `run_stop`. */
  stopped = false;
  /** @brief Its stdio pipes have closed: everything it wrote has been read. */
  drained = false;
  /** @brief Resolves once it exited (the leader was reaped). */
  readonly exited: Promise<void>;
  private readonly startNs = process.hrtime.bigint();

  /** @brief Track @p child, capture its stderr (and stdout, with @p captureStdout), and kill its group after @p timeoutS. */
  constructor(id: string, argv: readonly string[], child: ChildProcess, captureBytes: number, timeoutS: number, captureStdout: boolean, onExit: (r: Run) => void) {
    this.id = id;
    this.argv = argv;
    this.child = child;
    this.stderr = new Tail(captureBytes);
    child.stderr?.on('data', (b: Buffer) => this.stderr.push(b));
    this.stdout = captureStdout ? new Tail(captureBytes) : null;
    if (this.stdout) child.stdout?.on('data', (b: Buffer) => this.stdout?.push(b));
    const timer = setTimeout(() => {
      this.timedOut = true;
      this.kill();
    }, timeoutS * 1000);
    // The run ends when its leader is reaped, not when its stdio closes: a descendant that keeps
    // a pipe open must not hold the run, its slot or run_stop. Our ends of the pipes are closed
    // after STDIO_LINGER_MS, so what it wrote before exiting is still read.
    child.once('close', () => (this.drained = true));
    this.exited = new Promise((resolve) =>
      child.once('exit', (code, signal) => {
        clearTimeout(timer);
        this.exit = { code, signal, durationMs: Number((process.hrtime.bigint() - this.startNs) / 1_000_000n) };
        onExit(this);
        resolve();
        setTimeout(() => {
          for (const s of [child.stdin, child.stdout, child.stderr]) s?.destroy();
        }, STDIO_LINGER_MS).unref();
      }),
    );
  }

  /**
   * @brief SIGKILL the whole process group, while its leader is not yet reaped. After that the
   * group id may be reused, so nothing is signalled; a descendant that left the group (setsid)
   * is reached only by the sandbox's end.
   */
  kill(): void {
    if (this.exit !== null || this.child.pid === undefined) return;
    try {
      process.kill(-this.child.pid, 'SIGKILL');
    } catch {
      // ESRCH: the group is already gone.
    }
  }

  /** @brief What `run_status` reports. */
  status(): object {
    return {
      run: this.id,
      argv: this.argv,
      pid: this.child.pid ?? null,
      running: this.exit === null,
      drained: this.drained,
      exit: this.exit,
      timedOut: this.timedOut,
      stopped: this.stopped,
      bridges: this.bridges,
      stdout: this.stdout ? { tail: this.stdout.text(), droppedBytes: this.stdout.dropped } : 'on a bridge',
      stderr: { tail: this.stderr.text(), droppedBytes: this.stderr.dropped },
    };
  }
}

/** @brief Every launched process, the launch log and the sandbox. */
export class Runs {
  /** @brief `bwrap`, `off (config)` or `none: <why>`; said in `run_status` and the startup log. */
  readonly sandbox: string;
  /**
   * @brief What kills a run when the server itself is killed: bubblewrap's `--die-with-parent`
   * (the whole sandbox), `setpriv --pdeathsig KILL` (Linux without the sandbox: the launched
   * program, not what it started in turn), or `none: <why>` (no setpriv, as on macOS). Every
   * exit path the server sees (its input ending, SIGINT, SIGTERM, SIGHUP, process exit) kills
   * each run's process group as well.
   */
  readonly orphanGuard: string;
  /** @brief The launch log, newest last. */
  readonly log: RunLogEntry[] = [];
  private readonly runs = new Map<string, Run>();
  private readonly policy: StreamPolicy;
  private readonly caps: Caps;
  private readonly write: (line: string) => void;
  private nextId = 1;

  /**
   * @brief Probe the sandbox and log what it found.
   * @param policy the stream policy
   * @param caps   the server caps
   * @param write  where the launch log goes, one line each
   * @throws {RangeError} when the policy requires a sandbox that does not work here
   */
  constructor(policy: StreamPolicy, caps: Caps, write: (line: string) => void) {
    this.policy = policy;
    this.caps = caps;
    this.write = write;
    this.sandbox = policy.allowLaunch ? probeSandbox(policy) : 'none: launching is off';
    if (policy.sandbox === 'require' && this.sandbox !== 'bwrap') throw new RangeError(`sandbox is required and ${this.sandbox}`);
    if (policy.allowLaunch && policy.allowRemote && this.sandbox !== 'bwrap') {
      throw new RangeError(`--allow-launch with --allow-remote needs a working sandbox (${this.sandbox}); a launched program must not reach the network`);
    }
    this.orphanGuard = !policy.allowLaunch ? 'none: launching is off' : this.sandbox === 'bwrap' ? 'bwrap --die-with-parent' : probeSetpriv();
    if (policy.allowLaunch) this.write(`libtracer-mcp: launching is on; sandbox: ${this.sandbox}; if the server is killed: ${this.orphanGuard}`);
  }

  /** @brief Launches checked and not yet started or refused: they hold a run slot across the pipeline check. */
  reserved = 0;

  /** @brief Runs not yet exited, plus the reserved ones. */
  running(): number {
    return this.reserved + [...this.runs.values()].filter((r) => r.exit === null).length;
  }

  /** @brief The run @p id, or a refusal. */
  get(id: string): Run {
    const r = this.runs.get(id);
    if (!r) throw new CapError(`no run ${id}`);
    return r;
  }

  /** @brief Every kept run. */
  list(): Run[] {
    return [...this.runs.values()];
  }

  /** @brief Record a refusal in the log and return it, to be thrown. */
  refused(argv: readonly string[], err: unknown): unknown {
    this.entry({ event: 'refused', run: null, argv, reason: err instanceof Error ? err.message : String(err) });
    return err;
  }

  /**
   * @brief Parse a `gst-launch-1.0` argument list with GStreamer's own parser.
   * @returns every element, with its pads' directions and its writable properties; the checker's
   *   temporary folder; `options`, the leading options; and `pipeline`, the arguments the parser
   *   was given, which every text rule reads. The launch is `options` then `pipeline`, nothing else.
   * @throws {CapError} on an option other than {@link GST_LAUNCH_OPTIONS} or one that does not
   *   lead, a bridged stdout without `-q`, a pipeline that does not parse, or a check that cannot run
   */
  async parseGst(args: readonly string[], wired: Wiring, signal?: AbortSignal): Promise<{ elements: GstElement[]; tmpdir: string; options: readonly string[]; pipeline: readonly string[] }> {
    const { options, pipeline } = splitGstArgs(args);
    if (wired.stdout && !options.includes('-q')) throw new CapError('gst-launch-1.0 prints progress on stdout; pass -q when stdout is on a bridge');
    refuseText(pipeline.join(' '));
    const script = fileURLToPath(new URL('../gst-check.py', import.meta.url));
    // GStreamer builds only allowed factories while it parses: the checker drops every other
    // element factory from its registry first, so nothing else is instantiated or configured.
    const allow = [...new Set([...this.policy.gstElements, ...this.policy.gstSources, ...this.policy.gstSinks, ...ALWAYS_BUILT])].join(',');
    const [cmd, argv] = this.wrap(this.policy.python, ['-I', script, '--allow', allow, '--', ...pipeline], [script]);
    const out = await new Promise<string>((resolve, reject) =>
      execFile(cmd, argv, { cwd: this.policy.workdir ?? undefined, env: { ...this.policy.env }, timeout: CHECK_DEADLINE_MS, killSignal: 'SIGKILL', maxBuffer: 1 << 20, signal }, (err, stdout, stderr) => {
        let parsed: { elements?: GstElement[]; error?: string; refused?: string; unsupported?: string } = {};
        try {
          parsed = JSON.parse(stdout);
        } catch {
          // Not the checker's JSON: reported below with its stderr.
        }
        if (parsed.elements && !err) resolve(stdout);
        else if (parsed.unsupported) reject(new CapError(`the pipeline check cannot run: ${parsed.unsupported}`));
        else if (parsed.refused && NETWORK_ELEMENT.test(parsed.refused)) reject(new CapError(networkRefusal(parsed.refused)));
        else if (parsed.refused) reject(new CapError(`element ${parsed.refused} is not on the allowlist`));
        else reject(new CapError(parsed.error ? `the pipeline does not parse: ${parsed.error}` : `the pipeline check could not run: ${(err?.message ?? '') + stderr.slice(-500)}`));
      }),
    );
    return { ...(JSON.parse(out) as { elements: GstElement[]; tmpdir: string }), options, pipeline };
  }

  /**
   * @brief Launch @p program (already checked) with @p args in its own process group.
   * @param pipeStdin  give it a stdin pipe (for an out-bridge); otherwise stdin is /dev/null
   * @param bridgedStdout its stdout goes to an in-bridge the caller attaches; otherwise it is captured
   */
  async start(program: string, args: readonly string[], timeoutS: number, pipeStdin: boolean, bridgedStdout: boolean): Promise<Run> {
    const id = `r${this.nextId++}`;
    const asked = [program, ...args];
    const [cmd, argv] = this.wrap(program, args, []);
    const child = spawn(cmd, argv, {
      cwd: this.policy.workdir ?? undefined,
      env: { ...this.policy.env },
      stdio: [pipeStdin ? 'pipe' : 'ignore', 'pipe', 'pipe'],
      detached: true,
      shell: false,
    });
    await new Promise<void>((resolve, reject) => {
      child.once('spawn', resolve);
      child.once('error', reject);
    }).catch((err: Error) => {
      throw new CapError(`${program} did not start: ${err.message}`);
    });
    const run = new Run(id, asked, child, this.caps.captureBytes, timeoutS, !bridgedStdout, (r) => {
      this.entry({ event: 'exited', run: r.id, argv: r.argv, code: r.exit?.code, signal: r.exit?.signal, durationMs: r.exit?.durationMs });
      this.prune();
    });
    this.runs.set(id, run);
    this.entry({ event: 'started', run: id, argv: asked });
    return run;
  }

  /** @brief Kill every run's process group. */
  closeAll(): void {
    for (const r of this.runs.values()) if (r.exit === null) r.kill();
  }

  /** @brief The command and argv that run @p program, under the sandbox when it is on. */
  private wrap(program: string, args: readonly string[], extraRo: readonly string[]): [string, string[]] {
    if (this.sandbox !== 'bwrap') return this.orphanGuard.startsWith('setpriv') ? [SETPRIV, ['--pdeathsig', 'KILL', '--', program, ...args]] : [program, [...args]];
    // The program file itself, never its folder: nothing beside it is exposed.
    const ro = [...extraRo, ...(isSystem(program) ? [] : [program])];
    return [this.policy.bwrap, [...bwrapArgs(this.policy, ro), program, ...args]];
  }

  private entry(e: Omit<RunLogEntry, 'at'>): void {
    const full = { at: new Date().toISOString(), ...e };
    this.log.push(full);
    if (this.log.length > RUN_LOG_ENTRIES) this.log.shift();
    this.write(`libtracer-mcp: launch ${JSON.stringify(full)}`);
  }

  private prune(): void {
    const done = [...this.runs.values()].filter((r) => r.exit !== null);
    for (const r of done.slice(0, Math.max(0, done.length - FINISHED_RUNS))) this.runs.delete(r.id);
  }
}

/** @brief Whether @p path is under a folder the sandbox already binds read-only. */
function isSystem(path: string): boolean {
  return /^\/(usr|bin|sbin|lib|lib32|lib64|libx32)\//.test(path);
}

/**
 * @brief bubblewrap's arguments up to `--`: every namespace unshared, the network too, always;
 * the system folders read-only, a fresh /tmp, /proc and /dev, no $HOME, the workdir the only
 * writable folder and the cwd, and its bridge folder read-only.
 */
export function bwrapArgs(p: StreamPolicy, extraRo: readonly string[]): string[] {
  // Every namespace unshared, the network included in every mode: remote streams go through bridges.
  const a = ['--die-with-parent', '--new-session', '--unshare-all'];
  a.push('--ro-bind', '/usr', '/usr');
  for (const d of ['/bin', '/sbin', '/lib', '/lib32', '/lib64', '/libx32']) {
    try {
      const st = lstatSync(d);
      if (st.isSymbolicLink()) a.push('--symlink', readlinkSync(d), d);
      else if (st.isDirectory()) a.push('--ro-bind', d, d);
    } catch {
      // Not on this system.
    }
  }
  for (const f of ['/etc/ld.so.cache', '/etc/alternatives', '/etc/localtime']) a.push('--ro-bind-try', f, f);
  for (const r of extraRo) a.push('--ro-bind', r, r);
  a.push('--proc', '/proc', '--dev', '/dev', '--tmpfs', '/tmp');
  if (p.workdir !== null) {
    const bridges = join(p.workdir, BRIDGE_DIR);
    a.push('--bind', p.workdir, p.workdir, '--ro-bind-try', bridges, bridges, '--chdir', p.workdir);
  }
  a.push('--');
  return a;
}

/** @brief util-linux's setpriv, which sets PR_SET_PDEATHSIG before it execs the program. */
export const SETPRIV = '/usr/bin/setpriv';

/** @brief `setpriv --pdeathsig KILL` when a trial run works, else why not. */
function probeSetpriv(): string {
  const r = spawnSync(SETPRIV, ['--pdeathsig', 'KILL', '--', '/bin/sh', '-c', 'exit 0'], { env: {}, timeout: 5000 });
  if (r.error) return `none: ${SETPRIV}: ${r.error.message}`;
  return r.status === 0 ? 'setpriv --pdeathsig KILL' : `none: ${SETPRIV} exited ${r.status}`;
}

/** @brief `bwrap` when a trial run under the sandbox works, else why not. */
function probeSandbox(p: StreamPolicy): string {
  if (p.sandbox === 'off') return 'off (config)';
  const r = spawnSync(p.bwrap, [...bwrapArgs(p, []), '/bin/sh', '-c', 'exit 0'], { env: {}, timeout: 5000, encoding: 'utf8' });
  if (r.error) return `none: ${basename(p.bwrap)}: ${r.error.message}`;
  return r.status === 0 ? 'bwrap' : `none: ${basename(p.bwrap)} exited ${r.status}: ${(r.stderr ?? '').trim().slice(0, 200)}`;
}
