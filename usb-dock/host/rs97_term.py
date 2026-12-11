#!/usr/bin/env python3
"""
rs97_term.py — Zero-dependency interactive Telnet terminal for RS-97 Plus (169.254.1.1).
Works on Linux and Windows without requiring a system `telnet` binary, and auto-logins as root.
"""

import os
import select
import socket
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "169.254.1.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 23

IAC = 255
DONT = 254
DO = 253
WONT = 252
WILL = 251
SB = 250
SE = 240


def filter_iac(sock: socket.socket, data: bytes) -> bytes:
    """Strip Telnet IAC negotiations and reply WONT/DONT cleanly."""
    out = bytearray()
    i = 0
    n = len(data)
    while i < n:
        b = data[i]
        if b == IAC and i + 1 < n:
            cmd = data[i + 1]
            if cmd == IAC:
                out.append(IAC)
                i += 2
            elif cmd in (DO, DONT, WILL, WONT) and i + 2 < n:
                opt = data[i + 2]
                if cmd == DO:
                    sock.sendall(bytes([IAC, WONT, opt]))
                elif cmd == WILL:
                    sock.sendall(bytes([IAC, DONT, opt]))
                i += 3
            elif cmd == SB:
                j = i + 2
                while j + 1 < n and not (data[j] == IAC and data[j + 1] == SE):
                    j += 1
                i = j + 2
            else:
                i += 2
        else:
            out.append(b)
            i += 1
    return bytes(out)


def main():
    print(f"Connecting to RS-97 Plus ({HOST}:{PORT})...")
    try:
        sock = socket.create_connection((HOST, PORT), timeout=5)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except OSError as e:
        print(f"Connection failed: {e}")
        input("Press Enter to close...")
        sys.exit(1)

    auto_logged_in = False

    if os.name == "posix":
        import termios
        import tty

        fd = sys.stdin.fileno()
        old_attrs = termios.tcgetattr(fd)
        try:
            tty.setraw(fd)
            while True:
                rlist, _, _ = select.select([sock, fd], [], [], 0.2)
                if sock in rlist:
                    raw = sock.recv(4096)
                    if not raw:
                        break
                    clean = filter_iac(sock, raw)
                    if clean:
                        os.write(sys.stdout.fileno(), clean)
                        if not auto_logged_in and b"login:" in clean:
                            sock.sendall(b"root\n")
                            auto_logged_in = True
                if fd in rlist:
                    inp = os.read(fd, 1024)
                    if not inp:
                        break
                    sock.sendall(inp)
        except KeyboardInterrupt:
            pass
        finally:
            termios.tcsetattr(fd, termios.TCSADRAIN, old_attrs)
            sock.close()
            print("\nDisconnected.")
    else:
        import msvcrt
        import threading

        stop = False

        def reader():
            nonlocal auto_logged_in, stop
            while not stop:
                try:
                    raw = sock.recv(4096)
                    if not raw:
                        break
                    clean = filter_iac(sock, raw)
                    if clean:
                        sys.stdout.buffer.write(clean)
                        sys.stdout.buffer.flush()
                        if not auto_logged_in and b"login:" in clean:
                            sock.sendall(b"root\n")
                            auto_logged_in = True
                except OSError:
                    break
            stop = True

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        try:
            while not stop:
                if msvcrt.kbhit():
                    ch = msvcrt.getch()
                    if ch == b"\r":
                        sock.sendall(b"\r\n")
                    else:
                        sock.sendall(ch)
                else:
                    time.sleep(0.01)
        except KeyboardInterrupt:
            pass
        finally:
            stop = True
            sock.close()


if __name__ == "__main__":
    main()
