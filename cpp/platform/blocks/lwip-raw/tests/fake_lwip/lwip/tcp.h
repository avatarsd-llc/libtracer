/**
 * @file
 * @brief A stand-in for lwIP's raw TCP API in the lwip-raw block's host tests (#3353): a pcb
 *        that records each `tcp_write` with its flags, a send buffer the test refills as it
 *        acknowledges, and the close calls it saw.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Only the names and the semantics the TCP write relies on, as lwIP 2.x defines them:
 * `tcp_write` queues all of its bytes or refuses with `ERR_MEM`, `tcp_sndbuf` is the room
 * left, and the callback setters store what they are given. The real API runs against lwIP's
 * Unix port once #3258 builds it.
 */
#pragma once

#include <cstdint>
#include <vector>

#include "lwip/opt.h"

using u8_t = std::uint8_t;   /**< @brief lwIP's unsigned byte. */
using u16_t = std::uint16_t; /**< @brief lwIP's unsigned 16-bit word. */
using err_t = std::int8_t;   /**< @brief lwIP's error code. */

inline constexpr err_t ERR_OK = 0;     /**< @brief No error. */
inline constexpr err_t ERR_MEM = -1;   /**< @brief Out of send buffer. */
inline constexpr err_t ERR_CONN = -11; /**< @brief Not connected. */

#define TCP_WRITE_FLAG_COPY 0x01 /**< @brief lwIP copies the data. */
#define TCP_WRITE_FLAG_MORE 0x02 /**< @brief More data follows: no PSH. */

/** @brief One recorded `tcp_write`. */
struct fake_write_t {
    const void* data; /**< @brief Where lwIP was told the bytes are. */
    u16_t len;        /**< @brief How many. */
    u8_t flags;       /**< @brief The write's flags. */
};

/** @brief The fake connection. */
struct tcp_pcb {
    u16_t snd_buf = 0;                /**< @brief Send-buffer room. */
    err_t fail = ERR_OK;              /**< @brief When set, every write answers it. */
    err_t close_answer = ERR_OK;      /**< @brief What `tcp_close` answers. */
    err_t shutdown_answer = ERR_OK;   /**< @brief What `tcp_shutdown` answers. */
    std::vector<fake_write_t> writes; /**< @brief Every write, in order. */
    int outputs = 0;                  /**< @brief `tcp_output` calls. */
    bool shut_tx = false;             /**< @brief `tcp_shutdown` shut the send side. */
    bool closed = false;              /**< @brief `tcp_close` was called. */
    bool aborted = false;             /**< @brief `tcp_abort` was called. */
    bool detached = false;            /**< @brief Every callback was cleared. */
};

/** @brief Send-buffer room, as lwIP's macro reads it. */
#define tcp_sndbuf(pcb) ((pcb)->snd_buf)

/** @brief Queue @p len bytes, or refuse them all; a shut send side refuses with `ERR_CONN`. */
inline err_t tcp_write(tcp_pcb* pcb, const void* data, u16_t len, u8_t flags) {
    if (pcb->fail != ERR_OK) return pcb->fail;
    if (pcb->shut_tx || pcb->closed) return ERR_CONN;
    if (len > pcb->snd_buf) return ERR_MEM;
    pcb->snd_buf = static_cast<u16_t>(pcb->snd_buf - len);
    pcb->writes.push_back({data, len, flags});
    return ERR_OK;
}
/** @brief Send what is queued. */
inline err_t tcp_output(tcp_pcb* pcb) {
    ++pcb->outputs;
    return ERR_OK;
}
/** @brief Close. */
inline err_t tcp_close(tcp_pcb* pcb) {
    pcb->closed = pcb->close_answer == ERR_OK;
    return pcb->close_answer;
}
/** @brief Shut one or both sides. */
inline err_t tcp_shutdown(tcp_pcb* pcb, int shut_rx, int shut_tx) {
    (void)shut_rx;
    if (pcb->shutdown_answer != ERR_OK) return pcb->shutdown_answer;
    pcb->shut_tx = shut_tx != 0;
    return ERR_OK;
}
/** @brief Abort: lwIP frees the pcb and its segments. */
inline void tcp_abort(tcp_pcb* pcb) { pcb->aborted = true; }
/** @brief Set the callback argument; null is the only value the write sets. */
inline void tcp_arg(tcp_pcb* pcb, void* arg) { pcb->detached = arg == nullptr; }
/** @brief Set the sent callback. */
inline void tcp_sent(tcp_pcb* pcb, void* fn) { pcb->detached = pcb->detached && fn == nullptr; }
/** @brief Set the error callback. */
inline void tcp_err(tcp_pcb* pcb, void* fn) { pcb->detached = pcb->detached && fn == nullptr; }
/** @brief Set the receive callback. */
inline void tcp_recv(tcp_pcb* pcb, void* fn) { (void)pcb, (void)fn; }
