// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The operator's policy: which endpoints the server may reach, read from the JSON file
 * given with `--config <file>`.
 *
 * One allowlist and one check serve every module that opens something: `connect` here, and any
 * module that registers more tools. The file is validated strictly: a key this server does not
 * know is refused at start, so a misspelt security setting fails loudly instead of being
 * ignored. A module that adds keys extends {@link CONFIG_KEYS}.
 */

import { readFileSync } from 'node:fs';
import { BlockList, isIP } from 'node:net';
import { CapError } from './errors.js';

/** @brief What the config file allows. */
export interface Policy {
  /**
   * @brief Hosts the server may reach: exact host names (compared case-insensitively, never
   * resolved), IPv4 or IPv6 addresses, and CIDR blocks such as `10.0.0.0/8`. Any port on a listed
   * host is allowed. Empty means nothing is reachable.
   */
  readonly allowedEndpoints: readonly string[];
}

/** @brief The policy when no config file is given: nothing is reachable. */
export const EMPTY_POLICY: Policy = Object.freeze({ allowedEndpoints: Object.freeze([]) });

/** @brief The top-level config-file keys this server reads. Any other key is refused. */
export const CONFIG_KEYS: Set<string> = new Set(['allowedEndpoints']);

/**
 * @brief Parse a config-file body into a {@link Policy}.
 * @param text the file's JSON text
 * @param from where it came from, for messages
 * @throws {RangeError} on malformed JSON, an unknown key, or a malformed entry
 */
export function parsePolicy(text: string, from: string): Policy {
  let json: unknown;
  try {
    json = JSON.parse(text);
  } catch (err) {
    throw new RangeError(`${from}: not JSON (${(err as Error).message})`);
  }
  if (json === null || typeof json !== 'object' || Array.isArray(json)) throw new RangeError(`${from}: the config is a JSON object`);
  for (const key of Object.keys(json)) {
    if (!CONFIG_KEYS.has(key)) throw new RangeError(`${from}: unknown key ${JSON.stringify(key)} (known: ${[...CONFIG_KEYS].join(', ')})`);
  }
  const list = (json as Record<string, unknown>).allowedEndpoints ?? [];
  if (!Array.isArray(list) || !list.every((e) => typeof e === 'string' && e.length > 0)) {
    throw new RangeError(`${from}: allowedEndpoints is a list of host names, addresses or CIDR blocks`);
  }
  for (const entry of list as string[]) entryMatcher(entry, from);
  return Object.freeze({ allowedEndpoints: Object.freeze([...(list as string[])]) });
}

/** @brief Read and parse the config file at @p path. */
export function loadPolicy(path: string): Policy {
  return parsePolicy(readFileSync(path, 'utf8'), path);
}

/** @brief One allowlist entry as a test of a normalized host. */
function entryMatcher(entry: string, from: string): (host: string) => boolean {
  const slash = entry.indexOf('/');
  if (slash !== -1) {
    const net = entry.slice(0, slash);
    const prefix = entry.slice(slash + 1);
    const bits = Number(prefix);
    const family = isIP(net);
    // Digits only: Number('') is 0, so an empty prefix would otherwise read as /0, every address.
    if (family === 0 || !/^[0-9]{1,3}$/.test(prefix) || bits > (family === 4 ? 32 : 128)) {
      throw new RangeError(`${from}: ${JSON.stringify(entry)} is not a CIDR block`);
    }
    const block = new BlockList();
    block.addSubnet(net, bits, family === 4 ? 'ipv4' : 'ipv6');
    return (host) => {
      const f = isIP(host);
      return f !== 0 && block.check(host, f === 4 ? 'ipv4' : 'ipv6');
    };
  }
  const want = normalizeHost(entry);
  if (isIP(want) !== 0) {
    const block = new BlockList();
    block.addAddress(want, isIP(want) === 4 ? 'ipv4' : 'ipv6');
    return (host) => {
      const f = isIP(host);
      return f !== 0 && block.check(host, f === 4 ? 'ipv4' : 'ipv6');
    };
  }
  return (host) => host === want;
}

/** @brief A host as compared: lowercase, IPv6 brackets removed. */
function normalizeHost(host: string): string {
  const h = host.toLowerCase();
  return h.startsWith('[') && h.endsWith(']') ? h.slice(1, -1) : h;
}

/** @brief Whether @p host (normalized) is a loopback address or `localhost`. */
function isLoopback(host: string): boolean {
  if (host === 'localhost') return true;
  const f = isIP(host);
  if (f === 4) return host.startsWith('127.');
  if (f === 6) return host === '::1';
  return false;
}

/**
 * @brief Refuse @p host unless the policy allows it.
 * @param policy       the operator's policy
 * @param host         a host name or address (IPv6 with or without brackets)
 * @param loopbackFree whether a loopback host passes without being listed
 * @param what         what is being opened, for the message
 * @throws {CapError} when the host is not allowed
 */
export function checkHost(policy: Policy, host: string, loopbackFree: boolean, what: string): void {
  const h = normalizeHost(host);
  if (loopbackFree && isLoopback(h)) return;
  if (policy.allowedEndpoints.some((e) => entryMatcher(e, 'policy')(h))) return;
  throw new CapError(`${what}: host ${JSON.stringify(host)} is not in allowedEndpoints (the --config file)`);
}
