// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Session-hardening gate (v0.1 must-fix).
 *
 * Pending requests reject when the transport closes mid-flight; a request ends when
 * the caller's `AbortSignal` aborts, and the client holds no timer of its own (RFC-0030
 * §10.3); a late reply is dropped; the retired ADVERTISE/COMPACT codes are unknown
 * frames like any other; and the RFC-0002 error registry
 * is complete — registered codes AND string-form (NAME tr::… path) identities
 * surface typed on FwdError.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { encode, TYPE } from '@avatarsd-llc/libtracer';
import {
  LibtracerClient,
  FwdError,
  FWD_ERROR,
  FWD_ERROR_PATH,
  fwdErrorPath,
  fwdErrorCodeForPath,
  encodeValue,
} from '../dist/index.js';
import { replyTo } from './reply-helpers.mjs';

/** @brief An in-memory ClientTransport with a close hook, mirroring TransportWs's seam. */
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
  /** @brief Simulate one inbound frame arriving from the wire. */
  inject(frame) {
    if (this.receiver) this.receiver(new Uint8Array(frame));
  }
  /** @brief Simulate the connection closing (optionally with a cause). */
  close(cause) {
    if (this.closeHandler) this.closeHandler(cause);
  }
}

const bare = (type, payload, children = []) => ({
  type,
  opt: { pl: children.length > 0, ts: false, cr: false, ll: false, cw: false, tf: false },
  payload,
  children,
  trailer: null,
});

/** @brief The reply write answering request @p request with a top-level ERROR{ <identity> }. */
function errorReply(request, identityChild) {
  return replyTo(request, encode(bare(TYPE.ERROR, new Uint8Array(0), [identityChild])));
}

/** @brief The reply write answering request @p request with VALUE{ byte }. */
const valueReply = (request, byte) => replyTo(request, encodeValue(Uint8Array.of(byte)));

/* ------------------------------------------------ close rejects pending --- */

test('transport close mid-request rejects every pending promise with TRANSPORT_DOWN', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);

  const p1 = client.read('/sensor/a');
  const p2 = client.write('/sensor/b', encodeValue(new Uint8Array([1])));
  assert.equal(t.sent.length, 2);

  t.close(new Error('ECONNRESET'));
  const down = (err) =>
    err instanceof FwdError && err.code === FWD_ERROR.TRANSPORT_DOWN && /transport closed: ECONNRESET/.test(err.message);
  await assert.rejects(p1, down);
  await assert.rejects(p2, down);

  // After a close, new requests fail fast instead of hanging.
  await assert.rejects(client.read('/sensor/c'), (err) => err instanceof FwdError && err.codeName === 'TRANSPORT_DOWN');
});

test('after a close, a reply to a request the connection carried matches nothing (#3700)', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const p = client.read('/sensor/a');
  t.close();
  await assert.rejects(p, /transport closed/);
  t.inject(valueReply(t.sent[0], 0x01));
  assert.equal(client.replyUnmatched, 1, 'the request ended with its connection');
});

/* --------------------------------------------- the caller's clock (#3700) --- */

test('an aborted signal ends the request with its reason; the late reply is dropped', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const ac = new AbortController();
  const slow = client.read('/slow', { signal: ac.signal });
  ac.abort(new Error('deadline'));
  await assert.rejects(slow, /deadline/);

  // The next request is issued, THEN the dead request's late reply arrives, THEN the live
  // one's. The late reply names an ended token, so it resolves nothing.
  const fast = client.read('/fast');
  t.inject(valueReply(t.sent[0], 0xaa));
  t.inject(valueReply(t.sent[1], 0xbb));
  assert.deepEqual([...(await fast).payload], [0xbb]);
  assert.equal(client.replyUnmatched, 1);
});

test('AbortSignal.timeout is a deadline on the caller\'s clock', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  // AbortSignal.timeout's timer does not hold the event loop open, so the test holds it.
  const hold = setInterval(() => {}, 1000);
  try {
    await assert.rejects(client.read('/sensor/never', { signal: AbortSignal.timeout(20) }), (err) => err.name === 'TimeoutError');
  } finally {
    clearInterval(hold);
  }
});

test('an already-aborted signal sends nothing', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  await assert.rejects(client.read('/x', { signal: AbortSignal.abort(new Error('gone')) }), /gone/);
  assert.equal(t.sent.length, 0);
});

test('with no signal a request waits for its reply, however late', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const p = client.read('/sensor/a');
  await new Promise((r) => setTimeout(r, 30));
  t.inject(valueReply(t.sent[0], 0x01));
  assert.deepEqual([...(await p).payload], [0x01]);
});

test('the client holds no timer (#3700)', async () => {
  const saved = { setTimeout: globalThis.setTimeout, setInterval: globalThis.setInterval };
  const armed = [];
  globalThis.setTimeout = (...a) => (armed.push('setTimeout'), saved.setTimeout(...a));
  globalThis.setInterval = (...a) => (armed.push('setInterval'), saved.setInterval(...a));
  try {
    const t = new FakeTransport();
    const client = new LibtracerClient(t);
    const reads = [client.read('/a'), client.readField('/b', ':children[]')];
    const sub = client.subscribe('/c', () => {});
    const write = client.write('/d', encodeValue(Uint8Array.of(1)));
    assert.deepEqual(armed, [], 'no request armed a timer');
    t.close();
    await Promise.allSettled([...reads, sub, write]);
  } finally {
    Object.assign(globalThis, saved);
  }
});

/* ------------------------------------------------- retired route handles --- */

test('the retired ADVERTISE (0x11) and COMPACT (0x12) codes are unknown frames', () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const errors = [];
  client.onError((err) => errors.push(err));
  const values = [];
  // A subscription's handler is live from the subscribe on, before any ack.
  client.subscribe('/sensor/temp', (v) => values.push(v)).catch(() => {});

  // The shapes an older peer sent: ADVERTISE{ VALUE label(u16), PATH } and
  // COMPACT{ VALUE label(u16), VALUE }. Neither carries a value this client delivers.
  const label = bare(TYPE.VALUE, Uint8Array.of(0x2a, 0x00));
  t.inject(encode(bare(0x11, new Uint8Array(0), [label, bare(TYPE.VALUE, Uint8Array.of(1))])));
  t.inject(encode(bare(0x12, new Uint8Array(0), [label, bare(TYPE.VALUE, Uint8Array.of(2))])));

  assert.equal(values.length, 0, 'nothing is delivered from a retired frame');
  assert.equal(errors.length, 0, 'and no special error type exists for them any more');
});

/* ------------------------------------------------- error registry parity --- */

test('FWD_ERROR carries the full 16-code RFC-0002 registry with tr:: paths', () => {
  const expected = {
    0x0001: 'tr::frame::truncated',
    0x0002: 'tr::frame::invalid',
    0x0003: 'tr::frame::crc_fail',
    0x0010: 'tr::tlv::nesting_too_deep',
    0x0020: 'tr::path::not_found',
    0x0021: 'tr::path::invalid',
    0x0022: 'tr::path::in_use',
    0x0030: 'tr::schema::type_mismatch',
    0x0031: 'tr::schema::not_found',
    0x0040: 'tr::flow::backpressure',
    0x0041: 'tr::flow::timeout',
    0x0042: 'tr::flow::address_shift_gap',
    0x0043: 'tr::flow::not_supported',
    0x0050: 'tr::access::denied',
    0x0060: 'tr::transport::down',
    0x0070: 'tr::version::mismatch',
  };
  assert.equal(Object.keys(FWD_ERROR).length, 16);
  assert.deepEqual(new Set(Object.values(FWD_ERROR)), new Set(Object.keys(expected).map(Number)));
  for (const [code, path] of Object.entries(expected)) {
    assert.equal(FWD_ERROR_PATH[Number(code)], path, `path of 0x${Number(code).toString(16)}`);
    assert.equal(fwdErrorPath(Number(code)), path);
    assert.equal(fwdErrorCodeForPath(path), Number(code), `code of ${path}`);
  }
});

test('a registered-code ERROR reply surfaces code, name, and tr:: path on FwdError', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const p = client.read('/x');
  // ERROR{ VALUE u16 = 0x0060 tr::transport::down }.
  t.inject(errorReply(t.sent[0], bare(TYPE.VALUE, Uint8Array.of(0x60, 0x00))));
  await assert.rejects(p, (err) => {
    assert.ok(err instanceof FwdError);
    assert.equal(err.code, FWD_ERROR.TRANSPORT_DOWN);
    assert.equal(err.codeName, 'TRANSPORT_DOWN');
    assert.equal(err.path, 'tr::transport::down');
    return true;
  });
});

test('a string-form (NAME tr::… path) ERROR reply surfaces typed, not UNKNOWN', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const p = client.read('/x');
  // ERROR{ NAME "tr::path::not_found" } — the RFC-0002 string identity.
  t.inject(errorReply(t.sent[0], bare(TYPE.NAME, new TextEncoder().encode('tr::path::not_found'))));
  await assert.rejects(p, (err) => {
    assert.ok(err instanceof FwdError);
    assert.equal(err.code, FWD_ERROR.NOT_FOUND, 'known path resolves back to its registered code');
    assert.equal(err.codeName, 'NOT_FOUND');
    assert.equal(err.path, 'tr::path::not_found');
    assert.doesNotMatch(err.message, /UNKNOWN/);
    return true;
  });
});

test('an unregistered string-form ERROR still exposes the path verbatim', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const p = client.read('/x');
  t.inject(errorReply(t.sent[0], bare(TYPE.NAME, new TextEncoder().encode('tr::app::custom'))));
  await assert.rejects(p, (err) => {
    assert.ok(err instanceof FwdError);
    assert.equal(err.code, 0);
    assert.equal(err.path, 'tr::app::custom');
    assert.match(err.message, /tr::app::custom/);
    return true;
  });
});

test('a NOT_SUPPORTED reply surfaces typed, by its code and by its string form (RFC-0030 Am. 3 rule 6)', async () => {
  const t = new FakeTransport();
  const client = new LibtracerClient(t);
  const byCode = client.read('/door/sensor');
  const byPath = client.read('/door/sensor');
  t.inject(errorReply(t.sent[0], bare(TYPE.VALUE, Uint8Array.of(0x43, 0x00))));
  t.inject(errorReply(t.sent[1], bare(TYPE.NAME, new TextEncoder().encode('tr::flow::not_supported'))));
  for (const p of [byCode, byPath]) {
    await assert.rejects(p, (err) => {
      assert.ok(err instanceof FwdError);
      assert.equal(err.code, FWD_ERROR.NOT_SUPPORTED);
      assert.equal(err.code, 0x0043);
      assert.equal(err.codeName, 'NOT_SUPPORTED');
      assert.equal(err.path, 'tr::flow::not_supported');
      assert.equal(err.local, false, 'the node answered it');
      return true;
    });
  }
});
