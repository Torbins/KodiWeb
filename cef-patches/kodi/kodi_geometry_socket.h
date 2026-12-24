// Video hole geometry socket (browser process).
//
// viz (GPU process) reports where each video hole lands to cefhost over a unix
// datagram socket (cef-patches/apply_video_geometry.py). The GPU sandbox
// forbids socket() and connect(), so the browser process connects the socket
// to cefhost's receiver (KODI_VIDEO_GEOMETRY) and maps it into every GPU
// process it launches; viz only send()s on it.

#ifndef CEF_LIBCEF_BROWSER_KODI_KODI_GEOMETRY_SOCKET_H_
#define CEF_LIBCEF_BROWSER_KODI_KODI_GEOMETRY_SOCKET_H_

namespace base {
class CommandLine;
}

namespace content {
class PosixFileDescriptorInfo;
}

namespace kodi {

// From ContentBrowserClient::GetAdditionalMappedFilesForChildProcess. Does
// nothing for other process types, or when KODI_VIDEO_GEOMETRY is not set.
void MapVideoGeometrySocket(const base::CommandLine& command_line,
                            content::PosixFileDescriptorInfo* mappings);

}  // namespace kodi

#endif  // CEF_LIBCEF_BROWSER_KODI_KODI_GEOMETRY_SOCKET_H_
