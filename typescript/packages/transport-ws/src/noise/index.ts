// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief `@avatarsd-llc/libtracer-ws/noise`: the Noise link binding over a WebSocket, initiator
 * side, for a browser or a Node application (reference/23 §13, #2297).
 *
 * A separate subpath, so a consumer of the plain transport pulls in no cryptography. The
 * primitives are the audited `@noble` libraries'; entropy comes from WebCrypto's
 * `getRandomValues` unless the application injects a source.
 */

export { NoiseWsClient, DEFAULT_MAX_BUFFERED, largestHandshake } from './client.js';
export type {
  NoiseDeadlines,
  NoiseFamily,
  NoiseSubject,
  NoiseVerifier,
  NoiseWebSocketCtor,
  NoiseWebSocketLike,
  NoiseWebSocketOptions,
  NoiseWsClientOptions,
  NoiseWsState,
  NoiseWsStats,
} from './client.js';
export { NOISE_WS_SUBPROTOCOL, MAX_FRAME_LIMIT } from './session.js';
export { generateStaticKey, staticPublicKey } from './keys.js';
export type { KeyPair, NoisePattern } from './handshake.js';
