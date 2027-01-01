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
import { existsSync } from 'node:fs';
import { LibtracerMcpServer, DEFAULT_CAPS, dialWs } from '../dist/index.js';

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
