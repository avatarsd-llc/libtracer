// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/** @brief Shared helpers for the stream-bridge tests (#3691): a server over stand-in nodes, with the stream tools. */

import { mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { standInNode } from '../../../examples/stand-in-node.mjs';
import { LibtracerMcpServer, DEFAULT_CAPS, loadPolicy, policyFrom, registerStreamTools } from '../dist/index.js';

/** @brief A fresh empty folder. */
export function tempDir(tag = 'lt') {
  return mkdtempSync(join(tmpdir(), `${tag}-`));
}

/** @brief The stand-in nodes' hosts, always listed so `connect` reaches them. */
export const STAND_IN_HOSTS = ['node-a', 'node-b'];

/**
 * @brief The stream policy for @p obj, read back through a config file as the server would: the
 * endpoint policy by `loadPolicy`, then the stream keys. The stand-in hosts are added to
 * `allowedEndpoints`; loopback is never added.
 */
export function policy(obj, { remote = false, launch = false } = {}) {
  const f = join(tempDir('lt-policy'), 'policy.json');
  writeFileSync(f, JSON.stringify({ ...obj, allowedEndpoints: [...STAND_IN_HOSTS, ...(obj.allowedEndpoints ?? [])] }));
  return policyFrom(f, loadPolicy(f), remote, launch);
}

/** @brief A dialable link to @p node whose drop() takes it down as a closed socket would. */
function link(node) {
  const lb = node.loopback();
  let onClose = null;
  let down = false;
  return {
    send: (f) => {
      if (!down) lb.send(f);
    },
    onFrame: (r) => lb.onFrame(r),
    onClose: (h) => (onClose = h),
    close: async () => undefined,
    drop() {
      down = true;
      onClose?.(new Error('dropped by the test'));
    },
  };
}

/**
 * @brief A server over stand-in nodes (one per URL) with the stream tools. `call` returns
 * `{ isError, body }`; `lines` collects the launch log; `links` holds each dialled link by URL.
 */
export function harness({ allowWrite = true, caps = {}, stream, dial } = {}) {
  const nodes = new Map();
  const links = new Map();
  dial ??= async (url) => {
    if (!nodes.has(url)) nodes.set(url, standInNode());
    const l = link(nodes.get(url));
    links.set(url, l);
    return l;
  };
  stream ??= policy({});
  const server = new LibtracerMcpServer({ allowWrite, requestTimeoutMs: 3000, caps: { ...DEFAULT_CAPS, ...caps }, policy: stream.endpoints, dial, stream });
  const lines = [];
  const hub = registerStreamTools(server, (l) => lines.push(l));
  let id = 0;
  const call = async (name, args = {}) => {
    const r = await server.handle({ jsonrpc: '2.0', id: ++id, method: 'tools/call', params: { name, arguments: args } });
    return { isError: r.result.isError, body: r.result.structuredContent };
  };
  return { server, call, links, hub, lines };
}

/** @brief Resolve with fn()'s first truthy value, polling; reject after @p ms. */
export async function until(fn, ms = 5000, what = 'a condition') {
  const end = Date.now() + ms;
  for (;;) {
    const v = await fn();
    if (v) return v;
    if (Date.now() > end) throw new Error(`timed out waiting for ${what}`);
    await new Promise((r) => setTimeout(r, 10));
  }
}

/** @brief The complete length-prefixed frames at the front of @p buf. */
export function lengthFrames(buf, header = 4) {
  const out = [];
  let at = 0;
  while (at + header <= buf.length) {
    const n = buf.readUInt32LE(at);
    if (at + header + n > buf.length) break;
    out.push({ header: buf.subarray(at, at + header), payload: buf.subarray(at + header, at + header + n) });
    at += header + n;
  }
  return out;
}

/** @brief One length-prefixed frame of @p payload. */
export function frame(payload) {
  const h = Buffer.alloc(4);
  h.writeUInt32LE(payload.length, 0);
  return Buffer.concat([h, payload]);
}

/** @brief Whether process @p pid is gone: no such process, or a zombie no one has reaped (a container's pid 1 may not). */
export function gone(pid) {
  try {
    const stat = readFileSync(`/proc/${pid}/stat`, 'utf8');
    return /^[ZX]/.test(stat.slice(stat.lastIndexOf(')') + 2));
  } catch {
    return true;
  }
}

/** @brief Resolve with run @p run's status once it exited and everything it wrote was read. */
export function finished(call, run, ms = 10000) {
  return until(async () => {
    const s = (await call('run_status', { run })).body;
    return !s.running && s.drained && s;
  }, ms, `run ${run} to finish`);
}
