#!/usr/bin/env python3
"""
RS-97 Plus USB Dock v2 — Cross-Platform Tray Launcher, File Browser & Low-Latency Big-Screen Viewer
Works on Linux (Q4OS/Trinity, GNOME, KDE, XFCE) and Windows 10/11 (PyQt5).
"""

import ctypes
import ftplib
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
import platform
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
from datetime import datetime
from pathlib import Path

from PyQt5.QtCore import QByteArray, QMimeData, QRect, Qt, QThread, QTimer, pyqtSignal
from PyQt5.QtGui import QBrush, QColor, QFont, QIcon, QImage, QKeySequence, QPainter, QPen, QPixmap
from PyQt5.QtWidgets import (
    QAbstractItemView,
    QAction,
    QApplication,
    QCheckBox,
    QFileDialog,
    QFrame,
    QHBoxLayout,
    QHeaderView,
    QInputDialog,
    QLabel,
    QLineEdit,
    QMenu,
    QMessageBox,
    QProgressBar,
    QPushButton,
    QShortcut,
    QSplitter,
    QSystemTrayIcon,
    QTreeWidget,
    QTreeWidgetItem,
    QVBoxLayout,
    QWidget,
)

RS97_IP = "169.254.1.1"
STREAM_PORT = 9700
AUDIO_PORT = 9702
FRAME_MAGIC = 0x37395352
AUDIO_MAGIC = 0x41373952
AUDIO_FLAG_MUTED = 1 << 0
ENC_FULL_RAW = 0
ENC_DIRTY_RAW = 1
ENC_DIRTY_RLE16 = 2
ENC_DIRTY_PAL8_RLE = 3
FMT_RGB565 = 1
FMT_XRGB8888 = 2
FLAG_IPU_SRC = 1 << 0
FLAG_BL_OFF = 1 << 1
FLAG_DOWNSCALED = 1 << 2
FLAG_AUX_ENC = 1 << 3

SAVE_DIRS = [
    "/media/RETROFW/.eldrith",
    "/media/RETROFW/.zangband",
    "/media/RETROFW/.frogcomposband",
    "/media/RETROFW/.openclaw",
    "/media/RETROFW/.cataclysm-dda",
    "/media/RETROFW/.ereader-plus",
    "/home/retrofw/.pcsx4all",
    "/home/retrofw/.pocketsnes",
]


def make_handheld_icon(connected: bool) -> QIcon:
    pm = QPixmap(64, 64)
    pm.fill(Qt.transparent)
    p = QPainter(pm)
    p.setRenderHint(QPainter.Antialiasing)
    body = QColor("#1e293b") if connected else QColor("#475569")
    border = QColor("#38bdf8") if connected else QColor("#94a3b8")
    p.setBrush(QBrush(body))
    p.setPen(QPen(border, 3))
    p.drawRoundedRect(4, 14, 56, 36, 9, 9)
    p.setBrush(QBrush(QColor("#0ea5e9") if connected else QColor("#334155")))
    p.setPen(Qt.NoPen)
    p.drawRoundedRect(18, 20, 28, 22, 3, 3)
    p.setBrush(QBrush(QColor("#e2e8f0")))
    p.drawRect(9, 28, 7, 3)
    p.drawRect(11, 26, 3, 7)
    p.setBrush(QBrush(QColor("#f43f5e") if connected else QColor("#cbd5e1")))
    p.drawEllipse(51, 26, 4, 4)
    p.setBrush(QBrush(QColor("#22c55e") if connected else QColor("#cbd5e1")))
    p.drawEllipse(48, 31, 4, 4)
    p.setBrush(QBrush(QColor("#22c55e") if connected else QColor("#ef4444")))
    p.drawEllipse(50, 16, 6, 6)
    p.end()
    return QIcon(pm)


def _load_native_decoder():
    so_path = Path(__file__).resolve().parent / "librs97dec.so"
    if not so_path.exists():
        return None
    try:
        lib = ctypes.CDLL(str(so_path))
        lib.rs97_decode_dirty_raw.argtypes = [
            ctypes.c_char_p, ctypes.c_uint32, ctypes.c_void_p,
            ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ]
        lib.rs97_decode_dirty_rle16.argtypes = [
            ctypes.c_char_p, ctypes.c_uint32, ctypes.c_void_p,
            ctypes.c_int, ctypes.c_int,
        ]
        if hasattr(lib, "rs97_decode_dirty_pal8_rle"):
            lib.rs97_decode_dirty_pal8_rle.argtypes = [
                ctypes.c_char_p, ctypes.c_uint32, ctypes.c_void_p,
                ctypes.c_int, ctypes.c_int,
            ]
        return lib
    except OSError:
        return None


_NATIVE_DEC = _load_native_decoder()


def check_rs97_online(timeout: float = 0.30) -> bool:
    """Fast non-intrusive online probe (FTP/Telnet ports only — never touches :9700 stream)."""
    for port in (21, 23):
        try:
            with socket.create_connection((RS97_IP, port), timeout=timeout):
                return True
        except OSError:
            pass
    return False


def toggle_backlight_fast() -> int:
    """Instant (<2ms) backlight toggle via rs97_streamd 'b' command. Returns 1=OFF, 0=ON, -1=err."""
    try:
        with socket.create_connection((RS97_IP, STREAM_PORT), timeout=1.2) as s:
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            s.settimeout(1.2)
            s.sendall(b"b")
            resp = s.recv(1)
            if resp:
                return resp[0]
    except OSError:
        pass
    return -1


def decode_rle16_row(payload: bytes, start: int, end: int, dst: bytearray, dst_off: int, row_bytes: int):
    """Fast 16-bit RLE decoder directly into destination framebuffer slice."""
    p = start
    d = dst_off
    d_end = dst_off + row_bytes
    while p < end and d < d_end:
        tok = payload[p]
        p += 1
        if tok & 0x80:
            run = (tok & 0x7F) + 2
            if p + 2 > end:
                break
            px = payload[p : p + 2]
            p += 2
            nbytes = run * 2
            if d + nbytes > d_end:
                nbytes = d_end - d
            dst[d : d + nbytes] = px * (nbytes // 2)
            d += nbytes
        else:
            lit = (tok + 1) * 2
            if p + lit > end:
                lit = end - p
            if d + lit > d_end:
                lit = d_end - d
            dst[d : d + lit] = payload[p : p + lit]
            p += lit
            d += lit


class StreamWorker(QThread):
    """Receives frames on a background thread and updates a single latest-frame slot (zero Qt queue lag)."""

    frame_notify = pyqtSignal()
    disconnected = pyqtSignal(str)

    def __init__(self, host: str = RS97_IP, port: int = STREAM_PORT):
        super().__init__()
        self.host = host
        self.port = port
        self._stop = False
        self._cmd_lock = threading.Lock()
        self._cmds: list[bytes] = []

        self.frame_lock = threading.Lock()
        self.latest_img: QImage | None = None
        self.latest_info: dict = {}
        self._notify_pending = False

    def send_cmd(self, ch: bytes):
        with self._cmd_lock:
            self._cmds.append(ch)

    def stop(self):
        self._stop = True
        self.send_cmd(b"Q")

    def take_latest(self) -> tuple[QImage | None, dict]:
        with self.frame_lock:
            self._notify_pending = False
            return self.latest_img, dict(self.latest_info)

    @staticmethod
    def _recv_exact(sock: socket.socket, n: int) -> bytes:
        buf = bytearray(n)
        view = memoryview(buf)
        pos = 0
        while pos < n:
            got = sock.recv_into(view[pos:], n - pos)
            if got == 0:
                raise EOFError("Stream closed")
            pos += got
        return bytes(buf)

    def run(self):
        sock = None
        try:
            sock = socket.create_connection((self.host, self.port), timeout=4.0)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 131072)
            sock.settimeout(3.0)

            fb = bytearray()
            c_fb = None
            cur_w = cur_h = cur_fmt = 0
            fps_frames = 0
            fps_bytes = 0
            fps_t0 = time.monotonic()
            fps_val = 0.0
            kbps_val = 0.0

            while not self._stop:
                with self._cmd_lock:
                    if self._cmds:
                        to_send = b"".join(self._cmds)
                        self._cmds.clear()
                    else:
                        to_send = b""
                if to_send:
                    sock.sendall(to_send)
                    if b"Q" in to_send:
                        break

                hdr = self._recv_exact(sock, 16)
                magic, w, h, fmt, enc, flags, plen = struct.unpack("<IHHBBHI", hdr)
                if magic != FRAME_MAGIC or w == 0 or h == 0 or w > 1024 or h > 768:
                    raise ValueError(f"Bad header: magic={magic:#x} {w}x{h}")

                payload = self._recv_exact(sock, plen) if plen > 0 else b""
                bpp = 4 if fmt == FMT_XRGB8888 else 2
                row_bytes = w * bpp
                frame_bytes = row_bytes * h

                if w != cur_w or h != cur_h or fmt != cur_fmt or len(fb) != frame_bytes:
                    fb = bytearray(frame_bytes)
                    c_fb = (ctypes.c_ubyte * frame_bytes).from_buffer(fb)
                    cur_w, cur_h, cur_fmt = w, h, fmt

                changed = False
                if enc == ENC_FULL_RAW and plen == frame_bytes:
                    fb[:] = payload
                    changed = True
                elif enc == ENC_DIRTY_RAW and plen > 0:
                    if _NATIVE_DEC is not None and c_fb is not None:
                        _NATIVE_DEC.rs97_decode_dirty_raw(payload, plen, ctypes.byref(c_fb), w, h, bpp)
                    else:
                        pos = 0
                        mv = memoryview(payload)
                        step = 2 + row_bytes
                        while pos + step <= plen:
                            y = payload[pos] | (payload[pos + 1] << 8)
                            pos += 2
                            if y < h:
                                off = y * row_bytes
                                fb[off : off + row_bytes] = mv[pos : pos + row_bytes]
                            pos += row_bytes
                    changed = True
                elif enc == ENC_DIRTY_RLE16 and plen > 0:
                    if _NATIVE_DEC is not None and c_fb is not None:
                        _NATIVE_DEC.rs97_decode_dirty_rle16(payload, plen, ctypes.byref(c_fb), w, h)
                    else:
                        pos = 0
                        mv = memoryview(payload)
                        while pos + 4 <= plen:
                            y = payload[pos] | (payload[pos + 1] << 8)
                            lf = payload[pos + 2] | (payload[pos + 3] << 8)
                            pos += 4
                            is_raw = bool(lf & 0x8000)
                            dlen = lf & 0x7FFF
                            if pos + dlen > plen:
                                break
                            if y < h:
                                off = y * row_bytes
                                if is_raw and dlen == row_bytes:
                                    fb[off : off + row_bytes] = mv[pos : pos + dlen]
                                else:
                                    decode_rle16_row(payload, pos, pos + dlen, fb, off, row_bytes)
                            pos += dlen
                    changed = True
                elif enc == ENC_DIRTY_PAL8_RLE and plen >= 2:
                    if _NATIVE_DEC is not None and hasattr(_NATIVE_DEC, "rs97_decode_dirty_pal8_rle") and c_fb is not None:
                        _NATIVE_DEC.rs97_decode_dirty_pal8_rle(payload, plen, ctypes.byref(c_fb), w, h)
                    else:
                        ncolors = payload[0] | (payload[1] << 8)
                        pos = 2 + ncolors * 2
                        if 0 < ncolors <= 256 and pos <= plen:
                            pal = [payload[2 + i * 2 : 4 + i * 2] for i in range(ncolors)]
                            while pos + 4 <= plen:
                                y = payload[pos] | (payload[pos + 1] << 8)
                                lf = payload[pos + 2] | (payload[pos + 3] << 8)
                                pos += 4
                                is_raw = bool(lf & 0x8000)
                                dlen = lf & 0x7FFF
                                if pos + dlen > plen:
                                    break
                                if y < h:
                                    d = y * row_bytes
                                    d_end = d + row_bytes
                                    s = pos
                                    s_end = pos + dlen
                                    if is_raw and dlen == w:
                                        for k in range(w):
                                            fb[d + k * 2 : d + k * 2 + 2] = pal[payload[s + k]]
                                    else:
                                        while s < s_end and d < d_end:
                                            tok = payload[s]
                                            s += 1
                                            if tok & 0x80:
                                                run = (tok & 0x7F) + 2
                                                if s >= s_end:
                                                    break
                                                px = pal[payload[s]]
                                                s += 1
                                                nb = min(run * 2, d_end - d)
                                                fb[d : d + nb] = px * (nb // 2)
                                                d += nb
                                            else:
                                                lit = (tok & 0x7F) + 1
                                                for _ in range(min(lit, s_end - s)):
                                                    if d + 2 > d_end:
                                                        break
                                                    fb[d : d + 2] = pal[payload[s]]
                                                    s += 1
                                                    d += 2
                                pos += dlen
                    changed = True

                # Only count real changed video frames (never empty idle keepalives!)
                if changed:
                    fps_frames += 1
                    fps_bytes += 16 + plen
                now = time.monotonic()
                dt = now - fps_t0
                if dt >= 1.0:
                    fps_val = fps_frames / dt
                    kbps_val = (fps_bytes / 1024.0) / dt
                    fps_frames = 0
                    fps_bytes = 0
                    fps_t0 = now

                if changed or dt >= 1.0:
                    qfmt = QImage.Format_RGB32 if fmt == FMT_XRGB8888 else QImage.Format_RGB16
                    img = QImage(fb, w, h, row_bytes, qfmt).copy()
                    should_emit = False
                    with self.frame_lock:
                        self.latest_img = img
                        self.latest_info = {
                            "w": w,
                            "h": h,
                            "ipu": bool(flags & FLAG_IPU_SRC),
                            "bl_off": bool(flags & FLAG_BL_OFF),
                            "down": bool(flags & FLAG_DOWNSCALED),
                            "rle": (enc in (ENC_DIRTY_RLE16, ENC_DIRTY_PAL8_RLE)),
                            "pal8": (enc == ENC_DIRTY_PAL8_RLE),
                            "aux": bool(flags & FLAG_AUX_ENC),
                            "fps": fps_val,
                            "kbps": kbps_val,
                        }
                        if not self._notify_pending:
                            self._notify_pending = True
                            should_emit = True
                    if should_emit:
                        self.frame_notify.emit()

        except Exception as e:
            if not self._stop:
                self.disconnected.emit(str(e))
        finally:
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass


class AudioWorker(QThread):
    """Low-latency USB PCM audio receiver (:9701) piped to paplay / aplay."""

    status_changed = pyqtSignal(int, int, bool)  # rate, channels, hh_muted

    def __init__(self, host=RS97_IP, port=AUDIO_PORT):
        super().__init__()
        self.host = host
        self.port = port
        self._stop = False
        self._pc_enabled = True
        self._cmd_lock = threading.Lock()
        self._cmds: list[bytes] = []

    def set_pc_enabled(self, enabled: bool):
        self._pc_enabled = enabled

    def send_cmd(self, b: bytes):
        with self._cmd_lock:
            self._cmds.append(b)

    def stop(self):
        self._stop = True

    def _recv_exact(self, sock: socket.socket, n: int) -> bytes:
        buf = bytearray(n)
        mv = memoryview(buf)
        got = 0
        while got < n and not self._stop:
            try:
                r = sock.recv_into(mv[got:], n - got)
            except socket.timeout:
                with self._cmd_lock:
                    if self._cmds:
                        to_send = b"".join(self._cmds)
                        self._cmds.clear()
                    else:
                        to_send = b""
                if to_send:
                    sock.sendall(to_send)
                continue
            if r <= 0:
                raise ConnectionError("Audio stream closed")
            got += r
        if got < n:
            raise ConnectionError("Stopped")
        return bytes(buf)

    def _spawn_player(self, rate: int, ch: int):
        if shutil.which("paplay"):
            cmd = [
                "paplay", "--raw",
                f"--rate={rate}", f"--channels={ch}",
                "--format=s16le", "--latency-msec=40", "--process-time-msec=15",
                "--stream-name=RS-97 Plus USB Audio",
            ]
        elif shutil.which("pw-play"):
            cmd = [
                "pw-play", "--raw",
                f"--rate={rate}", f"--channels={ch}", "--format=s16", "-",
            ]
        elif shutil.which("aplay"):
            cmd = [
                "aplay", "-q", "-f", "S16_LE",
                "-r", str(rate), "-c", str(ch), "--buffer-time=40000",
            ]
        else:
            return None
        try:
            return subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                bufsize=0,
            )
        except Exception:
            return None

    def _close_player(self, proc):
        if proc is None:
            return
        try:
            if proc.stdin:
                proc.stdin.close()
        except Exception:
            pass
        try:
            proc.terminate()
            proc.wait(timeout=0.4)
        except Exception:
            try:
                proc.kill()
            except Exception:
                pass

    def run(self):
        proc = None
        cur_rate = 0
        cur_ch = 0
        last_muted = None
        last_pcm_ts = 0.0

        while not self._stop:
            sock = None
            try:
                sock = socket.create_connection((self.host, self.port), timeout=3.0)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                sock.settimeout(0.35)

                while not self._stop:
                    with self._cmd_lock:
                        if self._cmds:
                            to_send = b"".join(self._cmds)
                            self._cmds.clear()
                        else:
                            to_send = b""
                    if to_send:
                        sock.sendall(to_send)

                    hdr = self._recv_exact(sock, 16)
                    magic, rate, ch, flags, _res, plen = struct.unpack("<IIBBHI", hdr)
                    if magic != AUDIO_MAGIC or plen > 262144:
                        raise ValueError(f"Bad audio hdr: {magic:#x} len={plen}")

                    pcm = self._recv_exact(sock, plen) if plen > 0 else b""
                    hh_muted = bool(flags & AUDIO_FLAG_MUTED)

                    if (rate > 0 and (rate != cur_rate or ch != cur_ch)) or (hh_muted != last_muted):
                        self.status_changed.emit(rate if rate > 0 else cur_rate, ch if ch > 0 else cur_ch, hh_muted)
                        last_muted = hh_muted

                    if plen > 0 and rate > 0 and ch in (1, 2):
                        last_pcm_ts = time.monotonic()
                        if self._pc_enabled:
                            if proc is None or proc.poll() is not None or rate != cur_rate or ch != cur_ch:
                                self._close_player(proc)
                                proc = self._spawn_player(rate, ch)
                                cur_rate = rate
                                cur_ch = ch
                            if proc is not None and proc.stdin is not None:
                                try:
                                    proc.stdin.write(pcm)
                                except BrokenPipeError:
                                    self._close_player(proc)
                                    proc = None
                        else:
                            if proc is not None:
                                self._close_player(proc)
                                proc = None
                            cur_rate = rate
                            cur_ch = ch
                    else:
                        if proc is not None and (not self._pc_enabled or (time.monotonic() - last_pcm_ts) > 1.5):
                            self._close_player(proc)
                            proc = None

            except Exception:
                self._close_player(proc)
                proc = None
                if not self._stop:
                    time.sleep(0.8)
            finally:
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass

        self._close_player(proc)


class VideoCanvas(QWidget):
    """Zero-overhead QPainter video stage inside VideoViewerWindow."""

    double_clicked = pyqtSignal()

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setAttribute(Qt.WA_OpaquePaintEvent, True)
        self.setStyleSheet("background-color: #000000;")
        self.frame: QImage | None = None
        self.info: dict = {}
        self.aspect_mode = 0   # 0=4:3, 1=Integer, 2=Fill
        self.scanlines = False
        self.show_hud = True
        self.smooth_scale = False
        self.toast_text = ""
        self.toast_until = 0.0

    def _target_rect(self) -> QRect:
        ww, wh = self.width(), self.height()
        if not self.frame or ww <= 0 or wh <= 0:
            return QRect(0, 0, ww, wh)
        fw, fh = self.frame.width(), self.frame.height()

        if self.aspect_mode == 2:
            return QRect(0, 0, ww, wh)
        if self.aspect_mode == 1:
            eff_w = fw * 2 if (fw == 320 and fh == 480) else fw
            scale = max(1, min(ww // eff_w, wh // fh))
            dw, dh = eff_w * scale, fh * scale
            return QRect((ww - dw) // 2, (wh - dh) // 2, dw, dh)

        target_ar = 4.0 / 3.0
        win_ar = ww / float(wh)
        if win_ar > target_ar:
            dh = wh
            dw = int(round(wh * target_ar))
        else:
            dw = ww
            dh = int(round(ww / target_ar))
        return QRect((ww - dw) // 2, (wh - dh) // 2, dw, dh)

    def paintEvent(self, _ev):
        p = QPainter(self)
        p.fillRect(self.rect(), QColor("#000000"))

        if self.frame is None:
            p.setPen(QColor("#94a3b8"))
            p.setFont(QFont("Sans", 14))
            p.drawText(self.rect(), Qt.AlignCenter, "Connecting to RS-97 Plus (169.254.1.1:9700)...")
            return

        rect = self._target_rect()
        p.setRenderHint(QPainter.SmoothPixmapTransform, self.smooth_scale)
        p.drawImage(rect, self.frame)

        if self.scanlines:
            p.setPen(QColor(0, 0, 0, 85))
            step = max(2, rect.height() // 240)
            y = rect.top()
            while y < rect.bottom():
                p.drawLine(rect.left(), y, rect.right(), y)
                y += step

        if self.show_hud and self.info:
            src = "IPU" if self.info.get("ipu") else "FB0"
            enc = "PAL8" if self.info.get("pal8") else ("RLE16" if self.info.get("rle") else "RAW")
            eng = " [AUX]" if self.info.get("aux") else ""
            bl = "BL:OFF" if self.info.get("bl_off") else "BL:ON"
            kbps = self.info.get("kbps", 0.0)
            bw = f"{kbps/1024:.2f} MB/s" if kbps >= 1024 else f"{kbps:.0f} KB/s"
            aud = self.info.get("audio_str", "")
            aud_part = f" | {aud}" if aud else ""
            hud = f" {self.info['w']}x{self.info['h']} {src} {enc}{eng} | {self.info.get('fps', 0):.1f} FPS | {bw}{aud_part} | {bl} "
            p.setFont(QFont("Monospace", 10, QFont.Bold))
            fm = p.fontMetrics()
            tw = fm.horizontalAdvance(hud) + 12
            th = fm.height() + 8
            p.fillRect(10, 10, tw, th, QColor(0, 0, 0, 165))
            p.setPen(QColor("#38bdf8"))
            p.drawText(16, 10 + fm.ascent() + 4, hud)

        if time.monotonic() < self.toast_until and self.toast_text:
            p.setFont(QFont("Sans", 10, QFont.Bold))
            fm = p.fontMetrics()
            tw = fm.horizontalAdvance(self.toast_text) + 24
            th = fm.height() + 14
            rx = (self.width() - tw) // 2
            ry = self.height() - th - 18
            p.fillRect(rx, ry, tw, th, QColor(15, 23, 42, 210))
            p.setPen(QColor("#f8fafc"))
            p.drawText(rx + 12, ry + fm.ascent() + 7, self.toast_text)

    def mouseDoubleClickEvent(self, _ev):
        self.double_clicked.emit()


class VideoViewerWindow(QWidget):
    def __init__(self):
        super().__init__()
        self.setWindowTitle("RS-97 Plus — Live USB Video Out")
        self.setWindowIcon(make_handheld_icon(True))
        self.resize(980, 760)
        self.setStyleSheet(
            """
            QWidget#viewerRoot { background: #000000; }
            QFrame#vbar { background: #0f172a; border-bottom: 1px solid #263858; }
            QFrame#vbar QPushButton {
                background: #17253e; color: #f1f5f9; border: 1px solid #334155;
                border-radius: 6px; padding: 5px 10px; font-size: 12px;
            }
            QFrame#vbar QPushButton:hover { background: #1e3254; border-color: #38bdf8; }
            QFrame#vbar QPushButton[active="true"] {
                background: #0284c7; border-color: #38bdf8; font-weight: bold;
            }
            """
        )
        self.setObjectName("viewerRoot")

        self.fps_cap = 60
        self.fast_mode = True
        self.pc_audio_on = True
        self.hh_muted = False
        self.audio_rate = 0
        self.audio_ch = 2

        lay = QVBoxLayout(self)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(0)

        # Clean top video controls bar (auto-hides in Fullscreen)
        self.toolbar = QFrame()
        self.toolbar.setObjectName("vbar")
        tb = QHBoxLayout(self.toolbar)
        tb.setContentsMargins(8, 6, 8, 6)
        tb.setSpacing(6)

        self.btn_aspect = QPushButton("⬚ Aspect: 4:3")
        self.btn_aspect.setToolTip("Cycle Aspect Ratio: 4:3 / Crisp Integer / Fill (A)")
        self.btn_aspect.clicked.connect(self._cycle_aspect)
        tb.addWidget(self.btn_aspect)

        self.btn_filter = QPushButton("🔍 Scale: Sharp")
        self.btn_filter.setToolTip("Toggle Sharp Nearest-Neighbor vs Smooth Bilinear (L)")
        self.btn_filter.clicked.connect(self._toggle_filter)
        tb.addWidget(self.btn_filter)

        self.btn_crt = QPushButton("▤ CRT: OFF")
        self.btn_crt.setToolTip("Toggle CRT Scanlines (C)")
        self.btn_crt.clicked.connect(self._toggle_crt)
        tb.addWidget(self.btn_crt)

        self.btn_mode = QPushButton("⚡ Mode: Fast")
        self.btn_mode.setToolTip("Toggle Fast 2x Downscale / Native Full-Res on 480p screens (D)")
        self.btn_mode.clicked.connect(self._toggle_downscale)
        tb.addWidget(self.btn_mode)

        self.btn_fps = QPushButton("⏱ 60 FPS")
        self.btn_fps.setToolTip("Toggle 60 FPS / 30 FPS Cap (6 / 3)")
        self.btn_fps.clicked.connect(self._toggle_fps)
        tb.addWidget(self.btn_fps)

        self.btn_hud = QPushButton("📊 HUD: ON")
        self.btn_hud.setToolTip("Toggle live FPS / AUX / Bandwidth overlay (H)")
        self.btn_hud.clicked.connect(self._toggle_hud)
        tb.addWidget(self.btn_hud)

        tb.addStretch()

        self.btn_audio = QPushButton("🔊 Audio: ON")
        self.btn_audio.setToolTip("Toggle USB Audio Out on PC speakers (U)")
        self.btn_audio.clicked.connect(self._toggle_pc_audio)
        tb.addWidget(self.btn_audio)

        self.btn_mute_hh = QPushButton("🔈 HH Spk: ON")
        self.btn_mute_hh.setToolTip("Mute/Unmute the RS-97 Plus handheld speaker while playing on PC (M)")
        self.btn_mute_hh.clicked.connect(self._toggle_hh_mute)
        tb.addWidget(self.btn_mute_hh)

        self.btn_bl = QPushButton("💡 LCD: ON")
        self.btn_bl.setToolTip("Turn handheld backlight OFF/ON while playing on big screen (B)")
        self.btn_bl.clicked.connect(self._toggle_backlight)
        tb.addWidget(self.btn_bl)

        self.btn_shot = QPushButton("📷 Shot")
        self.btn_shot.setToolTip("Save PNG screenshot to ~/Pictures/RS97-Captures (S)")
        self.btn_shot.clicked.connect(self._take_screenshot)
        tb.addWidget(self.btn_shot)

        self.btn_full = QPushButton("⛶ Fullscreen")
        self.btn_full.setToolTip("Toggle Fullscreen — double-click video or press Esc to exit (F / F11)")
        self.btn_full.clicked.connect(self._toggle_fullscreen)
        tb.addWidget(self.btn_full)

        # Keep focus on the viewer window so single-key hotkeys always work even after clicking buttons
        for b in (self.btn_aspect, self.btn_filter, self.btn_crt, self.btn_mode,
                  self.btn_fps, self.btn_hud, self.btn_audio, self.btn_mute_hh,
                  self.btn_bl, self.btn_shot, self.btn_full):
            b.setFocusPolicy(Qt.NoFocus)

        lay.addWidget(self.toolbar)

        self.canvas = VideoCanvas(self)
        self.canvas.double_clicked.connect(self._toggle_fullscreen)
        lay.addWidget(self.canvas, 1)

        self._refresh_button_styles()

        self.worker = StreamWorker()
        self.worker.frame_notify.connect(self._on_frame_notify)
        self.worker.disconnected.connect(self._on_disconnect)
        self.worker.start()

        self.audio_worker = AudioWorker()
        self.audio_worker.status_changed.connect(self._on_audio_status)
        self.audio_worker.start()

    def _set_btn_active(self, btn: QPushButton, active: bool):
        btn.setProperty("active", "true" if active else "false")
        btn.style().unpolish(btn)
        btn.style().polish(btn)

    def _refresh_button_styles(self):
        anames = ["4:3", "Integer", "Fill"]
        self.btn_aspect.setText(f"⬚ Aspect: {anames[self.canvas.aspect_mode]}")
        self.btn_filter.setText("🔍 Scale: Smooth" if self.canvas.smooth_scale else "🔍 Scale: Sharp")
        self.btn_crt.setText("▤ CRT: ON" if self.canvas.scanlines else "▤ CRT: OFF")
        self._set_btn_active(self.btn_crt, self.canvas.scanlines)
        self.btn_mode.setText("⚡ Mode: Fast" if self.fast_mode else "⚡ Mode: Native")
        self.btn_fps.setText(f"⏱ {self.fps_cap} FPS")
        self.btn_hud.setText("📊 HUD: ON" if self.canvas.show_hud else "📊 HUD: OFF")
        self._set_btn_active(self.btn_hud, self.canvas.show_hud)
        self.btn_audio.setText("🔊 Audio: ON" if self.pc_audio_on else "🔇 Audio: OFF")
        self._set_btn_active(self.btn_audio, self.pc_audio_on)
        self.btn_mute_hh.setText("🔇 HH Spk: OFF" if self.hh_muted else "🔈 HH Spk: ON")
        self._set_btn_active(self.btn_mute_hh, self.hh_muted)

    def _toast(self, msg: str, secs: float = 2.0):
        self.canvas.toast_text = msg
        self.canvas.toast_until = time.monotonic() + secs
        self.canvas.update()

    def _on_audio_status(self, rate: int, ch: int, hh_muted: bool):
        if rate > 0:
            self.audio_rate = rate
            self.audio_ch = ch
        self.hh_muted = hh_muted
        self._refresh_button_styles()

    def _toggle_pc_audio(self):
        self.pc_audio_on = not self.pc_audio_on
        self.audio_worker.set_pc_enabled(self.pc_audio_on)
        self._refresh_button_styles()
        self._toast(f"PC USB Audio: {'ON' if self.pc_audio_on else 'OFF'}")

    def _toggle_hh_mute(self):
        self.audio_worker.send_cmd(b"m")
        self._toast("Toggled RS-97 Plus Speaker Mute")

    def _on_frame_notify(self):
        img, info = self.worker.take_latest()
        if img is not None:
            if self.pc_audio_on and self.audio_rate > 0:
                ch_s = "M" if self.audio_ch == 1 else "S"
                info["audio_str"] = f"AUD:{self.audio_rate/1000:.1f}k{ch_s}"
            elif not self.pc_audio_on:
                info["audio_str"] = "AUD:OFF"
            self.canvas.frame = img
            self.canvas.info = info
            bl_off = bool(info.get("bl_off"))
            self.btn_bl.setText("💡 LCD: OFF" if bl_off else "💡 LCD: ON")
            self._set_btn_active(self.btn_bl, bl_off)
            self.canvas.update()

    def _on_disconnect(self, reason: str):
        self._toast(f"Disconnected: {reason}", 4.0)

    def _cycle_aspect(self):
        self.canvas.aspect_mode = (self.canvas.aspect_mode + 1) % 3
        names = ["4:3 Classic", "Crisp Integer", "Fill Window"]
        self._refresh_button_styles()
        self._toast(f"Aspect: {names[self.canvas.aspect_mode]}")

    def _toggle_filter(self):
        self.canvas.smooth_scale = not self.canvas.smooth_scale
        self._refresh_button_styles()
        self._toast(f"Scaling Filter: {'Smooth Bilinear' if self.canvas.smooth_scale else 'Sharp Nearest-Neighbor'}")

    def _toggle_crt(self):
        self.canvas.scanlines = not self.canvas.scanlines
        self._refresh_button_styles()
        self._toast(f"CRT Scanlines: {'ON' if self.canvas.scanlines else 'OFF'}")

    def _toggle_downscale(self):
        self.fast_mode = not self.fast_mode
        self.worker.send_cmd(b"D")
        self._refresh_button_styles()
        self._toast(f"Capture Mode: {'Fast 2x (480p)' if self.fast_mode else 'Native Full-Res'}")

    def _toggle_fps(self):
        self.fps_cap = 30 if self.fps_cap == 60 else 60
        self.worker.send_cmd(b"3" if self.fps_cap == 30 else b"6")
        self._refresh_button_styles()
        self._toast(f"Stream Cap: {self.fps_cap} FPS")

    def _toggle_hud(self):
        self.canvas.show_hud = not self.canvas.show_hud
        self._refresh_button_styles()
        self.canvas.update()

    def _toggle_backlight(self):
        self.worker.send_cmd(b"B")
        self._toast("Toggled RS-97 Plus Backlight")

    def _take_screenshot(self):
        if self.canvas.frame is None:
            return
        out_dir = Path.home() / "Pictures" / "RS97-Captures"
        out_dir.mkdir(parents=True, exist_ok=True)
        fn = out_dir / f"rs97_{datetime.now().strftime('%Y%m%d_%H%M%S')}.png"
        self.canvas.frame.save(str(fn))
        self._toast(f"Saved screenshot: {fn.name}")

    def _toggle_fullscreen(self):
        if self.isFullScreen():
            self.toolbar.setVisible(True)
            self.showNormal()
        else:
            self.toolbar.setVisible(False)
            self.showFullScreen()

    def keyPressEvent(self, ev):
        k = ev.key()
        if k == Qt.Key_F or k == Qt.Key_F11:
            self._toggle_fullscreen()
        elif k == Qt.Key_Escape and self.isFullScreen():
            self._toggle_fullscreen()
        elif k == Qt.Key_B:
            self._toggle_backlight()
        elif k == Qt.Key_U:
            self._toggle_pc_audio()
        elif k == Qt.Key_M:
            self._toggle_hh_mute()
        elif k == Qt.Key_D:
            self._toggle_downscale()
        elif k == Qt.Key_R:
            self.worker.send_cmd(b"R")
            self._toast("Toggled Compression")
        elif k == Qt.Key_A:
            self._cycle_aspect()
        elif k == Qt.Key_C:
            self._toggle_crt()
        elif k == Qt.Key_L:
            self._toggle_filter()
        elif k == Qt.Key_H:
            self._toggle_hud()
        elif k == Qt.Key_3:
            self.fps_cap = 30
            self.worker.send_cmd(b"3")
            self._refresh_button_styles()
            self._toast("Stream Cap: 30 FPS (Low CPU)")
        elif k == Qt.Key_6:
            self.fps_cap = 60
            self.worker.send_cmd(b"6")
            self._refresh_button_styles()
            self._toast("Stream Cap: 60 FPS")
        elif k == Qt.Key_S:
            self._take_screenshot()

    def closeEvent(self, ev):
        self.audio_worker.stop()
        self.audio_worker.wait(1200)
        self.worker.stop()
        self.worker.wait(1500)
        super().closeEvent(ev)


def _fmt_size(sz: int) -> str:
    if sz >= 1024 * 1024 * 1024:
        return f"{sz / (1024**3):.2f} GB"
    if sz >= 1024 * 1024:
        return f"{sz / (1024*1024):.2f} MB"
    if sz >= 1024:
        return f"{sz / 1024:.1f} KB"
    return f"{sz} B"


class TransferWorker(QThread):
    """Background recursive FTP upload/download worker with live progress & speed."""

    progress = pyqtSignal(int, str)
    done = pyqtSignal(bool, str)

    def __init__(
        self,
        direction: str,
        items: list[tuple[str, bool]],
        local_dir: Path,
        remote_dir: str,
        external_paths: list[Path] | None = None,
    ):
        super().__init__()
        self.direction = direction  # "upload" (local->remote) or "download" (remote->local)
        self.items = items          # list of (name, is_dir)
        self.local_dir = local_dir
        self.remote_dir = remote_dir.rstrip("/") or "/"
        self.external_paths = external_paths or []
        self._cancel = False

    def cancel(self):
        self._cancel = True

    def _ftp_connect(self) -> ftplib.FTP:
        ftp = ftplib.FTP(RS97_IP, timeout=15)
        ftp.login("root", "")
        return ftp

    def _ftp_mkdir_p(self, ftp: ftplib.FTP, path: str):
        parts = [p for p in path.split("/") if p]
        cur = ""
        for p in parts:
            cur += "/" + p
            try:
                ftp.mkd(cur)
            except ftplib.error_perm:
                pass

    def _ftp_list_entries(self, ftp: ftplib.FTP, rdir: str) -> list[tuple[str, bool, int]]:
        ftp.cwd(rdir)
        lines: list[str] = []
        ftp.retrlines("LIST", lines.append)
        out = []
        for line in lines:
            parts = line.split(None, 8)
            if len(parts) < 9:
                continue
            name = parts[8]
            if name in (".", ".."):
                continue
            is_dir = line.startswith("d")
            try:
                sz = int(parts[4])
            except ValueError:
                sz = 0
            out.append((name, is_dir, sz))
        return out

    def run(self):
        ftp = None
        try:
            ftp = self._ftp_connect()
            t0 = time.monotonic()
            done_bytes = 0
            files_done = 0

            if self.direction == "upload":
                # Build flat list of (local_file, remote_file, size) and create remote dirs
                plan: list[tuple[Path, str, int]] = []
                total_bytes = 0
                sources: list[tuple[Path, str, bool]] = [
                    (self.local_dir / name, name, is_dir) for name, is_dir in self.items
                ]
                for ep in self.external_paths:
                    if ep.exists():
                        sources.append((ep, ep.name, ep.is_dir()))
                for lp, name, is_dir in sources:
                    rp = f"{self.remote_dir}/{name}"
                    if is_dir:
                        self._ftp_mkdir_p(ftp, rp)
                        for root, dirs, files in os.walk(lp):
                            rel = Path(root).relative_to(lp)
                            r_sub = rp if str(rel) == "." else f"{rp}/{rel.as_posix()}"
                            self._ftp_mkdir_p(ftp, r_sub)
                            for d in dirs:
                                self._ftp_mkdir_p(ftp, f"{r_sub}/{d}")
                            for fn in files:
                                fp = Path(root) / fn
                                sz = fp.stat().st_size if fp.exists() else 0
                                plan.append((fp, f"{r_sub}/{fn}", sz))
                                total_bytes += sz
                    else:
                        sz = lp.stat().st_size if lp.exists() else 0
                        plan.append((lp, rp, sz))
                        total_bytes += sz

                for idx, (lp, rp, sz) in enumerate(plan, 1):
                    if self._cancel:
                        self.done.emit(False, f"Cancelled after {files_done} file(s).")
                        return
                    parent = rp.rsplit("/", 1)[0] or "/"
                    fname = rp.rsplit("/", 1)[-1]
                    ftp.cwd(parent)

                    def _on_block(buf, _fname=fname, _idx=idx, _total=len(plan)):
                        nonlocal done_bytes
                        done_bytes += len(buf)
                        dt = max(0.05, time.monotonic() - t0)
                        mbps = (done_bytes / (1024 * 1024)) / dt
                        pct = int(min(100, (done_bytes * 100) / max(1, total_bytes)))
                        self.progress.emit(pct, f"Uploading ({_idx}/{_total}) {_fname} — {mbps:.2f} MB/s")
                        if self._cancel:
                            raise InterruptedError("Cancelled")

                    with open(lp, "rb") as f:
                        ftp.storbinary("STOR " + fname, f, blocksize=32768, callback=_on_block)
                    files_done += 1

                dt = max(0.05, time.monotonic() - t0)
                self.progress.emit(100, "Upload complete")
                self.done.emit(True, f"Copied {files_done} file(s) ({_fmt_size(done_bytes)}) to RS-97 Plus in {dt:.1f}s")

            else:
                # Download: walk remote items recursively
                plan_dl: list[tuple[str, Path, int]] = []
                total_bytes = 0

                def _walk_remote(rpath: str, lpath: Path):
                    nonlocal total_bytes
                    lpath.mkdir(parents=True, exist_ok=True)
                    for nm, isd, sz in self._ftp_list_entries(ftp, rpath):
                        if isd:
                            _walk_remote(f"{rpath.rstrip('/')}/{nm}", lpath / nm)
                        else:
                            plan_dl.append((f"{rpath.rstrip('/')}/{nm}", lpath / nm, sz))
                            total_bytes += sz

                for name, is_dir in self.items:
                    rp = f"{self.remote_dir}/{name}"
                    lp = self.local_dir / name
                    if is_dir:
                        _walk_remote(rp, lp)
                    else:
                        sz = 0
                        try:
                            sz = ftp.size(rp) or 0
                        except Exception:
                            pass
                        plan_dl.append((rp, lp, sz))
                        total_bytes += sz

                for idx, (rp, lp, sz) in enumerate(plan_dl, 1):
                    if self._cancel:
                        self.done.emit(False, f"Cancelled after {files_done} file(s).")
                        return
                    lp.parent.mkdir(parents=True, exist_ok=True)
                    fname = rp.rsplit("/", 1)[-1]
                    with open(lp, "wb") as f:
                        def _write_chunk(buf, _f=f, _fname=fname, _idx=idx, _total=len(plan_dl)):
                            nonlocal done_bytes
                            if self._cancel:
                                raise InterruptedError("Cancelled")
                            _f.write(buf)
                            done_bytes += len(buf)
                            dt = max(0.05, time.monotonic() - t0)
                            mbps = (done_bytes / (1024 * 1024)) / dt
                            pct = int(min(100, (done_bytes * 100) / max(1, total_bytes)))
                            self.progress.emit(pct, f"Downloading ({_idx}/{_total}) {_fname} — {mbps:.2f} MB/s")

                        ftp.retrbinary("RETR " + rp, _write_chunk, blocksize=32768)
                    files_done += 1

                dt = max(0.05, time.monotonic() - t0)
                self.progress.emit(100, "Download complete")
                self.done.emit(True, f"Copied {files_done} file(s) ({_fmt_size(done_bytes)}) to computer in {dt:.1f}s")

        except InterruptedError:
            self.done.emit(False, "Transfer cancelled.")
        except Exception as e:
            self.done.emit(False, f"Transfer error: {e}")
        finally:
            if ftp is not None:
                try:
                    ftp.quit()
                except Exception:
                    pass


class CommanderTree(QTreeWidget):
    """QTreeWidget with pane-to-pane drag-and-drop AND external OS file drops."""

    dropped_from_pane = pyqtSignal(str)      # "left" or "right"
    dropped_external = pyqtSignal(list)      # list[Path]

    def __init__(self, side: str, parent=None):
        super().__init__(parent)
        self.side = side
        self.setDragEnabled(True)
        self.setAcceptDrops(True)
        self.setDragDropMode(QAbstractItemView.DragDrop)
        self.setDefaultDropAction(Qt.CopyAction)
        self.setDropIndicatorShown(True)

    def mimeTypes(self):
        return ["application/x-rs97-pane", "text/uri-list"]

    def mimeData(self, items):
        md = QMimeData()
        md.setData("application/x-rs97-pane", QByteArray(self.side.encode("ascii")))
        return md

    def dragEnterEvent(self, ev):
        md = ev.mimeData()
        if md.hasFormat("application/x-rs97-pane"):
            src = bytes(md.data("application/x-rs97-pane")).decode("ascii", errors="ignore")
            if src != self.side:
                ev.setDropAction(Qt.CopyAction)
                ev.accept()
                return
        if self.side == "right" and md.hasUrls():
            ev.setDropAction(Qt.CopyAction)
            ev.accept()
            return
        ev.ignore()

    def dragMoveEvent(self, ev):
        self.dragEnterEvent(ev)

    def dropEvent(self, ev):
        md = ev.mimeData()
        if md.hasFormat("application/x-rs97-pane"):
            src = bytes(md.data("application/x-rs97-pane")).decode("ascii", errors="ignore")
            if src != self.side:
                ev.setDropAction(Qt.CopyAction)
                ev.accept()
                self.dropped_from_pane.emit(src)
                return
        if self.side == "right" and md.hasUrls():
            paths = [Path(u.toLocalFile()) for u in md.urls() if u.isLocalFile()]
            if paths:
                ev.setDropAction(Qt.CopyAction)
                ev.accept()
                self.dropped_external.emit(paths)
                return
        ev.ignore()


def _parse_ftp_mtime(mon_s: str, day_s: str, ty_s: str) -> tuple[str, float]:
    """Parse BusyBox FTP LIST date tokens (e.g. 'Dec', '10', '15:30' or '2025') -> (display, sortable_ts)."""
    disp = f"{mon_s} {day_s:>2} {ty_s}"
    months = {"jan": 1, "feb": 2, "mar": 3, "apr": 4, "may": 5, "jun": 6,
              "jul": 7, "aug": 8, "sep": 9, "oct": 10, "nov": 11, "dec": 12}
    m = months.get(mon_s.lower()[:3], 1)
    try:
        d = int(day_s)
        now = datetime.now()
        if ":" in ty_s:
            hh, mm = ty_s.split(":", 1)
            dt = datetime(now.year, m, d, int(hh), int(mm))
        else:
            dt = datetime(int(ty_s), m, d, 0, 0)
        return disp, dt.timestamp()
    except Exception:
        return disp, 0.0


class FileBrowserWindow(QWidget):
    """Dual-Pane Commander File Manager — Left: Computer, Right: RS-97 Plus Handheld."""

    def __init__(self, start_path: str = "/media/RETROFW"):
        super().__init__()
        self.setWindowTitle("RS-97 Plus — File Commander")
        self.setWindowIcon(make_handheld_icon(True))
        self.resize(1080, 640)

        self.local_cwd = Path.home()
        self.remote_cwd = start_path
        self.show_hidden = False
        self.active_side = "left"  # "left" (PC) or "right" (RS-97)
        self._local_entries: list[tuple[str, bool, int, str, float]] = []
        self._remote_entries: list[tuple[str, bool, int, str, float]] = []
        self._local_sort = (0, False)   # (col: 0=Name,1=Size,2=Modified, desc: bool)
        self._remote_sort = (0, False)
        self._xfer: TransferWorker | None = None

        self.setStyleSheet(
            """
            QWidget { background: #0b1220; color: #f1f5f9; font-family: Sans, Segoe UI; }
            QFrame#paneActive { background: #111c30; border: 2px solid #38bdf8; border-radius: 8px; }
            QFrame#paneIdle   { background: #111c30; border: 2px solid #24344d; border-radius: 8px; }
            QTreeWidget { background: #0f172a; border: 1px solid #24344d; font-size: 12px; alternate-background-color: #131f34; }
            QTreeWidget::item { padding: 3px 2px; }
            QTreeWidget::item:selected { background: #0369a1; color: #ffffff; }
            QHeaderView::section { background: #17253e; color: #38bdf8; padding: 5px; border: 1px solid #24344d; font-weight: bold; }
            QLineEdit { background: #0f172a; color: #e2e8f0; border: 1px solid #334155; border-radius: 5px; padding: 4px 8px; font-size: 12px; }
            QLineEdit:focus { border-color: #38bdf8; }
            QPushButton { background: #17253e; color: #f8fafc; border: 1px solid #334155; border-radius: 6px; padding: 5px 9px; font-size: 12px; }
            QPushButton:hover { background: #1e3254; border-color: #38bdf8; }
            QPushButton:disabled { opacity: 0.45; }
            QPushButton#primary { background: #0284c7; border-color: #38bdf8; font-weight: bold; }
            QPushButton#primary:hover { background: #0369a1; }
            QPushButton#danger { background: #7f1d1d; border-color: #ef4444; }
            QPushButton#danger:hover { background: #991b1b; }
            QProgressBar { background: #17253e; border: 1px solid #334155; border-radius: 5px; height: 14px; text-align: center; font-size: 11px; }
            QProgressBar::chunk { background: #22c55e; border-radius: 4px; }
            """
        )

        root_lay = QVBoxLayout(self)
        root_lay.setContentsMargins(10, 10, 10, 8)
        root_lay.setSpacing(8)

        # ===== Dual Panes + Center Commander Action Column =====
        mid = QHBoxLayout()
        mid.setSpacing(8)

        # LEFT PANE: COMPUTER
        self.left_frame = QFrame()
        self.left_frame.setObjectName("paneActive")
        l_lay = QVBoxLayout(self.left_frame)
        l_lay.setContentsMargins(8, 8, 8, 8)
        l_lay.setSpacing(6)

        lhdr = QHBoxLayout()
        lbl_pc = QLabel("💻 Computer")
        lbl_pc.setStyleSheet("font-size: 13.5px; font-weight: bold; color: #38bdf8;")
        lhdr.addWidget(lbl_pc)
        lhdr.addStretch()
        for label, target in [
            ("Home", Path.home()),
            ("Downloads", Path.home() / "Downloads"),
            ("Desktop", Path.home() / "Desktop"),
        ]:
            b = QPushButton(label)
            b.clicked.connect(lambda _=False, p=target: self._load_local(p if p.is_dir() else Path.home()))
            lhdr.addWidget(b)
        b_lup = QPushButton("⬆")
        b_lup.setToolTip("Up one folder (Backspace)")
        b_lup.clicked.connect(self._local_up)
        lhdr.addWidget(b_lup)
        b_lref = QPushButton("↻")
        b_lref.clicked.connect(lambda: self._load_local(self.local_cwd))
        lhdr.addWidget(b_lref)
        l_lay.addLayout(lhdr)

        lpath_row = QHBoxLayout()
        self.local_path_edit = QLineEdit(str(self.local_cwd))
        self.local_path_edit.returnPressed.connect(lambda: self._load_local(Path(self.local_path_edit.text().strip())))
        lpath_row.addWidget(self.local_path_edit, 3)
        self.local_filter = QLineEdit()
        self.local_filter.setPlaceholderText("Filter...")
        self.local_filter.textChanged.connect(self._render_local)
        lpath_row.addWidget(self.local_filter, 1)
        l_lay.addLayout(lpath_row)

        self.local_tree = CommanderTree("left")
        self.local_tree.setHeaderLabels(["Name ▲", "Size", "Modified"])
        self.local_tree.setAlternatingRowColors(True)
        self.local_tree.setRootIsDecorated(False)
        self.local_tree.setSelectionMode(QAbstractItemView.ExtendedSelection)
        self.local_tree.header().setSectionsClickable(True)
        self.local_tree.header().setStretchLastSection(False)
        self.local_tree.header().sectionClicked.connect(self._on_local_header_click)
        self.local_tree.header().setSectionResizeMode(0, QHeaderView.Stretch)
        self.local_tree.header().resizeSection(1, 86)
        self.local_tree.header().resizeSection(2, 118)
        self.local_tree.itemDoubleClicked.connect(self._on_local_dblclick)
        self.local_tree.itemClicked.connect(lambda *_: self._set_active("left"))
        self.local_tree.dropped_from_pane.connect(lambda src: self._copy_to_local() if src == "right" else None)
        l_lay.addWidget(self.local_tree)

        lfoot = QHBoxLayout()
        self.local_info = QLabel("")
        self.local_info.setStyleSheet("color: #94a3b8; font-size: 11px;")
        lfoot.addWidget(self.local_info)
        lfoot.addStretch()
        self.chk_hidden = QCheckBox("Hidden")
        self.chk_hidden.setStyleSheet("font-size: 11px; color: #94a3b8;")
        self.chk_hidden.toggled.connect(self._toggle_hidden)
        lfoot.addWidget(self.chk_hidden)
        l_lay.addLayout(lfoot)

        # CENTER TRANSFER COLUMN
        ctr = QVBoxLayout()
        ctr.setSpacing(8)
        ctr.addStretch()

        self.btn_push = QPushButton("Copy →\n(to RS-97)")
        self.btn_push.setObjectName("primary")
        self.btn_push.setMinimumWidth(94)
        self.btn_push.setMinimumHeight(46)
        self.btn_push.setToolTip("Copy selected file(s)/folder(s) from Computer → RS-97 Plus (F5)")
        self.btn_push.clicked.connect(self._copy_to_remote)
        ctr.addWidget(self.btn_push)

        self.btn_pull = QPushButton("← Copy\n(to PC)")
        self.btn_pull.setObjectName("primary")
        self.btn_pull.setMinimumWidth(94)
        self.btn_pull.setMinimumHeight(46)
        self.btn_pull.setToolTip("Copy selected file(s)/folder(s) from RS-97 Plus → Computer (F5)")
        self.btn_pull.clicked.connect(self._copy_to_local)
        ctr.addWidget(self.btn_pull)

        sep = QFrame()
        sep.setFrameShape(QFrame.HLine)
        sep.setStyleSheet("color: #24344d;")
        ctr.addWidget(sep)

        self.btn_mkdir = QPushButton("+ Folder\n(F7)")
        self.btn_mkdir.clicked.connect(self._mkdir_active)
        ctr.addWidget(self.btn_mkdir)

        self.btn_rename = QPushButton("Rename\n(F2)")
        self.btn_rename.clicked.connect(self._rename_active)
        ctr.addWidget(self.btn_rename)

        self.btn_del = QPushButton("🗑 Delete\n(F8)")
        self.btn_del.setObjectName("danger")
        self.btn_del.clicked.connect(self._delete_active)
        ctr.addWidget(self.btn_del)

        self.btn_cancel = QPushButton("✖ Cancel")
        self.btn_cancel.setVisible(False)
        self.btn_cancel.clicked.connect(self._cancel_xfer)
        ctr.addWidget(self.btn_cancel)

        ctr.addStretch()

        # RIGHT PANE: RS-97 PLUS HANDHELD
        self.right_frame = QFrame()
        self.right_frame.setObjectName("paneIdle")
        r_lay = QVBoxLayout(self.right_frame)
        r_lay.setContentsMargins(8, 8, 8, 8)
        r_lay.setSpacing(6)

        rhdr = QHBoxLayout()
        lbl_hh = QLabel("🎮 RS-97 Plus")
        lbl_hh.setStyleSheet("font-size: 13.5px; font-weight: bold; color: #4ade80;")
        rhdr.addWidget(lbl_hh)
        rhdr.addStretch()
        for label, target in [
            ("SD", "/media/RETROFW"),
            ("ROMs", "/media/RETROFW/roms"),
            ("Apps", "/media/RETROFW/apps"),
            ("Home", "/home/retrofw"),
        ]:
            b = QPushButton(label)
            b.clicked.connect(lambda _=False, p=target: self._load_remote(p))
            rhdr.addWidget(b)
        b_rup = QPushButton("⬆")
        b_rup.setToolTip("Up one folder (Backspace)")
        b_rup.clicked.connect(self._remote_up)
        rhdr.addWidget(b_rup)
        b_rref = QPushButton("↻")
        b_rref.clicked.connect(lambda: self._load_remote(self.remote_cwd))
        rhdr.addWidget(b_rref)
        r_lay.addLayout(rhdr)

        rpath_row = QHBoxLayout()
        self.remote_path_edit = QLineEdit(self.remote_cwd)
        self.remote_path_edit.returnPressed.connect(lambda: self._load_remote(self.remote_path_edit.text().strip()))
        rpath_row.addWidget(self.remote_path_edit, 3)
        self.remote_filter = QLineEdit()
        self.remote_filter.setPlaceholderText("Filter...")
        self.remote_filter.textChanged.connect(self._render_remote)
        rpath_row.addWidget(self.remote_filter, 1)
        r_lay.addLayout(rpath_row)

        self.remote_tree = CommanderTree("right")
        self.remote_tree.setHeaderLabels(["Name ▲", "Size", "Modified"])
        self.remote_tree.setAlternatingRowColors(True)
        self.remote_tree.setRootIsDecorated(False)
        self.remote_tree.setSelectionMode(QAbstractItemView.ExtendedSelection)
        self.remote_tree.header().setSectionsClickable(True)
        self.remote_tree.header().setStretchLastSection(False)
        self.remote_tree.header().sectionClicked.connect(self._on_remote_header_click)
        self.remote_tree.header().setSectionResizeMode(0, QHeaderView.Stretch)
        self.remote_tree.header().resizeSection(1, 86)
        self.remote_tree.header().resizeSection(2, 112)
        self.remote_tree.itemDoubleClicked.connect(self._on_remote_dblclick)
        self.remote_tree.itemClicked.connect(lambda *_: self._set_active("right"))
        self.remote_tree.dropped_from_pane.connect(lambda src: self._copy_to_remote() if src == "left" else None)
        self.remote_tree.dropped_external.connect(self._upload_external_paths)
        r_lay.addWidget(self.remote_tree)

        self.remote_info = QLabel("")
        self.remote_info.setStyleSheet("color: #94a3b8; font-size: 11px;")
        r_lay.addWidget(self.remote_info)

        mid.addWidget(self.left_frame, 1)
        mid.addLayout(ctr)
        mid.addWidget(self.right_frame, 1)
        root_lay.addLayout(mid, 1)

        # Bottom Progress + Commander Status Bar
        self.pbar = QProgressBar()
        self.pbar.setVisible(False)
        root_lay.addWidget(self.pbar)

        bot = QHBoxLayout()
        self.status_lbl = QLabel("Ready — Drag & drop between panes or from PC | Click headers to sort | Tab: Switch | F5: Copy | F7: Folder | F2: Rename | Del: Delete")
        self.status_lbl.setStyleSheet("color: #94a3b8; font-size: 11.5px;")
        bot.addWidget(self.status_lbl)
        root_lay.addLayout(bot)

        # Classic Commander Keyboard Shortcuts
        QShortcut(QKeySequence(Qt.Key_Tab), self, self._toggle_pane)
        QShortcut(QKeySequence(Qt.Key_F5), self, self._copy_active)
        QShortcut(QKeySequence(Qt.Key_F7), self, self._mkdir_active)
        QShortcut(QKeySequence(Qt.Key_F2), self, self._rename_active)
        QShortcut(QKeySequence(Qt.Key_F8), self, self._delete_active)
        QShortcut(QKeySequence(Qt.Key_Delete), self, self._delete_active)
        QShortcut(QKeySequence(Qt.Key_Backspace), self, self._up_active)

        self._load_local(self.local_cwd)
        self._load_remote(self.remote_cwd)

    def _set_active(self, side: str):
        self.active_side = side
        self.left_frame.setObjectName("paneActive" if side == "left" else "paneIdle")
        self.right_frame.setObjectName("paneActive" if side == "right" else "paneIdle")
        for f in (self.left_frame, self.right_frame):
            f.style().unpolish(f)
            f.style().polish(f)

    def _toggle_pane(self):
        if self.active_side == "left":
            self._set_active("right")
            self.remote_tree.setFocus()
        else:
            self._set_active("left")
            self.local_tree.setFocus()

    def _toggle_hidden(self, checked: bool):
        self.show_hidden = checked
        self._load_local(self.local_cwd)
        self._render_remote()

    def _connect(self) -> ftplib.FTP:
        ftp = ftplib.FTP(RS97_IP, timeout=8)
        ftp.login("root", "")
        return ftp

    # ----- Sorting Helpers -----
    def _sort_entries(self, entries: list[tuple[str, bool, int, str, float]], col: int, desc: bool):
        dirs = [e for e in entries if e[1]]
        files = [e for e in entries if not e[1]]
        if col == 0:
            keyfn = lambda e: e[0].lower()
        elif col == 1:
            keyfn = lambda e: (e[2], e[0].lower())
        else:
            keyfn = lambda e: (e[4], e[0].lower())
        dirs.sort(key=keyfn, reverse=desc)
        files.sort(key=keyfn, reverse=desc)
        return dirs + files

    def _update_sort_headers(self, tree: QTreeWidget, col: int, desc: bool):
        arrow = " ▼" if desc else " ▲"
        base = ["Name", "Size", "Modified"]
        labels = [b + (arrow if i == col else "") for i, b in enumerate(base)]
        tree.setHeaderLabels(labels)

    def _on_local_header_click(self, col: int):
        prev_col, prev_desc = self._local_sort
        desc = (not prev_desc) if col == prev_col else (col != 0)
        self._local_sort = (col, desc)
        self._update_sort_headers(self.local_tree, col, desc)
        self._render_local()

    def _on_remote_header_click(self, col: int):
        prev_col, prev_desc = self._remote_sort
        desc = (not prev_desc) if col == prev_col else (col != 0)
        self._remote_sort = (col, desc)
        self._update_sort_headers(self.remote_tree, col, desc)
        self._render_remote()

    # ----- Local Pane -----
    def _load_local(self, path: Path):
        self._set_active("left")
        try:
            p = path.expanduser().resolve()
            if not p.is_dir():
                self.status_lbl.setText(f"Folder not found: {p}")
                return
            self.local_cwd = p
            self.local_path_edit.setText(str(p))
            entries = []
            for entry in os.scandir(p):
                if not self.show_hidden and entry.name.startswith("."):
                    continue
                try:
                    st = entry.stat()
                    is_dir = entry.is_dir()
                    sz = 0 if is_dir else st.st_size
                    mtime_s = datetime.fromtimestamp(st.st_mtime).strftime("%Y-%m-%d %H:%M")
                    entries.append((entry.name, is_dir, sz, mtime_s, st.st_mtime))
                except OSError:
                    continue
            self._local_entries = entries
            self._render_local()
        except Exception as e:
            self.status_lbl.setText(f"Local error: {e}")

    def _render_local(self):
        q = self.local_filter.text().strip().lower()
        col, desc = self._local_sort
        ordered = self._sort_entries(self._local_entries, col, desc)
        self.local_tree.clear()
        if self.local_cwd != self.local_cwd.parent:
            up_it = QTreeWidgetItem(["⬆ ..", "", ""])
            up_it.setData(0, Qt.UserRole, ("..", True))
            self.local_tree.addTopLevelItem(up_it)
        shown = 0
        for name, is_dir, sz, mtime_s, _ts in ordered:
            if q and q not in name.lower():
                continue
            it = QTreeWidgetItem([("📁 " if is_dir else "📄 ") + name, "" if is_dir else _fmt_size(sz), mtime_s])
            it.setData(0, Qt.UserRole, (name, is_dir))
            self.local_tree.addTopLevelItem(it)
            shown += 1
        self.local_info.setText(f"{shown} item(s) — {self.local_cwd}")

    def _local_up(self):
        self._load_local(self.local_cwd.parent)

    def _on_local_dblclick(self, item, _col):
        name, is_dir = item.data(0, Qt.UserRole)
        if name == "..":
            self._local_up()
        elif is_dir:
            self._load_local(self.local_cwd / name)
        else:
            self._copy_to_remote()

    # ----- Remote (RS-97 Plus) Pane -----
    def _load_remote(self, path: str):
        self._set_active("right")
        try:
            ftp = self._connect()
            ftp.cwd(path)
            self.remote_cwd = ftp.pwd()
            lines: list[str] = []
            ftp.retrlines("LIST", lines.append)
            ftp.quit()

            self.remote_path_edit.setText(self.remote_cwd)
            entries = []
            for line in lines:
                parts = line.split(None, 8)
                if len(parts) < 9:
                    continue
                name = parts[8]
                if name in (".", ".."):
                    continue
                is_dir = line.startswith("d")
                try:
                    sz = int(parts[4])
                except ValueError:
                    sz = 0
                mtime_s, mtime_ts = _parse_ftp_mtime(parts[5], parts[6], parts[7])
                entries.append((name, is_dir, sz, mtime_s, mtime_ts))
            self._remote_entries = entries
            self._render_remote()
        except Exception as e:
            self.status_lbl.setText(f"Handheld FTP error: {e}")

    def _render_remote(self):
        q = self.remote_filter.text().strip().lower()
        col, desc = self._remote_sort
        ordered = self._sort_entries(self._remote_entries, col, desc)
        self.remote_tree.clear()
        if self.remote_cwd != "/":
            up_it = QTreeWidgetItem(["⬆ ..", "", ""])
            up_it.setData(0, Qt.UserRole, ("..", True))
            self.remote_tree.addTopLevelItem(up_it)
        shown = 0
        for name, is_dir, sz, mtime_s, _ts in ordered:
            if not self.show_hidden and name.startswith("."):
                continue
            if q and q not in name.lower():
                continue
            it = QTreeWidgetItem([("📁 " if is_dir else "📄 ") + name, "" if is_dir else _fmt_size(sz), mtime_s])
            it.setData(0, Qt.UserRole, (name, is_dir))
            self.remote_tree.addTopLevelItem(it)
            shown += 1
        self.remote_info.setText(f"{shown} item(s) — {self.remote_cwd}")

    def _remote_up(self):
        parent = str(Path(self.remote_cwd).parent)
        self._load_remote(parent if parent else "/")

    def _on_remote_dblclick(self, item, _col):
        name, is_dir = item.data(0, Qt.UserRole)
        if name == "..":
            self._remote_up()
        elif is_dir:
            self._load_remote(self.remote_cwd.rstrip("/") + "/" + name)
        else:
            self._copy_to_local()

    # ----- Commander Actions -----
    def _selected_items(self, tree: QTreeWidget) -> list[tuple[str, bool]]:
        out = []
        for it in tree.selectedItems():
            name, is_dir = it.data(0, Qt.UserRole)
            if name != "..":
                out.append((name, is_dir))
        return out

    def _set_busy(self, busy: bool):
        for b in (self.btn_push, self.btn_pull, self.btn_mkdir, self.btn_rename, self.btn_del):
            b.setEnabled(not busy)
        self.btn_cancel.setVisible(busy)
        self.pbar.setVisible(busy)
        if busy:
            self.pbar.setValue(0)

    def _upload_external_paths(self, paths: list[Path]):
        if not paths or (self._xfer and self._xfer.isRunning()):
            return
        self._set_busy(True)
        self._xfer = TransferWorker("upload", [], self.local_cwd, self.remote_cwd, external_paths=paths)
        self._xfer.progress.connect(lambda pct, msg: (self.pbar.setValue(pct), self.status_lbl.setText(msg)))
        self._xfer.done.connect(self._on_xfer_done)
        self._xfer.start()

    def _start_transfer(self, direction: str, items: list[tuple[str, bool]]):
        if not items or (self._xfer and self._xfer.isRunning()):
            return
        self._set_busy(True)
        self._xfer = TransferWorker(direction, items, self.local_cwd, self.remote_cwd)
        self._xfer.progress.connect(lambda pct, msg: (self.pbar.setValue(pct), self.status_lbl.setText(msg)))
        self._xfer.done.connect(self._on_xfer_done)
        self._xfer.start()

    def _on_xfer_done(self, ok: bool, msg: str):
        self._set_busy(False)
        self.status_lbl.setText(("✅ " if ok else "⚠️ ") + msg)
        self._load_local(self.local_cwd)
        self._load_remote(self.remote_cwd)

    def _cancel_xfer(self):
        if self._xfer and self._xfer.isRunning():
            self._xfer.cancel()

    def _copy_to_remote(self):
        items = self._selected_items(self.local_tree)
        if not items:
            self.status_lbl.setText("Select file(s) or folder(s) on the Computer (left) pane first.")
            return
        self._start_transfer("upload", items)

    def _copy_to_local(self):
        items = self._selected_items(self.remote_tree)
        if not items:
            self.status_lbl.setText("Select file(s) or folder(s) on the RS-97 Plus (right) pane first.")
            return
        self._start_transfer("download", items)

    def _copy_active(self):
        if self.active_side == "left":
            self._copy_to_remote()
        else:
            self._copy_to_local()

    def _up_active(self):
        if self.active_side == "left":
            self._local_up()
        else:
            self._remote_up()

    def _mkdir_active(self):
        where = "Computer" if self.active_side == "left" else "RS-97 Plus"
        name, ok = QInputDialog.getText(self, f"New Folder ({where})", "Folder name:")
        if not ok or not name.strip():
            return
        clean = name.strip()
        try:
            if self.active_side == "left":
                (self.local_cwd / clean).mkdir(parents=True, exist_ok=False)
                self._load_local(self.local_cwd)
            else:
                ftp = self._connect()
                ftp.cwd(self.remote_cwd)
                ftp.mkd(clean)
                ftp.quit()
                self._load_remote(self.remote_cwd)
        except Exception as e:
            QMessageBox.warning(self, "Create Folder Failed", str(e))

    def _rename_active(self):
        tree = self.local_tree if self.active_side == "left" else self.remote_tree
        items = self._selected_items(tree)
        if len(items) != 1:
            self.status_lbl.setText("Select exactly one item to rename.")
            return
        old_name, _ = items[0]
        new_name, ok = QInputDialog.getText(self, "Rename", "New name:", text=old_name)
        if not ok or not new_name.strip() or new_name.strip() == old_name:
            return
        try:
            if self.active_side == "left":
                (self.local_cwd / old_name).rename(self.local_cwd / new_name.strip())
                self._load_local(self.local_cwd)
            else:
                ftp = self._connect()
                ftp.cwd(self.remote_cwd)
                ftp.rename(old_name, new_name.strip())
                ftp.quit()
                self._load_remote(self.remote_cwd)
        except Exception as e:
            QMessageBox.warning(self, "Rename Failed", str(e))

    def _delete_active(self):
        is_left = (self.active_side == "left")
        tree = self.local_tree if is_left else self.remote_tree
        items = self._selected_items(tree)
        if not items:
            return
        where = "your computer" if is_left else "RS-97 Plus"
        label = items[0][0] if len(items) == 1 else f"{len(items)} items"
        if QMessageBox.question(self, "Delete", f"Permanently delete {label} on {where}?") != QMessageBox.Yes:
            return
        try:
            if is_left:
                for name, is_dir in items:
                    p = self.local_cwd / name
                    if is_dir:
                        shutil.rmtree(p)
                    else:
                        p.unlink()
                self._load_local(self.local_cwd)
            else:
                ftp = self._connect()

                def _rm_remote(rpath: str, is_d: bool):
                    if not is_d:
                        ftp.delete(rpath)
                        return
                    ftp.cwd(rpath)
                    lines: list[str] = []
                    ftp.retrlines("LIST", lines.append)
                    for line in lines:
                        parts = line.split(None, 8)
                        if len(parts) < 9 or parts[8] in (".", ".."):
                            continue
                        _rm_remote(f"{rpath.rstrip('/')}/{parts[8]}", line.startswith("d"))
                    ftp.cwd(str(Path(rpath).parent))
                    ftp.rmd(rpath)

                for name, is_dir in items:
                    _rm_remote(f"{self.remote_cwd.rstrip('/')}/{name}", is_dir)
                ftp.quit()
                self._load_remote(self.remote_cwd)
            self.status_lbl.setText(f"Deleted {label}.")
        except Exception as e:
            QMessageBox.warning(self, "Delete Failed", str(e))

    def closeEvent(self, ev):
        if self._xfer and self._xfer.isRunning():
            self._xfer.cancel()
            self._xfer.wait(1500)
        super().closeEvent(ev)


class BackupWorker(QThread):
    progress = pyqtSignal(int, str)
    finished_msg = pyqtSignal(str)

    def run(self):
        dest_root = Path.home() / "RS97-Backups" / datetime.now().strftime("%Y-%m-%d_%H-%M-%S")
        files_copied = 0
        try:
            ftp = ftplib.FTP(RS97_IP, timeout=10)
            ftp.login("root", "")

            def pull_dir(remote_dir: str, local_dir: Path):
                nonlocal files_copied
                try:
                    ftp.cwd(remote_dir)
                except ftplib.error_perm:
                    return
                local_dir.mkdir(parents=True, exist_ok=True)
                lines: list[str] = []
                ftp.retrlines("LIST", lines.append)
                for line in lines:
                    parts = line.split(None, 8)
                    if len(parts) < 9:
                        continue
                    name = parts[8]
                    if name in (".", "..", "audiobooks", "tts_cache"):
                        continue
                    rpath = remote_dir.rstrip("/") + "/" + name
                    lpath = local_dir / name
                    if line.startswith("d"):
                        pull_dir(rpath, lpath)
                    else:
                        try:
                            with open(lpath, "wb") as f:
                                ftp.retrbinary("RETR " + rpath, f.write)
                            files_copied += 1
                        except Exception:
                            pass

            for idx, rdir in enumerate(SAVE_DIRS):
                pct = int((idx / len(SAVE_DIRS)) * 100)
                self.progress.emit(pct, f"Backing up {Path(rdir).name}...")
                pull_dir(rdir, dest_root / Path(rdir).name.lstrip("."))

            ftp.quit()
            self.progress.emit(100, "Backup complete!")
            self.finished_msg.emit(f"Backed up {files_copied} save files to:\n{dest_root}")
        except Exception as e:
            self.finished_msg.emit(f"Backup error: {e}")


class PollWorker(QThread):
    """Non-blocking background USB presence monitor (checks every 1.0s without freezing Qt)."""

    status_changed = pyqtSignal(bool, bool)  # (is_online, just_connected)

    def __init__(self):
        super().__init__()
        self._stop = False

    def stop(self):
        self._stop = True

    def run(self):
        was_online = check_rs97_online(0.30)
        self.status_changed.emit(was_online, False)
        while not self._stop:
            time.sleep(1.0)
            if self._stop:
                break
            now_online = check_rs97_online(0.30)
            just_connected = now_online and not was_online
            if now_online != was_online:
                was_online = now_online
                self.status_changed.emit(now_online, just_connected)


class BacklightWorker(QThread):
    done = pyqtSignal(int)

    def run(self):
        self.done.emit(toggle_backlight_fast())


class StudioLaunchWorker(QThread):
    """Fetches E-Reader+ Studio (tiny static CLI + shared Kokoro TTS assets) from RS-97 Plus on demand and launches it."""

    progress = pyqtSignal(int, str)
    done = pyqtSignal(bool, str)

    def run(self):
        import json as _json
        import urllib.parse as _up
        import urllib.request as _ur

        try:
            self.progress.emit(5, "Checking E-Reader+ Studio on RS-97 Plus...")
            with _ur.urlopen(f"http://{RS97_IP}/api/status", timeout=4) as r:
                st = _json.loads(r.read().decode("utf-8", errors="replace"))
            if not st.get("has_ereader_studio"):
                self.done.emit(
                    False,
                    "E-Reader+ Studio is not staged on the handheld yet.\n\n"
                    "Open E-Reader+ once on your RS-97 Plus (it automatically stages Studio "
                    "to /media/RETROFW/.ereader-plus/studio/), then click this button again.",
                )
                return

            remote_ver = str(st.get("ereader_studio_ver", "1")).strip() or "1"
            cache_dir = Path.home() / ".cache" / "rs97-dock" / "ereader-studio"
            tts_dir = cache_dir / "tts"
            tts_dir.mkdir(parents=True, exist_ok=True)

            bin_name = "ereader-baker-linux-x64"
            bin_path = cache_dir / bin_name
            ver_path = cache_dir / "version.txt"
            local_ver = ver_path.read_text(encoding="utf-8", errors="ignore").strip() if ver_path.is_file() else ""

            needed_files = [
                (bin_name, bin_path),
                ("default_pronunciations.txt", cache_dir / "default_pronunciations.txt"),
                ("tts/nano_edge.ne8", tts_dir / "nano_edge.ne8"),
                ("tts/nano_voices.bin", tts_dir / "nano_voices.bin"),
                ("tts/nano_lex_us.bin", tts_dir / "nano_lex_us.bin"),
                ("tts/nano_lex_gb.bin", tts_dir / "nano_lex_gb.bin"),
            ]

            need_sync = (local_ver != remote_ver) or any(not p.is_file() or p.stat().st_size == 0 for _, p in needed_files)
            if need_sync:
                total_n = len(needed_files)
                for idx, (rel, dst) in enumerate(needed_files, 1):
                    # Skip unchanged TTS files if version only updated the binary
                    if rel.startswith("tts/") and dst.is_file() and dst.stat().st_size > 100000:
                        continue
                    self.progress.emit(int(10 + 85 * (idx - 1) / total_n), f"Fetching E-Reader+ Studio ({idx}/{total_n}): {Path(rel).name}...")
                    url = f"http://{RS97_IP}/api/studio/file?name=" + _up.quote(rel)
                    tmp = dst.with_suffix(dst.suffix + ".tmp")
                    with _ur.urlopen(url, timeout=30) as resp, open(tmp, "wb") as out:
                        while True:
                            chunk = resp.read(65536)
                            if not chunk:
                                break
                            out.write(chunk)
                    os.replace(tmp, dst)
                os.chmod(bin_path, 0o755)
                ver_path.write_text(remote_ver + "\n", encoding="utf-8")

            self.progress.emit(100, "Launching E-Reader+ Studio...")
            subprocess.Popen(
                [str(bin_path), "studio", "--assets", str(tts_dir), "--host", RS97_IP],
                cwd=str(cache_dir),
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                start_new_session=True,
            )
            self.done.emit(True, f"E-Reader+ Studio ({remote_ver}) launched!")
        except Exception as e:
            self.done.emit(False, f"Could not launch E-Reader+ Studio:\n{e}")


class LauncherPopup(QWidget):
    def __init__(self, tray_app: "RS97DockApp"):
        super().__init__()
        self.tray_app = tray_app
        self.setWindowTitle("RS-97 Plus USB Dock")
        self.setWindowIcon(make_handheld_icon(True))
        self.setWindowFlags(self.windowFlags() | Qt.WindowStaysOnTopHint)
        self.setFixedWidth(368)
        self.setStyleSheet(
            """
            QWidget { background: #0f172a; color: #f1f5f9; font-family: Sans, Segoe UI; }
            QLabel#title { font-size: 16px; font-weight: bold; color: #38bdf8; }
            QLabel#status { font-size: 12px; color: #94a3b8; }
            QPushButton {
                background: #1e293b; color: #f8fafc; border: 1px solid #334155;
                border-radius: 8px; padding: 11px 14px; text-align: left; font-size: 13px;
            }
            QPushButton:hover { background: #263548; border-color: #38bdf8; }
            QPushButton#primary {
                background: #0284c7; border-color: #38bdf8; font-weight: bold;
            }
            QPushButton#primary:hover { background: #0369a1; }
            QCheckBox { font-size: 11px; color: #cbd5e1; }
            QProgressBar {
                background: #1e293b; border: 1px solid #334155; border-radius: 4px;
                height: 10px; text-align: center;
            }
            QProgressBar::chunk { background: #22c55e; border-radius: 3px; }
            """
        )

        lay = QVBoxLayout(self)
        lay.setContentsMargins(16, 16, 16, 14)
        lay.setSpacing(8)

        hdr = QLabel("RS-97 Plus USB Dock")
        hdr.setObjectName("title")
        lay.addWidget(hdr)

        self.status_lbl = QLabel("Checking USB connection...")
        self.status_lbl.setObjectName("status")
        lay.addWidget(self.status_lbl)

        line = QFrame()
        line.setFrameShape(QFrame.HLine)
        line.setStyleSheet("color: #334155;")
        lay.addWidget(line)

        btn_video = QPushButton("▶  Play on Big Screen (Live Video Out)")
        btn_video.setObjectName("primary")
        btn_video.clicked.connect(self.tray_app.open_viewer)
        lay.addWidget(btn_video)

        btn_web = QPushButton("🌐  Open Web Portal (http://169.254.1.1)")
        btn_web.clicked.connect(self.tray_app.open_web_portal)
        lay.addWidget(btn_web)

        btn_ftp = QPushButton("📁  Open File Commander (PC ↔ Handheld)")
        btn_ftp.clicked.connect(self.tray_app.open_files)
        lay.addWidget(btn_ftp)

        btn_term = QPushButton("💻  Open Terminal (Root Shell)")
        btn_term.clicked.connect(self.tray_app.open_terminal)
        lay.addWidget(btn_term)

        btn_ai = QPushButton("🤖  Open Pocket AI Terminal (On-Demand)")
        btn_ai.clicked.connect(self.tray_app.open_ai_terminal)
        lay.addWidget(btn_ai)

        self.btn_studio = QPushButton("📖  Open E-Reader+ Studio (Audiobook Baker)")
        self.btn_studio.clicked.connect(self._launch_studio)
        lay.addWidget(self.btn_studio)

        btn_backup = QPushButton("💾  Backup All Game & E-Reader Saves")
        btn_backup.clicked.connect(self._start_backup)
        lay.addWidget(btn_backup)

        self.btn_bl = QPushButton("💡  Toggle Handheld Backlight (On / Off)")
        self.btn_bl.clicked.connect(self._toggle_bl)
        lay.addWidget(self.btn_bl)

        self.pbar = QProgressBar()
        self.pbar.setVisible(False)
        lay.addWidget(self.pbar)

        foot = QHBoxLayout()
        checks = QVBoxLayout()
        checks.setSpacing(4)
        self.chk_auto = QCheckBox("Auto-popup when RS-97 connects")
        self.chk_auto.setChecked(True)
        checks.addWidget(self.chk_auto)
        self.chk_login = QCheckBox("Start automatically on login")
        self.chk_login.setChecked(self._is_autostart_enabled())
        self.chk_login.toggled.connect(self._set_autostart_enabled)
        checks.addWidget(self.chk_login)
        foot.addLayout(checks)
        btn_hide = QPushButton("Hide")
        btn_hide.setFixedWidth(70)
        btn_hide.setStyleSheet("text-align: center; padding: 6px;")
        btn_hide.clicked.connect(self.hide)
        foot.addWidget(btn_hide)
        lay.addLayout(foot)

        self._backup_worker: BackupWorker | None = None
        self._bl_worker: BacklightWorker | None = None
        self._studio_worker: StudioLaunchWorker | None = None

    def _autostart_path(self) -> Path:
        xdg = os.environ.get("XDG_CONFIG_HOME")
        if xdg:
            return Path(xdg) / "autostart" / "rs97-usb-dock.desktop"
        if (Path.home() / ".configtde" / "autostart").is_dir():
            return Path.home() / ".configtde" / "autostart" / "rs97-usb-dock.desktop"
        return Path.home() / ".config" / "autostart" / "rs97-usb-dock.desktop"

    def _is_autostart_enabled(self) -> bool:
        if platform.system() == "Windows":
            return False
        return self._autostart_path().exists()

    def _set_autostart_enabled(self, enabled: bool):
        if platform.system() == "Windows":
            return
        p = self._autostart_path()
        tde_link = Path.home() / ".trinity" / "Autostart" / "rs97-usb-dock.desktop"
        try:
            if enabled:
                p.parent.mkdir(parents=True, exist_ok=True)
                script = Path(__file__).resolve()
                p.write_text(
                    "[Desktop Entry]\n"
                    "Type=Application\n"
                    "Name=RS-97 Plus USB Dock\n"
                    f"Exec={sys.executable} {script}\n"
                    "Icon=input-gaming\n"
                    "Terminal=false\n"
                    "X-GNOME-Autostart-enabled=true\n"
                )
                os.chmod(p, 0o755)
                if tde_link.parent.is_dir():
                    if tde_link.exists() or tde_link.is_symlink():
                        tde_link.unlink()
                    tde_link.symlink_to(p)
            else:
                if p.exists():
                    p.unlink()
                if tde_link.exists() or tde_link.is_symlink():
                    tde_link.unlink()
        except OSError:
            pass

    def set_online_state(self, online: bool):
        if online:
            self.status_lbl.setText(f"🟢 Connected ({RS97_IP}) — Ready")
            self.status_lbl.setStyleSheet("font-size: 12px; color: #4ade80;")
        else:
            self.status_lbl.setText("🔴 Waiting for RS-97 Plus (plug in USB → Charger)")
            self.status_lbl.setStyleSheet("font-size: 12px; color: #f87171;")

    def _toggle_bl(self):
        if self._bl_worker and self._bl_worker.isRunning():
            return
        self._bl_worker = BacklightWorker()
        self._bl_worker.done.connect(self._on_bl_done)
        self._bl_worker.start()

    def _on_bl_done(self, state: int):
        if state == 1:
            self.btn_bl.setText("💡  Handheld Backlight: OFF (Click to Turn ON)")
        elif state == 0:
            self.btn_bl.setText("💡  Handheld Backlight: ON (Click to Turn OFF)")
        else:
            self.status_lbl.setText("⚠️ Could not toggle backlight (check USB connection)")

    def _start_backup(self):
        if self._backup_worker and self._backup_worker.isRunning():
            return
        self.pbar.setVisible(True)
        self.pbar.setValue(0)
        self._backup_worker = BackupWorker()
        self._backup_worker.progress.connect(lambda v, m: (self.pbar.setValue(v), self.status_lbl.setText(m)))
        self._backup_worker.finished_msg.connect(self._backup_done)
        self._backup_worker.start()

    def _backup_done(self, msg: str):
        self.pbar.setVisible(False)
        self.set_online_state(self.tray_app.online)
        QMessageBox.information(self, "RS-97 Plus Backup", msg)

    def _launch_studio(self):
        if self._studio_worker and self._studio_worker.isRunning():
            return
        self.pbar.setVisible(True)
        self.pbar.setValue(0)
        self.btn_studio.setEnabled(False)
        self._studio_worker = StudioLaunchWorker()
        self._studio_worker.progress.connect(lambda v, m: (self.pbar.setValue(v), self.status_lbl.setText(m)))
        self._studio_worker.done.connect(self._studio_done)
        self._studio_worker.start()

    def _studio_done(self, ok: bool, msg: str):
        self.pbar.setVisible(False)
        self.btn_studio.setEnabled(True)
        self.set_online_state(self.tray_app.online)
        if not ok:
            QMessageBox.information(self, "E-Reader+ Studio", msg)

    def closeEvent(self, ev):
        ev.ignore()
        self.hide()


class RS97DockApp:
    def __init__(self, show_now: bool = False, start_viewer: bool = False):
        self.app = QApplication(sys.argv)
        self.app.setQuitOnLastWindowClosed(False)

        self.online = False
        self.viewer: VideoViewerWindow | None = None
        self.files_win: FileBrowserWindow | None = None
        self.popup = LauncherPopup(self)

        self.tray = QSystemTrayIcon(make_handheld_icon(False), self.app)
        self.tray.setToolTip("RS-97 Plus USB Dock — Waiting for handheld")
        menu = QMenu()
        act_show = QAction("Open RS-97 Plus Launcher", menu)
        act_show.triggered.connect(self.show_popup)
        act_vid = QAction("Play on Big Screen (Video Out)", menu)
        act_vid.triggered.connect(self.open_viewer)
        act_ftp = QAction("Open File Commander (PC ↔ Handheld)", menu)
        act_ftp.triggered.connect(self.open_files)
        act_term = QAction("Open Terminal (Root Shell)", menu)
        act_term.triggered.connect(self.open_terminal)
        act_ai = QAction("Open Pocket AI Terminal (On-Demand)", menu)
        act_ai.triggered.connect(self.open_ai_terminal)
        act_studio = QAction("Open E-Reader+ Studio (Audiobook Baker)", menu)
        act_studio.triggered.connect(self.popup._launch_studio)
        act_quit = QAction("Quit", menu)
        act_quit.triggered.connect(self.quit)
        menu.addAction(act_show)
        menu.addAction(act_vid)
        menu.addAction(act_ftp)
        menu.addAction(act_term)
        menu.addAction(act_ai)
        menu.addAction(act_studio)
        menu.addSeparator()
        menu.addAction(act_quit)
        self.tray.setContextMenu(menu)
        self.tray.activated.connect(self._on_tray_click)
        self.tray.show()

        self.poller = PollWorker()
        self.poller.status_changed.connect(self._on_poll_status)
        self.poller.start()

        self._start_local_bridge()

        if start_viewer:
            self.open_viewer()
        elif show_now:
            self.show_popup()

    def _start_local_bridge(self):
        """Loopback-only (127.0.0.1:19797) bridge so http://169.254.1.1 can launch native terminal."""
        dock_app = self

        class BridgeHandler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def _cors(self):
                self.send_header("Access-Control-Allow-Origin", f"http://{RS97_IP}")
                self.send_header("Access-Control-Allow-Methods", "POST, OPTIONS")

            def do_OPTIONS(self):
                self.send_response(204)
                self._cors()
                self.end_headers()

            def do_POST(self):
                if self.path == "/open-terminal":
                    QTimer.singleShot(0, dock_app.open_terminal)
                    self.send_response(200)
                    self._cors()
                    self.end_headers()
                    self.wfile.write(b"OK")
                elif self.path == "/open-ai-terminal":
                    QTimer.singleShot(0, dock_app.open_ai_terminal)
                    self.send_response(200)
                    self._cors()
                    self.end_headers()
                    self.wfile.write(b"OK")
                else:
                    self.send_response(404)
                    self._cors()
                    self.end_headers()

        def serve():
            try:
                srv = HTTPServer(("127.0.0.1", 19797), BridgeHandler)
                srv.serve_forever()
            except OSError:
                pass

        threading.Thread(target=serve, daemon=True).start()

    def _on_tray_click(self, reason):
        if reason in (QSystemTrayIcon.Trigger, QSystemTrayIcon.DoubleClick):
            if self.popup.isVisible():
                self.popup.hide()
            else:
                self.show_popup()

    def show_popup(self):
        self.popup.setWindowState(self.popup.windowState() & ~Qt.WindowMinimized)
        self.popup.showNormal()
        self.popup.raise_()
        self.popup.activateWindow()

    def _on_poll_status(self, online: bool, just_connected: bool):
        self.online = online
        self.popup.set_online_state(online)
        self.tray.setIcon(make_handheld_icon(online))
        self.tray.setToolTip(
            f"RS-97 Plus Connected ({RS97_IP})" if online else "RS-97 Plus USB Dock — Disconnected"
        )
        if just_connected:
            self.tray.showMessage(
                "RS-97 Plus Connected",
                "USB Network ready at 169.254.1.1",
                make_handheld_icon(True),
                2500,
            )
            if self.popup.chk_auto.isChecked():
                self.show_popup()

    def open_viewer(self):
        if self.viewer is not None:
            self.viewer.close()
        self.viewer = VideoViewerWindow()
        self.viewer.show()
        self.viewer.raise_()
        self.viewer.activateWindow()

    def open_web_portal(self):
        url = f"http://{RS97_IP}"
        if platform.system() == "Windows":
            os.startfile(url)  # type: ignore[attr-defined]
        elif platform.system() == "Darwin":
            subprocess.Popen(["open", url])
        else:
            subprocess.Popen(["xdg-open", url])

    def open_files(self):
        if self.files_win is not None:
            self.files_win.close()
        self.files_win = FileBrowserWindow("/media/RETROFW")
        self.files_win.show()
        self.files_win.raise_()
        self.files_win.activateWindow()

    def open_terminal(self):
        term_script = str(Path(__file__).resolve().parent / "rs97_term.py")
        if platform.system() == "Windows":
            if shutil.which("wt"):
                subprocess.Popen(["wt", sys.executable, term_script, RS97_IP])
            else:
                subprocess.Popen(["cmd", "/c", "start", sys.executable, term_script, RS97_IP])
        else:
            for term in ("konsole", "x-terminal-emulator", "xterm", "xfce4-terminal", "gnome-terminal"):
                exe = shutil.which(term)
                if exe:
                    if term == "gnome-terminal":
                        subprocess.Popen([exe, "--", sys.executable, term_script, RS97_IP])
                    else:
                        subprocess.Popen([exe, "-e", sys.executable, term_script, RS97_IP])
                    return

    def open_ai_terminal(self):
        """Pop open a desktop terminal running rs97-ai --stop-on-exit (strictly on-demand!)."""
        ai_cands = [
            Path.home() / "rs97-pocket-llm" / "tools" / "rs97_ai_term.py",
            Path(__file__).resolve().parent / "rs97_ai_term.py",
        ]
        ai_script = next((str(p) for p in ai_cands if p.is_file()), "rs97-ai")
        cmd_args = [sys.executable, ai_script, "--host", RS97_IP, "--stop-on-exit"] if ai_script.endswith(".py") else [ai_script, "--host", RS97_IP, "--stop-on-exit"]
        if platform.system() == "Windows":
            if shutil.which("wt"):
                subprocess.Popen(["wt", *cmd_args])
            else:
                subprocess.Popen(["cmd", "/c", "start", *cmd_args])
        else:
            for term in ("konsole", "x-terminal-emulator", "xterm", "xfce4-terminal", "gnome-terminal"):
                exe = shutil.which(term)
                if exe:
                    if term == "gnome-terminal":
                        subprocess.Popen([exe, "--", *cmd_args])
                    else:
                        subprocess.Popen([exe, "-e", *cmd_args])
                    return

    def quit(self):
        self.poller.stop()
        self.poller.wait(1500)
        if self.viewer is not None:
            self.viewer.close()
        if self.files_win is not None:
            self.files_win.close()
        self.tray.hide()
        self.app.quit()

    def run(self) -> int:
        return self.app.exec_()


def main():
    show_now = "--show" in sys.argv or "--popup" in sys.argv
    start_viewer = "--viewer" in sys.argv
    dock = RS97DockApp(show_now=show_now, start_viewer=start_viewer)
    sys.exit(dock.run())


if __name__ == "__main__":
    main()
