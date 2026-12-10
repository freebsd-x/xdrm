#!/usr/bin/env python3
"""Move the pointer, click and type 42 in a bhyve guest, over VNC.

    vncinput.py HOST:PORT X Y
"""
import socket
import struct
import sys
import time


def recv(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise EOFError
        b += c
    return b


addr, x, y = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
host, port = addr.rsplit(":", 1)
s = socket.create_connection((host, int(port)), timeout=10)
recv(s, 12)
s.sendall(b"RFB 003.008\n")
recv(s, recv(s, 1)[0])
s.sendall(b"\x01")
recv(s, 4)
s.sendall(b"\x01")
recv(s, 20)
recv(s, struct.unpack(">I", recv(s, 4))[0])


def pointer(buttons, px, py):
    s.sendall(struct.pack(">BBHH", 5, buttons, px, py))
    time.sleep(0.1)


def key(sym):
    for down in (1, 0):
        s.sendall(struct.pack(">BBxxI", 4, down, sym))
        time.sleep(0.1)


for i in range(11):
    pointer(0, x * i // 10, y * i // 10)
pointer(1, x, y)
pointer(0, x, y)
for c in "42":
    key(ord(c))
time.sleep(0.3)
s.close()
