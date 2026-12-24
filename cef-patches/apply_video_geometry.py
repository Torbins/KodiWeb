#!/usr/bin/env python3
"""Video geometry from viz: report where each video hole lands (idempotent).

Run after apply_video_hole.py. When the env var KODI_VIDEO_GEOMETRY names a
unix datagram socket (abstract with a leading '@'), SkiaRenderer sends the
output-space geometry of every VideoHoleDrawQuad in the frame it draws, on
change. It replaces finding the <video> with page JS: viz sees the composited
frame of every process (cross-origin iframes, shadow DOM, transforms, scroll).

Message (text, one datagram):
  KG1 <renderer> <count>\\n
  <overlay_plane_id> <x> <y> <w> <h> <cx> <cy> <cw> <ch>\\n   (count lines)
rect x,y,w,h is the video's full rect (quad->rect, not clipped), cx..ch the
part of it that is visible through the clips of its render passes. Both are in
output pixels of the root render pass (the OSR frame). Planes clipped away
completely are left out. <renderer> tells displays apart (OSR popups).

Sandbox (KODI_GEOMETRY_FD): the GPU sandbox forbids socket() and connect().
The browser process connects the socket to cefhost's receiver and maps it into
each GPU process under descriptor key 232 (kodi/kodi_geometry_socket.cc, hooked
into ChromeContentBrowserClientCef::GetAdditionalMappedFilesForChildProcess).
viz uses that socket when present and only send()s on it (allowed with
MSG_DONTWAIT | MSG_NOSIGNAL); without it, it opens its own as before.

On Windows, cefhost supplies a non-blocking message-mode pipe. Chromium
passes just the write endpoint to the sandboxed GPU process.

Usage: apply_video_geometry.py <chromium/src> [--windows]
"""
import pathlib
import shutil
import sys

SRC = pathlib.Path(sys.argv[1])
WINDOWS = "--windows" in sys.argv[2:]
HERE = pathlib.Path(__file__).resolve().parent
p = SRC / "components/viz/service/display/skia_renderer.cc"
s = p.read_text()
MARK = "KODI_VIDEO_GEOMETRY"
MARK_FD = "KODI_GEOMETRY_FD"
if "KodiVideoHoleEnabled" not in s:
    sys.exit("apply_video_hole.py first")


def edit(rel, pairs, mark):
    path = SRC / rel
    text = path.read_text()
    if mark in text:
        print(f"skip (already patched): {rel}")
        return
    for old, new in pairs:
        if text.count(old) != 1:
            sys.exit(f"anchor not unique/found in {rel}:\n{old}")
        text = text.replace(old, new)
    path.write_text(text)
    print(f"patched: {rel}")


def patch_fd():
    """Stage 2: the socket from the browser process (sandbox)."""
    edit("components/viz/service/display/skia_renderer.cc", [
        ("""  if (fd == -2) {
    fd = -1;
    const char* a = getenv("KODI_VIDEO_GEOMETRY");
""", """  if (fd == -2) {
    fd = -1;
    // KODI_GEOMETRY_FD: the browser process maps a socket already connected
    // to cefhost under key 232 (cef/libcef/browser/kodi/
    // kodi_geometry_socket.cc): the GPU sandbox allows no socket() here.
    const int mapped = base::GlobalDescriptors::GetInstance()->MaybeGet(232);
    if (mapped >= 0) {
      fd = mapped;
    }
    const char* a = fd >= 0 ? nullptr : getenv("KODI_VIDEO_GEOMETRY");
"""),
        ("""  sendto(fd, msg.data(), msg.size(), MSG_DONTWAIT,
         reinterpret_cast<const sockaddr*>(&addr), addr_len);
""", """  // addr_len stays 0 for the connected socket from the browser.
  sendto(fd, msg.data(), msg.size(), MSG_DONTWAIT | MSG_NOSIGNAL,
         addr_len ? reinterpret_cast<const sockaddr*>(&addr) : nullptr,
         addr_len);
"""),
        ("""// KODI_VIDEO_GEOMETRY
#include <stddef.h>
""", """// KODI_VIDEO_GEOMETRY
#include <stddef.h>

#include "base/posix/global_descriptors.h"
"""),
    ], MARK_FD)

    dst = SRC / "cef/libcef/browser/kodi"
    dst.mkdir(exist_ok=True)
    for f in ("kodi_geometry_socket.h", "kodi_geometry_socket.cc"):
        shutil.copy(HERE / "kodi" / f, dst / f)
        print(f"copied: {f}")
    edit("cef/libcef/browser/chrome/chrome_content_browser_client_cef.h", [
        ("""  void RegisterBrowserInterfaceBindersForFrame(
      content::RenderFrameHost* render_frame_host,
""", """  // KODI_GEOMETRY_FD
  void GetAdditionalMappedFilesForChildProcess(
      const base::CommandLine& command_line,
      int child_process_id,
      content::PosixFileDescriptorInfo* mappings) override;
  void RegisterBrowserInterfaceBindersForFrame(
      content::RenderFrameHost* render_frame_host,
"""),
    ], MARK_FD)
    edit("cef/libcef/browser/chrome/chrome_content_browser_client_cef.cc", [
        ('#include "cef/libcef/browser/chrome/chrome_content_browser_client_cef.h"\n',
         '''#include "cef/libcef/browser/chrome/chrome_content_browser_client_cef.h"

// KODI_GEOMETRY_FD
#include "cef/libcef/browser/kodi/kodi_geometry_socket.h"
'''),
        ("""void ChromeContentBrowserClientCef::RegisterBrowserInterfaceBindersForFrame(
""", """void ChromeContentBrowserClientCef::GetAdditionalMappedFilesForChildProcess(
    const base::CommandLine& command_line,
    int child_process_id,
    content::PosixFileDescriptorInfo* mappings) {
  ChromeContentBrowserClient::GetAdditionalMappedFilesForChildProcess(
      command_line, child_process_id, mappings);
  kodi::MapVideoGeometrySocket(command_line, mappings);
}

void ChromeContentBrowserClientCef::RegisterBrowserInterfaceBindersForFrame(
"""),
    ], MARK_FD)
    edit("cef/BUILD.gn", [
        ("""    "libcef/browser/browser_contents_delegate.cc",
""", """    "libcef/browser/browser_contents_delegate.cc",
    # KODI_GEOMETRY_FD
    "libcef/browser/kodi/kodi_geometry_socket.cc",
    "libcef/browser/kodi/kodi_geometry_socket.h",
"""),
    ], MARK_FD)


def patch_transport():
    if not WINDOWS:
        patch_fd()
        return
    edit("content/browser/child_process_launcher_helper_win.cc", [
        ('#include "base/strings/string_number_conversions.h"\n',
         '#include "base/environment.h"\n'
         '#include "base/strings/string_number_conversions.h"\n'),
        ("""    mojo_channel_->PrepareToPassRemoteEndpoint(&options->handles_to_inherit,
                                               command_line());
""", """    mojo_channel_->PrepareToPassRemoteEndpoint(&options->handles_to_inherit,
                                               command_line());
    // KODI_GEOMETRY_PIPE: only the sandboxed GPU gets the write endpoint.
    if (command_line()->GetSwitchValueASCII(switches::kProcessType) ==
        switches::kGpuProcess) {
      const auto value = base::Environment::Create()->GetVar("KODI_GEOMETRY_PIPE");
      uint64_t handle;
      if (value && base::StringToUint64(*value, &handle) && handle) {
        options->handles_to_inherit.push_back(reinterpret_cast<HANDLE>(handle));
        command_line()->AppendSwitchASCII("kodi-geometry-pipe", *value);
      }
    }
"""),
    ], "KODI_GEOMETRY_PIPE")


if MARK in s:
    print("skip (already patched): skia_renderer.cc")
    patch_transport()
    sys.exit(0)


def patch(name, old, new):
    global s
    if s.count(old) != 1:
        sys.exit(f"anchor not found in skia_renderer.cc: {name}")
    s = s.replace(old, new)
    print(f"patched: {name}")


patch("helpers", """    return env && *env && env[0] != '0';
  }();
  return enabled;
}
}  // namespace
""", """    return env && *env && env[0] != '0';
  }();
  return enabled;
}

// Kodi embedding (KODI_VIDEO_GEOMETRY): where each video hole lands in the
// output (see cef-patches/apply_video_geometry.py for the message format).
struct KodiPlane {
  base::UnguessableToken id;
  gfx::RectF rect;  // full video rect
  gfx::RectF clip;  // visible part of |rect|
};

void KodiSendVideoGeometry(const void* renderer,
                           const std::vector<KodiPlane>& planes,
                           bool destroyed = false) {
#if BUILDFLAG(IS_LINUX)
  static int fd = -2;
  static sockaddr_un addr;
  static socklen_t addr_len;
  static base::NoDestructor<base::flat_map<const void*, std::string>> last;
  if (fd == -2) {
    fd = -1;
    const char* a = getenv("KODI_VIDEO_GEOMETRY");
    size_t n = a ? strlen(a) : 0;
    if (n > 1 && n < sizeof(addr.sun_path)) {
      fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      addr.sun_family = AF_UNIX;
      memcpy(addr.sun_path, a, n);
      if (a[0] == '@') {
        addr.sun_path[0] = 0;  // abstract namespace
      }
      addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + n);
    }
  }
  if (fd < 0) {
    return;
  }
#elif BUILDFLAG(IS_WIN)
  static const HANDLE pipe = [] {
    uint64_t value = 0;
    base::StringToUint64(base::CommandLine::ForCurrentProcess()
                             ->GetSwitchValueASCII("kodi-geometry-pipe"),
                         &value);
    return reinterpret_cast<HANDLE>(value);
  }();
  if (!pipe) {
    return;
  }
  static base::NoDestructor<base::flat_map<const void*, std::string>> last;
#endif
#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_WIN)
  std::string msg = base::StringPrintf(
      "KG1 %zx %zu\\n", reinterpret_cast<size_t>(renderer), planes.size());
  for (const KodiPlane& p : planes) {
    msg += base::StringPrintf(
        "%s %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f\\n",
        p.id.ToString().c_str(), p.rect.x(), p.rect.y(), p.rect.width(),
        p.rect.height(), p.clip.x(), p.clip.y(), p.clip.width(),
        p.clip.height());
  }
  std::string& prev = (*last)[renderer];
  if (msg == prev) {
    return;
  }
#if BUILDFLAG(IS_WIN)
  DWORD written = 0;
  // The inherited message-mode endpoint never blocks the compositor.
  if (msg.size() <= 4096 &&
      WriteFile(pipe, msg.data(), static_cast<DWORD>(msg.size()), &written,
                nullptr) && written == msg.size()) {
    prev = std::move(msg);
  }
#else
  prev = msg;
  sendto(fd, msg.data(), msg.size(), MSG_DONTWAIT,
         reinterpret_cast<const sockaddr*>(&addr), addr_len);
#endif
  if (destroyed) {
    last->erase(renderer);  // the pointer may be reused
  }
#endif
}

// Video holes of the frame in root render pass space, through the render
// passes that draw them (children come first in draw order).
void KodiReportVideoGeometry(const void* renderer,
                             const AggregatedRenderPassList& passes) {
  if (passes.empty()) {
    return;
  }
  base::flat_map<AggregatedRenderPassId, std::vector<KodiPlane>> by_pass;
  for (const auto& pass : passes) {
    std::vector<KodiPlane> planes;
    for (const DrawQuad* quad : pass->quad_list) {
      std::vector<KodiPlane> local;
      if (quad->material == DrawQuad::Material::kVideoHole) {
        gfx::RectF r(quad->rect);
        local.push_back(
            {VideoHoleDrawQuad::MaterialCast(quad)->overlay_plane_id, r, r});
      } else if (quad->material == DrawQuad::Material::kAggregatedRenderPass) {
        auto it = by_pass.find(
            AggregatedRenderPassDrawQuad::MaterialCast(quad)->render_pass_id);
        if (it != by_pass.end()) {
          local = it->second;
          for (KodiPlane& lp : local) {
            lp.clip.Intersect(gfx::RectF(quad->rect));
          }
        }
      }
      const SharedQuadState* sqs = quad->shared_quad_state;
      for (KodiPlane lp : local) {
        lp.rect = sqs->quad_to_target_transform.MapRect(lp.rect);
        lp.clip = sqs->quad_to_target_transform.MapRect(lp.clip);
        if (sqs->clip_rect) {
          lp.clip.Intersect(gfx::RectF(*sqs->clip_rect));
        }
        planes.push_back(lp);
      }
    }
    if (!planes.empty()) {
      by_pass[pass->id] = std::move(planes);
    }
  }
  const AggregatedRenderPass* root = passes.back().get();
  std::vector<KodiPlane> out;
  auto it = by_pass.find(root->id);
  if (it != by_pass.end()) {
    for (KodiPlane lp : it->second) {
      lp.clip.Intersect(gfx::RectF(root->output_rect));
      if (!lp.clip.IsEmpty()) {
        out.push_back(lp);
      }
    }
  }
  KodiSendVideoGeometry(renderer, out);
}
}  // namespace
""")

patch("report per frame", """      if (!holes.empty()) {
        kodi_video_holes_[pass->id] = std::move(holes);
      }
    }
  }
}""", """      if (!holes.empty()) {
        kodi_video_holes_[pass->id] = std::move(holes);
      }
    }
    // KODI_VIDEO_GEOMETRY
    KodiReportVideoGeometry(this, *current_frame()->render_passes_in_draw_order);
  }
}""")

patch("empty set on destruction", """SkiaRenderer::~SkiaRenderer() {
""", """SkiaRenderer::~SkiaRenderer() {
  // KODI_VIDEO_GEOMETRY: this display's holes are gone (a navigation gets a
  // new display).
  if (KodiVideoHoleEnabled()) {
    KodiSendVideoGeometry(this, {}, /*destroyed=*/true);
  }
""")

inc = '#include "components/viz/service/display/skia_renderer.h"\n'
patch("includes", inc + "\n#include <stdlib.h>\n", inc + """
#include <stdlib.h>
// KODI_VIDEO_GEOMETRY
#include <stddef.h>
#if BUILDFLAG(IS_WIN)
#include <windows.h>
#include "base/command_line.h"
#include "base/strings/string_number_conversions.h"
#else
#include <sys/socket.h>
#include <sys/un.h>
#endif

#include "base/containers/flat_map.h"
#include "base/no_destructor.h"
#include "base/strings/stringprintf.h"
#include "base/unguessable_token.h"
#include "components/viz/common/quads/video_hole_draw_quad.h"
""")
p.write_text(s)
patch_transport()
print("done")
