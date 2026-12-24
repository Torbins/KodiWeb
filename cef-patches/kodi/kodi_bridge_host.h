// Kodi media bridge host (browser process): opens the sockets the renderer's
// media bridge may not open itself under the sandbox (kodi_bridge.mojom).

#ifndef CEF_LIBCEF_BROWSER_KODI_KODI_BRIDGE_HOST_H_
#define CEF_LIBCEF_BROWSER_KODI_KODI_BRIDGE_HOST_H_

#include "services/service_manager/public/cpp/binder_registry.h"

namespace kodi {

// From ContentBrowserClient::ExposeInterfacesToRenderer, once per render
// process (|render_process_id|). Does nothing unless the media bridge is
// enabled.
void ExposeBridgeHost(service_manager::BinderRegistry* registry,
                      int render_process_id);

}  // namespace kodi

#endif  // CEF_LIBCEF_BROWSER_KODI_KODI_BRIDGE_HOST_H_
