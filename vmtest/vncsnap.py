#!/usr/bin/env python3
"""Grab one frame from bhyve's VNC server (RFB, no auth, raw) as a PNG.

    vncsnap.py HOST:PORT out.png
"""
import socket
import struct
import sys
import zlib


def recv(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise EOFError("VNC server closed the connection")
        b += c
    return b


def snap(addr, out):
    host, port = addr.rsplit(":", 1)
    s = socket.create_connection((host, int(port)), timeout=10)
    recv(s, 12)
    s.sendall(b"RFB 003.008\n")
    n = recv(s, 1)[0]
    types = recv(s, n)
    if 1 not in types:
        raise RuntimeError("server wants authentication: %r" % types)
    s.sendall(b"\x01")
    if struct.unpack(">I", recv(s, 4))[0] != 0:
        raise RuntimeError("security handshake failed")
    s.sendall(b"\x01")  # shared
    w, h = struct.unpack(">HH", recv(s, 4))
    recv(s, 16)
    recv(s, struct.unpack(">I", recv(s, 4))[0])
    # 32 bpp, little endian, true colour, r<<16 g<<8 b
    s.sendall(struct.pack(">BxxxBBBBHHHBBBxxx", 0, 32, 24, 0, 1,
                          255, 255, 255, 16, 8, 0))
    s.sendall(struct.pack(">BxHi", 2, 1, 0))  # raw only
    s.sendall(struct.pack(">BBHHHH", 3, 0, 0, 0, w, h))
    fb = bytearray(w * h * 4)
    got = 0
    while got < w * h:
        t = recv(s, 1)[0]
        if t != 0:
            raise RuntimeError("unexpected message %d" % t)
        recv(s, 1)
        (nrect,) = struct.unpack(">H", recv(s, 2))
        for _ in range(nrect):
            x, y, rw, rh, enc = struct.unpack(">HHHHi", recv(s, 12))
            if enc != 0:
                raise RuntimeError("unexpected encoding %d" % enc)
            data = recv(s, rw * rh * 4)
            for row in range(rh):
                o = ((y + row) * w + x) * 4
                fb[o:o + rw * 4] = data[row * rw * 4:(row + 1) * rw * 4]
            got += rw * rh
    s.close()
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            b, g, r = fb[(y * w + x) * 4:(y * w + x) * 4 + 3]
            raw += bytes((r, g, b))
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(out, "wb") as f:
        f.write(png)


if __name__ == "__main__":
    snap(sys.argv[1], sys.argv[2])
