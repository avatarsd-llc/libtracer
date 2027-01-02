// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief NoiseWsClient: the initiator (DIAL) side of the Noise link binding over a WebSocket
 * (reference/23 §13), for a browser tab or a Node application (#2297).
 *
 * The client family (reference/23 §13.11) makes a first contact, a claim, with XXpsk3 under a
 * PSK the application supplies, and its later sessions and rekeys with IK. The device family
 * uses XXpsk3 and IKpsk2 under the fleet PSK. Either way the client:
 *
 * - offers the `tracer-noise-v2` subprotocol, and closes a connection on which it was not
 *   selected or on which any extension was negotiated (§13.2, §13.3);
 * - waits for the responder's challenge and binds every handshake on the connection to it (§13.8);
 * - sends each handshake message once, never retransmitting (§13.5);
 * - asks the application's verifier once per handshake, where the responder's key is proven (§4);
 * - confirms at once, sends on the unacknowledged session, and reports `up` on the
 *   acknowledgement (§4, RFC-0038 Amendment 1);
 * - rekeys with the family's IK pattern on the same static keys (§6, §13.7);
 * - reads no clock and arms no timer: every deadline runs on the `now` the application passes
 *   to {@link NoiseWsClient.poll} (§7).
 *
 * It implements the client package's `ClientTransport` seam, so a `LibtracerClient` runs over it
 * unchanged. The binding sits below the TLV layer: each frame travels as one transport message.
 *
 * Secrets stay inside: no key, PSK, plaintext or MAC appears in an error, a counter or an event.
 */

import { decode } from '@avatarsd-llc/libtracer';
import { equalBytes } from '@noble/ciphers/utils.js';
import { concat, HandshakeError, HandshakeState, KEY_LEN, PROLOGUE, u64le, x25519Public } from './handshake.js';
import type { KeyPair, NoisePattern } from './handshake.js';
import {
  CHALLENGE_BYTES,
  CREDENTIAL_WIRE_MAX,
  DATAGRAM,
  firstMessageMac,
  HANDSHAKE_LAYOUT,
  MAX_FRAME_LIMIT,
  macKey,
  NOISE_WS_SUBPROTOCOL,
  REKEY_NONCE,
  TRAILER_BYTES,
  TRANSPORT_MIN,
  TRANSPORT_OVERHEAD,
  TransportSession,
} from './session.js';

/** @brief The largest u64, the last counter value a first message can carry. */
const U64_MAX = (1n << 64n) - 1n;

/** @brief The two families of the binding (reference/23 §Terms). */
export type NoiseFamily = 'client' | 'device';

/**
 * @brief The application's verifier policy (reference/23 §4): maps the responder's proven
 * static key (X25519 form) and its credential to a subject, or refuses.
 *
 * Called once per handshake that is not a rekey. Both arguments are copies the callee may keep.
 * Return the subject to accept; return `null`, `undefined` or `false` to refuse.
 */
export type NoiseVerifier<S> = (remoteStatic: Uint8Array, credential: Uint8Array) => S | null | undefined | false;

/** @brief The WHATWG WebSocket surface the client relies on. */
export interface NoiseWebSocketLike {
  binaryType: string;
  /** @brief The subprotocol the server selected (`''` when none). */
  readonly protocol: string;
  /** @brief The negotiated extensions (`''` when none). */
  readonly extensions?: string;
  /** @brief Bytes queued by `send` and not yet on the wire. */
  readonly bufferedAmount?: number;
  send(data: Uint8Array): void;
  close(code?: number, reason?: string): void;
  onopen: ((ev: unknown) => void) | null;
  onmessage: ((ev: { data: unknown }) => void) | null;
  onclose: ((ev: unknown) => void) | null;
  onerror: ((ev: unknown) => void) | null;
}

/** @brief Constructs a {@link NoiseWebSocketLike} for a URL, offering the given subprotocol. */
export type NoiseWebSocketCtor = new (url: string, protocols: string | string[]) => NoiseWebSocketLike;

/**
 * @brief The host-provided deadlines of reference/23 §7, in the units of the `now` passed to
 * {@link NoiseWsClient.poll}. A deadline of 0, or one left out, is never due.
 */
export interface NoiseDeadlines {
  /** @brief The span of one handshake attempt, from its start, the wait for the challenge included. */
  attempt?: number;
  /** @brief The age of the current session at which a rekey starts. */
  rekeyAfter?: number;
  /** @brief The age of the current session at which it is discarded and the connection closed. */
  rejectAfter?: number;
}

/** @brief Options for {@link NoiseWsClient}. */
export interface NoiseWsClientOptions<S = unknown> {
  /** @brief This side's 32-byte X25519 static private key (a generated or stored browser key). */
  staticPrivateKey: Uint8Array;
  /** @brief The verifier policy. Required: no frame is delivered under an unverified identity. */
  verify: NoiseVerifier<S>;
  /** @brief `'client'` (the default: XXpsk3 claim, then IK) or `'device'` (XXpsk3 and IKpsk2). */
  family?: NoiseFamily;
  /**
   * @brief The 32-byte PSK: the claim PSK of a client's first contact, or the fleet PSK of the
   * device family. Required for every pattern but the client family's IK.
   */
  psk?: Uint8Array;
  /**
   * @brief The responder's X25519 static public key. With it, a handshake that is not a rekey
   * uses the family's IK pattern; without it, the first-contact pattern XXpsk3 (reference/23 §4).
   */
  remoteStatic?: Uint8Array;
  /** @brief The opaque credential to present beside the static key, at most 512 bytes. */
  credential?: Uint8Array;
  /** @brief The WebSocket implementation; defaults to the runtime's global `WebSocket`. */
  WebSocket?: NoiseWebSocketCtor;
  /** @brief The largest Tracer frame, at most 65519 (reference/23 §13.2). Default 65519. */
  maxFrame?: number;
  /** @brief The receive cap `C` on a peer's credential, at most 512 (reference/23 §3). Default 256. */
  credentialCap?: number;
  /** @brief The counter of a connection's first XXpsk3 or IKpsk2 first message, at least 1. Default 1. */
  firstCounter?: bigint;
  /** @brief The deadlines, in the units of `now`. */
  deadlines?: NoiseDeadlines;
  /**
   * @brief A frame is refused, and counted in `dropped_tx`, while the socket's `bufferedAmount`
   * is above this many bytes (reference/23 §13.9). Unset: no limit.
   */
  maxBufferedAmount?: number;
  /**
   * @brief The cryptographic random source for ephemeral keys; defaults to
   * `crypto.getRandomValues`. It must never repeat an output.
   */
  randomBytes?: (n: number) => Uint8Array;
}

/** @brief The link's counters (reference/23 §10, §11), all starting at 0. */
export interface NoiseWsStats {
  malformed_rx: number;
  dropped_tx: number;
  noise_stale: number;
  noise_oversize: number;
  noise_replayed: number;
  noise_decrypt_failed: number;
  noise_handshake_failed: number;
  noise_identity_refused: number;
}

/** @brief The link's state, as the DIAL rows of reference/23 §13.4 report it. */
export type NoiseWsState = 'dormant' | 'dialing' | 'up';

/** @brief One handshake attempt: its state, and the session it made until that session is promoted. */
interface Attempt<S> {
  readonly rekey: boolean;
  readonly pattern: NoisePattern;
  /** @brief The `now` the attempt started at; taken from the first `poll` when none was known. */
  startedAt: number | undefined;
  hs: HandshakeState | null;
  /** @brief The session the handshake made, unacknowledged until the responder's first message on it. */
  session: TransportSession | null;
  remoteStatic: Uint8Array | null;
  subject: S | undefined;
}

/** @brief The default random source: the runtime's WebCrypto `getRandomValues`. */
function webCryptoRandom(n: number): Uint8Array {
  const c = (globalThis as { crypto?: { getRandomValues(a: Uint8Array): Uint8Array } }).crypto;
  if (!c) throw new Error('no crypto.getRandomValues: pass options.randomBytes');
  return c.getRandomValues(new Uint8Array(n));
}

/** @brief Copy an inbound binary message payload; `null` for a text message. */
function binary(data: unknown): Uint8Array | null {
  if (data instanceof ArrayBuffer) return new Uint8Array(data.slice(0));
  if (ArrayBuffer.isView(data)) {
    return new Uint8Array(data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength));
  }
  return null;
}

/** @brief Check a key or PSK argument's length without echoing its bytes. */
function key32(v: Uint8Array | undefined, what: string): Uint8Array | undefined {
  if (v === undefined) return undefined;
  if (!(v instanceof Uint8Array) || v.length !== KEY_LEN) throw new TypeError(`${what} must be 32 bytes`);
  return v.slice();
}

/**
 * @brief The initiator of one Noise link over one WebSocket connection at a time.
 *
 * Lifecycle: construct, `await connect()` (it resolves when the session is acknowledged,
 * `up`), then `send()` frames and receive them through {@link onFrame}. Pass the application's
 * clock to {@link poll} for the deadlines. A close, from either side, discards every session;
 * `connect()` again makes a new connection, a new challenge and a fresh handshake.
 */
export class NoiseWsClient<S = unknown> {
  private readonly url: string;
  private readonly ctor: NoiseWebSocketCtor;
  private readonly family: NoiseFamily;
  private readonly staticKey: KeyPair;
  private readonly psk: Uint8Array | undefined;
  private readonly kMac: Uint8Array | undefined;
  private readonly credential: Uint8Array;
  private readonly verify: NoiseVerifier<S>;
  private readonly maxFrame: number;
  private readonly credentialCap: number;
  private readonly firstCounter: bigint;
  private readonly deadlines: Required<NoiseDeadlines>;
  private readonly maxBufferedAmount: number;
  private readonly randomBytes: (n: number) => Uint8Array;
  private remoteStaticKey: Uint8Array | undefined;
  private readonly counters: NoiseWsStats = {
    malformed_rx: 0,
    dropped_tx: 0,
    noise_stale: 0,
    noise_oversize: 0,
    noise_replayed: 0,
    noise_decrypt_failed: 0,
    noise_handshake_failed: 0,
    noise_identity_refused: 0,
  };

  private ws: NoiseWebSocketLike | null = null;
  private open = false;
  private challenge: Uint8Array | null = null;
  private lastCounter = 0n;
  private attempt: Attempt<S> | null = null;
  private current: TransportSession | null = null;
  private currentSince: number | undefined;
  private subjectValue: S | undefined;
  private heldRefused = false;
  private now: number | undefined;
  private handshakeHashValue: Uint8Array | null = null;
  /** @brief The handshake hash of the unacknowledged session, until it is promoted. */
  private handshakePending: Uint8Array | null = null;
  private settle: { resolve: () => void; reject: (e: Error) => void } | null = null;
  private receiver: ((frame: Uint8Array) => void) | null = null;
  private closeHandler: ((cause?: Error) => void) | null = null;

  /**
   * @brief Check the options and remember the endpoint. Nothing is sent until {@link connect}.
   * @param url     The `ws://` or `wss://` endpoint that serves the binding.
   * @param options See {@link NoiseWsClientOptions}.
   */
  constructor(url: string, options: NoiseWsClientOptions<S>) {
    const ctor = options.WebSocket ?? (globalThis as { WebSocket?: NoiseWebSocketCtor }).WebSocket;
    if (!ctor) throw new Error('no WebSocket implementation: pass options.WebSocket');
    if (typeof options.verify !== 'function') throw new TypeError('a Noise link needs a verifier');
    this.url = url;
    this.ctor = ctor;
    this.family = options.family ?? 'client';
    const priv = key32(options.staticPrivateKey, 'staticPrivateKey')!;
    this.staticKey = { privateKey: priv, publicKey: x25519Public(priv) };
    this.psk = key32(options.psk, 'psk');
    this.kMac = this.psk ? macKey(this.psk) : undefined;
    this.remoteStaticKey = key32(options.remoteStatic, 'remoteStatic');
    this.credential = (options.credential ?? new Uint8Array(0)).slice();
    if (this.credential.length > CREDENTIAL_WIRE_MAX) throw new RangeError('credential above 512 bytes');
    this.verify = options.verify;
    this.maxFrame = options.maxFrame ?? MAX_FRAME_LIMIT;
    if (!Number.isInteger(this.maxFrame) || this.maxFrame < 1 || this.maxFrame > MAX_FRAME_LIMIT) {
      throw new RangeError('maxFrame must be 1..65519 on this carrier');
    }
    this.credentialCap = options.credentialCap ?? 256;
    if (!Number.isInteger(this.credentialCap) || this.credentialCap < 0 || this.credentialCap > CREDENTIAL_WIRE_MAX) {
      throw new RangeError('credentialCap must be 0..512');
    }
    // The largest handshake datagram this side accepts is an XXpsk3 second message with a
    // credential at the cap; a bound below it cannot carry the handshake (reference/23 §3).
    if (this.maxFrame + TRANSPORT_OVERHEAD < HANDSHAKE_LAYOUT.XXpsk3[1].fixed + this.credentialCap) {
      throw new RangeError('maxFrame too small to carry the handshake at this credentialCap');
    }
    this.firstCounter = options.firstCounter ?? 1n;
    if (this.firstCounter < 1n || this.firstCounter > U64_MAX) throw new RangeError('firstCounter must be 1..2^64-1');
    this.deadlines = {
      attempt: options.deadlines?.attempt ?? 0,
      rekeyAfter: options.deadlines?.rekeyAfter ?? 0,
      rejectAfter: options.deadlines?.rejectAfter ?? 0,
    };
    this.maxBufferedAmount = options.maxBufferedAmount ?? Infinity;
    this.randomBytes = options.randomBytes ?? webCryptoRandom;
    if (!this.psk && (this.family === 'device' || !this.remoteStaticKey)) {
      throw new TypeError('this family and pattern need a 32-byte psk');
    }
  }

  /** @brief This side's static public key, the key a responder's verifier sees. */
  get staticPublicKey(): Uint8Array {
    return this.staticKey.publicKey.slice();
  }

  /**
   * @brief The responder's static key: the one supplied, or the one a first contact proved and
   * the verifier accepted. Keep it to make later sessions with IK.
   */
  get remoteStatic(): Uint8Array | undefined {
    return this.remoteStaticKey?.slice();
  }

  /** @brief The verifier's subject for the current session, once `up`. */
  get subject(): S | undefined {
    return this.current ? this.subjectValue : undefined;
  }

  /** @brief The handshake hash of the current session (Noise §11.2), for channel binding. */
  get handshakeHash(): Uint8Array | null {
    return this.current && this.handshakeHashValue ? this.handshakeHashValue.slice() : null;
  }

  /** @brief `dormant`, `dialing` (upgrade and handshake), or `up` (acknowledged). */
  get state(): NoiseWsState {
    if (this.current) return 'up';
    return this.ws ? 'dialing' : 'dormant';
  }

  /** @brief True while a sending session exists: a `send` is admitted (reference/23 §4). */
  get sending(): boolean {
    return this.sendingSession() !== null;
  }

  /** @brief True once a verifier refusal held the link; {@link release} clears it (reference/23 §4). */
  get held(): boolean {
    return this.heldRefused;
  }

  /** @brief A snapshot of the counters. */
  get stats(): NoiseWsStats {
    return { ...this.counters };
  }

  /** @brief Register (or clear) the receiver of inbound frames, one complete Tracer frame each. */
  onFrame(receiver: ((frame: Uint8Array) => void) | null): void {
    this.receiver = receiver;
  }

  /** @brief Register (or clear) the notifier called once when an opened connection ends. */
  onClose(handler: ((cause?: Error) => void) | null): void {
    this.closeHandler = handler;
  }

  /**
   * @brief Release a link held refused. It starts no attempt; the next {@link connect} does
   * (reference/23 §4). A different `remoteStatic` may be supplied, or `null` to make a first contact.
   */
  release(remoteStatic?: Uint8Array | null): void {
    this.heldRefused = false;
    if (remoteStatic === null) {
      if (!this.psk) throw new TypeError('a first contact needs a psk');
      this.remoteStaticKey = undefined;
    } else if (remoteStatic !== undefined) {
      this.remoteStaticKey = key32(remoteStatic, 'remoteStatic');
    }
  }

  /**
   * @brief Open a connection and run a handshake on it.
   * @returns A promise that resolves when the session is acknowledged (`up`), and rejects when
   *          the attempt ends without one: the connection closed, the subprotocol was not agreed,
   *          an extension was negotiated, the verifier refused, or the attempt deadline passed.
   *          Nothing waits on a timer; without {@link poll} an unanswered attempt ends only
   *          when the connection closes (reference/23 §13.5).
   */
  connect(): Promise<void> {
    if (this.ws) return Promise.reject(new Error('the link already has a connection'));
    if (this.heldRefused) return Promise.reject(new Error('the link is held refused'));
    return new Promise<void>((resolve, reject) => {
      this.settle = { resolve, reject };
      this.challenge = null;
      this.lastCounter = this.firstCounter - 1n;
      this.attempt = this.newAttempt(false);
      const ws = new this.ctor(this.url, NOISE_WS_SUBPROTOCOL);
      ws.binaryType = 'arraybuffer';
      this.ws = ws;
      ws.onopen = () => this.onOpen(ws);
      ws.onmessage = (ev) => {
        if (this.ws === ws && this.open) this.receive(ev.data);
      };
      ws.onerror = () => {
        if (this.ws === ws) this.teardown(new Error('WebSocket error'));
      };
      ws.onclose = () => {
        if (this.ws === ws) this.teardown(new Error('the connection closed'));
      };
    });
  }

  /**
   * @brief Send one complete Tracer frame as one transport message on the sending session.
   * @throws Error with no sending session (reference/23 §1: a send on a down link fails at once),
   *         RangeError above `maxFrame` (counted in `noise_oversize`), or when the socket's
   *         buffer is over its limit (counted in `dropped_tx`).
   */
  send(frame: Uint8Array): void {
    const session = this.sendingSession();
    if (!session || !this.ws) throw new Error('the Noise link has no sending session');
    if (frame.length > this.maxFrame) {
      this.counters.noise_oversize++;
      throw new RangeError('frame above maxFrame');
    }
    if ((this.ws.bufferedAmount ?? 0) > this.maxBufferedAmount) {
      this.counters.dropped_tx++;
      throw new Error('the WebSocket send buffer is full');
    }
    this.sealAndSend(session, frame);
    if (!this.attempt && this.current && this.current.sendNonce >= REKEY_NONCE) this.rekey();
  }

  /**
   * @brief Start a rekey now (reference/23 §6): a new IK-pattern handshake on the same static
   * keys and the same connection. Does nothing unless the link is `up` with no handshake in flight.
   */
  rekey(): void {
    if (!this.current || this.attempt || !this.challenge || !this.ws) return;
    this.attempt = this.newAttempt(true);
    this.sendFirstMessage();
  }

  /**
   * @brief Pass the application's monotonic `now` (reference/23 §7) and run every deadline it passed.
   * @returns The next deadline in the same units, or `undefined` when none is armed.
   */
  poll(now: number): number | undefined {
    this.now = now;
    const a = this.attempt;
    if (a && a.startedAt === undefined) a.startedAt = now;
    if (this.current && this.currentSince === undefined) this.currentSince = now;
    const { attempt, rekeyAfter, rejectAfter } = this.deadlines;
    if (a && attempt > 0 && now >= a.startedAt! + attempt) this.abandon(a);
    if (this.current && rejectAfter > 0 && now >= this.currentSince! + rejectAfter) {
      this.teardown(new Error('the session reached reject_after'));
    }
    if (this.current && !this.attempt && rekeyAfter > 0 && now >= this.currentSince! + rekeyAfter) this.rekey();
    return this.nextDeadline();
  }

  /** @brief Close the connection; every session and handshake on it is discarded (reference/23 §13.6). */
  close(): void {
    this.teardown(new Error('closed by the application'));
  }

  /** @brief The earliest armed deadline. */
  private nextDeadline(): number | undefined {
    const due: number[] = [];
    const { attempt, rekeyAfter, rejectAfter } = this.deadlines;
    if (this.attempt?.startedAt !== undefined && attempt > 0) due.push(this.attempt.startedAt + attempt);
    if (this.current && this.currentSince !== undefined) {
      if (rejectAfter > 0) due.push(this.currentSince + rejectAfter);
      if (rekeyAfter > 0 && !this.attempt) due.push(this.currentSince + rekeyAfter);
    }
    return due.length ? Math.min(...due) : undefined;
  }

  /** @brief The session a send goes on: the unacknowledged one once its confirmation is out, else the current one. */
  private sendingSession(): TransportSession | null {
    return this.attempt?.session ?? this.current;
  }

  private newAttempt(rekey: boolean): Attempt<S> {
    const ik: NoisePattern = this.family === 'device' ? 'IKpsk2' : 'IK';
    const pattern = rekey || this.remoteStaticKey ? ik : 'XXpsk3';
    return { rekey, pattern, startedAt: this.now, hs: null, session: null, remoteStatic: null, subject: undefined };
  }

  private onOpen(ws: NoiseWebSocketLike): void {
    if (this.ws !== ws) return;
    if (ws.protocol !== NOISE_WS_SUBPROTOCOL) {
      this.teardown(new Error(`the server did not select ${NOISE_WS_SUBPROTOCOL}`));
      return;
    }
    if (ws.extensions) {
      this.teardown(new Error('the server negotiated a WebSocket extension'));
      return;
    }
    this.open = true;
  }

  /** @brief Handle one inbound message in the order of reference/23 §3, §5 and §13.2. */
  private receive(data: unknown): void {
    const d = binary(data);
    if (!d || d.length === 0 || d.length > this.maxFrame + TRANSPORT_OVERHEAD) {
      this.counters.malformed_rx++;
      return;
    }
    const type = d[0];
    if (type === DATAGRAM.TRANSPORT_0 || type === DATAGRAM.TRANSPORT_1) {
      this.receiveTransport(d);
      return;
    }
    if (type === DATAGRAM.CHALLENGE) {
      this.receiveChallenge(d);
      return;
    }
    const layout = this.layoutOf(type);
    if (!layout) {
      this.counters.malformed_rx++;
      return;
    }
    if (d.length < layout.fixed || d.length > layout.fixed + this.credentialCap) {
      this.counters.malformed_rx++;
      return;
    }
    const a = this.attempt;
    if (!layout.second || !a || !a.hs || a.session || HANDSHAKE_LAYOUT[a.pattern][1].type !== type) {
      this.counters.noise_stale++;
      return;
    }
    this.receiveSecond(a, d);
  }

  /** @brief A handshake type this family accepts, its fixed size, and whether it is a second message. */
  private layoutOf(type: number): { fixed: number; second: boolean } | null {
    const patterns: NoisePattern[] = this.family === 'device' ? ['XXpsk3', 'IKpsk2'] : ['XXpsk3', 'IK'];
    for (const p of patterns) {
      const i = HANDSHAKE_LAYOUT[p].findIndex((m) => m.type === type);
      if (i >= 0) {
        // A first message's trailer and a third message are not bounded by C here: only the
        // second message is ever accepted by an initiator, the rest are stale.
        return { fixed: HANDSHAKE_LAYOUT[p][i].fixed, second: i === 1 };
      }
    }
    return null;
  }

  private receiveChallenge(d: Uint8Array): void {
    if (d.length !== CHALLENGE_BYTES) {
      this.counters.malformed_rx++;
      return;
    }
    if (this.challenge) {
      this.counters.noise_stale++;
      return;
    }
    this.challenge = d;
    if (this.attempt && !this.attempt.hs) this.sendFirstMessage();
  }

  /** @brief Write and send the attempt's first message, bound to the connection's challenge (reference/23 §13.8). */
  private sendFirstMessage(): void {
    const a = this.attempt!;
    const challenge = this.challenge!;
    const rekey = a.rekey;
    const remoteStatic = rekey ? this.remoteStaticKey : a.pattern === 'XXpsk3' ? undefined : this.remoteStaticKey;
    a.hs = new HandshakeState({
      pattern: a.pattern,
      initiator: true,
      prologue: concat(PROLOGUE, challenge),
      staticKey: this.staticKey,
      remoteStatic,
      psk: a.pattern === 'IK' ? undefined : this.psk,
      ephemeral: () => this.drawEphemeral(),
    });
    // An IK-pattern first payload: `fresh` (no session as the attempt began), then the credential;
    // a rekey has `fresh` clear and no credential (reference/23 §2, §6). XXpsk3's is empty.
    const payload =
      a.pattern === 'XXpsk3' ? new Uint8Array(0) : rekey ? Uint8Array.of(0) : concat(Uint8Array.of(1), this.credential);
    const type = HANDSHAKE_LAYOUT[a.pattern][0].type;
    const datagram = concat(Uint8Array.of(type), a.hs.writeMessage(payload));
    if (a.pattern === 'IK') {
      this.ws!.send(datagram);
      return;
    }
    if (this.lastCounter >= U64_MAX) {
      this.teardown(new Error('the connection has used every counter value'));
      return;
    }
    const counter = u64le(++this.lastCounter);
    this.ws!.send(concat(datagram, counter, firstMessageMac(this.kMac!, challenge, datagram, counter)));
  }

  private drawEphemeral(): Uint8Array {
    const e = this.randomBytes(KEY_LEN);
    if (!(e instanceof Uint8Array) || e.length !== KEY_LEN) throw new Error('randomBytes returned the wrong length');
    return e;
  }

  /** @brief A second message: reference/23 §4 initiator steps 3 and 8, and §6 for a rekey. */
  private receiveSecond(a: Attempt<S>, d: Uint8Array): void {
    const hs = a.hs!.clone();
    let payload: Uint8Array;
    try {
      payload = hs.readMessage(d.subarray(1));
    } catch (e) {
      if (!(e instanceof HandshakeError)) throw e;
      this.counters.noise_handshake_failed++; // a failed tag or a low-order key: the attempt goes on
      return;
    }
    if (payload.length < 1 || (payload[0] & 0xfc) !== 0) {
      this.counters.noise_handshake_failed++;
      this.endAttempt(a, new Error('the responder sent an invalid flags byte'));
      return;
    }
    const phase = (payload[0] & 1) as 0 | 1;
    const credential = payload.slice(1);
    const remoteStatic = hs.remoteStatic!;
    if (a.rekey) {
      if (credential.length !== 0 || !this.remoteStaticKey || !equalBytes(remoteStatic, this.remoteStaticKey)) {
        this.counters.noise_handshake_failed++;
        this.endAttempt(a, new Error('the rekey did not present the same static key'));
        return;
      }
      a.subject = this.subjectValue;
    } else {
      let subject: S | null | undefined | false;
      try {
        subject = this.verify(remoteStatic.slice(), credential.slice());
      } catch {
        subject = null; // a verifier that throws refuses
      }
      if (subject === null || subject === undefined || subject === false) {
        this.counters.noise_identity_refused++;
        this.heldRefused = true;
        this.endAttempt(a, new Error('the verifier refused the responder'));
        return;
      }
      a.subject = subject;
    }
    a.remoteStatic = remoteStatic;
    if (a.pattern === 'XXpsk3') {
      let third: Uint8Array;
      try {
        third = hs.writeMessage(concat(Uint8Array.of(this.current ? 0 : 1), this.credential));
      } catch (e) {
        if (!(e instanceof HandshakeError)) throw e;
        this.counters.noise_handshake_failed++;
        this.endAttempt(a, new Error('the handshake failed'));
        return;
      }
      this.ws!.send(concat(Uint8Array.of(DATAGRAM.XXPSK3_3), third));
    }
    const [i2r, r2i] = hs.split();
    this.handshakePending = hs.handshakeHash;
    a.hs = hs;
    // The same phase as the current session: the responder lost it (its `fresh` bit says so).
    if (this.current && this.current.phase === phase) this.current = null;
    a.session = new TransportSession(phase, i2r, r2i);
    this.sealAndSend(a.session, new Uint8Array(0)); // the confirmation, at once (reference/23 §4)
  }

  /** @brief A transport datagram: reference/23 §5's order, then the acknowledgement and delivery. */
  private receiveTransport(d: Uint8Array): void {
    if (d.length < TRANSPORT_MIN) {
      this.counters.malformed_rx++;
      return;
    }
    const phase = d[0] & 1;
    const a = this.attempt;
    const pending = a?.session && a.session.phase === phase ? a.session : null;
    const session = pending ?? (this.current && this.current.phase === phase ? this.current : null);
    if (!session) {
      this.counters.noise_stale++;
      return;
    }
    const r = session.open(d);
    if (!r.ok) {
      this.counters[r.counter]++;
      return;
    }
    if (pending) this.promote(a!);
    if (r.plaintext.length === 0) return; // an acknowledgement or an answer: never delivered
    try {
      decode(r.plaintext);
    } catch {
      this.counters.malformed_rx++; // not exactly one Tracer frame (reference/23 §3)
      return;
    }
    this.receiver?.(r.plaintext);
  }

  /** @brief The acknowledgement: the unacknowledged session becomes current (reference/23 §4 step 7). */
  private promote(a: Attempt<S>): void {
    this.current = a.session;
    this.currentSince = this.now;
    this.remoteStaticKey = a.remoteStatic!;
    this.subjectValue = a.subject;
    this.handshakeHashValue = this.handshakePending;
    this.handshakePending = null;
    this.attempt = null;
    const s = this.settle;
    this.settle = null;
    s?.resolve();
  }

  /**
   * @brief End an attempt that did not complete. A first handshake's ends the connection
   * (reference/23 §13.5). A rekey's leaves the current session standing, unless its
   * confirmation is out, when the responder may have switched (reference/23 §6, §13.7).
   */
  private endAttempt(a: Attempt<S>, cause: Error): void {
    if (this.attempt !== a) return;
    if (!a.rekey || a.session) {
      this.teardown(cause);
      return;
    }
    this.attempt = null;
  }

  /** @brief The attempt deadline passed (reference/23 §7). */
  private abandon(a: Attempt<S>): void {
    this.endAttempt(a, new Error('the handshake attempt reached its deadline'));
  }

  private sealAndSend(session: TransportSession, plaintext: Uint8Array): void {
    if (session.spent) {
      this.teardown(new Error('the session reached its nonce limit'));
      throw new Error('the Noise link has no sending session');
    }
    this.ws!.send(session.seal(plaintext));
  }

  /** @brief The session boundary: discard every session and handshake, close, and report once (reference/23 §13.6). */
  private teardown(cause: Error): void {
    const ws = this.ws;
    if (!ws) return;
    const wasOpen = this.open;
    this.ws = null;
    this.open = false;
    this.challenge = null;
    this.attempt = null;
    this.current = null;
    this.currentSince = undefined;
    this.subjectValue = undefined;
    this.handshakeHashValue = null;
    this.handshakePending = null;
    ws.onopen = ws.onmessage = ws.onerror = ws.onclose = null;
    try {
      ws.close();
    } catch {
      /* already closing */
    }
    const s = this.settle;
    this.settle = null;
    s?.reject(cause);
    if (wasOpen) this.closeHandler?.(cause);
  }
}
