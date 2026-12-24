#!/usr/bin/env python3
"""Windows: keep the Kodi bridge's env vars in sandboxed child processes.

The Windows sandbox launches renderers (and GPU processes) with a filtered
environment (CreateFilteredEnvironment in broker_services.cc keeps only
Path/SystemRoot/etc.), so KODI_MEDIA_BRIDGE & friends never reach the
renderer and the bridge stays off. Linux children inherit the full
environment. Add the bridge's variables to the keep list.

Usage: apply_bridge_env.py <chromium/src>
"""
import pathlib
import sys

SRC = pathlib.Path(sys.argv[1])
p = SRC / "sandbox/win/src/broker_services.cc"
s = p.read_text()
MARK = "KODI_MEDIA_BRIDGE"
if MARK in s:
    print("skip (already patched): sandbox/win/src/broker_services.cc")
    sys.exit(0)

old = """                                                  L"CHROME_CRASHPAD_PIPE_NAME"};"""
new = """                                                  L"CHROME_CRASHPAD_PIPE_NAME",
                                                  // KODI_MEDIA_BRIDGE: the bridge renderer reads its config from the environment.
                                                  L"KODI_MEDIA_BRIDGE", L"KODI_VIDEO_CODECS",
                                                  L"KODI_VIDEO_HOLE", L"KODI_BRIDGE_DRM"};"""
if s.count(old) != 1:
    sys.exit("anchor not found in broker_services.cc")
s = s.replace(old, new)
p.write_text(s)
print("patched: sandbox/win/src/broker_services.cc")
