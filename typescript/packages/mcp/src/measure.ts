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
import type { LibtracerClient, Subscription } from '@avatarsd-llc/libtracer-client';
import type { Caps } from './config.js';
import { CapError } from './connections.js';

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

/** @brief Resolve after @p ms. */
const sleep = (ms: number): Promise<void> => new Promise((r) => setTimeout(r, ms));

/** @brief Tally of failed operations by cause: a node's code name, or `client: <message>`. */
type Failures = Record<string, number>;

/** @brief Count @p err into @p into; return whether it refused the path itself. */
function tally(into: Failures, err: unknown): boolean {
  const key = err instanceof FwdError ? err.codeName : `client: ${err instanceof Error ? err.message : String(err)}`;
  into[key] = (into[key] ?? 0) + 1;
  return err instanceof FwdError && PATH_REFUSALS.has(err.code);
}

/** @brief Refuse when @p value is over @p cap: never clip. */
function capped(what: string, value: number, cap: number, env: string): void {
  if (!Number.isInteger(value) || value < 1) throw new CapError(`${what} must be a positive integer`);
  if (value > cap) throw new CapError(`${what} ${value} is over the server cap ${cap} (${env})`);
}

/** @brief A `probe` request. */
export interface ProbeArgs {
  /** @brief The vertex path. */
  path: string;
  /** @brief Operations, one at a time. */
  count: number;
  /** @brief Payload bytes per write (ignored for reads). */
  size: number;
  /** @brief Acknowledged writes (default) or reads. */
  mode?: 'write' | 'read';
}

/**
 * @brief N acknowledged writes (or reads) of S bytes, one at a time.
 * @throws {CapError} when the request is over a cap
 */
export async function probe(client: LibtracerClient, caps: Caps, args: ProbeArgs): Promise<object> {
  const mode = args.mode ?? 'write';
  capped('count', args.count, caps.maxCount, 'LIBTRACER_MCP_MAX_COUNT');
  if (mode === 'write') capped('size', args.size, Math.min(caps.maxSize, caps.maxInFlightBytes), 'LIBTRACER_MCP_MAX_SIZE / LIBTRACER_MCP_MAX_IN_FLIGHT_BYTES');
  const value = encodeValue(new Uint8Array(mode === 'write' ? args.size : 0));
  const windowNs = BigInt(caps.maxDurationS) * 1_000_000_000n;
  const samples: number[] = [];
  const failures: Failures = {};
  let attempted = 0;
  let stopped: string | null = null;
  const start = now();
  while (attempted < args.count) {
    if (now() - start >= windowNs) {
      stopped = `window of ${caps.maxDurationS} s (LIBTRACER_MCP_MAX_DURATION_S) elapsed`;
      break;
    }
    attempted++;
    const t0 = now();
    try {
      if (mode === 'write') await client.write(args.path, value);
      else await client.read(args.path);
      samples.push(Number(now() - t0));
    } catch (err) {
      if (tally(failures, err)) {
        stopped = `the node refused the path (${err instanceof FwdError ? err.codeName : 'error'})`;
        break;
      }
    }
  }
  return {
    path: args.path,
    mode,
    size: mode === 'write' ? args.size : null,
    requested: args.count,
    attempted,
    succeeded: samples.length,
    failures,
    stopped,
    clock: CLOCK,
    span: SPAN,
    latencyNs: split(samples, caps.warmupSamples),
  };
}

/** @brief A `burst` request. */
export interface BurstArgs {
  /** @brief The vertex path written. */
  path: string;
  /** @brief Writes per size. */
  count: number;
  /** @brief Payload sizes in bytes, one row each, at least 8 (the run tag and sequence number). */
  sizes: number[];
  /** @brief Target rate in whole messages per second, at most the server's rate cap. Required. */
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
 * Each row satisfies `sent = acknowledged + refused + failed`: `refused` counts the node's ERROR
 * replies (BACKPRESSURE among them, never retried), `failed` the writes that got no reply (a local
 * deadline or the link going down).
 *
 * @throws {CapError} when the request is over a cap
 */
export async function burst(client: LibtracerClient, caps: Caps, args: BurstArgs): Promise<object> {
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

  const rows: object[] = [];
  let stoppedRun: string | null = null;
  for (const size of args.sizes) {
    if (stoppedRun !== null) break;
    const row = await burstOne(client, caps, args, size, durationS);
    rows.push(row.row);
    stoppedRun = row.pathRefused;
  }
  return {
    path: args.path,
    returnPath: args.returnPath ?? null,
    rate: args.rate,
    durationS,
    inFlightCapBytes: caps.maxInFlightBytes,
    clock: CLOCK,
    span: SPAN,
    deliverySpan: args.returnPath ? 'write request encode on this host -> delivery callback on this host' : null,
    stopped: stoppedRun,
    rows,
  };
}

/** @brief One size's row of a burst; `pathRefused` is set when the node refused the path. */
async function burstOne(
  client: LibtracerClient,
  caps: Caps,
  args: BurstArgs,
  size: number,
  durationS: number,
): Promise<{ row: object; pathRefused: string | null }> {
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
  // A holder, not a `let`: the write callbacks set it, and the loop reads it between writes.
  const refusal: { path: string | null } = { path: null };
  let sub: Subscription | null = null;
  if (args.returnPath) {
    sub = await client.subscribe(args.returnPath, (value) => {
      if (value.length < 8) return;
      const dv = new DataView(value.buffer, value.byteOffset, value.byteLength);
      if (dv.getUint32(0, true) !== tag) return;
      const seq = dv.getUint32(4, true);
      const t0 = sentAt[seq];
      if (t0 === undefined) return;
      received++;
      deliveryNs.push(Number(now() - t0));
    });
  }

  const perWindow = Math.max(1, Math.floor(caps.maxInFlightBytes / size));
  let inFlight = 0;
  let wake: (() => void) | null = null;
  const settled = () => {
    inFlight--;
    wake?.();
    wake = null;
  };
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
    const due = start + BigInt(Math.round((sent / args.rate) * 1e9));
    const ahead = due - now();
    if (ahead > 0n) await sleep(Number(ahead / 1_000_000n));
    while (inFlight >= perWindow) await new Promise<void>((r) => (wake = r));
    if (now() - start >= windowNs) {
      stopped = `window of ${durationS} s elapsed`;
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
      client.write(args.path, encodeValue(payload)).then(
        () => {
          lastSettle = now();
          acknowledged++;
          ackNs.push(Number(lastSettle - sentAt[seq]));
          settled();
        },
        (err) => {
          lastSettle = now();
          if (err instanceof FwdError) {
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
  await Promise.all(pending);
  // Deliveries may trail the last acknowledgement: wait for them, at most a second and never past
  // the window. Whatever has not arrived then is reported as not received.
  const drainUntil = now() + 1_000_000_000n;
  while (sub && received < acknowledged && now() < drainUntil && now() - start < windowNs + 1_000_000_000n) await sleep(5);
  if (sub) await sub.unsubscribe().catch(() => undefined);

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
    stopped,
    elapsedS,
    msgPerS,
    bytesPerS,
    ackLatencyNs: ack,
    deliveryLatencyNs: sub ? split(deliveryNs, caps.warmupSamples) : null,
    bench: benchRow('ws-burst', size, sub ? 1 : 0, msgPerS, sub ? received / elapsedS : 0, bytesPerS, ack.steady ?? ack.warmup, mean),
  };
  return { row, pathRefused: refusal.path };
}
