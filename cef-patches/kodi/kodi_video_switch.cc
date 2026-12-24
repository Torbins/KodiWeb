#include "cef/libcef/browser/kodi/kodi_video_switch.h"

#include <vector>

#include "base/logging.h"
#include "cef/libcef/renderer/kodi/kodi_media_bridge.h"
#include "content/browser/media/media_web_contents_observer.h"
#include "content/browser/web_contents/web_contents_impl.h"
#include "content/public/browser/media_player_id.h"
#include "content/public/browser/web_contents_observer.h"
#include "content/public/browser/web_contents_user_data.h"
#include "media/mojo/mojom/media_player.mojom.h"

namespace kodi {
namespace {

// Tracks the playing videos of all frames of one WebContents (cross-origin
// iframes included) and pauses the others when one starts. The pause goes to
// the element itself (media::mojom::MediaPlayer::RequestPause), as the
// browser's media controls do, so the page shows it paused.
class VideoSwitch : public content::WebContentsObserver,
                    public content::WebContentsUserData<VideoSwitch> {
 public:
  ~VideoSwitch() override = default;

  void MediaStartedPlaying(const MediaPlayerInfo& info,
                           const content::MediaPlayerId& id) override {
    if (!info.has_video) {
      return;
    }
    std::erase(playing_, id);
    auto* observer = static_cast<content::WebContentsImpl*>(web_contents())
                         ->media_web_contents_observer();
    for (const content::MediaPlayerId& other : playing_) {
      if (observer->IsMediaPlayerRemoteAvailable(other)) {
        LOG(WARNING) << "[kodi-switch] a video started: pausing another one";
        observer->GetMediaPlayerRemote(other)->RequestPause(
            /*triggered_by_user=*/false);
      }
    }
    playing_.assign(1, id);
  }

  void MediaStoppedPlaying(const MediaPlayerInfo& info,
                           const content::MediaPlayerId& id,
                           MediaStoppedReason reason) override {
    std::erase(playing_, id);
  }

  void MediaDestroyed(const content::MediaPlayerId& id) override {
    std::erase(playing_, id);
  }

 private:
  friend class content::WebContentsUserData<VideoSwitch>;
  explicit VideoSwitch(content::WebContents* contents)
      : content::WebContentsObserver(contents),
        content::WebContentsUserData<VideoSwitch>(*contents) {}

  std::vector<content::MediaPlayerId> playing_;

  WEB_CONTENTS_USER_DATA_KEY_DECL();
};

WEB_CONTENTS_USER_DATA_KEY_IMPL(VideoSwitch);

}  // namespace

void AttachVideoSwitch(content::WebContents* contents) {
  if (contents && IsMediaBridgeEnabled()) {
    VideoSwitch::CreateForWebContents(contents);
  }
}

}  // namespace kodi
