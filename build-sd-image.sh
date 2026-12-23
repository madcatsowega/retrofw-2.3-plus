#!/usr/bin/env bash
set -euo pipefail

BASE="/home/sean/retrofw-2.4"
MININIT="$BASE/boot-assets/mininit-syspart"
ROOTFS="$BASE/rootfs-2.4.squashfs"
DIST="$BASE/release"
MTOOLS_BIN="/home/sean/retrofw-dev/sdk-2.3/bin"

BOOT_Y030_CL3="$BASE/boot-assets/rs97plus-boot-4m.bin"
BOOT_Y030_CL6="$BASE/boot-assets/rs97plus-boot-4m-cl6.bin"
BOOT_LKWY_CL6="$BASE/boot-assets/lkwy030a01-boot-4m-cl6.bin"

UIMAGE_Y030="/home/sean/retrofw-kernel-plus/arch/mips/boot/uImage"
UIMAGE_LKWY="$BASE/boot-assets/uImage-k17-lkwy030a01"

export PATH="$MTOOLS_BIN:/sbin:/usr/sbin:$PATH"

for f in "$MININIT" "$ROOTFS" "$BOOT_Y030_CL3" "$BOOT_Y030_CL6" "$UIMAGE_Y030"; do
    if [ ! -f "$f" ]; then
        echo "ERROR: missing required file: $f" >&2
        exit 1
    fi
done

mkdir -p "$DIST"
rm -f "$DIST"/RetroFW-2.3+-*.img "$DIST"/RetroFW-2.3+-*.img.xz "$DIST"/RetroFW-2.3+-*.zip "$DIST"/.boot_p1.vfat "$DIST/SHA256SUMS.txt"

ROOTFS_MD5=$(md5sum "$ROOTFS" | awk '{print $1}')

build_sd_img() {
    local label="$1"
    local boot4m="$2"
    local uimage="$3"
    local out_base="$4"
    local img="$DIST/${out_base}.img"
    local img_xz="$DIST/${out_base}.img.xz"
    local p1_img="$DIST/.boot_p1.vfat"

    echo ""
    echo "================================================================"
    echo "Building $out_base ($label)"
    echo "================================================================"
    # Official RetroFW sector geometry:
    #   Sectors     0..8191   (0..4 MiB)   : MBR + SPL + U-Boot + RetroFW splash
    #   Sectors  8192..16383  (4..8 MiB)   : Kernel+ #17 uImage (max 3 MiB U-Boot window)
    #   Sectors 16384..278527 (8..136 MiB) : Partition 1 (128 MiB FAT32 'rootfs')
    # On first boot, /boot/.prsz + /boot/.defl automatically append:
    #   Partition 2 (start=278528, size=128 MiB, Linux swap)
    #   Partition 3 (start=540672, remaining card, FAT32 'RETROFW')
    truncate -s $((278528 * 512)) "$img"

    dd if="$boot4m" of="$img" bs=512 count=8192 conv=notrunc status=none
    local uimage_size
    uimage_size=$(stat -c%s "$uimage")
    if [ "$uimage_size" -gt $((3 * 1024 * 1024)) ]; then
        echo "ERROR: uImage ($uimage_size bytes) exceeds 3 MiB U-Boot read window!" >&2
        exit 1
    fi
    dd if="$uimage" of="$img" bs=512 seek=8192 conv=notrunc status=none

    python3 - "$img" << 'PYEOF'
import struct, sys
img_path = sys.argv[1]
with open(img_path, "r+b") as f:
    mbr = bytearray(f.read(512))
    # Preserve bytes 0..445 (boot code + disk signature), write clean single FAT32 LBA p1
    p1 = struct.pack("<B3sB3sII", 0x80, b"\xfe\xff\xff", 0x0c, b"\xfe\xff\xff", 16384, 262144)
    mbr[446:462] = p1
    mbr[462:510] = b"\x00" * 48
    mbr[510:512] = b"\x55\xaa"
    f.seek(0)
    f.write(mbr)
PYEOF

    rm -f "$p1_img"
    truncate -s $((262144 * 512)) "$p1_img"
    mkfs.vfat -F 32 -n "rootfs" "$p1_img" >/dev/null

    mmd -i "$p1_img" ::/dev ::/root
    mcopy -i "$p1_img" "$MININIT" ::/mininit-syspart
    mcopy -i "$p1_img" "$ROOTFS" ::/rootfs.squashfs

    local tmp_empty
    tmp_empty=$(mktemp)
    mcopy -i "$p1_img" "$tmp_empty" ::/.prsz
    mcopy -i "$p1_img" "$tmp_empty" ::/.defl
    rm -f "$tmp_empty"

    dd if="$p1_img" of="$img" bs=512 seek=16384 conv=notrunc status=none
    rm -f "$p1_img"

    # Byte-for-byte verification of bootloader, kernel, and rootfs inside .img
    local uimage_md5 img_uimage_md5 img_rootfs_md5
    uimage_md5=$(md5sum "$uimage" | awk '{print $1}')
    img_uimage_md5=$(dd if="$img" bs=1 skip=$((8192 * 512)) count="$uimage_size" status=none | md5sum | awk '{print $1}')
    echo "  uImage MD5 expected: $uimage_md5"
    echo "  uImage MD5 in .img : $img_uimage_md5"
    [ "$uimage_md5" = "$img_uimage_md5" ] || { echo "ERROR: uImage MD5 mismatch!" >&2; exit 1; }

    img_rootfs_md5=$(mcopy -i "$img@@$((16384 * 512))" ::/rootfs.squashfs - | md5sum | awk '{print $1}')
    echo "  rootfs MD5 expected: $ROOTFS_MD5"
    echo "  rootfs MD5 in .img : $img_rootfs_md5"
    [ "$ROOTFS_MD5" = "$img_rootfs_md5" ] || { echo "ERROR: rootfs MD5 mismatch!" >&2; exit 1; }

    echo "  Compressing $img_xz (xz -9 -T0)..."
    xz -9 -T0 -k "$img"
    rm -f "$img"
}

build_upgrade_zip() {
    local label="$1"
    local uimage="$2"
    local out_zip="$DIST/${3}.zip"

    echo "=== Packaging $out_zip ($label) ==="
    local stage
    stage=$(mktemp -d)
    cp -f "$uimage" "$stage/uImage"
    cp -f "$ROOTFS" "$stage/rootfs.squashfs"
    cat << EOF > "$stage/UPGRADE.txt"
RetroFW 2.3+ In-Place Upgrade Pack ($label)
===========================================================================

Upgrades an existing RetroFW 2.3 SD card ($label) to RetroFW 2.3+ (Kernel+ #17,
Hardware Dual-OSD Quick Access Menu, 0% CPU IPU Filter, Instant Resume, USB Dock
v8.2, Vivante GC200, and 330 MHz AUX) WITHOUT wiping ROMs, saves, or apps!

Option A — From a PC (SD card reader):
  1. Back up your existing /boot/rootfs.squashfs first!
  2. Copy rootfs.squashfs onto the 'rootfs' (FAT32 boot) partition, replacing
     the existing rootfs.squashfs.
  3. Flash uImage to raw offset 4 MiB (sector 8192) of the SD card:
       sudo dd if=uImage of=/dev/sdX bs=512 seek=8192 conv=fsync
     (Verify /dev/sdX is your RS-97 SD card before running dd!)

Option B — Live over USB Network (Telnet/FTP/SSH to 169.254.1.1):
  1. Back up stock files:
       cp /boot/rootfs.squashfs /home/retrofw/rootfs.squashfs.bak
       dd if=/dev/mmcblk0 bs=512 skip=8192 count=6144 of=/home/retrofw/uImage.bak
  2. Upload uImage and rootfs.squashfs via FTP/SCP.
  3. Flash Kernel+ #17 (unlocking boot-sector guard temporarily):
       echo 0 > /proc/jz/mmc
       dd if=uImage of=/dev/mmcblk0 bs=512 seek=8192 conv=fsync
       sync
       echo 1 > /proc/jz/mmc
  4. Atomically replace /boot/rootfs.squashfs (after verifying MD5) and reboot.
EOF
    (cd "$stage" && sha256sum uImage rootfs.squashfs > SHA256SUMS.txt && zip -q -9 "$out_zip" uImage rootfs.squashfs UPGRADE.txt SHA256SUMS.txt)
    rm -rf "$stage"
}

# 1. RS-97 Plus / Y030XX067A IPS (CL3 + CL6 + Upgrade ZIP)
build_sd_img "RS-97 Plus / Y030XX067A IPS / hwvariant=5b / CL3" "$BOOT_Y030_CL3" "$UIMAGE_Y030" "RetroFW-2.3+-RS97Plus"
build_sd_img "RS-97 Plus & V3.0 IPS / Y030XX067A / hwvariant=5b / CL6" "$BOOT_Y030_CL6" "$UIMAGE_Y030" "RetroFW-2.3+-RS97Plus-CL6"
build_upgrade_zip "RS-97 Plus & V3.0 IPS / Y030XX067A / hwvariant=5b" "$UIMAGE_Y030" "RetroFW-2.3+-RS97Plus-Upgrade"

# 2. RS-97 V3.0 / LKWY030A01 (CL6 + Upgrade ZIP)
if [ -f "$BOOT_LKWY_CL6" ] && [ -f "$UIMAGE_LKWY" ]; then
    build_sd_img "RS-97 V3.0 / LKWY030A01 / hwvariant=3b / CL6" "$BOOT_LKWY_CL6" "$UIMAGE_LKWY" "RetroFW-2.3+-RS97V3-LKWY030A01-CL6"
    build_upgrade_zip "RS-97 V3.0 / LKWY030A01 / hwvariant=3b" "$UIMAGE_LKWY" "RetroFW-2.3+-RS97V3-LKWY030A01-Upgrade"
fi

echo ""
echo "=== Generating Release SHA256SUMS.txt ==="
(cd "$DIST" && sha256sum RetroFW-2.3+-*.img.xz RetroFW-2.3+-*.zip > SHA256SUMS.txt)
ls -lh "$DIST"
cat "$DIST/SHA256SUMS.txt"
