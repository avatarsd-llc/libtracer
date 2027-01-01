// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/** @brief The default dial: a `TransportWs` over the `ws` package's WebSocket. */

import { TransportWs } from '@avatarsd-llc/libtracer-ws';
import WebSocket from 'ws';
import type { DialedLink } from './config.js';

/** @brief How long a dial waits for the WebSocket to open, in ms. */
export const DIAL_DEADLINE_MS = 5000;

/** @brief Dial @p url over WebSocket and resolve once it is open. */
export async function dialWs(url: string): Promise<DialedLink> {
  const transport = new TransportWs(url, { WebSocket: WebSocket as never });
  await transport.connect(DIAL_DEADLINE_MS);
  return transport;
}
