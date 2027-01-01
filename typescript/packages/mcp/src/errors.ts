// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/** @brief The server's own refusals, apart from a node's. */

/** @brief A request the server refuses by its own configuration: a cap, the write flag or the policy. */
export class CapError extends Error {
  /**
   * @brief A refusal by the server itself.
   * @param message what was refused, and which setting refuses it
   */
  constructor(message: string) {
    super(message);
    this.name = 'CapError';
  }
}
