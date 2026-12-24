// Kodi video switch (browser process): Kodi plays one video at a time, so
// when a video starts playing in a page, the page's other playing videos are
// paused (KODI_MEDIA_BRIDGE only). Their bridge renderers lose Kodi to the new
// video; playing one of them again restarts it there (kodi_media_bridge.cc).

#ifndef CEF_LIBCEF_BROWSER_KODI_KODI_VIDEO_SWITCH_H_
#define CEF_LIBCEF_BROWSER_KODI_KODI_VIDEO_SWITCH_H_

namespace content {
class WebContents;
}

namespace kodi {

// Idempotent; does nothing unless the media bridge is enabled.
void AttachVideoSwitch(content::WebContents* contents);

}  // namespace kodi

#endif  // CEF_LIBCEF_BROWSER_KODI_KODI_VIDEO_SWITCH_H_
