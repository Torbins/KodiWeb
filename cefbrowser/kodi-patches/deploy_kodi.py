"""Install the patched kodi.bin (built by LibreELEC 12.2.1, see README.md) on the box.

LibreELEC's root fs is read-only, so the files go to /storage/kodiweb and a
systemd drop-in for kodi.service bind-mounts them over the originals before
Kodi starts. Undo: rm -r /storage/.config/system.d/kodi.service.d/kodiweb.conf; reboot.

usage: python deploy_kodi.py [--restart]
"""
import os
import shlex
import sys

import paramiko

LE = shlex.quote(os.environ["LE"]) if "LE" in os.environ else '"$HOME/le-12.2.1"'
BUILD = f"{LE}/build.LibreELEC-Generic.x86_64-12.2-devel"
# path in the kodi package install dir -> path on the box
FILES = {
    "usr/lib/kodi/kodi.bin": "/usr/lib/kodi/kodi.bin",
    "usr/share/kodi/addons/kodi.binary.global.gui/addon.xml":
        "/usr/share/kodi/addons/kodi.binary.global.gui/addon.xml",
    # 999.09: the input.mousejitterfilter setting and its strings
    "usr/share/kodi/system/settings/settings.xml": "/usr/share/kodi/system/settings/settings.xml",
    "usr/share/kodi/addons/resource.language.en_gb/resources/strings.po":
        "/usr/share/kodi/addons/resource.language.en_gb/resources/strings.po",
}
DROPIN = "/storage/.config/system.d/kodi.service.d/kodiweb.conf"
# The patched addon dev-kit, for building the browser addon on the box (build_on_box.sh)
DEVKIT_SRC = "build/kodi-*/xbmc/addons/kodi-dev-kit/include"
DEVKIT = "/storage/spike/devkit-kodiweb/include"


def conn(h, u, p):
    c = paramiko.SSHClient()
    c.load_system_host_keys()
    c.connect(h, username=u, password=p)
    return c


def run(c, cmd):
    _, o, e = c.exec_command(cmd)
    out = o.read().decode(errors="replace") + e.read().decode(errors="replace")
    return o.channel.recv_exit_status(), out


vm = conn(os.environ["VM"], os.environ["VM_USER"], os.environ.get("VM_PW"))
box = conn(os.environ["BOX"], "root", os.environ.get("BOX_PW"))

rc, pkg = run(vm, f"ls -d {BUILD}/install_pkg/kodi-* | head -1")
pkg = pkg.strip()
if rc or not pkg:
    sys.exit("kodi install_pkg not found on the VM")
run(box, "mkdir -p /storage/kodiweb")

lines = ["[Service]"]
for src, dst in FILES.items():
    local = "/storage/kodiweb/" + os.path.basename(dst)
    _, data, _ = vm.exec_command(f"cat '{pkg}/{src}'")
    i, o, _ = box.exec_command(f"cat > '{local}.new' && mv '{local}.new' '{local}'")
    n = 0
    while True:
        b = data.read(1 << 20)
        if not b:
            break
        i.write(b)
        n += len(b)
    i.flush()
    i.channel.shutdown_write()
    o.channel.recv_exit_status()
    print(f"{src}: {n} bytes -> {local}")
    # Not `mountpoint -q`: it does not detect a bind-mounted file, and every
    # restart stacked another mount until reading /proc/mounts took minutes.
    lines.append(f"ExecStartPre=/bin/sh -c 'grep -q \" {dst} \" /proc/self/mounts || "
                 f"mount --bind {local} {dst}'")
run(box, "chmod +x /storage/kodiweb/kodi.bin")

_, data, _ = vm.exec_command(f"cd {BUILD}/{DEVKIT_SRC} && tar cz .")
i, o, _ = box.exec_command(f"rm -rf {DEVKIT} && mkdir -p {DEVKIT} && tar xzf - -C {DEVKIT}")
i.write(data.read())
i.flush()
i.channel.shutdown_write()
print(f"dev-kit -> {DEVKIT} (exit {o.channel.recv_exit_status()})")

conf = "\n".join(lines) + "\n"
run(box, f"mkdir -p {os.path.dirname(DROPIN)} && cat > {DROPIN} <<'EOF'\n{conf}EOF\nsystemctl daemon-reload")
print(f"{DROPIN}:\n{conf}")
if "--restart" in sys.argv:
    # Unmount first, so a changed kodi.bin is mounted again.
    rc, out = run(box, "systemctl stop kodi; for f in " + " ".join(FILES.values()) +
                  "; do umount $f 2>/dev/null; done; systemctl start kodi; sleep 12; "
                  "mount | grep kodiweb; grep -a -m3 'Starting Kodi\\|JSONRPC\\|5.17' /storage/.kodi/temp/kodi.log")
    print(out)
