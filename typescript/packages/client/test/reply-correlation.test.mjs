// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief A reply write finds its request by the request's token, and only there (RFC-0030 §9).
 *
 * Every request seeds its `src` with the reply endpoint and one reply token of its own, and the
 * responder answers with a write to that `src`. Replies carry no order: a request forwarded
 * across a mounted link answers in tens of milliseconds while a local one answers in about one,
 * so a later request routinely overtakes an earlier one (#1530). The token makes that harmless.
 *
 * The other half is refusal. A reply write that names no pending request of this client, that
 * arrived on another client's link, that has the wrong shape for the request's op, or that
 * itself asks for a reply is dropped, changes nothing and is counted in `replyUnmatched`
 * (RFC-0030 §9.2, §9.3).
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { encode, decode, TYPE } from '@avatarsd-llc/libtracer';
import {
  LibtracerClient,
  encodeValue,
  encodeFwd,
  encodeReplyWrite,
  FWD_OP,
} from '../dist/index.js';
import { ACK, errorOutcome, entryOutcome, replyTo, replyPathOf } from './reply-helpers.mjs';

/** @brief An in-memory ClientTransport that records what was sent. */
class FakeTransport {
  constructor() {
    this.sent = [];
    this.receiver = null;
    this.closeHandler = null;
  }
  send(frame) {
    this.sent.push(new Uint8Array(frame));
  }
  onFrame(receiver) {
    this.receiver = receiver;
  }
  onClose(handler) {
    this.closeHandler = handler;
  }
  inject(frame) {
    if (this.receiver) this.receiver(new Uint8Array(frame));
  }
}

const text = (s) => encodeValue(new TextEncoder().encode(s));
const textOf = (tlv) => new TextDecoder().decode(tlv.payload);

/** @brief Settle-state of a promise without waiting on it: `'pending'`, or the outcome. */
async function state(p) {
  const marker = Symbol('pending');
  const r = await Promise.race([p.then((v) => ({ v }), (e) => ({ e })), Promise.resolve(marker)]);
  return r === marker ? 'pending' : r;
}

test('two in-flight requests whose replies arrive reversed each resolve to their own answer', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);

  const slow = c.read('/net/ws-client/peer0/hw/segments'); // crosses the mount
  const fast = c.read('/system/heap/free'); // local

  // The local read overtakes the mounted one — the shape #1530 measured.
  t.inject(replyTo(t.sent[1], text('heap')));
  t.inject(replyTo(t.sent[0], text('segments')));

  assert.equal(textOf(await fast), 'heap');
  assert.equal(textOf(await slow), 'segments');
});

test('the measured #1530 trace: four back-to-back reads, two of them to one vertex, transposed', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);

  const a = c.read('/hw/variant');
  const b = c.read('/hw/variant'); // the SAME path: nothing but the token tells them apart
  const cc = c.read('/net/ws-client/peer0/hw/segments');
  const d = c.read('/system/heap/free');

  t.inject(replyTo(t.sent[1], text('second')));
  t.inject(replyTo(t.sent[0], text('first')));
  t.inject(replyTo(t.sent[3], text('heap'))); // overtakes `cc`
  t.inject(replyTo(t.sent[2], text('segments')));

  assert.equal(textOf(await a), 'first');
  assert.equal(textOf(await b), 'second');
  assert.equal(textOf(await cc), 'segments');
  assert.equal(textOf(await d), 'heap');
  assert.equal(c.replyUnmatched, 0);
});

test('every request carries a token of its own, and two clients never share one', () => {
  const ta = new FakeTransport();
  const tb = new FakeTransport();
  const a = new LibtracerClient(ta);
  const b = new LibtracerClient(tb);
  for (let i = 0; i < 4; i++) {
    a.read('/x').catch(() => {});
    b.read('/x').catch(() => {});
  }
  const tokens = [...ta.sent, ...tb.sent].map((f) => replyPathOf(f).at(-1));
  for (const tok of tokens) assert.match(tok, /^~o[0-9a-f]{20}$/, 'the reference spelling: 22 bytes');
  assert.equal(new Set(tokens).size, tokens.length, 'no token repeats, within a client or across two');
});

test('a reply from the wrong link is refused: another client\'s reply resolves nothing here (#3700)', async () => {
  const ta = new FakeTransport();
  const tb = new FakeTransport();
  const a = new LibtracerClient(ta);
  const b = new LibtracerClient(tb);
  // Both read the same path from the same default endpoint, so only the token differs.
  const pa = a.read('/sensor/temp');
  const pb = b.read('/sensor/temp');

  tb.inject(replyTo(ta.sent[0], text('for a'))); // a's reply, on b's link
  assert.equal(await state(pb), 'pending', 'b does not take a reply to a request it never sent');
  assert.equal(b.replyUnmatched, 1);
  assert.equal(await state(pa), 'pending', 'and a, whose link it did not arrive on, is not answered');

  ta.inject(replyTo(ta.sent[0], text('for a')));
  tb.inject(replyTo(tb.sent[0], text('for b')));
  assert.equal(textOf(await pa), 'for a');
  assert.equal(textOf(await pb), 'for b');
});

test('a duplicate reply is dropped and counted; the first one answered', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const p = c.read('/x');
  const reply = replyTo(t.sent[0], text('one'));
  t.inject(reply);
  t.inject(reply);
  assert.equal(textOf(await p), 'one');
  assert.equal(c.replyUnmatched, 1);
});

test('a token this client never issued, or one malformed, matches nothing', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const p = c.read('/x');
  const mine = replyPathOf(t.sent[0]);
  const foreign = [...mine.slice(0, -1), '~o' + 'f'.repeat(20)];
  t.inject(encodeReplyWrite(foreign, text('forged')));
  t.inject(encodeReplyWrite(['client', '~oq1'], text('old spelling')));
  assert.equal(await state(p), 'pending');
  assert.equal(c.replyUnmatched, 2);
  t.inject(replyTo(t.sent[0], text('real')));
  assert.equal(textOf(await p), 'real');
});

test('the dst must be a tail of the reply path the request seeded', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const p = c.read('/x');
  const token = replyPathOf(t.sent[0]).at(-1);
  t.inject(encodeReplyWrite(['other', token], text('wrong endpoint')));
  assert.equal(await state(p), 'pending');
  assert.equal(c.replyUnmatched, 1);
  // A node whose link shares the endpoint's first segment consumed it as a hop: still a tail.
  t.inject(encodeReplyWrite([token], text('shrunk')));
  assert.equal(textOf(await p), 'shrunk');
});

test('a reply of the wrong shape for the recorded op is refused (RFC-0030 §9.2 condition 3)', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const w = c.write('/x', encodeValue(Uint8Array.of(1)));
  // A value answers a read, never a write; a non-empty STATUS answers nothing.
  t.inject(replyTo(t.sent[0], text('a value')));
  const status = (children) => encode({
    type: TYPE.STATUS,
    opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false },
    payload: new Uint8Array(0),
    children,
    trailer: null,
  });
  t.inject(replyTo(t.sent[0], status([{ type: TYPE.VALUE, opt: { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false }, payload: Uint8Array.of(1), children: [], trailer: null }])));
  // An 8-byte identity answers a :subscribers write only.
  t.inject(replyTo(t.sent[0], entryOutcome(0, 1)));
  // An ERROR whose identity is no u16 code and no NAME is no outcome either.
  t.inject(replyTo(t.sent[0], encode({
    type: TYPE.ERROR,
    opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false },
    payload: new Uint8Array(0),
    children: [{ type: TYPE.VALUE, opt: { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false }, payload: Uint8Array.of(1, 2, 3), children: [], trailer: null }],
    trailer: null,
  })));
  assert.equal(await state(w), 'pending');
  assert.equal(c.replyUnmatched, 4);
  t.inject(replyTo(t.sent[0], ACK));
  await w;

  // The subscribe takes the identity; a 4-byte VALUE is not one.
  const s = c.subscribe('/y', () => {});
  t.inject(replyTo(t.sent[1], encodeValue(Uint8Array.of(0, 0, 0, 0))));
  assert.equal(await state(s), 'pending');
  t.inject(replyTo(t.sent[1], entryOutcome(2, 9)));
  assert.deepEqual((await s).entry, { slot: 2, generation: 9 });
});

test('a top-level ERROR answers any op; an ERROR inside a STATUS is a read\'s value', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const w = c.write('/x', encodeValue(Uint8Array.of(1)));
  t.inject(replyTo(t.sent[0], errorOutcome(0x0020)));
  await assert.rejects(w, (e) => e.name === 'FwdError' && e.codeName === 'NOT_FOUND');

  const r = c.read('/x');
  const wrapped = encode({
    type: TYPE.STATUS,
    opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false },
    payload: new Uint8Array(0),
    children: [decode(errorOutcome(0x0020))],
    trailer: null,
  });
  t.inject(replyTo(t.sent[1], wrapped));
  assert.equal((await r).type, TYPE.STATUS, 'vector fwd/reply-error-wrapped-not-an-error');
});

/** @brief The reply write @p frame with its children edited by @p edit. */
function edited(frame, edit) {
  const tlv = decode(frame);
  edit(tlv.children);
  return encode(tlv);
}

test('a reply write that asks for a reply, or carries a FIELD, is no reply', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const p = c.read('/x');
  const reply = replyTo(t.sent[0], text('x'));
  const src = decode(encodeFwd({ op: FWD_OP.READ, dst: ['x'], src: ['sensor'] })).children[2];
  const field = decode(encodeFwd({ op: FWD_OP.READ, dst: ['x'], field: ':settings', src: [] })).children[2];
  t.inject(edited(reply, (ch) => (ch[2] = src)));
  t.inject(edited(reply, (ch) => ch.splice(2, 0, field)));
  assert.equal(await state(p), 'pending');
  assert.equal(c.replyUnmatched, 2);
  t.inject(reply);
  assert.equal(textOf(await p), 'x');
});

test('a reply write is never delivered to a subscription, even below its target', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const got = [];
  const s = c.subscribe('/sensor/temp', (v) => got.push(v[0]));
  t.inject(replyTo(t.sent[0], entryOutcome(0, 1)));
  await s;
  t.inject(encodeReplyWrite(['client', 'sub1', '~o' + '0'.repeat(20)], encodeValue(Uint8Array.of(7))));
  assert.deepEqual(got, [], 'a dst ending in a token is a reply write, never a value');
  assert.equal(c.replyUnmatched, 1);
});

test('the reply write\'s 0x15 child may stand before or after its payload', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const p = c.read('/x');
  // encodeReplyWrite puts it before the payload, where the reference terminus does; move it last.
  const before = replyTo(t.sent[0], encodeValue(Uint8Array.of(5)), Uint8Array.of(1, 0x78));
  assert.equal(decode(before).children[3].type, TYPE.PATH_REF_REVERSE);
  t.inject(edited(before, (ch) => ch.push(ch.splice(3, 1)[0])));
  assert.deepEqual([...(await p).payload], [5]);
  assert.equal(c.replyUnmatched, 0);
});

test('a malformed reply write is counted, never surfaced: a second payload or 0x15 (RFC-0030 §9.3)', async () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const errors = [];
  c.onError((e) => errors.push(e));
  const p = c.read('/x');
  const reply = replyTo(t.sent[0], text('x'), Uint8Array.of(1, 0x78));
  const twoPayloads = edited(reply, (ch) => ch.push(decode(text('again'))));
  const twoReverses = edited(reply, (ch) => ch.push(ch[3]));
  for (let i = 0; i < 100; i++) t.inject(i % 2 ? twoPayloads : twoReverses);
  assert.deepEqual(errors, [], 'a peer cannot flood the error sink with them');
  assert.equal(c.replyUnmatched, 100);
  assert.equal(await state(p), 'pending', 'and neither answers the request');
  t.inject(reply);
  assert.equal(textOf(await p), 'x');
});

test('a malformed FWD that is no reply write still reaches onError', () => {
  const t = new FakeTransport();
  const c = new LibtracerClient(t);
  const errors = [];
  c.onError((e) => errors.push(e));
  const write = encodeFwd({ op: FWD_OP.WRITE, dst: ['client', 'sub1'], src: [], payload: text('a') });
  t.inject(edited(write, (ch) => ch.push(decode(text('b')))));
  assert.equal(errors.length, 1);
  assert.equal(c.replyUnmatched, 0);
});
