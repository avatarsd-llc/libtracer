// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The stream tools: `bridge_open`, `bridge_close`, `bridge_stats`, `run_open`,
 * `run_stop` and `run_status`, registered on a {@link LibtracerMcpServer} by
 * {@link registerStreamTools}.
 *
 * Every check runs before anything is opened, subscribed or launched, and a refusal names the
 * rule. Remote endpoints need `--allow-remote`, launching needs `--allow-launch`, and both need
 * the config file's lists; a bridge subscribes or writes, so it also needs `--allow-write`.
 */

import { basename } from 'node:path';
import { checkCaps } from './config.js';
import type { Caps, ServerConfig } from './config.js';
import { Bridge, BridgeFolder, FRAMINGS, openEndpoint } from './bridge.js';
import type { Framing } from './bridge.js';
import { CapError } from './errors.js';
import type { Connection } from './connections.js';
import { checkLaunch, checkPipeline, CLOSED_POLICY } from './stream-policy.js';
import type { StreamPolicy } from './stream-policy.js';
import { Runs } from './run.js';
import type { LibtracerMcpServer } from './server.js';
import { str } from './tools.js';
import type { ToolContext, ToolDef } from './tools.js';

/** @brief The open bridges, the launched processes, and the policy they are checked against. */
export class StreamHub {
  /** @brief The policy. */
  readonly policy: StreamPolicy;
  /** @brief The launched processes. */
  readonly runs: Runs;
  /** @brief The bridge folder under the workdir, or `null` with no workdir. */
  readonly folder: BridgeFolder | null;
  private readonly caps: Caps;
  private readonly bridges = new Map<string, { bridge: Bridge; conn: Connection }>();
  private readonly watched = new WeakSet<Connection>();
  private nextId = 1;

  /**
   * @brief An empty hub.
   * @param config the server configuration; no `stream` policy means every opt-in is off
   * @param write  where the launch log goes, one line each
   */
  constructor(config: ServerConfig, write: (line: string) => void) {
    this.policy = config.stream ?? CLOSED_POLICY;
    this.caps = config.caps;
    // configFrom checks the caps; an embedder that builds its own config gets the same check.
    checkCaps(config.caps);
    this.folder = this.policy.workdir === null ? null : new BridgeFolder(this.policy.workdir);
    this.runs = new Runs(this.policy, config.caps, write);
  }

  /**
   * @brief Refuse unless one more bridge per entry of @p conns fits: on each connection, in the
   * whole server, and in the server's byte budget (each bridge holds {@link Caps.bridgeQueueBytes}).
   * A bridge counts from {@link StreamHub.open} to its release, so a caller that checks here and
   * opens before its first `await` can never be overtaken by a concurrent call.
   */
  room(...conns: Connection[]): void {
    const { maxBridgesPerConnection: per, maxBridges: all, bridgeQueueBytes: each, maxBridgeBytes: bytes } = this.caps;
    for (const conn of new Set(conns)) {
      const held = [...this.bridges.values()].filter((e) => e.conn === conn).length;
      const more = conns.filter((c) => c === conn).length;
      if (held + more > per) throw new CapError(`connection ${conn.name} holds at most ${per} bridges (LIBTRACER_MCP_MAX_BRIDGES_PER_CONNECTION); bridge_close frees one`);
    }
    const n = conns.length;
    if (this.bridges.size + n > all) throw new CapError(`the server holds at most ${all} bridges (LIBTRACER_MCP_MAX_BRIDGES); bridge_close frees one`);
    if ((this.bridges.size + n) * each > bytes) {
      throw new CapError(`${n} more bridges of ${each} bytes on top of ${this.bridges.size} would pass the server's ${bytes}-byte bridge budget (LIBTRACER_MCP_MAX_BRIDGE_BYTES)`);
    }
  }

  /** @brief A new bridge on @p conn, released when the connection closes. */
  open(conn: Connection, path: string, direction: 'out' | 'in', framing: Framing, frameBytes: number | undefined, endpoint: string): Bridge {
    const bridge = new Bridge({ id: `b${this.nextId++}`, client: conn.client, deadline: conn.deadline, path, direction, framing, frameBytes, queue: this.caps.bridgeQueue, queueBytes: this.caps.bridgeQueueBytes, maxFrameBytes: this.caps.maxFrameBytes, endpoint });
    this.bridges.set(bridge.opts.id, { bridge, conn });
    if (!this.watched.has(conn)) {
      this.watched.add(conn);
      conn.onClosed(() => {
        for (const [id, e] of this.bridges) {
          if (e.conn !== conn) continue;
          void e.bridge.close('connection closed');
          this.bridges.delete(id);
        }
      });
    }
    return bridge;
  }

  /** @brief The bridge @p id, or a refusal. */
  get(id: string): Bridge {
    const e = this.bridges.get(id);
    if (!e) throw new CapError(`no bridge ${id}`);
    return e.bridge;
  }

  /** @brief Close and forget the bridge @p id. */
  async release(id: string, cause: string): Promise<Bridge> {
    const b = this.get(id);
    this.bridges.delete(id);
    await b.close(cause);
    return b;
  }

  /** @brief Every bridge. */
  list(): Bridge[] {
    return [...this.bridges.values()].map((e) => e.bridge);
  }

  /** @brief Kill every launched process group and close every bridge. */
  async close(): Promise<void> {
    this.runs.closeAll();
    await Promise.all([...this.bridges.keys()].map((id) => this.release(id, 'server stopped')));
  }
}

/** @brief The framing argument, `length` when absent. */
function framingOf(v: unknown): Framing {
  if (v === undefined) return 'length';
  if (!(FRAMINGS as readonly unknown[]).includes(v)) throw new CapError(`framing must be one of ${FRAMINGS.join(', ')}`);
  return v as Framing;
}

/** @brief The frameBytes argument: raw in-bridges only, from 1 to the frame cap. */
function frameBytesOf(v: unknown, framing: Framing, direction: 'out' | 'in', caps: Caps): number | undefined {
  if (v === undefined) return undefined;
  if (framing !== 'raw' || direction !== 'in') throw new CapError('frameBytes applies to a raw in-bridge only');
  if (!Number.isInteger(v) || (v as number) < 1 || (v as number) > caps.maxFrameBytes) throw new CapError(`frameBytes must be a whole number from 1 to ${caps.maxFrameBytes} (LIBTRACER_MCP_MAX_FRAME_BYTES)`);
  return v as number;
}

/** @brief One stdio end of a run, as asked: on a connection's path. */
interface RunEnd {
  readonly conn: Connection;
  readonly path: string;
  readonly framing: Framing;
  readonly frameBytes: number | undefined;
}

/** @brief A run's `stdin` or `stdout` argument, or `null` when absent. */
function endOf(ctx: ToolContext, v: unknown, which: 'stdin' | 'stdout'): RunEnd | null {
  if (v === undefined) return null;
  if (v === null || typeof v !== 'object') throw new CapError(`${which} must be {connection, path, framing?}`);
  const a = v as Record<string, unknown>;
  const framing = framingOf(a.framing);
  return { conn: ctx.connection(a), path: str(a, 'path'), framing, frameBytes: frameBytesOf(a.frameBytes, framing, which === 'stdin' ? 'out' : 'in', ctx.config.caps) };
}

const connection = { type: 'string', description: 'The connection name given at connect.' };
const framing = { type: 'string', enum: [...FRAMINGS], description: 'raw, length (u32 LE length + payload; the default) or timestamped (u32 length, u64 capture ns, u64 host receive ns, payload).' };
const frameBytes = { type: 'integer', minimum: 1, description: 'Raw in-bridges on a stream: cut it into values of exactly this many bytes.' };
const bridgeId = { type: 'string', description: 'The id bridge_open or run_open returned.' };
const end = (what: string) => ({
  type: 'object',
  description: what,
  properties: { connection, path: { type: 'string' }, framing, frameBytes },
  required: ['connection', 'path'],
});

/** @brief Build the six stream tools over @p hub. */
export function streamTools(hub: StreamHub): ToolDef[] {
  return [
    {
      name: 'bridge_open',
      description:
        "Move a vertex's values to or from a byte endpoint inside the server; the bytes never pass through the agent. out: subscribe to path and write each value to the endpoint; in: read the endpoint and write each value to path. Endpoints: unix:<name> or fifo:<name> (a plain name in the server's bridge folder), tcp:<host>:<port>, udp:<host>:<port>, each on the server's allowedEndpoints (loopback too; a remote host also needs --allow-remote). mode listen (default) binds and takes one peer; connect dials. Bounded: a slow reader drops the oldest, a slow node pauses the source, and BACKPRESSURE is counted, never retried. Read the counters with bridge_stats.",
      inputSchema: {
        type: 'object',
        properties: {
          connection,
          path: { type: 'string', description: 'A vertex path.' },
          direction: { type: 'string', enum: ['out', 'in'] },
          endpoint: { type: 'string', description: 'For example unix:cam.sock, tcp:127.0.0.1:5000, udp:0.0.0.0:5004.' },
          mode: { type: 'string', enum: ['listen', 'connect'] },
          framing,
          frameBytes,
          latch: { type: 'boolean', description: 'out: ask the producer for its current value first.' },
        },
        required: ['connection', 'path', 'direction', 'endpoint'],
      },
      writes: true,
      async run(ctx, args, signal) {
        const conn = ctx.connection(args);
        const path = str(args, 'path');
        const direction = args.direction as 'out' | 'in';
        if (direction !== 'out' && direction !== 'in') throw new CapError('direction must be out or in');
        const f = framingOf(args.framing);
        const fb = frameBytesOf(args.frameBytes, f, direction, ctx.config.caps);
        const endpoint = str(args, 'endpoint');
        const mode = (args.mode ?? 'listen') as 'listen' | 'connect';
        if (mode !== 'listen' && mode !== 'connect') throw new CapError('mode must be listen or connect');
        hub.room(conn);
        const b = hub.open(conn, path, direction, f, fb, endpoint);
        try {
          const bound = await openEndpoint(b, endpoint, mode, hub.policy, hub.folder, signal);
          if (direction === 'out') await b.subscribe(args.latch === true);
          return { bridge: b.opts.id, bound, stats: b.stats() };
        } catch (err) {
          await hub.release(b.opts.id, 'open failed');
          throw err;
        }
      },
    },
    {
      name: 'bridge_close',
      description: 'Close a bridge: its endpoint closes, an out-bridge clears its subscription. Returns its final counters.',
      inputSchema: { type: 'object', properties: { bridge: bridgeId }, required: ['bridge'] },
      writes: false,
      async run(_ctx, args) {
        return (await hub.release(str(args, 'bridge'), 'closed by bridge_close')).stats();
      },
    },
    {
      name: 'bridge_stats',
      description: 'A bridge\'s counters (every bridge\'s, with no id): messages, bytes, drops, backpressure, refusals, values held, the rate since the last call, the state and the last error.',
      inputSchema: { type: 'object', properties: { bridge: bridgeId } },
      writes: false,
      async run(_ctx, args) {
        return args.bridge === undefined ? { bridges: hub.list().map((b) => b.stats()) } : hub.get(str(args, 'bridge')).stats();
      },
    },
    {
      name: 'run_open',
      description:
        "Launch a program on the server's executable allowlist, with argv only (never a shell): no shell metacharacters, the server's working folder and environment, a timeout, its process group killed at the end, under a sandbox when one works. stdin can be fed from a path (an out-bridge) and stdout can feed a path (an in-bridge), so the bytes bypass the agent. A gst-launch-1.0 pipeline is parsed by GStreamer first and must start or end at a bridge (fdsrc fd=0 / fdsink fd=1, with -q), use only allowed elements, name no network element (use a bridge for remote streams) and only files in the working folder. A launched program never has the network. Needs --allow-launch.",
      inputSchema: {
        type: 'object',
        properties: {
          program: { type: 'string', description: 'An allowlisted program, by base name or absolute path.' },
          args: { type: 'array', items: { type: 'string' } },
          timeoutS: { type: 'integer', minimum: 1 },
          stdin: end('Feed stdin from this path: every value, framed.'),
          stdout: end('Write stdout to this path, cut by the framing.'),
        },
        required: ['program'],
      },
      writes: false,
      async run(ctx, args, signal) {
        const program = str(args, 'program');
        const list = args.args ?? [];
        const asked = [program, ...(Array.isArray(list) ? list.map(String) : [])];
        const caps = ctx.config.caps;
        let stdinB: Bridge | null = null;
        let stdoutB: Bridge | null = null;
        let reserved = false;
        try {
          if (!Array.isArray(list)) throw new CapError('args must be an array of strings');
          const rule = checkLaunch(hub.policy, program, list);
          const timeoutS = args.timeoutS ?? caps.launchTimeoutS;
          if (!Number.isInteger(timeoutS) || (timeoutS as number) < 1 || (timeoutS as number) > caps.launchTimeoutS) {
            throw new CapError(`timeoutS must be a whole number from 1 to ${caps.launchTimeoutS} (LIBTRACER_MCP_LAUNCH_TIMEOUT_S)`);
          }
          if (hub.runs.running() >= caps.maxLaunches) throw new CapError(`at most ${caps.maxLaunches} runs at once (LIBTRACER_MCP_MAX_LAUNCHES)`);
          // Every slot (the run and its bridges) is taken before the first await, so concurrent
          // calls cannot all pass the caps.
          hub.runs.reserved++;
          reserved = true;
          const inEnd = endOf(ctx, args.stdin, 'stdin');
          const outEnd = endOf(ctx, args.stdout, 'stdout');
          if ((inEnd || outEnd) && !ctx.config.allowWrite) throw new CapError('a bridge on a run subscribes or writes; the server is read-only (start it with --allow-write)');
          hub.room(...[inEnd, outEnd].filter((e): e is RunEnd => e !== null).map((e) => e.conn));
          const wired = { stdin: inEnd !== null, stdout: outEnd !== null };
          stdinB = inEnd && hub.open(inEnd.conn, inEnd.path, 'out', inEnd.framing, undefined, `stdin of ${program}`);
          stdoutB = outEnd && hub.open(outEnd.conn, outEnd.path, 'in', outEnd.framing, outEnd.frameBytes, `stdout of ${program}`);
          let argv = list as string[];
          if (basename(rule.path) === 'gst-launch-1.0') {
            const parsed = await hub.runs.parseGst(argv, wired, signal);
            checkPipeline(hub.policy, parsed.elements, wired, parsed.pipeline, parsed.tmpdir);
            // What runs is built from the split that was checked: the options, then the pipeline.
            argv = [...parsed.options, ...parsed.pipeline];
          }
          await stdinB?.subscribe();
          const run = await hub.runs.start(rule.path, argv, timeoutS as number, stdinB !== null, stdoutB !== null);
          hub.runs.reserved--;
          reserved = false;
          for (const [b, s] of [[stdinB, run.child.stdin], [stdoutB, run.child.stdout]] as const) {
            if (!b || !s) continue;
            b.attachStream(s);
            run.bridges.push(b.opts.id);
          }
          return { run: run.id, pid: run.child.pid, sandbox: hub.runs.sandbox, bridges: { stdin: stdinB?.opts.id ?? null, stdout: stdoutB?.opts.id ?? null } };
        } catch (err) {
          if (reserved) hub.runs.reserved--;
          for (const b of [stdinB, stdoutB]) if (b) await hub.release(b.opts.id, 'run_open failed');
          throw hub.runs.refused(asked, err);
        }
      },
    },
    {
      name: 'run_stop',
      description: "Kill a run's whole process group and return its status.",
      inputSchema: { type: 'object', properties: { run: { type: 'string', description: 'The id run_open returned.' } }, required: ['run'] },
      writes: false,
      async run(_ctx, args) {
        const r = hub.runs.get(str(args, 'run'));
        if (r.exit === null) {
          r.stopped = true;
          r.kill();
          await r.exited;
        }
        return r.status();
      },
    },
    {
      name: 'run_status',
      description: 'A run\'s status (every kept run\'s, with no id): argv, exit, timeout, the stdout/stderr tails and their dropped bytes, plus the sandbox in use and the launch log (every launch and refusal, with argv, exit status and duration).',
      inputSchema: { type: 'object', properties: { run: { type: 'string' } } },
      writes: false,
      async run(_ctx, args) {
        if (args.run !== undefined) return hub.runs.get(str(args, 'run')).status();
        return { sandbox: hub.runs.sandbox, orphanGuard: hub.runs.orphanGuard, runs: hub.runs.list().map((r) => r.status()), log: hub.runs.log };
      },
    },
  ];
}

/**
 * @brief Register the six stream tools on @p server, and kill every launched process and close
 * every bridge when it closes.
 * @param write where the launch log goes; stderr by default, since stdout carries JSON-RPC
 * @returns the hub, for an embedder that wants the counters
 * @throws {RangeError} when the policy requires a sandbox that does not work here
 */
export function registerStreamTools(server: LibtracerMcpServer, write: (line: string) => void = (l) => process.stderr.write(`${l}\n`)): StreamHub {
  const hub = new StreamHub(server.config, write);
  for (const t of streamTools(hub)) server.register(t);
  server.onClose(() => hub.close());
  return hub;
}
