// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief Behaviour of the Noise WebSocket client (reference/23 §13.12, the initiator's rows),
 * over an in-memory WebSocket and a test-only responder. The client package's
 * `noise-ws.test.mjs` runs a `LibtracerClient` over it on a real socket.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { NoiseWsClient, NOISE_WS_SUBPROTOCOL, generateStaticKey } from '../dist/noise/index.js';
import { MockSocket, TestResponder, counting, hex, toHex } from './noise-helpers.mjs';

const PSK = hex('1f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100');
const BOARD = hex('c09c1cd72097760101ae219a64a71cd7d7af5146e44e427c6692245783e5f27a');
const FRAME = hex('0100040070696e67'); // "ping"
const REPLY = hex('0100040070616e67'); // "pang"
let nonceSeed = 0x100;

/** @brief A fresh challenge datagram per connection. */
function challenge() {
  const c = new Uint8Array(17);
  c[0] = 0x08;
  new DataView(c.buffer).setUint32(1, nonceSeed++, true);
  return c;
}

/** @brief A client and a responder on one in-memory connection. */
function setup(clientOptions = {}, responderOptions = {}) {
  const tab = generateStaticKey(counting(0x9000));
  const client = new NoiseWsClient('ws://board.invalid/', {
    WebSocket: MockSocket,
    staticPrivateKey: tab.privateKey,
    psk: PSK,
    randomBytes: counting(nonceSeed * 7),
    verify: () => 'board',
    ...clientOptions,
  });
  const responder = new TestResponder({
    staticPrivate: BOARD,
    psk: PSK,
    challenge: challenge(),
    random: counting(nonceSeed * 11),
    ...responderOptions,
  });
  responder.onFrame = (f, reply) => reply(REPLY);
  const up = client.connect();
  const sock = MockSocket.last;
  return { client, responder, sock, up, tab };
}

/** @brief Wire the socket and the responder and open the connection. */
function connect(sock, responder) {
  responder.wire = (b) => sock.deliver(b);
  sock.peer = (b) => responder.receive(b);
  sock.open();
  responder.start();
}

test('a claim (XXpsk3) reaches up, carries a frame each way, and keeps the board key for IK', async () => {
  const { client, responder, sock, up } = setup();
  const frames = [];
  client.onFrame((f) => frames.push(toHex(f)));
  assert.equal(client.state, 'dialing');
  connect(sock, responder);
  await up;
  assert.equal(client.state, 'up');
  assert.equal(client.subject, 'board');
  client.send(FRAME);
  assert.deepEqual(frames, [toHex(REPLY)]);
  assert.deepEqual(responder.frames.map(toHex), [toHex(FRAME)]);
  const boardKey = client.remoteStatic;
  assert.equal(toHex(boardKey), toHex(responder.s.publicKey));
  client.close();
  assert.equal(client.state, 'dormant');

  // A later session: IK with the key the claim proved, and no PSK.
  const later = setup({ psk: undefined, remoteStatic: boardKey }, { psk: undefined });
  connect(later.sock, later.responder);
  await later.up;
  assert.equal(later.sock.sent[0][0], 0x20, 'an IK first message');
  later.client.send(FRAME);
  assert.equal(later.responder.frames.length, 1);
  later.client.close();
});

test('the client offers tracer-noise-v2 and closes when it is not selected, or when an extension is', async () => {
  const a = setup();
  assert.equal(a.sock.offered, NOISE_WS_SUBPROTOCOL);
  a.sock.open('');
  await assert.rejects(a.up, /did not select/);
  assert.equal(a.sock.closed, true);
  const b = setup();
  b.sock.open(NOISE_WS_SUBPROTOCOL, 'permessage-deflate');
  await assert.rejects(b.up, /extension/);
  assert.equal(b.sock.closed, true);
});

test('no first message before the challenge; a second challenge is stale; a bad one is malformed', async () => {
  const { client, responder, sock, up } = setup();
  sock.open();
  assert.equal(sock.sent.length, 0, 'nothing sent before the challenge');
  sock.deliver(Uint8Array.of(0x08, 1, 2, 3));
  assert.equal(client.stats.malformed_rx, 1, 'a 0x08 datagram of another size');
  sock.deliverText('hello');
  assert.equal(client.stats.malformed_rx, 2, 'a text message');
  responder.wire = (b) => sock.deliver(b);
  sock.peer = (b) => responder.receive(b);
  responder.start();
  await up;
  sock.deliver(challenge());
  assert.equal(client.stats.noise_stale, 1, 'a second challenge');
  client.close();
});

test('a verifier refusal is counted, sends nothing more, closes, and holds the link refused', async () => {
  const { client, responder, sock, up } = setup({ verify: () => null });
  connect(sock, responder);
  await assert.rejects(up, /verifier refused/);
  assert.equal(client.stats.noise_identity_refused, 1);
  assert.equal(sock.sent.length, 1, 'only the first message went out');
  assert.equal(sock.closed, true);
  assert.equal(client.held, true);
  await assert.rejects(client.connect(), /held refused/);
  client.release();
  const again = client.connect();
  assert.equal(client.state, 'dialing');
  client.close();
  await assert.rejects(again);
});

test('a verifier that throws refuses', async () => {
  const { client, responder, sock, up } = setup({
    verify: () => {
      throw new Error('policy store unavailable');
    },
  });
  connect(sock, responder);
  await assert.rejects(up, /verifier refused/);
  assert.equal(client.stats.noise_identity_refused, 1);
  assert.equal(client.held, true);
});

test('a second message that fails its tag is counted and the attempt goes on', async () => {
  const { client, responder, sock, up } = setup();
  let tampered = false;
  responder.wire = (b) => {
    if (b[0] === 0x19 && !tampered) {
      tampered = true;
      const bad = b.slice();
      bad[40] ^= 1;
      sock.deliver(bad);
    }
    sock.deliver(b);
  };
  sock.peer = (b) => responder.receive(b);
  sock.open();
  responder.start();
  await up;
  assert.equal(client.stats.noise_handshake_failed, 1);
  client.close();
});

test('deadlines run on now only: no retransmission, and the attempt deadline closes a first handshake', async () => {
  const { client, sock, up } = setup({ deadlines: { attempt: 100 } });
  sock.open();
  sock.deliver(challenge()); // no responder behind it: the first message goes nowhere
  assert.equal(sock.sent.length, 1);
  assert.equal(client.poll(0), 100, 'the next deadline');
  client.poll(50);
  assert.equal(sock.sent.length, 1, 'nothing is retransmitted');
  client.poll(100);
  await assert.rejects(up, /deadline/);
  assert.equal(sock.closed, true);
});

test('rekey: IK on the same keys, phases alternate, and no in-order frame is lost at the switch', async () => {
  const { client, responder, sock, up } = setup({ deadlines: { attempt: 10, rekeyAfter: 1000 } });
  const frames = [];
  client.onFrame((f) => frames.push(f));
  client.poll(0);
  connect(sock, responder);
  await up;
  assert.equal(responder.current.phase, 0);
  client.send(FRAME);
  client.rekey();
  const rekeyFirst = sock.sent.find((b, i) => i > 3 && b[0] === 0x20);
  assert.ok(rekeyFirst, 'the rekey is an IK first message');
  assert.equal(responder.current.phase, 1, 'the responder switched to the new session');
  assert.equal(client.state, 'up');
  client.send(FRAME);
  assert.equal(frames.length, 2, 'both frames answered across the switch');
  assert.equal(sock.sent.at(-1)[0], 0x05, 'sent on phase 1');
  // rekey_after drives the next one, on now.
  assert.equal(client.poll(500), 1000);
  client.poll(1000);
  assert.equal(responder.current.phase, 0);
  client.send(FRAME);
  assert.equal(frames.length, 3);
  assert.equal(client.stats.noise_handshake_failed, 0);
  client.close();
});

test('a rekey attempt deadline before its second message keeps the connection', async () => {
  const { client, responder, sock, up } = setup({ deadlines: { attempt: 10 } });
  client.poll(0);
  connect(sock, responder);
  await up;
  sock.peer = () => {}; // the responder hears nothing more
  client.rekey();
  client.poll(10);
  assert.equal(client.state, 'up');
  assert.equal(sock.closed, false);
  client.close();
});

test('an abandoned unacknowledged rekey is a session boundary: the connection closes', async () => {
  const { client, responder, sock, up } = setup({ deadlines: { attempt: 10 } });
  client.poll(0);
  connect(sock, responder);
  await up;
  // The responder answers the rekey's first message, but its acknowledgement is lost.
  const ack = responder.wire;
  responder.wire = (b) => (b[0] === 0x21 ? ack(b) : undefined);
  client.rekey();
  assert.equal(client.sending, true);
  client.poll(10);
  assert.equal(sock.closed, true);
  assert.equal(client.state, 'dormant');
});

test('replay window: a duplicate is refused, a reordered message inside the window is delivered', async () => {
  const { client, responder, sock, up } = setup();
  const frames = [];
  client.onFrame((f) => frames.push(f));
  connect(sock, responder);
  await up;
  const m1 = responder.current.seal(REPLY);
  const m2 = responder.current.seal(REPLY);
  sock.deliver(m2);
  sock.deliver(m1);
  sock.deliver(m1);
  assert.equal(frames.length, 2);
  assert.equal(client.stats.noise_replayed, 1);
  const bad = responder.current.seal(REPLY);
  bad[12] ^= 1;
  sock.deliver(bad);
  assert.equal(client.stats.noise_decrypt_failed, 1);
  sock.deliver(responder.current.seal(Uint8Array.of(1, 2, 3)));
  assert.equal(client.stats.malformed_rx, 1, 'a plaintext that is not exactly one frame');
  assert.equal(frames.length, 2);
  client.close();
});

test('a transport message from an earlier connection is refused on a new one', async () => {
  const first = setup();
  connect(first.sock, first.responder);
  await first.up;
  const old = first.responder.current.seal(REPLY);
  first.client.close();
  const second = setup();
  const frames = [];
  second.client.onFrame((f) => frames.push(f));
  connect(second.sock, second.responder);
  await second.up;
  second.sock.deliver(old);
  assert.equal(frames.length, 0);
  assert.equal(second.client.stats.noise_decrypt_failed + second.client.stats.noise_replayed, 1);
  second.client.close();
});

test('sends: none before a session, oversize refused and counted, a full buffer counted in dropped_tx', async () => {
  const { client, responder, sock, up } = setup({ maxFrame: 400, maxBufferedAmount: 1000 });
  assert.throws(() => client.send(FRAME), /no sending session/);
  connect(sock, responder);
  await up;
  assert.throws(() => client.send(new Uint8Array(401)), RangeError);
  assert.equal(client.stats.noise_oversize, 1);
  sock.bufferedAmount = 2000;
  assert.throws(() => client.send(FRAME), /buffer/);
  assert.equal(client.stats.dropped_tx, 1);
  client.close();
});

test('reject_after discards the session and closes; the close is reported once', async () => {
  const { client, responder, sock, up } = setup({ deadlines: { rejectAfter: 50 } });
  let closes = 0;
  client.onClose(() => closes++);
  client.poll(0);
  connect(sock, responder);
  await up;
  client.poll(49);
  assert.equal(client.state, 'up');
  client.poll(50);
  assert.equal(client.state, 'dormant');
  assert.equal(sock.closed, true);
  assert.equal(closes, 1);
});

test('a remote close is a session boundary; connect() again makes a new handshake under a new challenge', async () => {
  const { client, responder, sock, up } = setup();
  let closes = 0;
  client.onClose(() => closes++);
  connect(sock, responder);
  await up;
  sock.remoteClose();
  assert.equal(closes, 1);
  assert.equal(client.state, 'dormant');
  assert.throws(() => client.send(FRAME));
  const again = client.connect();
  const responder2 = new TestResponder({ staticPrivate: BOARD, psk: PSK, challenge: challenge(), random: counting(77) });
  connect(MockSocket.last, responder2);
  await again;
  assert.equal(client.state, 'up');
  client.close();
});

test('a responder that lost its session answers a rekey in the same phase: the client drops the old session', async () => {
  const { client, responder, sock, up } = setup();
  connect(sock, responder);
  await up;
  responder.phaseOverride = 0; // as if the responder had no current session
  client.rekey();
  assert.equal(client.state, 'up', 'the new session was acknowledged');
  assert.equal(responder.current.phase, 0);
  client.close();
});

test('option checks never echo key bytes', () => {
  const base = { WebSocket: MockSocket, staticPrivateKey: new Uint8Array(32).fill(7), verify: () => true };
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base, psk: new Uint8Array(31) }), /psk must be 32 bytes$/);
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base }), /need a 32-byte psk/);
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base, psk: PSK, maxFrame: 65520 }), RangeError);
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base, psk: PSK, maxFrame: 328 }), /too small/);
  assert.ok(new NoiseWsClient('ws://x/', { ...base, psk: PSK, maxFrame: 329 }));
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base, psk: PSK, verify: undefined }), /verifier/);
});
