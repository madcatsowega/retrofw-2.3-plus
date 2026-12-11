#!/usr/bin/env bash
# Launch an interactive root shell to the RS-97 Plus (169.254.1.1)
exec python3 -c '
import os, select, socket, sys, termios, tty
s = socket.create_connection(("169.254.1.1", 23), timeout=5)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
fd = sys.stdin.fileno(); old = termios.tcgetattr(fd); logged = False
try:
    tty.setraw(fd)
    while True:
        r, _, _ = select.select([s, fd], [], [], 0.2)
        if s in r:
            d = s.recv(4096)
            if not d: break
            out = bytearray(); i = 0
            while i < len(d):
                if d[i] == 255 and i + 2 < len(d) and d[i+1] in (251,252,253,254):
                    s.sendall(bytes([255, 252 if d[i+1]==253 else 254, d[i+2]])); i += 3
                else: out.append(d[i]); i += 1
            if out:
                os.write(1, out)
                if not logged and b"login:" in out: s.sendall(b"root\n"); logged = True
        if fd in r:
            inp = os.read(fd, 1024)
            if not inp: break
            s.sendall(inp)
finally:
    termios.tcsetattr(fd, termios.TCSADRAIN, old); s.close()
'
