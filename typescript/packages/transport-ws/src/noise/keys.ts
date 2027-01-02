// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief The static key a browser generates (reference/23 §2: a bare X25519 key pair MAY be
 * used; §13.9: it comes from `crypto.getRandomValues` or an equivalent source).
 */

import { KEY_LEN, x25519Public } from './handshake.js';
import type { KeyPair } from './handshake.js';

/**
 * @brief Generate a static X25519 key pair. Store the private key where only this origin can
 * read it; the page is inside the trust boundary (reference/23 §13.10).
 * @param randomBytes The random source; defaults to `crypto.getRandomValues`.
 */
export function generateStaticKey(randomBytes?: (n: number) => Uint8Array): KeyPair {
  const draw =
    randomBytes ??
    ((n: number) => {
      const c = (globalThis as { crypto?: { getRandomValues(a: Uint8Array): Uint8Array } }).crypto;
      if (!c) throw new Error('no crypto.getRandomValues: pass a random source');
      return c.getRandomValues(new Uint8Array(n));
    });
  const privateKey = draw(KEY_LEN);
  if (!(privateKey instanceof Uint8Array) || privateKey.length !== KEY_LEN) {
    throw new Error('the random source returned the wrong length');
  }
  // An array the default source made is handed over as is, so no unwiped copy is left behind;
  // an injected source's output is copied, since the caller keeps its own array.
  const owned = randomBytes ? privateKey.slice() : privateKey;
  return { privateKey: owned, publicKey: x25519Public(owned) };
}

/** @brief The X25519 public key of a stored static private key. */
export function staticPublicKey(privateKey: Uint8Array): Uint8Array {
  if (!(privateKey instanceof Uint8Array) || privateKey.length !== KEY_LEN) {
    throw new TypeError('a static private key is 32 bytes');
  }
  return x25519Public(privateKey);
}
