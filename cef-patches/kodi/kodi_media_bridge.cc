// Kodi media bridge renderer. See kodi_media_bridge.h.

#ifdef UNSAFE_BUFFERS_BUILD
#pragma allow_unsafe_buffers
#endif

#include "cef/libcef/renderer/kodi/kodi_media_bridge.h"

#include "build/build_config.h"
#if BUILDFLAG(IS_WIN)
#include <windows.h>
#include "base/win/scoped_handle.h"
#include "cef/libcef/common/kodi_pipe_io_win.h"
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "base/barrier_closure.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/json/json_reader.h"
#include "base/logging.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/no_destructor.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "cef/libcef/common/mojom/kodi_bridge.mojom.h"
#include "cef/libcef/renderer/kodi/kodi_bridge_protocol.h"
#include "content/public/renderer/render_thread.h"
#include "mojo/public/cpp/bindings/pending_remote.h"
#include "mojo/public/cpp/bindings/shared_remote.h"
#include "mojo/public/cpp/platform/platform_handle.h"
#include "media/base/audio_codecs.h"
#include "media/base/audio_decoder_config.h"
#include "media/base/cdm_context.h"
#include "media/base/decoder_buffer.h"
#include "media/base/demuxer_stream.h"
#include "media/base/media_log.h"
#include "media/base/media_resource.h"
#include "media/base/pipeline_status.h"
#include "media/base/renderer.h"
#include "media/base/renderer_client.h"
#include "media/base/video_codecs.h"
#include "media/base/video_decoder_config.h"
#include "media/base/video_frame.h"
#include "media/base/video_renderer_sink.h"
#include "media/base/waiting.h"
#include "media/filters/decrypting_demuxer_stream.h"
#include "media/renderers/renderer_impl_factory.h"

namespace kodi {

namespace {

namespace kb = kodi_bridge;

constexpr base::TimeDelta kReadAhead = base::Seconds(5);
constexpr base::TimeDelta kHaveEnough = base::Milliseconds(500);
constexpr base::TimeDelta kTick = base::Milliseconds(50);
// At end of stream, a Kodi clock that has not moved for this long means
// playback is over. Kodi's clock stops ~0.25 s short of the last timestamp,
// so near the end a shorter stall is enough (the clock is polled every 200 ms).
constexpr base::TimeDelta kEosStall = base::Milliseconds(1500);
constexpr base::TimeDelta kEosStallNearEnd = base::Milliseconds(400);
constexpr base::TimeDelta kNearEnd = base::Seconds(1);
constexpr size_t kMaxQueuedBytes = 16 * 1024 * 1024;
// A decrypting stream that waits this long for a key makes the player start
// over with Chromium's renderer: a safety net for keys that allow
// decrypt-and-decode inside the CDM only. Widevine video never gets here
// (IsOutOfProcessCdm()).
constexpr base::TimeDelta kKeyWaitFallback = base::Seconds(5);

std::atomic<int> g_instance_counter{0};

// The browser process opens our sockets (kodi_bridge.mojom): the renderer
// sandbox forbids socket(), connect(), bind(), listen() and accept(). Bound on
// the main thread by CreateBridgeRendererFactory(), before any connection
// exists; the connections' own threads make sync calls on it.
mojo::SharedRemote<mojom::KodiBridgeHost>& BridgeHost() {
  static base::NoDestructor<mojo::SharedRemote<mojom::KodiBridgeHost>> remote;
  return *remote;
}

void BindBridgeHost() {
  mojo::SharedRemote<mojom::KodiBridgeHost>& remote = BridgeHost();
  if (remote.is_bound()) {
    return;
  }
  mojo::PendingRemote<mojom::KodiBridgeHost> pending;
  content::RenderThread::Get()->BindHostReceiver(
      pending.InitWithNewPipeAndPassReceiver());
  remote.Bind(std::move(pending), base::ThreadPool::CreateSequencedTaskRunner({}));
}

// Compatibility mode: is this render process's site in the user's list? The
// browser process knows the site the process is locked to (kodi_bridge.mojom
// KodiSiteHost). Bound on the main thread; usable from any thread once bound.
mojo::SharedRemote<mojom::KodiSiteHost>& SiteHost() {
  static base::NoDestructor<mojo::SharedRemote<mojom::KodiSiteHost>> remote;
  return *remote;
}
std::atomic<bool> g_site_host_bound{false};
// -1: not known yet (no answer, or the process is not locked to a site yet).
std::atomic<int> g_chromium_site{-1};

void BindSiteHost() {
  if (g_site_host_bound || !content::RenderThread::IsMainThread()) {
    return;
  }
  mojo::PendingRemote<mojom::KodiSiteHost> pending;
  content::RenderThread::Get()->BindHostReceiver(
      pending.InitWithNewPipeAndPassReceiver());
  SiteHost().Bind(std::move(pending),
                  base::ThreadPool::CreateSequencedTaskRunner({}));
  g_site_host_bound = true;
}

// The bridge's two byte streams: a unix socket fd there, a named-pipe
// HANDLE here (the browser process passes pipe ends over Mojo).
#if BUILDFLAG(IS_WIN)
using BridgeHandle = HANDLE;
inline const BridgeHandle kInvalidBridgeHandle = INVALID_HANDLE_VALUE;
#else
using BridgeHandle = int;
constexpr BridgeHandle kInvalidBridgeHandle = -1;
#endif

// Takes the stream handle out of a handle from the browser; invalid if none.
BridgeHandle TakeBridgeHandle(mojo::PlatformHandle handle) {
#if BUILDFLAG(IS_WIN)
  return handle.is_valid() ? handle.ReleaseHandle() : INVALID_HANDLE_VALUE;
#else
  return handle.is_valid() ? handle.TakeFD().release() : -1;
#endif
}

// KODI_VIDEO_HOLE: the element shows a transparent hole and Kodi plays the video
// windowed underneath the page (needs the patched Kodi with the Player.Open
// "windowed" option, and apply_video_hole.py in viz).
bool VideoHoleEnabled() {
  static const bool enabled = [] {
    const char* env = getenv("KODI_VIDEO_HOLE");
    return env && *env && std::string(env) != "0";
  }();
  return enabled;
}

// KODI_BRIDGE_DRM=0: encrypted media is played by Chromium's own renderer in
// the page. Otherwise (the default) the bridge decrypts it with the page's CDM
// and sends clear samples to Kodi.
bool BridgeDrmEnabled() {
  static const bool enabled = [] {
    const char* env = getenv("KODI_BRIDGE_DRM");
    return !env || !*env || std::string(env) != "0";
  }();
  return enabled;
}

bool IsStreamEncrypted(media::DemuxerStream* stream) {
  switch (stream->type()) {
    case media::DemuxerStream::VIDEO:
      return stream->video_decoder_config().is_encrypted();
    case media::DemuxerStream::AUDIO:
      return stream->audio_decoder_config().is_encrypted();
    default:
      return false;
  }
}

bool HasEncryptedStream(media::MediaResource* media_resource) {
  for (media::DemuxerStream* stream : media_resource->GetAllStreams()) {
    if (IsStreamEncrypted(stream)) {
      return true;
    }
  }
  return false;
}

bool HasEncryptedVideo(media::MediaResource* media_resource) {
  media::DemuxerStream* video =
      media_resource->GetFirstStream(media::DemuxerStream::VIDEO);
  return video && IsStreamEncrypted(video);
}

// A CDM that runs in Chromium's CDM process (a library CDM: Widevine) rather
// than in the renderer (ClearKey's AesDecryptor). Its CdmContext is a MojoCdm,
// which always has a CDM id; AesDecryptor has none.
// Widevine licenses most video keys for decrypt-and-decode inside the CDM
// only. Decrypt-only of such a key (what the bridge needs: Kodi decodes) does
// not just fail: Widevine 4.10 then reports the key "internal-error", and
// pages give up (Netflix: error 7333, it closes the session). So its encrypted
// video must never reach the bridge's DecryptingDemuxerStream.
bool IsOutOfProcessCdm(media::CdmContext* cdm_context) {
  return cdm_context && cdm_context->GetCdmId().has_value();
}

const std::set<std::string>& AllowedVideoCodecs() {
  static base::NoDestructor<std::set<std::string>> codecs([] {
    std::set<std::string> s;
    const char* env = getenv("KODI_VIDEO_CODECS");
    std::string list = (env && *env) ? env : "h264,hevc";
    for (const auto& c : base::SplitString(list, ",", base::TRIM_WHITESPACE,
                                           base::SPLIT_WANT_NONEMPTY)) {
      s.insert(base::ToLowerASCII(c));
    }
    return s;
  }());
  return *codecs;
}

std::vector<uint8_t> Frame(kb::MsgType type,
                           const void* head,
                           size_t head_len,
                           base::span<const uint8_t> tail = {}) {
  kb::MsgHeader h{kb::kMagic, type, 0,
                  static_cast<uint32_t>(head_len + tail.size())};
  std::vector<uint8_t> out(sizeof(h) + head_len + tail.size());
  memcpy(out.data(), &h, sizeof(h));
  if (head_len) {
    memcpy(out.data() + sizeof(h), head, head_len);
  }
  if (!tail.empty()) {
    memcpy(out.data() + sizeof(h) + head_len, tail.data(), tail.size());
  }
  return out;
}

bool WriteAll(BridgeHandle handle, const uint8_t* p, size_t len
#if BUILDFLAG(IS_WIN)
              , HANDLE event, HANDLE stop, DWORD timeout
#endif
) {
  while (len) {
#if BUILDFLAG(IS_WIN)
    DWORD put = 0;
    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len, 1 << 20));
    if (!kodi_pipe::Transfer(handle, true, const_cast<uint8_t*>(p), chunk,
                             event, stop, timeout, put)) {
      return false;
    }
    p += put;
    len -= put;
#else
    ssize_t n = send(handle, p, len, MSG_NOSIGNAL);
    if (n <= 0) {
      return false;
    }
    p += n;
    len -= static_cast<size_t>(n);
#endif
  }
  return true;
}

// Reads up to |len| bytes, waiting at most |timeout_ms| for the first byte:
// >0 bytes read, 0 on timeout, -1 on error/closed.
int ReadSome(BridgeHandle handle, char* buf, size_t len, int timeout_ms
#if BUILDFLAG(IS_WIN)
             , HANDLE event
#endif
) {
#if BUILDFLAG(IS_WIN)
  DWORD got = 0;
  bool timed_out = false;
  if (kodi_pipe::Transfer(handle, false, buf, static_cast<DWORD>(len), event,
                          nullptr, timeout_ms, got, &timed_out)) {
    return static_cast<int>(got);
  }
  return timed_out ? 0 : -1;
#else
  pollfd p{handle, POLLIN, 0};
  if (poll(&p, 1, timeout_ms) <= 0) {
    return 0;
  }
  const ssize_t n = recv(handle, buf, len, 0);
  return n > 0 ? static_cast<int>(n) : -1;
#endif
}

// Owns the stream to inputstream.cefbridge and the JSON-RPC connection to
// Kodi (127.0.0.1:9090). Two threads do all blocking I/O: a control thread
// (JSON-RPC + clock polling) and a writer thread draining samples to the
// addon. They must stay separate: Kodi's seek waits for post-seek samples.
// The media thread only enqueues messages/commands and reads the clock.
class KodiConnection {
 public:
  struct ClockSample {
    bool valid = false;
    bool player_active = false;
    double time_s = 0;
    int speed = 0;
    base::TimeTicks sampled;
  };

  // |plane_id|: overlay plane id of the element's video hole frames. It goes
  // into the socket name, so the embedder can tell which video hole Kodi's
  // player belongs to (KODI_VIDEO_GEOMETRY reports holes by plane id).
  KodiConnection(int id, const base::UnguessableToken& plane_id)
      : id_(id), plane_id_(plane_id.ToString()) {}

  ~KodiConnection() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
      commands_.push_back({kStop, 0});
    }
    cv_.notify_all();
    // Stop Kodi's player before closing the data socket. Closing it first
    // makes the addon report end of stream, and Kodi's player then drains its
    // queues; if the page's next video opens meanwhile (a site that reloads
    // the video when it ends), Kodi's GUI thread blocks in OpenFile while the
    // drain waits for that thread to render, for up to 40 s, and the new
    // Player.Open is lost. A stopped player aborts at once instead.
    if (thread_.joinable()) {
      thread_.join();
    }
#if BUILDFLAG(IS_WIN)
    if (writer_stop_.is_valid()) {
      SetEvent(writer_stop_.get());
    }
#else
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (data_fd_ != kInvalidBridgeHandle) {
        shutdown(data_fd_, SHUT_RDWR);  // unblock a writer stuck in send()
      }
    }
#endif
    cv_.notify_all();
    if (writer_.joinable()) {
      writer_.join();
    }
#if BUILDFLAG(IS_WIN)
    if (data_fd_ != kInvalidBridgeHandle) {
      CloseHandle(data_fd_);
    }
    if (rpc_fd_ != kInvalidBridgeHandle) {
      CloseHandle(rpc_fd_);
    }
#else
    if (data_fd_ != kInvalidBridgeHandle) {
      close(data_fd_);
    }
    if (rpc_fd_ != kInvalidBridgeHandle) {
      close(rpc_fd_);
    }
#endif
  }

  void Start() {
#if BUILDFLAG(IS_WIN)
    rpc_event_.Set(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    writer_event_.Set(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    writer_stop_.Set(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!rpc_event_.is_valid() || !writer_event_.is_valid() ||
        !writer_stop_.is_valid()) {
      failed_ = true;
      return;
    }
#endif
    thread_ = std::thread([this] { Run(); });
    writer_ = std::thread([this] { WriterLoop(); });
  }

  void Send(std::vector<uint8_t> msg) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queued_bytes_ += msg.size();
      out_.push_back(std::move(msg));
    }
    cv_.notify_all();
  }

  // Before inputstream.cefbridge connects, a page seek (e.g. a resume position
  // set before play) drops the queued samples and positions, keeping only the
  // stream configs: the addon then sees the new START as the first one and
  // Kodi's clock starts there. A FLUSH + second START would instead make the
  // addon hold for a Kodi seek that never comes, after Kodi may have already
  // started its clock at the old position. Returns false once connected.
  bool DropUnsent() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (data_fd_ != kInvalidBridgeHandle || failed_) {
      return false;
    }
    std::deque<std::vector<uint8_t>> keep;
    for (auto& m : out_) {
      kb::MsgHeader h;
      memcpy(&h, m.data(), sizeof(h));
      if (h.type == kb::kConfig || h.type == kb::kConfigEnd) {
        keep.push_back(std::move(m));
      } else {
        queued_bytes_ -= m.size();
      }
    }
    out_.swap(keep);
    return true;
  }

  void Seek(double t) { Command(kSeek, t); }
  void Play(bool play) { Command(play ? kPlay : kPause, 0); }
  // Any time, also before Kodi opened the stream (then applied before the
  // first sample goes out, so a muted element is never heard).
  void SetVolume(float volume) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (volume == volume_) {
        return;
      }
      volume_ = volume;
      volume_dirty_ = true;
    }
    cv_.notify_all();
  }

  size_t queued_bytes() {
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_bytes_;
  }
  bool failed() const { return failed_; }
  // Kodi plays another stream now (another video took over, or Kodi stopped
  // ours): our player is gone, so no more commands or clock from Kodi.
  bool superseded() const { return superseded_; }
  ClockSample clock() {
    std::lock_guard<std::mutex> lock(mutex_);
    return clock_;
  }

 private:
  enum CommandType { kSeek, kPlay, kPause, kStop };
  struct CommandItem {
    CommandType type;
    double arg;
  };

  void Command(CommandType type, double arg) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      commands_.push_back({type, arg});
    }
    cv_.notify_all();
  }

  void Log(const std::string& msg) {
    LOG(WARNING) << "[kodi-bridge #" << id_ << " io] " << msg;
  }

  // --- JSON-RPC over TCP: requests by id, notifications ignored.
  bool RpcConnect() {
    mojo::PlatformHandle socket;
    if (!BridgeHost()->ConnectJsonRpc(&socket)) {
      return false;
    }
    rpc_fd_ = TakeBridgeHandle(std::move(socket));
    return rpc_fd_ != kInvalidBridgeHandle;
  }

  // Removes and returns the first complete top-level JSON object in rpc_buf_.
  std::optional<std::string> TakeObject() {
    size_t start = rpc_buf_.find('{');
    if (start == std::string::npos) {
      rpc_buf_.clear();
      return std::nullopt;
    }
    int depth = 0;
    bool in_str = false, esc = false;
    for (size_t i = start; i < rpc_buf_.size(); ++i) {
      char c = rpc_buf_[i];
      if (in_str) {
        if (esc) {
          esc = false;
        } else if (c == '\\') {
          esc = true;
        } else if (c == '"') {
          in_str = false;
        }
      } else if (c == '"') {
        in_str = true;
      } else if (c == '{') {
        ++depth;
      } else if (c == '}' && --depth == 0) {
        std::string obj = rpc_buf_.substr(start, i - start + 1);
        rpc_buf_.erase(0, i + 1);
        return obj;
      }
    }
    return std::nullopt;
  }

  // Sends a request without waiting; its response is skipped by later Rpc().
  int RpcSend(const std::string& method, const std::string& params_json) {
    int id = ++rpc_id_;
    std::string req = base::StringPrintf(
        "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"%s\"%s%s}", id,
        method.c_str(), params_json.empty() ? "" : ",\"params\":",
        params_json.c_str());
    return WriteAll(rpc_fd_, reinterpret_cast<const uint8_t*>(req.data()),
                     req.size()
#if BUILDFLAG(IS_WIN)
                     , rpc_event_.get(), nullptr, 5000
#endif
                     )
               ? id
               : -1;
  }

  std::optional<base::Value> Rpc(const std::string& method,
                                 const std::string& params_json) {
    int id = RpcSend(method, params_json);
    if (id < 0) {
      return std::nullopt;
    }
    const base::TimeTicks deadline = base::TimeTicks::Now() + base::Seconds(5);
    while (base::TimeTicks::Now() < deadline) {
      // Kodi sends responses and notifications as concatenated JSON objects.
      while (std::optional<std::string> obj = TakeObject()) {
        auto v = base::JSONReader::Read(*obj, base::JSON_PARSE_RFC);
        if (v && v->is_dict() && v->GetDict().FindInt("id") == id) {
          return v;
        }
      }
      char buf[16384];
      const int n = ReadSome(rpc_fd_, buf, sizeof(buf), 200
#if BUILDFLAG(IS_WIN)
                             , rpc_event_.get()
#endif
      );
      if (n < 0) {
        return std::nullopt;
      }
      if (n > 0) {
        rpc_buf_.append(buf, static_cast<size_t>(n));
      }
    }
    return std::nullopt;
  }

  // Kodi's JSON-RPC version as major * 1000 + minor, 0 if unknown. Cached per
  // process once Kodi answered, so it still holds while Kodi is too busy to
  // answer (the case "requirepath" is for).
  int KodiJsonRpcVersion() {
    static std::atomic<int> version{-1};
    if (version >= 0) {
      return version;
    }
    auto r = Rpc("JSONRPC.Version", "");
    const base::DictValue* v =
        r ? r->GetDict().FindDictByDottedPath("result.version") : nullptr;
    if (!v) {
      return 0;
    }
    int major = v->FindInt("major").value_or(0);
    int minor = v->FindInt("minor").value_or(0);
    version = major * 1000 + minor;
    Log(base::StringPrintf("Kodi JSON-RPC %d.%d, requirepath %s, stream volume %s",
                           major, minor, version >= 13007 ? "on" : "off",
                           version >= 13009 ? "on" : "off"));
    return version;
  }
  // Player.Open option "requirepath" (kodi-999.02).
  bool KodiSupportsRequirePath() { return KodiJsonRpcVersion() >= 13007; }
  // Player.SetStreamVolume (kodi-999.08).
  bool KodiSupportsStreamVolume() { return KodiJsonRpcVersion() >= 13009; }

  // Sends the element's volume if it changed (control thread, once Kodi's
  // player plays our stream). Keeps it pending while the player id is unknown.
  void ApplyVolume() {
    float volume;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!volume_dirty_) {
        return;
      }
      volume = volume_;
    }
    if (superseded_ || !KodiSupportsStreamVolume()) {
      return;
    }
    if (player_id_ < 0) {
      PollClock();
    }
    if (player_id_ < 0 || !OwnsPlayer()) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      volume_dirty_ = volume_ != volume;  // changed again meanwhile
    }
    Log(base::StringPrintf("Player.SetStreamVolume %.2f", volume));
    RpcSend("Player.SetStreamVolume",
            base::StringPrintf("{\"playerid\":%d,\"volume\":%.3f}", player_id_,
                               volume));
  }

  // Kodi answered and has no active player.
  bool KodiPlaysNothing() {
    auto r = Rpc("Player.GetActivePlayers", "");
    const base::ListValue* list = r ? r->GetDict().FindList("result") : nullptr;
    return list && list->empty();
  }

  void Supersede(const std::string& why) {
    if (superseded_) {
      return;
    }
    Log("lost Kodi's player: " + why);
    superseded_ = true;
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = ClockSample();
  }

  // inputstream.cefbridge never writes to us: readable means Kodi closed our
  // stream (it opened another video, or stopped).
  bool StreamClosed() {
    if (stream_fd_ == kInvalidBridgeHandle) {
      return false;
    }
#if BUILDFLAG(IS_WIN)
    DWORD avail = 0;
    if (!PeekNamedPipe(stream_fd_, nullptr, 0, nullptr, &avail, nullptr)) {
      return true;  // broken pipe: the addon is gone
    }
    return avail > 0;  // the addon never writes: readable means closed
#else
    pollfd ph{stream_fd_, POLLIN, 0};
    return poll(&ph, 1, 0) > 0 && (ph.revents & (POLLIN | POLLHUP | POLLERR));
#endif
  }

  // Kodi's video player plays our stream (checked before every command: its
  // player id is the same for every stream).
  bool OwnsPlayer() {
    auto r = Rpc("Player.GetItem",
                 base::StringPrintf("{\"playerid\":%d,\"properties\":[\"file\"]}",
                                    std::max(player_id_, 0)));
    const std::string* file =
        r ? r->GetDict().FindStringByDottedPath("result.item.file") : nullptr;
    if (!file) {
      return true;  // no answer: keep the old behaviour
    }
    if (file->find(path_) != std::string::npos) {
      item_seen_ = true;
      return true;
    }
    // Until Kodi names our item once, it still reports the previous one (or
    // none) while it opens our stream: a slow disk makes that take seconds.
    // The stream Kodi keeps open is the truth then.
    if (!item_seen_ && stream_fd_ != kInvalidBridgeHandle && !StreamClosed()) {
      return true;
    }
    Supersede("Kodi plays " + *file);
    return false;
  }

  void PollClock() {
    if (superseded_) {
      return;
    }
    if (player_id_ < 0) {
      auto r = Rpc("Player.GetActivePlayers", "");
      if (r) {
        const base::ListValue* list = r->GetDict().FindList("result");
        if (list) {
          for (const auto& p : *list) {
            const std::string* type = p.GetDict().FindString("type");
            if (type && *type == "video") {
              player_id_ = p.GetDict().FindInt("playerid").value_or(-1);
            }
          }
        }
      }
    }
    ClockSample s;
    s.sampled = base::TimeTicks::Now();
    if (player_id_ >= 0) {
      auto r = Rpc("Player.GetProperties",
                   base::StringPrintf("{\"playerid\":%d,\"properties\":[\"time\","
                                      "\"speed\"]}",
                                      player_id_));
      const base::DictValue* res =
          r ? r->GetDict().FindDict("result") : nullptr;
      if (res) {
        const base::DictValue* t = res->FindDict("time");
        s.valid = s.player_active = t != nullptr;
        if (t) {
          s.time_s = t->FindInt("hours").value_or(0) * 3600.0 +
                     t->FindInt("minutes").value_or(0) * 60.0 +
                     t->FindInt("seconds").value_or(0) +
                     t->FindInt("milliseconds").value_or(0) / 1000.0;
        }
        s.speed = res->FindInt("speed").value_or(0);
      } else if (opened_) {
        player_id_ = -1;  // player went away (stopped / ended)
      }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    clock_ = s;
  }

  void RunCommand(const CommandItem& c) {
    // Never act on another stream's player (kStop at our destruction would
    // stop the video that took over).
    if (superseded_) {
      return;
    }
    if (player_id_ < 0 && c.type != kStop) {
      PollClock();
    }
    if (!OwnsPlayer()) {
      return;
    }
    // Fire-and-forget: e.g. Player.Seek only replies once Kodi has the new
    // samples, which keep flowing on the writer thread meanwhile.
    switch (c.type) {
      case kSeek: {
        int ms = static_cast<int>(c.arg * 1000);
        Log(base::StringPrintf("Player.Seek %.3f", c.arg));
        RpcSend("Player.Seek",
            base::StringPrintf(
                "{\"playerid\":%d,\"value\":{\"time\":{\"hours\":%d,"
                "\"minutes\":%d,\"seconds\":%d,\"milliseconds\":%d}}}",
                std::max(player_id_, 0), ms / 3600000, ms / 60000 % 60,
                ms / 1000 % 60, ms % 1000));
        break;
      }
      case kPlay:
      case kPause:
        RpcSend("Player.PlayPause",
            base::StringPrintf("{\"playerid\":%d,\"play\":%s}",
                               std::max(player_id_, 0),
                               c.type == kPlay ? "true" : "false"));
        break;
      case kStop:
        // Waits for Kodi to stop it (see ~KodiConnection).
        if (opened_ && player_id_ >= 0) {
          Log("Player.Stop");
          Rpc("Player.Stop",
              base::StringPrintf("{\"playerid\":%d}", player_id_));
        }
        break;
    }
  }

  bool Stopping() {
    std::lock_guard<std::mutex> lock(mutex_);
    return stop_;
  }

  void Run() {
    // The browser process listens on the unix socket for us and names it
    // (/tmp/kodibridge-<pid>-<n>-<plane id>.sock).
    std::string path;
    if (!BridgeHost()->Listen(plane_id_, &path) || path.empty() ||
        !RpcConnect()) {
      Log("setup failed (socket or Kodi JSON-RPC 127.0.0.1:9090)");
      if (!path.empty()) {
        BridgeHost()->Unlisten(path);
      }
      Fail();
      return;
    }
    path_ = path;
    // Player.Open is only queued on Kodi's GUI thread. If that is busy, the
    // request may run after we gave up and unlinked the socket; patched Kodi
    // (JSON-RPC >= 13.7) then drops it instead of stopping current playback
    // and showing "Playback failed".
    std::string options;
    if (VideoHoleEnabled()) {
      options += "\"windowed\":true";
    }
    if (KodiSupportsRequirePath()) {
      options += base::StringPrintf("%s\"requirepath\":\"%s\"",
                                    options.empty() ? "" : ",", path.c_str());
    }
    // It only replies once the addon opened the stream, which needs our
    // CONFIG messages, so do not wait for the reply.
    const std::string open_params = base::StringPrintf(
        "{\"item\":{\"file\":\"cefbridge://%s\"}%s%s%s}", path.c_str(),
        options.empty() ? "" : ",\"options\":{", options.c_str(),
        options.empty() ? "" : "}");
    RpcSend("Player.Open", open_params);
    Log("Player.Open cefbridge://" + path);
    // A Player.Open that lands while Kodi's previous player is still ending
    // (the page started the next video right at the end of the last one) is
    // lost: the old player's "playback ended" closes the new file before it
    // opens. If Kodi then plays nothing, ask once more.
    const base::TimeTicks deadline = base::TimeTicks::Now() + base::Seconds(20);
    base::TimeTicks retry_at = base::TimeTicks::Now() + base::Seconds(3);
    BridgeHandle fd = kInvalidBridgeHandle;
    while (!Stopping()) {
      base::TimeTicks now = base::TimeTicks::Now();
      if (now >= deadline) {
        break;
      }
      base::TimeTicks until = retry_at.is_null() ? deadline
                                                 : std::min(deadline, retry_at);
      // The host waits at most 250 ms per call.
      int ms = static_cast<int>((until - now).InMilliseconds()) + 1;
      mojo::PlatformHandle stream;
      if (!BridgeHost()->Accept(path, static_cast<uint32_t>(ms), &stream)) {
        break;  // the browser process is gone
      }
      fd = TakeBridgeHandle(std::move(stream));
      if (fd != kInvalidBridgeHandle) {
        break;
      }
      if (!retry_at.is_null() && base::TimeTicks::Now() >= retry_at) {
        retry_at = base::TimeTicks();
        if (KodiPlaysNothing()) {
          Log("Kodi plays nothing: Player.Open was lost, retrying");
          RpcSend("Player.Open", open_params);
        }
      }
    }
    if (fd == kInvalidBridgeHandle) {
      // Remove the socket name: a late Player.Open is then dropped by Kodi.
      BridgeHost()->Unlisten(path);
      Log("Kodi did not connect");
      Fail();
      return;
    }
    opened_ = true;
    stream_fd_ = fd;
    Log("inputstream.cefbridge connected");
    // Before the writer sends samples: a muted element stays silent.
    ApplyVolume();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      data_fd_ = fd;
    }
    cv_.notify_all();

    base::TimeTicks next_poll;
    while (true) {
      std::deque<CommandItem> cmds;
      bool stop;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait_for(lock, std::chrono::milliseconds(100), [this] {
          return stop_ || !commands_.empty() || volume_dirty_;
        });
        cmds.swap(commands_);
        stop = stop_;
      }
      if (!superseded_ && !stop && StreamClosed()) {
        Supersede("Kodi closed our stream");
      }
      for (const auto& c : cmds) {
        RunCommand(c);
      }
      if (stop) {
        break;
      }
      ApplyVolume();
      if (base::TimeTicks::Now() >= next_poll) {
        PollClock();
        next_poll = base::TimeTicks::Now() + base::Milliseconds(200);
      }
    }
  }

  void WriterLoop() {
    bool ok = true;
    while (true) {
      std::deque<std::vector<uint8_t>> out;
      BridgeHandle fd;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] {
          return stop_ || failed_ || (data_fd_ != kInvalidBridgeHandle && !out_.empty());
        });
        if (stop_ || failed_) {
          return;
        }
        out.swap(out_);
        fd = data_fd_;
      }
      for (auto& m : out) {
        if (ok && !WriteAll(fd, m.data(), m.size()
#if BUILDFLAG(IS_WIN)
                            , writer_event_.get(), writer_stop_.get(), INFINITE
#endif
                            )) {
          Log("data socket closed by Kodi");
          ok = false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        queued_bytes_ -= m.size();
      }
    }
  }

  void Fail() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      failed_ = true;
    }
    cv_.notify_all();
  }

  const int id_;
  const std::string plane_id_;
  std::thread thread_;
  std::thread writer_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::vector<uint8_t>> out_;
  std::deque<CommandItem> commands_;
  float volume_ = 1.0f;       // guarded by mutex_: the element's volume
  bool volume_dirty_ = false;  // guarded by mutex_: not sent to Kodi yet
  size_t queued_bytes_ = 0;
  ClockSample clock_;
  bool stop_ = false;
  std::atomic<bool> failed_{false};
  std::atomic<bool> superseded_{false};
  BridgeHandle data_fd_ = kInvalidBridgeHandle;  // guarded by mutex_; set once by the control thread
  std::string path_;  // socket path; set by the control thread before Open

  // Control thread only.
  BridgeHandle rpc_fd_ = kInvalidBridgeHandle;
#if BUILDFLAG(IS_WIN)
  base::win::ScopedHandle rpc_event_;
  base::win::ScopedHandle writer_event_;
  base::win::ScopedHandle writer_stop_;
#endif
  int rpc_id_ = 0;
  int player_id_ = -1;
  bool opened_ = false;
  BridgeHandle stream_fd_ = kInvalidBridgeHandle;  // data_fd_'s value, for polling it
  bool item_seen_ = false;  // Player.GetItem named our stream once
  std::string rpc_buf_;
};

class KodiBridgeRenderer : public media::Renderer {
 public:
  KodiBridgeRenderer(scoped_refptr<base::SequencedTaskRunner> task_runner,
                     media::VideoRendererSink* video_sink,
                     media::MediaLog* media_log,
                     std::shared_ptr<bool> drm_fallback)
      : task_runner_(std::move(task_runner)),
        id_(++g_instance_counter),
        kodi_(std::make_unique<KodiConnection>(id_, overlay_plane_id_)),
        video_sink_(video_sink),
        media_log_(media_log),
        drm_fallback_(std::move(drm_fallback)) {}

  ~KodiBridgeRenderer() override {
    Log(base::StringPrintf("destroyed; sent video=%llu audio=%llu samples",
                           (unsigned long long)streams_[0].count,
                           (unsigned long long)streams_[1].count));
  }

  // media::Renderer:
  void Initialize(media::MediaResource* media_resource,
                  media::RendererClient* client,
                  media::PipelineStatusCallback init_cb) override {
    client_ = client;
    init_cb_ = std::move(init_cb);
    bool encrypted = false;
    for (media::DemuxerStream* stream : media_resource->GetAllStreams()) {
      int i = stream->type() == media::DemuxerStream::VIDEO   ? 0
              : stream->type() == media::DemuxerStream::AUDIO ? 1
                                                              : -1;
      if (i < 0 || streams_[i].stream) {
        continue;
      }
      streams_[i].stream = stream;
      stream_order_.push_back(i);
      encrypted |= IsStreamEncrypted(stream);
    }
    if (!encrypted) {
      FinishInitialize();
      return;
    }
    // Like RendererImpl: encrypted media waits for the page's MediaKeys.
    if (!cdm_context_) {
      Log("encrypted media: waiting for a CDM");
      waiting_for_cdm_ = true;
      client_->OnWaiting(media::WaitingReason::kNoCdm);
      return;
    }
    InitializeDecryption();
  }

  // The pipeline calls this before Initialize() when the page set MediaKeys
  // before the source, otherwise any time later.
  void SetCdm(media::CdmContext* cdm_context,
              CdmAttachedCB cdm_attached_cb) override {
    if (cdm_context_) {
      Log("SetCdm: a CDM is already attached");
      std::move(cdm_attached_cb).Run(false);
      return;
    }
    cdm_context_ = cdm_context;
    std::move(cdm_attached_cb).Run(true);
    if (waiting_for_cdm_) {
      waiting_for_cdm_ = false;
      InitializeDecryption();
    }
  }

 private:
  // Encrypted streams are read through a DecryptingDemuxerStream: the CDM
  // (Widevine runs in its own utility process) decrypts each sample, and Kodi
  // gets clear compressed samples.
  void InitializeDecryption() {
    if (!cdm_context_->GetDecryptor()) {
      // A CDM that only decrypts and decodes itself; Kodi cannot use it.
      Log("encrypted media: the CDM has no decryptor");
      std::move(init_cb_).Run(media::DECODER_ERROR_NOT_SUPPORTED);
      return;
    }
    for (int i : stream_order_) {
      if (IsStreamEncrypted(streams_[i].stream)) {
        ++pending_decryptor_inits_;
      }
    }
    for (int i : stream_order_) {
      StreamState& s = streams_[i];
      if (!IsStreamEncrypted(s.stream)) {
        continue;
      }
      s.decrypting = std::make_unique<media::DecryptingDemuxerStream>(
          task_runner_, media_log_,
          base::BindRepeating(&KodiBridgeRenderer::OnWaiting,
                              weak_factory_.GetWeakPtr(), i));
      s.decrypting->Initialize(
          s.stream, cdm_context_,
          base::BindOnce(&KodiBridgeRenderer::OnDecryptorInitialized,
                         weak_factory_.GetWeakPtr(), i));
    }
  }

  void OnDecryptorInitialized(int i, media::PipelineStatus status) {
    if (!init_cb_) {
      return;  // another stream failed already
    }
    if (status != media::PIPELINE_OK) {
      Log(base::StringPrintf("decryptor init failed for %s: %s",
                             i == 0 ? "video" : "audio",
                             media::PipelineStatusToString(status).c_str()));
      std::move(init_cb_).Run(status);
      return;
    }
    Log(std::string("decrypting ") + (i == 0 ? "video" : "audio"));
    streams_[i].stream = streams_[i].decrypting.get();
    if (--pending_decryptor_inits_ == 0) {
      FinishInitialize();
    }
  }

  // Stream |i| has no usable key for its next sample (see kKeyWaitFallback);
  // OnTick() gives up on the bridge if that lasts.
  void OnWaiting(int i, media::WaitingReason reason) {
    StreamState& s = streams_[i];
    if (s.waiting_since.is_null()) {
      s.waiting_since = base::TimeTicks::Now();
    }
    Log(base::StringPrintf("%s waiting for a key at %.3f (reason %d, clear lead %d)",
                           i == 0 ? "video" : "audio", s.last_ts.InSecondsF(),
                           static_cast<int>(reason),
                           s.decrypting && s.decrypting->HasClearLead()));
    client_->OnWaiting(reason);
  }

  void CheckKeyWait() {
    if (restart_requested_ || !playing_) {
      return;
    }
    for (int i : stream_order_) {
      const StreamState& s = streams_[i];
      if (s.waiting_since.is_null() ||
          base::TimeTicks::Now() - s.waiting_since < kKeyWaitFallback) {
        continue;
      }
      Log(base::StringPrintf(
          "%s: no usable key for decrypt-only after %.1f s: restarting with "
          "Chromium's renderer",
          i == 0 ? "video" : "audio", kKeyWaitFallback.InSecondsF()));
      *drm_fallback_ = true;
      restart_requested_ = true;
      task_runner_->PostTask(
          FROM_HERE, base::BindOnce(&KodiBridgeRenderer::ReportContextReset,
                                    weak_factory_.GetWeakPtr()));
      return;
    }
  }

  void FinishInitialize() {
    for (int i : stream_order_) {
      media::DemuxerStream* stream = streams_[i].stream;
      if (i == 0) {
        stream->EnableBitstreamConverter();  // Annex-B for H.264/HEVC.
        const auto cfg = stream->video_decoder_config();
        Log("video config: " + cfg.AsHumanReadableString());
        client_->OnVideoNaturalSizeChange(cfg.natural_size());
        client_->OnVideoOpacityChange(true);
        PaintHole(cfg.natural_size());
      } else {
        Log("audio config: " +
            stream->audio_decoder_config().AsHumanReadableString());
      }
      SendConfig(i);
    }
    kodi_->Send(Frame(kb::kConfigEnd, nullptr, 0));
    // Kodi is opened when the video first plays (MaybeAcquireKodi), not now:
    // a video that only loads (preload, a second player on the page) must not
    // take Kodi's player from the one playing. Samples queue up meanwhile.
    timer_.Start(FROM_HERE, kTick,
                 base::BindRepeating(&KodiBridgeRenderer::OnTick,
                                     weak_factory_.GetWeakPtr()));
    std::move(init_cb_).Run(media::PIPELINE_OK);
  }

 public:
  void SetLatencyHint(std::optional<base::TimeDelta> latency_hint) override {}

  void Flush(base::OnceClosure flush_cb) override {
    // Like RendererImpl, time stays put until StartPlayingFrom(); Kodi keeps
    // playing out its buffer meanwhile.
    flushed_time_ = GetMediaTime();
    flushed_ = true;
    Log(base::StringPrintf("Flush at %.3f", flushed_time_.InSecondsF()));
    playing_ = false;
    have_enough_ = false;
    ended_reported_ = false;
    ++generation_;
    for (auto& s : streams_) {
      s.eos = false;
      s.last_ts = base::TimeDelta();
      s.pending_present.clear();
    }
    if (kodi_->DropUnsent()) {
      Log("Flush before Kodi connected: dropped unsent samples");
    } else {
      kodi_->Send(Frame(kb::kFlush, nullptr, 0));
    }
    // Decrypting streams drop their pending decrypt; a Reset() waits for an
    // outstanding read (aborted by the demuxer during a seek).
    int resets = 0;
    for (auto& s : streams_) {
      resets += s.decrypting && s.stream == s.decrypting.get();
    }
    if (!resets) {
      std::move(flush_cb).Run();
      return;
    }
    base::RepeatingClosure done = base::BarrierClosure(resets, std::move(flush_cb));
    for (auto& s : streams_) {
      if (s.decrypting && s.stream == s.decrypting.get()) {
        s.decrypting->Reset(done);
      }
    }
  }

  void StartPlayingFrom(base::TimeDelta time) override {
    Log(base::StringPrintf("StartPlayingFrom %.3f", time.InSecondsF()));
    kb::StartPayload sp{time.InMicroseconds()};
    kodi_->Send(Frame(kb::kStart, &sp, sizeof(sp)));
    if (started_once_ && acquired_) {
      kodi_->Seek(time.InSecondsF());
    }
    started_once_ = true;
    flushed_ = false;
    start_time_ = time;
    // Until Kodi reports a position at/after the new start, keep the clock there.
    waiting_for_kodi_ = true;
    playing_ = true;
    for (auto& s : streams_) {
      s.last_ts = time;
    }
    MaybeAcquireKodi();
    Pump();
  }

  void SetPlaybackRate(double playback_rate) override {
    Log(base::StringPrintf("SetPlaybackRate %.2f", playback_rate));
    // After a restart request this renderer is about to go (the pipeline sets
    // rate 0 first): a pause sent to Kodi would come back through the addon's
    // Kodi -> page sync and pause the element the next renderer plays.
    if (acquired_ && !restart_requested_ &&
        (playback_rate > 0) != (rate_ > 0)) {
      kodi_->Play(playback_rate > 0);
    }
    rate_ = playback_rate;
    MaybeAcquireKodi();
  }

  // The element's effective volume (0 when muted): Kodi's player follows it
  // with its own stream volume, leaving Kodi's master volume alone.
  void SetVolume(float volume) override { kodi_->SetVolume(volume); }

  base::TimeDelta GetMediaTime() override {
    if (flushed_) {
      return flushed_time_;
    }
    KodiConnection::ClockSample c = kodi_->clock();
    base::TimeDelta kodi_time;
    if (c.valid) {
      kodi_time = base::Seconds(c.time_s);
      if (c.speed > 0 && rate_ > 0) {
        kodi_time += (base::TimeTicks::Now() - c.sampled) * c.speed;
      }
    }
    if (waiting_for_kodi_) {
      // Kodi still reports the old position (seek in flight / not started).
      if (!c.valid || (kodi_time - start_time_).magnitude() > base::Seconds(2)) {
        return start_time_;
      }
      waiting_for_kodi_ = false;
    }
    if (!c.valid) {
      return last_media_time_;
    }
    last_media_time_ = std::max(kodi_time, start_time_);
    return last_media_time_;
  }

  media::RendererType GetRendererType() override {
    return media::RendererType::kContentEmbedderDefined;
  }

 private:
  struct StreamState {
    // Wraps the demuxer stream if it is encrypted. Declared before |stream|,
    // which then points at it, so |stream| is destroyed first.
    std::unique_ptr<media::DecryptingDemuxerStream> decrypting;
    raw_ptr<media::DemuxerStream> stream = nullptr;
    bool read_pending = false;
    base::TimeTicks waiting_since;  // waiting for a key (decrypting only)
    bool eos = false;
    base::TimeDelta last_ts;
    uint64_t count = 0;
    std::vector<base::TimeDelta> pending_present;  // video only
  };

  void Log(const std::string& msg) {
    LOG(WARNING) << "[kodi-bridge #" << id_ << "] " << msg;
  }

  // Opens Kodi (Player.Open, which takes Kodi's player from any other video)
  // once the video plays. Played again after another video took Kodi: our
  // samples went to the old stream, so the pipeline restarts at the current
  // position (WebMediaPlayerImpl restarts on a hardware context reset), and
  // the new renderer opens Kodi again.
  void MaybeAcquireKodi() {
    if (!playing_ || rate_ <= 0) {
      return;
    }
    if (!acquired_) {
      acquired_ = true;
      Log("playing: opening Kodi");
      kodi_->Start();
      return;
    }
    if (kodi_->superseded() && !restart_requested_) {
      restart_requested_ = true;
      Log(base::StringPrintf("played again after losing Kodi: restarting at %.3f",
                             GetMediaTime().InSecondsF()));
      task_runner_->PostTask(
          FROM_HERE, base::BindOnce(&KodiBridgeRenderer::ReportContextReset,
                                    weak_factory_.GetWeakPtr()));
    }
  }

  void ReportContextReset() {
    client_->OnError(media::PIPELINE_ERROR_HARDWARE_CONTEXT_RESET);
  }

  void PaintHole(const gfx::Size& size) {
    if (!VideoHoleEnabled() || !video_sink_ || size.IsEmpty()) {
      return;
    }
    video_sink_->PaintSingleFrame(media::VideoFrame::CreateVideoHoleFrame(
        overlay_plane_id_, size, base::TimeDelta()));
  }

  void SendConfig(int i) {
    kb::ConfigPayload c{};
    std::vector<uint8_t> extra;
    std::string codec;
    if (i == 0) {
      const auto cfg = streams_[i].stream->video_decoder_config();
      c.stream_id = 1;
      c.kind = kb::kVideo;
      codec = media::GetCodecName(cfg.codec());
      c.profile = cfg.profile();
      c.width = cfg.natural_size().width();
      c.height = cfg.natural_size().height();
      extra = cfg.extra_data();
    } else {
      const auto cfg = streams_[i].stream->audio_decoder_config();
      c.stream_id = 2;
      c.kind = kb::kAudio;
      codec = media::GetCodecName(cfg.codec());
      c.profile = static_cast<int32_t>(cfg.profile());
      c.channels = cfg.channels();
      c.sample_rate = cfg.samples_per_second();
      c.bits_per_sample = cfg.bytes_per_channel() * 8;
      c.codec_delay = cfg.codec_delay();
      c.seek_preroll_us = cfg.seek_preroll().InMicroseconds();
      extra = cfg.extra_data();
    }
    strncpy(c.codec, codec.c_str(), sizeof(c.codec));
    c.extradata_len = static_cast<uint32_t>(extra.size());
    kodi_->Send(Frame(kb::kConfig, &c, sizeof(c), extra));
  }

  void Pump() {
    if (!playing_ || kodi_->queued_bytes() > kMaxQueuedBytes) {
      return;
    }
    const base::TimeDelta now = GetMediaTime();
    for (int i = 0; i < 2; ++i) {
      StreamState& s = streams_[i];
      if (!s.stream || s.read_pending || s.eos) {
        continue;
      }
      if (have_enough_ && s.last_ts - now > kReadAhead) {
        continue;
      }
      s.read_pending = true;
      s.stream->Read(16, base::BindOnce(&KodiBridgeRenderer::OnRead,
                                        weak_factory_.GetWeakPtr(), i,
                                        generation_));
    }
  }

  void OnRead(int i,
              int generation,
              media::DemuxerStream::Status status,
              media::DemuxerStream::DecoderBufferVector buffers) {
    StreamState& s = streams_[i];
    s.read_pending = false;
    s.waiting_since = base::TimeTicks();
    if (generation != generation_) {
      return;
    }
    switch (status) {
      case media::DemuxerStream::kAborted:
        Log(std::string(i == 0 ? "video" : "audio") + " read aborted");
        return;
      case media::DemuxerStream::kError:
        Log(std::string(i == 0 ? "video" : "audio") + " read error");
        client_->OnError(media::PIPELINE_ERROR_READ);
        return;
      case media::DemuxerStream::kConfigChanged:
        // The new config must be fetched before the next Read() (MSE CHECKs).
        // Kodi is not told: H.264/HEVC carry SPS in-band and its decoder
        // follows size changes.
        if (i == 0) {
          auto cfg = s.stream->video_decoder_config();
          Log("video config changed: " + cfg.AsHumanReadableString());
          client_->OnVideoConfigChange(cfg);
          client_->OnVideoNaturalSizeChange(cfg.natural_size());
          PaintHole(cfg.natural_size());
        } else {
          auto cfg = s.stream->audio_decoder_config();
          Log("audio config changed: " + cfg.AsHumanReadableString());
          client_->OnAudioConfigChange(cfg);
        }
        break;
      case media::DemuxerStream::kOk:
        for (const auto& b : buffers) {
          Consume(i, *b);
        }
        break;
    }
    CheckBuffering();
    Pump();
  }

  void Consume(int i, const media::DecoderBuffer& buffer) {
    StreamState& s = streams_[i];
    if (buffer.end_of_stream()) {
      s.eos = true;
      kb::EosPayload ep{static_cast<uint32_t>(i + 1)};
      kodi_->Send(Frame(kb::kEos, &ep, sizeof(ep)));
      Log(std::string(i == 0 ? "video" : "audio") + " EOS");
      return;
    }
    s.count++;
    s.last_ts = std::max(s.last_ts, buffer.timestamp());
    if (i == 0) {
      s.pending_present.push_back(buffer.timestamp());
    }
    kb::SamplePayload sp{static_cast<uint32_t>(i + 1),
                         (buffer.is_key_frame() ? kb::kKeyFrame : 0u) |
                             (buffer.is_encrypted() ? kb::kEncrypted : 0u),
                         buffer.timestamp().InMicroseconds(),
                         buffer.duration().InMicroseconds()};
    base::span<const uint8_t> data(buffer);
    kodi_->Send(Frame(kb::kSample, &sp, sizeof(sp), data));
  }

  void CheckBuffering() {
    if (!playing_) {
      return;
    }
    bool enough = true;
    for (const auto& s : streams_) {
      if (s.stream && !s.eos && s.last_ts - start_time_ < kHaveEnough) {
        enough = false;
      }
    }
    if (!have_enough_ && enough) {
      have_enough_ = true;
      Log("BUFFERING_HAVE_ENOUGH");
      client_->OnBufferingStateChange(media::BUFFERING_HAVE_ENOUGH,
                                      media::BUFFERING_CHANGE_REASON_UNKNOWN);
    }
  }

  void OnTick() {
    if (kodi_->failed() && !error_reported_) {
      error_reported_ = true;
      client_->OnError(media::PIPELINE_ERROR_INITIALIZATION_FAILED);
      return;
    }
    CheckKeyWait();
    Pump();
    CheckBuffering();
    const base::TimeDelta now = GetMediaTime();
    StreamState& v = streams_[0];
    uint32_t presented = 0;
    std::erase_if(v.pending_present, [&](base::TimeDelta ts) {
      if (ts <= now) {
        ++presented;
        return true;
      }
      return false;
    });
    if (presented) {
      media::PipelineStatistics stats;
      stats.video_frames_decoded = presented;
      client_->OnStatisticsUpdate(stats);
    }
    bool all_eos = playing_;
    base::TimeDelta end;
    for (const auto& s : streams_) {
      if (s.stream) {
        all_eos &= s.eos;
        end = std::max(end, s.last_ts);
      }
    }
    KodiConnection::ClockSample c = kodi_->clock();
    // Kodi keeps its player open at our EOS (inputstream.cefbridge holds it
    // for a loop or a seek back), so its clock may also stop short of `end`
    // (frames still in the decoder): treat a stalled clock as the end too.
    if (!all_eos || c.time_s != eos_kodi_time_) {
      eos_kodi_time_ = c.time_s;
      eos_kodi_time_since_ = base::TimeTicks::Now();
    }
    const bool stalled =
        rate_ > 0 && base::TimeTicks::Now() - eos_kodi_time_since_ >
                         (end - now < kNearEnd ? kEosStallNearEnd : kEosStall);
    // Not before Kodi plays it, nor once another video has Kodi: no clock then.
    if (acquired_ && !kodi_->superseded() && all_eos && !ended_reported_ &&
        (now >= end || !c.player_active || stalled)) {
      ended_reported_ = true;
      Log(base::StringPrintf("ended at %.3f (end %.3f%s)", now.InSecondsF(),
                             end.InSecondsF(), stalled ? ", Kodi clock stalled"
                                                       : ""));
      client_->OnEnded();
    }
    if (++ticks_ % 40 == 0) {
      Log(base::StringPrintf("kodi time %.3f (valid=%d speed=%d) media %.3f "
                             "sent v=%llu a=%llu queued=%zu "
                             "v[read=%d eos=%d last=%.3f] a[read=%d eos=%d "
                             "last=%.3f]",
                             c.time_s, c.valid, c.speed, now.InSecondsF(),
                             (unsigned long long)streams_[0].count,
                             (unsigned long long)streams_[1].count,
                             kodi_->queued_bytes(), streams_[0].read_pending,
                             streams_[0].eos,
                             streams_[0].last_ts.InSecondsF(),
                             streams_[1].read_pending, streams_[1].eos,
                             streams_[1].last_ts.InSecondsF()));
    }
  }

  scoped_refptr<base::SequencedTaskRunner> task_runner_;
  const int id_;
  // Before kodi_, which takes it.
  const base::UnguessableToken overlay_plane_id_ =
      base::UnguessableToken::Create();
  std::unique_ptr<KodiConnection> kodi_;
  raw_ptr<media::VideoRendererSink> video_sink_;
  raw_ptr<media::MediaLog> media_log_;
  std::shared_ptr<bool> drm_fallback_;  // per player, see CheckKeyWait()
  raw_ptr<media::RendererClient> client_ = nullptr;
  media::PipelineStatusCallback init_cb_;
  raw_ptr<media::CdmContext> cdm_context_ = nullptr;
  bool waiting_for_cdm_ = false;
  int pending_decryptor_inits_ = 0;
  std::vector<int> stream_order_;  // stream indices in demuxer order
  StreamState streams_[2];
  base::RepeatingTimer timer_;
  int generation_ = 0;
  uint64_t ticks_ = 0;

  bool playing_ = false;
  bool acquired_ = false;           // Kodi opened (on the first play)
  bool restart_requested_ = false;  // see MaybeAcquireKodi()
  bool started_once_ = false;
  bool have_enough_ = false;
  bool ended_reported_ = false;
  double eos_kodi_time_ = -1;
  base::TimeTicks eos_kodi_time_since_;
  bool error_reported_ = false;
  bool waiting_for_kodi_ = true;
  bool flushed_ = false;
  base::TimeDelta flushed_time_;
  double rate_ = 0;
  base::TimeDelta start_time_;
  base::TimeDelta last_media_time_;

  base::WeakPtrFactory<KodiBridgeRenderer> weak_factory_{this};
};

// Picks the renderer in Initialize(): media with a video stream -> Kodi
// bridge, otherwise Chromium's default renderer. Chromium plays it too when
//  - the site of this render process is in compatibility mode
//    (SiteUsesChromiumMedia());
//  - the media is encrypted and KODI_BRIDGE_DRM=0, or an earlier start of this
//    player fell back (drm_fallback), or the CDM has no decryptor;
//  - the video is encrypted for a CDM outside the renderer (Widevine, see
//    IsOutOfProcessCdm()).
// Other encrypted media goes to the bridge, which decrypts it with the page's
// CDM (ClearKey; Widevine audio with clear video). Encrypted video without a
// CDM yet waits for SetCdm(), as RendererImpl does, so the choice is made
// before any sample is decrypted.
class KodiSwitchingRenderer : public media::Renderer {
 public:
  KodiSwitchingRenderer(scoped_refptr<base::SequencedTaskRunner> task_runner,
                        media::VideoRendererSink* video_sink,
                        media::MediaLog* media_log,
                        std::shared_ptr<bool> drm_fallback,
                        std::unique_ptr<media::Renderer> fallback)
      : task_runner_(std::move(task_runner)),
        video_sink_(video_sink),
        media_log_(media_log),
        drm_fallback_(std::move(drm_fallback)),
        fallback_(std::move(fallback)) {}

  void Initialize(media::MediaResource* media_resource,
                  media::RendererClient* client,
                  media::PipelineStatusCallback init_cb) override {
    media_resource_ = media_resource;
    client_ = client;
    init_cb_ = std::move(init_cb);
    if (!cdm_context_ && HasEncryptedVideo(media_resource) &&
        BridgeDrmEnabled() && !*drm_fallback_ &&
        !SiteUsesChromiumMedia()) {
      LOG(WARNING) << "[kodi-bridge] encrypted video: waiting for a CDM";
      client->OnWaiting(media::WaitingReason::kNoCdm);
      return;
    }
    Choose();
  }

 private:
  void Choose() {
    media::MediaResource* media_resource = media_resource_;
    bool bridge = media_resource->GetFirstStream(media::DemuxerStream::VIDEO);
    if (bridge && SiteUsesChromiumMedia()) {
      LOG(WARNING) << "[kodi-bridge] compatibility mode: played by Chromium";
      bridge = false;
    }
    if (bridge && HasEncryptedStream(media_resource) &&
        (!BridgeDrmEnabled() || *drm_fallback_ ||
         (cdm_context_ && !cdm_context_->GetDecryptor()))) {
      LOG(WARNING) << "[kodi-bridge] encrypted media: played by Chromium";
      bridge = false;
    }
    if (bridge && HasEncryptedVideo(media_resource) &&
        IsOutOfProcessCdm(cdm_context_)) {
      LOG(WARNING) << "[kodi-bridge] video encrypted for the CDM process "
                      "(Widevine): played by Chromium";
      // Restarts of this player (seeks, Kodi taking another video) too.
      *drm_fallback_ = true;
      bridge = false;
    }
    if (bridge) {
      active_ = std::make_unique<KodiBridgeRenderer>(task_runner_, video_sink_,
                                                     media_log_, drm_fallback_);
      fallback_.reset();
    } else {
      active_ = std::move(fallback_);
    }
    if (latency_hint_set_) {
      active_->SetLatencyHint(latency_hint_);
    }
    active_->SetVolume(volume_);
    if (cdm_context_) {
      // SetCdm() came before; its callback already ran.
      active_->SetCdm(cdm_context_, base::DoNothing());
    }
    active_->Initialize(media_resource, client_, std::move(init_cb_));
  }

 public:
  void SetCdm(media::CdmContext* cdm_context,
              CdmAttachedCB cdm_attached_cb) override {
    if (active_) {
      active_->SetCdm(cdm_context, std::move(cdm_attached_cb));
      return;
    }
    // The pipeline sets the CDM before Initialize() when the page attached
    // MediaKeys before the source: keep it for the renderer chosen then.
    // Otherwise Initialize() is waiting for it to choose.
    cdm_context_ = cdm_context;
    std::move(cdm_attached_cb).Run(true);
    if (init_cb_) {
      Choose();
    }
  }
  void SetLatencyHint(std::optional<base::TimeDelta> latency_hint) override {
    latency_hint_set_ = true;
    latency_hint_ = latency_hint;
    if (active_) {
      active_->SetLatencyHint(latency_hint);
    }
  }
  void SetPreservesPitch(bool preserves_pitch) override {
    if (active_) {
      active_->SetPreservesPitch(preserves_pitch);
    }
  }
  void SetRenderMutedAudio(bool render_muted_audio) override {
    if (active_) {
      active_->SetRenderMutedAudio(render_muted_audio);
    }
  }
  void Flush(base::OnceClosure flush_cb) override {
    active_->Flush(std::move(flush_cb));
  }
  void StartPlayingFrom(base::TimeDelta time) override {
    active_->StartPlayingFrom(time);
  }
  void SetPlaybackRate(double playback_rate) override {
    active_->SetPlaybackRate(playback_rate);
  }
  void SetVolume(float volume) override {
    volume_ = volume;
    if (active_) {
      active_->SetVolume(volume);
    }
  }
  base::TimeDelta GetMediaTime() override {
    return active_ ? active_->GetMediaTime() : base::TimeDelta();
  }
  void OnTracksChanged(media::DemuxerStream::Type track_type,
                       media::DemuxerStream* enabled_track,
                       base::OnceClosure change_completed_cb) override {
    active_->OnTracksChanged(track_type, enabled_track,
                             std::move(change_completed_cb));
  }
  media::RendererType GetRendererType() override {
    return active_ ? active_->GetRendererType()
                   : media::RendererType::kContentEmbedderDefined;
  }

 private:
  scoped_refptr<base::SequencedTaskRunner> task_runner_;
  raw_ptr<media::VideoRendererSink> video_sink_;
  raw_ptr<media::MediaLog> media_log_;
  std::shared_ptr<bool> drm_fallback_;
  raw_ptr<media::CdmContext> cdm_context_ = nullptr;
  // Initialize()'s arguments until the renderer is chosen.
  raw_ptr<media::MediaResource> media_resource_ = nullptr;
  raw_ptr<media::RendererClient> client_ = nullptr;
  media::PipelineStatusCallback init_cb_;
  std::unique_ptr<media::Renderer> fallback_;
  std::unique_ptr<media::Renderer> active_;
  bool latency_hint_set_ = false;
  std::optional<base::TimeDelta> latency_hint_;
  float volume_ = 1.0f;
};

class KodiBridgeRendererFactory : public media::RendererFactory {
 public:
  KodiBridgeRendererFactory(media::MediaLog* media_log,
                            std::unique_ptr<media::RendererFactory> fallback)
      : media_log_(media_log), fallback_(std::move(fallback)) {}

  std::unique_ptr<media::Renderer> CreateRenderer(
      const scoped_refptr<base::SequencedTaskRunner>& media_task_runner,
      const scoped_refptr<base::TaskRunner>& worker_task_runner,
      media::AudioRendererSink* audio_renderer_sink,
      media::VideoRendererSink* video_renderer_sink,
      media::RequestOverlayInfoCB request_overlay_info_cb,
      const gfx::ColorSpace& target_color_space) override {
    return std::make_unique<KodiSwitchingRenderer>(
        media_task_runner, video_renderer_sink, media_log_, drm_fallback_,
        fallback_->CreateRenderer(media_task_runner, worker_task_runner,
                                  audio_renderer_sink, video_renderer_sink,
                                  std::move(request_overlay_info_cb),
                                  target_color_space));
  }

 private:
  raw_ptr<media::MediaLog> media_log_;
  // One factory per media player: once its encrypted media fell back to
  // Chromium, its later renderers (restarts, seeks) use Chromium directly.
  // Only the media thread touches it.
  std::shared_ptr<bool> drm_fallback_ = std::make_shared<bool>(false);
  std::unique_ptr<media::RendererFactory> fallback_;
};

}  // namespace

bool IsMediaBridgeEnabled() {
  static const bool enabled = [] {
    const char* env = getenv("KODI_MEDIA_BRIDGE");
    return env && *env && std::string(env) != "0";
  }();
  return enabled;
}

bool IsBridgeVideoTypeSupported(const media::VideoType& type) {
  return AllowedVideoCodecs().count(media::GetCodecName(type.codec)) > 0;
}

bool SiteUsesChromiumMedia() {
  const int known = g_chromium_site;
  if (known >= 0) {
    return known;
  }
  BindSiteHost();  // main thread only; other threads wait for it
  bool locked = false, chromium = false;
  if (!g_site_host_bound ||
      !SiteHost()->UseChromiumMedia(&locked, &chromium) || !locked) {
    return false;  // not known yet: the bridge's policy, asked again later
  }
  g_chromium_site = chromium;
  if (chromium) {
    LOG(WARNING) << "[kodi-bridge] this site is in compatibility mode: "
                    "Chromium plays its media and decides its codecs";
  }
  return chromium;
}

std::unique_ptr<media::RendererFactory> CreateBridgeRendererFactory(
    media::MediaLog* media_log,
    media::DecoderFactory* decoder_factory,
    base::RepeatingCallback<media::GpuVideoAcceleratorFactories*()>
        get_gpu_factories_cb,
    int element_id) {
  BindBridgeHost();  // main thread
  BindSiteHost();
  return std::make_unique<KodiBridgeRendererFactory>(
      media_log,
      std::make_unique<media::RendererImplFactory>(
          media_log, decoder_factory, std::move(get_gpu_factories_cb),
          media::MediaPlayerLoggingID(element_id),
          /*speech_recognition_client=*/nullptr));
}

}  // namespace kodi
