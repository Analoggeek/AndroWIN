#!/usr/bin/env python3
"""Fake RFB/VNC server for AndroWIN display-bridge tests.

Serves a deterministic test pattern over RFB 3.8 (security type None, raw +
copyrect + desktop-size encodings) so the C++ RFB client can be validated
end-to-end against a real socket, exactly as it will talk to QEMU's -vnc.

Usage: fake_vnc_server.py <port> <width> <height> [--shift]
  --shift : after the first full frame, serve a CopyRect that shifts the
            framebuffer one pixel right (tests the copyrect path).
"""
import socket
import struct
import sys
import threading


def pattern_pixel(x: int, y: int) -> tuple[int, int, int]:
    """Deterministic RGB test pattern."""
    return ((x * 7 + 13) & 0xFF, (y * 5 + 29) & 0xFF, (x ^ y) & 0xFF)


def build_raw_frame(width: int, height: int) -> bytes:
    out = bytearray()
    for y in range(height):
        for x in range(width):
            r, g, b = pattern_pixel(x, y)
            out += bytes((b, g, r, 0))  # little-endian 32bpp: B,G,R,X
    return bytes(out)


def recv_exact(conn: socket.socket, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("client closed")
        buf += chunk
    return buf


def handle(conn: socket.socket, width: int, height: int, do_shift: bool) -> None:
    conn.sendall(b"RFB 003.008\n")
    ver = recv_exact(conn, 12)
    assert ver == b"RFB 003.008\n", ver

    conn.sendall(bytes((1, 1)))          # 1 security type: None
    pick = recv_exact(conn, 1)
    assert pick == b"\x01", pick
    conn.sendall(struct.pack(">I", 0))   # SecurityResult OK

    shared = recv_exact(conn, 1)         # ClientInit
    assert shared == b"\x01", shared

    # ServerInit
    name = b"androwin-test-display"
    conn.sendall(struct.pack(">HH", width, height))
    conn.sendall(bytes(16))              # pixel format (server prefers; client overrides)
    conn.sendall(struct.pack(">I", len(name)))
    conn.sendall(name)

    # Client configuration messages: SetPixelFormat(0), SetEncodings(2),
    # FramebufferUpdateRequest(3), then input messages as sent.
    frames_sent = 0
    while True:
        try:
            msg_type = recv_exact(conn, 1)[0]
        except (ConnectionError, OSError):
            return
        if msg_type == 0:                # SetPixelFormat
            recv_exact(conn, 19)
        elif msg_type == 2:              # SetEncodings
            header = recv_exact(conn, 3)
            count = struct.unpack(">H", header[1:3])[0]
            recv_exact(conn, 4 * count)
        elif msg_type == 3:              # FramebufferUpdateRequest
            req = recv_exact(conn, 9)
            incremental = req[0]
            if frames_sent == 0 or not incremental:
                # Full raw frame
                frame = build_raw_frame(width, height)
                conn.sendall(struct.pack(">BBH", 0, 0, 1))  # FBUpdate, 1 rect
                conn.sendall(struct.pack(">HHHHi", 0, 0, width, height, 0))
                conn.sendall(frame)
            elif do_shift and frames_sent == 1:
                # CopyRect: shift everything one pixel right
                conn.sendall(struct.pack(">BBH", 0, 0, 1))
                conn.sendall(struct.pack(">HHHHi", 1, 0, width - 1, height, 1))
                conn.sendall(struct.pack(">HH", 0, 0))     # src x,y
            elif do_shift and frames_sent == 2:
                # DesktopSize change
                conn.sendall(struct.pack(">BBH", 0, 0, 1))
                conn.sendall(struct.pack(">HHHHi", 0, 0, width // 2, height // 2, -223))
            else:
                # incremental with nothing new: zero rectangles
                conn.sendall(struct.pack(">BBH", 0, 0, 0))
            frames_sent += 1
        elif msg_type == 4:              # KeyEvent
            recv_exact(conn, 7)
        elif msg_type == 5:              # PointerEvent
            recv_exact(conn, 5)
        elif msg_type == 6:              # ClientCutText
            header = recv_exact(conn, 7)
            length = struct.unpack(">I", header[3:7])[0]
            text = recv_exact(conn, length)
            # Echo it back as ServerCutText so the client's capture path
            # can be tested end-to-end (clipboard loopback).
            # ServerCutText: type(1)=3, padding(3), length(4 BE), text.
            conn.sendall(bytes((3, 0, 0, 0)))
            conn.sendall(struct.pack(">I", length))
            conn.sendall(text)
        else:
            return


def main() -> None:
    port = int(sys.argv[1])
    width = int(sys.argv[2])
    height = int(sys.argv[3])
    do_shift = "--shift" in sys.argv

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(1)
    print(f"fake-vnc listening on 127.0.0.1:{port} {width}x{height}", flush=True)
    while True:
        conn, _ = srv.accept()
        try:
            handle(conn, width, height, do_shift)
        except Exception as e:  # noqa: BLE001 — test server
            print(f"fake-vnc: session ended: {e}", flush=True)
        finally:
            conn.close()


if __name__ == "__main__":
    main()
