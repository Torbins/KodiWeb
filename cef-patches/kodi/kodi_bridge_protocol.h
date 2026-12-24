// Wire protocol between the CEF "Kodi bridge" renderer (Chromium side) and the
// Kodi inputstream.cefbridge addon. Shared verbatim by both sides; plain C++,
// no Chromium or Kodi dependencies.
//
// Transport: Unix stream socket. The renderer listens at <path> and asks Kodi
// (JSON-RPC Player.Open) to play "cefbridge://<path>"; the addon connects.
//
// Framing: every message is a MsgHeader followed by `len` payload bytes.
// All integers little-endian (both ends are x86_64/aarch64 Linux).
//
// Renderer -> addon:
//   kConfig    ConfigPayload + extradata[extradata_len]   (one per stream)
//   kConfigEnd (no payload)   all streams declared, playback may start
//   kSample    SamplePayload + data
//   kFlush     (no payload)   drop everything queued; wait for kStart
//   kStart     StartPayload   samples from here on belong to the new position
//   kEos       EosPayload     stream finished
//
// Addon -> renderer: nothing yet (Kodi is controlled via JSON-RPC).

#ifndef KODI_BRIDGE_PROTOCOL_H_
#define KODI_BRIDGE_PROTOCOL_H_

#include <stdint.h>

namespace kodi_bridge {

constexpr uint32_t kMagic = 0x3152424B;  // "KBR1"
constexpr uint32_t kMaxPayload = 32 * 1024 * 1024;

enum MsgType : uint16_t {
  kConfig = 1,
  kConfigEnd = 2,
  kSample = 3,
  kFlush = 4,
  kStart = 5,
  kEos = 6,
};

enum StreamKind : uint32_t { kVideo = 1, kAudio = 2 };

#pragma pack(push, 1)
struct MsgHeader {
  uint32_t magic;
  uint16_t type;
  uint16_t reserved;
  uint32_t len;  // payload bytes following this header
};

struct ConfigPayload {
  uint32_t stream_id;   // 1 = video, 2 = audio
  uint32_t kind;        // StreamKind
  char codec[16];       // Chromium codec name: h264, hevc, aac, opus, ...
  int32_t profile;      // Chromium VideoCodecProfile / AudioCodecProfile
  uint32_t width;       // video
  uint32_t height;      // video
  uint32_t channels;    // audio
  uint32_t sample_rate; // audio
  uint32_t bits_per_sample;
  int64_t codec_delay;  // audio, in samples (Opus)
  int64_t seek_preroll_us;
  uint32_t extradata_len;
};

enum SampleFlags : uint32_t { kKeyFrame = 1, kEncrypted = 2 };

struct SamplePayload {
  uint32_t stream_id;
  uint32_t flags;    // SampleFlags
  int64_t pts_us;
  int64_t dur_us;
};

struct StartPayload {
  int64_t time_us;
};

struct EosPayload {
  uint32_t stream_id;
};
#pragma pack(pop)

static_assert(sizeof(MsgHeader) == 12, "header layout");

}  // namespace kodi_bridge

#endif  // KODI_BRIDGE_PROTOCOL_H_
