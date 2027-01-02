#!/usr/bin/env node
// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief `libtracer-pipe`: a stream bridge on stdio, for shell pipelines.
 *
 * - `libtracer-pipe sub <ws-url> <path> [options] | gst-launch-1.0 fdsrc ! …` writes each value
 *   delivered on `path` to stdout.
 * - `… ! fdsink | libtracer-pipe pub <ws-url> <path> [options]` writes stdin to `path`.
 *
 * Options: `--framing raw|length|timestamped` (default `length`), `--frame-bytes N` (raw pub:
 * values of exactly N bytes), `--count N` (sub: exit after N values), `--latch` (sub: the
 * current value first). The bounds are the server's: `LIBTRACER_MCP_BRIDGE_QUEUE` and
 * `LIBTRACER_MCP_MAX_FRAME_BYTES`. A line on stderr says when the subscription is in place; on
 * exit a JSON line on stderr gives the bridge's counters.
 */

import { fstatSync } from 'node:fs';
import { Socket } from 'node:net';
import { LibtracerClient } from '@avatarsd-llc/libtracer-client';
import { Bridge, FRAMINGS } from './bridge.js';
import type { Framing } from './bridge.js';
import { configFrom } from './config.js';
import { dialWs } from './dial.js';

const USAGE = 'usage: libtracer-pipe sub|pub <ws-url> <path> [--framing raw|length|timestamped] [--frame-bytes N] [--count N] [--latch]';

/** @brief Parse the arguments, or throw the usage. */
function parse(argv: string[]) {
  const [verb, url, path, ...rest] = argv;
  if ((verb !== 'sub' && verb !== 'pub') || !url || !path) throw new RangeError(USAGE);
  const o: { verb: 'sub' | 'pub'; url: string; path: string; framing: Framing; frameBytes?: number; count?: number; latch: boolean } = { verb, url, path, framing: 'length', latch: false };
  for (let i = 0; i < rest.length; i++) {
    const a = rest[i];
    const num = () => {
      const v = rest[++i];
      if (!/^[1-9][0-9]*$/.test(v ?? '')) throw new RangeError(`${a} takes a positive whole number`);
      return Number(v);
    };
    if (a === '--framing' && (FRAMINGS as readonly string[]).includes(rest[i + 1])) o.framing = rest[++i] as Framing;
    else if (a === '--frame-bytes' && verb === 'pub') o.frameBytes = num();
    else if (a === '--count' && verb === 'sub') o.count = num();
    else if (a === '--latch' && verb === 'sub') o.latch = true;
    else throw new RangeError(`unknown argument ${JSON.stringify(a)}\n${USAGE}`);
  }
  return o;
}

try {
  const o = parse(process.argv.slice(2));
  const { caps, requestTimeoutMs } = configFrom([], process.env, dialWs);
  // The link takes a delivered value as large as a bridged one, with room for its framing.
  const link = await dialWs(o.url, { ...caps, maxInboundFrameBytes: Math.max(caps.maxInboundFrameBytes, caps.maxFrameBytes + 4096) });
  const client = new LibtracerClient(link);
  const bridge = new Bridge({
    id: 'pipe',
    client,
    deadline: () => ({ signal: AbortSignal.timeout(requestTimeoutMs) }),
    path: o.path,
    direction: o.verb === 'sub' ? 'out' : 'in',
    framing: o.framing,
    frameBytes: o.framing === 'raw' ? o.frameBytes : undefined,
    queue: caps.bridgeQueue,
    maxFrameBytes: caps.maxFrameBytes,
    endpoint: o.verb === 'sub' ? 'stdout' : 'stdin',
    limit: o.count,
  });
  for (const sig of ['SIGINT', 'SIGTERM'] as const) process.once(sig, () => void bridge.close(`stopped by ${sig}`));
  if (o.verb === 'sub') {
    // A pipe or socket on fd 1 is written asynchronously, so a slow reader drops the oldest
    // instead of stalling the process; process.stdout on a pipe writes synchronously.
    const st = fstatSync(1);
    bridge.attachStream(st.isFIFO() || st.isSocket() ? new Socket({ fd: 1, readable: false, writable: true }) : process.stdout);
    await bridge.subscribe(o.latch);
    process.stderr.write(`libtracer-pipe: subscribed to ${o.path}\n`);
  } else {
    bridge.attachStream(process.stdin);
  }
  const cause = await bridge.done;
  process.stderr.write(`libtracer-pipe: ${JSON.stringify(bridge.stats())}\n`);
  await link.close();
  process.exit(['the source ended', 'the reader closed', 'count reached'].includes(cause) || cause.startsWith('stopped by') ? 0 : 1);
} catch (err) {
  process.stderr.write(`libtracer-pipe: ${err instanceof Error ? err.message : String(err)}\n`);
  process.exitCode = 2;
}
