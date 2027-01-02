// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief libtracer-mcp against two live C++ host nodes over WebSocket (#3687).
 *
 * Every tool runs against `fwd_node_server --acl-fixture`: list, read of the value and each field,
 * describe, stats, a write refused without the write flag and accepted with it, an ACL refusal
 * surfaced as the node sent it, subscribe/collect/unsubscribe with a drop count, a probe, and a
 * three-size burst whose counts add up. Two connections to two nodes run interleaved, and one
 * node is killed mid-run without affecting the other.
 *
 * GUARDED on LIBTRACER_FWD_NODE_SERVER pointing at the built `fwd_node_server`, like the client's
 * interop test; ws-interop.yml's `fwd-interop` job builds it and sets the variable.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { appendFileSync, existsSync } from 'node:fs';
import { connect } from 'node:net';
import { once } from 'node:events';
import { fileURLToPath } from 'node:url';
import { LibtracerClient, encodeValue } from '@avatarsd-llc/libtracer-client';
import { LibtracerMcpServer, DEFAULT_CAPS, dialWs } from '../dist/index.js';
import { frame, harness, lengthFrames, policy, tempDir, until } from './stream-harness.mjs';

const SERVER = process.env.LIBTRACER_FWD_NODE_SERVER;
const skip = !SERVER || !existsSync(SERVER);

/** @brief Spawn one node and resolve `{ child, url }` once it prints its port. */
function startNode() {
  return new Promise((resolve, reject) => {
    const child = spawn(SERVER, ['--port', '0', '--timeout-ms', '60000', '--acl-fixture'], { stdio: ['ignore', 'pipe', 'inherit'] });
    let buf = '';
    const timer = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error('fwd_node_server printed no PORT= within 8 s'));
    }, 8000);
    child.stdout.on('data', (chunk) => {
      buf += chunk.toString('utf8');
      const m = buf.match(/PORT=(\d+)/);
      if (m) {
        clearTimeout(timer);
        resolve({ child, url: `ws://127.0.0.1:${m[1]}` });
      }
    });
    child.on('exit', (code) => {
      clearTimeout(timer);
      reject(new Error(`fwd_node_server exited early (code ${code})`));
    });
  });
}

/** @brief A server with the given flag; `call` returns `{ isError, body }`. */
function mcp(allowWrite, caps = {}) {
  const policy = { allowedEndpoints: ['127.0.0.1'] };
  const server = new LibtracerMcpServer({ allowWrite, requestTimeoutMs: 3000, caps: { ...DEFAULT_CAPS, ...caps }, policy, dial: dialWs });
  let id = 0;
  const call = async (name, args = {}) => {
    const r = await server.handle({ jsonrpc: '2.0', id: ++id, method: 'tools/call', params: { name, arguments: args } });
    return { isError: r.result.isError, body: r.result.structuredContent };
  };
  return { server, call };
}

/** @brief Either a result, or a refusal the node itself sent: never a server or client error. */
function answered(r, what) {
  if (r.isError) {
    assert.equal(r.body.error.source, 'node', `${what}: ${JSON.stringify(r.body)}`);
    assert.equal(typeof r.body.error.codeName, 'string', what);
  }
}

test(
  'every tool against two C++ host nodes over WebSocket',
  { skip: skip ? 'set LIBTRACER_FWD_NODE_SERVER to the built fwd_node_server binary' : false },
  async () => {
    const [na, nb] = await Promise.all([startNode(), startNode()]);
    const ro = mcp(false);
    const rw = mcp(true, { subscriptionBuffer: 2 });
    try {
      // Read-only server: reads work, the write is refused by the server before any frame.
      assert.equal((await ro.call('connect', { name: 'a', url: na.url })).isError, false);
      const refused = await ro.call('write', { connection: 'a', path: '/sensor/temp', type: 'u32', value: 7 });
      assert.equal(refused.isError, true);
      assert.equal(refused.body.error.source, 'server');
      assert.equal((await ro.call('read', { connection: 'a', path: '/sensor/temp' })).body.value.hex, 'cdab3412');

      const { call } = rw;
      assert.equal((await call('connect', { name: 'a', url: na.url })).isError, false);
      assert.equal((await call('connect', { name: 'b', url: nb.url })).isError, false);

      // list, read of the value and each field, describe, stats.
      const listed = await call('list', { connection: 'a', path: '/bench' });
      assert.equal(listed.isError, false, JSON.stringify(listed.body));
      assert.ok(JSON.stringify(listed.body.children).includes('"text":"sink"'), JSON.stringify(listed.body));
      const schema = await call('read', { connection: 'a', path: '/sensor/temp', field: ':schema' });
      assert.equal(schema.isError, false, JSON.stringify(schema.body));
      for (const field of [':acl', ':settings', ':subscribers[]', ':identity', ':children[]']) {
        answered(await call('read', { connection: 'a', path: '/sensor/temp', field }), field);
      }
      const described = await call('describe', { connection: 'a', path: '/locked' });
      assert.equal(described.isError, false);
      assert.ok('ok' in described.body.schema, 'describe carries the :schema');
      assert.ok('ok' in described.body.acl, 'the fixture subject may READ /locked, so its :acl is readable');
      const stats = await call('stats', { connection: 'a', path: '/sensor/temp', seam: 'router.drops' });
      assert.equal(stats.isError, false, JSON.stringify(stats.body));

      // write accepted with the flag; the ACL refusal comes back as the node sent it.
      assert.equal((await call('write', { connection: 'a', path: '/sensor/temp', type: 'u32', value: 0xc0ffee })).isError, false);
      assert.equal((await call('read', { connection: 'a', path: '/sensor/temp' })).body.value.hex, 'eeffc000');
      const denied = await call('write', { connection: 'a', path: '/locked', type: 'u32', value: 1 });
      assert.equal(denied.isError, true);
      assert.deepEqual([denied.body.error.source, denied.body.error.codeName], ['node', 'PERMISSION_DENIED']);

      // subscribe / collect / unsubscribe, with a drop count: 4 writes into a buffer of 2.
      const sub = await call('subscribe', { connection: 'a', path: '/sensor/temp' });
      assert.equal(sub.isError, false, JSON.stringify(sub.body));
      for (const v of [1, 2, 3, 4]) await call('write', { connection: 'a', path: '/sensor/temp', type: 'u32', value: v });
      let got;
      for (let i = 0; i < 200; i++) {
        got = await call('collect', { connection: 'a', subscription: sub.body.subscription });
        if (got.body.receivedTotal >= 4) break;
        await new Promise((r) => setTimeout(r, 25));
      }
      assert.equal(got.body.receivedTotal, 4);
      assert.equal(got.body.droppedTotal, 2);
      assert.deepEqual(got.body.values.map((v) => v.value.hex), ['03000000', '04000000']);
      assert.equal((await call('unsubscribe', { connection: 'a', subscription: sub.body.subscription })).isError, false);

      // probe and a three-size burst.
      const p = await call('probe', { connection: 'a', path: '/sensor/temp', count: 20, size: 16, rate: 1000 });
      assert.equal(p.body.succeeded, 20, JSON.stringify(p.body));
      const b = await call('burst', { connection: 'a', path: '/sensor/temp', count: 50, sizes: [16, 64, 1024], rate: 1000, returnPath: '/sensor/temp' });
      assert.equal(b.isError, false, JSON.stringify(b.body));
      assert.equal(b.body.rows.length, 3);
      assert.deepEqual(b.body.returnPathClear, { ok: true }, 'the return-path subscription was cleared');
      for (const r of b.body.rows) {
        assert.equal(r.failed, 0, JSON.stringify(r));
        assert.equal(r.sent, r.acknowledged + r.refused, JSON.stringify(r));
        assert.ok(r.received <= r.acknowledged);
      }
      const locked = await call('burst', { connection: 'a', path: '/locked', count: 10, sizes: [16, 64], rate: 1000 });
      assert.equal(locked.body.rows.length, 1, 'the run stops at the first refusal of the path');
      assert.equal(locked.body.rows[0].refusedBy.PERMISSION_DENIED >= 1, true);
      assert.equal(locked.body.rows[0].sent, locked.body.rows[0].acknowledged + locked.body.rows[0].refused + locked.body.rows[0].failed);

      // Interleaved calls on both connections, then node b dies mid-run; a is unaffected.
      const mixed = await Promise.all(
        Array.from({ length: 10 }, (_, i) => call('read', { connection: i % 2 ? 'b' : 'a', path: '/sensor/temp' })),
      );
      assert.ok(mixed.every((r) => !r.isError), JSON.stringify(mixed.filter((r) => r.isError)));
      nb.child.kill('SIGKILL');
      const during = await Promise.all([
        call('probe', { connection: 'b', path: '/sensor/temp', count: 50, size: 16, rate: 400 }),
        call('probe', { connection: 'a', path: '/sensor/temp', count: 50, size: 16, rate: 400 }),
      ]);
      assert.equal(during[1].body.succeeded, 50, 'a kept working while b went down');
      const after = await call('read', { connection: 'a', path: '/sensor/temp' });
      assert.equal(after.isError, false);
    } finally {
      await ro.server.close();
      await rw.server.close();
      na.child.kill('SIGKILL');
      nb.child.kill('SIGKILL');
    }
  },
);

// ----- stream bridges against the C++ host node (#3691) --------------------------------------

const GST_ON = process.env.LIBTRACER_TEST_GST === '1';
const PIPE = fileURLToPath(new URL('../dist/pipe.js', import.meta.url));

/** @brief A server with the stream tools over real WebSocket dials; gst-launch-1.0 may be launched when GStreamer is on. */
function streamServer() {
  const wd = tempDir('lt-wd');
  const programs = GST_ON ? [{ path: '/usr/bin/gst-launch-1.0' }] : [];
  return { wd, ...harness({ dial: dialWs, stream: policy({ workdir: wd, programs, allowedEndpoints: ['127.0.0.1'] }, { launch: GST_ON }) }) };
}

/** @brief Connect to a bridge's unix socket and collect what it sends. */
async function reader(path) {
  const sock = connect(path);
  const got = { buf: Buffer.alloc(0), sock, at: [] };
  sock.on('data', (c) => (got.buf = Buffer.concat([got.buf, c])));
  await once(sock, 'connect');
  return got;
}

test(
  'bridges each way against the C++ host node: N length-prefixed values out intact, N frames in received',
  { skip: skip ? 'set LIBTRACER_FWD_NODE_SERVER to the built fwd_node_server binary' : false },
  async () => {
    const node = await startNode();
    const { call, server } = streamServer();
    try {
      assert.equal((await call('connect', { name: 'a', url: node.url })).isError, false);
      const out = await call('bridge_open', { connection: 'a', path: '/sensor/temp', direction: 'out', endpoint: 'unix:out.sock' });
      assert.equal(out.isError, false, JSON.stringify(out.body));
      const r = await reader(out.body.bound.path);
      const sent = [];
      for (let i = 0; i < 20; i++) {
        const hex = Buffer.alloc(64 + i, i).toString('hex');
        sent.push(hex);
        assert.equal((await call('write', { connection: 'a', path: '/sensor/temp', type: 'bytes', value: hex })).isError, false);
      }
      await until(() => lengthFrames(r.buf).length >= 20, 5000, '20 frames');
      assert.deepEqual(lengthFrames(r.buf).slice(-20).map((f) => f.payload.toString('hex')), sent);

      const sub = await call('subscribe', { connection: 'a', path: '/sensor/temp' });
      const inb = await call('bridge_open', { connection: 'a', path: '/sensor/temp', direction: 'in', endpoint: 'unix:in.sock' });
      assert.equal(inb.isError, false, JSON.stringify(inb.body));
      const w = connect(inb.body.bound.path);
      await once(w, 'connect');
      for (let i = 0; i < 20; i++) w.write(frame(Buffer.alloc(32, 100 + i)));
      await until(async () => (await call('bridge_stats', { bridge: inb.body.bridge })).body.messages === 20, 5000, '20 writes acknowledged');
      const got = (await call('collect', { connection: 'a', subscription: sub.body.subscription })).body.values;
      assert.deepEqual(got.map((v) => v.value.hex), Array.from({ length: 20 }, (_, i) => Buffer.alloc(32, 100 + i).toString('hex')));
      w.destroy();
      r.sock.destroy();
    } finally {
      await server.close();
      node.child.kill('SIGKILL');
    }
  },
);

test(
  'run_open: gst-launch-1.0 videotestsrc num-buffers=N ! fdsink, stdout on an in-bridge to the C++ host node, N values arrive',
  { skip: skip || !GST_ON ? 'set LIBTRACER_FWD_NODE_SERVER and LIBTRACER_TEST_GST=1' : false },
  async () => {
    const node = await startNode();
    const { call, server } = streamServer();
    try {
      await call('connect', { name: 'a', url: node.url });
      const sub = await call('subscribe', { connection: 'a', path: '/sensor/temp' });
      const N = 12;
      const r = await call('run_open', {
        program: 'gst-launch-1.0',
        args: `-q videotestsrc num-buffers=${N} ! video/x-raw,format=GRAY8,width=32,height=16 ! fdsink`.split(' '),
        stdout: { connection: 'a', path: '/sensor/temp', framing: 'raw', frameBytes: 512 },
      });
      assert.equal(r.isError, false, JSON.stringify(r.body));
      await until(async () => (await call('bridge_stats', { bridge: r.body.bridges.stdout })).body.messages === N, 20000, `${N} values`);
      const got = (await call('collect', { connection: 'a', subscription: sub.body.subscription })).body.values;
      assert.equal(got.length, N);
      assert.ok(got.every((v) => v.value.hex.length === 1024));
      // The values can all land before the process's exit is seen; the log is read after it.
      await until(async () => !(await call('run_status', { run: r.body.run })).body.running, 10000, 'gst-launch-1.0 to exit');
      const log = (await call('run_status')).body.log;
      assert.deepEqual(log.map((e) => e.event), ['started', 'exited']);
      assert.equal(log[1].code, 0);
    } finally {
      await server.close();
      node.child.kill('SIGKILL');
    }
  },
);

test(
  'the remote-capture recipe: a remote udpsink feeds a udp: in-bridge here, and a launched pipeline reads it through fdsrc',
  { skip: skip || !GST_ON ? 'set LIBTRACER_FWD_NODE_SERVER and LIBTRACER_TEST_GST=1' : false },
  async () => {
    const node = await startNode();
    const { call, server } = streamServer();
    const N = 10;
    let sender = null;
    try {
      await call('connect', { name: 'a', url: node.url });
      // Here: the local pipeline reads the vertex through its bridge source, with no network.
      const local = await call('run_open', {
        program: 'gst-launch-1.0',
        args: '-q fdsrc ! fakesink'.split(' '),
        stdin: { connection: 'a', path: '/sensor/temp', framing: 'raw' },
      });
      assert.equal(local.isError, false, JSON.stringify(local.body));
      // Here: the in-bridge the remote node sends to, a udp: endpoint on allowedEndpoints.
      const inb = await call('bridge_open', { connection: 'a', path: '/sensor/temp', direction: 'in', endpoint: 'udp:127.0.0.1:0', framing: 'raw' });
      assert.equal(inb.isError, false, JSON.stringify(inb.body));
      // There: the remote node's pipeline, one 128-byte frame per datagram.
      sender = spawn('/usr/bin/gst-launch-1.0', ['-q', 'videotestsrc', `num-buffers=${N}`, '!', 'video/x-raw,format=GRAY8,width=16,height=8,framerate=100/1', '!', 'udpsink', 'host=127.0.0.1', `port=${inb.body.bound.port}`], { stdio: 'inherit' });
      await until(async () => (await call('bridge_stats', { bridge: inb.body.bridge })).body.messages === N, 20000, `${N} datagrams written to the vertex`);
      await until(async () => (await call('bridge_stats', { bridge: local.body.bridges.stdin })).body.messages === N, 10000, `${N} values into the local pipeline`);
      assert.equal((await call('run_status', { run: local.body.run })).body.running, true, 'the local pipeline is consuming');
      await call('run_stop', { run: local.body.run });
    } finally {
      sender?.kill('SIGKILL');
      await server.close();
      node.child.kill('SIGKILL');
    }
  },
);

test(
  'libtracer-pipe sub piped into gst-launch-1.0 fdsrc ! fakesink carries every message',
  { skip: skip || !GST_ON ? 'set LIBTRACER_FWD_NODE_SERVER and LIBTRACER_TEST_GST=1' : false },
  async () => {
    const node = await startNode();
    const link = await dialWs(node.url, { ...DEFAULT_CAPS, maxInboundFrameBytes: 4 << 20 });
    const client = new LibtracerClient(link);
    const N = 50;
    try {
      const sub = spawn(process.execPath, [PIPE, 'sub', node.url, '/sensor/temp', '--count', String(N)], { stdio: ['ignore', 'pipe', 'pipe'] });
      const gst = spawn('/usr/bin/gst-launch-1.0', ['-q', 'fdsrc', '!', 'fakesink'], { stdio: ['pipe', 'inherit', 'inherit'] });
      // Taken at spawn: either may exit before the writes below finish.
      const exits = [sub, gst].map((c) => once(c, 'exit'));
      // A tap between the two counts the length-prefixed messages on their way into GStreamer.
      let buf = Buffer.alloc(0);
      let count = 0;
      sub.stdout.on('data', (c) => {
        gst.stdin.write(c);
        buf = Buffer.concat([buf, c]);
        const frames = lengthFrames(buf);
        count += frames.length;
        buf = buf.subarray(frames.reduce((n, f) => n + 4 + f.payload.length, 0));
      });
      sub.stdout.on('end', () => gst.stdin.end());
      let err = '';
      sub.stderr.on('data', (c) => (err += c));
      await until(() => err.includes('subscribed'), 8000, 'the subscription');
      for (let i = 0; i < N; i++) await client.write('/sensor/temp', encodeValue(Buffer.alloc(1024, i)), { signal: AbortSignal.timeout(5000) });
      const [[subCode], [gstCode]] = await Promise.all(exits);
      assert.deepEqual([subCode, gstCode, count], [0, 0, N], err);
      assert.match(err, new RegExp(`"messages":${N},"bytes":${N * 1024},"drops":0`));
    } finally {
      await link.close();
      node.child.kill('SIGKILL');
    }
  },
);

test(
  'throughput: an out-bridge from the C++ host node to a unix socket at 1 KiB, 64 KiB and 1 MiB',
  { skip: skip ? 'set LIBTRACER_FWD_NODE_SERVER to the built fwd_node_server binary' : false },
  async () => {
    const node = await startNode();
    const { call, server } = streamServer();
    const rows = ['| frame | sent | acked | first failure | delivered | msg/s | bytes/s | drops |', '| --- | --- | --- | --- | --- | --- | --- | --- |'];
    try {
      for (const [size, n] of [[1024, 400], [65536, 100], [1 << 20, 20]]) {
        // A fresh link per size: a node that refuses a frame size by closing its link costs
        // that row only.
        assert.equal((await call('connect', { name: 'a', url: node.url })).isError, false);
        const link = await dialWs(node.url, { ...DEFAULT_CAPS, maxInboundFrameBytes: 4 << 20 });
        const client = new LibtracerClient(link);
        const out = await call('bridge_open', { connection: 'a', path: '/sensor/temp', direction: 'out', endpoint: `unix:t${size}.sock` });
        assert.equal(out.isError, false, JSON.stringify(out.body));
        const r = await reader(out.body.bound.path);
        let acked = 0;
        let failure = '';
        const t0 = process.hrtime.bigint();
        for (let i = 0; i < n && failure === ''; i++) {
          await client.write('/sensor/temp', encodeValue(Buffer.alloc(size, i), { longLength: size > 0xff00 }), { signal: AbortSignal.timeout(3000) }).then(
            () => acked++,
            (err) => (failure = err.codeName ?? err.message),
          );
        }
        const stats = async () => (await call('bridge_stats', { bridge: out.body.bridge })).body;
        // Every acknowledged write should be delivered; wait for it, but a delivery the node itself
        // drops is its count, not the bridge's, so the row reports what arrived.
        await until(async () => (await stats()).messages >= acked, 5000, 'the deliveries').catch(() => undefined);
        const st = await stats();
        const s = Number(process.hrtime.bigint() - t0) / 1e9;
        const delivered = st.messages ?? `bridge gone: ${st.error?.message}`;
        rows.push(`| ${size} | ${acked + (failure ? 1 : 0)} | ${acked} | ${failure || '-'} | ${delivered} | ${Math.round((st.messages ?? 0) / s)} | ${Math.round((st.bytes ?? 0) / s)} | ${st.drops ?? '-'} |`);
        if (size === 1024) assert.deepEqual([acked, st.drops, st.refusals], [n, 0, 0], JSON.stringify(st));
        if (typeof st.messages === 'number') assert.ok(st.messages <= acked, JSON.stringify(st));
        await call('bridge_close', { bridge: out.body.bridge });
        r.sock.destroy();
        await link.close();
      }
    } finally {
      const table = rows.join('\n');
      console.log(table);
      if (process.env.GITHUB_STEP_SUMMARY) appendFileSync(process.env.GITHUB_STEP_SUMMARY, `\n### Stream bridge throughput (#3691)\n\n${table}\n`);
      await server.close();
      node.child.kill('SIGKILL');
    }
  },
);
