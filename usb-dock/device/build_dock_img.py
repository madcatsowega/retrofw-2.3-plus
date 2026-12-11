#!/usr/bin/env python3
"""
build_dock_img.py — Builds a 100% standards-compliant read-only MBR + FAT16 image (RS97-DOCK)
with VFAT Long File Names (LFN) so BOTH Windows 10/11 File Explorer and Linux udisks2
auto-mount it cleanly as a removable read-only USB drive. No root / mount required.
"""

import math
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

OUT_IMG = Path("/home/sean/rs97-usb-dock/device/rs97_dock.img")

FILES = [
    ("Open-RS97-Web-Portal.html", Path("/home/sean/rs97-usb-dock/device/Open-RS97-Web-Portal.html")),
    ("rs97-dock.exe",             Path("/home/sean/rs97-usb-dock/host/rs97-dock.exe")),
    ("RS97-Dock-Linux.sh",        Path("/home/sean/rs97-usb-dock/host/RS97-Dock-Linux.sh")),
    ("README.txt",                Path("/home/sean/rs97-usb-dock/device/README-DOCK.txt")),
]


def short_name_83(long_name: str, idx: int) -> bytes:
    stem, ext = os.path.splitext(long_name)
    ext = ext.lstrip(".").upper()
    clean_ext = "".join(c for c in ext if c.isalnum())[:3].ljust(3)
    clean_stem = "".join(c for c in stem.upper() if c.isalnum() or c in "_-")
    if len(clean_stem) <= 8 and stem.upper() == clean_stem and "." not in stem:
        s8 = clean_stem.ljust(8)
    else:
        tag = f"~{idx}"
        s8 = (clean_stem[: 8 - len(tag)] + tag).ljust(8)
    return (s8 + clean_ext).encode("ascii")


def lfn_checksum(s83: bytes) -> int:
    s = 0
    for b in s83:
        s = (((s & 1) << 7) + (s >> 1) + b) & 0xFF
    return s


def make_lfn_entries(long_name: str, s83: bytes) -> bytes:
    chk = lfn_checksum(s83)
    u16 = [ord(c) for c in long_name] + [0x0000]
    while len(u16) % 13 != 0:
        u16.append(0xFFFF)
    n = len(u16) // 13
    out = bytearray()
    for seq in range(n, 0, -1):
        chunk = u16[(seq - 1) * 13 : seq * 13]
        ord_byte = seq | (0x40 if seq == n else 0x00)
        entry = bytearray(32)
        entry[0] = ord_byte
        struct.pack_into("<5H", entry, 1, *chunk[0:5])
        entry[11] = 0x0F  # ATTR_LONG_NAME
        entry[12] = 0x00
        entry[13] = chk
        struct.pack_into("<6H", entry, 14, *chunk[5:11])
        struct.pack_into("<H", entry, 26, 0)
        struct.pack_into("<2H", entry, 28, *chunk[11:13])
        out.extend(entry)
    return bytes(out)


def build():
    # 2.5 MB disk = 5120 sectors of 512 bytes:
    #   LBA 0      : Standard MBR Partition Table (1 primary FAT16 partition, type 0x06)
    #   LBA 32..5119 (5088 sectors = 2.48 MiB): Pure FAT16 (~5015 clusters >= 4085 FAT16 min!)
    bps = 512
    disk_sectors = 5120
    part_lba = 32
    part_sectors = disk_sectors - part_lba  # 5088

    reserved = 1
    num_fats = 2
    root_entries = 512
    root_sectors = (root_entries * 32) // bps  # 32
    fat_sectors = 20                           # 20 * 512 / 2 = 5120 FAT16 entries
    data_start = reserved + num_fats * fat_sectors + root_sectors  # 73

    disk = bytearray(disk_sectors * bps)

    # ===== LBA 0: Standard MBR =====
    struct.pack_into("<I", disk, 440, 0x9760D0C2)  # Disk signature
    # Partition 1 entry at offset 446 (16 bytes)
    disk[446] = 0x00            # Non-bootable
    disk[447:450] = b"\x01\x01\x00"  # Start CHS (head=1, sec=1, cyl=0 -> LBA 32)
    disk[450] = 0x06            # FAT16B (>32MB / standard Windows FAT16 type)
    disk[451:454] = b"\x3F\x20\x02"  # End CHS
    struct.pack_into("<I", disk, 454, part_lba)
    struct.pack_into("<I", disk, 458, part_sectors)
    disk[510:512] = b"\x55\xAA"

    # ===== Partition 1 (FAT16 volume starting at LBA 32) =====
    vol_img = bytearray(part_sectors * bps)
    vol_img[0:3] = b"\xEB\x3C\x90"
    vol_img[3:11] = b"MSDOS5.0"
    struct.pack_into("<H", vol_img, 11, bps)
    vol_img[13] = 1  # sectors per cluster
    struct.pack_into("<H", vol_img, 14, reserved)
    vol_img[16] = num_fats
    struct.pack_into("<H", vol_img, 17, root_entries)
    struct.pack_into("<H", vol_img, 19, part_sectors)
    vol_img[21] = 0xF8
    struct.pack_into("<H", vol_img, 22, fat_sectors)
    struct.pack_into("<H", vol_img, 24, 32)       # sectors/track
    struct.pack_into("<H", vol_img, 26, 64)       # heads
    struct.pack_into("<I", vol_img, 28, part_lba) # hidden sectors = partition LBA!
    struct.pack_into("<I", vol_img, 32, 0)
    vol_img[36] = 0x80
    vol_img[38] = 0x29
    struct.pack_into("<I", vol_img, 39, 0x9760D0C2)
    vol_img[43:54] = b"RS97-DOCK  "
    vol_img[54:62] = b"FAT16   "
    vol_img[510:512] = b"\x55\xAA"

    fat = [0] * (fat_sectors * bps // 2)
    fat[0] = 0xFFF8
    fat[1] = 0xFFFF

    root = bytearray()
    vol_ent = bytearray(32)
    vol_ent[0:11] = b"RS97-DOCK  "
    vol_ent[11] = 0x08  # ATTR_VOLUME_ID
    root.extend(vol_ent)

    next_cluster = 2
    for idx, (fname, fpath) in enumerate(FILES, start=1):
        data = fpath.read_bytes()
        n_clust = max(1, math.ceil(len(data) / bps))
        start_c = next_cluster
        for c in range(n_clust):
            cur = start_c + c
            fat[cur] = 0xFFFF if c == n_clust - 1 else (cur + 1)
            sec = data_start + (cur - 2)
            chunk = data[c * bps : (c + 1) * bps]
            vol_img[sec * bps : sec * bps + len(chunk)] = chunk
        next_cluster += n_clust

        s83 = short_name_83(fname, idx)
        root.extend(make_lfn_entries(fname, s83))
        ent = bytearray(32)
        ent[0:11] = s83
        ent[11] = 0x21  # ARCHIVE | READ_ONLY
        struct.pack_into("<H", ent, 22, (12 << 11))
        struct.pack_into("<H", ent, 24, ((2026 - 1980) << 9) | (12 << 5) | 10)
        struct.pack_into("<H", ent, 26, start_c)
        struct.pack_into("<I", ent, 28, len(data))
        root.extend(ent)

    fat_bytes = struct.pack(f"<{len(fat)}H", *fat)
    for fi in range(num_fats):
        off = (reserved + fi * fat_sectors) * bps
        vol_img[off : off + len(fat_bytes)] = fat_bytes

    root_off = (reserved + num_fats * fat_sectors) * bps
    vol_img[root_off : root_off + len(root)] = root

    # Copy partition into disk image at LBA 32
    disk[part_lba * bps : (part_lba + part_sectors) * bps] = vol_img
    OUT_IMG.write_bytes(disk)
    print(f"Built MBR+FAT16 {OUT_IMG} ({len(disk)} bytes, {next_cluster - 2} clusters used / {part_sectors - data_start} total)")

    # Verify FAT16 partition cleanliness via fsck.vfat on extracted partition
    with tempfile.NamedTemporaryFile(suffix=".fat") as tf:
        tf.write(vol_img)
        tf.flush()
        rc = subprocess.run(["/sbin/fsck.vfat", "-n", tf.name], capture_output=True, text=True)
        print("fsck.vfat:", rc.stdout.strip(), rc.stderr.strip(), "RC=", rc.returncode)
        if rc.returncode != 0:
            sys.exit(rc.returncode)


if __name__ == "__main__":
    build()
