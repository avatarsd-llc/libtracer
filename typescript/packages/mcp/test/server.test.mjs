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
import { writeFileSync, mkdtempSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { LibtracerMcpServer, DEFAULT_CAPS, DropOldest, configFrom, checkHost, parsePolicy, retain, renderTlv } from '../dist/index.js';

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
function harness({ allowWrite = false, caps = {}, allowed = ['node-a', 'node-b', 'node-c', 'node-d', 'node-e'], dialDelayMs = 0, requestTimeoutMs = 2000 } = {}) {
  const nodes = new Map();
  const links = new Map();
  const dialled = [];
  const dial = async (url) => {
    dialled.push(url);
    if (dialDelayMs) await new Promise((r) => setTimeout(r, dialDelayMs));
    if (!nodes.has(url)) nodes.set(url, standInNode());
    const l = link(nodes.get(url));
    links.set(url, l);
    return l;
  };
  const config = { allowWrite, requestTimeoutMs, caps: { ...DEFAULT_CAPS, ...caps }, policy: { allowedEndpoints: allowed }, dial };
  const server = new LibtracerMcpServer(config);
  let id = 0;
  const call = async (name, args = {}, signal) => {
    const r = await server.handle({ jsonrpc: '2.0', id: ++id, method: 'tools/call', params: { name, arguments: args } }, signal);
    return { isError: r.result.isError, body: r.result.structuredContent };
  };
  return { server, call, links, dialled };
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
    ['probe', { path: '/sensor/temp', count: 1, size: 1, rate: 10 }],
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
  assert.equal((await call('probe', { connection: 'a', path: '/sensor/temp', count: 11, size: 1, rate: 10 })).isError, true);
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
  const p = await call('probe', { connection: 'a', path: '/sensor/temp', count: 12, size: 16, rate: 1000 });
  assert.equal(p.isError, false);
  assert.equal(p.body.succeeded, 12);
  assert.equal(p.body.latencyNs.warmup.n, DEFAULT_CAPS.warmupSamples);
  assert.equal(p.body.latencyNs.steady.n, 12 - DEFAULT_CAPS.warmupSamples);
  assert.match(p.body.clock, /monotonic/);
  const b = await call('burst', { connection: 'a', path: '/sensor/temp', count: 20, sizes: [16, 64, 1024], rate: 1000, returnPath: '/sensor/temp' });
  assert.equal(b.isError, false, JSON.stringify(b.body));
  assert.deepEqual(b.body.rows.map((r) => r.size), [16, 64, 1024]);
  assert.deepEqual(b.body.returnPathClear, { ok: true });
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
  const buf = new DropOldest(3, 1024);
  for (let i = 0; i < 5; i++) buf.push({ rendered: { type: 'VALUE', hex: String(i) }, bytes: 10, atNs: 0n });
  assert.deepEqual(buf.take().values.map((r) => r.rendered.hex), ['2', '3', '4']);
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
  assert.deepEqual(configFrom([], {}, dial).policy.allowedEndpoints, [], 'no --config: nothing is reachable');
  const dir = mkdtempSync(join(tmpdir(), 'mcp-'));
  writeFileSync(join(dir, 'ok.json'), JSON.stringify({ allowedEndpoints: ['10.0.0.0/8', 'bench.local'] }));
  assert.deepEqual(configFrom(['--config', join(dir, 'ok.json')], {}, dial).policy.allowedEndpoints, ['10.0.0.0/8', 'bench.local']);
  writeFileSync(join(dir, 'typo.json'), JSON.stringify({ allowedEndpoint: ['10.0.0.1'] }));
  assert.throws(() => configFrom(['--config', join(dir, 'typo.json')], {}, dial), /unknown key "allowedEndpoint"/);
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
  assert.equal(byId[2].result.tools.length, TOOL_NAMES.length + 6, 'the bin also registers the six stream tools (#3691)');
});

test('connect dials only allowlisted hosts: names, addresses and CIDR blocks; loopback is not free', async () => {
  const { call, dialled } = harness({ allowed: ['node-a', '10.0.0.0/8', '192.0.2.7', '::1'] });
  assert.equal((await call('connect', { name: 'a', url: 'ws://node-a:9000' })).isError, false, 'a listed name');
  assert.equal((await call('connect', { name: 'b', url: 'ws://10.20.30.40:9000' })).isError, false, 'inside a listed CIDR');
  assert.equal((await call('connect', { name: 'c', url: 'ws://192.0.2.7' })).isError, false, 'a listed address');
  assert.equal((await call('connect', { name: 'd', url: 'ws://[::1]:9000' })).isError, false, 'a listed IPv6 address');
  for (const url of ['ws://evil.example:9000', 'ws://11.0.0.1', 'ws://127.0.0.1:9000', 'ws://localhost', 'ws://NODE-A.evil']) {
    const r = await call('connect', { name: 'x', url });
    assert.equal(r.isError, true, url);
    assert.equal(r.body.error.source, 'server', url);
    assert.match(r.body.error.message, /not in allowedEndpoints/, url);
  }
  assert.equal(dialled.length, 4, 'a refused host is never dialled');
});

test('checkHost: exact names, CIDR, and loopback only when the caller frees it', () => {
  const policy = parsePolicy(JSON.stringify({ allowedEndpoints: ['Bench.Local', '172.16.0.0/12', 'fd00::/8'] }), 't');
  checkHost(policy, 'bench.local', false, 't');
  checkHost(policy, '172.31.255.1', false, 't');
  checkHost(policy, '[fd12::1]', false, 't');
  checkHost(policy, '127.0.0.5', true, 't');
  assert.throws(() => checkHost(policy, '172.32.0.1', false, 't'), /not in allowedEndpoints/);
  assert.throws(() => checkHost(policy, '127.0.0.1', false, 't'), /not in allowedEndpoints/);
  assert.throws(() => parsePolicy('{"allowedEndpoints": ["10.0.0.0/33"]}', 't'), /not a CIDR block/);
  assert.throws(() => parsePolicy('{"allowedEndpoints": "10.0.0.1"}', 't'), /list of host names/);
});

test('a subscription buffer is bounded by bytes too, and collect returns what fits the result cap', async () => {
  const item = (bytes) => ({ rendered: { type: 'VALUE' }, bytes, atNs: 0n });
  const buf = new DropOldest(100, 10);
  for (let i = 0; i < 4; i++) buf.push(item(4));
  assert.equal(buf.bytes, 8, 'two 4-byte values fit in 10 bytes');
  assert.equal(buf.droppedTotal, 2);
  buf.push(item(11));
  assert.equal(buf.droppedTotal, 3, 'a value over the byte bound alone is dropped');
  const part = buf.take(4);
  assert.deepEqual([part.values.length, part.more], [1, true]);

  const { call } = harness({ allowWrite: true, caps: { maxResultBytes: 3000, maxRenderBytes: 8192 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await call('subscribe', { connection: 'a', path: '/big' });
  for (let i = 0; i < 4; i++) await call('write', { connection: 'a', path: '/big', type: 'bytes', value: 'ab'.repeat(600) });
  const first = await call('collect', { connection: 'a', subscription: sub.body.subscription });
  assert.equal(first.isError, false);
  assert.equal(first.body.values.length, 2, '600-byte values render to about 1.3 KB each: two fit a 3000-byte result');
  assert.equal(first.body.more, true);
  await call('write', { connection: 'a', path: '/huge', type: 'bytes', value: 'ab'.repeat(2000) });
  const big = await call('read', { connection: 'a', path: '/huge' });
  assert.equal(big.body.truncated, true, 'a result over the cap is replaced by a marker');
  assert.ok(big.body.resultBytes > 3000);
  // A buffered value whose rendering alone is over the cap comes back by size, not lost.
  await call('collect', { connection: 'a', subscription: sub.body.subscription });
  await call('collect', { connection: 'a', subscription: sub.body.subscription });
  await call('collect', { connection: 'a', subscription: sub.body.subscription });
  await call('write', { connection: 'a', path: '/big', type: 'bytes', value: 'ab'.repeat(2000) });
  const lone = await call('collect', { connection: 'a', subscription: sub.body.subscription });
  assert.equal(lone.isError, false);
  assert.equal(lone.body.truncated, undefined, 'the collect result itself was not cut');
  assert.deepEqual([lone.body.values.length, lone.body.values[0].truncated, lone.body.more], [1, true, false]);
  assert.ok(lone.body.values[0].bytes > 3000);
});

test('caps hold under parallel calls: connections, subscriptions, rate and the return path', async () => {
  const slow = harness({ caps: { maxConnections: 2 }, dialDelayMs: 50 });
  const opened = await Promise.all(['node-a', 'node-b', 'node-c', 'node-d', 'node-e'].map((h, i) => slow.call('connect', { name: `c${i}`, url: `ws://${h}` })));
  assert.equal(opened.filter((r) => !r.isError).length, 2, JSON.stringify(opened.map((r) => r.body)));
  assert.equal(slow.dialled.length, 2, 'refused connects never dial');

  const { call } = harness({ allowWrite: true, caps: { maxSubscriptionsPerConnection: 2, maxRate: 100 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const subs = await Promise.all(Array.from({ length: 5 }, () => call('subscribe', { connection: 'a', path: '/p' })));
  assert.equal(subs.filter((r) => !r.isError).length, 2);
  // Both subscriptions are taken, so a burst's return path is refused before anything is written.
  const rp = await call('burst', { connection: 'a', path: '/p', count: 5, sizes: [16], rate: 10, returnPath: '/p' });
  assert.match(rp.body.error.message, /LIBTRACER_MCP_MAX_SUBSCRIPTIONS/);
  // Two bursts at 60 msg/s each against a 100 msg/s server cap: one runs, one is refused.
  const bursts = await Promise.all([1, 2].map(() => call('burst', { connection: 'a', path: '/q', count: 5, sizes: [16], rate: 60 })));
  assert.equal(bursts.filter((r) => !r.isError).length, 1);
  assert.match(bursts.find((r) => r.isError).body.error.message, /LIBTRACER_MCP_MAX_RATE/);
  // Released when the run ends.
  assert.equal((await call('burst', { connection: 'a', path: '/q', count: 2, sizes: [16], rate: 60 })).isError, false);
});

test('a cancelled burst or probe stops writing at once', async () => {
  const { call } = harness({ allowWrite: true, caps: { maxRate: 100 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const ac = new AbortController();
  const t0 = Date.now();
  setTimeout(() => ac.abort(), 150);
  const r = await call('burst', { connection: 'a', path: '/p', count: 1000, sizes: [16, 64], rate: 20 }, ac.signal);
  assert.ok(Date.now() - t0 < 1500, 'it returned soon after the cancel');
  assert.equal(r.body.stopped, 'cancelled');
  assert.equal(r.body.rows.length, 1);
  assert.ok(r.body.rows[0].sent <= 5, `sent ${r.body.rows[0].sent}`);
  const ac2 = new AbortController();
  ac2.abort();
  const p = await call('probe', { connection: 'a', path: '/p', count: 100, size: 16, rate: 10 }, ac2.signal);
  assert.deepEqual([p.body.attempted, p.body.stopped], [0, 'cancelled']);
  assert.equal((await call('probe', { connection: 'a', path: 'relative', count: 1, size: 1, rate: 10 })).body.error.source, 'server', 'path is validated');
  assert.equal((await call('probe', { connection: 'a', path: '/p', count: 1, size: 1, rate: 10, mode: 'erase' })).body.error.source, 'server', 'mode is validated');
});

test('a notification is never answered and runs no tool', async () => {
  const { server, call } = harness({ allowWrite: true });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const none = await server.handle({ jsonrpc: '2.0', method: 'tools/call', params: { name: 'write', arguments: { connection: 'a', path: '/n', type: 'u8', value: 1 } } });
  assert.equal(none, null);
  assert.equal(await server.handle({ jsonrpc: '2.0', method: 'tools/list' }), null);
  assert.equal((await call('read', { connection: 'a', path: '/n' })).body.error.codeName, 'NOT_FOUND', 'nothing was written');
});

test('an unanswered unsubscribe frees the buffer and keeps the id for a retry', async () => {
  const { call, links } = harness({ allowWrite: true, requestTimeoutMs: 200 });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await call('subscribe', { connection: 'a', path: '/p' });
  await call('write', { connection: 'a', path: '/p', type: 'u8', value: 1 });
  const l = links.get('ws://node-a');
  const realSend = l.send;
  l.send = () => undefined; // the node never hears the clear
  // The client's deadline timer does not hold the event loop open; this does, until it fires.
  const keepAlive = setInterval(() => undefined, 50);
  const un = await call('unsubscribe', { connection: 'a', subscription: sub.body.subscription });
  clearInterval(keepAlive);
  assert.equal(un.isError, true);
  assert.equal(un.body.error.source, 'client', 'a local deadline, not a node answer');
  const after = await call('collect', { connection: 'a', subscription: sub.body.subscription });
  assert.equal(after.isError, false, 'the id stays');
  assert.deepEqual(after.body.values, [], 'its buffer was freed');
  l.send = realSend;
  assert.equal((await call('unsubscribe', { connection: 'a', subscription: sub.body.subscription })).isError, false, 'a retry clears it');
});

/** @brief A decoded-TLV literal for render tests. */
const tlvNode = (type, payload, children = []) => ({
  type,
  opt: { pl: children.length > 0 || payload === null, ts: false, cr: false, ll: false, cw: false, tf: false },
  payload: payload ?? new Uint8Array(0),
  children,
  trailer: null,
});

test('retained bytes are charged at the rendering: a structured-value flood stays within the byte cap', () => {
  const caps = { ...DEFAULT_CAPS, maxRenderNodes: 256 };
  // A structured VALUE: zero payload bytes of its own, a thousand children.
  const wide = tlvNode(0x01, null, Array.from({ length: 1000 }, () => tlvNode(0x02, new Uint8Array(0))));
  const one = retain(wide, 0n, caps);
  assert.ok(one.bytes > 1000, `a zero-payload structured value is charged ${one.bytes} bytes`);
  assert.ok(one.rendered.childrenOmitted > 0, 'the node bound cut it');
  assert.equal(one.rendered.tlv, undefined);
  const cap = 64 * 1024;
  const buf = new DropOldest(1_000_000, cap);
  for (let i = 0; i < 500; i++) buf.push(retain(wide, 0n, caps));
  assert.ok(buf.bytes <= cap, `${buf.bytes} retained bytes under a ${cap}-byte cap`);
  assert.ok(buf.droppedTotal > 0);
});

test('a deep or wide tree renders within the depth and node bounds', () => {
  let deep = tlvNode(0x01, Uint8Array.of(1));
  for (let i = 0; i < 40000; i++) deep = tlvNode(0x07, null, [deep]);
  const r = renderTlv(deep, 64);
  let depth = 0;
  for (let n = r; n.children; n = n.children[0]) depth++;
  assert.ok(depth <= 32, `rendered ${depth} levels`);
  const wide = tlvNode(0x07, null, Array.from({ length: 10000 }, () => tlvNode(0x01, Uint8Array.of(0))));
  const w = renderTlv(wide, 64, 100, 32);
  assert.ok(w.children.length < 100);
  assert.equal(w.truncated, true);
  assert.equal(w.children.length + w.childrenOmitted, 10000);
});

test('CIDR prefixes are digits within range; caps that switch a bound off are refused', () => {
  for (const bad of ['10.0.0.0/', '10.0.0.0/+8', '10.0.0.0/8.0', '10.0.0.0/33', '::/129', '10.0.0.0/ 8']) {
    assert.throws(() => parsePolicy(JSON.stringify({ allowedEndpoints: [bad] }), 't'), /not a CIDR block/, bad);
  }
  parsePolicy(JSON.stringify({ allowedEndpoints: ['10.0.0.0/0', '10.0.0.0/32', '::/128'] }), 't');
  const dial = async () => {
    throw new Error('unused');
  };
  for (const [k, v] of [['LIBTRACER_MCP_MAX_INBOUND_FRAME_BYTES', '0'], ['LIBTRACER_MCP_MAX_INBOUND_FRAME_BYTES', '2147483648'], ['LIBTRACER_MCP_MAX_RESULT_BYTES', '0'], ['LIBTRACER_MCP_MAX_RENDER_DEPTH', '100000']]) {
    assert.throws(() => configFrom([], { [k]: v }, dial), RangeError, `${k}=${v}`);
  }
  assert.throws(() => new LibtracerMcpServer({ allowWrite: false, requestTimeoutMs: 1, caps: { ...DEFAULT_CAPS, subscriptionBufferBytes: 0 }, policy: { allowedEndpoints: [] }, dial }), RangeError);
});

test('probes pay rate too, and the number of runs in progress is capped', async () => {
  const { call } = harness({ allowWrite: true, caps: { maxRate: 100, maxConcurrentRuns: 2 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const two = await Promise.all([1, 2].map(() => call('probe', { connection: 'a', path: '/p', count: 3, size: 1, rate: 60 })));
  assert.equal(two.filter((r) => !r.isError).length, 1);
  assert.match(two.find((r) => r.isError).body.error.message, /LIBTRACER_MCP_MAX_RATE/);
  assert.match((await call('probe', { connection: 'a', path: '/p', count: 1, size: 1 })).body.error.message, /rate is required/);
  const three = await Promise.all([1, 2, 3].map(() => call('probe', { connection: 'a', path: '/p', count: 3, size: 1, rate: 10 })));
  assert.equal(three.filter((r) => !r.isError).length, 2);
  assert.match(three.find((r) => r.isError).body.error.message, /LIBTRACER_MCP_MAX_CONCURRENT_RUNS/);
  const t0 = Date.now();
  const paced = await call('probe', { connection: 'a', path: '/p', count: 5, size: 1, rate: 50 });
  assert.equal(paced.body.succeeded, 5);
  assert.ok(Date.now() - t0 >= 70, 'five operations at 50/s take at least 80 ms, less timer slack');
});

test('port-qualified entries allow only that port; a bare host allows every port', async () => {
  const policy = parsePolicy(JSON.stringify({ allowedEndpoints: ['127.0.0.1:9000', '[::1]:9001', 'bench.local', 'node-a:80'] }), 't');
  checkHost(policy, '127.0.0.1', false, 't', 9000);
  assert.throws(() => checkHost(policy, '127.0.0.1', false, 't', 9002), /port 9002 is not in allowedEndpoints/);
  assert.throws(() => checkHost(policy, '127.0.0.1', false, 't'), /not in allowedEndpoints/, 'a port entry never matches a call with no port');
  checkHost(policy, '[::1]', false, 't', 9001);
  assert.throws(() => checkHost(policy, '::1', false, 't', 9000), /not in allowedEndpoints/);
  for (const port of [1, 80, 65535, undefined]) checkHost(policy, 'bench.local', false, 't', port);
  for (const bad of ['127.0.0.1:', '127.0.0.1:0', '127.0.0.1:65536', '127.0.0.1:80a', '[::1', '[::1]x', '10.0.0.0/8:80', ':80']) {
    assert.throws(() => parsePolicy(JSON.stringify({ allowedEndpoints: [bad] }), 't'), RangeError, bad);
  }
  const { call, dialled } = harness({ allowed: ['node-a:9000', 'node-b', 'node-c:80'] });
  assert.equal((await call('connect', { name: 'a', url: 'ws://node-a:9000' })).isError, false, 'the listed port');
  const other = await call('connect', { name: 'x', url: 'ws://node-a:9001' });
  assert.match(other.body.error.message, /port 9001 is not in allowedEndpoints/, 'another port on the listed host');
  assert.equal((await call('connect', { name: 'b', url: 'ws://node-b:12345' })).isError, false, 'a bare host, any port');
  assert.equal((await call('connect', { name: 'c', url: 'ws://node-c' })).isError, false, 'no port in the URL is the scheme default, 80');
  assert.match((await call('connect', { name: 'y', url: 'wss://node-c' })).body.error.message, /port 443/);
  assert.equal(dialled.length, 3);
});

test('collect at default caps: 256 values that nearly fill one result are all returned, none cut', async () => {
  const { call, server } = harness({ allowWrite: true });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await call('subscribe', { connection: 'a', path: '/fill' });
  // Payloads of 480..490 bytes render as about 1 KB each; 256 of them come to just over the
  // 256 KiB result cap once each element's {"atNs":…,"value":…} wrapper is counted, and just
  // under it without. Charging only the rendering took all 256 and the size marker replaced them.
  for (let i = 0; i < 256; i++) {
    const n = 480 + ((i * 7) % 11);
    await call('write', { connection: 'a', path: '/fill', type: 'bytes', value: 'cd'.repeat(n) });
  }
  let returned = 0;
  let calls = 0;
  for (;;) {
    const r = await server.handle({ jsonrpc: '2.0', id: 9000 + calls, method: 'tools/call', params: { name: 'collect', arguments: { connection: 'a', subscription: sub.body.subscription } } });
    calls++;
    const body = r.result.structuredContent;
    assert.equal(body.truncated, undefined, 'the result was never replaced by the size marker');
    assert.ok(Buffer.byteLength(r.result.content[0].text) <= DEFAULT_CAPS.maxResultBytes);
    assert.ok(body.values.every((v) => v.value && !v.truncated), 'every value came back whole');
    returned += body.values.length;
    if (!body.more) break;
    assert.ok(calls < 10);
  }
  assert.equal(returned, 256, 'every value was returned, in one call or the next');
  assert.ok(calls >= 2, 'the first call left the rest queued');
  assert.equal((await call('collect', { connection: 'a', subscription: sub.body.subscription })).body.droppedTotal, 0);
});
