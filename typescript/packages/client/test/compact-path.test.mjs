// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief #3186 (WS writer fast path): the client learns the compact PATH element from a write's
 * acknowledgement and spells later writes to the same path with it; on `NOT_FOUND` it drops the
 * chain and sends the write again by the canonical path (RFC-0029 §6.2, §6.3).
 *
 * The node here is a fake that answers the way the core router does: an acknowledgement's `0x15`
 * chain is the target's PAIR (`00 16 08 <u32 index> <u32 generation>`), a PAIR that names no
 * live vertex answers `NOT_FOUND`, and a refusal echoes the refused `dst` as its `0x15` seed
 * (RFC-0030 §8.7). The same flow
 * against the real node is `interop.test.mjs`'s compact-path case.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { TYPE } from '@avatarsd-llc/libtracer';
import {
  LibtracerClient,
  FwdError,
  encodeValue,
  decodeFwd,
  learnedChain,
  pathSegments,
  FWD_ERROR,
} from '../dist/index.js';
import { ACK, errorOutcome, replyTo } from './reply-helpers.mjs';

const bare = (type, payload) => ({
  type,
  opt: { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false },
  payload,
  children: [],
  trailer: null,
});

/** @brief A PAIR record's bytes: `00 16 08 <u32 index LE> <u32 generation LE>`. */
function pairBody(index, generation) {
  const b = new Uint8Array(11);
  b.set([0x00, 0x16, 0x08]);
  const v = new DataView(b.buffer);
  v.setUint32(3, index, true);
  v.setUint32(7, generation, true);
  return b;
}

/** @brief The (index, generation) a body of exactly one PAIR record names, else `null`. */
function pairOf(body) {
  if (body.length !== 11 || body[0] !== 0x00 || body[1] !== 0x16 || body[2] !== 0x08) return null;
  const v = new DataView(body.buffer, body.byteOffset, body.length);
  return { index: v.getUint32(3, true), generation: v.getUint32(7, true) };
}

/**
 * @brief A one-node graph behind an in-memory transport. Each vertex has a slot index and a
 * generation; `retire(path)` moves the path to a new generation, as a retire and re-register
 * does. It answers every WRITE on the next microtask.
 */
class FakeNode {
  constructor() {
    this.receiver = null;
    this.vertices = new Map(); // path -> { index, generation, value }
    this.requests = []; // every request's dst body, in order
  }
  add(path, index) {
    this.vertices.set(path, { index, generation: 1, value: null });
  }
  retire(path) {
    this.vertices.get(path).generation += 1;
  }
  onFrame(receiver) {
    this.receiver = receiver;
  }
  send(frame) {
    const req = decodeFwd(frame);
    this.requests.push(req.dst.payload);
    queueMicrotask(() => this.receiver(this.answer(req, frame)));
  }
  answer(req, frame) {
    const pair = pairOf(req.dst.payload);
    const hit = [...this.vertices.entries()].find(([path, v]) =>
      pair === null
        ? path === pathSegments(req.dst).join('/')
        : v.index === pair.index && v.generation === pair.generation,
    );
    const ok = hit !== undefined;
    if (ok) hit[1].value = req.payload.payload;
    // Success: the terminus's PAIR. Refusal: the refused dst, echoed.
    return ok
      ? replyTo(frame, ACK, pairBody(hit[1].index, hit[1].generation))
      : replyTo(frame, errorOutcome(FWD_ERROR.NOT_FOUND), req.dst.payload);
  }
}

const value = (b) => encodeValue(Uint8Array.of(b));
const canonical = (segs) => {
  const parts = segs.map((s) => [s.length, ...new TextEncoder().encode(s)]);
  return Uint8Array.from(parts.flat());
};

test('a write by the canonical path teaches the PAIR; the next write to that path spells it', async () => {
  const node = new FakeNode();
  node.add('sensor/temp', 7);
  const c = new LibtracerClient(node);

  await c.write('/sensor/temp', value(1));
  await c.write('/sensor/temp', value(2));
  await c.write(['sensor', 'temp'], value(3));

  assert.deepEqual(node.requests[0], canonical(['sensor', 'temp']), 'the first write is canonical');
  assert.deepEqual(node.requests[1], pairBody(7, 1), 'the second write is the learned PAIR');
  assert.deepEqual(node.requests[2], pairBody(7, 1), 'and so is a write spelled as segments');
  assert.deepEqual(node.vertices.get('sensor/temp').value, Uint8Array.of(3));
  assert.ok(node.requests[1].length < node.requests[0].length, 'the PAIR is the shorter dst');
});

test('the chain is per path: another path is written canonically until it learns its own', async () => {
  const node = new FakeNode();
  node.add('device/alpha', 1);
  node.add('device/bravo', 2);
  const c = new LibtracerClient(node);

  await c.write('/device/alpha', value(1));
  await c.write('/device/bravo', value(1));
  await c.write('/device/bravo', value(2));
  await c.write('/device/alpha', value(2));

  assert.deepEqual(node.requests, [canonical(['device', 'alpha']), canonical(['device', 'bravo']), pairBody(2, 1), pairBody(1, 1)]);
});

test('NOT_FOUND on a stale PAIR: the write is sent again by the canonical path, which re-teaches', async () => {
  const node = new FakeNode();
  node.add('sensor/temp', 7);
  const c = new LibtracerClient(node);

  await c.write('/sensor/temp', value(1));
  node.retire('sensor/temp');
  await c.write('/sensor/temp', value(2)); // resolves: the fallback was applied
  await c.write('/sensor/temp', value(3));

  assert.deepEqual(node.requests, [
    canonical(['sensor', 'temp']),
    pairBody(7, 1), // stale: NOT_FOUND
    canonical(['sensor', 'temp']), // the one fallback
    pairBody(7, 2), // the re-taught PAIR
  ]);
  assert.deepEqual(node.vertices.get('sensor/temp').value, Uint8Array.of(3));
});

test('NOT_FOUND on an unknown index falls back the same way', async () => {
  const node = new FakeNode();
  node.add('device/xray0', 9);
  const c = new LibtracerClient(node);
  await c.write('/device/xray0', value(1));
  // The node restarted and handed out new slots: the old index names nothing now.
  node.vertices.get('device/xray0').index = 42;
  await c.write('/device/xray0', value(2));
  assert.deepEqual(node.requests.slice(1), [pairBody(9, 1), canonical(['device', 'xray0'])]);
  await c.write('/device/xray0', value(3));
  assert.deepEqual(node.requests[3], pairBody(42, 1));
});

test('a canonical NOT_FOUND is the caller\'s error, sent once and nothing learned', async () => {
  const node = new FakeNode();
  const c = new LibtracerClient(node);
  await assert.rejects(c.write('/missing', value(1)), (err) => err instanceof FwdError && err.code === FWD_ERROR.NOT_FOUND);
  await assert.rejects(c.write('/missing', value(1)), FwdError);
  assert.deepEqual(node.requests, [canonical(['missing']), canonical(['missing'])]);
});

test('if the fallback also answers NOT_FOUND, the caller sees it and the next write is canonical', async () => {
  const node = new FakeNode();
  node.add('device/gone0', 3);
  const c = new LibtracerClient(node);
  await c.write('/device/gone0', value(1));
  node.vertices.delete('device/gone0');
  await assert.rejects(c.write('/device/gone0', value(2)), (err) => err instanceof FwdError && err.code === FWD_ERROR.NOT_FOUND);
  await assert.rejects(c.write('/device/gone0', value(3)), FwdError);
  assert.deepEqual(node.requests, [canonical(['device', 'gone0']), pairBody(3, 1), canonical(['device', 'gone0']), canonical(['device', 'gone0'])]);
});

test('learnedChain adopts a 0x15 chain with a PAIR, and refuses NAMEs only, unknown escapes and a cut record', () => {
  const path = (body) => bare(TYPE.PATH_REF_REVERSE, body);
  const hop = Uint8Array.from([...pairBody(4, 2), 3, ...new TextEncoder().encode('dev'), ...pairBody(5, 1)]);
  const roomy = 1024;
  assert.deepEqual(learnedChain(path(pairBody(1, 1)), roomy), pairBody(1, 1));
  assert.deepEqual(learnedChain(path(hop), roomy), hop, 'a mixed chain is adopted verbatim');
  assert.equal(learnedChain(path(canonical(['sensor', 'temp'])), roomy), null, 'NAMEs only teach nothing');
  assert.equal(learnedChain(path(Uint8Array.of(0x00, 0x17, 0x01, 0xaa)), roomy), null, 'an unknown escape');
  assert.equal(learnedChain(path(Uint8Array.of(0x00, 0x16, 0x04, 1, 2, 3, 4)), roomy), null, 'a retired 4-byte label');
  assert.equal(learnedChain(path(pairBody(1, 1).subarray(0, 10)), roomy), null, 'a cut PAIR');
  assert.equal(learnedChain(path(Uint8Array.of(5, 0x61)), roomy), null, 'a NAME running past the body');
  assert.equal(learnedChain(bare(TYPE.PATH, pairBody(1, 1)), roomy), null, 'a PATH is not the reply\'s 0x15 chain');
  assert.equal(learnedChain(null, roomy), null, 'a reply with no 0x15 child teaches nothing');
  const token = new TextEncoder().encode('~o' + '0'.repeat(20));
  assert.equal(learnedChain(path(Uint8Array.from([...pairBody(1, 1), token.length, ...token])), roomy), null, 'a reply token is never a place');
  assert.equal(learnedChain(path(Uint8Array.from([...pairBody(1, 1), 2, 0x7e, 0x6f])), roomy), null, 'not even a bare ~o');
  assert.deepEqual(learnedChain(path(Uint8Array.from([...pairBody(1, 1), 2, 0x7e, 0x78])), roomy).length, 14, '~x is an ordinary segment');
});

test('learnedChain bounds what a reply can make the client keep', () => {
  const path = (body) => bare(TYPE.PATH_REF_REVERSE, body);
  const pair = pairBody(1, 1);
  assert.equal(learnedChain(path(pair), 11), null, 'a chain as long as the canonical body saves nothing');
  assert.deepEqual(learnedChain(path(pair), 12), pair, 'one byte shorter is adopted');
  const long = Uint8Array.from([65, ...new Uint8Array(65).fill(0x61), ...pair]);
  assert.equal(learnedChain(path(long), 4096), null, 'a NAME record over 64 bytes');
  const ok = Uint8Array.from([64, ...new Uint8Array(64).fill(0x61), ...pair]);
  assert.deepEqual(learnedChain(path(ok), 4096), ok, 'a 64-byte NAME record is a segment');
  const many = Uint8Array.from([...Array(255).fill([1, 0x61]).flat(), ...pair]);
  assert.equal(learnedChain(path(many), 4096), null, 'more than 255 elements');
  const most = Uint8Array.from([...Array(254).fill([1, 0x61]).flat(), ...pair]);
  assert.deepEqual(learnedChain(path(most), 4096), most, '255 elements are adopted');
});

test('a reply chain longer than the canonical path is not kept', async () => {
  const node = new FakeNode();
  node.add('a', 7); // canonical body 2 B: the 11-byte PAIR is longer, so it saves nothing
  const c = new LibtracerClient(node);
  await c.write('/a', value(1));
  await c.write('/a', value(2));
  assert.deepEqual(node.requests, [canonical(['a']), canonical(['a'])]);
});

test('the chain is keyed by the segments: a segment holding "/" does not find /a/b\'s chain', async () => {
  const node = new FakeNode();
  node.add('sensor/temp', 7);
  const c = new LibtracerClient(node);
  await c.write('/sensor/temp', value(1));
  // The canonical spelling of this path is refused (a reserved "/"), so it must not borrow a chain.
  await assert.rejects(c.write(['sensor/temp'], value(2)), RangeError);
  assert.equal(node.requests.length, 1, 'nothing was sent for it');
});

test('a write whose acknowledgement teaches a chain holding a reply token is sent canonically next time', async () => {
  const sent = [];
  let receiver = null;
  const token = new TextEncoder().encode('~o' + 'a'.repeat(20));
  const poisoned = Uint8Array.from([...pairBody(7, 1), token.length, ...token]);
  const c = new LibtracerClient({
    send: (frame) => {
      sent.push(decodeFwd(frame).dst.payload);
      queueMicrotask(() => receiver(replyTo(frame, ACK, poisoned)));
    },
    onFrame: (r) => (receiver = r),
  });
  const path = ['device', 'sensor', 'temperature', 'reading', 'celsius']; // 42 B canonical, longer than the 34 B chain
  await c.write(path, value(1));
  await c.write(path, value(2));
  assert.deepEqual(sent, [canonical(path), canonical(path)], 'the chain was refused, so nothing goes silent');
});
