// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief `probe` and `burst`: round-trip latency and paced throughput to a remote vertex.
 *
 * Every number says what it measured. Times come from the host's monotonic clock
 * (`process.hrtime.bigint()`), and a span is from just before the client encodes the request
 * to the callback that settles it: the host's JavaScript event loop, the client, the WebSocket
 * stack, the network both ways and the remote node's processing. The first K samples of a run
 * are reported apart from the rest, never dropped. A BACKPRESSURE answer is counted and never
 * retried, and the run stops at the first refusal of the path itself.
 */

import { encodeValue, FWD_ERROR, FwdError } from '@avatarsd-llc/libtracer-client';
import type { Subscription } from '@avatarsd-llc/libtracer-client';
import type { Caps } from './config.js';
import type { Connection, Release } from './connections.js';
import { CapError } from './errors.js';

/** @brief The clock every timing comes from, named in each result. */
export const CLOCK = 'process.hrtime.bigint (monotonic, ns)';

/** @brief What a timed span includes, stated in each result. */
export const SPAN =
  'request encode on this host -> reply callback on this host: host event loop, client, WebSocket stack, network both ways, and the remote node processing';

/** @brief Node ERROR codes that refuse the path itself: a run stops at the first one. */
const PATH_REFUSALS = new Set<number>([
  FWD_ERROR.NOT_FOUND,
  FWD_ERROR.INVALID_PATH,
  FWD_ERROR.PERMISSION_DENIED,
  FWD_ERROR.TYPE_MISMATCH,
  FWD_ERROR.SCHEMA_NOT_FOUND,
]);

/** @brief Latency percentiles over a set of samples, in ns. */
export interface Percentiles {
  /** @brief Samples. */
  n: number;
  /** @brief Smallest. */
  min: number;
  /** @brief Median (nearest rank). */
  p50: number;
  /** @brief 99th percentile (nearest rank). */
  p99: number;
  /** @brief Largest. */
  max: number;
}

/** @brief Nearest-rank percentiles of @p samples (ns), or `null` for none. */
export function percentiles(samples: readonly number[]): Percentiles | null {
  if (samples.length === 0) return null;
  const s = [...samples].sort((a, b) => a - b);
  const rank = (p: number) => s[Math.min(s.length - 1, Math.max(0, Math.ceil(p * s.length) - 1))];
  return { n: s.length, min: s[0], p50: rank(0.5), p99: rank(0.99), max: s[s.length - 1] };
}

/** @brief Warm-up and steady-state latency, split at K. */
export interface SplitLatency {
  /** @brief K, the samples counted as warm-up. */
  warmupSamples: number;
  /** @brief The first K samples. */
  warmup: Percentiles | null;
  /** @brief Every sample after the first K. */
  steady: Percentiles | null;
}

/** @brief Split @p samples (in arrival order) at the configured K. */
function split(samples: readonly number[], k: number): SplitLatency {
  return { warmupSamples: k, warmup: percentiles(samples.slice(0, k)), steady: percentiles(samples.slice(k)) };
}

/** @brief Monotonic now, in ns. */
const now = (): bigint => process.hrtime.bigint();

/** @brief Resolve after @p ms, or at once when @p signal aborts. */
function sleep(ms: number, signal: AbortSignal): Promise<void> {
  return new Promise((resolve) => {
    if (signal.aborted) return resolve();
    const done = () => {
      clearTimeout(timer);
      signal.removeEventListener('abort', done);
      resolve();
    };
    const timer = setTimeout(done, ms);
    signal.addEventListener('abort', done, { once: true });
  });
}

/** @brief Tally of failed operations by cause: a node's code name, or `client: <message>` (a locally raised error included). */
type Failures = Record<string, number>;

/** @brief Count @p err into @p into; return whether it refused the path itself. */
function tally(into: Failures, err: unknown): boolean {
  const node = err instanceof FwdError && !err.local;
  const key = node ? err.codeName : `client: ${err instanceof Error ? err.message : String(err)}`;
  into[key] = (into[key] ?? 0) + 1;
  return node && PATH_REFUSALS.has(err.code);
}

/** @brief Refuse when @p value is over @p cap: never clip. */
function capped(what: string, value: number, cap: number, env: string): void {
  if (!Number.isInteger(value) || value < 1) throw new CapError(`${what} must be a positive integer`);
  if (value > cap) throw new CapError(`${what} ${value} is over the server cap ${cap} (${env})`);
}

/**
 * @brief The probe/burst budget of the whole server: the rate and the in-flight bytes of every run
 * in progress, summed, stay within the caps. A run reserves its share synchronously, before its
 * first `await`, and releases it when it ends.
 */
export class MeasureBudget {
  private readonly caps: Caps;
  private rate = 0;
  private bytes = 0;
  private runs = 0;

  /**
   * @brief A budget with nothing reserved.
   * @param caps the caps it enforces
   */
  constructor(caps: Caps) {
    this.caps = caps;
  }

  /** @brief In-flight bytes not reserved by a run in progress. */
  get freeBytes(): number {
    return this.caps.maxInFlightBytes - this.bytes;
  }

  /**
   * @brief Reserve one run, @p rate messages per second and @p bytes in flight.
   * @throws {CapError} when the run count or either sum would pass its cap
   */
  reserve(rate: number, bytes: number): Release {
    if (this.runs + 1 > this.caps.maxConcurrentRuns) {
      throw new CapError(`${this.runs} probe/burst runs are in progress; the server cap is ${this.caps.maxConcurrentRuns} (LIBTRACER_MCP_MAX_CONCURRENT_RUNS)`);
    }
    if (this.rate + rate > this.caps.maxRate) {
      throw new CapError(`rate ${rate} on top of ${this.rate} already running is over the server cap ${this.caps.maxRate} (LIBTRACER_MCP_MAX_RATE)`);
    }
    if (this.bytes + bytes > this.caps.maxInFlightBytes) {
      throw new CapError(`${bytes} bytes in flight on top of ${this.bytes} already reserved is over the server cap ${this.caps.maxInFlightBytes} (LIBTRACER_MCP_MAX_IN_FLIGHT_BYTES)`);
    }
    this.runs++;
    this.rate += rate;
    this.bytes += bytes;
    let held = true;
    return () => {
      if (!held) return;
      held = false;
      this.runs--;
      this.rate -= rate;
      this.bytes -= bytes;
    };
  }
}

/** @brief A path argument: a non-empty string starting with `/`. */
function checkPath(path: unknown, what: string): string {
  if (typeof path !== 'string' || !path.startsWith('/') || path.length < 2) throw new CapError(`${what} must be a vertex path such as /sensor/temp`);
  return path;
}

/** @brief A `probe` request. */
export interface ProbeArgs {
  /** @brief The vertex path. */
  path: string;
  /** @brief Operations, one at a time. */
  count: number;
  /** @brief Payload bytes per write; for reads, the bytes reserved against the in-flight cap. */
  size: number;
  /** @brief Most operations per second, reserved from the server-wide rate cap. Required. */
  rate: number;
  /** @brief Acknowledged writes (default) or reads. */
  mode?: 'write' | 'read';
}

/**
 * @brief N acknowledged writes (or reads) of S bytes, one at a time. Stops at once when
 * @p signal aborts (the call was cancelled).
 * @throws {CapError} when the request is invalid or over a cap
 */
export async function probe(conn: Connection, budget: MeasureBudget, caps: Caps, args: ProbeArgs, signal: AbortSignal): Promise<object> {
  const path = checkPath(args.path, 'path');
  const mode = args.mode ?? 'write';
  if (mode !== 'write' && mode !== 'read') throw new CapError('mode must be "write" or "read"');
  capped('count', args.count, caps.maxCount, 'LIBTRACER_MCP_MAX_COUNT');
  capped('size', args.size, caps.maxSize, 'LIBTRACER_MCP_MAX_SIZE');
  if (args.rate === undefined) throw new CapError(`rate is required: a whole number of operations per second, at most ${caps.maxRate} (LIBTRACER_MCP_MAX_RATE)`);
  capped('rate', args.rate, caps.maxRate, 'LIBTRACER_MCP_MAX_RATE');
  const release = budget.reserve(args.rate, args.size);
  try {
    const value = encodeValue(new Uint8Array(mode === 'write' ? args.size : 0));
    const windowNs = BigInt(caps.maxDurationS) * 1_000_000_000n;
    const samples: number[] = [];
    const failures: Failures = {};
    let attempted = 0;
    let stopped: string | null = null;
    const start = now();
    while (attempted < args.count) {
      if (signal.aborted) {
        stopped = 'cancelled';
        break;
      }
      if (now() - start >= windowNs) {
        stopped = `window of ${caps.maxDurationS} s (LIBTRACER_MCP_MAX_DURATION_S) elapsed`;
        break;
      }
      // Never faster than the reserved rate: operation n starts no earlier than start + n / rate.
      const ahead = start + BigInt(Math.round((attempted / args.rate) * 1e9)) - now();
      if (ahead > 0n) await sleep(Number(ahead / 1_000_000n), signal);
      if (signal.aborted) {
        stopped = 'cancelled';
        break;
      }
      attempted++;
      const t0 = now();
      try {
        if (mode === 'write') await conn.client.write(path, value, conn.deadline());
        else await conn.client.read(path, conn.deadline());
        samples.push(Number(now() - t0));
      } catch (err) {
        if (tally(failures, err)) {
          stopped = `the node refused the path (${err instanceof FwdError ? err.codeName : 'error'})`;
          break;
        }
      }
    }
    return {
      path,
      mode,
      size: args.size,
      rate: args.rate,
      requested: args.count,
      attempted,
      succeeded: samples.length,
      failures,
      stopped,
      clock: CLOCK,
      span: SPAN,
      latencyNs: split(samples, caps.warmupSamples),
    };
  } finally {
    release();
  }
}

/** @brief A `burst` request. */
export interface BurstArgs {
  /** @brief The vertex path written. */
  path: string;
  /** @brief Writes per size. */
  count: number;
  /** @brief Payload sizes in bytes, one row each, at least 8 (the run tag and sequence number). */
  sizes: number[];
  /** @brief Target rate in whole messages per second; with every other run, at most the server's rate cap. Required. */
  rate: number;
  /** @brief Window per size in seconds; default and maximum is the server cap. */
  durationS?: number;
  /** @brief Subscribe here for the run and count deliveries of this run's writes. */
  returnPath?: string;
}

/** @brief The `RESULT` line the C++ bench emits, tab-separated (cpp/bench/bench_common.hpp `emit`). */
function benchRow(mode: string, size: number, fanout: number, msgPerS: number, delivPerS: number, bytesPerS: number, lat: Percentiles | null, mean: number): string {
  return ['RESULT', 'libtracer-mcp', mode, size, fanout, 1, msgPerS.toFixed(0), delivPerS.toFixed(0), (bytesPerS / 1e6).toFixed(1), lat?.p50 ?? 0, lat?.p99 ?? 0, mean.toFixed(0)].join('\t');
}

/**
 * @brief N writes of each size S to a path, paced at rate R over a window of at most D seconds,
 * with an optional subscription on a return path that counts deliveries.
 *
 * Its rate and in-flight bytes are reserved from the server-wide {@link MeasureBudget}, and the
 * return-path subscription from the connection's subscription cap, before anything is sent. It
 * stops writing at once when @p signal aborts.
 *
 * Each row satisfies `sent = acknowledged + refused + failed`: `refused` counts the node's ERROR
 * replies (BACKPRESSURE among them, never retried), `failed` the writes that got no reply (a local
 * deadline or the link going down).
 *
 * @throws {CapError} when the request is invalid or over a cap
 */
export async function burst(conn: Connection, budget: MeasureBudget, caps: Caps, args: BurstArgs, signal: AbortSignal): Promise<object> {
  const path = checkPath(args.path, 'path');
  const returnPath = args.returnPath === undefined ? undefined : checkPath(args.returnPath, 'returnPath');
  capped('count', args.count, caps.maxCount, 'LIBTRACER_MCP_MAX_COUNT');
  if (!Array.isArray(args.sizes) || args.sizes.length === 0) throw new CapError('sizes must be a non-empty list');
  capped('number of sizes', args.sizes.length, caps.maxSizes, 'LIBTRACER_MCP_MAX_SIZES');
  for (const s of args.sizes) {
    capped('size', s, Math.min(caps.maxSize, caps.maxInFlightBytes), 'LIBTRACER_MCP_MAX_SIZE / LIBTRACER_MCP_MAX_IN_FLIGHT_BYTES');
    if (s < 8) throw new CapError(`size ${s} is under 8 bytes: each write carries a 4-byte run tag and a 4-byte sequence number`);
  }
  if (args.rate === undefined) throw new CapError(`rate is required: a whole number of messages per second, at most ${caps.maxRate} (LIBTRACER_MCP_MAX_RATE)`);
  capped('rate', args.rate, caps.maxRate, 'LIBTRACER_MCP_MAX_RATE');
  const durationS = args.durationS ?? caps.maxDurationS;
  capped('durationS', durationS, caps.maxDurationS, 'LIBTRACER_MCP_MAX_DURATION_S');

  // Every reservation before the first await.
  const largest = Math.max(...args.sizes);
  const want = Math.min(Math.max(budget.freeBytes, largest), args.count * largest);
  const releaseBudget = budget.reserve(args.rate, want);
  let releaseSub: Release = () => undefined;
  try {
    if (returnPath !== undefined) releaseSub = conn.reserveSubscription();
  } catch (err) {
    releaseBudget();
    throw err;
  }
  try {
    const rows: object[] = [];
    let stoppedRun: string | null = null;
    let returnPathClear: object | null = null;
    for (const size of args.sizes) {
      if (stoppedRun !== null) break;
      if (signal.aborted) {
        stoppedRun = 'cancelled';
        break;
      }
      const one = await burstOne(conn, caps, { ...args, path, returnPath }, size, durationS, Math.max(1, Math.floor(want / size)), signal);
      rows.push(one.row);
      stoppedRun = one.stopped;
      if (one.clear !== null) returnPathClear = one.clear;
    }
    return {
      path,
      returnPath: returnPath ?? null,
      rate: args.rate,
      durationS,
      inFlightReservedBytes: want,
      clock: CLOCK,
      span: SPAN,
      deliverySpan: returnPath ? 'write request encode on this host -> delivery callback on this host' : null,
      returnPathClear,
      stopped: stoppedRun,
      rows,
    };
  } finally {
    releaseSub();
    releaseBudget();
  }
}

/** @brief One size's row of a burst; `stopped` is set when the run stops (a path refusal, or cancelled). */
async function burstOne(
  conn: Connection,
  caps: Caps,
  args: BurstArgs,
  size: number,
  durationS: number,
  perWindow: number,
  signal: AbortSignal,
): Promise<{ row: object; stopped: string | null; clear: object | null }> {
  const client = conn.client;
  const tag = (Math.random() * 0x1_0000_0000) >>> 0;
  const sentAt: bigint[] = [];
  const ackNs: number[] = [];
  const deliveryNs: number[] = [];
  const refusedBy: Failures = {};
  const failedBy: Failures = {};
  let acknowledged = 0;
  let refused = 0;
  let failed = 0;
  let received = 0;
  let duplicates = 0;
  // One flag per sequence number: each write's delivery is timed once, so repeats (a producer
  // that delivers twice, or an entry still live after an unanswered clear) cannot grow the
  // samples, and the handler records nothing once the row is done.
  const delivered = new Uint8Array(args.count);
  let rowDone = false;
  // A holder, not a `let`: the write callbacks set it, and the loop reads it between writes.
  const refusal: { path: string | null } = { path: null };
  let sub: Subscription | null = null;
  if (args.returnPath) {
    sub = await client.subscribe(args.returnPath, (value) => {
      if (rowDone || value.length < 8) return;
      const dv = new DataView(value.buffer, value.byteOffset, value.byteLength);
      if (dv.getUint32(0, true) !== tag) return;
      const seq = dv.getUint32(4, true);
      const t0 = sentAt[seq];
      if (t0 === undefined || seq >= delivered.length) return;
      if (delivered[seq] !== 0) {
        duplicates++;
        return;
      }
      delivered[seq] = 1;
      received++;
      deliveryNs.push(Number(now() - t0));
    }, conn.deadline());
  }

  let inFlight = 0;
  let wake: (() => void) | null = null;
  const settled = () => {
    inFlight--;
    wake?.();
    wake = null;
  };
  // A cancellation also wakes a wait for an in-flight slot, so the loop stops at once.
  const onAbort = () => {
    wake?.();
    wake = null;
  };
  signal.addEventListener('abort', onAbort, { once: true });
  const windowNs = BigInt(durationS) * 1_000_000_000n;
  const start = now();
  let lastSettle = start;
  let sent = 0;
  let stopped: string | null = null;
  const pending: Promise<void>[] = [];
  while (sent < args.count) {
    if (refusal.path !== null) {
      stopped = refusal.path;
      break;
    }
    if (signal.aborted) {
      stopped = 'cancelled';
      break;
    }
    const due = start + BigInt(Math.round((sent / args.rate) * 1e9));
    const ahead = due - now();
    if (ahead > 0n) await sleep(Number(ahead / 1_000_000n), signal);
    while (inFlight >= perWindow && !signal.aborted) await new Promise<void>((r) => (wake = r));
    if (signal.aborted) {
      stopped = 'cancelled';
      break;
    }
    if (now() - start >= windowNs) {
      stopped = null;
      break;
    }
    const payload = new Uint8Array(size);
    const dv = new DataView(payload.buffer);
    dv.setUint32(0, tag, true);
    dv.setUint32(4, sent, true);
    const seq = sent++;
    inFlight++;
    sentAt[seq] = now();
    pending.push(
      client.write(args.path, encodeValue(payload), conn.deadline()).then(
        () => {
          lastSettle = now();
          acknowledged++;
          ackNs.push(Number(lastSettle - sentAt[seq]));
          settled();
        },
        (err) => {
          lastSettle = now();
          if (err instanceof FwdError && !err.local) {
            refused++;
            if (tally(refusedBy, err) && refusal.path === null) refusal.path = `the node refused the path (${err.codeName})`;
          } else {
            failed++;
            tally(failedBy, err);
          }
          settled();
        },
      ),
    );
  }
  const windowElapsed = stopped === null && sent < args.count;
  signal.removeEventListener('abort', onAbort);
  await Promise.all(pending);
  // Deliveries may trail the last acknowledgement: wait for them, at most a second. Whatever has
  // not arrived then is reported as not received.
  const drainUntil = now() + 1_000_000_000n;
  while (sub && received < acknowledged && now() < drainUntil && !signal.aborted) await sleep(5, signal);
  rowDone = true;
  let clear: object | null = null;
  if (sub) {
    clear = await sub.unsubscribe(conn.deadline()).then(
      () => ({ ok: true }),
      (err) => ({ ok: false, error: err instanceof FwdError ? { codeName: err.codeName, code: err.code } : { message: String(err) } }),
    );
  }

  const elapsedS = Number(lastSettle - start) / 1e9 || Number.EPSILON;
  const msgPerS = acknowledged / elapsedS;
  const bytesPerS = (acknowledged * size) / elapsedS;
  const ack = split(ackNs, caps.warmupSamples);
  const mean = ackNs.length ? ackNs.reduce((a, b) => a + b, 0) / ackNs.length : 0;
  const row = {
    size,
    sent,
    acknowledged,
    refused,
    refusedBy,
    failed,
    failedBy,
    received: sub ? received : null,
    duplicates: sub ? duplicates : null,
    stopped: stopped ?? (windowElapsed ? `window of ${durationS} s elapsed` : null),
    elapsedS,
    msgPerS,
    bytesPerS,
    ackLatencyNs: ack,
    deliveryLatencyNs: sub ? split(deliveryNs, caps.warmupSamples) : null,
    bench: benchRow('ws-burst', size, sub ? 1 : 0, msgPerS, sub ? received / elapsedS : 0, bytesPerS, ack.steady ?? ack.warmup, mean),
  };
  return { row, stopped, clear };
}
