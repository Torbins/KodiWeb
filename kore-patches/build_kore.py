"""Build the patched Kore APK on the dev VM (Docker, Kore's own Dockerfile).

usage: python build_kore.py [out.apk]

Takes the Kore checkout next to this directory (../Kore, with the patches of this
directory applied: git -C Kore apply ../kore-patches/*.patch), uploads it to the VM
as ~/kore, builds the "kore" Docker image once (JDK, Gradle, Android SDK), runs
assembleDebug in it and downloads app-debug.apk (default: kore-patches/kore-kodiweb-debug.apk).
"""
import io, os, sys, tarfile, paramiko

sys.stdout.reconfigure(encoding="utf-8", errors="replace")  # build logs are UTF-8; Windows consoles may not be
HERE = os.path.dirname(os.path.abspath(__file__))
KORE = os.path.join(HERE, "..", "Kore")
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "kore-kodiweb-debug.apk")
SKIP = {"build", ".gradle", ".idea", "local.properties"}

# A Windows checkout may have CRLF text files (gradlew then fails in sh): upload text
# with LF endings, and gradlew executable.
buf = io.BytesIO()
with tarfile.open(fileobj=buf, mode="w:gz") as t:
    for root, dirs, files in os.walk(KORE):
        dirs[:] = [d for d in dirs if d not in SKIP]
        for name in files:
            if name in SKIP:
                continue
            path = os.path.join(root, name)
            rel = os.path.relpath(path, KORE).replace(os.sep, "/")
            data = open(path, "rb").read()
            if not rel.startswith(".git/") and b"\0" not in data[:8192]:
                data = data.replace(b"\r\n", b"\n")
            ti = tarfile.TarInfo("kore/" + rel)
            ti.size = len(data)
            ti.mode = 0o755 if name == "gradlew" else 0o644
            t.addfile(ti, io.BytesIO(data))

c = paramiko.SSHClient()
c.load_system_host_keys()
c.connect(os.environ["VM"], username=os.environ["VM_USER"], password=os.environ.get("VM_PW"))


def run(cmd, data=None):
    i, o, e = c.exec_command(cmd)
    if data is not None:
        i.channel.sendall(data)
        i.channel.shutdown_write()
    for line in iter(o.readline, ""):
        sys.stdout.write(line)
        sys.stdout.flush()
    sys.stdout.write(e.read().decode(errors="replace"))
    return o.channel.recv_exit_status()


if run("rm -rf ~/kore && mkdir -p ~/kore && tar xzf - -C ~ && echo uploaded", buf.getvalue()) != 0:
    sys.exit("upload failed")
# Gradle downloads are cached in ~/.kore-gradle between builds. The container runs as
# root (the Gradle plugin installs missing SDK platforms into the image's SDK) and hands
# the files back to the VM user afterwards.
script = r"""set -e
cd ~/kore
docker image inspect kore >/dev/null 2>&1 || docker build -t kore .
mkdir -p ~/.kore-gradle
docker run --rm -e GRADLE_USER_HOME=/gradle -v ~/kore:/opt/kore -v ~/.kore-gradle:/gradle kore \
  sh -c "git config --global --add safe.directory /opt/kore; ./gradlew --no-daemon assembleDebug; \
         s=\$?; chown -R $(id -u):$(id -g) /opt/kore /gradle; exit \$s"
ls -la app/build/outputs/apk/debug/
"""
if run("bash -c " + "'" + script.replace("'", "'\\''") + "'") != 0:
    sys.exit("build failed")
i, o, e = c.exec_command("cat ~/kore/app/build/outputs/apk/debug/app-debug.apk")
open(OUT, "wb").write(o.read())
print("wrote", OUT, os.path.getsize(OUT), "bytes")
