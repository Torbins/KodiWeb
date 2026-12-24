"""Virtual mouse on the box (uinput), for testing mouse input without hands.

An absolute pointer device (like a VM's USB tablet) with left/right/middle/side
buttons and a wheel: Kodi's libinput sees it as a mouse with exact positions.

usage (on the box): python3 vmouse.py CMD...
  move X Y        pointer to screen pixel X, Y (screen size: VMOUSE_W x VMOUSE_H, 1920x1080)
  glide X Y [N]   move there in N steps (default 20), 15 ms apart
  down|up [B]     press / release button B: left (default), right, middle, side, extra
  click [B]       down + up
  wheel N         N notches, positive = up
  sleep S         wait S seconds (float)
  rel DX DY [N [MS]]  relative motion: N events of DX, DY (default 1), MS ms apart (default 8)

With VMOUSE_REL=1 the device is a plain relative mouse (like a real one, with
libinput's pointer acceleration); move/glide then don't work.
"""
import fcntl
import os
import struct
import sys
import time

EV_SYN, EV_KEY, EV_REL, EV_ABS = 0, 1, 2, 3
SYN_REPORT = 0
REL_X, REL_Y, REL_WHEEL = 0, 1, 8
ABS_X, ABS_Y = 0, 1
BUTTONS = {"left": 0x110, "right": 0x111, "middle": 0x112, "side": 0x113, "extra": 0x114}
UI_SET_EVBIT, UI_SET_KEYBIT, UI_SET_RELBIT, UI_SET_ABSBIT = 0x40045564, 0x40045565, 0x40045566, 0x40045567
UI_DEV_CREATE, UI_DEV_DESTROY = 0x5501, 0x5502
MAX = 32767
W = int(os.environ.get("VMOUSE_W", 1920))
H = int(os.environ.get("VMOUSE_H", 1080))
REL = os.environ.get("VMOUSE_REL") == "1"

fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
for ev in (EV_KEY, EV_REL) if REL else (EV_KEY, EV_REL, EV_ABS):
    fcntl.ioctl(fd, UI_SET_EVBIT, ev)
for b in BUTTONS.values():
    fcntl.ioctl(fd, UI_SET_KEYBIT, b)
fcntl.ioctl(fd, UI_SET_RELBIT, REL_WHEEL)
absmax = [0] * 64
if REL:
    fcntl.ioctl(fd, UI_SET_RELBIT, REL_X)
    fcntl.ioctl(fd, UI_SET_RELBIT, REL_Y)
else:
    fcntl.ioctl(fd, UI_SET_ABSBIT, ABS_X)
    fcntl.ioctl(fd, UI_SET_ABSBIT, ABS_Y)
    absmax[ABS_X] = absmax[ABS_Y] = MAX
# struct uinput_user_dev: name[80], input_id (4 x u16), ff_effects_max, absmax/min/fuzz/flat[64]
dev = struct.pack("80sHHHHi", b"KodiWeb virtual mouse", 3, 0x1234, 0x5678, 1, 0)
dev += struct.pack("64i", *absmax) + struct.pack("64i", *([0] * 64)) * 3
os.write(fd, dev)
fcntl.ioctl(fd, UI_DEV_CREATE)
time.sleep(1.5)  # udev and libinput pick up the new device

pos = [W // 2, H // 2]


def emit(t, code, value):
    os.write(fd, struct.pack("llHHi", 0, 0, t, code, value))


def sync():
    emit(EV_SYN, SYN_REPORT, 0)


def move(x, y):
    pos[0], pos[1] = x, y
    emit(EV_ABS, ABS_X, round(x * MAX / (W - 1)))
    emit(EV_ABS, ABS_Y, round(y * MAX / (H - 1)))
    sync()


args = sys.argv[1:]
try:
    while args:
        cmd = args.pop(0)
        if cmd == "move":
            move(int(args.pop(0)), int(args.pop(0)))
        elif cmd == "glide":
            x, y = int(args.pop(0)), int(args.pop(0))
            n = int(args.pop(0)) if args and args[0].isdigit() else 20
            x0, y0 = pos
            for i in range(1, n + 1):
                move(x0 + (x - x0) * i // n, y0 + (y - y0) * i // n)
                time.sleep(0.015)
        elif cmd in ("down", "up", "click"):
            b = BUTTONS[args.pop(0)] if args and args[0] in BUTTONS else BUTTONS["left"]
            for v in ((1, 0) if cmd == "click" else (1,) if cmd == "down" else (0,)):
                emit(EV_KEY, b, v)
                sync()
                time.sleep(0.05)
        elif cmd == "wheel":
            n = int(args.pop(0))
            for _ in range(abs(n)):
                emit(EV_REL, REL_WHEEL, 1 if n > 0 else -1)
                sync()
                time.sleep(0.05)
        elif cmd == "rel":
            dx, dy = int(args.pop(0)), int(args.pop(0))
            n = int(args.pop(0)) if args and args[0].isdigit() else 1
            ms = int(args.pop(0)) if args and args[0].isdigit() else 8
            for _ in range(n):
                if dx:
                    emit(EV_REL, REL_X, dx)
                if dy:
                    emit(EV_REL, REL_Y, dy)
                sync()
                time.sleep(ms / 1000)
        elif cmd == "sleep":
            time.sleep(float(args.pop(0)))
        else:
            sys.exit(f"unknown command {cmd}")
    time.sleep(0.3)
finally:
    fcntl.ioctl(fd, UI_DEV_DESTROY)
    os.close(fd)
