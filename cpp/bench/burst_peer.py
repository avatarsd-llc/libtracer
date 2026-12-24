#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""The host peer of the client_burst example (#2148): UDP, TCP and WebSocket servers that,
when a client link sends `go`, answer with BURSTS bursts of FRAMES frames of 64 B, one second
apart, each frame written on its own, back to back within its burst.

Each frame carries its burst index in bytes 0-1 (little-endian) and its frame index in byte 2,
so the client counts frames per burst. The framing is each link's own:

- UDP: one datagram per frame.
- TCP: libtracer's TCP framing, a 4-byte little-endian length then the frame.
- WebSocket: RFC 6455, an unmasked binary frame per frame after the opening handshake; the
  client's frames arrive masked.

Run on the host the board can reach (standard library only):

    python3 cpp/bench/burst_peer.py --bind 0.0.0.0

The ports, burst count and frames per burst default to the example's Kconfig defaults.
"""

import argparse
import base64
import hashlib
import socket
import struct
import threading
import time

FRAME_BYTES = 64
WS_GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def frame(burst: int, index: int) -> bytes:
    """One 64 B frame: burst index (LE16), frame index, then padding."""
    return struct.pack("<HB", burst, index) + bytes(FRAME_BYTES - 3)


def send_bursts(write, args, name: str) -> None:
    """Write args.bursts bursts of args.frames frames, args.gap seconds apart."""
    for b in range(args.bursts):
        for i in range(args.frames):
            write(frame(b, i))
        time.sleep(args.gap)
    print(f"burst_peer {name}: sent {args.bursts} x {args.frames} frames", flush=True)


def serve_udp(args) -> None:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((args.bind, args.udp_port))
    while True:
        data, addr = s.recvfrom(2048)
        if data == b"go":
            print(f"burst_peer udp: go from {addr[0]}:{addr[1]}", flush=True)
            threading.Thread(target=send_bursts, args=(lambda f: s.sendto(f, addr), args, "udp"),
                             daemon=True).start()


def recv_exact(c: socket.socket, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = c.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("peer closed")
        buf += chunk
    return buf


def tcp_client(c: socket.socket, addr, args) -> None:
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    try:
        while True:
            (n,) = struct.unpack("<I", recv_exact(c, 4))
            if recv_exact(c, n) == b"go":
                print(f"burst_peer tcp: go from {addr[0]}:{addr[1]}", flush=True)
                send_bursts(lambda f: c.sendall(struct.pack("<I", len(f)) + f), args, "tcp")
    except (ConnectionError, OSError):
        c.close()


def ws_read_frame(c: socket.socket):
    """One client frame: (opcode, payload), unmasked."""
    b0, b1 = recv_exact(c, 2)
    n = b1 & 0x7F
    if n == 126:
        (n,) = struct.unpack(">H", recv_exact(c, 2))
    elif n == 127:
        (n,) = struct.unpack(">Q", recv_exact(c, 8))
    mask = recv_exact(c, 4) if b1 & 0x80 else bytes(4)
    data = recv_exact(c, n)
    return b0 & 0x0F, bytes(d ^ mask[i % 4] for i, d in enumerate(data))


def ws_frame(opcode: int, payload: bytes) -> bytes:
    """One unmasked server frame (payloads under 126 B)."""
    return bytes([0x80 | opcode, len(payload)]) + payload


def ws_client(c: socket.socket, addr, args) -> None:
    c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    try:
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = c.recv(1024)
            if not chunk:
                raise ConnectionError("peer closed")
            head += chunk
        key = b""
        for line in head.split(b"\r\n"):
            if line.lower().startswith(b"sec-websocket-key:"):
                key = line.split(b":", 1)[1].strip()
        accept = base64.b64encode(hashlib.sha1(key + WS_GUID).digest())
        c.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                  b"Connection: Upgrade\r\nSec-WebSocket-Accept: " + accept + b"\r\n\r\n")
        while True:
            op, data = ws_read_frame(c)
            if op == 0x8:  # close
                c.sendall(ws_frame(0x8, data[:2]))
                break
            if op == 0x9:  # ping
                c.sendall(ws_frame(0xA, data))
            elif data == b"go":
                print(f"burst_peer ws: go from {addr[0]}:{addr[1]}", flush=True)
                send_bursts(lambda f: c.sendall(ws_frame(0x2, f)), args, "ws")
    except (ConnectionError, OSError):
        pass
    c.close()


def serve_stream(port: int, handler, args) -> None:
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((args.bind, port))
    s.listen(4)
    while True:
        c, addr = s.accept()
        threading.Thread(target=handler, args=(c, addr, args), daemon=True).start()


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--bind", default="0.0.0.0")
    p.add_argument("--udp-port", type=int, default=47391)
    p.add_argument("--tcp-port", type=int, default=47392)
    p.add_argument("--ws-port", type=int, default=47393)
    p.add_argument("--bursts", type=int, default=20)
    p.add_argument("--frames", type=int, default=8)
    p.add_argument("--gap", type=float, default=1.0, help="seconds between bursts")
    args = p.parse_args()
    threading.Thread(target=serve_udp, args=(args,), daemon=True).start()
    threading.Thread(target=serve_stream, args=(args.tcp_port, tcp_client, args),
                     daemon=True).start()
    threading.Thread(target=serve_stream, args=(args.ws_port, ws_client, args),
                     daemon=True).start()
    print(f"burst_peer: udp {args.udp_port}, tcp {args.tcp_port}, ws {args.ws_port} on "
          f"{args.bind}; {args.bursts} bursts x {args.frames} frames", flush=True)
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
