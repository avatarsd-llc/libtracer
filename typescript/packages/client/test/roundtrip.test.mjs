// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Mock-transport round-trip (the client "gate", now over RFC-0004 FWD):
 * drive LibtracerClient over an in-memory fake ClientTransport — no socket.
 *
 * Assert the exact FWD frame bytes `write`/`subscribe` emit, that a
 * source-routed FWD{REPLY} resolves the pending op, and that an inbound
 * delivery (a FWD{WRITE} carrying a VALUE — delivery-is-a-write, RFC-0004 §D)
 * fires the handler with the decoded payload, and that no other inbound form
 * does. A final test drives a REAL TransportWs against a local `ws` echo
 * server to prove the seam is structurally satisfied end to end.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { WebSocketServer, WebSocket } from 'ws';
import { encode, decode, TYPE } from '@avatarsd-llc/libtracer';
import { TransportWs } from '@avatarsd-llc/libtracer-ws';
import {
  LibtracerClient,
  encodeValue,
  encodeSubscriber,
  encodeFwd,
  decodeFwd,
  pathSegments,
  DELIVERY_PERMANENT,
  FWD_OP,
  FWD_KIND,
  entryLevel,
} from '../dist/index.js';

/** @brief An in-memory ClientTransport: records sent frames, lets a test inject inbound ones. */
class FakeTransport {
  constructor() {
    this.sent = [];
    this.receiver = null;
  }
  send(frame) {
    this.sent.push(new Uint8Array(frame));
  }
  onFrame(receiver) {
    this.receiver = receiver;
  }
  /** @brief Simulate one inbound frame arriving from the wire. */
  inject(frame) {
    if (this.receiver) this.receiver(new Uint8Array(frame));
  }
}

/** @brief Byte-for-byte equality. @param {Uint8Array} a @param {Uint8Array} b */
function sameBytes(a, b) {
  return a.length === b.length && a.every((x, i) => x === b[i]);
}

/** @brief The 8-byte VALUE a subscriber append answers: the u32 slot, then the u32 generation. */
function entryValue(slot, generation) {
  const raw = new Uint8Array(8);
  const v = new DataView(raw.buffer);
  v.setUint32(0, slot, true);
  v.setUint32(4, generation, true);
  return encodeValue(raw);
}

/** @brief A source-routed FWD{REPLY, RESULT} the responder sends back (default reply-ep "client"). */
function resultReply(payload) {
  return encodeFwd({
    op: FWD_OP.REPLY,
    dst: ['client'],
    src: ['sensor', 'temp'],
    kind: FWD_KIND.RESULT,
    payload,
  });
}

/** @brief A source-routed FWD{REPLY, ERROR} carrying STATUS{ ERROR{ VALUE u16 code } }. */
function errorReply(code) {
  const node = (type, payload, children = []) => ({
    type,
    opt: { pl: children.length > 0, ts: false, cr: false, ll: false, cw: false, tf: false },
    payload,
    children,
    trailer: null,
  });
  const status = encode(
    node(TYPE.STATUS, new Uint8Array(0), [
      node(TYPE.ERROR, new Uint8Array(0), [node(TYPE.VALUE, Uint8Array.of(code & 0xff, code >> 8))]),
    ]),
  );
  return encodeFwd({ op: FWD_OP.REPLY, dst: ['client'], src: ['sensor', 'temp'], kind: FWD_KIND.ERROR, payload: status });
}

/** @brief The guarded clear `unsubscribe()` sends: the empty STATUS to the entry's own level. */
function guardedClear(entry, src = ['client', 'q1'], dst = ['sensor', 'temp']) {
  return encodeFwd({ op: FWD_OP.WRITE, dst, field: [entryLevel(entry)], src, payload: Uint8Array.of(TYPE.STATUS, 0, 0, 0) });
}

/**
 * @brief A delivery: a FWD{WRITE} carrying a VALUE, addressed to a subscription's return path.
 *
 * A producer addresses a delivery by the subscribe request's `src`, which is the
 * subscription's own path below the reply endpoint (the first one is `/client/sub1`).
 */
function delivery(valueBytes, dst = ['client', 'sub1'], src = ['sensor', 'temp']) {
  return encodeFwd({
    op: FWD_OP.WRITE,
    dst,
    src,
    payload: encodeValue(valueBytes),
  });
}

test('write emits exactly a FWD{WRITE} frame and resolves on the RESULT reply', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);

  const valueTLV = encodeValue(new Uint8Array([0x01]));
  const done = client.write('/sensor/temp', valueTLV);

  // The FWD frame is put on the wire synchronously, before any reply.
  assert.equal(t.sent.length, 1);
  const expected = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['sensor', 'temp'],
    src: ['client', 'q1'], // the reply endpoint plus this request's own reply token
    payload: valueTLV,
  });
  assert.ok(
    sameBytes(t.sent[0], expected),
    `sent ${Buffer.from(t.sent[0]).toString('hex')} != ${Buffer.from(expected).toString('hex')}`,
  );

  // The source-routed RESULT reply resolves the pending write.
  t.inject(resultReply());
  await done;
});

test('read emits a FWD{READ} and resolves with the RESULT value', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);

  const p = client.read('/sensor/temp');
  assert.equal(t.sent.length, 1);
  assert.ok(sameBytes(t.sent[0], encodeFwd({ op: FWD_OP.READ, dst: ['sensor', 'temp'], src: ['client', 'q1'] })));

  const value = encodeValue(new Uint8Array([0xd2, 0x04, 0x00, 0x00]));
  t.inject(resultReply(value));
  const tlv = await p;
  assert.equal(tlv.type, TYPE.VALUE);
  assert.ok(sameBytes(tlv.payload, new Uint8Array([0xd2, 0x04, 0x00, 0x00])));
});

test('a kind=ERROR reply rejects the pending op as a typed FwdError', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);

  const p = client.read('/missing');
  // STATUS{ ERROR{ VALUE u16=0x0020 tr::path::not_found } } (RFC-0002 §C) —
  // built via the core codec.
  const status = encode({
    type: TYPE.STATUS,
    opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false },
    payload: new Uint8Array(0),
    children: [
      {
        type: TYPE.ERROR,
        opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false },
        payload: new Uint8Array(0),
        children: [
          {
            type: TYPE.VALUE,
            opt: { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false },
            payload: Uint8Array.of(0x20, 0x00),
            children: [],
            trailer: null,
          },
        ],
        trailer: null,
      },
    ],
    trailer: null,
  });
  t.inject(
    encodeFwd({ op: FWD_OP.REPLY, dst: ['client'], src: ['missing'], kind: FWD_KIND.ERROR, payload: status }),
  );
  await assert.rejects(p, (err) => err.name === 'FwdError' && err.codeName === 'NOT_FOUND');
});

test('subscribe emits a FWD{WRITE} to :subscribers[] and delivers injected VALUEs to the handler', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);

  const got = [];
  const subP = client.subscribe(['sensor', 'temp'], (value, tlv) => {
    got.push({ value, type: tlv.type });
  });

  // Outbound: a FWD{WRITE, dst=/sensor/temp, FIELD=:subscribers[], src=/client/sub1,
  // payload=SUBSCRIBER{}}: no target, so the producer takes the src, the subscription's own.
  assert.equal(t.sent.length, 1);
  const expected = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['sensor', 'temp'],
    field: ':subscribers[]',
    src: ['client', 'sub1'],
    payload: encodeSubscriber(null),
  });
  assert.ok(
    sameBytes(t.sent[0], expected),
    `sent ${Buffer.from(t.sent[0]).toString('hex')} != ${Buffer.from(expected).toString('hex')}`,
  );

  // Ack the subscribe-write with the entry it installed: subscribe() resolves with that
  // identity and the unsubscribe that clears it.
  t.inject(resultReply(entryValue(0, 7)));
  const { entry, unsubscribe } = await subP;
  assert.deepEqual(entry, { slot: 0, generation: 7 });
  assert.equal(typeof unsubscribe, 'function');

  // A delivery (FWD{WRITE}+VALUE) fires the handler with the decoded payload.
  t.inject(delivery(new Uint8Array([0xde, 0xad])));
  assert.equal(got.length, 1);
  assert.equal(got[0].type, TYPE.VALUE);
  assert.ok(sameBytes(got[0].value, new Uint8Array([0xde, 0xad])));

  // unsubscribe() writes the guarded clear: the empty STATUS to :subscribers[0] carrying
  // generation 7. The handler stays attached until the producer replies.
  const unsubP = unsubscribe();
  assert.equal(t.sent.length, 2);
  assert.ok(
    sameBytes(t.sent[1], guardedClear(entry)),
    `sent ${Buffer.from(t.sent[1]).toString('hex')} != ${Buffer.from(guardedClear(entry)).toString('hex')}`,
  );
  t.inject(delivery(new Uint8Array([0xca, 0xfe])));
  assert.equal(got.length, 2, 'a delivery before the reply still fires');
  t.inject(resultReply());
  await unsubP;
  t.inject(delivery(new Uint8Array([0xbe, 0xef])));
  assert.equal(got.length, 2, 'detached once the clear was answered');
});

test('a stale unsubscribe rejects with the NOT_FOUND the producer answers', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const got = [];
  const p = client.subscribe('/sensor/temp', (value) => got.push(value[0]));
  t.inject(resultReply(entryValue(0, 3)));
  const { entry, unsubscribe } = await p;
  // The entry is gone (or its slot holds another): the producer clears nothing and says so.
  const unsubP = unsubscribe();
  assert.ok(sameBytes(t.sent[1], guardedClear(entry)), 'the clear names generation 3 only');
  t.inject(errorReply(0x0020)); // tr::path::not_found
  await assert.rejects(unsubP, (err) => err.name === 'FwdError' && err.codeName === 'NOT_FOUND');
  t.inject(delivery(new Uint8Array([0x09])));
  assert.deepEqual(got, [], 'the handler is detached all the same');
});

test('a refused unsubscribe rejects with the refusal and still detaches the handler', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const got = [];
  const p = client.subscribe('/sensor/temp', (value) => got.push(value[0]));
  t.inject(resultReply(entryValue(0, 5)));
  const { unsubscribe } = await p;
  const unsubP = unsubscribe();
  t.inject(errorReply(0x0050)); // tr::access::denied: the entry may still be live
  await assert.rejects(unsubP, (err) => err.name === 'FwdError' && err.codeName === 'PERMISSION_DENIED');
  t.inject(delivery(new Uint8Array([0x0b])));
  assert.deepEqual(got, [], 'the producer answered, so the handler is detached');
});

test('a subscription addresses its clear by a copy of the caller\'s path', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const path = ['sensor', 'temp'];
  const p = client.subscribe(path, () => {});
  t.inject(resultReply(entryValue(0, 2)));
  const { entry, unsubscribe } = await p;
  path[1] = 'hum';
  const unsubP = unsubscribe();
  assert.ok(sameBytes(t.sent[1], guardedClear(entry)), 'the clear still names /sensor/temp');
  t.inject(resultReply());
  await unsubP;
});

test('an unsubscribe with no reply keeps its handler attached', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t, { requestTimeoutMs: 20 });
  const got = [];
  const p = client.subscribe('/sensor/temp', (value) => got.push(value[0]));
  t.inject(resultReply(entryValue(0, 1)));
  const { unsubscribe } = await p;
  // The client's deadline timer is unref'd; hold the event loop open until it fires.
  const hold = setInterval(() => {}, 1000);
  try {
    await assert.rejects(unsubscribe(), /timed out/);
  } finally {
    clearInterval(hold);
  }
  t.inject(delivery(new Uint8Array([0x0a])));
  assert.deepEqual(got, [0x0a], 'the entry may still be live, so its deliveries still arrive');
});

test('a subscribe whose RESULT carries no entry identity rejects and detaches its handler', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const got = [];
  const p = client.subscribe('/sensor/temp', (value) => got.push(value[0]));
  t.inject(resultReply(encodeValue(new Uint8Array([0x01, 0x00, 0x00, 0x00]))));
  await assert.rejects(p, RangeError);
  t.inject(delivery(new Uint8Array([0x05])));
  assert.deepEqual(got, [], 'the handler was detached');
});

test('two subscriptions to two producers: each handler gets only its own deliveries (#2240)', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const temp = [];
  const hum = [];

  // Both subscribes are outstanding at once; their acks arrive out of order. The reply
  // correlation (#1530) keys on the responder's src, so each still resolves its own.
  const tempP = client.subscribe('/sensor/temp', (value) => temp.push(value[0]));
  const humP = client.subscribe('/sensor/hum', (value) => hum.push(value[0]));
  assert.equal(t.sent.length, 2);
  assert.ok(
    sameBytes(
      t.sent[1],
      encodeFwd({
        op: FWD_OP.WRITE,
        dst: ['sensor', 'hum'],
        field: ':subscribers[]',
        src: ['client', 'sub2'],
        payload: encodeSubscriber(null),
      }),
    ),
    'the second subscription sends from its own path',
  );
  const ack = (dst, src, slot) =>
    encodeFwd({ op: FWD_OP.REPLY, dst, src, kind: FWD_KIND.RESULT, payload: entryValue(slot, 1) });
  t.inject(ack(['client', 'sub2'], ['sensor', 'hum'], 4));
  t.inject(ack(['client', 'sub1'], ['sensor', 'temp'], 3));
  const { entry: tempEntry, unsubscribe: unsubTemp } = await tempP;
  const { entry: humEntry } = await humP;
  assert.deepEqual([tempEntry.slot, humEntry.slot], [3, 4], 'each resolves with its own entry');

  t.inject(delivery(new Uint8Array([0x01]), ['client', 'sub1'], ['sensor', 'temp']));
  t.inject(delivery(new Uint8Array([0x02]), ['client', 'sub2'], ['sensor', 'hum']));
  assert.deepEqual(temp, [0x01], 'the temp handler saw only temp');
  assert.deepEqual(hum, [0x02], 'the hum handler saw only hum');

  // An unsubscribe stops only its own handler.
  const unsubP = unsubTemp();
  assert.ok(sameBytes(t.sent[2], guardedClear(tempEntry, ['client', 'q1'])), 'it clears the temp entry');
  t.inject(resultReply());
  await unsubP;
  t.inject(delivery(new Uint8Array([0x03]), ['client', 'sub1'], ['sensor', 'temp']));
  t.inject(delivery(new Uint8Array([0x04]), ['client', 'sub2'], ['sensor', 'hum']));
  assert.deepEqual(temp, [0x01], 'the detached handler stays silent');
  assert.deepEqual(hum, [0x02, 0x04], 'the other subscription keeps working');
});

test('two subscriptions to ONE producer send two return addresses and both deliver (#3517)', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const first = [];
  const second = [];
  const firstP = client.subscribe('/sensor/temp', (value) => first.push(value[0]));
  const secondP = client.subscribe('/sensor/temp', (value) => second.push(value[0]));

  // Neither record names a target, so each src is all the producer has to tell them apart: with
  // one src it would keep one entry (RFC-0021 Amendment 3, rule 7) and one handler would starve.
  const sent = t.sent.map((frame) => decodeFwd(frame));
  for (const fwd of sent) assert.equal(fwd.payload.children.length, 0, 'the record names no target');
  assert.deepEqual(sent.map((fwd) => pathSegments(fwd.src)), [['client', 'sub1'], ['client', 'sub2']]);

  const ack = (n, slot) =>
    encodeFwd({
      op: FWD_OP.REPLY,
      dst: ['client', `sub${n}`],
      src: ['sensor', 'temp'],
      kind: FWD_KIND.RESULT,
      payload: entryValue(slot, slot + 1),
    });
  t.inject(ack(1, 0));
  t.inject(ack(2, 1));
  const { unsubscribe } = await firstP;
  const { entry } = await secondP;
  assert.deepEqual(entry, { slot: 1, generation: 2 });

  // One producer write, one delivery per entry.
  const publish = (byte, subs) => {
    for (const sub of subs) t.inject(delivery(Uint8Array.of(byte), ['client', sub]));
  };
  publish(1, ['sub1', 'sub2']);
  assert.deepEqual([first, second], [[1], [1]], 'each handler got the write once');

  const unsubP = unsubscribe();
  assert.ok(sameBytes(t.sent[2], guardedClear({ slot: 0, generation: 1 })), 'it clears its own entry');
  t.inject(resultReply());
  await unsubP;
  publish(2, ['sub2']);
  assert.deepEqual([first, second], [[1], [1, 2]], 'the other subscription keeps delivering');
});

test('a permanent subscribe the producer refuses rejects as INVALID_PATH and detaches', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const got = [];
  const p = client.subscribe('/sensor/temp', (value) => got.push(value[0]), {
    deliveryPolicy: DELIVERY_PERMANENT,
  });
  assert.ok(
    sameBytes(encode(decodeFwd(t.sent[0]).payload), encodeSubscriber(null, { deliveryPolicy: 0x0400 })),
    'the bit is sent, with no target',
  );
  t.inject(errorReply(0x0021)); // tr::path::invalid: this peer has no name that can come back
  await assert.rejects(p, (err) => err.name === 'FwdError' && err.codeName === 'INVALID_PATH');
  t.inject(delivery(Uint8Array.of(0x01)));
  assert.deepEqual(got, [], 'the handler was detached');
});

test('a delivery routes by its dst tail; one naming no live subscription is dropped', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const sub = [];
  const p = client.subscribe('/sensor/temp', (value) => sub.push(value[0]));
  t.inject(resultReply(entryValue(0, 1)));
  await p;

  // dst shrinks per hop: a node whose link is also named "client" consumes that segment,
  // so the tail /sub1 alone still names the subscription; a foreign prefix does not.
  t.inject(delivery(new Uint8Array([0x08]), ['sub1']));
  t.inject(delivery(new Uint8Array([0x09]), ['other', 'sub1']));
  assert.deepEqual(sub, [0x08], 'a shrunken dst tail routes; a foreign prefix does not');
  sub.length = 0;

  t.inject(delivery(new Uint8Array([0x05]), ['client']));
  t.inject(delivery(new Uint8Array([0x06]), ['client', 'sub9']));
  assert.deepEqual(sub, [], 'no subscription handler fires for an unrouted delivery');
});

test('only a FWD{WRITE} delivers: a bare VALUE and a ROUTER envelope are dropped', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const errors = [];
  client.onError((err) => errors.push(err));
  const sub = [];
  const p = client.subscribe('/sensor/temp', (value) => sub.push(value[0]));
  t.inject(resultReply(entryValue(0, 1)));
  await p;

  const value = decode(encodeValue(new Uint8Array([0x07])));
  t.inject(encodeValue(new Uint8Array([0x07])));
  t.inject(
    encode({
      type: TYPE.ROUTER,
      opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false },
      payload: new Uint8Array(0),
      children: [value],
      trailer: null,
    }),
  );
  assert.deepEqual(sub, [], 'neither form reaches a subscription');
  assert.equal(errors.length, 0, 'and neither is an error: both are dropped');
  t.inject(delivery(new Uint8Array([0x08])));
  assert.deepEqual(sub, [0x08], 'the FWD{WRITE} delivery still routes');
});

test('inbound decode failures route to onError, never throw into the transport callback', () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const errors = [];
  client.onError((err) => errors.push(err));

  // A truncated frame (header claims more bytes than present).
  assert.doesNotThrow(() => t.inject(new Uint8Array([0x01, 0x00, 0x05, 0x00, 0x01])));
  assert.equal(errors.length, 1);
  assert.equal(errors[0].code, 'FRAME_TRUNCATED');
});

test('a real TransportWs satisfies the ClientTransport seam (FWD delivery echo)', async () => {
  const wss = new WebSocketServer({ host: '127.0.0.1', port: 0 });
  await new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('listen timeout')), 5000);
    wss.once('listening', () => {
      clearTimeout(timer);
      resolve();
    });
  });
  const port = wss.address().port;
  // A dumb echo: bounce every frame back. A FWD{WRITE} the client sends to its own
  // subscription's path comes back as an inbound FWD{WRITE} carrying a VALUE, which the
  // client treats as a delivery (delivery-is-a-write), so the subscription's handler
  // fires. This proves the transport seam carries real frames both ways, without a full
  // FWD responder.
  wss.on('connection', (sock) => {
    sock.on('message', (data, isBinary) => sock.send(data, { binary: isBinary }));
  });

  const transport = new TransportWs(`ws://127.0.0.1:${port}`, { WebSocket });
  await transport.connect();
  const client = new LibtracerClient(transport);

  // The handler is registered before the subscribe's ack, and a dumb echo never acks.
  const received = new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error('no echo within deadline')), 5000);
    client
      .subscribe('/sensor/temp', (value) => {
        clearTimeout(timer);
        resolve(value);
      })
      .catch(() => {});
  });

  // Neither request's FWD{REPLY} comes back from a dumb echo, so both promises stay
  // pending; we only assert the delivery path here.
  client.write('/client/sub1', encodeValue(new Uint8Array([0x07, 0x08]))).catch(() => {});
  const value = await received;
  assert.ok(sameBytes(value, new Uint8Array([0x07, 0x08])), 'echoed VALUE payload round-trips');

  await transport.close();
  await new Promise((resolve) => wss.close(resolve));
});
