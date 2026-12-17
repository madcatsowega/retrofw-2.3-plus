#!/usr/bin/env bash
set -euo pipefail

BASE="/home/sean/retrofw-2.4"
STOCK="$BASE/rootfs-2.3-stock.squashfs"
ROOT="$BASE/rootfs-2.4-build"
OUT="$BASE/rootfs-2.4.squashfs"

echo "=== 1. Extracting stock RetroFW 2.3 rootfs ==="
rm -rf "$ROOT" "$OUT"
unsquashfs -d "$ROOT" "$STOCK" >/dev/null

echo "=== 2. Installing MXU-accelerated libSDL-1.2.so.0.11.4 & Native SDL 2.30.11 ==="
cp -f "$BASE/staging/usr/lib/libSDL-1.2.so.0.11.4" "$ROOT/usr/lib/libSDL-1.2.so.0.11.4"
chmod 755 "$ROOT/usr/lib/libSDL-1.2.so.0.11.4"
ln -sf libSDL-1.2.so.0.11.4 "$ROOT/usr/lib/libSDL-1.2.so.0"
ln -sf libSDL-1.2.so.0.11.4 "$ROOT/usr/lib/libSDL.so"

rm -f "$ROOT/usr/lib/libSDL2-2.0.so.0.16.0"
cp -f "$BASE/staging/usr/lib/libSDL2-2.0.so.0.3000.11" "$ROOT/usr/lib/libSDL2-2.0.so.0.3000.11"
chmod 755 "$ROOT/usr/lib/libSDL2-2.0.so.0.3000.11"
ln -sf libSDL2-2.0.so.0.3000.11 "$ROOT/usr/lib/libSDL2-2.0.so.0"
ln -sf libSDL2-2.0.so.0.3000.11 "$ROOT/usr/lib/libSDL2.so"

echo "=== 3. Installing dropbear 2025.87 (SSH/SCP/dbclient) via inetd ==="
cp -f "$BASE/staging/usr/sbin/dropbearmulti" "$ROOT/usr/sbin/dropbearmulti"
chmod 755 "$ROOT/usr/sbin/dropbearmulti"
ln -sf dropbearmulti "$ROOT/usr/sbin/dropbear"
ln -sf ../sbin/dropbearmulti "$ROOT/usr/bin/ssh"
ln -sf ../sbin/dropbearmulti "$ROOT/usr/bin/scp"
ln -sf ../sbin/dropbearmulti "$ROOT/usr/bin/dropbearkey"
cat << 'EOF' > "$ROOT/etc/inetd.conf"
telnet stream tcp nowait root /usr/sbin/telnetd telnetd -i
ftp stream tcp nowait root /usr/sbin/ftpd ftpd -w /
ssh stream tcp nowait root /usr/sbin/dropbear dropbear -i -B -R -r /home/retrofw/.dropbear_ed25519_key
EOF

echo "=== 4. Baking GMenuNX+ Modern, libperfhud.so, 4 Minimal skins & st Terminal ==="
cp -f /home/sean/gmenunx-plus/dist/retrofw/gmenunx "$ROOT/usr/bin/gmenunx"
chmod 755 "$ROOT/usr/bin/gmenunx"
cp -f /home/sean/gmenunx-plus/dist/retrofw/libperfhud.so "$ROOT/usr/lib/libperfhud.so"
chmod 755 "$ROOT/usr/lib/libperfhud.so"
ln -sf /usr/lib/libperfhud.so "$ROOT/usr/share/gmenunx/libperfhud.so"

for skin in MidnightMinimal AmberMinimal CrimsonMinimal EmeraldMinimal; do
    rm -rf "$ROOT/usr/share/gmenunx/skins/$skin"
    cp -a "/home/sean/gmenunx-plus/assets/skins/$skin" "$ROOT/usr/share/gmenunx/skins/$skin"
done
# Update Recents icon to clock in Default skin too
cp -f /home/sean/gmenunx-plus/assets/skins/Default/sections/recents.png \
      "$ROOT/usr/share/gmenunx/skins/Default/sections/recents.png"

if [ -x /home/sean/retrofw-emulators/rs97_st-sdl/st ]; then
    cp -f /home/sean/retrofw-emulators/rs97_st-sdl/st "$ROOT/usr/bin/st"
    chmod 755 "$ROOT/usr/bin/st"
fi
if [ -f /home/sean/retrofw-emulators/rs97_st-sdl/st.opk ]; then
    mkdir -p "$ROOT/usr/share/retrofw-plus"
    cp -f /home/sean/retrofw-emulators/rs97_st-sdl/st.opk "$ROOT/usr/share/retrofw-plus/st.opk"
fi

echo "=== 5. Baking Kernel+ #15 matching .ko modules (+ CDC-NCM g_ether, Vivante GC200 & JZ4760B AUX) ==="
MODSRC="/home/sean/retrofw-kernel-plus/modules-out/lib/modules/2.6.31.3"
if [ -d "$MODSRC" ]; then
    rm -rf "$ROOT/lib/modules/2.6.31.3"
    mkdir -p "$ROOT/lib/modules"
    cp -a "$MODSRC" "$ROOT/lib/modules/2.6.31.3"
fi
if [ -f /home/sean/retrofw-kernel-plus/drivers/usb/gadget/g_ether.ko ]; then
    mkdir -p "$ROOT/lib/modules/2.6.31.3/kernel/drivers/usb/gadget"
    cp -f /home/sean/retrofw-kernel-plus/drivers/usb/gadget/g_ether.ko \
          "$ROOT/lib/modules/2.6.31.3/kernel/drivers/usb/gadget/g_ether.ko"
    chmod 644 "$ROOT/lib/modules/2.6.31.3/kernel/drivers/usb/gadget/g_ether.ko"
fi
if [ -f /home/sean/retrofw-gc200/kmod/gc200.ko ]; then
    mkdir -p "$ROOT/lib/modules/2.6.31.3/kernel/drivers/gpu"
    cp -f /home/sean/retrofw-gc200/kmod/gc200.ko "$ROOT/lib/modules/2.6.31.3/kernel/drivers/gpu/gc200.ko"
    chmod 644 "$ROOT/lib/modules/2.6.31.3/kernel/drivers/gpu/gc200.ko"
    if [ -f "$ROOT/lib/modules/2.6.31.3/modules.dep" ] && ! grep -q "gc200.ko" "$ROOT/lib/modules/2.6.31.3/modules.dep"; then
        echo "kernel/drivers/gpu/gc200.ko:" >> "$ROOT/lib/modules/2.6.31.3/modules.dep"
    fi
fi
if [ -f /home/sean/retrofw-aux/kmod/jz_aux.ko ]; then
    mkdir -p "$ROOT/lib/modules/2.6.31.3/kernel/drivers/misc"
    cp -f /home/sean/retrofw-aux/kmod/jz_aux.ko "$ROOT/lib/modules/2.6.31.3/kernel/drivers/misc/jz_aux.ko"
    chmod 644 "$ROOT/lib/modules/2.6.31.3/kernel/drivers/misc/jz_aux.ko"
    if [ -f "$ROOT/lib/modules/2.6.31.3/modules.dep" ] && ! grep -q "jz_aux.ko" "$ROOT/lib/modules/2.6.31.3/modules.dep"; then
        echo "kernel/drivers/misc/jz_aux.ko:" >> "$ROOT/lib/modules/2.6.31.3/modules.dep"
    fi
fi

echo "=== 5b. Baking RS-97 Plus USB Dock & OS Layer (rs97-qamd, rs97-toast, rs97_streamd, Web Portal, RS97-DOCK image & usb0 udev rule) ==="
OSLAYER="/home/sean/retrofw-2.4/os-layer"
if [ -x "$OSLAYER/rs97-qamd" ]; then
    cp -f "$OSLAYER/rs97-qamd" "$ROOT/usr/bin/rs97-qamd"
    chmod 755 "$ROOT/usr/bin/rs97-qamd"
fi
if [ -x "$OSLAYER/rs97-toast" ]; then
    cp -f "$OSLAYER/rs97-toast" "$ROOT/usr/bin/rs97-toast"
    chmod 755 "$ROOT/usr/bin/rs97-toast"
fi
DOCKSRC="/home/sean/rs97-usb-dock"
if [ -x "$DOCKSRC/device/rs97_streamd" ]; then
    cp -f "$DOCKSRC/device/rs97_streamd" "$ROOT/usr/bin/rs97_streamd"
    chmod 755 "$ROOT/usr/bin/rs97_streamd"
fi
mkdir -p "$ROOT/usr/share/retrofw-plus/dock"
[ -f "$DOCKSRC/device/web_portal.html" ]   && cp -f "$DOCKSRC/device/web_portal.html"   "$ROOT/usr/share/retrofw-plus/dock/index.html"
[ -f "$DOCKSRC/host/rs97-dock.exe" ]       && cp -f "$DOCKSRC/host/rs97-dock.exe"       "$ROOT/usr/share/retrofw-plus/dock/rs97-dock.exe"
[ -f "$DOCKSRC/host/RS97-Dock-Linux.sh" ]  && cp -f "$DOCKSRC/host/RS97-Dock-Linux.sh"  "$ROOT/usr/share/retrofw-plus/dock/RS97-Dock-Linux.sh" && chmod 755 "$ROOT/usr/share/retrofw-plus/dock/RS97-Dock-Linux.sh"
[ -f "$DOCKSRC/device/rs97_dock.img" ]     && cp -f "$DOCKSRC/device/rs97_dock.img"     "$ROOT/usr/share/retrofw-plus/dock/rs97_dock.img"

# Ensure Storage <-> Charger switches always bring usb0 + dnsmasq cleanly back up
cat << 'EOF' > "$ROOT/etc/udev/rules.d/98-usb0-up.rules"
SUBSYSTEM=="net", KERNEL=="usb0", ACTION=="add", RUN+="/bin/sh -c 'ifconfig usb0 169.254.1.1 netmask 255.255.255.0 up; route add default gw 169.254.1.2 2>/dev/null; killall dnsmasq 2>/dev/null; /usr/sbin/dnsmasq'"
EOF

echo "=== 6. Optimizing cold-boot init scripts & runtime tuning ==="
# Fast S05retrofw-plus: I/O scheduler, mmap_min_addr=0 (PCSX4All+), and async LZO ramzswap0 + SD swap
cat << 'EOF' > "$ROOT/etc/init.d/S05retrofw-plus"
#!/bin/sh
case "$1" in
    start)
        for dev in /sys/block/mmcblk*; do
            [ -w "$dev/queue/scheduler" ] && echo noop > "$dev/queue/scheduler" 2>/dev/null
            [ -w "$dev/queue/read_ahead_kb" ] && echo 256 > "$dev/queue/read_ahead_kb" 2>/dev/null
        done
        [ -w /proc/sys/vm/mmap_min_addr ] && echo 0 > /proc/sys/vm/mmap_min_addr 2>/dev/null
        [ -w /proc/sys/vm/swappiness ] && echo 60 > /proc/sys/vm/swappiness 2>/dev/null
        # Stage read-only RS97-DOCK virtual drive image in tmpfs (safe for Storage mode unmount)
        if [ ! -f /tmp/rs97_dock.img ]; then
            if [ -f /media/RETROFW/lib/rs97_dock.img ]; then
                cp /media/RETROFW/lib/rs97_dock.img /tmp/rs97_dock.img 2>/dev/null
            elif [ -f /usr/share/retrofw-plus/dock/rs97_dock.img ]; then
                cp /usr/share/retrofw-plus/dock/rs97_dock.img /tmp/rs97_dock.img 2>/dev/null
            fi
        fi
        # Activate LZO compressed RAM swap (prio 100) + SD swap + GC200 2D GPU + JZ4760B AUX core + USB Dock daemon + SSH host key in background
        (
            if [ -f /lib/modules/2.6.31.3/kernel/drivers/gpu/gc200.ko ] && [ ! -c /dev/gc200 ]; then
                insmod /lib/modules/2.6.31.3/kernel/drivers/gpu/gc200.ko >/dev/null 2>&1
            fi
            if [ -f /lib/modules/2.6.31.3/kernel/drivers/misc/jz_aux.ko ] && [ ! -c /dev/jz_aux ]; then
                insmod /lib/modules/2.6.31.3/kernel/drivers/misc/jz_aux.ko >/dev/null 2>&1
            fi
            if [ -c /dev/jz_osd0 ] && ! pidof rs97-qamd >/dev/null 2>&1; then
                if [ -x /home/retrofw/bin/rs97-qamd ]; then
                    /home/retrofw/bin/rs97-qamd </dev/null >/dev/null 2>&1 &
                elif [ -x /usr/bin/rs97-qamd ]; then
                    /usr/bin/rs97-qamd </dev/null >/dev/null 2>&1 &
                fi
            fi
            if ! pidof rs97_streamd >/dev/null 2>&1; then
                if [ -x /home/retrofw/bin/rs97_streamd ]; then
                    /home/retrofw/bin/rs97_streamd </dev/null >/dev/null 2>&1 &
                elif [ -x /usr/bin/rs97_streamd ]; then
                    /usr/bin/rs97_streamd </dev/null >/dev/null 2>&1 &
                fi
            fi
            if [ -b /dev/ramzswap0 ] && ! grep -q ramzswap0 /proc/swaps 2>/dev/null; then
                mkswap /dev/ramzswap0 >/dev/null 2>&1 && swapon -p 100 /dev/ramzswap0 2>/dev/null
            fi
            /sbin/swapon -a 2>/dev/null
            if [ -d /home/retrofw ] && [ ! -f /home/retrofw/.dropbear_ed25519_key ] && [ -x /usr/bin/dropbearkey ]; then
                /usr/bin/dropbearkey -t ed25519 -f /home/retrofw/.dropbear_ed25519_key >/dev/null 2>&1
            fi
            if [ -d /home/retrofw ] && [ ! -f /home/retrofw/.retrofw-plus-init ] && [ -f /usr/share/retrofw-plus/st.opk ]; then
                mkdir -p /home/retrofw/apps 2>/dev/null
                [ -f /home/retrofw/apps/st.opk ] || cp /usr/share/retrofw-plus/st.opk /home/retrofw/apps/st.opk 2>/dev/null
                touch /home/retrofw/.retrofw-plus-init 2>/dev/null
            fi
        ) &
        ;;
esac
exit 0
EOF
chmod 755 "$ROOT/etc/init.d/S05retrofw-plus"

# Fast S10udev: start udevd without blocking 1.2s on 200+ non-block sysfs devices
cat << 'EOF' > "$ROOT/etc/init.d/S10udev"
#!/bin/sh
UDEV_CONFIG=/etc/udev/udev.conf
test -r $UDEV_CONFIG || exit 6
. $UDEV_CONFIG

case "$1" in
    start)
        [ -e /proc/sys/kernel/hotplug ] && printf '\000\000\000\000' > /proc/sys/kernel/hotplug
        /sbin/udevd -d || exit 1
        ;;
    stop)
        udevadm control --stop-exec-queue
        killall udevd
        ;;
    *)
        exit 1
        ;;
esac
exit 0
EOF
chmod 755 "$ROOT/etc/init.d/S10udev"

# Skip swap partitions in 99-media-automount.rules (prevents 3s exfat/udf probe stall & empty /media/mmcblk1p2)
sed -i '/IMPORT{program}="\/sbin\/blkid -o udev -p %N"/a ACTION=="add", ENV{ID_FS_TYPE}=="swap", GOTO="end"' \
    "$ROOT/etc/udev/rules.d/99-media-automount.rules"

# Ultra-fast S60udev (~0.18s vs 5.2s!): mount external SD/USB FAT32 partitions
# directly using busybox blkid (~140ms total, skips swap automatically without
# util-linux blkid's 3.4s RAID/superblock scan!). Slow ext2/3/4/exfat partitions
# are mounted in the background so /media/RETROFW is 100% ready before GMenuNX+
# starts while keeping cold boot under 4 seconds!
cat << 'EOF' > "$ROOT/etc/init.d/S60udev"
#!/bin/sh
case "$1" in
    start)
        devs=""
        for d in /dev/mmcblk1p* /dev/sd[a-z][0-9]*; do
            [ -b "$d" ] && devs="$devs $d"
        done
        [ -z "$devs" ] && exit 0

        /bin/busybox blkid $devs 2>/dev/null | while IFS= read -r line; do
            dev=${line%%:*}
            [ -b "$dev" ] || continue
            grep -q "^$dev " /proc/mounts && continue
            case "$line" in
                *'TYPE="swap"'*) continue ;;
            esac

            label=""
            case "$line" in
                *'LABEL="'*)
                    tmp=${line#*LABEL=\"}
                    label=${tmp%%\"*}
                    ;;
            esac
            [ -n "$label" ] || label=$(basename "$dev")
            mp="/media/$label"
            /bin/mkdir -p "$mp"

            # Fast path: FAT/VFAT mounts in ~20ms synchronously (fails in <2ms on ext3/exfat)
            if ! /bin/mount -t vfat -o noatime,nodiratime,gid=100,dmask=000,fmask=111,utf8,check=r,shortname=lower "$dev" "$mp" 2>/dev/null; then
                # Non-FAT (ext3 journal recovery, exfat, etc.): mount in background so boot stays <4s
                (
                    /bin/mount -t exfat -o noatime,nodiratime,gid=100,dmask=000,fmask=111,utf8 "$dev" "$mp" 2>/dev/null || \
                    /bin/mount -t auto -o noatime,nodiratime "$dev" "$mp" 2>/dev/null || \
                    /bin/rmdir "$mp" 2>/dev/null
                ) &
            fi
        done
        ;;
esac
exit 0
EOF
chmod 755 "$ROOT/etc/init.d/S60udev"

# Remove blocking ::sysinit:/sbin/swapon -a from inittab (handled asynchronously by S05retrofw-plus)
sed -i '\|^::sysinit:/sbin/swapon -a$|d' "$ROOT/etc/inittab"

# Stamp RetroFW 2.3+ release metadata
cat << 'EOF' > "$ROOT/etc/os-release"
NAME="RetroFW+"
ID=retrofw
VERSION_ID=2.3+
PRETTY_NAME="RetroFW 2.3+ (RS-97 Plus)"
ANSI_COLOR="0;36"
HOME_URL="https://github.com/madcatsowega/retrofw-2.3-plus"
EOF

echo "=== 7. Repacking SquashFS 4.0 (gzip, 128 KiB blocks, root:root, SUID preserved) ==="
fakeroot -- sh -c "
    chmod 4755 '$ROOT/bin/busybox' '$ROOT/usr/bin/fusermount'
    mksquashfs '$ROOT' '$OUT' -comp gzip -b 131072 -no-xattrs -no-exports -all-root -noappend
"

echo "=== 8. Verification ==="
unsquashfs -s "$OUT"
ls -lh "$STOCK" "$OUT"
unsquashfs -ll "$OUT" | grep -E "(bin/busybox|fusermount|libSDL-1\.2\.so\.0\.11\.4|libSDL2-2\.0\.so\.0\.3000\.11|dropbearmulti|libperfhud|MidnightMinimal/skin\.conf|S05retrofw|S60udev|98-usb0-up\.rules|rs97_streamd|rs97_dock\.img|g_ether\.ko|gc200\.ko|jz_aux\.ko|usr/bin/gmenunx)$"
md5sum "$OUT"
