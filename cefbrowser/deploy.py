"""Upload cefbrowser/ to the box and build it there. usage: python deploy.py"""
import io, os, sys, tarfile, paramiko
HERE = os.path.dirname(os.path.abspath(__file__))
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w:gz") as t:
    for d in ("cefhost", "script.cefbrowser", "webinterface.cefbrowser", "chorus", "tools", "build_on_box.sh"):
        t.add(os.path.join(HERE, d), arcname=d)
c = paramiko.SSHClient()
c.load_system_host_keys()
c.connect(os.environ["BOX"], username="root", password=os.environ.get("BOX_PW"))
_, o, e = c.exec_command("rm -rf /storage/spike/cefbrowser && mkdir -p /storage/spike/cefbrowser && "
                         "tar xzf - -C /storage/spike/cefbrowser && sh /storage/spike/cefbrowser/build_on_box.sh 2>&1")
o.channel.sendall(buf.getvalue()); o.channel.shutdown_write()
sys.stdout.write(o.read().decode(errors="replace"))
sys.exit(o.channel.recv_exit_status())
