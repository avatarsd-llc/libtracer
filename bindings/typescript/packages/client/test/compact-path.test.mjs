// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief #3186 (WS writer fast path): the client learns the compact PATH element from a write's
 * acknowledgement and spells later writes to the same path with it; on `NOT_FOUND` it drops the
 * chain and sends the write again by the canonical path (RFC-0029 §6.2, §6.3).
 *
 * The node here is a fake that answers the way the core router does: an acknowledgement's `src`
 * is the target's PAIR (`00 16 08 <u32 index> <u32 generation>`), a PAIR that names no live
 * vertex answers `NOT_FOUND`, and a refusal echoes the refused `dst` as its `src`. The same flow
 * against the real node is `interop.test.mjs`'s compact-path case.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { encode, decode, TYPE } from '@avatarsd-llc/libtracer';
import {
  LibtracerClient,
  FwdError,
  encodeValue,
  encodeFwd,
  decodeFwd,
  learnedChain,
  pathSegments,
  FWD_OP,
  FWD_KIND,
  FWD_ERROR,
} from '../dist/index.js';

const bare = (type, payload, children = []) => ({
  type,
  opt: { pl: children.length > 0, ts: false, cr: false, ll: false, cw: false, tf: false },
  payload,
  children,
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
    queueMicrotask(() => this.receiver(this.answer(req)));
  }
  answer(req) {
    const pair = pairOf(req.dst.payload);
    const hit = [...this.vertices.entries()].find(([path, v]) =>
      pair === null
        ? path === pathSegments(req.dst).join('/')
        : v.index === pair.index && v.generation === pair.generation,
    );
    const ok = hit !== undefined;
    if (ok) hit[1].value = req.payload.payload;
    const reply = decode(
      encodeFwd({
        op: FWD_OP.REPLY,
        dst: pathSegments(req.src),
        src: ['placeholder'],
        kind: ok ? FWD_KIND.RESULT : FWD_KIND.ERROR,
        payload: ok
          ? undefined
          : encode(
              bare(TYPE.STATUS, new Uint8Array(0), [
                bare(TYPE.ERROR, new Uint8Array(0), [bare(TYPE.VALUE, Uint8Array.of(FWD_ERROR.NOT_FOUND, 0))]),
              ]),
            ),
      }),
    );
    // Success: the terminus's PAIR. Refusal: the refused dst, echoed.
    reply.children[2].payload = ok ? pairBody(hit[1].index, hit[1].generation) : req.dst.payload;
    return encode(reply);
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
  node.add('a', 1);
  node.add('b', 2);
  const c = new LibtracerClient(node);

  await c.write('/a', value(1));
  await c.write('/b', value(1));
  await c.write('/b', value(2));
  await c.write('/a', value(2));

  assert.deepEqual(node.requests, [canonical(['a']), canonical(['b']), pairBody(2, 1), pairBody(1, 1)]);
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
  node.add('x', 9);
  const c = new LibtracerClient(node);
  await c.write('/x', value(1));
  // The node restarted and handed out new slots: the old index names nothing now.
  node.vertices.get('x').index = 42;
  await c.write('/x', value(2));
  assert.deepEqual(node.requests.slice(1), [pairBody(9, 1), canonical(['x'])]);
  await c.write('/x', value(3));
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
  node.add('gone', 3);
  const c = new LibtracerClient(node);
  await c.write('/gone', value(1));
  node.vertices.delete('gone');
  await assert.rejects(c.write('/gone', value(2)), (err) => err instanceof FwdError && err.code === FWD_ERROR.NOT_FOUND);
  await assert.rejects(c.write('/gone', value(3)), FwdError);
  assert.deepEqual(node.requests, [canonical(['gone']), pairBody(3, 1), canonical(['gone']), canonical(['gone'])]);
});

test('learnedChain adopts a src with a PAIR, and refuses NAMEs only, unknown escapes and a cut record', () => {
  const path = (body) => bare(TYPE.PATH, body);
  const hop = Uint8Array.from([...pairBody(4, 2), 3, ...new TextEncoder().encode('dev'), ...pairBody(5, 1)]);
  assert.deepEqual(learnedChain(path(pairBody(1, 1))), pairBody(1, 1));
  assert.deepEqual(learnedChain(path(hop)), hop, 'a mixed chain is adopted verbatim');
  assert.equal(learnedChain(path(canonical(['sensor', 'temp']))), null, 'NAMEs only teach nothing');
  assert.equal(learnedChain(path(Uint8Array.of(0x00, 0x17, 0x01, 0xaa))), null, 'an unknown escape');
  assert.equal(learnedChain(path(Uint8Array.of(0x00, 0x16, 0x04, 1, 2, 3, 4))), null, 'a retired 4-byte label');
  assert.equal(learnedChain(path(pairBody(1, 1).subarray(0, 10))), null, 'a cut PAIR');
  assert.equal(learnedChain(path(Uint8Array.of(5, 0x61))), null, 'a NAME running past the body');
  assert.equal(learnedChain(bare(TYPE.NAME, pairBody(1, 1))), null, 'not a PATH');
});
