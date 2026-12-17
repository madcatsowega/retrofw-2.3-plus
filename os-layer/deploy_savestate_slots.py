#!/usr/bin/env python3
"""Safely deploy updated rs97-qamd + all 7 slot-selectable Save/Load emulator OPKs."""
import hashlib, os, socket, subprocess, sys, time

HOST = "169.254.1.1"
OPK_DIR = "/home/sean/retrofw-emulators/_built_opks"
QAMD_BIN = "/home/sean/retrofw-2.4/os-layer/rs97-qamd"
PICO_BIN = "/home/sean/retrofw-emulators/picodrive/picodrive/picodrive.dge"

MIRROR_OPKS = [
    "fceux_retrofw-2.6.6-2023-08-30.opk",
    "fceux.opk",
    "gambatte.opk",
    "picodrive.opk",
    "regba.opk",
    "temper.opk",
]
MEDIA_ONLY_OPKS = [
    "pocketsnes-gcc11.opk",
    "pcsx4all-auxgpu.opk",
]

def telnet_run(commands, timeout=60):
    s = socket.create_connection((HOST, 23), timeout=10)
    s.settimeout(1.0)
    buf = b""
    end = time.time() + 3
    while time.time() < end:
        try:
            d = s.recv(4096)
            if not d: break
            buf += d
            if b"login:" in buf or b"# " in buf: break
        except socket.timeout:
            if b"login:" in buf or b"# " in buf: break
    if b"login:" in buf:
        s.sendall(b"root\n")
        buf = b""
        end = time.time() + 3
        while time.time() < end:
            try:
                d = s.recv(4096)
                if not d: break
                buf += d
                if b"# " in buf: break
            except socket.timeout:
                if b"# " in buf: break
    marker = "RS97_DEPLOY_DONE_31415"
    s.sendall((commands + "\necho RS97_DEPLOY_DONE''_31415\n").encode())
    out = b""
    end = time.time() + timeout
    while time.time() < end:
        try:
            d = s.recv(4096)
            if not d: break
            out += d
            if marker.encode() in out: break
        except socket.timeout: continue
    s.close()
    return out.decode(errors="replace").split(marker)[0]

def ftp_put(local_path, remote_path):
    subprocess.run(
        ["curl", "-sS", "--max-time", "30", "-T", local_path, "-u", "root:", f"ftp://{HOST}{remote_path}"],
        check=True,
    )

def main():
    # 1. Safety check: ensure no emulator is running & clear stale /dev/loop1
    pre = telnet_run("""
EMU=$(ps | grep -E 'fceux|temper|picodrive|gambatte|regba|pocketsnes|pcsx4all' | grep -v grep)
echo "RUNNING_EMU=$EMU"
if [ -n "$EMU" ]; then
  echo "ABORT_EMU_RUNNING"
else
  if losetup -a | grep -q '/dev/loop1'; then
    umount /mnt 2>/dev/null || umount -fl /mnt 2>/dev/null || true
    losetup -d /dev/loop1 2>/dev/null || true
  fi
  losetup -a | grep -q '/dev/loop1' && echo "ABORT_LOOP1" || echo "SAFE_TO_DEPLOY"
fi
""")
    print(pre)
    if "SAFE_TO_DEPLOY" not in pre:
        print("ABORTED: Exit any running game back to GMenuNX+ before deploying OPKs!")
        sys.exit(1)

    expected = {}
    # 2. Upload all OPKs + rs97-qamd + picodrive.dge to /media/RETROFW/
    for name in MIRROR_OPKS + MEDIA_ONLY_OPKS:
        lp = os.path.join(OPK_DIR, name)
        h = hashlib.md5(open(lp, "rb").read()).hexdigest()
        ftp_put(lp, f"/media/RETROFW/emu/{name}")
        print(f"Uploaded {name} -> /media/RETROFW/emu/{name}")
        expected[f"/media/RETROFW/emu/{name}"] = h
        if name in MIRROR_OPKS:
            expected[f"/home/retrofw/emu/{name}"] = h

    ftp_put(QAMD_BIN, "/media/RETROFW/rs97-qamd.new")
    expected["/home/retrofw/bin/rs97-qamd"] = hashlib.md5(open(QAMD_BIN, "rb").read()).hexdigest()
    ftp_put(PICO_BIN, "/media/RETROFW/picodrive.dge.new")
    expected["/home/retrofw/emus/picodrive/picodrive.dge"] = hashlib.md5(open(PICO_BIN, "rb").read()).hexdigest()
    print("Uploaded rs97-qamd and standalone picodrive.dge")

    # 3. Mirror OPKs, restart rs97-qamd live, sync, and MD5-verify
    cmds = [
        "killall rs97-qamd 2>/dev/null || true",
        "sleep 1",
        "cp -f /media/RETROFW/rs97-qamd.new /home/retrofw/bin/rs97-qamd",
        "rm -f /media/RETROFW/rs97-qamd.new",
        "chmod +x /home/retrofw/bin/rs97-qamd",
        "cp -f /media/RETROFW/picodrive.dge.new /home/retrofw/emus/picodrive/picodrive.dge",
        "rm -f /media/RETROFW/picodrive.dge.new",
        "chmod +x /home/retrofw/emus/picodrive/picodrive.dge",
    ]
    for name in MIRROR_OPKS:
        cmds.append(f"cp -f /media/RETROFW/emu/{name} /home/retrofw/emu/{name}")
    cmds.append("sync")
    cmds.append("/home/retrofw/bin/rs97-qamd </dev/null >/dev/null 2>&1 &")
    cmds.append("sleep 1")
    cmds.append("ps | grep -E 'rs97-qamd|gmenunx' | grep -v grep")
    cmds.append("md5sum " + " ".join(expected.keys()))

    out = telnet_run("\n".join(cmds), timeout=60)
    print(out)

    got_map = {}
    for line in out.splitlines():
        parts = line.strip().split()
        if len(parts) == 2 and len(parts[0]) == 32:
            got_map[parts[1]] = parts[0]

    ok = True
    for rp, exp in expected.items():
        got = got_map.get(rp, "MISSING")
        st = "OK" if got == exp else "MISMATCH"
        if st != "OK": ok = False
        print(f"  [{st}] {rp} ({got})")
    if not ok:
        sys.exit(1)
    print(f"ALL {len(expected)} FILES DEPLOYED & MD5 VERIFIED LIVE!")

if __name__ == "__main__":
    main()
