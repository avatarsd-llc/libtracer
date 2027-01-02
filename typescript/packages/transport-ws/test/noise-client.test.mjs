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
  assert.equal(client.stats.noise_expired, 1);
  assert.equal(sock.closed, true);
});

test('rekey: IK on the same keys, phases alternate, and no in-order frame is lost at the switch', async () => {
  const { client, responder, sock, up } = setup({ deadlines: { attempt: 10, rekeyAfter: 1000 } });
  const frames = [];
  client.onFrame((f) => frames.push(f));
  connect(sock, responder);
  await up;
  client.poll(0); // stamps the session, promoted outside a poll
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
  // rekey_after drives the next one, on now; the manual rekey's session is stamped by a poll.
  client.poll(0);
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
  connect(sock, responder);
  await up;
  sock.peer = () => {}; // the responder hears nothing more
  client.rekey();
  client.poll(0); // stamps the rekey attempt, started outside a poll
  client.poll(10);
  assert.equal(client.stats.noise_expired, 1);
  assert.equal(client.state, 'up');
  assert.equal(sock.closed, false);
  client.close();
});

test('an abandoned unacknowledged rekey is a session boundary: the connection closes', async () => {
  const { client, responder, sock, up } = setup({ deadlines: { attempt: 10 } });
  connect(sock, responder);
  await up;
  // The responder answers the rekey's first message, but its acknowledgement is lost.
  const ack = responder.wire;
  responder.wire = (b) => (b[0] === 0x21 ? ack(b) : undefined);
  client.rekey();
  assert.equal(client.sending, true);
  client.poll(0);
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
  connect(sock, responder);
  await up;
  client.poll(0);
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
  // With a PSK the client can claim: it accepts an XXpsk3 second message of 98 + C (C = 256).
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base, psk: PSK, maxFrame: 328 }), /too small/);
  assert.ok(new NoiseWsClient('ws://x/', { ...base, psk: PSK, maxFrame: 329 }));
  // IK only: the largest is max(98 + L sent, 50 + C accepted) = 306 at L = 0.
  const ikOnly = { ...base, remoteStatic: new Uint8Array(32).fill(9) };
  assert.throws(() => new NoiseWsClient('ws://x/', { ...ikOnly, maxFrame: 280 }), /too small/);
  assert.ok(new NoiseWsClient('ws://x/', { ...ikOnly, maxFrame: 281 }));
  assert.throws(() => new NoiseWsClient('ws://x/', { ...ikOnly, maxFrame: 400, credential: new Uint8Array(400) }), /too small/);
  assert.ok(new NoiseWsClient('ws://x/', { ...ikOnly, maxFrame: 473, credential: new Uint8Array(400) }));
  // The device family sends an IKpsk2 first message of 122 + L: 634 with a 512-byte credential.
  const device = { ...base, family: 'device', psk: PSK, credential: new Uint8Array(512) };
  assert.throws(() => new NoiseWsClient('ws://x/', { ...device, maxFrame: 608 }), /too small/);
  assert.ok(new NoiseWsClient('ws://x/', { ...device, maxFrame: 609 }));
  assert.throws(() => new NoiseWsClient('ws://x/', { ...base, psk: PSK, verify: undefined }), /verifier/);
});

test('an async verifier is refused: counted, closed and held, never accepted', async () => {
  const { client, responder, sock, up } = setup({ verify: async () => 'board' });
  connect(sock, responder);
  await assert.rejects(up, /verifier refused/);
  assert.equal(client.stats.noise_identity_refused, 1);
  assert.equal(client.held, true);
  assert.equal(sock.closed, true);
  assert.equal(sock.sent.length, 1, 'no third message and no confirmation');
  const thenable = setup({ verify: () => ({ then: () => {} }) });
  connect(thenable.sock, thenable.responder);
  await assert.rejects(thenable.up, /verifier refused/);
});

test('a rekey uses only the verified key of the session; release() acts only when held', async () => {
  const { client, responder, sock, up } = setup();
  connect(sock, responder);
  await up;
  const verified = toHex(client.remoteStatic);
  assert.equal(client.release(hex('11'.repeat(32))), false, 'not held: nothing changes');
  assert.equal(client.release(null), false);
  client.rekey();
  assert.equal(responder.stats.noise_handshake_failed, 0, 'the rekey went to the verified key');
  assert.equal(responder.current.phase, 1);
  assert.equal(toHex(client.remoteStatic), verified);
  client.rekey(); // rekey is not wedged
  assert.equal(responder.current.phase, 0);
  client.close();
  assert.equal(toHex(client.remoteStatic), verified, 'the next connection uses IK with the verified key');
});

test('a key given to release() while held applies to the next connect() only', async () => {
  const { client, responder, sock, up } = setup({ verify: () => null });
  connect(sock, responder);
  await assert.rejects(up);
  const other = hex('22'.repeat(32));
  assert.equal(client.release(other), true);
  assert.equal(toHex(client.remoteStatic), toHex(other));
  const next = client.connect();
  const nextSock = MockSocket.last;
  nextSock.open();
  nextSock.deliver(challenge());
  assert.equal(nextSock.sent[0][0], 0x20, 'IK to the released key');
  client.close();
  await assert.rejects(next);
});

test('an attempt is stamped by the now passed to connect() or by its first poll, never by an old one', async () => {
  const c = new NoiseWsClient('ws://board.invalid/', {
    WebSocket: MockSocket,
    staticPrivateKey: generateStaticKey().privateKey,
    psk: new Uint8Array(32).fill(7),
    verify: () => 'board',
    deadlines: { attempt: 5000 },
  });
  assert.equal(c.poll(1000), undefined); // dormant: no deadline, so the application stops polling
  const up = c.connect(); // much later
  MockSocket.last.open();
  assert.equal(c.poll(9_000_000), 9_005_000, 'the first poll stamps the attempt');
  assert.equal(c.state, 'dialing');
  c.close();
  await assert.rejects(up);
  const up2 = c.connect(20_000_000);
  assert.equal(c.poll(20_004_999), 20_005_000, 'connect(now) stamps it');
  c.poll(20_005_000);
  await assert.rejects(up2, /reached its deadline/);
});

test('the receive bound is applied before any copy, and handed to the WebSocket', async () => {
  const { client, responder, sock, up } = setup({ maxFrame: 400 });
  assert.deepEqual(sock.options, { maxPayload: 425, perMessageDeflate: false });
  connect(sock, responder);
  await up;
  const big = new ArrayBuffer(426);
  big.slice = () => assert.fail('an oversize message is not copied');
  sock.onmessage({ data: big });
  assert.equal(client.stats.malformed_rx, 1);
  client.close();
});

test('a socket that does not report its extensions is closed', async () => {
  const { sock, up } = setup();
  sock.open();
  delete sock.extensions;
  sock.extensions = undefined;
  // re-run the open check on a socket with no extensions property
  const s2 = setup();
  Object.defineProperty(s2.sock, 'extensions', { value: undefined });
  s2.sock.open = function () {
    this.protocol = NOISE_WS_SUBPROTOCOL;
    this.onopen?.({});
  };
  s2.sock.open();
  await assert.rejects(s2.up, /extensions/);
  assert.equal(s2.sock.closed, true);
  sock.close();
  await assert.rejects(up);
});

test('close wipes every session key and destroy() wipes the long-lived secrets', async () => {
  const { client, responder, sock, up } = setup();
  connect(sock, responder);
  await up;
  const session = client['current'];
  const keys = [session['sendKey'], session['recvKey']];
  client.rekey(); // the replaced session is wiped at promotion
  assert.ok(keys.every((k) => k.every((b) => b === 0)), 'the replaced session is wiped');
  const next = client['current'];
  client.close();
  assert.ok([next['sendKey'], next['recvKey']].every((k) => k.every((b) => b === 0)), 'wiped at close');
  const secrets = [client['staticKey'].privateKey, client['psk'], client['kMac']];
  client.destroy();
  assert.ok(secrets.every((k) => k.every((b) => b === 0)), 'destroy wipes the static key, the PSK and its MAC key');
  await assert.rejects(client.connect(), /destroyed/);
});

test('a low-order responder key aborts the IK attempt: nothing is sent, counted, closed', async () => {
  const { client, sock, up } = setup({ psk: undefined, remoteStatic: new Uint8Array(32) });
  sock.open();
  sock.deliver(challenge());
  await assert.rejects(up, /handshake failed/);
  assert.equal(sock.sent.length, 0);
  assert.equal(client.stats.noise_handshake_failed, 1);
  assert.equal(sock.closed, true);
});

test('a verifier that closes the link while it is asked ends the attempt cleanly', async () => {
  let link;
  const { client, responder, sock, up } = setup({
    verify: () => {
      link.close();
      return 'board';
    },
  });
  link = client;
  connect(sock, responder);
  await assert.rejects(up, /closed by the application/);
  assert.equal(sock.sent.length, 1, 'no third message after the close');
  assert.equal(client.state, 'dormant');
});

test('every falsy verifier return refuses: 0, the empty string and NaN included', async () => {
  for (const verdict of [0, '', NaN, 0n]) {
    const { client, responder, sock, up } = setup({ verify: () => verdict });
    connect(sock, responder);
    await assert.rejects(up, /verifier refused/, `verdict ${String(verdict)}`);
    assert.equal(client.stats.noise_identity_refused, 1);
    assert.equal(client.held, true);
    assert.equal(sock.sent.length, 1, 'no third message');
  }
  // The shape the review named: an empty credential makes `c.length && ...` return 0.
  const { up, sock, responder } = setup({ verify: (k, c) => c.length && 'board' });
  connect(sock, responder);
  await assert.rejects(up, /verifier refused/);
});

test('a subject whose inspection throws is a refusal: counted, closed, held', async () => {
  const getter = {};
  Object.defineProperty(getter, 'then', {
    get() {
      throw new Error('boom');
    },
  });
  const proxy = new Proxy(
    {},
    {
      get() {
        throw new Error('trap');
      },
    },
  );
  for (const verdict of [getter, proxy]) {
    const { client, responder, sock, up } = setup({ verify: () => verdict });
    connect(sock, responder);
    await assert.rejects(up, /verifier refused/);
    assert.equal(client.stats.noise_identity_refused, 1);
    assert.equal(client.held, true);
    assert.equal(sock.closed, true);
    assert.equal(client.state, 'dormant');
  }
});

test('a random source that throws ends the attempt at once, with nothing sent', async () => {
  const { client, sock, up } = setup({
    randomBytes: () => {
      throw new Error('no entropy');
    },
  });
  sock.open();
  sock.deliver(challenge());
  await assert.rejects(up, /could not start/);
  assert.equal(sock.sent.length, 0);
  assert.equal(sock.closed, true);
  assert.equal(client.stats.noise_handshake_failed, 0);
});

test('the default random source leaves no unwiped copy of an ephemeral or generated key', async () => {
  const real = globalThis.crypto.getRandomValues.bind(globalThis.crypto);
  const drawn = [];
  const spy = (a) => {
    drawn.push(a);
    return real(a);
  };
  Object.defineProperty(globalThis.crypto, 'getRandomValues', { value: spy, configurable: true });
  try {
    const tab = generateStaticKey();
    assert.equal(drawn[0], tab.privateKey, 'the generated key is the drawn array itself, not a copy of it');
    const { client, responder, sock, up } = setup({ randomBytes: undefined });
    drawn.length = 0;
    connect(sock, responder);
    await up;
    const ephemeral = drawn.filter((a) => a.length === 32);
    assert.equal(ephemeral.length, 1, 'one ephemeral draw');
    assert.ok(ephemeral[0].every((b) => b === 0), 'the ephemeral key is wiped when the handshake ends');
    client.close();
  } finally {
    Object.defineProperty(globalThis.crypto, 'getRandomValues', { value: real, configurable: true });
  }
});

test('a thenable verdict has its then read exactly once', async () => {
  let reads = 0;
  const verdict = {};
  Object.defineProperty(verdict, 'then', {
    get() {
      reads++;
      return reads === 1 ? (resolve, reject) => reject?.(new Error('late')) : undefined;
    },
  });
  const { client, responder, sock, up } = setup({ verify: () => verdict });
  connect(sock, responder);
  await assert.rejects(up, /verifier refused/);
  assert.equal(reads, 1);
  assert.equal(client.stats.noise_identity_refused, 1);
});

test('a socket that does not report bufferedAmount is closed at open; a send never assumes an empty buffer', async () => {
  const a = setup();
  Object.defineProperty(a.sock, 'bufferedAmount', { value: undefined });
  a.sock.open();
  await assert.rejects(a.up, /bufferedAmount/);
  assert.equal(a.sock.closed, true);
  // A socket that stops reporting it after open refuses the send, counted.
  const { client, responder, sock, up } = setup();
  connect(sock, responder);
  await up;
  sock.bufferedAmount = undefined;
  assert.throws(() => client.send(FRAME), /buffer/);
  assert.equal(client.stats.dropped_tx, 1);
  client.close();
});
