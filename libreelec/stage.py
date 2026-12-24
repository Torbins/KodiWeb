"""Upload the KodiWeb sources and the kodiweb package to the dev VM and start the image build.

The CEF runtime must already be there (fetch_runtime.py). The build runs in the
background on the VM (hours for a first full image): follow ~/kodiweb_image.log.

usage: python stage.py [--no-build]
"""
import io
import os
import shlex
import sys
import tarfile

import paramiko

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LE = shlex.quote(os.environ["LE"]) if "LE" in os.environ else '"$HOME/le-12.2.1"'
# repo path -> path under $LE/kodiweb
TREES = {
    "cefbrowser": "src/cefbrowser",
    "inputstream.cefbridge": "src/inputstream.cefbridge",
    "cef-patches/kodi/kodi_bridge_protocol.h": "src/cef-patches/kodi/kodi_bridge_protocol.h",
    "libreelec/packages/kodiweb": "package",
    "libreelec/build_image.sh": "build_image.sh",
    "libreelec/fonts": "fontlist",  # fonts.txt + fetch_fonts.sh; the fonts go to kodiweb/fonts
}
SKIP = {"__pycache__", ".git"}


def tar_trees():
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        for src, dst in TREES.items():
            tar.add(os.path.join(ROOT, src), arcname=dst,
                    filter=lambda t: None if os.path.basename(t.name) in SKIP else t)
    return buf.getvalue()


vm = paramiko.SSHClient()
vm.load_system_host_keys()
vm.connect(os.environ["VM"], username=os.environ["VM_USER"], password=os.environ.get("VM_PW"))

data = tar_trees()
i, o, e = vm.exec_command(f"cd {LE}/kodiweb && rm -rf src package fontlist && tar xzf - && "
                          "sed -i 's/\\r$//' build_image.sh package/package.mk fontlist/fetch_fonts.sh && "
                          "chmod +x build_image.sh fontlist/fetch_fonts.sh && ls")
i.write(data)
i.flush()
i.channel.shutdown_write()
print(o.read().decode(), e.read().decode())
if o.channel.recv_exit_status():
    sys.exit("Could not stage KodiWeb sources on the build host")
print(f"uploaded {len(data)} bytes to {LE}/kodiweb")

if "--no-build" not in sys.argv:
    vm.exec_command(f"LE={LE} nohup {LE}/kodiweb/build_image.sh > ~/kodiweb_image.log 2>&1 < /dev/null &")
    print("build started: tail -f ~/kodiweb_image.log on the VM")
