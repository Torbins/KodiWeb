#!/usr/bin/env python3
"""Install the Kodi media bridge into the CEF tree (idempotent).

Copies kodi/kodi_media_bridge.{h,cc} into cef/libcef/renderer/kodi/ and hooks
them into ChromeContentRendererClientCef (GetBaseRendererFactory +
IsDecoderSupportedVideoType, which keeps Chromium's codecs for sites in
compatibility mode) and cef/BUILD.gn. Copies kodi/kodi_video_switch.*
(browser side: one playing video at a time) into cef/libcef/browser/kodi/ and
attaches it in CefBrowserContentsDelegate::ObserveWebContents. Copies
kodi/kodi_bridge_host.* and kodi/kodi_bridge.mojom (the browser process opens
the bridge's sockets, so renderers can be sandboxed) and exposes the host to
renderers in ChromeContentBrowserClientCef::ExposeInterfacesToRenderer.
Everything is a no-op at runtime unless KODI_MEDIA_BRIDGE is set.

Usage: apply_kodi_bridge.py <chromium/src>
"""
import pathlib
import shutil
import sys

SRC = pathlib.Path(sys.argv[1])
HERE = pathlib.Path(__file__).resolve().parent
MARK = "KODI_MEDIA_BRIDGE"
MARK_SWITCH = "KODI_VIDEO_SWITCH"

dst = SRC / "cef/libcef/renderer/kodi"
dst.mkdir(exist_ok=True)
for f in ("kodi_media_bridge.h", "kodi_media_bridge.cc", "kodi_bridge_protocol.h"):
    shutil.copy(HERE / "kodi" / f, dst / f)
    print(f"copied: {f}")
shutil.copy(HERE / "kodi" / "kodi_pipe_io_win.h", SRC / "cef/libcef/common/kodi_pipe_io_win.h")
dst = SRC / "cef/libcef/browser/kodi"
dst.mkdir(exist_ok=True)
for f in ("kodi_video_switch.h", "kodi_video_switch.cc", "kodi_bridge_host.h", "kodi_bridge_host.cc"):
    shutil.copy(HERE / "kodi" / f, dst / f)
    print(f"copied: {f}")
shutil.copy(HERE / "kodi" / "kodi_bridge.mojom", SRC / "cef/libcef/common/mojom/kodi_bridge.mojom")
print("copied: kodi_bridge.mojom")
MARK_HOST = "KODI_BRIDGE_HOST"


def edit(rel, pairs, mark=MARK):
    p = SRC / rel
    s = p.read_text()
    if mark in s:
        print(f"skip (already patched): {rel}")
        return
    for old, new in pairs:
        if s.count(old) != 1:
            sys.exit(f"anchor not unique/found in {rel}:\n{old}")
        s = s.replace(old, new)
    p.write_text(s)
    print(f"patched: {rel}")


edit("cef/libcef/renderer/chrome/chrome_content_renderer_client_cef.h", [
    ("""  void ExposeInterfacesToBrowser(mojo::BinderMap* binders) override;
""",
     """  void ExposeInterfacesToBrowser(mojo::BinderMap* binders) override;
  // KODI_MEDIA_BRIDGE
  std::unique_ptr<media::RendererFactory> GetBaseRendererFactory(
      content::RenderFrame* render_frame,
      media::MediaLog* media_log,
      media::DecoderFactory* decoder_factory,
      base::RepeatingCallback<media::GpuVideoAcceleratorFactories*()>
          get_gpu_factories_cb,
      int element_id) override;
  bool IsDecoderSupportedVideoType(const media::VideoType& type) override;
"""),
])

edit("cef/libcef/renderer/chrome/chrome_content_renderer_client_cef.cc", [
    ('#include "cef/libcef/renderer/chrome/chrome_content_renderer_client_cef.h"\n',
     '''#include "cef/libcef/renderer/chrome/chrome_content_renderer_client_cef.h"

// KODI_MEDIA_BRIDGE
#include "cef/libcef/renderer/kodi/kodi_media_bridge.h"
#include "media/base/renderer_factory.h"
'''),
    ("""void ChromeContentRendererClientCef::ExposeInterfacesToBrowser(
    mojo::BinderMap* binders) {""",
     """std::unique_ptr<media::RendererFactory>
ChromeContentRendererClientCef::GetBaseRendererFactory(
    content::RenderFrame* render_frame,
    media::MediaLog* media_log,
    media::DecoderFactory* decoder_factory,
    base::RepeatingCallback<media::GpuVideoAcceleratorFactories*()>
        get_gpu_factories_cb,
    int element_id) {
  if (kodi::IsMediaBridgeEnabled()) {
    return kodi::CreateBridgeRendererFactory(media_log, decoder_factory,
                                             get_gpu_factories_cb, element_id);
  }
  return ChromeContentRendererClient::GetBaseRendererFactory(
      render_frame, media_log, decoder_factory,
      std::move(get_gpu_factories_cb), element_id);
}

bool ChromeContentRendererClientCef::IsDecoderSupportedVideoType(
    const media::VideoType& type) {
  if (kodi::IsMediaBridgeEnabled()) {
    return kodi::IsBridgeVideoTypeSupported(type);
  }
  return ChromeContentRendererClient::IsDecoderSupportedVideoType(type);
}

void ChromeContentRendererClientCef::ExposeInterfacesToBrowser(
    mojo::BinderMap* binders) {"""),
])

# Compatibility mode (KODI_BRIDGE_SITE): a render process whose site is in the
# user's list keeps Chromium's codec list (and player, kodi_media_bridge.cc);
# the browser side needs the render process id to look up its site. Separate
# marks, so trees patched before them get them too.
edit("cef/libcef/renderer/chrome/chrome_content_renderer_client_cef.cc", [
    ("""  if (kodi::IsMediaBridgeEnabled()) {
    return kodi::IsBridgeVideoTypeSupported(type);
  }""",
     """  // KODI_BRIDGE_SITE: sites in compatibility mode get Chromium's codecs.
  if (kodi::IsMediaBridgeEnabled() && !kodi::SiteUsesChromiumMedia()) {
    return kodi::IsBridgeVideoTypeSupported(type);
  }"""),
], mark="KODI_BRIDGE_SITE")

edit("cef/BUILD.gn", [
    ("""    "libcef/renderer/chrome/chrome_content_renderer_client_cef.h",
""",
     """    "libcef/renderer/chrome/chrome_content_renderer_client_cef.h",
    # KODI_MEDIA_BRIDGE
    "libcef/renderer/kodi/kodi_bridge_protocol.h",
    "libcef/renderer/kodi/kodi_media_bridge.cc",
    "libcef/renderer/kodi/kodi_media_bridge.h",
"""),
])
edit("cef/libcef/browser/browser_contents_delegate.cc", [
    ('#include "cef/libcef/browser/browser_contents_delegate.h"\n',
     '''#include "cef/libcef/browser/browser_contents_delegate.h"

// KODI_VIDEO_SWITCH
#include "cef/libcef/browser/kodi/kodi_video_switch.h"
'''),
    ("""  if (new_contents) {
    // Chrome may attach the browser host before initializing TabFeatures.""",
     """  if (new_contents) {
    kodi::AttachVideoSwitch(new_contents);  // KODI_VIDEO_SWITCH
    // Chrome may attach the browser host before initializing TabFeatures."""),
], mark=MARK_SWITCH)

edit("cef/BUILD.gn", [
    ("""    "libcef/browser/browser_contents_delegate.cc",
""",
     """    "libcef/browser/browser_contents_delegate.cc",
    # KODI_VIDEO_SWITCH
    "libcef/browser/kodi/kodi_video_switch.cc",
    "libcef/browser/kodi/kodi_video_switch.h",
"""),
], mark=MARK_SWITCH)

# The browser process opens the bridge's sockets (kodi_bridge.mojom), so the
# renderer can run sandboxed.
edit("cef/libcef/common/mojom/BUILD.gn", [
    ('  sources = [ "cef.mojom" ]\n',
     '''  sources = [
    "cef.mojom",
    "kodi_bridge.mojom",  # KODI_BRIDGE_HOST
  ]
'''),
], mark=MARK_HOST)
edit("cef/BUILD.gn", [
    ("""    "libcef/browser/kodi/kodi_video_switch.h",
""",
     """    "libcef/browser/kodi/kodi_video_switch.h",
    # KODI_BRIDGE_HOST
    "libcef/browser/kodi/kodi_bridge_host.cc",
    "libcef/browser/kodi/kodi_bridge_host.h",
"""),
], mark=MARK_HOST)
edit("cef/libcef/browser/chrome/chrome_content_browser_client_cef.cc", [
    ('#include "cef/libcef/browser/chrome/chrome_content_browser_client_cef.h"\n',
     '''#include "cef/libcef/browser/chrome/chrome_content_browser_client_cef.h"

// KODI_BRIDGE_HOST
#include "cef/libcef/browser/kodi/kodi_bridge_host.h"
'''),
    ("""  CefBrowserManager::ExposeInterfacesToRenderer(registry, associated_registry,
                                                host);
""",
     """  CefBrowserManager::ExposeInterfacesToRenderer(registry, associated_registry,
                                                host);
  kodi::ExposeBridgeHost(registry);
"""),
], mark=MARK_HOST)
edit("cef/libcef/browser/chrome/chrome_content_browser_client_cef.cc", [
    ("""  kodi::ExposeBridgeHost(registry);
""",
     """  kodi::ExposeBridgeHost(registry, host->GetDeprecatedID());  // KODI_BRIDGE_SITE
"""),
], mark="KODI_BRIDGE_SITE")
print("done")
