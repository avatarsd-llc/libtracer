// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief #56 / RFC-0004 — END-TO-END client interop: the TypeScript
 * LibtracerClient drives the path-addressed operations over real `FWD`
 * frames against a live C++ graph-backed node (`fwd_node_server`) over a
 * genuine ws socket, and matches the node's reply writes (RFC-0030 §8, §9) and
 * its deliveries.
 *
 * This is the web-UI<->device proof:
 *   - read           -> RESULT carries the seeded VALUE
 *   - write + read    -> the value is stored and reads back
 *   - subscribe       -> the REAL producer fan-out (#136): the transient-local LATCH
 *                        delivers the current value, then a fresh producer WRITE fans
 *                        out a live delivery — both via fwd_router's sink, no fake
 *   - readField :subscribers[] -> a POINT wrapper of the registered SUBSCRIBER
 *   - unsubscribe     -> the guarded clear leaves the producer no edge; a stale one
 *                        (the slot reused under a new generation) clears nothing
 *   - an aborted read -> rejects with the caller's reason; the node's late reply write
 *                        names an ended token, is dropped and counted, and the next read
 *                        is answered
 *
 * GUARDED on LIBTRACER_FWD_NODE_SERVER pointing at the built `fwd_node_server`
 * binary (a CMake target). Plain `npm test` without it SKIPS gracefully; the CI
 * `fwd-interop` job builds the binary and sets the env var. No fixed sleeps: the
 * PORT= line and every reply/delivery are awaited behind deadlines.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { existsSync } from 'node:fs';
import { WebSocket } from 'ws';
import { TransportWs } from '@avatarsd-llc/libtracer-ws';
import { TYPE } from '@avatarsd-llc/libtracer';
import {
  LibtracerClient,
  FwdError,
  encodeValue,
  decodeFwd,
  entryLevel,
  DELIVERY_DURABILITY_REQUEST,
} from '../dist/index.js';

const SERVER = process.env.LIBTRACER_FWD_NODE_SERVER;
const skip = !SERVER || !existsSync(SERVER);

/** @brief Constants the C++ harness pins (keep in sync with fwd_node_server.cpp). */
const SEEDED_TEMP = 0x1234abcd;
const WRITTEN = 0x00c0ffee;
/**
 * @brief The producer's current sample (latched on subscribe) and a later
 * sample (write-driven fan-out). These are written by the client; the server
 * only seeds SEEDED_TEMP.
 */
const PUSHED_SAMPLE = 0xcafebabe;
const SECOND_SAMPLE = 0xfeed0bad;

/** @brief Little-endian u32 bytes. */
function le32(v) {
  const b = new Uint8Array(4);
  new DataView(b.buffer).setUint32(0, v >>> 0, true);
  return b;
}

/** @brief Byte-for-byte equality. @param {Uint8Array} a @param {Uint8Array} b */
function sameBytes(a, b) {
  return a.length === b.length && a.every((x, i) => x === b[i]);
}

/**
 * @brief Spawn the C++ fwd_node_server and resolve `{ child, port }` once its
 * `PORT=<n>` line lands on stdout, behind a deadline.
 *
 * Rejects (and kills) if the line never arrives or the process dies first.
 */
function startServer(deadlineMs = 8000) {
  return new Promise((resolve, reject) => {
    const child = spawn(SERVER, ['--port', '0', '--timeout-ms', '20000'], {
      stdio: ['ignore', 'pipe', 'inherit'],
    });
    let buf = '';
    let settled = false;
    const timer = setTimeout(() => {
      if (settled) return;
      settled = true;
      child.kill('SIGKILL');
      reject(new Error('fwd_node_server did not print PORT= within deadline'));
    }, deadlineMs);

    child.stdout.on('data', (chunk) => {
      buf += chunk.toString('utf8');
      const m = buf.match(/PORT=(\d+)/);
      if (m && !settled) {
        settled = true;
        clearTimeout(timer);
        resolve({ child, port: Number(m[1]) });
      }
    });
    child.on('exit', (code) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      reject(new Error(`fwd_node_server exited early (code ${code})`));
    });
    child.on('error', (err) => {
      if (settled) return;
      settled = true;
      clearTimeout(timer);
      reject(err);
    });
  });
}

/** @brief Resolve once the child has fully exited, behind a deadline. */
function waitExit(child, ms = 4000) {
  return new Promise((resolve) => {
    if (child.exitCode !== null || child.signalCode !== null) {
      resolve();
      return;
    }
    const timer = setTimeout(() => {
      child.kill('SIGKILL');
      resolve();
    }, ms);
    child.once('exit', () => {
      clearTimeout(timer);
      resolve();
    });
  });
}

test(
  'TS LibtracerClient drives read/write/await/readField/subscribe over FWD against a live C++ node',
  { skip: skip ? 'set LIBTRACER_FWD_NODE_SERVER to the built fwd_node_server binary' : false },
  async () => {
    const { child, port } = await startServer();
    const transport = new TransportWs(`ws://127.0.0.1:${port}`, { WebSocket });
    await transport.connect();
    const client = new LibtracerClient(transport);

    try {
      // 1) read — RESULT carries the seeded VALUE byte-exact.
      const read1 = await client.read('/sensor/temp');
      assert.equal(read1.type, TYPE.VALUE);
      assert.ok(sameBytes(read1.payload, le32(SEEDED_TEMP)), 'seeded read');

      // 2) write then read-back — the value is stored on the live vertex.
      await client.write('/sensor/temp', encodeValue(le32(WRITTEN)));
      const read2 = await client.read('/sensor/temp');
      assert.ok(sameBytes(read2.payload, le32(WRITTEN)), 'written value reads back');

      // 3) subscribe — the REAL #136 producer fan-out. The subscribe REQUESTS durability
      //    (RFC-0022 §3.A bit 5), so the producer LATCHES its current value (delivery #1);
      //    a later producer WRITE then fans out a live delivery (#2). Both arrive via the
      //    handler (registered before the ack, so neither is dropped). We set the current
      //    sample just before subscribing so delivery #1 is a known, distinct value.
      await client.write('/sensor/temp', encodeValue(le32(PUSHED_SAMPLE)));
      const deliveries = [];
      let resolveTwo;
      const gotTwo = new Promise((res, rej) => {
        const timer = setTimeout(() => rej(new Error('expected 2 deliveries within deadline')), 5000);
        resolveTwo = () => {
          clearTimeout(timer);
          res();
        };
      });
      const { entry, unsubscribe } = await client.subscribe(
        '/sensor/temp',
        (value) => {
          deliveries.push(value);
          if (deliveries.length === 2) resolveTwo();
        },
        { deliveryPolicy: DELIVERY_DURABILITY_REQUEST },
      );
      // A fresh producer write — fans out a live delivery to the subscribed client.
      await client.write('/sensor/temp', encodeValue(le32(SECOND_SAMPLE)));
      await gotTwo;
      assert.ok(sameBytes(deliveries[0], le32(PUSHED_SAMPLE)), 'durability_request latch on subscribe');
      assert.ok(sameBytes(deliveries[1], le32(SECOND_SAMPLE)), 'live write-driven fan-out delivery');
      assert.ok(entry.generation !== 0, 'the producer answers the entry it installed');

      // 4) readField :subscribers[] — a POINT wrapper holding the registered SUBSCRIBER.
      const edges = async () => (await client.readField('/sensor/temp', ':subscribers[]')).children.length;
      const subs = await client.readField('/sensor/temp', ':subscribers[]');
      assert.equal(subs.type, TYPE.POINT, ':subscribers[] read returns a POINT wrapper');
      assert.equal(subs.children.length, 1, 'the registered subscriber is present');

      // 5) unsubscribe — the guarded clear (#3515): the producer holds no edge afterwards.
      await unsubscribe();
      assert.equal(await edges(), 0, 'after unsubscribe the producer holds no edge');
      await assert.rejects(
        client.readField('/sensor/temp', [entryLevel(entry)]),
        (err) => err instanceof FwdError && err.codeName === 'NOT_FOUND',
      );

      // 6) a stale unsubscribe clears nothing: a new subscription (in the freed slot, when the
      //    producer reuses it) has a new generation, and the old handle's clear answers
      //    NOT_FOUND and leaves it installed.
      const again = await client.subscribe('/sensor/temp', () => {});
      assert.notEqual(again.entry.generation, entry.generation, 'a new entry, a new generation');
      await assert.rejects(unsubscribe(), (err) => err instanceof FwdError && err.codeName === 'NOT_FOUND');
      assert.equal(await edges(), 1, 'the stale clear left the new edge installed');
      await again.unsubscribe();
      assert.equal(await edges(), 0);

      // 7) two subscriptions of ONE client to one producer are two entries, and each delivers:
      //    their return addresses differ, so the producer folds neither (RFC-0021 Amendment 3,
      //    rule 7).
      const both = [[], []];
      const pair = [];
      for (const seen of both)
        pair.push(await client.subscribe('/sensor/temp', (value) => seen.push(new Uint8Array(value))));
      assert.notDeepEqual(pair[0].entry, pair[1].entry, 'two identities');
      assert.equal(await edges(), 2);
      await client.write('/sensor/temp', encodeValue(le32(PUSHED_SAMPLE)));
      const deadline = Date.now() + 5000;
      while (both.some((seen) => seen.length === 0) && Date.now() < deadline)
        await new Promise((r) => setTimeout(r, 10));
      assert.deepEqual(both, [[le32(PUSHED_SAMPLE)], [le32(PUSHED_SAMPLE)]], 'each handler, once');
      for (const { unsubscribe: end } of pair) await end();
      assert.equal(await edges(), 0);

      // 8) the caller's clock ends a request (RFC-0030 §9.4): the read is on the wire before
      //    the abort, so the node still answers it, and that late reply write matches nothing.
      const before = client.replyUnmatched;
      const ac = new AbortController();
      const aborted = client.read('/sensor/temp', { signal: ac.signal });
      ac.abort(new Error('deadline'));
      await assert.rejects(aborted, /deadline/);
      const late = Date.now() + 5000;
      while (client.replyUnmatched === before && Date.now() < late) await new Promise((r) => setTimeout(r, 10));
      assert.equal(client.replyUnmatched, before + 1, 'the late reply was dropped and counted');
      assert.ok(sameBytes((await client.read('/sensor/temp')).payload, le32(PUSHED_SAMPLE)), 'the next read is answered');
    } finally {
      await transport.close();
      child.kill('SIGTERM');
      await waitExit(child);
    }
  },
);

test(
  'TS LibtracerClient writes by the PAIR the live C++ node taught (RFC-0029 §6.2, #3186)',
  { skip: skip ? 'set LIBTRACER_FWD_NODE_SERVER to the built fwd_node_server binary' : false },
  async () => {
    const { child, port } = await startServer();
    const transport = new TransportWs(`ws://127.0.0.1:${port}`, { WebSocket });
    await transport.connect();
    // Record each request's dst body as it leaves, to see which spelling went out.
    const sentDst = [];
    const send = transport.send.bind(transport);
    transport.send = (frame) => {
      sentDst.push(decodeFwd(frame).dst.payload);
      send(frame);
    };
    const client = new LibtracerClient(transport);

    try {
      await client.write('/sensor/temp', encodeValue(le32(WRITTEN)));
      await client.write('/sensor/temp', encodeValue(le32(SECOND_SAMPLE)));
      const back = await client.read('/sensor/temp');
      assert.ok(sameBytes(back.payload, le32(SECOND_SAMPLE)), 'the write by the PAIR was applied');
      assert.equal(sentDst[0][0], 'sensor'.length, 'the first write is canonical');
      assert.deepEqual([...sentDst[1].subarray(0, 3)], [0x00, 0x16, 0x08], 'the second is one PAIR');
      assert.equal(sentDst[1].length, 11, 'and nothing else');
    } finally {
      await transport.close();
      child.kill('SIGTERM');
      await waitExit(child);
    }
  },
);
