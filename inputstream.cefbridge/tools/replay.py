#!/usr/bin/env python3
"""Fake 'bridge renderer' for testing inputstream.cefbridge without Chromium.

Replays a video elementary stream dumped by the CEF bridge (KODI_BRIDGE_DUMP:
<prefix>.video.h264 + <prefix>.tsv) to Kodi:
  listen on a unix socket -> JSON-RPC Player.Open("cefbridge://<sock>") ->
  CONFIG/CONFIG_END -> SAMPLEs paced ~2 s ahead of wall clock.
Optional --seek T: after the first segment, emulate a page seek
(FLUSH, START T, JSON-RPC Player.Seek T) and continue with the post-seek segment.

usage: replay.py <dump prefix> [--secs N] [--seek]
"""
import argparse
import json
import os
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from kjson import call  # noqa: E402

MAGIC = 0x3152424B
CONFIG, CONFIG_END, SAMPLE, FLUSH, START, EOS = 1, 2, 3, 4, 5, 6


def msg(t, payload=b""):
    return struct.pack("<IHHI", MAGIC, t, 0, len(payload)) + payload


def config_video(w, h, codec=b"h264"):
    # stream_id kind codec[16] profile w h ch rate bits codec_delay seek_preroll extralen
    return struct.pack("<II16siIIIIIqqI", 1, 1, codec, 0, w, h, 0, 0, 0, 0, 0, 0)


def sample(pts_ms, dur_ms, key, data):
    return struct.pack("<IIqq", 1, 1 if key else 0, int(pts_ms * 1000), int(dur_ms * 1000)) + data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("prefix")
    ap.add_argument("--secs", type=float, default=25)
    ap.add_argument("--seek", action="store_true")
    a = ap.parse_args()

    rows = [l.rstrip("\n").split("\t") for l in open(a.prefix + ".tsv") if l.startswith("V\t")]
    blob = open(a.prefix + ".video.h264", "rb").read()
    samples, off = [], 0
    for r in rows:
        size = int(r[3])
        if off + size > len(blob):
            break
        samples.append((float(r[1]), float(r[2]), r[4] == "1", blob[off:off + size]))
        off += size
    # split at the seek discontinuity (pts jump > 30 s)
    seg2 = next((i for i in range(1, len(samples)) if samples[i][0] - samples[i - 1][0] > 30000), len(samples))
    segs = [samples[:seg2], samples[seg2:]]
    print(f"{len(samples)} samples, segment1={len(segs[0])} segment2={len(segs[1])}")

    path = f"/tmp/cefbridge-replay-{os.getpid()}.sock"
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(path)
    srv.listen(1)
    threading.Thread(target=lambda: print("Player.Open:", call("Player.Open", {"item": {"file": "cefbridge://" + path}}, timeout=30)), daemon=True).start()
    srv.settimeout(20)
    conn, _ = srv.accept()
    print("addon connected")
    conn.sendall(msg(CONFIG, config_video(1280, 720)) + msg(CONFIG_END) + msg(START, struct.pack("<q", 0)))

    def play(seg, t0_media, budget):
        start = time.monotonic()
        sent = 0
        for pts, dur, key, data in seg:
            while (pts - t0_media) / 1000.0 > (time.monotonic() - start) + 2.0:
                time.sleep(0.01)
            conn.sendall(msg(SAMPLE, sample(pts, dur, key, data)))
            sent += 1
            if time.monotonic() - start > budget:
                break
        return sent

    def status(tag):
        players = call("Player.GetActivePlayers").get("result", [])
        pid = next((p["playerid"] for p in players if p.get("type") == "video"), None)
        props = call("Player.GetProperties", {"playerid": pid, "properties": ["time", "speed"]}) if pid is not None else None
        labels = call("XBMC.GetInfoLabels", {"labels": ["Player.Time", "Player.Process(videodecoder)", "Player.Process(videofps)"]}).get("result")
        print(f"[{tag}] players={players} props={props and props.get('result', props.get('error'))} labels={labels}")

    n = play(segs[0], segs[0][0][0], a.secs)
    print(f"segment1 sent {n}")
    status("after segment1")
    if a.seek and segs[1]:
        t = segs[1][0][0]
        conn.sendall(msg(FLUSH) + msg(START, struct.pack("<q", int(t * 1000))))
        ms = int(t)
        pid = next((p["playerid"] for p in call("Player.GetActivePlayers").get("result", []) if p.get("type") == "video"), 1)
        print("Player.Seek:", call("Player.Seek", {"playerid": pid, "value": {"time": {"hours": ms // 3600000, "minutes": ms // 60000 % 60, "seconds": ms // 1000 % 60, "milliseconds": ms % 1000}}}))
        n = play(segs[1], t, a.secs)
        print(f"segment2 sent {n}")
    time.sleep(2)
    status("end")
    conn.sendall(msg(EOS, struct.pack("<I", 1)))
    time.sleep(1)
    conn.close()
    os.unlink(path)


if __name__ == "__main__":
    main()
