#!/usr/bin/env python3
"""Let the Kodi bridge restart a media pipeline at its position (idempotent).

Kodi plays one video at a time. When a page video that lost Kodi's player to
another one is played again, its samples went to the old Kodi stream, so the
bridge renderer (kodi_media_bridge.cc) reports PIPELINE_ERROR_HARDWARE_CONTEXT_RESET.
WebMediaPlayerImpl answers that with a suspend/resume cycle (a new renderer,
started at the current position) only on Windows; elsewhere it is a decode
error. With KODI_MEDIA_BRIDGE set this patch restarts on Linux too.

Usage: apply_wmpi_restart.py <chromium/src>
"""
import pathlib
import sys

SRC = pathlib.Path(sys.argv[1])
p = SRC / "third_party/blink/renderer/platform/media/web_media_player_impl.cc"
s = p.read_text()
MARK = "KODI_MEDIA_BRIDGE"
if MARK in s:
    print("skip (already patched): web_media_player_impl.cc")
    sys.exit(0)

old = """  if (suppress_destruction_errors_)
    return;

#if BUILDFLAG(IS_WIN)
  // An error or another hardware context reset (HCR) occurred"""
new = """  if (suppress_destruction_errors_)
    return;

#if !BUILDFLAG(IS_WIN)
  // Kodi media bridge (KODI_MEDIA_BRIDGE): its renderer reports a hardware
  // context reset to start over at the current position (another video had
  // Kodi's player). Restart, as Windows does for a real one.
  static const bool kodi_bridge = [] {
    const char* env = getenv("KODI_MEDIA_BRIDGE");
    return env && *env && env[0] != '0';
  }();
  if (kodi_bridge && status == media::PIPELINE_ERROR_HARDWARE_CONTEXT_RESET) {
    ScheduleRestart();
    return;
  }
#endif

#if BUILDFLAG(IS_WIN)
  // An error or another hardware context reset (HCR) occurred"""
if s.count(old) != 1:
    sys.exit("anchor not found in web_media_player_impl.cc")
s = s.replace(old, new)
if "#include <stdlib.h>" not in s:
    inc = '#include "third_party/blink/renderer/platform/media/web_media_player_impl.h"\n'
    if s.count(inc) != 1:
        sys.exit("include anchor not found")
    s = s.replace(inc, inc + "\n#include <stdlib.h>\n", 1)
p.write_text(s)
print("patched: web_media_player_impl.cc")
