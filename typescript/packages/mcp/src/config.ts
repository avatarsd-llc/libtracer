// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The server's configuration: the write flag and every cap.
 *
 * Caps live here and never in tool arguments. A request over a cap is refused, not clipped.
 */

import type { ClientTransport } from '@avatarsd-llc/libtracer-client';

/** @brief A link the server dialled: the client's transport seam plus a way to close it. */
export interface DialedLink extends ClientTransport {
  /** @brief Close the link. Resolves once it is closed. */
  close(): Promise<void>;
}

/**
 * @brief Open a link to the node at `url`. The default dials WebSocket with the `ws` package;
 * a test injects its own.
 */
export type DialFn = (url: string) => Promise<DialedLink>;

/** @brief Every bound the server enforces. */
export interface Caps {
  /** @brief Open connections at once. */
  readonly maxConnections: number;
  /** @brief Open subscriptions per connection. */
  readonly maxSubscriptionsPerConnection: number;
  /** @brief Values one subscription buffers between `collect` calls; the oldest is dropped past it. */
  readonly subscriptionBuffer: number;
  /** @brief Bytes of one value's payload a result renders; the rest is cut and marked. */
  readonly maxRenderBytes: number;
  /** @brief `probe` / `burst`: most operations in one run (per size, for `burst`). */
  readonly maxCount: number;
  /** @brief `probe` / `burst`: largest payload in bytes. */
  readonly maxSize: number;
  /** @brief `burst`: most sizes in one sweep. */
  readonly maxSizes: number;
  /** @brief `burst`: highest target rate, in messages per second. */
  readonly maxRate: number;
  /** @brief `probe` / `burst`: longest window per run (per size, for `burst`), in seconds. */
  readonly maxDurationS: number;
  /** @brief `burst`: most payload bytes written and not yet answered. */
  readonly maxInFlightBytes: number;
  /** @brief `probe` / `burst`: the first K samples of a run, reported apart from the rest. */
  readonly warmupSamples: number;
}

/** @brief The whole server configuration. */
export interface ServerConfig {
  /** @brief Allow the tools that write: `write`, `subscribe`, `unsubscribe`, `probe`, `burst`. */
  readonly allowWrite: boolean;
  /** @brief Per-request deadline the client applies, in ms. */
  readonly requestTimeoutMs: number;
  /** @brief The bounds. */
  readonly caps: Caps;
  /** @brief How a `connect` opens its link. */
  readonly dial: DialFn;
}

/** @brief The caps used when the environment names none. */
export const DEFAULT_CAPS: Caps = Object.freeze({
  maxConnections: 4,
  maxSubscriptionsPerConnection: 8,
  subscriptionBuffer: 256,
  maxRenderBytes: 4096,
  maxCount: 1000,
  maxSize: 16384,
  maxSizes: 8,
  maxRate: 1000,
  maxDurationS: 10,
  maxInFlightBytes: 65536,
  warmupSamples: 5,
});

/** @brief The environment variable that sets each cap. */
export const CAP_ENV: Readonly<Record<keyof Caps, string>> = Object.freeze({
  maxConnections: 'LIBTRACER_MCP_MAX_CONNECTIONS',
  maxSubscriptionsPerConnection: 'LIBTRACER_MCP_MAX_SUBSCRIPTIONS',
  subscriptionBuffer: 'LIBTRACER_MCP_SUBSCRIPTION_BUFFER',
  maxRenderBytes: 'LIBTRACER_MCP_MAX_RENDER_BYTES',
  maxCount: 'LIBTRACER_MCP_MAX_COUNT',
  maxSize: 'LIBTRACER_MCP_MAX_SIZE',
  maxSizes: 'LIBTRACER_MCP_MAX_SIZES',
  maxRate: 'LIBTRACER_MCP_MAX_RATE',
  maxDurationS: 'LIBTRACER_MCP_MAX_DURATION_S',
  maxInFlightBytes: 'LIBTRACER_MCP_MAX_IN_FLIGHT_BYTES',
  warmupSamples: 'LIBTRACER_MCP_WARMUP_SAMPLES',
});

/**
 * @brief Read the configuration from the command line and the environment.
 *
 * `--allow-write` (or `LIBTRACER_MCP_ALLOW_WRITE=1`) enables the writing tools. Each cap reads
 * its {@link CAP_ENV} variable, a non-negative integer; a malformed one is an error, not a default.
 *
 * @param argv the arguments after the program name
 * @param env  the environment
 * @param dial how a `connect` opens its link
 * @throws {RangeError} on an unknown argument or a malformed number
 */
export function configFrom(argv: readonly string[], env: NodeJS.ProcessEnv, dial: DialFn): ServerConfig {
  let allowWrite = env.LIBTRACER_MCP_ALLOW_WRITE === '1';
  for (const arg of argv) {
    if (arg === '--allow-write') allowWrite = true;
    else throw new RangeError(`unknown argument ${JSON.stringify(arg)}; the only flag is --allow-write`);
  }
  const caps: Record<string, number> = { ...DEFAULT_CAPS };
  for (const [key, name] of Object.entries(CAP_ENV)) {
    const raw = env[name];
    if (raw !== undefined) caps[key] = whole(name, raw);
  }
  const timeout = env.LIBTRACER_MCP_REQUEST_TIMEOUT_MS;
  return {
    allowWrite,
    requestTimeoutMs: timeout === undefined ? 10_000 : whole('LIBTRACER_MCP_REQUEST_TIMEOUT_MS', timeout),
    caps: caps as unknown as Caps,
    dial,
  };
}

/** @brief A non-negative integer from an environment variable, or a thrown {@link RangeError}. */
function whole(name: string, raw: string): number {
  if (!/^[0-9]+$/.test(raw)) throw new RangeError(`${name}=${JSON.stringify(raw)} is not a non-negative integer`);
  return Number(raw);
}
