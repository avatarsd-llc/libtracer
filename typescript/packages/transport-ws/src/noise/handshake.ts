// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief The Noise handshake layer of the Noise link binding (reference/23 §2, Noise
 * revision 34 §5 and §9): the symmetric state, the handshake state, and the three patterns
 * the binding uses, XXpsk3, IK and IKpsk2, in either role.
 *
 * Every primitive comes from the audited `@noble` libraries: X25519 (RFC 7748) from
 * `@noble/curves`, ChaCha20-Poly1305 (RFC 8439) from `@noble/ciphers`, SHA-256 and HMAC from
 * `@noble/hashes`. Nothing here implements a primitive. This file implements only the Noise
 * state machine over them, and it is checked against the `noise/` conformance vectors, which
 * were derived twice, once by a third-party Noise library.
 */

import { chacha20poly1305 } from '@noble/ciphers/chacha.js';
import { x25519 } from '@noble/curves/ed25519.js';
import { hmac } from '@noble/hashes/hmac.js';
import { sha256 } from '@noble/hashes/sha2.js';

/** @brief A handshake pattern of the binding (reference/23 §2). */
export type NoisePattern = 'XXpsk3' | 'IK' | 'IKpsk2';

/** @brief The Noise protocol name of each pattern (reference/23 §2). */
export const PROTOCOL_NAME: Readonly<Record<NoisePattern, string>> = Object.freeze({
  XXpsk3: 'Noise_XXpsk3_25519_ChaChaPoly_SHA256',
  IK: 'Noise_IK_25519_ChaChaPoly_SHA256',
  IKpsk2: 'Noise_IKpsk2_25519_ChaChaPoly_SHA256',
});

/** @brief A Noise message token (Noise §7). */
type Token = 'e' | 's' | 'ee' | 'es' | 'se' | 'ss' | 'psk';

/** @brief Each pattern's message tokens, in order; the initiator writes the even messages. */
const MESSAGES: Readonly<Record<NoisePattern, readonly (readonly Token[])[]>> = Object.freeze({
  XXpsk3: [['e'], ['e', 'ee', 's', 'es'], ['s', 'se', 'psk']],
  IK: [['e', 'es', 's', 'ss'], ['e', 'ee', 'se']],
  IKpsk2: [['e', 'es', 's', 'ss'], ['e', 'ee', 'se', 'psk']],
});

/** @brief The prologue of every handshake of the binding: `Tracer over Noise v1` (reference/23 §2). */
export const PROLOGUE: Uint8Array = new TextEncoder().encode('Tracer over Noise v1');

/** @brief `DHLEN`, `HASHLEN` and the key length of the 25519/ChaChaPoly/SHA256 suite. */
export const KEY_LEN = 32;

/** @brief The Poly1305 tag length. */
export const TAG_LEN = 16;

/** @brief Why a handshake message was refused: a failed tag, or a low-order Diffie-Hellman input. */
export type HandshakeFailure = 'tag' | 'dh' | 'short';

/**
 * @brief A refused handshake message. Its message names the stage only, never a key or a
 * plaintext byte.
 */
export class HandshakeError extends Error {
  /** @brief The stage that refused the message. */
  readonly failure: HandshakeFailure;

  /**
   * @brief Name the refusal.
   * @param failure The stage that refused the message.
   */
  constructor(failure: HandshakeFailure) {
    super(`noise handshake message refused (${failure})`);
    this.name = 'HandshakeError';
    this.failure = failure;
  }
}

/** @brief Concatenate byte strings. */
export function concat(...parts: Uint8Array[]): Uint8Array {
  let n = 0;
  for (const p of parts) n += p.length;
  const out = new Uint8Array(n);
  let o = 0;
  for (const p of parts) {
    out.set(p, o);
    o += p.length;
  }
  return out;
}

/** @brief Encode a u64 little-endian (the binding's integers, reference/23 §Conventions). */
export function u64le(v: bigint): Uint8Array {
  const out = new Uint8Array(8);
  new DataView(out.buffer).setBigUint64(0, v, true);
  return out;
}

/** @brief Noise's ChaChaPoly nonce: 32 zero bits, then the 64-bit counter little-endian (reference/23 §2). */
export function aeadNonce(n: bigint): Uint8Array {
  const out = new Uint8Array(12);
  new DataView(out.buffer).setBigUint64(4, n, true);
  return out;
}

/** @brief `ENCRYPT(k, n, ad, plaintext)` of Noise §4.2. */
export function aeadSeal(k: Uint8Array, n: bigint, ad: Uint8Array, pt: Uint8Array): Uint8Array {
  return chacha20poly1305(k, aeadNonce(n), ad).encrypt(pt);
}

/**
 * @brief `DECRYPT(k, n, ad, ciphertext)` of Noise §4.2.
 * @returns The plaintext, or `null` when the tag does not verify.
 */
export function aeadOpen(k: Uint8Array, n: bigint, ad: Uint8Array, ct: Uint8Array): Uint8Array | null {
  try {
    return chacha20poly1305(k, aeadNonce(n), ad).decrypt(ct);
  } catch {
    return null;
  }
}

/** @brief `HMAC-SHA-256(key, data)`. */
export function hmacSha256(key: Uint8Array, data: Uint8Array): Uint8Array {
  return hmac(sha256, key, data);
}

/** @brief Overwrite secret bytes this code owns with zeros (reference/23 §9: wipe released key material). */
export function wipe(...bytes: (Uint8Array | null | undefined)[]): void {
  for (const b of bytes) b?.fill(0);
}

/**
 * @brief Noise's `HKDF(chaining_key, input_key_material, num_outputs)` of Noise §4.3. Its
 * temporaries are wiped; the outputs are the caller's.
 */
function hkdf(ck: Uint8Array, ikm: Uint8Array, outputs: 2 | 3): Uint8Array[] {
  const temp = hmacSha256(ck, ikm);
  const o1 = hmacSha256(temp, Uint8Array.of(1));
  const in2 = concat(o1, Uint8Array.of(2));
  const o2 = hmacSha256(temp, in2);
  wipe(in2);
  if (outputs === 2) {
    wipe(temp);
    return [o1, o2];
  }
  const in3 = concat(o2, Uint8Array.of(3));
  const o3 = hmacSha256(temp, in3);
  wipe(temp, in3);
  return [o1, o2, o3];
}

/** @brief The public key of an X25519 private key (RFC 7748 §5). */
export function x25519Public(privateKey: Uint8Array): Uint8Array {
  return x25519.getPublicKey(privateKey);
}

/** @brief A static or ephemeral X25519 key pair. */
export interface KeyPair {
  /** @brief The 32-byte private key. */
  readonly privateKey: Uint8Array;
  /** @brief The 32-byte public key. */
  readonly publicKey: Uint8Array;
}

/** @brief What a handshake state is built from. */
export interface HandshakeInit {
  /** @brief The pattern. */
  pattern: NoisePattern;
  /** @brief True for the initiator (the side that writes the first message). */
  initiator: boolean;
  /** @brief The prologue: {@link PROLOGUE}, followed on the WebSocket carrier by the challenge. */
  prologue: Uint8Array;
  /** @brief This side's static key pair. */
  staticKey: KeyPair;
  /** @brief The responder's static public key: required for an IK-pattern initiator. */
  remoteStatic?: Uint8Array;
  /** @brief The 32-byte PSK of a PSK pattern. */
  psk?: Uint8Array;
  /**
   * @brief Draws this handshake's ephemeral private key, once, when the `e` token is written. It
   * returns an array no one else holds: the state keeps it and wipes it.
   */
  ephemeral: () => Uint8Array;
}

/**
 * @brief One handshake of the binding, in one role (Noise §5.3).
 *
 * {@link writeMessage} and {@link readMessage} each process the next message of the pattern. A
 * refused read throws a {@link HandshakeError}; the caller reads on a {@link clone} and keeps it
 * only when the read passes, so a refused message changes no state (reference/23 §4 initiator
 * step 8). After the last message, {@link split} gives the two transport keys.
 */
export class HandshakeState {
  /** @brief The pattern. */
  readonly pattern: NoisePattern;
  /** @brief True for the initiator. */
  readonly initiator: boolean;
  private ck: Uint8Array;
  private h: Uint8Array;
  private k: Uint8Array | null = null;
  private n = 0n;
  private readonly s: KeyPair;
  private e: KeyPair | null = null;
  private rs: Uint8Array | null;
  private re: Uint8Array | null = null;
  private psk: Uint8Array | null;
  private readonly drawEphemeral: () => Uint8Array;
  private index = 0;
  /** @brief X25519 operations this handshake has run, Diffie-Hellman and key generation alike. */
  x25519Ops = 0;

  /**
   * @brief `Initialize()` of Noise §5.3, with the pre-message of IK (reference/23 §2).
   * @param init The pattern, role, prologue and keys.
   */
  constructor(init: HandshakeInit) {
    this.pattern = init.pattern;
    this.initiator = init.initiator;
    const name = new TextEncoder().encode(PROTOCOL_NAME[init.pattern]);
    if (name.length <= KEY_LEN) {
      this.h = new Uint8Array(KEY_LEN);
      this.h.set(name);
    } else {
      this.h = sha256(name);
    }
    this.ck = this.h.slice();
    this.s = init.staticKey;
    this.rs = init.remoteStatic ? init.remoteStatic.slice() : null;
    this.psk = init.psk ? init.psk.slice() : null;
    this.drawEphemeral = init.ephemeral;
    if (init.pattern !== 'XXpsk3' && init.initiator && !this.rs) {
      throw new Error('an IK-pattern initiator needs the responder static key');
    }
    if (this.usesPsk() && (!this.psk || this.psk.length !== KEY_LEN)) {
      throw new Error('a PSK pattern needs a 32-byte PSK');
    }
    this.mixHash(init.prologue);
    if (init.pattern !== 'XXpsk3') this.mixHash(init.initiator ? this.rs! : this.s.publicKey);
  }

  /** @brief True for the patterns that mix a PSK (Noise §9). */
  private usesPsk(): boolean {
    return this.pattern !== 'IK';
  }

  /** @brief A copy that shares no mutable state with this one, so either can be wiped alone. */
  clone(): HandshakeState {
    const c = Object.create(HandshakeState.prototype) as HandshakeState;
    Object.assign(c, this);
    c.ck = this.ck.slice();
    c.h = this.h.slice();
    c.k = this.k ? this.k.slice() : null;
    c.e = this.e ? { privateKey: this.e.privateKey.slice(), publicKey: this.e.publicKey.slice() } : null;
    c.rs = this.rs ? this.rs.slice() : null;
    c.re = this.re ? this.re.slice() : null;
    c.psk = this.psk ? this.psk.slice() : null;
    return c;
  }

  /**
   * @brief Wipe every secret this state owns: the chaining key, the cipher key, the ephemeral
   * private key and its copy of the PSK. The static key pair is the caller's and is not touched.
   * The state is unusable afterwards.
   */
  wipe(): void {
    wipe(this.ck, this.k, this.e?.privateKey, this.psk);
    this.k = null;
    this.e = null;
    this.index = MESSAGES[this.pattern].length + 1;
  }

  /** @brief True once every message of the pattern has been written or read. */
  get complete(): boolean {
    return this.index === MESSAGES[this.pattern].length;
  }

  /** @brief The handshake hash `h` (Noise §11.2); final once {@link complete}. */
  get handshakeHash(): Uint8Array {
    return this.h.slice();
  }

  /** @brief The remote static key, once it is known (pre-message or read). */
  get remoteStatic(): Uint8Array | null {
    return this.rs ? this.rs.slice() : null;
  }

  private mixHash(data: Uint8Array): void {
    this.h = sha256(concat(this.h, data));
  }

  private mixKey(ikm: Uint8Array): void {
    const [ck, k] = hkdf(this.ck, ikm, 2);
    wipe(this.ck, this.k);
    this.ck = ck;
    this.k = k;
    this.n = 0n;
  }

  private mixKeyAndHash(ikm: Uint8Array): void {
    const [ck, th, k] = hkdf(this.ck, ikm, 3);
    wipe(this.ck, this.k);
    this.ck = ck;
    this.mixHash(th);
    wipe(th);
    this.k = k;
    this.n = 0n;
  }

  /** @brief `MixKey(DH(...))`, wiping the Diffie-Hellman output once it is mixed. */
  private mixDh(t: 'ee' | 'es' | 'se' | 'ss'): void {
    const shared = this.token(t);
    this.mixKey(shared);
    wipe(shared);
  }

  private encryptAndHash(pt: Uint8Array): Uint8Array {
    const ct = this.k ? aeadSeal(this.k, this.n++, this.h, pt) : pt;
    this.mixHash(ct);
    return ct;
  }

  private decryptAndHash(ct: Uint8Array): Uint8Array {
    let pt = ct;
    if (this.k) {
      const opened = aeadOpen(this.k, this.n, this.h, ct);
      if (!opened) throw new HandshakeError('tag');
      this.n++;
      pt = opened;
    }
    this.mixHash(ct);
    return pt;
  }

  /** @brief `DH(priv, pub)`; a low-order input (an all-zero result) refuses the message (reference/23 §2). */
  private dh(priv: Uint8Array, pub: Uint8Array): Uint8Array {
    this.x25519Ops++;
    try {
      return x25519.getSharedSecret(priv, pub);
    } catch {
      throw new HandshakeError('dh');
    }
  }

  /** @brief The Diffie-Hellman a token names, from this side's role. */
  private token(t: 'ee' | 'es' | 'se' | 'ss'): Uint8Array {
    const e = this.e!;
    const re = this.re!;
    const rs = this.rs!;
    switch (t) {
      case 'ee':
        return this.dh(e.privateKey, re);
      case 'es':
        return this.initiator ? this.dh(e.privateKey, rs) : this.dh(this.s.privateKey, re);
      case 'se':
        return this.initiator ? this.dh(this.s.privateKey, re) : this.dh(e.privateKey, rs);
      default:
        return this.dh(this.s.privateKey, rs);
    }
  }

  /** @brief The tokens of the next message, checking that this side is the one to write or read it. */
  private next(writing: boolean): readonly Token[] {
    const msgs = MESSAGES[this.pattern];
    if (this.index >= msgs.length) throw new Error('the handshake is already complete');
    if (writing !== (this.initiator === (this.index % 2 === 0))) {
      throw new Error(writing ? 'not this side’s message to write' : 'not this side’s message to read');
    }
    return msgs[this.index];
  }

  /**
   * @brief `WriteMessage(payload)` of Noise §5.3: the next message's Noise bytes, without the
   * binding's type byte or trailer.
   */
  writeMessage(payload: Uint8Array): Uint8Array {
    const parts: Uint8Array[] = [];
    for (const t of this.next(true)) {
      if (t === 'e') {
        const privateKey = this.drawEphemeral(); // owned by this state from now on, and wiped by wipe()
        this.x25519Ops++;
        this.e = { privateKey, publicKey: x25519.getPublicKey(privateKey) };
        parts.push(this.e.publicKey);
        this.mixHash(this.e.publicKey);
        if (this.usesPsk()) this.mixKey(this.e.publicKey);
      } else if (t === 's') {
        parts.push(this.encryptAndHash(this.s.publicKey));
      } else if (t === 'psk') {
        this.mixKeyAndHash(this.psk!);
      } else {
        this.mixDh(t);
      }
    }
    parts.push(this.encryptAndHash(payload));
    this.index++;
    return concat(...parts);
  }

  /**
   * @brief `ReadMessage(message)` of Noise §5.3.
   * @returns The decrypted payload.
   * @throws HandshakeError when a tag fails, a Diffie-Hellman input has low order, or the
   *         message is too short for its tokens; the state is then partly advanced, so read on
   *         a {@link clone}.
   */
  readMessage(msg: Uint8Array): Uint8Array {
    let o = 0;
    const take = (n: number): Uint8Array => {
      if (o + n > msg.length) throw new HandshakeError('short');
      const out = msg.subarray(o, o + n);
      o += n;
      return out;
    };
    for (const t of this.next(false)) {
      if (t === 'e') {
        this.re = take(KEY_LEN).slice();
        this.mixHash(this.re);
        if (this.usesPsk()) this.mixKey(this.re);
      } else if (t === 's') {
        this.rs = this.decryptAndHash(take(this.k ? KEY_LEN + TAG_LEN : KEY_LEN)).slice();
      } else if (t === 'psk') {
        this.mixKeyAndHash(this.psk!);
      } else {
        this.mixDh(t);
      }
    }
    if (this.k && msg.length - o < TAG_LEN) throw new HandshakeError('short');
    const payload = this.decryptAndHash(msg.subarray(o));
    this.index++;
    return payload;
  }

  /**
   * @brief `Split()` of Noise §5.2, once the handshake is complete. The caller owns, and wipes,
   * the two keys.
   * @returns The initiator-to-responder key, then the responder-to-initiator key.
   */
  split(): [Uint8Array, Uint8Array] {
    if (this.index !== MESSAGES[this.pattern].length) throw new Error('the handshake is not complete');
    const [k1, k2] = hkdf(this.ck, new Uint8Array(0), 2);
    return [k1, k2];
  }
}
