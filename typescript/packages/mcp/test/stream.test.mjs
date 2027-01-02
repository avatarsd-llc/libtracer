// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Stream bridges and launched processes against the in-memory stand-in node (#3691):
 * every framing both ways, the bounds and their counters, and a refusal test for every rule
 * (endpoints, paths, the allowlist, argv, the timeout and run caps, the write flag, and the
 * pipeline checks on parsed elements). Runs with no C++ build and no GStreamer; the checks
 * against GStreamer's own parser are in `gst.test.mjs`, the C++ host node in `interop.test.mjs`.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { copyFileSync, existsSync, mkdirSync, readFileSync, renameSync, symlinkSync, writeFileSync } from 'node:fs';
import { spawn } from 'node:child_process';
import { connect, createServer } from 'node:net';
import { once } from 'node:events';
import { homedir } from 'node:os';
import { join } from 'node:path';
import { PassThrough, Writable } from 'node:stream';
import { fileURLToPath } from 'node:url';
import { FwdError, FWD_ERROR, encodeValue } from '@avatarsd-llc/libtracer-client';
import { Bridge, BRIDGE_DIR, CLOSED_POLICY, NETWORK_ELEMENT, propertyClass, refuseText, splitGstArgs, retained, checkEndpoint, checkPipeline, configFrom, SETPRIV, TIMESTAMPED_HEADER_BYTES } from '../dist/index.js';
import { frame, gone, harness, lengthFrames, policy, tempDir, until, finished } from './stream-harness.mjs';

const EMIT = fileURLToPath(new URL('./fixtures/emit.mjs', import.meta.url));
const STREAM_TOOLS = ['bridge_open', 'bridge_close', 'bridge_stats', 'run_open', 'run_stop', 'run_status'];

/** @brief Assert @p r is a refusal by the server whose message matches @p re. */
function refused(r, re, what = String(re)) {
  assert.equal(r.isError, true, `${what}: not refused: ${JSON.stringify(r.body)}`);
  assert.equal(r.body.error.source, 'server', `${what}: ${JSON.stringify(r.body)}`);
  assert.match(r.body.error.message, re, what);
}

/** @brief Connect to a bridge's unix socket and collect what it sends. */
async function reader(path) {
  const sock = connect(path);
  const got = { buf: Buffer.alloc(0), sock };
  sock.on('data', (c) => (got.buf = Buffer.concat([got.buf, c])));
  await once(sock, 'connect');
  return got;
}

test('the six stream tools register beside the eleven', async () => {
  const { server } = harness();
  const list = await server.handle({ jsonrpc: '2.0', id: 1, method: 'tools/list' });
  assert.deepEqual(list.result.tools.map((t) => t.name).slice(-6), STREAM_TOOLS);
  await server.close();
});

test('bridge_open is refused on a read-only server, before anything opens', async () => {
  const wd = tempDir('lt-wd');
  const { call, server } = harness({ allowWrite: false, stream: policy({ workdir: wd }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  refused(await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:x.sock' }), /--allow-write/);
  assert.deepEqual((await call('bridge_stats')).body.bridges, []);
  await server.close();
});

test('an out-bridge writes every value to a unix socket reader, length-prefixed, intact and in order', async () => {
  const wd = tempDir('lt-wd');
  const { call, server } = harness({ stream: policy({ workdir: wd }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const open = await call('bridge_open', { connection: 'a', path: '/sensor/temp', direction: 'out', endpoint: 'unix:out.sock' });
  assert.equal(open.isError, false, JSON.stringify(open.body));
  const r = await reader(open.body.bound.path);
  await until(async () => (await call('bridge_stats', { bridge: open.body.bridge })).body.state === 'open', 3000, 'the peer');
  const sent = [];
  for (let i = 0; i < 20; i++) {
    const hex = Buffer.alloc(100 + i, i).toString('hex');
    sent.push(hex);
    assert.equal((await call('write', { connection: 'a', path: '/sensor/temp', type: 'bytes', value: hex })).isError, false);
  }
  await until(() => lengthFrames(r.buf).length === 20, 3000, '20 frames');
  assert.deepEqual(lengthFrames(r.buf).map((f) => f.payload.toString('hex')), sent);
  const st = (await call('bridge_close', { bridge: open.body.bridge })).body;
  assert.deepEqual([st.messages, st.drops, st.refusals], [20, 0, 0]);
  assert.equal(st.bytes, sent.reduce((n, h) => n + h.length / 2, 0));
  r.sock.destroy();
  await server.close();
});

test('an in-bridge writes every frame from a unix socket to the path; timestamped carries the capture time both ways', async () => {
  const wd = tempDir('lt-wd');
  const { call, server } = harness({ stream: policy({ workdir: wd }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const out = await call('bridge_open', { connection: 'a', path: '/cam', direction: 'out', endpoint: 'unix:out.sock', framing: 'timestamped' });
  const inb = await call('bridge_open', { connection: 'a', path: '/cam', direction: 'in', endpoint: 'unix:in.sock', framing: 'timestamped' });
  assert.equal(inb.isError, false, JSON.stringify(inb.body));
  const r = await reader(out.body.bound.path);
  const w = connect(inb.body.bound.path);
  await once(w, 'connect');
  for (let i = 1; i <= 5; i++) {
    const h = Buffer.alloc(TIMESTAMPED_HEADER_BYTES);
    h.writeUInt32LE(3, 0);
    h.writeBigUInt64LE(BigInt(i) * 1000n, 4);
    w.write(Buffer.concat([h, Buffer.from([i, i, i])]));
  }
  await until(() => lengthFrames(r.buf, TIMESTAMPED_HEADER_BYTES).length === 5, 3000, '5 frames');
  const frames = lengthFrames(r.buf, TIMESTAMPED_HEADER_BYTES);
  assert.deepEqual(frames.map((f) => f.header.readBigUInt64LE(4)), [1000n, 2000n, 3000n, 4000n, 5000n], 'capture times, as written');
  assert.ok(frames.every((f) => f.header.readBigUInt64LE(12) > 0n), 'host receive times');
  assert.deepEqual(frames.map((f) => [...f.payload]), [1, 2, 3, 4, 5].map((i) => [i, i, i]));
  assert.equal((await call('bridge_stats', { bridge: inb.body.bridge })).body.messages, 5);
  w.destroy();
  r.sock.destroy();
  await server.close();
});

test('raw framing: an out-bridge writes payloads back to back; frameBytes cuts an in stream into exact values', async () => {
  const wd = tempDir('lt-wd');
  const { call, server } = harness({ stream: policy({ workdir: wd }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await call('subscribe', { connection: 'a', path: '/raw' });
  const out = await call('bridge_open', { connection: 'a', path: '/raw', direction: 'out', endpoint: 'unix:out.sock', framing: 'raw' });
  const inb = await call('bridge_open', { connection: 'a', path: '/raw', direction: 'in', endpoint: 'unix:in.sock', framing: 'raw', frameBytes: 4 });
  const r = await reader(out.body.bound.path);
  const w = connect(inb.body.bound.path);
  await once(w, 'connect');
  w.write(Buffer.from('aaaabb'));
  w.write(Buffer.from('bbccccdd'));
  await until(async () => (await call('bridge_stats', { bridge: inb.body.bridge })).body.messages === 3, 3000, '3 values');
  const got = await call('collect', { connection: 'a', subscription: sub.body.subscription });
  assert.deepEqual(got.body.values.map((v) => Buffer.from(v.value.hex, 'hex').toString()), ['aaaa', 'bbbb', 'cccc']);
  await until(() => r.buf.toString() === 'aaaabbbbcccc', 3000, 'the raw bytes');
  refused(await call('bridge_open', { connection: 'a', path: '/raw', direction: 'out', endpoint: 'unix:o2.sock', framing: 'length', frameBytes: 4 }), /raw in-bridge only/);
  refused(await call('bridge_open', { connection: 'a', path: '/raw', direction: 'in', endpoint: 'unix:o2.sock', framing: 'json' }), /framing must be one of/);
  w.destroy();
  r.sock.destroy();
  await server.close();
});

/** @brief A client stand-in whose subscribe hands back the delivery handler and whose write is @p write. */
function fakeClient(write = async () => undefined) {
  const c = { handler: null, writes: 0 };
  c.subscribe = async (_path, handler) => {
    c.handler = handler;
    return { entry: { slot: 0, generation: 1 }, unsubscribe: async () => undefined };
  };
  c.write = (...a) => {
    c.writes++;
    return write(...a);
  };
  return c;
}

const TLV = { type: 1, opt: {}, payload: new Uint8Array(0), children: [], trailer: null };

test('an out-bridge with a stalled reader holds a fixed count, drops the oldest and counts each drop', async () => {
  const client = fakeClient();
  const b = new Bridge({ id: 'b', client, deadline: () => ({}), path: '/p', direction: 'out', framing: 'length', queue: 4, maxFrameBytes: 1024, endpoint: 'test' });
  await b.subscribe();
  const chunks = [];
  // Accepts one write and never drains: every later value waits in the bridge.
  b.attachStream(new Writable({ highWaterMark: 1, write: (c) => chunks.push(c) }));
  for (let i = 0; i < 10; i++) client.handler(Uint8Array.of(i), TLV);
  const st = b.stats();
  assert.deepEqual([st.messages, st.held, st.drops], [1, 4, 5]);
  await b.close('test over');
});

test('an in-bridge counts BACKPRESSURE and never retries it; another refusal is counted and named', async () => {
  let n = 0;
  const client = fakeClient(async () => {
    if (++n <= 3) throw new FwdError(FWD_ERROR.BACKPRESSURE);
    throw new FwdError(FWD_ERROR.NOT_FOUND);
  });
  const b = new Bridge({ id: 'b', client, deadline: () => ({}), path: '/p', direction: 'in', framing: 'length', queue: 8, maxFrameBytes: 1024, endpoint: 'test' });
  const src = new PassThrough();
  b.attachStream(src);
  for (let i = 0; i < 4; i++) src.write(frame(Buffer.from([i])));
  await until(() => b.stats().held === 0 && client.writes === 4, 2000, 'four answers');
  const st = b.stats();
  assert.deepEqual([client.writes, st.backpressure, st.refusals, st.messages], [4, 3, 1, 0]);
  assert.match(st.lastError, /write:/);
  await b.close('test over');
});

test('an in-bridge pauses a stream source at its in-flight bound and resumes as writes are answered', async () => {
  const answers = [];
  const client = fakeClient(() => new Promise((resolve) => answers.push(resolve)));
  const b = new Bridge({ id: 'b', client, deadline: () => ({}), path: '/p', direction: 'in', framing: 'length', queue: 2, maxFrameBytes: 1024, endpoint: 'test' });
  const src = new PassThrough();
  b.attachStream(src);
  for (let i = 0; i < 5; i++) src.write(frame(Buffer.from([i])));
  await new Promise((r) => setTimeout(r, 50));
  assert.equal(b.stats().held, 2, 'two in flight, the rest held back in the paused source');
  while (client.writes < 5 || answers.length > 0) {
    answers.shift()?.();
    await new Promise((r) => setTimeout(r, 5));
  }
  await until(() => b.stats().messages === 5, 2000, 'five written');
  await b.close('test over');
});

test('an in-bridge refuses a frame over the frame cap by name and closes', async () => {
  const b = new Bridge({ id: 'b', client: fakeClient(), deadline: () => ({}), path: '/p', direction: 'in', framing: 'length', queue: 2, maxFrameBytes: 16, endpoint: 'test' });
  const src = new PassThrough();
  b.attachStream(src);
  const h = Buffer.alloc(4);
  h.writeUInt32LE(17, 0);
  src.write(h);
  assert.equal(await b.done, 'refused an oversized frame');
  assert.match(b.stats().lastError, /17-byte frame is over LIBTRACER_MCP_MAX_FRAME_BYTES/);
});

test('a bridge has one peer: a second is refused, counted and disconnected', async () => {
  const wd = tempDir('lt-wd');
  const { call, server } = harness({ stream: policy({ workdir: wd }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const open = await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:out.sock' });
  const first = await reader(open.body.bound.path);
  await until(async () => (await call('bridge_stats', { bridge: open.body.bridge })).body.state === 'open', 3000, 'the first peer');
  const second = connect(open.body.bound.path);
  await once(second, 'close');
  const st = (await call('bridge_stats', { bridge: open.body.bridge })).body;
  assert.equal(st.refusals, 1);
  assert.match(st.lastError, /second peer/);
  first.sock.destroy();
  await server.close();
});

test('endpoint refusals: each named, before anything is bound or subscribed', async () => {
  const wd = tempDir('lt-wd');
  const local = harness({ stream: policy({ workdir: wd }) });
  const remote = harness({ stream: policy({ workdir: wd, allowedEndpoints: ['192.0.2.0/24'] }, { remote: true }) });
  const noWorkdir = harness();
  for (const h of [local, remote, noWorkdir]) await h.call('connect', { name: 'a', url: 'ws://node-a' });
  const open = (h, endpoint, direction = 'out', mode) => h.call('bridge_open', { connection: 'a', path: '/p', direction, endpoint, mode });
  refused(await open(local, 'tcp:198.51.100.7:5000'), /host "198\.51\.100\.7" is not loopback and remote endpoints are off/, 'remote tcp without --allow-remote');
  refused(await open(local, 'udp:198.51.100.7:5000'), /remote endpoints are off/, 'remote udp without --allow-remote');
  refused(await open(remote, 'tcp:198.51.100.7:5000', 'out', 'connect'), /host "198\.51\.100\.7" port 5000 is not in allowedEndpoints/, 'remote tcp not on the list');
  refused(await open(local, 'tcp:127.0.0.1:6379', 'out', 'connect'), /host "127\.0\.0\.1" port 6379 is not in allowedEndpoints/, 'a loopback port not on the list');
  refused(await open(local, 'udp:127.0.0.1:5004', 'in'), /host "127\.0\.0\.1" port 5004 is not in allowedEndpoints/, 'a loopback bind not on the list');
  refused(await open(local, 'tcp:localhost:5000'), /host "localhost" port 5000 is not in allowedEndpoints/, 'localhost not on the list');
  refused(await open(remote, 'udp:0.0.0.0:5004', 'in'), /host "0\.0\.0\.0" port 5004 is not in allowedEndpoints/, 'a wildcard bind not on the list');
  writeFileSync(join(wd, BRIDGE_DIR, 'plain'), '');
  refused(await open(local, 'unix:../escape.sock'), /"\.\.\/escape\.sock" is not an endpoint name/, 'a unix path escaping by ..');
  refused(await open(local, `unix:${homedir()}/x.sock`), /is not an endpoint name/, 'a unix path in $HOME');
  refused(await open(local, 'unix:.hidden'), /is not an endpoint name/, 'a dot name');
  refused(await open(noWorkdir, 'unix:x.sock'), /unix endpoint: it needs a workdir/, 'a unix endpoint with no workdir');
  refused(await open(local, 'fifo:plain'), /"plain" is not a FIFO in the bridge folder/, 'a fifo that is a regular file');
  refused(await open(local, 'unix:plain', 'out', 'connect'), /"plain" is not a socket in the bridge folder/, 'a unix connect to a regular file');
  refused(await open(local, 'tcp:127.0.0.1:99999'), /is not host:port/, 'a bad port');
  refused(await open(local, 'http://127.0.0.1/'), /the kinds are/, 'an unknown kind');
  refused(await open(local, 'unix:x.sock', 'sideways'), /direction must be out or in/);
  for (const h of [local, remote, noWorkdir]) {
    assert.deepEqual((await h.call('bridge_stats')).body.bridges, [], 'nothing left open');
    await h.server.close();
  }
});

test('the bridge folder: a swapped folder is refused at open and never unlinked through at close', async () => {
  const wd = tempDir('lt-wd');
  const outside = tempDir('lt-outside');
  const { call, server } = harness({ stream: policy({ workdir: wd }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const folder = join(wd, BRIDGE_DIR);
  const open = await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:x.sock' });
  assert.equal(open.isError, false, JSON.stringify(open.body));
  // Swap the folder for a symbolic link to a folder holding a file of the same name.
  renameSync(folder, `${folder}-moved`);
  symlinkSync(outside, folder);
  writeFileSync(join(outside, 'x.sock'), 'keep me');
  refused(await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:y.sock' }), /the bridge folder is not the verified directory/, 'open through a swapped folder');
  refused(await call('bridge_open', { connection: 'a', path: '/p', direction: 'in', endpoint: 'fifo:x.sock' }), /not the verified directory/, 'a fifo through a swapped folder');
  assert.equal((await call('bridge_close', { bridge: open.body.bridge })).isError, false);
  assert.equal(readFileSync(join(outside, 'x.sock'), 'utf8'), 'keep me', 'close unlinked nothing through the swapped folder');
  await server.close();
  // A folder that is already a symbolic link at start is refused at start.
  const wd2 = tempDir('lt-wd');
  symlinkSync(outside, join(wd2, BRIDGE_DIR));
  assert.throws(() => harness({ stream: policy({ workdir: wd2 }) }), /is not a plain directory/);
});

test('checkEndpoint: every host on allowedEndpoints, loopback too; a non-loopback one also needs --allow-remote', () => {
  const list = { allowedEndpoints: ['10.0.0.0/8', 'cam.local', '2001:db8::/32', '127.0.0.1'] };
  const p = policy(list, { remote: true });
  for (const h of ['10.1.2.3', 'cam.local', 'CAM.local', '2001:db8::1', '[2001:db8::1]', '127.0.0.1']) checkEndpoint(p, h, 'test');
  const ported = policy({ allowedEndpoints: ['127.0.0.1:5000'] });
  checkEndpoint(ported, '127.0.0.1', 'test', 5000);
  for (const port of [5001, undefined]) assert.throws(() => checkEndpoint(ported, '127.0.0.1', 'test', port), /is not in allowedEndpoints/, String(port));
  for (const h of ['11.0.0.1', 'cam.local.evil', 'localhost', '127.0.0.2', '::1']) assert.throws(() => checkEndpoint(p, h, 'test'), /is not in allowedEndpoints/, h);
  const off = policy(list);
  checkEndpoint(off, '127.0.0.1', 'test');
  for (const h of ['10.1.2.3', 'cam.local']) assert.throws(() => checkEndpoint(off, h, 'test'), /remote endpoints are off/, h);
});

/** @brief A loopback TCP port free right now. */
async function freePort() {
  const s = createServer();
  await new Promise((r) => s.listen(0, '127.0.0.1', r));
  const { port } = s.address();
  await new Promise((r) => s.close(r));
  return port;
}

test('a listed loopback host:port is bridged; another port on the same host is refused', async () => {
  const port = await freePort();
  const { call, server } = harness({ stream: policy({ allowedEndpoints: [`127.0.0.1:${port}`] }) });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  refused(
    await call('bridge_open', { connection: 'a', path: '/tcp', direction: 'in', endpoint: `tcp:127.0.0.1:${port + 1}` }),
    new RegExp(`host "127\\.0\\.0\\.1" port ${port + 1} is not in allowedEndpoints`),
    'the next port on a listed host:port',
  );
  refused(await call('bridge_open', { connection: 'a', path: '/tcp', direction: 'in', endpoint: 'tcp:127.0.0.1:0' }), /port 0 is not in allowedEndpoints/, 'an ephemeral port');
  const sub = await call('subscribe', { connection: 'a', path: '/tcp' });
  const open = await call('bridge_open', { connection: 'a', path: '/tcp', direction: 'in', endpoint: `tcp:127.0.0.1:${port}` });
  assert.equal(open.isError, false, JSON.stringify(open.body));
  const w = connect(open.body.bound.port, '127.0.0.1');
  await once(w, 'connect');
  w.write(frame(Buffer.from('hi')));
  await until(async () => (await call('bridge_stats', { bridge: open.body.bridge })).body.messages === 1, 3000, 'one value');
  assert.equal((await call('collect', { connection: 'a', subscription: sub.body.subscription })).body.values[0].value.hex, '6869');
  w.destroy();
  await server.close();
});

test('the bridge cap is per connection, and a closed connection releases its bridges', async () => {
  const wd = tempDir('lt-wd');
  const { call, server, links } = harness({ stream: policy({ workdir: wd }), caps: { maxBridgesPerConnection: 1 } });
  await call('connect', { name: 'a', url: 'ws://node-a' });
  assert.equal((await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:1.sock' })).isError, false);
  refused(await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:2.sock' }), /at most 1 bridges \(LIBTRACER_MCP_MAX_BRIDGES_PER_CONNECTION\)/);
  links.get('ws://node-a').drop();
  assert.deepEqual((await call('bridge_stats')).body.bridges, []);
  await server.close();
});

test('the server-wide bridge caps: a count over every connection, and a byte budget each bridge reserves', async () => {
  const wd = tempDir('lt-wd');
  for (const caps of [{ maxBridges: 1 }, { bridgeQueueBytes: 10, maxBridgeBytes: 15 }]) {
    const { call, server } = harness({ stream: policy({ workdir: wd }), caps });
    await call('connect', { name: 'a', url: 'ws://node-a' });
    await call('connect', { name: 'b', url: 'ws://node-b' });
    assert.equal((await call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:1.sock' })).isError, false);
    refused(
      await call('bridge_open', { connection: 'b', path: '/p', direction: 'out', endpoint: 'unix:2.sock' }),
      caps.maxBridges ? /the server holds at most 1 bridges \(LIBTRACER_MCP_MAX_BRIDGES\)/ : /15-byte bridge budget \(LIBTRACER_MCP_MAX_BRIDGE_BYTES\)/,
      JSON.stringify(caps),
    );
    await server.close();
  }
});

test('a queued value is charged the buffer it keeps alive, and a byte cap must be a real bound', () => {
  const big = new Uint8Array(1 << 16);
  assert.equal(retained(big.subarray(0, 10)), 1 << 16, 'a view into a WebSocket message keeps the message');
  assert.equal(retained(Buffer.from('abc')), 3, 'a view into the shared pool is charged its length');
  for (const v of [0, 2 ** 31]) {
    assert.throws(() => harness({ caps: { bridgeQueueBytes: v } }), /LIBTRACER_MCP_BRIDGE_QUEUE_BYTES=[0-9]+ is outside 1\.\.2147483647/, String(v));
  }
});

test('a bridge holds a byte bound too: an out-bridge drops the oldest past it, an in-bridge pauses at it', async () => {
  const client = fakeClient();
  const out = new Bridge({ id: 'b', client, deadline: () => ({}), path: '/p', direction: 'out', framing: 'raw', queue: 100, queueBytes: 2, maxFrameBytes: 1024, endpoint: 'test' });
  await out.subscribe();
  out.attachStream(new Writable({ highWaterMark: 1, write: () => undefined }));
  for (let i = 0; i < 10; i++) client.handler(Uint8Array.of(i), TLV);
  client.handler(new Uint8Array(3), TLV);
  assert.deepEqual([out.stats().messages, out.stats().held, out.stats().drops], [1, 2, 8], 'two bytes held; the 3-byte value is dropped whole');
  await out.close('test over');
  const inc = fakeClient(() => new Promise(() => undefined));
  // Each 1-byte frame is charged its payload (1, a view into the shared pool) and its encoded VALUE (5).
  const inb = new Bridge({ id: 'b', client: inc, deadline: () => ({}), path: '/p', direction: 'in', framing: 'length', queue: 100, queueBytes: 12, maxFrameBytes: 1024, endpoint: 'test' });
  const src = new PassThrough();
  inb.attachStream(src);
  for (let i = 0; i < 5; i++) src.write(frame(Buffer.from([i])));
  await new Promise((r) => setTimeout(r, 50));
  assert.equal(inb.stats().held, 2, 'twelve bytes in flight, the rest held back in the paused source');
  await inb.close('test over');
});

/** @brief A policy that launches node (this test's own binary) in a fresh workdir, with no sandbox. */
function launchPolicy(extra = {}) {
  const wd = tempDir('lt-wd');
  return { wd, stream: policy({ workdir: wd, programs: [{ path: process.execPath }], sandbox: 'off', ...extra }, { launch: true }) };
}

test('launch refusals: each named and logged, and nothing starts', async () => {
  const off = harness();
  refused(await off.call('run_open', { program: process.execPath, args: [EMIT] }), /launching is off/, 'no --allow-launch');
  assert.equal((await off.call('run_status')).body.sandbox, 'none: launching is off');
  await off.server.close();

  const bin = tempDir('lt-bin');
  const fakeGst = join(bin, 'gst-launch-1.0');
  const fakeInspect = join(bin, 'gst-inspect-1.0');
  for (const f of [fakeGst, fakeInspect]) writeFileSync(f, '');
  const { stream } = launchPolicy({ programs: [{ path: process.execPath, argPattern: '[A-Za-z0-9_./=-]+' }, { path: fakeGst }, { path: fakeInspect, argPattern: '[a-z0-9_-]+' }] });
  const h = harness({ stream, caps: { launchTimeoutS: 5 } });
  await h.call('connect', { name: 'a', url: 'ws://node-a' });
  const cases = [
    [{ program: 'sh', args: ['-c', 'id'] }, /program "sh" is not on the executable allowlist/, 'a program not on the list'],
    [{ program: '/tmp/node' }, /not on the executable allowlist/, 'a listed base name at another path'],
    [{ program: 'node', args: [EMIT, 'x; rm -rf /'] }, /argument 1 .* carries a shell metacharacter/, 'a ; argument'],
    [{ program: 'node', args: ['$(id)'] }, /shell metacharacter/, 'a $( argument'],
    [{ program: 'node', args: ['`id`'] }, /shell metacharacter/, 'a backquote argument'],
    [{ program: 'node', args: ['a|b'] }, /shell metacharacter/, 'a pipe argument'],
    [{ program: 'node', args: ['>out'] }, /shell metacharacter/, 'a redirect argument'],
    [{ program: 'node', args: ['~/x'] }, /shell metacharacter/, 'a tilde argument'],
    [{ program: 'node', args: ['*'] }, /shell metacharacter/, 'a glob argument'],
    [{ program: 'node', args: ['a\nb'] }, /shell metacharacter/, 'a newline argument'],
    [{ program: 'node', args: ['a,b'] }, /does not match node's argPattern/, 'an argument outside the pattern'],
    [{ program: 'node', args: [EMIT], timeoutS: 6 }, /timeoutS must be a whole number from 1 to 5/, 'a timeout over the cap'],
    [{ program: 'node', args: 'x' }, /args must be an array/, 'args not an array'],
    [{ program: 'gst-launch-1.0', args: ['--gst-plugin-load=evil.so', 'fakesrc', '!', 'fakesink'] }, /--gst-\* options are refused for every GStreamer tool/, 'a --gst option to gst-launch-1.0'],
    [{ program: 'gst-inspect-1.0', args: ['--gst-plugin-path=plugins'] }, /--gst-\* options are refused/, 'a --gst option to gst-inspect-1.0'],
    [{ program: 'gst-inspect-1.0', args: ['evil.so'] }, /does not match gst-inspect-1.0's argPattern/, 'a plugin file for gst-inspect-1.0'],
    [{ program: 'gst-inspect-1.0', args: ['x264enc/x'] }, /argPattern/, 'a pattern match that is not the whole argument'],
    [{ program: 'gst-launch-1.0', args: ['-v', 'fakesrc', '!', 'fakesink'] }, /gst-launch-1.0 option -v is refused/, 'a gst-launch option other than -e and -q'],
    [{ program: 'gst-launch-1.0', args: ['fakesrc', '!', 'splitmuxsink', 'sink::location=x'] }, /child property/, 'a child:: assignment, before any parse'],
    [{ program: 'gst-launch-1.0', args: ['videotestsrc', '!', 'fdsink'], stdout: { connection: 'a', path: '/p' } }, /pass -q when stdout is on a bridge/, 'a bridged stdout without -q'],
    [{ program: 'node', args: [EMIT], stdout: { connection: 'nope', path: '/p' } }, /no open connection "nope"/, 'a bridge on no connection'],
  ];
  for (const [args, re, what] of cases) refused(await h.call('run_open', args), re, what);
  const log = (await h.call('run_status')).body.log;
  assert.equal(log.length, cases.length);
  assert.ok(log.every((e) => e.event === 'refused' && typeof e.reason === 'string' && Array.isArray(e.argv)));
  assert.equal(h.lines.filter((l) => l.includes('"event":"refused"')).length, cases.length, 'every refusal is in the server log too');
  await h.server.close();

  const ro = harness({ allowWrite: false, stream });
  await ro.call('connect', { name: 'a', url: 'ws://node-a' });
  refused(await ro.call('run_open', { program: 'node', args: [EMIT], stdout: { connection: 'a', path: '/p' } }), /read-only/, 'a run bridge on a read-only server');
  await ro.server.close();
});

test('the run cap: one at a time, and the next is refused until it exits', async () => {
  const { stream } = launchPolicy();
  const h = harness({ stream, caps: { maxLaunches: 1 } });
  const first = await h.call('run_open', { program: 'node', args: [EMIT, 'grandchild'] });
  assert.equal(first.isError, false, JSON.stringify(first.body));
  refused(await h.call('run_open', { program: 'node', args: [EMIT, 'flood', '1'] }), /at most 1 runs at once \(LIBTRACER_MCP_MAX_LAUNCHES\)/);
  await h.call('run_stop', { run: first.body.run });
  assert.equal((await h.call('run_open', { program: 'node', args: [EMIT, 'flood', '1'] })).isError, false);
  await h.server.close();
});

test('a run whose grandchild escapes to its own session and holds stdout: run_stop answers and frees the slot', async () => {
  const { wd, stream } = launchPolicy();
  const h = harness({ stream, caps: { maxLaunches: 1 } });
  const r = await h.call('run_open', { program: 'node', args: [EMIT, 'escape'] });
  assert.equal(r.isError, false, JSON.stringify(r.body));
  const grandchild = Number(await until(async () => (await h.call('run_status', { run: r.body.run })).body.stdout.tail.trim(), 5000, 'the grandchild pid'));
  try {
    const st = (await h.call('run_stop', { run: r.body.run })).body;
    assert.deepEqual([st.running, st.stopped, st.exit.signal], [false, true, 'SIGKILL']);
    assert.equal((await h.call('run_open', { program: 'node', args: [EMIT, 'flood', '1'] })).isError, false, 'the slot is free');
    // Without the sandbox the escaped grandchild outlives the run: the documented limit.
    assert.equal(gone(grandchild), false);
    await until(() => existsSync(join(wd, 'beat')), 3000, 'the escaped grandchild still beating');
  } finally {
    process.kill(grandchild, 'SIGKILL');
    await h.server.close();
  }
});

test('the bridge cap counts one bridge per run end, on two connections too', async () => {
  const { stream } = launchPolicy();
  const h = harness({ stream, caps: { maxBridges: 2 } });
  await h.call('connect', { name: 'a', url: 'ws://node-a' });
  await h.call('connect', { name: 'b', url: 'ws://node-b' });
  assert.equal((await h.call('bridge_open', { connection: 'a', path: '/p', direction: 'out', endpoint: 'unix:one.sock' })).isError, false);
  refused(
    await h.call('run_open', { program: 'node', args: [EMIT, 'flood', '1'], stdin: { connection: 'a', path: '/in' }, stdout: { connection: 'b', path: '/out' } }),
    /the server holds at most 2 bridges \(LIBTRACER_MCP_MAX_BRIDGES\)/,
    'two ends at cap - 1',
  );
  assert.equal((await h.call('bridge_stats')).body.bridges.length, 1, 'nothing opened for the refused run');
  await h.server.close();
});

test('startup refusals: a required sandbox that does not work, a program in the workdir, remote with no sandbox', () => {
  const wd = tempDir('lt-wd');
  assert.throws(() => harness({ stream: policy({ workdir: wd, programs: [{ path: process.execPath }], sandbox: 'require', bwrap: '/nonexistent/bwrap' }, { launch: true }) }), /sandbox is required and none: bwrap/);
  const inside = join(wd, 'tool');
  writeFileSync(inside, '');
  assert.throws(() => policy({ workdir: wd, programs: [{ path: inside }] }, { launch: true }), /lies inside the writable workdir/);
  const inspect = join(tempDir('lt-bin'), 'gst-inspect-1.0');
  writeFileSync(inspect, '');
  assert.throws(() => policy({ workdir: wd, programs: [{ path: inspect }] }, { launch: true }), /gst-inspect-1.0 needs an argPattern/);
  assert.throws(() => policy({ workdir: wd, programs: { path: inspect } }), /programs must be an array/);
  assert.throws(() => policy({ workdir: wd, env: ['A=1'] }), /env must be an object of strings/);
  assert.throws(() => policy({ workdir: wd, programs: [{ path: process.execPath }], sandbox: 'off' }, { launch: true, remote: true }), /--allow-launch with --allow-remote needs the sandbox/);
  assert.throws(() => harness({ stream: policy({ workdir: wd, programs: [{ path: process.execPath }], bwrap: '/nonexistent/bwrap' }, { launch: true, remote: true }) }), /needs a working sandbox/);
});

test('capture is bounded: the tail is kept and the dropped bytes counted; the launch and its exit are logged', async () => {
  const { stream } = launchPolicy();
  const h = harness({ stream, caps: { captureBytes: 1000 } });
  const r = await h.call('run_open', { program: 'node', args: [EMIT, 'flood', '100000'] });
  assert.equal(r.isError, false, JSON.stringify(r.body));
  assert.equal(r.body.sandbox, 'off (config)');
  const st = await finished(h.call, r.body.run);
  assert.equal(st.exit.code, 0);
  assert.deepEqual([st.stdout.tail.length, st.stdout.droppedBytes], [1000, 99000]);
  assert.deepEqual([st.stderr.tail, st.stderr.droppedBytes], ['e'.repeat(1000), 99000]);
  const log = (await h.call('run_status')).body.log;
  assert.deepEqual(log.map((e) => e.event), ['started', 'exited']);
  assert.deepEqual(log[0].argv, [process.execPath, EMIT, 'flood', '100000'], 'the program as resolved from the allowlist');
  assert.equal(log[1].code, 0);
  assert.equal(typeof log[1].durationMs, 'number');
  await h.server.close();
});

test('a timeout, and run_stop, kill the whole process group', async () => {
  const { stream } = launchPolicy();
  const h = harness({ stream });
  for (const how of ['timeout', 'stop']) {
    const r = await h.call('run_open', { program: 'node', args: [EMIT, 'grandchild'], timeoutS: how === 'timeout' ? 1 : 30 });
    assert.equal(r.isError, false, JSON.stringify(r.body));
    const grandchild = Number(await until(async () => (await h.call('run_status', { run: r.body.run })).body.stdout.tail.trim(), 5000, 'the grandchild pid'));
    assert.equal(gone(grandchild), false);
    const st = how === 'timeout'
      ? await finished(h.call, r.body.run)
      : (await h.call('run_stop', { run: r.body.run })).body;
    assert.equal(how === 'timeout' ? st.timedOut : st.stopped, true, how);
    assert.equal(st.exit.signal, 'SIGKILL', how);
    await until(() => gone(grandchild), 3000, `the grandchild gone after the ${how}`);
  }
  await h.server.close();
});

test('a run dies with a SIGKILLed server: setpriv --pdeathsig on Linux without the sandbox', { skip: process.platform === 'linux' && existsSync(SETPRIV) ? false : 'needs Linux and util-linux setpriv' }, async () => {
  const wd = tempDir('lt-wd');
  const f = join(tempDir('lt-cfg'), 'c.json');
  writeFileSync(f, JSON.stringify({ workdir: wd, programs: [{ path: process.execPath }], sandbox: 'off' }));
  const launcher = spawn(process.execPath, [fileURLToPath(new URL('./fixtures/launcher.mjs', import.meta.url)), f, EMIT], { stdio: ['ignore', 'pipe', 'inherit'] });
  let line = '';
  launcher.stdout.on('data', (c) => (line += c));
  const first = await until(() => line.includes('\n') && JSON.parse(line), 10000, 'the launch');
  assert.equal(first.orphanGuard, 'setpriv --pdeathsig KILL', JSON.stringify(first));
  assert.equal(gone(first.pid), false);
  launcher.kill('SIGKILL');
  await until(() => gone(first.pid), 5000, 'the run gone with its server');
});

test('a run wired to bridges: stdout feeds a path, a path feeds stdin; the bytes never reach the agent', async () => {
  const { stream } = launchPolicy();
  const h = harness({ stream });
  await h.call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await h.call('subscribe', { connection: 'a', path: '/frames' });
  const out = await h.call('run_open', { program: 'node', args: [EMIT, 'frames', '7', '300'], stdout: { connection: 'a', path: '/frames' } });
  assert.equal(out.isError, false, JSON.stringify(out.body));
  await until(async () => (await h.call('bridge_stats', { bridge: out.body.bridges.stdout })).body.messages === 7, 5000, '7 values');
  const got = (await h.call('collect', { connection: 'a', subscription: sub.body.subscription })).body.values;
  assert.deepEqual(got.map((v) => v.value.hex), [0, 1, 2, 3, 4, 5, 6].map((i) => Buffer.alloc(300, i).toString('hex')));
  assert.equal((await h.call('run_status', { run: out.body.run })).body.stdout, 'on a bridge');

  const counter = await h.call('run_open', { program: 'node', args: [EMIT, 'count', '3'], stdin: { connection: 'a', path: '/to-stdin' } });
  assert.equal(counter.isError, false, JSON.stringify(counter.body));
  for (const v of [1, 2, 3]) await h.call('write', { connection: 'a', path: '/to-stdin', type: 'u8', value: v });
  const st = await finished(h.call, counter.body.run);
  assert.equal(st.stdout.tail, '3\n');
  await h.server.close();
});

test('configFrom: the stream flags and the config file, and what it refuses at startup', () => {
  const dial = async () => {
    throw new Error('unused');
  };
  const file = (obj) => {
    const f = join(tempDir('lt-cfg'), 'c.json');
    writeFileSync(f, JSON.stringify(obj));
    return f;
  };
  const wd = tempDir('lt-wd');
  const c = configFrom(['--allow-launch', '--allow-remote', '--config', file({ workdir: wd, programs: [{ path: process.execPath }], allowedEndpoints: ['10.0.0.0/8'] })], {}, dial);
  assert.deepEqual([c.stream.allowLaunch, c.stream.allowRemote, c.stream.programs.length], [true, true, 1]);
  assert.equal(configFrom([], {}, dial).stream.allowLaunch, false);
  assert.throws(() => configFrom(['--allow-launch'], {}, dial), /--allow-launch needs a workdir/);
  assert.throws(() => configFrom(['--config', file({ shell: true })], {}, dial), /unknown key "shell"/);
  assert.throws(() => configFrom(['--config', file({ programs: [{ path: 'gst-launch-1.0' }] })], {}, dial), /absolute path/);
  assert.throws(() => configFrom(['--config', file({ allowedEndpoints: ['10.0.0.0/x'] })], {}, dial), /is not a CIDR block/);
  assert.throws(() => configFrom(['--config', file({ sandbox: 'maybe' })], {}, dial), /sandbox must be/);
  assert.throws(() => configFrom(['--config'], {}, dial), /unknown argument/);
});

// ----- the pipeline checks, on elements as gst-check.py reports them ------------------------

/** @brief An element as the checker reports it: `props` maps a name to `[value, isDefault, kind?, writeOnly?]`. */
function el(factory, props = {}, kind = 'element') {
  return {
    factory,
    source: kind === 'source',
    sink: kind === 'sink',
    props: Object.fromEntries(
      Object.entries(props).map(([k, [v, d, pk = typeof v === 'string' ? 'string' : 'scalar', wo = false]]) => [k, { v, d, k: pk, s: pk === 'string', ...(wo ? { wo } : {}) }]),
    ),
  };
}
const fdsink = el('fdsink', { fd: [1, true] }, 'sink');
const fdsrc = el('fdsrc', { fd: [0, true] }, 'source');
const both = { stdin: true, stdout: true };

test('pipeline refusals: each named, on the elements GStreamer parsed', () => {
  const wd = tempDir('lt-wd');
  const outside = tempDir('lt-outside');
  mkdirSync(join(wd, 'sub'));
  symlinkSync(outside, join(wd, 'link'));
  symlinkSync(join(outside, 'nothing'), join(wd, 'dangling'));
  const p = policy({
    workdir: wd,
    gst: { sources: ['videotestsrc', 'filesrc', 'udpsrc', 'souphttpsrc'], sinks: ['fakesink', 'filesink', 'udpsink'], elements: ['queue', 'queue2', 'myenc', 'x264enc', 'mp4mux', '3gppmux'] },

  });
  const net = /is a network element: a launched pipeline gets no network; put a bridge end there .* open a udp: or tcp: bridge/;
  const src = el('videotestsrc', {}, 'source');
  const cases = [
    [[el('filesrc', { location: [`${homedir()}/.ssh/id_rsa`, false] }, 'source'), fdsink], /filesrc location: ".*" is not inside the workdir$/, 'filesrc in $HOME'],
    [[src, el('filesink', { location: ['../escape.bin', false] }, 'sink'), fdsink], /filesink location: "\.\.\/escape\.bin" is not inside the workdir$/, 'filesink escaping by ..'],
    [[src, el('filesink', { location: ['sub/../../escape.bin', false] }, 'sink'), fdsink], /is not inside the workdir/, 'filesink escaping through a subfolder'],
    [[src, el('filesink', { location: ['link/out.bin', false] }, 'sink'), fdsink], /filesink location: "link\/out\.bin" is not inside the workdir$/, 'filesink escaping by a symlink'],
    [[src, el('filesink', { location: ['dangling', false] }, 'sink'), fdsink], /filesink location: "dangling" is not inside the workdir$/, 'filesink on a dangling symlink'],
    [[src, el('queue2', { 'temp-template': ['../spill-XXXXXX', false] }), fdsink], /queue2 temp-template: .* is not inside the workdir/, 'a queue2 spill file outside'],
    [[src, el('udpsink', { host: ['192.0.2.7', false] }, 'sink'), fdsink], net, 'udpsink, even on the list'],
    [[el('udpsrc', {}, 'source'), fdsink], net, 'udpsrc'],
    [[el('souphttpsrc', { location: ['http://192.0.2.5/feed', false] }, 'source'), fdsink], net, 'souphttpsrc'],
    [[src, el('identity'), fdsink], /element identity is not on the element allowlist/, 'an element not on the list'],
    [[el('v4l2src', {}, 'source'), fdsink], /element v4l2src is not on the source allowlist/, 'a source not on the list'],
    [[src, el('autovideosink', {}, 'sink'), fdsink], /element autovideosink is not on the sink allowlist/, 'a sink not on the list'],
    [[src, el('myenc', { 'stats-file': ['/etc/shadow', false] }), fdsink], /element myenc: property stats-file is outward and not one the server checks/, 'an outward property set'],
    [[src, el('x264enc', { 'option-string': ['dump-yuv=/tmp/frames.yuv', false] }), fdsink], /element x264enc: property option-string is refused when set/, 'x264enc option-string'],
    [[src, el('myenc', { 'preset-name': ['fast', false] }), fdsink], /element myenc: property preset-name is an unclassified string value/, 'an unclassified string set'],
    [[src, el('myenc', { sink: ['<GstBin>', false, 'object'] }), fdsink], /property sink is an unclassified object value/, 'a nested element in an element-valued property'],
    [[src, el('myenc', { 'muxer-properties': ['props, location=(string)/x', false, 'boxed'] }), fdsink], /property muxer-properties is an unclassified boxed value/, 'a structure property', both, ['videotestsrc', '!', 'myenc', 'muxer-properties=props,location=/x', '!', 'fdsink']],
    [[src, el('myenc', { names: ['a,b', false, 'strv'] }), fdsink], /property names is an unclassified strv value/, 'a string list', both, ['videotestsrc', '!', 'myenc', 'names=<a,b>', '!', 'fdsink']],
    [[src, el('myenc', { key: [null, true, 'string', true] }), fdsink], /property key is write-only/, 'a write-only property the pipeline sets', both, ['videotestsrc', '!', 'myenc', 'key=/etc/x', '!', 'fdsink']],
    [[src, el('mp4mux', { 'faststart-file': ['/home/victim/.bashrc', false] }), fdsink], /property faststart-file is the element's own and refused when set/, 'mp4mux faststart_file= set by the pipeline', both, ['videotestsrc', '!', 'mp4mux', 'faststart=true', 'faststart_file=/home/victim/.bashrc', '!', 'fdsink']],
    [[src, el('mp4mux', { 'faststart-file': ['/tmp/qtmux12x', false] }), fdsink], /faststart-file is the element's own/, 'a faststart-file not of the generated form'],
    [[src, el('3gppmux', { 'faststart-file': ['/home/victim/x', false] }), fdsink], /faststart-file is the element's own/, 'the same rule for the rest of the qtmux family'],
    [[src, el('myenc', { secret: [null, false, 'string', false] }), fdsink].map((e) => (e.factory === 'myenc' ? { ...e, props: { secret: { v: null, d: false, k: 'string', ur: true } } } : e)), /property secret could not be read back/, 'an unreadable property'],
    [[src, el('myenc', { 'secret-key': [null, true, 'string', true] }), fdsink], /property secret-key is write-only/, 'a write-only property spelt with _', both, ['videotestsrc', '!', 'myenc', 'secret_key=x', '!', 'fdsink']],
    [[src, el('myenc', { 'secret-key': [null, true, 'string', true] }), fdsink], /property secret-key is write-only/, 'a write-only property after (', both, ['videotestsrc', '!', 'fdsink', 'myenc.(secret-key=x', ')']],
    [[src, fdsink], /a preset \(`@preset=`\) is refused/, 'a preset', both, ['videotestsrc', '!', 'fdsink', 'myenc', '@preset=evil']],
    [[src, fdsink], /child property/, 'a child:: assignment', both, ['videotestsrc', '!', 'fdsink', 'fdsink0::fd=2']],
    [[src, el('fdsink', { fd: [2, false] }, 'sink')], /fdsink is a bridge end only/, 'fdsink to stderr'],
    [[fdsrc, el('fakesink', {}, 'sink')], /fdsrc is a bridge end only/, 'fdsrc with stdin not on a bridge', { stdin: false, stdout: true }],
    [[src, el('fakesink', {}, 'sink')], /starts or ends at a bridge/, 'no bridge end'],
  ];
  for (const [elements, re, what, wired = both, args = []] of cases) assert.throws(() => checkPipeline(p, elements, wired, args, '/tmp'), re, what);
  // What passes: the bridge ends, test sources, queues, a file inside the workdir, a harmless
  // string, a non-string unknown property, and outward or unclassified properties at their defaults.
  checkPipeline(p, [el('videotestsrc', { pattern: [1, false] }, 'source'), el('queue', { 'max-size-buffers': [3, false] }), el('myenc', { 'stats-file': ['x.log', true], 'preset-name': ['medium', true], 'writing-app': ['me', false] }), fdsink], both, [], '/tmp');
  checkPipeline(p, [fdsrc, el('filesink', { location: ['sub/out.bin', false] }, 'sink')], both, [], '/tmp');
  checkPipeline(p, [el('pipeline'), fdsrc, el('queue2', { 'temp-template': ['sub/spill-XXXXXX', false] }), fdsink], both, [], '/tmp');
  // An untouched mp4mux names its own faststart file, an unset write-only property and an unset object pass.
  checkPipeline(p, [src, el('mp4mux', { 'faststart-file': ['/tmp/qtmux-123', false] }), el('3gppmux', { 'faststart-file': ['/tmp/qtmux42', false] }), el('myenc', { key: [null, true, 'string', true], sink: [null, true, 'object'], matrix: ['<1,0>', true, 'boxed'], timebase: ['1/90000', false, 'other'] }), fdsink], both, ['videotestsrc', '!', 'mp4mux', '!', 'myenc', '!', 'fdsink'], '/tmp/');
});

test('the pipeline text: options only in front, the parser\'s arguments the one text, presets glued or not', () => {
  assert.deepEqual(splitGstArgs(['-q', '-e', 'fdsrc', '!', 'fdsink', 'x=-1']), { options: ['-q', '-e'], pipeline: ['fdsrc', '!', 'fdsink', 'x=-1'] });
  for (const args of [
    ['-q', 'fdsrc', '!', 'rsvgoverlay', 'location', '-q', '=/tmp/x.svg', '!', 'fdsink'],
    ['fdsrc', '!', 'rsvgoverlay', 'location', '-e', '=/tmp/x.svg', '!', 'fdsink'],
    ['-q', 'fdsrc', '!', 'fdsink', '--gst-debug=5'],
  ]) assert.throws(() => splitGstArgs(args), /reads as an option; options go in front/, args.join(' '));
  assert.throws(() => splitGstArgs(['-v', 'fdsrc']), /option -v is refused/);
  assert.throws(() => splitGstArgs(['--', 'fdsrc', '!', 'fdsink']), /option -- is refused/, '-- in front');
  assert.throws(() => splitGstArgs(['-q', 'fdsrc', '--', '!', 'fdsink']), /"--" reads as an option/, '-- later');
  for (const line of ['x264enc@preset=fast', 'x264enc @preset = fast', 'a @PRESET=x']) assert.throws(() => refuseText(line), /a preset/, line);
  refuseText('filesink location=@x');
  refuseText('fdsrc ! fdsink');
  assert.throws(() => checkPipeline(CLOSED_POLICY, [], { stdin: true, stdout: true }, ['-q', 'fdsrc'], '/tmp'), /carries an option/);
});

test('the property table: file, refused, outward and safe, and nothing else for a string', () => {
  assert.equal(propertyClass('filesink', 'location'), 'file');
  assert.equal(propertyClass('downloadbuffer', 'temp-template'), 'file');
  assert.equal(propertyClass('x264enc', 'option-string'), 'refused');
  assert.equal(propertyClass('ristsink', 'bonding-addresses'), 'refused');
  assert.equal(propertyClass('webrtcbin', 'stun-server'), 'refused');
  assert.equal(propertyClass('mp4mux', 'moov-recovery-file'), 'outward');
  assert.equal(propertyClass('matroskamux', 'writing-app'), 'safe');
  assert.equal(propertyClass('myenc', 'preset-name'), null);
  for (const f of ['udpsrc', 'udpsink', 'multiudpsink', 'tcpserversrc', 'tcpclientsink', 'souphttpsrc', 'rtspsrc', 'webrtcbin', 'srtsink', 'ristsrc', 'rtmp2sink', 'uridecodebin', 'playbin']) assert.match(f, NETWORK_ELEMENT, f);
  for (const f of ['rtph264pay', 'rtpjpegdepay', 'tee', 'queue', 'videotestsrc', 'fdsink']) assert.doesNotMatch(f, NETWORK_ELEMENT, f);
});

test('an in-bridge value over 64 KiB takes the long length form', async () => {
  let written = null;
  const client = fakeClient(async (_p, v) => {
    written = v;
  });
  const b = new Bridge({ id: 'b', client, deadline: () => ({}), path: '/p', direction: 'in', framing: 'length', queue: 2, maxFrameBytes: 1 << 20, endpoint: 'test' });
  const src = new PassThrough();
  b.attachStream(src);
  src.write(frame(Buffer.alloc(70000, 7)));
  await until(() => written !== null, 2000, 'the write');
  assert.deepEqual(written, encodeValue(Buffer.alloc(70000, 7), { longLength: true }));
  await b.close('test over');
});
