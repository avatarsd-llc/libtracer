// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief Compile-time checks of the verifier contract (`npm test` runs `tsc` over this file):
 * a synchronous verifier type-checks, and an async one does not.
 */

import { NoiseWsClient } from '../../src/noise/index.js';

const k = new Uint8Array(32);
new NoiseWsClient('ws://x', { staticPrivateKey: k, psk: k, verify: () => 'board' });
new NoiseWsClient('ws://x', { staticPrivateKey: k, psk: k, verify: (): { id: string } | null => null });
// @ts-expect-error an async verifier's verdict is not known in time, so it must not compile
new NoiseWsClient('ws://x', { staticPrivateKey: k, psk: k, verify: async () => 'board' });
// @ts-expect-error nor may a verifier return a promise another way
new NoiseWsClient('ws://x', { staticPrivateKey: k, psk: k, verify: () => Promise.resolve('board') });
