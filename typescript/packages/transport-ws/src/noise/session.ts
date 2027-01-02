// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief The binding's datagram framing (reference/23 §3), its first-message MAC (§2), the
 * WebSocket challenge (§13.8) and its transport sessions (§5): nonce, replay window and limits.
 */

import { aeadOpen, aeadSeal, concat, hmacSha256, TAG_LEN, u64le } from './handshake.js';
import type { NoisePattern } from './handshake.js';

/** @brief The WebSocket subprotocol of the binding (reference/23 §13.3). */
export const NOISE_WS_SUBPROTOCOL = 'tracer-noise-v2' as const;

/** @brief The datagram type codes of reference/23 §3. */
export const DATAGRAM = Object.freeze({
  TRANSPORT_0: 0x04,
  TRANSPORT_1: 0x05,
  CHALLENGE: 0x08,
  XXPSK3_1: 0x18,
  XXPSK3_2: 0x19,
  XXPSK3_3: 0x1a,
  IK_1: 0x20,
  IK_2: 0x21,
  IKPSK2_1: 0x28,
  IKPSK2_2: 0x29,
});

/** @brief The size of a challenge datagram: the type byte and a 16-byte nonce (reference/23 §3). */
export const CHALLENGE_BYTES = 17;

/** @brief A transport datagram's overhead: type (1), nonce (8), tag (16) (reference/23 §3). */
export const TRANSPORT_OVERHEAD = 25;

/** @brief The largest frame a Noise message can carry: 65535 − 16 (reference/23 §3, §13.2). */
export const MAX_FRAME_LIMIT = 65519;

/** @brief The largest credential on the wire (reference/23 §3). */
export const CREDENTIAL_WIRE_MAX = 512;

/** @brief The first-message trailer `T`: counter (8) ‖ mac (16) (reference/23 §2). */
export const TRAILER_BYTES = 24;

/** @brief A send nonce at which an initiator SHOULD rekey (reference/23 §5). */
export const REKEY_NONCE = 1n << 60n;

/** @brief The nonce bound: nothing is sent or accepted at or above it (reference/23 §5). */
export const NONCE_LIMIT = 1n << 62n;

/** @brief The replay window `W`, the spec's minimum (reference/23 §5). */
export const REPLAY_WINDOW = 64n;

/** @brief The type code and the fixed size (`L` = 0) of each handshake message (reference/23 §3). */
export const HANDSHAKE_LAYOUT: Readonly<Record<NoisePattern, readonly { type: number; fixed: number }[]>> =
  Object.freeze({
    XXpsk3: [
      { type: DATAGRAM.XXPSK3_1, fixed: 73 },
      { type: DATAGRAM.XXPSK3_2, fixed: 98 },
      { type: DATAGRAM.XXPSK3_3, fixed: 66 },
    ],
    IK: [
      { type: DATAGRAM.IK_1, fixed: 98 },
      { type: DATAGRAM.IK_2, fixed: 50 },
    ],
    IKpsk2: [
      { type: DATAGRAM.IKPSK2_1, fixed: 122 },
      { type: DATAGRAM.IKPSK2_2, fixed: 50 },
    ],
  });

const MAC_LABEL = new TextEncoder().encode('Tracer over Noise v1 first-message MAC');

/** @brief `K_mac = HMAC-SHA-256(PSK, label)`: compute it once per PSK (reference/23 §2). */
export function macKey(psk: Uint8Array): Uint8Array {
  return hmacSha256(psk, MAC_LABEL);
}

/**
 * @brief The WebSocket carrier's first-message MAC: the first 16 bytes of
 * `HMAC-SHA-256(K_mac, challenge ‖ type ‖ Noise message ‖ counter)` (reference/23 §2).
 * @param kMac      {@link macKey} of the PSK.
 * @param challenge The connection's 17-byte challenge datagram, as received.
 * @param datagram  The type byte and the Noise message, without the trailer.
 * @param counter   The counter, as its 8 little-endian bytes.
 */
export function firstMessageMac(
  kMac: Uint8Array,
  challenge: Uint8Array,
  datagram: Uint8Array,
  counter: Uint8Array,
): Uint8Array {
  return hmacSha256(kMac, concat(challenge, datagram, counter)).subarray(0, 16);
}

/** @brief Read a u64 little-endian at `offset`. */
export function readU64le(bytes: Uint8Array, offset: number): bigint {
  return new DataView(bytes.buffer, bytes.byteOffset + offset, 8).getBigUint64(0, true);
}

/** @brief The outcome of {@link TransportSession.open}. */
export type OpenResult =
  | { ok: true; plaintext: Uint8Array }
  | { ok: false; counter: 'malformed_rx' | 'noise_replayed' | 'noise_decrypt_failed' };

/**
 * @brief One session's two transport keys, its send nonce and its receive replay window
 * (reference/23 §5). The keys never leave it.
 */
export class TransportSession {
  /** @brief The key phase: the low bit of every transport datagram's type (reference/23 §6). */
  readonly phase: 0 | 1;
  private readonly sendKey: Uint8Array;
  private readonly recvKey: Uint8Array;
  private nextNonce = 0n;
  private any = false;
  private highest = 0n;
  private bitmap = 0n;

  /**
   * @brief Hold a new session's keys.
   * @param phase   Its key phase.
   * @param sendKey The key this side seals with.
   * @param recvKey The key this side opens with.
   */
  constructor(phase: 0 | 1, sendKey: Uint8Array, recvKey: Uint8Array) {
    this.phase = phase;
    this.sendKey = sendKey.slice();
    this.recvKey = recvKey.slice();
  }

  /** @brief Wipe both keys; the session can neither seal nor open afterwards. */
  wipe(): void {
    this.sendKey.fill(0);
    this.recvKey.fill(0);
    this.nextNonce = NONCE_LIMIT;
    this.any = true;
    this.highest = NONCE_LIMIT;
  }

  /** @brief The nonce the next sealed message takes. */
  get sendNonce(): bigint {
    return this.nextNonce;
  }

  /** @brief True once the send nonce reached 2^62: the session can send nothing more (reference/23 §5). */
  get spent(): boolean {
    return this.nextNonce >= NONCE_LIMIT;
  }

  /**
   * @brief Seal one plaintext (empty, or exactly one frame) into a transport datagram.
   * The caller checks {@link spent} first.
   */
  seal(plaintext: Uint8Array): Uint8Array {
    if (this.spent) throw new Error('the session is spent');
    const n = this.nextNonce++;
    return concat(
      Uint8Array.of(DATAGRAM.TRANSPORT_0 | this.phase),
      u64le(n),
      aeadSeal(this.sendKey, n, new Uint8Array(0), plaintext),
    );
  }

  /**
   * @brief Open one transport datagram in the order of reference/23 §5: nonce bound, replay
   * pre-check, tag, and only then the window update. The caller has checked the type and size.
   */
  open(datagram: Uint8Array): OpenResult {
    const n = readU64le(datagram, 1);
    if (n >= NONCE_LIMIT) return { ok: false, counter: 'malformed_rx' };
    if (this.any && n <= this.highest) {
      const d = this.highest - n;
      if (d >= REPLAY_WINDOW || ((this.bitmap >> d) & 1n) === 1n) return { ok: false, counter: 'noise_replayed' };
    }
    const plaintext = aeadOpen(this.recvKey, n, new Uint8Array(0), datagram.subarray(9));
    if (!plaintext) return { ok: false, counter: 'noise_decrypt_failed' };
    if (!this.any || n > this.highest) {
      const shift = this.any ? n - this.highest : REPLAY_WINDOW;
      this.bitmap = shift >= REPLAY_WINDOW ? 1n : ((this.bitmap << shift) | 1n) & ((1n << REPLAY_WINDOW) - 1n);
      this.highest = n;
      this.any = true;
    } else {
      this.bitmap |= 1n << (this.highest - n);
    }
    return { ok: true, plaintext };
  }
}

/** @brief The smallest transport datagram: an empty plaintext's. */
export const TRANSPORT_MIN = 9 + TAG_LEN;
