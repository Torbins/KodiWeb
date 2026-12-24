// Kodi media bridge: renderer-side hook that takes demuxed A/V samples
// from Chromium's media pipeline instead of decoding them in Chromium.
//
// Enabled only when the env var KODI_MEDIA_BRIDGE is set (inherited by the
// renderer processes):
//   KODI_MEDIA_BRIDGE=1              enable the bridge renderer
//   KODI_VIDEO_CODECS=h264,hevc      example video codec allowlist; KodiWeb
//                                    sets it from the browser's codec filter
//
// Kodi opens a cefbridge:// URL over its local JSON-RPC service (TCP 9090).
// The inputstream addon receives samples over a Unix socket on Linux or
// a named pipe on Windows; the page's clock follows Kodi's player time.
// The browser process sets up the transport for the sandboxed renderer
// through kodi_bridge.mojom (cef/libcef/browser/kodi/kodi_bridge_host.cc).

#ifndef CEF_LIBCEF_RENDERER_KODI_KODI_MEDIA_BRIDGE_H_
#define CEF_LIBCEF_RENDERER_KODI_KODI_MEDIA_BRIDGE_H_

#include <memory>

#include "base/functional/callback.h"
#include "media/base/media_types.h"
#include "media/base/renderer_factory.h"

namespace media {
class DecoderFactory;
class GpuVideoAcceleratorFactories;
class MediaLog;
}  // namespace media

namespace kodi {

// True when KODI_MEDIA_BRIDGE is set to a non-empty value other than "0".
bool IsMediaBridgeEnabled();

// Codec policy used by the content renderer client when the bridge is on
// and SiteUsesChromiumMedia() is false: KODI_VIDEO_CODECS.
bool IsBridgeVideoTypeSupported(const media::VideoType& type);

// Compatibility mode: true when the site this render process is locked to is
// in the user's list (cefhost --kodi-compat-sites). Its media is played by
// Chromium and it gets Chromium's own codec list. False while not known yet
// (asked again then). Any thread.
bool SiteUsesChromiumMedia();

// Factory installed through ContentRendererClient::GetBaseRendererFactory().
// Media with a video stream goes to Kodi; audio-only media (e.g. YouTube's
// short helper clips) is played by Chromium's default renderer, and so is
// video encrypted for Widevine and all media of a site in compatibility mode.
std::unique_ptr<media::RendererFactory> CreateBridgeRendererFactory(
    media::MediaLog* media_log,
    media::DecoderFactory* decoder_factory,
    base::RepeatingCallback<media::GpuVideoAcceleratorFactories*()>
        get_gpu_factories_cb,
    int element_id);

}  // namespace kodi

#endif  // CEF_LIBCEF_RENDERER_KODI_KODI_MEDIA_BRIDGE_H_
