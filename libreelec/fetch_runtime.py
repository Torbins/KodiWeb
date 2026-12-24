"""Copy the tested CEF runtime from the test box to the dev VM ($LE/kodiweb/runtime).

From the box: libcef.so and its resources (/storage/spike/cef-c2), the CEF headers,
and the Debian libraries libcef needs that LibreELEC lacks (/storage/spike/run-c2).
The box's copy is the one tested with the current bridge, which is why it is the
source and not the VM's CEF build tree.

usage: python fetch_runtime.py
"""
import os
import shlex

import paramiko

LE = shlex.quote(os.environ["LE"]) if "LE" in os.environ else '"$HOME/le-12.2.1"'
D = f"{LE}/kodiweb/runtime"


def conn(host, user, pw):
    c = paramiko.SSHClient()
    c.load_system_host_keys()
    c.connect(host, username=user, password=pw)
    return c


box = conn(os.environ["BOX"], "root", os.environ.get("BOX_PW"))
vm = conn(os.environ["VM"], os.environ["VM_USER"], os.environ.get("VM_PW"))


def pipe(box_cmd, vm_cmd):
    _, src, _ = box.exec_command(box_cmd)
    i, o, e = vm.exec_command(vm_cmd)
    n = 0
    while True:
        b = src.read(1 << 20)
        if not b:
            break
        i.write(b)
        n += len(b)
    i.flush()
    i.channel.shutdown_write()
    rc = o.channel.recv_exit_status()
    print(f"{n} bytes, exit {rc} {e.read().decode().strip()}")


vm.exec_command(f"rm -rf {D} && mkdir -p {D}/cef")[1].channel.recv_exit_status()
pipe("cd /storage/spike/cef-c2/Release && tar -cf - libcef.so chrome-sandbox libvk_swiftshader.so "
     "libvulkan.so.1 v8_context_snapshot.bin vk_swiftshader_icd.json && cd ../Resources && "
     "tar -cf - chrome_100_percent.pak chrome_200_percent.pak icudtl.dat resources.pak locales",
     f"cd {D}/cef && tar -xif -")
pipe("cd /storage/spike/run-c2 && tar -cf - $(ls | grep -E '^lib' | grep -vE '^lib(cef|vk_swiftshader|vulkan)')",
     f"cd {D}/cef && tar -xf -")
pipe("cd /storage/spike/cef-c2 && tar -cf - include", f"cd {D} && tar -xf -")
_, o, _ = vm.exec_command(f"du -sh {D}/cef {D}/include; md5sum {D}/cef/libcef.so")
print(o.read().decode())
