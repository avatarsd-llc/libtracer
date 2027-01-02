// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Vector-level correctness (ADR-0034 "the gate"): the client's outbound
 * payload builders MUST produce the shared conformance vectors byte-for-byte,
 * and the inbound path MUST decode VALUE vectors into the right payload.
 *
 * This pins wire-compatibility WITHOUT a live peer.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';
import {
  decode,
  encode,
  ERROR,
  TYPE,
  PATH_REF_ELEMENT_BYTES,
  MAX_PATH_REF_ELEMENTS,
  MAX_TLV_BYTES,
} from '@avatarsd-llc/libtracer';
import {
  LibtracerClient,
  encodeValue,
  encodePath,
  pathSegments,
  encodeSubscriber,
  encodeConnSpec,
  DELIVERY_DURABILITY_REQUEST,
  DELIVERY_PERMANENT,
  DELIVERY_CLASS,
  deliveryClassBits,
  deliveryClassOf,
  encodeFwd,
  encodeField,
  decodeField,
  decodeSubscriberEntry,
  entryLevel,
  FieldError,
  decodeFwd,
  firstChild,
  replyErrorCode,
  replyErrorPath,
  encodeReplyWrite,
  isReplyWrite,
  replyTokenOf,
  isReplyToken,
  learnedChain,
  FWD_OP,
  FWD_ERROR,
} from '../dist/index.js';
import { ACK, errorOutcome, entryOutcome } from './reply-helpers.mjs';

const HERE = dirname(fileURLToPath(import.meta.url));
/** @brief test/ -> client -> packages -> typescript -> bindings -> repo root. */
const VECTORS = join(HERE, '..', '..', '..', '..', 'conformance', 'vectors', 'v1');

/** @brief Read a vector's canonical `input.bin` bytes. */
function vector(rel) {
  return new Uint8Array(readFileSync(join(VECTORS, ...rel.split('/'), 'input.bin')));
}

/** @brief Byte-for-byte equality. @param {Uint8Array} a @param {Uint8Array} b */
function sameBytes(a, b) {
  return a.length === b.length && a.every((x, i) => x === b[i]);
}

test('encodeSubscriber matches the subscriber-path vector byte-for-byte', () => {
  const expected = vector('tlv-types/subscriber-path');
  const built = encodeSubscriber(['sensor', 'temp']);
  assert.ok(sameBytes(built, expected), `built ${Buffer.from(built).toString('hex')} != ${Buffer.from(expected).toString('hex')}`);
  // Same via the static method on the client class.
  assert.ok(sameBytes(LibtracerClient.encodeSubscriber(['sensor', 'temp']), expected));
});

/**
 * @brief RFC-0022 §3.A — the packed delivery-policy word, bound to the three
 * `subscriber/policy-*` vectors.
 *
 * These are NOT gated on a live peer: the conformance harness only proves
 * `encode(decode(input.bin)) == input.bin`, which any well-formed TLV satisfies, so a
 * binding could score `ok` on these vectors while implementing none of the field. The
 * claim is made here instead, against `encodeSubscriber`'s own bytes.
 */
test('encodeSubscriber emits the RFC-0022 delivery-policy vectors byte-for-byte', () => {
  // §5.2 — bit 5 alone: the durability request.
  const durability = vector('subscriber/policy-durability');
  assert.ok(
    sameBytes(encodeSubscriber(['client'], { deliveryPolicy: DELIVERY_DURABILITY_REQUEST }), durability),
    `durability: ${hex(encodeSubscriber(['client'], { deliveryPolicy: DELIVERY_DURABILITY_REQUEST }))}`,
  );
  assert.equal(DELIVERY_DURABILITY_REQUEST, 0x0020, 'durability_request is bit 5');

  // §5.3 — every reserved bit (11-15) set, plus bits 6-10 and reliability=1 under them. A
  // sender MUST be able to emit them verbatim; masking them here would change the bytes.
  const reserved = vector('subscriber/policy-reserved-bits');
  assert.ok(
    sameBytes(encodeSubscriber(['client'], { deliveryPolicy: 0xffc1 }), reserved),
    `reserved: ${hex(encodeSubscriber(['client'], { deliveryPolicy: 0xffc1 }))}`,
  );

  // §5.1 — absent. An all-zero policy emits NO SETTINGS child, so the bytes are
  // byte-identical to a pre-RFC-0022 sender's; and the `policy-absent` vector's own
  // SETTINGS child names `delivery_compact`, NOT the policy — a decoder must read the
  // word by NAME, never by position.
  const plain = encodeSubscriber(['client']);
  assert.ok(sameBytes(plain, encodeSubscriber(['client'], { deliveryPolicy: 0 })), 'zero == absent');
  const plainTlv = decode(plain);
  assert.equal(plainTlv.type, TYPE.SUBSCRIBER);
  assert.equal(plainTlv.children.length, 1, 'an all-zero policy emits no SETTINGS child');

  const absentTlv = decode(vector('subscriber/policy-absent'));
  const settings = absentTlv.children.find((c) => c.type === TYPE.SETTINGS);
  assert.ok(settings, 'the policy-absent vector DOES carry a SETTINGS child');
  const keys = settings.children.filter((c) => c.type === TYPE.NAME).map((c) => new TextDecoder().decode(c.payload));
  assert.deepEqual(keys, ['delivery_compact'], 'and it names a NEIGHBOURING key, not the policy');
});

/**
 * @brief `subscriber/compact-key-retired` (RFC-0032 §6.2, §12.2): an older consumer's
 * `delivery_compact = 1` opt-in. The key is retired: the record decodes, it names no
 * `delivery_policy` (so the policy is all-zero), and this client exports no reader that could
 * surface a compaction opt-in.
 */
test('the retired delivery_compact key decodes and surfaces no compaction opt-in', async () => {
  const tlv = decode(vector('subscriber/compact-key-retired'));
  assert.equal(tlv.type, TYPE.SUBSCRIBER);
  assert.equal(tlv.children[0].type, TYPE.PATH, 'the target is still a PATH');
  const settings = tlv.children.find((c) => c.type === TYPE.SETTINGS);
  const keys = settings.children.filter((c) => c.type === TYPE.NAME).map((c) => new TextDecoder().decode(c.payload));
  assert.deepEqual(keys, ['delivery_compact'], 'only the retired key: no delivery_policy, so all-zero');
  const client = await import('../dist/index.js');
  assert.deepEqual(
    Object.keys(client).filter((k) => /compact/i.test(k)),
    [],
    'no export reads or raises a compaction opt-in',
  );
});

/**
 * @brief `tlv-types/retired-route-handle-*` (RFC-0032 §6.1, §12.2): the retired `0x11`,
 * `0x12` and `0x13` codes. Each decodes structurally under a code `TYPE` does not name, a
 * reader skips it by its declared length, and the frame that follows still parses.
 */
test('the retired route-handle codes are unknown and skip by their declared length', () => {
  const after = encodeValue(new Uint8Array([0x0d, 0x0c, 0x0b, 0x0a]));
  const named = new Set(Object.values(TYPE));
  for (const [code, name] of [
    [0x11, 'tlv-types/retired-route-handle-advertise'],
    [0x12, 'tlv-types/retired-route-handle-compact'],
    [0x13, 'tlv-types/retired-route-handle-handle-nack'],
  ]) {
    const frame = vector(name);
    const tlv = decode(frame);
    assert.equal(tlv.type, code, `${name}: keeps its type byte`);
    assert.equal(named.has(code), false, `${name}: TYPE names no meaning for it`);
    assert.ok(sameBytes(encode(tlv), frame), `${name}: re-encodes byte for byte`);

    const buf = new Uint8Array(frame.length + after.length);
    buf.set(frame, 0);
    buf.set(after, frame.length);
    assert.equal(buf[1] & 0x08, 0, `${name}: a plain 4-byte header`);
    const declared = 4 + (buf[2] | (buf[3] << 8));
    assert.equal(declared, frame.length, `${name}: the header declares exactly its own length`);
    const next = decode(buf.subarray(declared));
    assert.equal(next.type, TYPE.VALUE, `${name}: the frame after it still parses`);
    assert.ok(sameBytes(next.payload, new Uint8Array([0x0d, 0x0c, 0x0b, 0x0a])));
  }
});

/**
 * @brief `subscriber/target-as-value-refused`: a VALUE is never a path on the wire (#1987).
 * The record spells its target as `VALUE "/client"`, so it carries no PATH child and names no
 * target; `encodeSubscriber` only ever emits the PATH form.
 */
test('a SUBSCRIBER whose target is a VALUE string carries no target PATH', () => {
  const tlv = decode(vector('subscriber/target-as-value-refused'));
  assert.equal(tlv.type, TYPE.SUBSCRIBER);
  assert.equal(tlv.children.some((c) => c.type === TYPE.PATH), false, 'no PATH child: no target');
  assert.equal(tlv.children[0].type, TYPE.VALUE, 'the target is spelled as a VALUE');
  const built = decode(encodeSubscriber(['client']));
  assert.equal(built.children[0].type, TYPE.PATH, 'the encoder emits the PATH form');
});

/**
 * @brief `subscriber/no-target-refused`: a SUBSCRIBER without a target PATH is not an
 * unsubscribe (RFC-0009 erratum 2026-10-08). The bytes are not the slot-clear sentinel, which
 * is the empty STATUS; a client's own durable subscribe sends them, always with a return
 * address. The refusal without one is pinned by the C++ core.
 */
test('the no-target SUBSCRIBER vector carries no PATH and is not the sentinel', () => {
  const bytes = vector('subscriber/no-target-refused');
  const tlv = decode(bytes);
  assert.equal(tlv.type, TYPE.SUBSCRIBER);
  assert.equal(tlv.children.filter((c) => c.type === TYPE.PATH).length, 0, 'no target PATH');
  assert.ok(sameBytes(encode(tlv), bytes), 'round-trips');
  assert.ok(sameBytes(encodeSubscriber(null, { deliveryPolicy: DELIVERY_DURABILITY_REQUEST }), bytes));
  const sentinel = vector('framing/empty-status-ok');
  assert.ok(!sameBytes(bytes, sentinel), 'not the empty-STATUS sentinel');
});

/**
 * @brief `subscriber/no-target`: a routed `:subscribers[]` append needs no target (#2016).
 * The record has no children, so it names no target PATH; on the routed append it means the
 * writer (RFC-0021 Amendment 2, rule 2). It is what `subscribe` sends. The graph-side
 * admission is pinned by the C++ core.
 */
test('the no-target SUBSCRIBER vector is a SUBSCRIBER with no children', () => {
  const bytes = vector('subscriber/no-target');
  const tlv = decode(bytes);
  assert.equal(tlv.type, TYPE.SUBSCRIBER);
  assert.equal(tlv.children.length, 0, 'no children: no target PATH');
  assert.ok(sameBytes(encode(tlv), bytes), 'round-trips');
  assert.ok(sameBytes(encodeSubscriber(null), bytes), 'a null target encodes to these bytes');
  assert.throws(() => encodeSubscriber([]), /at least one segment/, 'an empty path is not an omitted one');
});

/**
 * @brief The appends of RFC-0021 Amendments 2 and 3, and the permanent record: the builders
 * produce the vectors. What a producer does with each is pinned by the C++ core.
 */
test('the RFC-0021 target and permanent vectors match the builders byte-for-byte', () => {
  const append = (target, deliveryPolicy) =>
    encodeFwd({
      op: FWD_OP.WRITE,
      dst: ['sensor', 'temp'],
      field: ':subscribers[]',
      src: ['x'],
      payload: encodeSubscriber(target, { deliveryPolicy }),
    });
  assert.equal(DELIVERY_PERMANENT, 0x0400, 'permanent is bit 10');
  const mount = ['net', 'ws-client'];
  for (const [name, built] of [
    ['target-local', append(['control', 'input'])],
    ['target-unresolved', append(['control', 'missing'])],
    ['duplicate-other-party', append([...mount, 'client1', 'control', 'input'])],
    ['same-target-replaces', append(['control', 'input'], 0x0001)],
    ['permanent-unnamed-peer', append(null, DELIVERY_PERMANENT)],
    ['permanent-named-peer', append(null, DELIVERY_PERMANENT)],
    ['policy-permanent', encodeSubscriber([...mount, 'b', 'control', 'input'], { deliveryPolicy: DELIVERY_PERMANENT })],
  ])
    assert.ok(sameBytes(built, vector(`subscriber/${name}`)), `${name}: built ${hex(built)}`);
});

/** @brief The decode half: the policy word is read back out of the vectors' own bytes. */
test('the delivery-policy word decodes out of the policy vectors', () => {
  /** @brief The u16 under `delivery_policy`, or null when the record names none. */
  const policyOf = (bytes) => {
    const tlv = decode(bytes);
    for (const c of tlv.children) {
      if (c.type !== TYPE.SETTINGS) continue;
      for (let i = 0; i + 1 < c.children.length; i++) {
        if (c.children[i].type !== TYPE.NAME) continue;
        if (new TextDecoder().decode(c.children[i].payload) !== 'delivery_policy') continue;
        const v = c.children[i + 1];
        return v.payload[0] | (v.payload[1] << 8);
      }
    }
    return null;
  };
  assert.equal(policyOf(vector('subscriber/policy-absent')), null, 'absent => no policy word');
  assert.equal(policyOf(vector('subscriber/policy-durability')), 0x0020);
  assert.equal(policyOf(vector('subscriber/policy-permanent')), DELIVERY_PERMANENT);
  const rsvd = policyOf(vector('subscriber/policy-reserved-bits'));
  assert.equal(rsvd, 0xffc1);
  // The honoured bits decode from UNDER the reserved ones, and nothing leaks up.
  assert.equal(rsvd & 0x0003, 1, 'reliability = 1');
  assert.equal((rsvd >> 2) & 0x0007, 0, 'priority = 0');
  assert.equal((rsvd & 0x0020) !== 0, false, 'durability_request clear');
  // Bits 6-7 are the delivery class, bit 10 is permanent, 11-15 are what is reserved.
  assert.equal(deliveryClassOf(rsvd), DELIVERY_CLASS.STREAM, 'delivery_class = 3 (stream)');
  assert.equal(rsvd & DELIVERY_PERMANENT, DELIVERY_PERMANENT, 'permanent set');
  assert.equal(rsvd >> 11, 0x1f, 'and the reserved range is 11-15');
});

/** @brief The delivery class packs into bits 6-7 and reads back out of them, and CONFLATE
 * is `0` — which is why the assignment costs no wire byte (RFC-0025 §4.1). */
test('the delivery class occupies bits 6-7 and defaults to conflate', () => {
  assert.equal(DELIVERY_CLASS.CONFLATE, 0, 'conflate is 0 — an absent word IS conflate');
  assert.equal(deliveryClassBits(DELIVERY_CLASS.STREAM), 0x00c0);
  assert.equal(deliveryClassBits(DELIVERY_CLASS.BATCH), 0x0080);
  assert.equal(deliveryClassOf(0xff3f), DELIVERY_CLASS.CONFLATE, 'nothing else reaches it');
  for (const cls of Object.values(DELIVERY_CLASS))
    assert.equal(deliveryClassOf(deliveryClassBits(cls)), cls, `class ${cls} round-trips`);
  // An all-zero policy emits no SETTINGS child at all, so a conflate-class subscriber is
  // byte-identical to a pre-RFC-0025 one.
  assert.ok(
    sameBytes(encodeSubscriber(['client'], { deliveryPolicy: deliveryClassBits(DELIVERY_CLASS.CONFLATE) }),
              encodeSubscriber(['client'])),
    'conflate adds no bytes',
  );
});

test('encodePath matches the path-sensor-temp vector byte-for-byte', () => {
  assert.ok(sameBytes(encodePath(['sensor', 'temp']), vector('path/path-sensor-temp')));
});

test('encodeValue matches the value-bool-true vector byte-for-byte', () => {
  assert.ok(sameBytes(encodeValue(new Uint8Array([0x01])), vector('tlv-types/value-bool-true')));
});

test('encodeValue (LL=1) matches the value-ll-u32 vector byte-for-byte', () => {
  const built = encodeValue(new Uint8Array([0xaa, 0xbb, 0xcc]), { longLength: true });
  assert.ok(sameBytes(built, vector('tlv-types/value-ll-u32')));
});

test('encodeValue (absolute wire timestamp) matches the value-ts-abs vector byte-for-byte', () => {
  // bytes_le 08 07 06 05 04 03 02 01 => u64 LE 0x0102030405060708.
  const built = encodeValue(new Uint8Array([0xaa, 0xbb, 0xcc]), { timestampNs: 0x0102030405060708n });
  assert.ok(sameBytes(built, vector('tlv-types/value-ts-abs')));
});

test('inbound: a VALUE vector decodes to its payload via the core codec', () => {
  const tlv = decode(vector('tlv-types/value-ll-u32'));
  assert.equal(tlv.type, TYPE.VALUE);
  assert.ok(sameBytes(tlv.payload, new Uint8Array([0xaa, 0xbb, 0xcc])));
});

test('invalid path segments are rejected before any bytes are emitted', () => {
  assert.throws(() => encodePath([]), /at least one segment/);
  assert.throws(() => encodePath(['a/b']), /reserved character/);
  assert.throws(() => encodePath(['']), /1\.\.64/);
  assert.throws(() => encodePath(['x'.repeat(65)]), /1\.\.64/);
});

test('the segment cap is 255 and, packed, the COUNT binds first (RFC-0023 / RFC-0018)', () => {
  // 33 segments: rejected by the inherited cap of 32, legal now. Packed: 33 * (1 + 1) = 66.
  assert.equal(encodePath(Array(33).fill('a')).length, 4 + 33 * 2);
  // 204 segments: 408 bytes packed — nowhere near the byte cap that used to bind here.
  assert.equal(encodePath(Array(204).fill('a')).length, 4 + 408);
  // THE CROSSOVER (RFC-0018 §5): 255 one-byte segments are 510 bytes, so the COUNT cap is
  // what fires now. Under the retired NAME-child encoding the same path was 1275 bytes and
  // the BYTE cap fired first — which is why RFC-0023 §4.2 recorded that the count clause
  // could never trigger. It can.
  assert.equal(encodePath(Array(255).fill('a')).length, 4 + 510);
  assert.throws(() => encodePath(Array(256).fill('a')), /at most 255 segments/);
  // And the byte cap still exists, one clause further out: 20 segments of 64 bytes are
  // 20 * 65 = 1300 bytes, over the 1024 budget, at a segment count well inside the cap.
  assert.throws(() => encodePath(Array(20).fill('x'.repeat(64))), /at most 1024 bytes/);
});

test('pathSegments round-trips a packed PATH and refuses the RFC-0018 escape', () => {
  const dec = decode(encodePath(['sensor', 'temp']));
  assert.deepEqual(pathSegments(dec), ['sensor', 'temp']);
  // The graph root: an empty body, zero segments.
  assert.deepEqual(pathSegments({ ...dec, payload: new Uint8Array(0) }), []);
  // The §5.4 escape — admissible in a frame path, refused in KEY context, which is what a
  // caller asking for segments is in.
  const escaped = new Uint8Array([6, 115, 101, 110, 115, 111, 114, 0x00, 0x16, 0x04, 1, 0, 2, 0]);
  assert.throws(() => pathSegments({ ...dec, payload: escaped }), /escape record/);
  // Ragged framing: a record whose declared length runs past the body.
  assert.throws(() => pathSegments({ ...dec, payload: new Uint8Array([9, 98, 97, 100]) }),
    /runs past the body/);
  // A structured (pre-RFC-0018) PATH is not a packed one.
  assert.throws(() => pathSegments({ ...dec, opt: { ...dec.opt, pl: true } }), /packed PATH/);
});

/* ----------------------------------------------------- RFC-0004 FWD / FIELD --- */

const hex = (b) => Buffer.from(b).toString('hex');

test('encodeFwd matches the fwd-read vector byte-for-byte', () => {
  const built = encodeFwd({ op: FWD_OP.READ, dst: ['sensor', 'temp'], src: ['reply-ep', TOKEN] });
  const expected = vector('fwd/fwd-read');
  assert.ok(sameBytes(built, expected), `${hex(built)} != ${hex(expected)}`);
});

test('encodeFwd matches the fwd-write-value vector byte-for-byte', () => {
  const built = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['sensor', 'temp'],
    src: ['reply-ep', TOKEN],
    payload: encodeValue(new Uint8Array([0xd2, 0x04, 0x00, 0x00])), // VALUE u32 LE 1234
  });
  assert.ok(sameBytes(built, vector('fwd/fwd-write-value')), hex(built));
});

/** @brief The reply token every re-authored #1946 vector carries: epoch 1, slot 0, generation 1. */
const TOKEN = '~o00000001000000000001';

/** @brief The bytes a vector's manifest gives as its `answer`. */
function answerOf(rel) {
  const m = JSON.parse(readFileSync(join(VECTORS, ...rel.split('/'), 'expected.json'), 'utf8'));
  return Uint8Array.from(Buffer.from(m.answer.hex, 'hex'));
}

/** @brief A PAIR record: `00 16 08 <u32 index LE> <u32 generation LE>`. */
function pair(index, generation) {
  const b = new Uint8Array(11);
  b.set([0x00, 0x16, 0x08]);
  const v = new DataView(b.buffer);
  v.setUint32(3, index, true);
  v.setUint32(7, generation, true);
  return b;
}

/** @brief Packed NAME records. */
const names = (...segs) => Uint8Array.from(segs.flatMap((x) => [x.length, ...new TextEncoder().encode(x)]));
const cat = (...parts) => Uint8Array.from(parts.flatMap((x) => [...x]));

test('AWAIT and REPLY are retired: encodeFwd builds READ and WRITE only (RFC-0030 §10.1)', () => {
  assert.deepEqual(Object.keys(FWD_OP), ['READ', 'WRITE']);
  for (const op of [2, 3]) {
    assert.throws(() => encodeFwd({ op, dst: ['sensor', 'temp'], src: [TOKEN] }), RangeError);
  }
  assert.throws(() => encodeFwd({ op: FWD_OP.READ, dst: ['x'], src: [TOKEN], payload: ACK }), RangeError);
});

test('fwd/op-await-retired: the old opcode decodes; its answer is a TYPE_MISMATCH reply write', () => {
  const req = decodeFwd(vector('fwd/op-await-retired'));
  assert.equal(req.op, 2);
  assert.deepEqual(pathSegments(req.src), [TOKEN]);
  assert.equal(req.payload, null, 'nothing past src is read on a retired opcode');
  const answer = answerOf('fwd/op-await-retired');
  assert.ok(sameBytes(encodeReplyWrite([TOKEN], errorOutcome(FWD_ERROR.TYPE_MISMATCH), names('sensor', 'temp')), answer));
  assert.equal(replyErrorCode(decodeFwd(answer)), FWD_ERROR.TYPE_MISMATCH);
});

test('fwd/op-reply-retired: a client handed the old REPLY frame resolves nothing with it', async () => {
  let receiver = null;
  const sent = [];
  const c = new LibtracerClient({ send: (f) => sent.push(f), onFrame: (r) => (receiver = r) }, { replyEndpoint: ['reply-ep'] });
  const p = c.read('/sensor/temp');
  receiver(vector('fwd/op-reply-retired'));
  const marker = Symbol('pending');
  assert.equal(await Promise.race([p.then(() => 'resolved', () => 'rejected'), Promise.resolve(marker)]), marker);
  assert.equal(c.replyUnmatched, 0, 'not even a reply write: it is dropped before matching');
});

test('encodeFwd matches the fwd-write-subscriber-field vector byte-for-byte (subscribe)', () => {
  const built = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['sensor', 'temp'],
    field: ':subscribers[]',
    src: ['reply-ep', TOKEN],
    payload: encodeSubscriber(['reply-ep']),
  });
  assert.ok(sameBytes(built, vector('fwd/fwd-write-subscriber-field')), hex(built));
});

test('encodeField matches the field-indexed / field-nested / field-append vectors', () => {
  assert.ok(sameBytes(encodeField(':subscribers[3]'), vector('field/field-indexed')), 'field-indexed');
  assert.ok(sameBytes(encodeField(':settings.app'), vector('field/field-nested')), 'field-nested');
  assert.ok(sameBytes(encodeField(':subscribers[]'), vector('field/field-append')), 'field-append');
});

test('decodeField reads the field vectors back, by position', () => {
  assert.deepEqual(decodeField(decode(vector('field/field-indexed'))), [
    { name: 'subscribers', index: 3, mode: 'ELEMENT' },
  ]);
  assert.deepEqual(decodeField(decode(vector('field/field-append'))), [
    { name: 'subscribers', mode: 'ELEMENT' },
  ]);
  assert.deepEqual(decodeField(decode(vector('field/field-nested'))), [
    { name: 'settings', mode: 'SCALAR' },
    { name: 'app', mode: 'SCALAR' },
  ]);
});

test('field/element-generation: an [N] level that names one entry by its generation', () => {
  const bin = vector('field/element-generation');
  const level = entryLevel({ slot: 0, generation: 1 });
  assert.ok(sameBytes(encodeField([level]), bin), 'encodeField emits the vector');
  assert.deepEqual(decodeField(decode(bin)), [level]);
});

/** @brief A FIELD node of NAME levels, each followed by VALUEs with the raw bodies given. */
function rawField(levels) {
  const te = new TextEncoder();
  const node = (type, payload) => ({ type, opt: { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false }, payload, children: [], trailer: null });
  const children = levels.flatMap(([name, values]) => [
    node(TYPE.NAME, te.encode(name)),
    ...values.map((v) => node(TYPE.VALUE, Uint8Array.from(v))),
  ]);
  return decode(encode({ type: TYPE.FIELD, opt: { pl: true, ts: false, cr: false, ll: false, cw: false, tf: false }, payload: new Uint8Array(0), children, trailer: null }));
}

test('decodeField applies the RFC-0030 §9.7 generation and index rules', () => {
  const G = [1, 0, 0, 0];
  const E = [1];
  const refused = (levels, code) =>
    assert.throws(() => decodeField(rawField(levels)), (e) => e instanceof FieldError && e.code === code);
  // An index of any width up to 4 bytes is read by position, not by its width.
  assert.deepEqual(decodeField(rawField([['subscribers', [[7], E]]])), [
    { name: 'subscribers', index: 7, mode: 'ELEMENT' },
  ]);
  refused([['subscribers', [[0], [1, 0], E]]], FWD_ERROR.INVALID_PATH); // generation not 4 bytes
  refused([['subscribers', [[0], G, E]], ['x', [[0], G, E]]], FWD_ERROR.INVALID_PATH); // two
  refused([['subscribers', [[0], G, [2]]]], FWD_ERROR.INVALID_PATH); // not an ELEMENT index
  refused([['subscribers', [[9]]]], FWD_ERROR.INVALID_PATH); // index_mode outside 0..2
  refused([['subscribers', [[0, 0, 1, 0], E]]], FWD_ERROR.NOT_FOUND); // above 65535
  refused([['subscribers', [[1, 0, 0, 0, 0], E]]], FWD_ERROR.NOT_FOUND); // wider than a u32
  assert.equal(decodeField(rawField([['subscribers', [[0xff, 0xff], E]]]))[0].index, 0xffff);
  refused([['subscribers', [[0, 0, 1, 0], [1], E]]], FWD_ERROR.INVALID_PATH); // malformed first
  // The C++ reference's other refusals: a fourth VALUE, a name past its bound, a ninth level.
  refused([['subscribers', [[0], G, E, E]]], FWD_ERROR.INVALID_PATH);
  refused([['n'.repeat(65), []]], FWD_ERROR.INVALID_PATH);
  refused(Array(9).fill(['a', []]), FWD_ERROR.INVALID_PATH);
  // A SCALAR level that carries an index survives a round trip.
  const scalar = decodeField(rawField([['settings', [[0, 0, 0, 0], [0]]]]));
  assert.deepEqual(scalar, [{ name: 'settings', index: 0, mode: 'SCALAR' }]);
  assert.deepEqual(decodeField(decode(encodeField(scalar))), scalar);
  // A generation is built only on an ELEMENT level that has an index.
  assert.throws(() => encodeField([{ name: 'settings', generation: 1 }]), RangeError);
  assert.throws(() => encodeField([{ name: 'subscribers', mode: 'ELEMENT', generation: 1 }]), RangeError);
});

test('subscriber/append-returns-identity: the reply write carries the entry identity', () => {
  const bin = vector('subscriber/append-returns-identity');
  const reply = decodeFwd(bin);
  assert.equal(reply.op, FWD_OP.WRITE);
  assert.ok(isReplyWrite(reply));
  assert.equal(reply.src.payload.length, 0, 'a reply write asks for no reply');
  assert.deepEqual(decodeSubscriberEntry(reply.payload), { slot: 0, generation: 1 });
  assert.ok(sameBytes(encodeReplyWrite([TOKEN], entryOutcome(0, 1), pair(2, 0)), bin), 'encodeReplyWrite emits it');
  assert.throws(() => decodeSubscriberEntry(decode(encodeValue(new Uint8Array(4)))), RangeError);
  assert.throws(() => decodeSubscriberEntry(null), RangeError);
});

test('subscriber/append-idempotent: an append the client builds byte for byte', () => {
  const bin = vector('subscriber/append-idempotent');
  const built = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['sensor', 'temp'],
    field: ':subscribers[]',
    src: [TOKEN],
    payload: encodeSubscriber(['x']),
  });
  assert.ok(sameBytes(built, bin), 'encodeFwd emits the vector');
  assert.deepEqual(decodeField(decodeFwd(bin).field), [{ name: 'subscribers', mode: 'ELEMENT' }]);
});

test('subscriber/append-composed-target-drops-token: the subscribe the client sends, and its ack', () => {
  const bin = vector('subscriber/append-composed-target-drops-token');
  const built = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['sensor', 'temp'],
    field: ':subscribers[]',
    src: ['display', 'temp', TOKEN], // the target, then the token (RFC-0021 Amendment 4)
    payload: encodeSubscriber(null),
  });
  assert.ok(sameBytes(built, bin), hex(built));
  const ack = answerOf('subscriber/append-composed-target-drops-token');
  assert.ok(sameBytes(encodeReplyWrite(['display', 'temp', TOKEN], entryOutcome(0, 1), pair(2, 0)), ack));
  assert.equal(replyTokenOf(decodeFwd(ack).dst), TOKEN);
});

test('subscriber/duplicate-refreshes-way-back: its answer is the same identity reply write', () => {
  const ack = answerOf('subscriber/duplicate-refreshes-way-back');
  assert.ok(sameBytes(encodeReplyWrite(['display', 'temp', TOKEN], entryOutcome(0, 1), pair(2, 0)), ack));
  const req = decodeFwd(vector('subscriber/duplicate-refreshes-way-back'));
  assert.equal(req.payload.type, TYPE.SUBSCRIBER, 'the payload stands before the trailing 0x15');
  assert.equal(req.reverse.type, TYPE.PATH_REF_REVERSE);
});

/** @brief The reply path every reply vector routes home: two mount runs, then the seed `/reply-ep/~o…`. */
const REPLY_DST = ['net', 'downlink', 'a', 'net', 'downlink', 'cli', 'reply-ep', TOKEN];

test('fwd/fwd-reply-result: a reply write, src empty, the PAIR in 0x15, the value last', () => {
  const bin = vector('fwd/fwd-reply-result');
  const parsed = decodeFwd(bin);
  assert.equal(parsed.op, FWD_OP.WRITE);
  assert.deepEqual(pathSegments(parsed.dst), REPLY_DST);
  assert.equal(replyTokenOf(parsed.dst), TOKEN);
  assert.equal(parsed.src.payload.length, 0);
  assert.ok(sameBytes(parsed.reverse.payload, pair(3, 1)));
  assert.equal(parsed.payload.type, TYPE.VALUE);
  assert.ok(sameBytes(parsed.payload.payload, new Uint8Array([0xd2, 0x04, 0x00, 0x00])));
  const value = encodeValue(new Uint8Array([0xd2, 0x04, 0x00, 0x00]));
  assert.ok(sameBytes(encodeReplyWrite(REPLY_DST, value, pair(3, 1)), bin), 'encodeReplyWrite emits it');
  assert.equal(replyErrorCode(parsed), 0, 'a value is no error');
});

test('fwd/terminus-stamps-arrival-door: the terminus addresses its reply from its own root', () => {
  const parsed = decodeFwd(vector('fwd/terminus-stamps-arrival-door'));
  assert.deepEqual(pathSegments(parsed.dst), ['net', 'downlink', 'b', ...REPLY_DST]);
  assert.ok(isReplyWrite(parsed));
});

test('fwd/fwd-reply-error: a top-level ERROR outcome, and replyErrorCode reads NOT_FOUND', () => {
  const bin = vector('fwd/fwd-reply-error');
  const parsed = decodeFwd(bin);
  assert.equal(parsed.op, FWD_OP.WRITE);
  assert.deepEqual(pathSegments(parsed.dst), REPLY_DST);
  assert.equal(parsed.payload.type, TYPE.ERROR, 'not wrapped in a STATUS');
  assert.ok(sameBytes(parsed.reverse.payload, names('sensor', 'temp')), 'the residual dst seeds 0x15');
  assert.equal(replyErrorCode(parsed), FWD_ERROR.NOT_FOUND);
  assert.equal(replyErrorPath(parsed), null);
  assert.ok(sameBytes(encodeReplyWrite(REPLY_DST, errorOutcome(FWD_ERROR.NOT_FOUND), names('sensor', 'temp')), bin));
  assert.equal(learnedChain(parsed.reverse, 1024), null, 'NAMEs alone teach no chain');
});

test('fwd/fwd-reply-error-with-description: the identity is the ERROR\'s first child', () => {
  const parsed = decodeFwd(vector('fwd/fwd-reply-error-with-description'));
  assert.equal(parsed.payload.type, TYPE.ERROR);
  assert.equal(parsed.payload.children[0].type, TYPE.VALUE);
  assert.equal(parsed.payload.children[1].type, TYPE.DESCRIPTION, 'the detail follows the identity');
  assert.equal(replyErrorCode(parsed), FWD_ERROR.NOT_FOUND);
  assert.equal(firstChild(parsed.payload, TYPE.DESCRIPTION), parsed.payload.children[1]);
});

test('fwd/reply-error-wrapped-not-an-error: an ERROR inside a STATUS reads no code', () => {
  const parsed = decodeFwd(vector('fwd/reply-error-wrapped-not-an-error'));
  assert.equal(parsed.payload.type, TYPE.STATUS, 'the old wrapped spelling');
  assert.equal(replyErrorCode(parsed), 0);
  assert.equal(replyErrorPath(parsed), null);
});

test('fwd/pair-stale-generation-not-found: the refused PAIR is echoed as the 0x15 seed', () => {
  const bin = vector('fwd/pair-stale-generation-not-found');
  const parsed = decodeFwd(bin);
  assert.equal(replyErrorCode(parsed), FWD_ERROR.NOT_FOUND);
  assert.ok(sameBytes(encodeReplyWrite([TOKEN], errorOutcome(FWD_ERROR.NOT_FOUND), pair(3, 1)), bin));
});

test('fwd/reply-0x15-forward-chain: the chain a matched reply teaches, head first', () => {
  const chain = cat(pair(5, 1), pair(7, 1), pair(3, 1));
  const parsed = decodeFwd(vector('fwd/reply-0x15-forward-chain'));
  assert.deepEqual(pathSegments(parsed.dst), ['reply-ep', TOKEN], 'dst consumed to the reply path');
  assert.equal(parsed.src.payload.length, 0, 'src still empty after two hops');
  assert.deepEqual(learnedChain(parsed.reverse, 1024), chain);
  assert.equal(learnedChain(parsed.reverse, chain.length), null, 'not kept when no shorter than the path');
  const pairHop = decodeFwd(vector('fwd/reply-0x15-forward-chain-pair'));
  assert.deepEqual(learnedChain(pairHop.reverse, 1024), cat(pair(7, 1), pair(3, 1)));
  const nameHop = decodeFwd(vector('fwd/reply-0x15-forward-chain-name'));
  assert.deepEqual(learnedChain(nameHop.reverse, 1024), cat(names('net', 'uplink', 'b'), pair(3, 1)), 'a NAME run hop');
});

test('fwd/write-error-value-refused: the bytes are buildable; an ERROR is never a value', () => {
  const built = encodeFwd({ op: FWD_OP.WRITE, dst: ['sensor', 'temp'], src: [TOKEN], payload: errorOutcome(FWD_ERROR.NOT_FOUND) });
  assert.ok(sameBytes(built, vector('fwd/write-error-value-refused')), hex(built));
  const answer = answerOf('fwd/write-error-value-refused');
  assert.equal(replyErrorCode(decodeFwd(answer)), FWD_ERROR.TYPE_MISMATCH);
});

test('fwd/empty-src-preserved-across-hop: an unacknowledged write carries the empty src', () => {
  const built = encodeFwd({
    op: FWD_OP.WRITE,
    dst: ['net', 'uplink', 'c', 'sensor', 'temp'],
    src: [],
    payload: encodeValue(new Uint8Array([0xd2, 0x04, 0x00, 0x00])),
  });
  assert.ok(sameBytes(built, vector('fwd/empty-src-preserved-across-hop')), hex(built));
});

test('path/segment-reserved-reply-token: the codec carries it, the segment predicate refuses it', () => {
  const bin = vector('path/segment-reserved-reply-token');
  assert.deepEqual(pathSegments(decode(bin)), ['display', TOKEN]);
  assert.ok(sameBytes(encode(decode(bin)), bin));
  assert.throws(() => encodePath(['display', TOKEN]), /reserved reply-token prefix/);
  assert.doesNotThrow(() => encodePath(['display']), 'the control segment is valid');
  assert.doesNotThrow(() => encodePath(['~x', 'a~o']), '~ alone is not reserved');
  assert.ok(isReplyToken(TOKEN));
  assert.ok(!isReplyToken('~o'), 'a token has bytes after its prefix');
  assert.ok(!isReplyToken('~o1/2'), 'and no reserved character');
  // Only a src's last segment may be a token.
  assert.throws(() => encodeFwd({ op: FWD_OP.READ, dst: ['x'], src: [TOKEN, 'client'] }), RangeError);
  assert.throws(() => encodeFwd({ op: FWD_OP.READ, dst: [TOKEN], src: [] }), RangeError);
});

/* ----------------------------------------------- RFC-0024 §4 PATH_REF (0x14) --- */

/** @brief Read a NEGATIVE vector's `reject.bin` bytes (HARNESS.md §negative cases). */
function rejectVector(rel) {
  return new Uint8Array(readFileSync(join(VECTORS, ...rel.split('/'), 'reject.bin')));
}

/** @brief Build a PATH_REF body from `[index, generation]` pairs — 8 LE bytes each. */
function pathRefBody(elements) {
  const body = new Uint8Array(elements.length * PATH_REF_ELEMENT_BYTES);
  const dv = new DataView(body.buffer);
  elements.forEach(([index, generation], i) => {
    dv.setUint32(i * PATH_REF_ELEMENT_BYTES, index, true);
    dv.setUint32(i * PATH_REF_ELEMENT_BYTES + 4, generation, true);
  });
  return body;
}

/** @brief Encode a PATH_REF over `[index, generation]` pairs — opt = 0x00, PL and LL both clear. */
function encodePathRef(elements) {
  return encode({
    type: TYPE.PATH_REF,
    opt: { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false },
    payload: pathRefBody(elements),
    children: [],
    trailer: null,
  });
}

test('a PATH_REF encodes to the ref-1host / ref-2host / ref-3host vectors byte-for-byte', () => {
  // The hex literals ARE the pin: a codec change that no longer produces the published
  // bytes fails here even if the vector files were regenerated alongside it.
  assert.equal(hex(vector('path-ref/ref-1host')), '140008000700000003000000');
  assert.equal(hex(vector('path-ref/ref-2host')), '1400100007000000030000002a00000001000000');
  assert.equal(
    hex(vector('path-ref/ref-3host')),
    '140018000700000003000000130000000c0000002a00000001000000',
  );
  assert.ok(sameBytes(encodePathRef([[7, 3]]), vector('path-ref/ref-1host')), 'ref-1host');
  assert.ok(sameBytes(encodePathRef([[7, 3], [42, 1]]), vector('path-ref/ref-2host')), 'ref-2host');
  assert.ok(
    sameBytes(encodePathRef([[7, 3], [19, 12], [42, 1]]), vector('path-ref/ref-3host')),
    'ref-3host',
  );
});

test('a decoded PATH_REF is an opaque record array — no children, count = length / 8', () => {
  const tlv = decode(vector('path-ref/ref-3host'));
  assert.equal(tlv.type, TYPE.PATH_REF);
  // PL = 0 is a MUST (RFC-0024 §4.2): the body is fixed-stride records, not child TLVs.
  assert.equal(tlv.opt.pl, false);
  assert.equal(tlv.children.length, 0);
  // There is no count field on the wire — the count IS length / 8 (§4.3).
  assert.equal(tlv.payload.length / PATH_REF_ELEMENT_BYTES, 3);
  const dv = new DataView(tlv.payload.buffer, tlv.payload.byteOffset, tlv.payload.byteLength);
  assert.deepEqual(
    [0, 1, 2].map((i) => [dv.getUint32(i * 8, true), dv.getUint32(i * 8 + 4, true)]),
    [[7, 3], [19, 12], [42, 1]],
  );
});

test('the ref-255-elements vector is the normative maximum: 255 elements, 2044 bytes', () => {
  const bin = vector('path-ref/ref-255-elements');
  assert.equal(bin.length, 4 + MAX_PATH_REF_ELEMENTS * PATH_REF_ELEMENT_BYTES);
  // Head and tail rather than 4088 hex characters: an off-by-one in the bound moves these.
  assert.equal(hex(bin.subarray(0, 12)), '1400f8070000000000000000');
  assert.equal(hex(bin.subarray(bin.length - 8)), 'fe000000f2060000');
  const elements = Array.from({ length: 255 }, (_, i) => [i, (i * 7) % 65536]);
  assert.ok(sameBytes(encodePathRef(elements), bin));
});

test('the structurally-invalid PATH_REF vectors are FRAME_INVALID, never a partial parse', () => {
  // A length that is not a whole number of elements has no reading at all: the count is not
  // on the wire, so a body of 1.5 elements cannot be framed (§4.3).
  const ragged = rejectVector('path-ref/ref-len-not-multiple-of-8');
  assert.equal(hex(ragged), '14000c000700000003000000aabbccdd');
  assert.throws(() => decode(ragged), (e) => e.code === ERROR.FRAME_INVALID);

  // One element over the §4.3 bound.
  const over = rejectVector('path-ref/ref-256-elements');
  assert.equal(over.length, 4 + 256 * PATH_REF_ELEMENT_BYTES);
  assert.throws(() => decode(over), (e) => e.code === ERROR.FRAME_INVALID);

  // opt.PL = 1: ref-2host's body with one option bit set. A generic PL=1 walker would read
  // the first element's index bytes as a TLV header and mis-frame the whole body (§4.2).
  const plSet = rejectVector('path-ref/ref-pl-set');
  assert.equal(hex(plSet), '1440100007000000030000002a00000001000000');
  assert.throws(() => decode(plSet), (e) => e.code === ERROR.FRAME_INVALID);
  const cleared = Uint8Array.from(plSet);
  cleared[1] = 0x00;
  assert.ok(sameBytes(cleared, vector('path-ref/ref-2host')), 'one bit apart from ref-2host');

  // opt.LL = 1: ref-1host's element under the 6-byte header and the u32 length. The u32
  // width is unreachable below a 2040-byte cap, so §4.2 forbids the bit rather than
  // ignoring it — one route, one byte spelling. Its own case because the LL clause is
  // independent of the PL one: dropping either leaves the other three rules satisfied.
  const llSet = rejectVector('path-ref/ref-ll-set');
  assert.equal(hex(llSet), '1408080000000700000003000000');
  assert.throws(() => decode(llSet), (e) => e.code === ERROR.FRAME_INVALID);
});

test('an empty PATH_REF body is well-formed — the §4.3 bound is an upper one', () => {
  // H = 0: the envelope alone. 0 % 8 == 0 and 0 <= 2040, and there is no "at least one
  // element" clause; a route naming no vertex is the router's to refuse (§5), not the
  // codec's. This is the low end of the range ref-255/ref-256-elements bound above.
  const empty = vector('path-ref/ref-empty');
  assert.equal(hex(empty), '14000000');
  const tlv = decode(empty);
  assert.equal(tlv.type, TYPE.PATH_REF);
  assert.equal(tlv.payload.length, 0);
  assert.equal(tlv.children.length, 0);
  assert.ok(sameBytes(encodePathRef([]), empty), 'ref-empty');
});

/* -------------------------- encode/decode symmetry on PATH_REF (#1004) --- */

/** @brief The all-clear opt byte, with `over` applied — the raw bits a caller can set. */
function opt(over = {}) {
  return { pl: false, ts: false, cr: false, ll: false, cw: false, tf: false, ...over };
}

/**
 * @brief A raw PATH_REF node as a caller composes one. The core package exports no PATH_REF
 * builder, so the object literal IS the normal way to build one and `encode` is the only door.
 */
function rawPathRef(bits, payload, children = []) {
  return { type: TYPE.PATH_REF, opt: opt(bits), payload, children, trailer: null };
}

/** @brief A bare opaque node of `type` — a NAME child, or a FWD's leading sibling. */
function bare(type, payload) {
  return { type, opt: opt(), payload, children: [], trailer: null };
}

/** @brief A structured FWD wrapping `children`. */
function fwdWrapping(children) {
  return { type: TYPE.FWD, opt: opt({ pl: true }), payload: new Uint8Array(0), children, trailer: null };
}

test('each ill-formed PATH_REF encodes to NOTHING, and its pre-fix bytes are FRAME_INVALID', () => {
  // The property being closed (#1004), in both halves. Before the fix `encode` serialized
  // every one of these verbatim; the second assertion in each pair is what those bytes were
  // worth — this core's own decode refuses them, and so does every conformant node. Three of
  // the four pre-fix encodings ARE the published negative vectors, byte-for-byte.
  const one = pathRefBody([[7, 3]]);

  // opt.LL = 1. Pre-fix output: `1408080000000700000003000000` — ref-ll-set exactly.
  assert.equal(encode(rawPathRef({ ll: true }, one)).length, 0);
  assert.equal(hex(rejectVector('path-ref/ref-ll-set')), '1408080000000700000003000000');

  // A length that is not a whole number of elements. Pre-fix output:
  // `14000c000700000003000000aabbccdd` — ref-len-not-multiple-of-8 exactly.
  const ragged = Uint8Array.from([...one, 0xaa, 0xbb, 0xcc, 0xdd]);
  assert.equal(encode(rawPathRef({}, ragged)).length, 0);
  assert.equal(
    hex(rejectVector('path-ref/ref-len-not-multiple-of-8')),
    '14000c000700000003000000aabbccdd',
  );

  // One element over the §4.3 bound. Pre-fix output: the 2052-byte ref-256-elements, whose
  // elements are (index = i, generation = 0) — rebuilt so the pin is the published bytes.
  const over = pathRefBody(Array.from({ length: MAX_PATH_REF_ELEMENTS + 1 }, (_, i) => [i, 0]));
  assert.equal(over.length, (MAX_PATH_REF_ELEMENTS + 1) * PATH_REF_ELEMENT_BYTES);
  assert.equal(encode(rawPathRef({}, over)).length, 0);
  assert.ok(
    sameBytes(rejectVector('path-ref/ref-256-elements').subarray(4), over),
    'the pre-fix encoding IS this vector body',
  );

  // opt.PL = 1 — a caller who mistook PATH_REF for a structured type. No published vector
  // (a PL body is child TLVs, not an element array), so its pre-fix encoding is written out.
  assert.equal(encode(rawPathRef({ pl: true }, new Uint8Array(0), [bare(TYPE.NAME, one)])).length, 0);
  const preFixPl = Uint8Array.from(
    '14400c00020008000700000003000000'.match(/../g).map((b) => parseInt(b, 16)),
  );
  assert.throws(() => decode(preFixPl), (e) => e.code === ERROR.FRAME_INVALID);
});

test('a refused PATH_REF refuses its ancestors — never a shorter frame that decodes', () => {
  // The counterfactual is the point: dropping the bad child would emit `0f4005000200010061`,
  // a 9-byte FWD that decodes cleanly one component short. Silent truncation is worse than
  // emitting nothing, so the parent refuses too.
  const ragged = Uint8Array.from([...pathRefBody([[7, 3]]), 0xaa, 0xbb, 0xcc, 0xdd]);
  const sibling = bare(TYPE.NAME, Uint8Array.from([0x61]));
  const children = [sibling, rawPathRef({}, ragged)];

  // The sibling alone still encodes — the parent is refused for the PATH_REF, not for being
  // structured, so this is not a vacuous "everything is empty now" pass.
  assert.equal(hex(encode(fwdWrapping([sibling]))), '0f4005000200010061');
  assert.equal(encode(fwdWrapping(children)).length, 0);
  assert.equal(encode(fwdWrapping([fwdWrapping(children)])).length, 0, 'two levels up too');
});

test('the guard does not over-refuse: every well-formed PATH_REF encodes as it always did', () => {
  for (const name of ['ref-empty', 'ref-1host', 'ref-2host', 'ref-3host', 'ref-255-elements']) {
    const bin = vector(`path-ref/${name}`);
    assert.ok(sameBytes(encode(rawPathRef({}, bin.subarray(4))), bin), name);
  }
});

/* RFC-0024 §5-§7 (the mint exchange, the 0x14-dst forwarder hop and the 0x14-dst §6.3 pair)
 * retired with the flagless chain (#2245): their vectors are gone, and a learned chain now rides
 * every success reply's `src` (RFC-0029 §6.2). */

/* -------------------------------- #877 — the creation SPEC's field value TYPE --- */

/**
 * @brief `conn/create-via-spec` — `encodeConnSpec` reproduces the shared vector exactly.
 *
 * This replaces the pin against `spec/conn-client-ws`, the SUPERSEDED global `:children[]`
 * creation spelling that RFC-0014 S7 retired together with its door and its vector. The
 * surviving door is the module's creator endpoint, `write /net/<module>/conn <- SPEC{…}`,
 * and these are its bytes: `{ name, config }` and nothing else — no `type` (the module
 * segment already selects the transport) and no `role` (RFC-0014 §1/§3 make it POSITIONAL,
 * fixed by which module owns the endpoint).
 *
 * The load-bearing detail survives the move unchanged: the value TYPE of each field. `name`
 * and the string setting `addr` are NAME (0x02) nodes; only the integer setting `port` is
 * VALUE (0x01). The terminus matches each (NAME key, value) pair on the value's type, so the
 * two are not interchangeable — and since a VALUE-typed SPEC round-trips itself perfectly,
 * the codec harness cannot tell the difference. This byte pin can.
 *
 * The vector also fixes the emitted pair ORDER (`addr` then `port`), which the C++
 * `conn_spec_t` gets from its append-in-call-order builder and this encoder now matches.
 */
test('encodeConnSpec matches the conn/create-via-spec vector byte-for-byte', () => {
  const expected = vector('conn/create-via-spec');
  const built = encodeConnSpec({
    name: 'up',
    addr: '127.0.0.1',
    port: 8080,
  });
  assert.ok(sameBytes(built, expected), `built ${hex(built)} != ${hex(expected)}`);
});

/**
 * @brief `spec/create-child` — the minimal creation SPEC, and the type assertion on both
 * of its field values.
 *
 * The client has no builder for a bare (config-less) creation SPEC, so this decodes the
 * vector and asserts the shape every emitter must produce: two NAME-keyed pairs whose
 * VALUES are themselves NAME nodes.
 */
test('spec/create-child carries NAME-typed field values, not VALUE-typed ones', () => {
  const dec = decode(vector('spec/create-child'));
  assert.equal(dec.type, TYPE.SPEC);
  assert.equal(dec.opt.pl, true);
  assert.equal(dec.children.length, 4, 'two (key, value) pairs');
  const text = (t) => Buffer.from(t.payload).toString('utf8');
  for (const child of dec.children) {
    assert.equal(child.type, TYPE.NAME, 'every SPEC child here is a NAME — keys and values alike');
  }
  assert.equal(text(dec.children[0]), 'type');
  assert.equal(text(dec.children[1]), 'stored_value');
  assert.equal(text(dec.children[2]), 'name');
  assert.equal(text(dec.children[3]), 'temp');
});

/**
 * @brief `path/path-reserved-brackets` (#996) — the reserved-character set is
 * `/ : . [ ] * ?`, pinned cross-tier: the vector's bytes are CODEC-legal (a NAME
 * payload is free bytes on the wire, so the codec must carry `frame[7]` bit-for-bit)
 * while THIS tier's segment validator must refuse that segment and accept the
 * `camera` control. C++ pins the same verdict in `cpp/core/tests/path_test.cpp`; Rust in
 * `rust/tests/conformance_vectors.rs`. Relaxing `RESERVED_SEGMENT_CHARS`
 * below seven characters turns this red.
 */
test('path/path-reserved-brackets: codec carries the bytes, the validator refuses the segment', () => {
  const bytes = vector('path/path-reserved-brackets');
  const dec = decode(bytes);
  assert.equal(dec.type, TYPE.PATH);
  // RFC-0018: the segments are packed records in the body, not NAME children.
  assert.equal(dec.children.length, 0);
  const segs = pathSegments(dec);
  assert.deepEqual(segs, ['camera', 'frame[7]']);
  assert.ok(sameBytes(encode(dec), bytes), 'round-trip is byte-exact');

  // The validator's verdict over the vector's own segment bytes. The codec carries them —
  // a packed record's payload is free bytes, exactly as a NAME payload was.
  assert.doesNotThrow(() => encodePath([segs[0]]), 'control: `camera` builds');
  assert.throws(() => encodePath(['camera', segs[1]]), RangeError,
    '`frame[7]` is refused (reference/03 MUST, normative via spec v1 §3)');

  // The full seven-character set, exactly.
  for (const c of '/:.[]*?') {
    assert.throws(() => encodePath([`a${c}b`]), RangeError, `"a${c}b" must be refused`);
  }
});

test('#2885: a short TLV declaring MAX_TLV_BYTES is truncated; one byte more is invalid, short or whole', () => {
  const frame = (len) => {
    const b = new Uint8Array(6);
    b[0] = 0x01;
    b[1] = 0x08;
    new DataView(b.buffer).setUint32(2, len, true);
    return b;
  };
  assert.throws(() => decode(frame(MAX_TLV_BYTES)), (e) => e.code === ERROR.FRAME_TRUNCATED);
  assert.throws(() => decode(frame(MAX_TLV_BYTES + 1)), (e) => e.code === ERROR.FRAME_INVALID);
  // The bound applies on every header: a whole TLV one byte over is invalid too.
  const whole = new Uint8Array(6 + MAX_TLV_BYTES + 1);
  whole.set(frame(MAX_TLV_BYTES + 1));
  assert.throws(() => decode(whole), (e) => e.code === ERROR.FRAME_INVALID);
});
