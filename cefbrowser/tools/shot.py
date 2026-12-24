"""Fetch the newest Kodi screenshot from the box. usage: python shot.py out.png"""
import os, sys, paramiko
c = paramiko.SSHClient()
c.load_system_host_keys()
c.connect(os.environ["BOX"], username="root", password=os.environ.get("BOX_PW"))
_, o, _ = c.exec_command("cat $(ls -t /storage/screenshots/*.png | head -1)")
open(sys.argv[1], "wb").write(o.read())
