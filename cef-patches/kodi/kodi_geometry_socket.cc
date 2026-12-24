// Video hole geometry socket (browser process). See kodi_geometry_socket.h.

#ifdef UNSAFE_BUFFERS_BUILD
#pragma allow_unsafe_buffers
#endif

#include "cef/libcef/browser/kodi/kodi_geometry_socket.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "base/command_line.h"
#include "base/logging.h"
#include "content/public/browser/posix_file_descriptor_info.h"
#include "content/public/common/content_descriptors.h"
#include "content/public/common/content_switches.h"

namespace kodi {
namespace {

// The key of the socket in the GPU process's base::GlobalDescriptors. viz
// cannot include content headers, so apply_video_geometry.py hard-codes it.
constexpr int kVideoGeometryDescriptor = kContentIPCDescriptorMax + 32;
static_assert(kVideoGeometryDescriptor == 232,
              "update KODI_GEOMETRY_FD in apply_video_geometry.py");

// One socket for the browser's lifetime, shared (dup'ed) into each GPU
// process, also a restarted one. cefhost's receiver lives as long.
int GeometrySocket() {
  static const int fd = [] {
    const char* name = getenv("KODI_VIDEO_GEOMETRY");
    const size_t n = name ? strlen(name) : 0;
    sockaddr_un addr{};
    if (n < 2 || n >= sizeof(addr.sun_path)) {
      return -1;
    }
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, name, n);
    if (name[0] == '@') {
      addr.sun_path[0] = 0;  // abstract namespace
    }
    const int s = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (s >= 0 &&
        connect(s, reinterpret_cast<sockaddr*>(&addr),
                static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + n)) ==
            0) {
      return s;
    }
    LOG(WARNING) << "[kodi-geometry] cannot connect to " << name;
    if (s >= 0) {
      close(s);
    }
    return -1;
  }();
  return fd;
}

}  // namespace

void MapVideoGeometrySocket(const base::CommandLine& command_line,
                            content::PosixFileDescriptorInfo* mappings) {
  if (command_line.GetSwitchValueASCII(switches::kProcessType) !=
      switches::kGpuProcess) {
    return;
  }
  const int fd = GeometrySocket();
  if (fd >= 0) {
    mappings->Share(kVideoGeometryDescriptor, fd);
  }
}

}  // namespace kodi
