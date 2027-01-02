// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The server's configuration: the write flag and every cap.
 *
 * Caps live here and never in tool arguments. A request over a cap is refused, not clipped.
 */

import type { ClientTransport } from '@avatarsd-llc/libtracer-client';
import { EMPTY_POLICY, loadPolicy } from './policy.js';
import type { Policy } from './policy.js';
import { policyFrom } from './stream-policy.js';
import type { StreamPolicy } from './stream-policy.js';

/** @brief A link the server dialled: the client's transport seam plus a way to close it. */
export interface DialedLink extends ClientTransport {
  /** @brief Close the link. Resolves once it is closed. */
  close(): Promise<void>;
}

/**
 * @brief Open a link to the node at `url`, holding inbound frames to `caps.maxInboundFrameBytes`.
 * The default dials WebSocket with the `ws` package; a test injects its own.
 */
export type DialFn = (url: string, caps: Caps) => Promise<DialedLink>;

/** @brief Every bound the server enforces. */
export interface Caps {
  /** @brief Open connections at once. */
  readonly maxConnections: number;
  /** @brief Open subscriptions per connection. */
  readonly maxSubscriptionsPerConnection: number;
  /** @brief Values one subscription buffers between `collect` calls; the oldest is dropped past it. */
  readonly subscriptionBuffer: number;
  /** @brief Payload bytes one subscription buffers; the oldest is dropped past it. */
  readonly subscriptionBufferBytes: number;
  /** @brief Bytes of one value's payload a result renders; the rest is cut and marked. */
  readonly maxRenderBytes: number;
  /** @brief TLVs one rendered value holds; the rest is cut and marked. */
  readonly maxRenderNodes: number;
  /** @brief Structured levels one rendered value descends; deeper ones are cut and marked. */
  readonly maxRenderDepth: number;
  /** @brief Bytes of one tool result's JSON; a larger result is cut and marked `truncated`. */
  readonly maxResultBytes: number;
  /** @brief Largest inbound WebSocket message a link accepts; a larger one closes the link. */
  readonly maxInboundFrameBytes: number;
  /** @brief `probe` / `burst`: most operations in one run (per size, for `burst`). */
  readonly maxCount: number;
  /** @brief `probe` / `burst`: largest payload in bytes. */
  readonly maxSize: number;
  /** @brief `burst`: most sizes in one sweep. */
  readonly maxSizes: number;
  /** @brief `burst`: highest total rate, in messages per second, summed over every run in progress. */
  readonly maxRate: number;
  /** @brief `probe` / `burst`: longest window per run (per size, for `burst`), in seconds. */
  readonly maxDurationS: number;
  /** @brief `probe` / `burst`: most payload bytes written and not yet answered, over every run in progress. */
  readonly maxInFlightBytes: number;
  /** @brief `probe` / `burst` runs in progress at once, over every connection. */
  readonly maxConcurrentRuns: number;
  /** @brief `probe` / `burst`: the first K samples of a run, reported apart from the rest. */
  readonly warmupSamples: number;
  /** @brief Stream bridges open at once on one connection, open or closed and not yet released. */
  readonly maxBridgesPerConnection: number;
  /** @brief Stream bridges held by the whole server. */
  readonly maxBridges: number;
  /** @brief Values one bridge holds: queued for a slow reader (out) or written and unanswered (in). */
  readonly bridgeQueue: number;
  /** @brief Payload bytes one bridge holds the same way; each bridge reserves this from {@link Caps.maxBridgeBytes}. */
  readonly bridgeQueueBytes: number;
  /** @brief Bytes every bridge of the server may hold together. */
  readonly maxBridgeBytes: number;
  /** @brief Largest value a bridge moves, in bytes; a longer length-prefixed frame closes the bridge. */
  readonly maxFrameBytes: number;
  /** @brief Launched processes running at once. */
  readonly maxLaunches: number;
  /** @brief Longest a launched process runs before its process group is killed, in seconds. */
  readonly launchTimeoutS: number;
  /** @brief Bytes of a launched process's stdout and stderr kept, each; the tail is kept. */
  readonly captureBytes: number;
}

/** @brief The whole server configuration. */
export interface ServerConfig {
  /** @brief Allow the tools that write: `write`, `subscribe`, `unsubscribe`, `probe`, `burst`. */
  readonly allowWrite: boolean;
  /**
   * @brief Per-request deadline in ms, on this server's clock: each client call is sent with an
   * `AbortSignal.timeout` of this length (the client holds no timer of its own).
   */
  readonly requestTimeoutMs: number;
  /** @brief The bounds. */
  readonly caps: Caps;
  /** @brief The operator's policy from the `--config` file: the endpoint allowlist. */
  readonly policy: Policy;
  /** @brief How a `connect` opens its link. */
  readonly dial: DialFn;
  /**
   * @brief What stream bridges and launched processes may reach. Absent: remote endpoints and
   * launching are off and no file path is allowed.
   */
  readonly stream?: StreamPolicy;
}

/** @brief The caps used when the environment names none. */
export const DEFAULT_CAPS: Caps = Object.freeze({
  maxConnections: 4,
  maxSubscriptionsPerConnection: 8,
  subscriptionBuffer: 256,
  subscriptionBufferBytes: 1 << 20,
  maxRenderBytes: 4096,
  maxRenderNodes: 4096,
  maxRenderDepth: 32,
  maxResultBytes: 1 << 18,
  maxInboundFrameBytes: 1 << 18,
  maxCount: 1000,
  maxSize: 16384,
  maxSizes: 8,
  maxRate: 1000,
  maxDurationS: 10,
  maxInFlightBytes: 65536,
  maxConcurrentRuns: 4,
  warmupSamples: 5,
  maxBridgesPerConnection: 4,
  maxBridges: 8,
  bridgeQueue: 64,
  bridgeQueueBytes: 4 << 20,
  maxBridgeBytes: 16 << 20,
  maxFrameBytes: 1 << 20,
  maxLaunches: 2,
  launchTimeoutS: 60,
  captureBytes: 16384,
});

/** @brief The environment variable that sets each cap. */
export const CAP_ENV: Readonly<Record<keyof Caps, string>> = Object.freeze({
  maxConnections: 'LIBTRACER_MCP_MAX_CONNECTIONS',
  maxSubscriptionsPerConnection: 'LIBTRACER_MCP_MAX_SUBSCRIPTIONS',
  subscriptionBuffer: 'LIBTRACER_MCP_SUBSCRIPTION_BUFFER',
  subscriptionBufferBytes: 'LIBTRACER_MCP_SUBSCRIPTION_BUFFER_BYTES',
  maxRenderBytes: 'LIBTRACER_MCP_MAX_RENDER_BYTES',
  maxRenderNodes: 'LIBTRACER_MCP_MAX_RENDER_NODES',
  maxRenderDepth: 'LIBTRACER_MCP_MAX_RENDER_DEPTH',
  maxResultBytes: 'LIBTRACER_MCP_MAX_RESULT_BYTES',
  maxInboundFrameBytes: 'LIBTRACER_MCP_MAX_INBOUND_FRAME_BYTES',
  maxCount: 'LIBTRACER_MCP_MAX_COUNT',
  maxSize: 'LIBTRACER_MCP_MAX_SIZE',
  maxSizes: 'LIBTRACER_MCP_MAX_SIZES',
  maxRate: 'LIBTRACER_MCP_MAX_RATE',
  maxDurationS: 'LIBTRACER_MCP_MAX_DURATION_S',
  maxInFlightBytes: 'LIBTRACER_MCP_MAX_IN_FLIGHT_BYTES',
  maxConcurrentRuns: 'LIBTRACER_MCP_MAX_CONCURRENT_RUNS',
  warmupSamples: 'LIBTRACER_MCP_WARMUP_SAMPLES',
  maxBridgesPerConnection: 'LIBTRACER_MCP_MAX_BRIDGES_PER_CONNECTION',
  maxBridges: 'LIBTRACER_MCP_MAX_BRIDGES',
  bridgeQueue: 'LIBTRACER_MCP_BRIDGE_QUEUE',
  bridgeQueueBytes: 'LIBTRACER_MCP_BRIDGE_QUEUE_BYTES',
  maxBridgeBytes: 'LIBTRACER_MCP_MAX_BRIDGE_BYTES',
  maxFrameBytes: 'LIBTRACER_MCP_MAX_FRAME_BYTES',
  maxLaunches: 'LIBTRACER_MCP_MAX_LAUNCHES',
  launchTimeoutS: 'LIBTRACER_MCP_LAUNCH_TIMEOUT_S',
  captureBytes: 'LIBTRACER_MCP_CAPTURE_BYTES',
});

/** @brief The caps counted in bytes: each must be at least 1 and under 2^31 (ws reads 0 as no limit). */
export const BYTE_CAPS: readonly (keyof Caps)[] = Object.freeze([
  'subscriptionBufferBytes',
  'maxRenderBytes',
  'maxResultBytes',
  'maxInboundFrameBytes',
  'maxSize',
  'maxInFlightBytes',
  'bridgeQueueBytes',
  'maxBridgeBytes',
  'maxFrameBytes',
  'captureBytes',
]);

/** @brief Highest nesting a rendering may be set to descend; the walk recurses once per level. */
export const MAX_RENDER_DEPTH_LIMIT = 256;

/**
 * @brief Refuse caps that would switch a bound off: a byte cap outside 1 ≤ value < 2^31, any other
 * count cap below 1 (`warmupSamples` may be 0), or a render depth over {@link MAX_RENDER_DEPTH_LIMIT}.
 * @throws {RangeError} naming the cap and its variable
 */
export function checkCaps(caps: Caps): void {
  for (const [key, name] of Object.entries(CAP_ENV) as [keyof Caps, string][]) {
    const v = caps[key];
    const low = key === 'warmupSamples' ? 0 : 1;
    const high = (BYTE_CAPS as readonly string[]).includes(key) ? 2 ** 31 - 1 : key === 'maxRenderDepth' ? MAX_RENDER_DEPTH_LIMIT : Number.MAX_SAFE_INTEGER;
    if (!Number.isInteger(v) || v < low || v > high) throw new RangeError(`${name}=${v} is outside ${low}..${high}`);
  }
}

/**
 * @brief Read the configuration from the command line and the environment.
 *
 * `--allow-write` (or `LIBTRACER_MCP_ALLOW_WRITE=1`) enables the writing tools. `--config <file>`
 * names the JSON policy file ({@link loadPolicy}); without it nothing is reachable. Each cap reads
 * its {@link CAP_ENV} variable, a non-negative integer; a malformed one is an error, not a default.
 * `--allow-remote` and `--allow-launch` turn on the stream policy's remote endpoints and launching
 * ({@link policyFrom}, from the same file). Both are off by default.
 *
 * @param argv the arguments after the program name
 * @param env  the environment
 * @param dial how a `connect` opens its link
 * @throws {RangeError} on an unknown argument, a malformed number or a bad config file
 */
export function configFrom(argv: readonly string[], env: NodeJS.ProcessEnv, dial: DialFn): ServerConfig {
  let allowWrite = env.LIBTRACER_MCP_ALLOW_WRITE === '1';
  let policy: Policy = EMPTY_POLICY;
  let file: string | null = null;
  let allowRemote = false;
  let allowLaunch = false;
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    if (arg === '--allow-write') allowWrite = true;
    else if (arg === '--allow-remote') allowRemote = true;
    else if (arg === '--allow-launch') allowLaunch = true;
    else if (arg === '--config' && i + 1 < argv.length) policy = loadPolicy((file = argv[++i]));
    else throw new RangeError(`unknown argument ${JSON.stringify(arg)}; the flags are --allow-write, --allow-remote, --allow-launch and --config <file>`);
  }
  const caps: Record<string, number> = { ...DEFAULT_CAPS };
  for (const [key, name] of Object.entries(CAP_ENV)) {
    const raw = env[name];
    if (raw !== undefined) caps[key] = whole(name, raw);
  }
  checkCaps(caps as unknown as Caps);
  const timeout = env.LIBTRACER_MCP_REQUEST_TIMEOUT_MS;
  return {
    allowWrite,
    requestTimeoutMs: timeout === undefined ? 10_000 : whole('LIBTRACER_MCP_REQUEST_TIMEOUT_MS', timeout),
    caps: caps as unknown as Caps,
    policy,
    dial,
    stream: policyFrom(file, policy, allowRemote, allowLaunch),
  };
}

/** @brief A non-negative integer from an environment variable, or a thrown {@link RangeError}. */
function whole(name: string, raw: string): number {
  if (!/^[0-9]+$/.test(raw)) throw new RangeError(`${name}=${JSON.stringify(raw)} is not a non-negative integer`);
  return Number(raw);
}
