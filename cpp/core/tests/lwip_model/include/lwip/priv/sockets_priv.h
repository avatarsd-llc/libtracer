/**
 * @file
 * @brief Host model: lwIP's socket record and its marks (see lwip_model.hpp).
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 */
#pragma once

#include <sys/select.h>

#include "lwip/api.h"
#include "lwip/sockets.h"

/** @brief The first socket's number, its descriptor at index 0 of lwIP's socket array. Not 0,
 *         as on ESP-IDF (`FD_SETSIZE - CONFIG_LWIP_MAX_SOCKETS`): a socket's descriptor and its
 *         index differ, and lwIP's netconn names the descriptor, so code that mixes the two fails
 *         here as on a chip. 3, the first descriptor a host process hands a socket. */
#define LWIP_SOCKET_OFFSET 3
/** @brief lwIP's socket slots: the host descriptors from @ref LWIP_SOCKET_OFFSET up to
 *         `FD_SETSIZE`. */
#define NUM_SOCKETS (FD_SETSIZE - LWIP_SOCKET_OFFSET)

namespace tr::testing::lwip_model {
/** @brief A socket's netconn, null once its descriptor is closed (read when compared). */
struct conn_t {
    int fd = -1;             /**< @brief The descriptor. */
    netconn* conn = nullptr; /**< @brief Its netconn while open. */
    /** @brief The netconn, or null for a closed descriptor. */
    operator netconn*() const noexcept;  // NOLINT(google-explicit-constructor)
};
/** @brief Which of a socket's marks a @ref mark_t reads. */
enum class mark_kind_t : std::uint8_t { RCV, SEND, ERR };
/** @brief One of a socket's marks, read from its descriptor's level when compared. */
struct mark_t {
    int fd = -1;                         /**< @brief The descriptor. */
    mark_kind_t kind = mark_kind_t::RCV; /**< @brief Which mark. */
    /** @brief 1 while the descriptor holds the mark's level, else 0. */
    operator int() const noexcept;  // NOLINT(google-explicit-constructor)
};
}  // namespace tr::testing::lwip_model

/** @brief What a read left behind: nothing in the model, as the kernel keeps it. */
union lwip_sock_lastdata {
    void* netbuf;      /**< @brief A UDP read's remainder. */
    struct pbuf* pbuf; /**< @brief A TCP read's remainder. */
};

/** @brief A socket's record. */
struct lwip_sock {
    tr::testing::lwip_model::conn_t conn;      /**< @brief Its netconn; null once closed. */
    lwip_sock_lastdata lastdata{};             /**< @brief Always empty. */
    tr::testing::lwip_model::mark_t rcvevent;  /**< @brief Readable. */
    tr::testing::lwip_model::mark_t sendevent; /**< @brief Writable. */
    tr::testing::lwip_model::mark_t errevent;  /**< @brief Failed. */
};

/** @brief Socket @p fd 's record, or null when @p fd is outside the slots. A closed socket's
 *         record has no netconn. Called under the core, it also watches the socket. */
extern "C" lwip_sock* lwip_socket_dbg_get_socket(int fd);
