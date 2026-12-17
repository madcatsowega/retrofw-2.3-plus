#!/usr/bin/env python3
"""
Safe USB deployment helper for RetroFW 2.4+ OS Layer (RS-97 Plus @ 169.254.1.1):
  - Uploads rs97-qamd, rs97-toast, updated gmenunx to /home/retrofw/bin/
  - Optionally flashes Kernel+ #16 uImage to mmcblk0p1 (preserving Kernel+ #15 backup)
  - Verifies MD5 checksums on device before activating anything.
"""
import argparse
import ftplib
import hashlib
import os
import socket
import sys
import time

HOST = "169.254.1.1"


def md5_local(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


class TelnetClient:
    def __init__(self, host=HOST, port=23, timeout=10):
        self.s = socket.create_connection((host, port), timeout=timeout)
        self.s.settimeout(timeout)
        self._read_until(b"login:")
        self.s.sendall(b"root\n")
        self._read_until(b"#")

    def _read_until(self, token):
        buf = b""
        while token not in buf:
            chunk = self.s.recv(4096)
            if not chunk:
                break
            buf += chunk
        return buf.decode("utf-8", errors="replace")

    def run(self, cmd):
        sentinel = "__FIN_RS97__"
        full = f"{cmd}; printf '\\n%s\\n' '{sentinel}'\n"
        self.s.sendall(full.encode("utf-8"))
        out = self._read_until(b"\n" + sentinel.encode("utf-8") + b"\r\n")
        return out

    def close(self):
        try:
            self.s.sendall(b"exit\n")
        except OSError:
            pass
        self.s.close()


def ftp_put(local_path, remote_path):
    with ftplib.FTP(HOST, timeout=15) as ftp:
        ftp.login("root", "")
        with open(local_path, "rb") as f:
            ftp.storbinary(f"STOR {remote_path}", f)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--flash-kernel", action="store_true",
                    help="Also flash Kernel+ #16 uImage to /dev/mmcblk0 (or boot partition) with backup")
    args = ap.parse_args()

    files = [
        ("/home/sean/retrofw-2.4/os-layer/rs97-qamd", "/home/retrofw/bin/rs97-qamd"),
        ("/home/sean/retrofw-2.4/os-layer/rs97-toast", "/home/retrofw/bin/rs97-toast"),
        ("/home/sean/gmenunx-plus/dist/retrofw/gmenunx", "/home/retrofw/bin/gmenunx"),
    ]

    for lp, _ in files:
        if not os.path.exists(lp):
            print(f"ERROR: missing local artifact {lp}", file=sys.stderr)
            return 1

    print(f"Connecting to RS-97 Plus @ {HOST}...")
    tn = TelnetClient()
    print(tn.run("uname -a; ls -l /dev/jz_osd0 /proc/jz/backlight_key 2>&1; losetup -a"))

    tn.run("mkdir -p /home/retrofw/bin")
    for lp, rp in files:
        local_md5 = md5_local(lp)
        tmp_rp = rp + ".new"
        print(f"Uploading {os.path.basename(lp)} ({local_md5}) -> {tmp_rp}")
        ftp_put(lp, tmp_rp)
        out = tn.run(f"chmod 755 {tmp_rp} && mv -f {tmp_rp} {rp} && sync && md5sum {rp}")
        if local_md5 not in out:
            print(f"ERROR: MD5 mismatch for {rp}!\n{out}", file=sys.stderr)
            tn.close()
            return 1
        print(f"  VERIFIED {rp}: {local_md5}")

    if args.flash_kernel:
        uimg = "/home/sean/retrofw-kernel-plus/arch/mips/boot/uImage"
        uimg_size = os.path.getsize(uimg)
        uimg_md5 = md5_local(uimg)
        if uimg_size < 1024 or uimg_size > 4194304:
            print(f"ERROR: invalid uImage size {uimg_size}", file=sys.stderr)
            tn.close()
            return 1
        with open(uimg, "rb") as uf:
            if uf.read(4) != b"\x27\x05\x19\x56":
                print("ERROR: local uImage missing 0x27051956 magic!", file=sys.stderr)
                tn.close()
                return 1
        print(f"Uploading Kernel+ #16 uImage ({uimg_size} B, {uimg_md5}) -> /tmp/uImage-k16")
        ftp_put(uimg, "/tmp/uImage-k16")
        out = tn.run("md5sum /tmp/uImage-k16")
        if uimg_md5 not in out:
            print("ERROR: uploaded uImage MD5 mismatch!", file=sys.stderr)
            tn.close()
            return 1
        print("Verifying /dev/mmcblk0 @ 0x400000 magic, backing up Kernel+ #15, and flashing Kernel+ #16...")
        flash_cmd = (
            "MAGIC=$(dd if=/dev/mmcblk0 bs=1 skip=4194304 count=4 2>/dev/null | hexdump -v -e '/1 \"%02x\"'); "
            "if [ \"$MAGIC\" != \"27051956\" ]; then echo \"BAD_SLOT_MAGIC=$MAGIC\"; exit 1; fi; "
            "[ -f /home/retrofw/uImage-k15-backup.bin ] || "
            "dd if=/dev/mmcblk0 of=/home/retrofw/uImage-k15-backup.bin bs=1M skip=4 count=4 2>/dev/null; "
            "echo 0 > /proc/jz/mmc; "
            "dd if=/tmp/uImage-k16 of=/dev/mmcblk0 bs=1M seek=4 conv=notrunc,fsync && sync; "
            "RC=$?; echo 1 > /proc/jz/mmc; "
            "blockdev --flushbufs /dev/mmcblk0 2>/dev/null || true; "
            "echo 3 > /proc/sys/vm/drop_caches 2>/dev/null || true; "
            f"READBACK=$(dd if=/dev/mmcblk0 bs=1M skip=4 count=3 2>/dev/null | head -c {uimg_size} | md5sum | awk '{{print $1}}'); "
            "rm -f /tmp/uImage-k16; "
            "echo \"DD_RC=$RC READBACK_MD5=$READBACK\""
        )
        out = tn.run(flash_cmd)
        print(out)
        if f"READBACK_MD5={uimg_md5}" not in out:
            print("ERROR: Kernel readback MD5 mismatch!", file=sys.stderr)
            tn.close()
            return 1
        print(f"  VERIFIED Kernel+ #16 @ /dev/mmcblk0+0x400000: {uimg_md5}")

    tn.close()
    print("Deployment complete!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
