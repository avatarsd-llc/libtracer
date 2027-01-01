// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/** @brief The default dial: a `TransportWs` over the `ws` package's WebSocket, bounded. */

import { TransportWs } from '@avatarsd-llc/libtracer-ws';
import WebSocket from 'ws';
import type { Caps, DialedLink } from './config.js';

/** @brief How long a dial waits for the WebSocket to open, in ms. */
export const DIAL_DEADLINE_MS = 5000;

/**
 * @brief Dial @p url over WebSocket and resolve once it is open.
 *
 * The socket accepts inbound messages up to `caps.maxInboundFrameBytes` (a larger one closes the
 * link with 1009), negotiates no compression (`perMessageDeflate: false`, so no inflate can
 * outgrow that bound), follows no redirects, and opens within {@link DIAL_DEADLINE_MS}.
 */
export async function dialWs(url: string, caps: Caps): Promise<DialedLink> {
  // ws reads a maxPayload of 0, or one at or over 2^31, as no limit at all.
  if (!Number.isInteger(caps.maxInboundFrameBytes) || caps.maxInboundFrameBytes < 1 || caps.maxInboundFrameBytes >= 2 ** 31) {
    throw new RangeError(`maxInboundFrameBytes ${caps.maxInboundFrameBytes} is outside 1..2^31-1`);
  }
  const options: WebSocket.ClientOptions = {
    maxPayload: caps.maxInboundFrameBytes,
    perMessageDeflate: false,
    followRedirects: false,
    handshakeTimeout: DIAL_DEADLINE_MS,
  };
  class Bounded extends WebSocket {
    constructor(u: string) {
      super(u, options);
    }
  }
  const transport = new TransportWs(url, { WebSocket: Bounded as never });
  await transport.connect(DIAL_DEADLINE_MS);
  return transport;
}
