// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief libtracer-mcp against the in-memory stand-in node (#3687): the tool set, the write flag,
 * the caps, bounded subscriptions, burst/probe accounting and independent named connections.
 * Runs with no C++ build; `interop.test.mjs` drives the same tools against the C++ host node.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { standInNode } from '../../../examples/stand-in-node.mjs';
import { LibtracerMcpServer, DEFAULT_CAPS, DropOldest, configFrom } from '../dist/index.js';

const TOOL_NAMES = ['connect', 'list', 'read', 'write', 'subscribe', 'unsubscribe', 'collect', 'describe', 'stats', 'probe', 'burst'];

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

/** @brief A server over stand-in nodes, one per URL; `links` holds each dialled link by URL. */
function harness({ allowWrite = false, caps = {} } = {}) {
  const nodes = new Map();
  const links = new Map();
  const dial = async (url) => {
    if (!nodes.has(url)) nodes.set(url, standInNode());
    const l = link(nodes.get(url));
    links.set(url, l);
    return l;
  };
  const server = new LibtracerMcpServer({ allowWrite, requestTimeoutMs: 2000, caps: { ...DEFAULT_CAPS, ...caps }, dial });
  let id = 0;
  const call = async (name, args = {}) => {
    const r = await server.handle({ jsonrpc: '2.0', id: ++id, method: 'tools/call', params: { name, arguments: args } });
    return { isError: r.result.isError, body: r.result.structuredContent };
  };
  return { server, call, links };
}

test('initialize and tools/list name the eleven tools', async () => {
  const { server } = harness();
  const init = await server.handle({ jsonrpc: '2.0', id: 1, method: 'initialize', params: { protocolVersion: '2025-06-18' } });
  assert.equal(init.result.protocolVersion, '2025-06-18');
  assert.equal(init.result.serverInfo.name, 'libtracer-mcp');
  const list = await server.handle({ jsonrpc: '2.0', id: 2, method: 'tools/list' });
  assert.deepEqual(list.result.tools.map((t) => t.name), TOOL_NAMES);
  for (const t of list.result.tools) assert.equal(t.inputSchema.type, 'object', t.name);
  const unknown = await server.handle({ jsonrpc: '2.0', id: 3, method: 'no/such' });
  assert.equal(unknown.error.code, -32601);
  assert.equal(await server.handle({ jsonrpc: '2.0', method: 'notifications/initialized' }), null);
});

test('read-only by default: every writing tool is refused by the server, reads still work', async () => {
  const { call } = harness();
  assert.equal((await call('connect', { name: 'a', url: 'ws://node-a' })).isError, false);
  for (const [tool, args] of [
    ['write', { path: '/sensor/temp', type: 'u8', value: 1 }],
    ['subscribe', { path: '/sensor/temp' }],
    ['unsubscribe', { subscription: 's1' }],
    ['probe', { path: '/sensor/temp', count: 1, size: 1 }],
    ['burst', { path: '/sensor/temp', count: 1, sizes: [16], rate: 10 }],
  ]) {
    const r = await call(tool, { connection: 'a', ...args });
    assert.equal(r.isError, true, tool);
    assert.equal(r.body.error.source, 'server', tool);
    assert.match(r.body.error.message, /--allow-write/, tool);
  }
  // A read the node refuses comes back as the node sent it.
  const miss = await call('read', { connection: 'a', path: '/nothing/here' });
  assert.equal(miss.isError, true);
  assert.deepEqual([miss.body.error.source, miss.body.error.codeName, miss.body.error.code], ['node', 'NOT_FOUND', 0x20]);
});

test('write is typed, reads back, and refuses a value that does not fit', async () => {
  const { call } = harness({ allowWrite: true });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const w = await call('write', { connection: 'a', path: '/sensor/temp', type: 'u32', value: 0x1234abcd });
  assert.equal(w.isError, false);
  assert.equal(w.body.bytes, 4);
  const r = await call('read', { connection: 'a', path: '/sensor/temp' });
  assert.equal(r.body.value.type, 'VALUE');
  assert.equal(r.body.value.hex, 'cdab3412');
  const bad = await call('write', { connection: 'a', path: '/sensor/temp', type: 'u8', value: 256 });
  assert.equal(bad.isError, true);
  assert.equal(bad.body.error.source, 'server');
  const untyped = await call('write', { connection: 'a', path: '/sensor/temp', value: 1 });
  assert.equal(untyped.isError, true, 'no type, and the stand-in has no :schema document to take it from');
  assert.match(untyped.body.error.message, /declares no write type/);
});

test('a subscription buffers a fixed count, drops the oldest, counts it, and clears', async () => {
  const { call } = harness({ allowWrite: true, caps: { subscriptionBuffer: 2 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await call('subscribe', { connection: 'a', path: '/sensor/temp' });
  assert.equal(sub.isError, false);
  const id = sub.body.subscription;
  for (const v of [1, 2, 3]) await call('write', { connection: 'a', path: '/sensor/temp', type: 'u8', value: v });
  const got = await call('collect', { connection: 'a', subscription: id });
  assert.deepEqual(got.body.values.map((v) => v.value.hex), ['02', '03']);
  assert.equal(got.body.dropped, 1);
  assert.equal(got.body.receivedTotal, 3);
  assert.equal((await call('collect', { connection: 'a', subscription: id })).body.dropped, 0, 'reset by collect');
  assert.equal((await call('unsubscribe', { connection: 'a', subscription: id })).isError, false);
  assert.equal((await call('collect', { connection: 'a', subscription: id })).isError, true);
});

test('caps refuse, never clip', async () => {
  const { call } = harness({ allowWrite: true, caps: { maxConnections: 1, maxSubscriptionsPerConnection: 1, maxCount: 10, maxRate: 100 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const second = await call('connect', { name: 'b', url: 'ws://node-b' });
  assert.equal(second.isError, true);
  assert.match(second.body.error.message, /LIBTRACER_MCP_MAX_CONNECTIONS/);
  assert.equal((await call('subscribe', { connection: 'a', path: '/sensor/temp' })).isError, false);
  assert.match((await call('subscribe', { connection: 'a', path: '/sensor/temp' })).body.error.message, /LIBTRACER_MCP_MAX_SUBSCRIPTIONS/);
  for (const args of [
    { count: 11, sizes: [16], rate: 10 },
    { count: 1, sizes: [4], rate: 10 },
    { count: 1, sizes: [DEFAULT_CAPS.maxSize + 1], rate: 10 },
    { count: 1, sizes: [16], rate: 101 },
    { count: 1, sizes: [16], rate: 10, durationS: DEFAULT_CAPS.maxDurationS + 1 },
  ]) {
    const r = await call('burst', { connection: 'a', path: '/sensor/temp', ...args });
    assert.equal(r.isError, true, JSON.stringify(args));
    assert.equal(r.body.error.source, 'server', JSON.stringify(args));
  }
  assert.equal((await call('probe', { connection: 'a', path: '/sensor/temp', count: 11, size: 1 })).isError, true);
  assert.equal((await call('connect', { name: 'c', url: 'ws://u:p@node-c' })).body.error.message, 'url must not carry credentials');
});

test('burst without a rate is refused by the server, and nothing is written', async () => {
  const { call } = harness({ allowWrite: true });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const r = await call('burst', { connection: 'a', path: '/fresh', count: 5, sizes: [16] });
  assert.equal(r.isError, true);
  assert.equal(r.body.error.source, 'server');
  assert.match(r.body.error.message, /rate is required.*LIBTRACER_MCP_MAX_RATE/);
  const read = await call('read', { connection: 'a', path: '/fresh' });
  assert.equal(read.body.error.codeName, 'NOT_FOUND', 'no write reached the node');
  for (const rate of [0, 1.5, -1]) {
    const bad = await call('burst', { connection: 'a', path: '/fresh', count: 5, sizes: [16], rate });
    assert.equal(bad.body.error.source, 'server', `rate ${rate}`);
  }
});

test('probe and a three-size burst: counts add up, warm-up reported apart', async () => {
  const { call } = harness({ allowWrite: true });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const p = await call('probe', { connection: 'a', path: '/sensor/temp', count: 12, size: 16 });
  assert.equal(p.isError, false);
  assert.equal(p.body.succeeded, 12);
  assert.equal(p.body.latencyNs.warmup.n, DEFAULT_CAPS.warmupSamples);
  assert.equal(p.body.latencyNs.steady.n, 12 - DEFAULT_CAPS.warmupSamples);
  assert.match(p.body.clock, /monotonic/);
  const b = await call('burst', { connection: 'a', path: '/sensor/temp', count: 20, sizes: [16, 64, 1024], rate: 1000, returnPath: '/sensor/temp' });
  assert.equal(b.isError, false, JSON.stringify(b.body));
  assert.deepEqual(b.body.rows.map((r) => r.size), [16, 64, 1024]);
  for (const r of b.body.rows) {
    assert.equal(r.sent, r.acknowledged + r.refused + r.failed);
    assert.equal(r.sent, 20);
    assert.equal(r.received, r.acknowledged, 'every acknowledged write was delivered back');
    assert.match(r.bench, /^RESULT\tlibtracer-mcp\tws-burst\t/);
  }
});

test('named connections are independent: dropping one leaves the other working', async () => {
  const { call, links } = harness({ allowWrite: true });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  await call('connect', { name: 'b', url: 'ws://node-b' });
  await call('write', { connection: 'a', path: '/v', type: 'u8', value: 1 });
  await call('write', { connection: 'b', path: '/v', type: 'u8', value: 2 });
  assert.equal((await call('subscribe', { connection: 'a', path: '/v' })).isError, false);
  links.get('ws://node-a').drop();
  const a = await call('read', { connection: 'a', path: '/v' });
  assert.equal(a.isError, true);
  assert.match(a.body.error.message, /no open connection/);
  const b = await call('read', { connection: 'b', path: '/v' });
  assert.equal(b.body.value.hex, '02', 'the other connection reads its own node');
  assert.equal((await call('connect', { name: 'a', url: 'ws://node-a' })).isError, false, 'the name can be reused');
});

test('DropOldest keeps the newest values and counts what it dropped', () => {
  const buf = new DropOldest(3);
  for (let i = 0; i < 5; i++) buf.push({ value: Uint8Array.of(i), tlv: null, atNs: 0n });
  assert.deepEqual(buf.take().map((r) => r.value[0]), [2, 3, 4]);
  assert.equal(buf.droppedTotal, 2);
  assert.equal(buf.dropped, 0);
});

test('configFrom reads the flag and the caps, and refuses what it cannot parse', () => {
  const dial = async () => {
    throw new Error('unused');
  };
  const c = configFrom(['--allow-write'], { LIBTRACER_MCP_MAX_COUNT: '7' }, dial);
  assert.equal(c.allowWrite, true);
  assert.equal(c.caps.maxCount, 7);
  assert.equal(configFrom([], {}, dial).allowWrite, false);
  assert.throws(() => configFrom([], { LIBTRACER_MCP_MAX_COUNT: 'lots' }, dial), RangeError);
  assert.throws(() => configFrom(['--psk=secret'], {}, dial), RangeError);
});

test('the bin speaks newline-delimited JSON-RPC on stdio', async () => {
  const child = spawn(process.execPath, [new URL('../dist/cli.js', import.meta.url).pathname], { stdio: ['pipe', 'pipe', 'inherit'] });
  const lines = [];
  let buf = '';
  child.stdout.setEncoding('utf8');
  const two = new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('no two replies within 5 s')), 5000);
    child.stdout.on('data', (d) => {
      buf += d;
      let nl;
      while ((nl = buf.indexOf('\n')) !== -1) {
        lines.push(JSON.parse(buf.slice(0, nl)));
        buf = buf.slice(nl + 1);
      }
      if (lines.length >= 2) {
        clearTimeout(timer);
        resolve();
      }
    });
  });
  child.stdin.write(JSON.stringify({ jsonrpc: '2.0', id: 1, method: 'initialize', params: {} }) + '\n');
  child.stdin.write(JSON.stringify({ jsonrpc: '2.0', id: 2, method: 'tools/list' }) + '\n');
  await two;
  child.stdin.end();
  await new Promise((r) => child.once('exit', r));
  const byId = Object.fromEntries(lines.map((l) => [l.id, l]));
  assert.match(byId[1].result.instructions, /Read-only/);
  assert.equal(byId[2].result.tools.length, TOOL_NAMES.length);
});
