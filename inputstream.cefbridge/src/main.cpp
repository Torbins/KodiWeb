// inputstream.cefbridge: plays elementary streams handed over by the CEF
// "Kodi bridge" media renderer (Chromium already demuxed them; Kodi decodes,
// renders and outputs audio). Protocol: ../../cef-patches/kodi/kodi_bridge_protocol.h
//
// URL form: cefbridge://<unix socket path>, or on Windows a named-pipe token:
// cefbridge://kodibridge-<pid>-<n>-<plane id> (pipe \\.\pipe\<token>).

#include <kodi/Filesystem.h>
#include <kodi/addon-instance/Inputstream.h>

#ifdef _WIN32
#include <windows.h>
#include "kodi_pipe_io_win.h"
#else
#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "kodi_bridge_protocol.h"

using namespace kodi_bridge;
using Clock = std::chrono::steady_clock;

namespace
{

struct Sample
{
  uint32_t stream = 0;
  uint32_t flags = 0;
  int64_t pts = 0;
  int64_t dur = 0;
  std::vector<uint8_t> data;
};

struct StreamCfg
{
  ConfigPayload cfg{};
  std::vector<uint8_t> extra;
  bool eos = false;
  bool needsExtra = false;  // H.264/HEVC/AV1 without extradata: take it from first keyframe
};

bool IsCodec(const ConfigPayload& c, const char* name)
{
  return strncmp(c.codec, name, sizeof(c.codec)) == 0;
}

// Chromium hands H.264/HEVC from MSE as Annex-B with parameter sets in-band and
// no extradata, but VideoPlayer requires extradata. Collect SPS/PPS (+VPS for
// HEVC) NAL units from a keyframe and return them as Annex-B extradata.
std::vector<uint8_t> ExtractParameterSets(const std::vector<uint8_t>& d, bool hevc)
{
  std::vector<uint8_t> out;
  size_t i = 0;
  auto startCode = [&](size_t p) -> size_t {
    if (p + 3 <= d.size() && d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 1)
      return 3;
    if (p + 4 <= d.size() && d[p] == 0 && d[p + 1] == 0 && d[p + 2] == 0 && d[p + 3] == 1)
      return 4;
    return 0;
  };
  while (i < d.size())
  {
    size_t sc = startCode(i);
    if (!sc)
    {
      ++i;
      continue;
    }
    size_t nal = i + sc;
    size_t next = nal;
    while (next < d.size() && !startCode(next))
      ++next;
    if (nal < d.size())
    {
      int type = hevc ? (d[nal] >> 1) & 0x3f : d[nal] & 0x1f;
      bool keep = hevc ? (type >= 32 && type <= 34) : (type == 7 || type == 8);
      if (keep)
      {
        static const uint8_t kSc[4] = {0, 0, 0, 1};
        out.insert(out.end(), kSc, kSc + 4);
        out.insert(out.end(), d.begin() + nal, d.begin() + next);
      }
    }
    i = next;
  }
  return out;
}

// AV1 from MSE arrives as low-overhead OBUs with no extradata (no av1C), and
// VideoPlayer requires extradata for AV1 as well. FFmpeg's AV1 decoders take
// raw OBUs as extradata (av1C only when the first byte has the marker bit, which
// an OBU header never has): return the sequence header OBU of a keyframe.
std::vector<uint8_t> ExtractAv1SequenceHeader(const std::vector<uint8_t>& d)
{
  size_t i = 0;
  while (i < d.size())
  {
    const size_t start = i;
    const uint8_t header = d[i++];
    const int type = (header >> 3) & 0xf;
    if (header & 0x04)  // obu_extension_flag
      ++i;
    if (!(header & 0x02))  // no obu_has_size_field: the OBU runs to the end
      return type == 1 ? std::vector<uint8_t>(d.begin() + start, d.end()) : std::vector<uint8_t>();
    uint64_t size = 0;
    for (int shift = 0; i < d.size() && shift < 56; shift += 7)
    {
      const uint8_t b = d[i++];
      size |= static_cast<uint64_t>(b & 0x7f) << shift;
      if (!(b & 0x80))
        break;
    }
    if (size > d.size() - std::min(i, d.size()))
      break;
    i += static_cast<size_t>(size);
    if (type == 1)  // OBU_SEQUENCE_HEADER
      return std::vector<uint8_t>(d.begin() + start, d.begin() + i);
  }
  return {};
}

// The browser addon (script.cefbrowser, loaded into Kodi's process at start)
// knows the page video's duration from the page; Chromium's media renderer,
// which feeds us, does not. Its kodiweb_page_video_duration(path): seconds,
// -1 live or not known yet, -2 not this stream. Not loaded: nullptr.
using PageVideoDurationFn = double (*)(const char*);

PageVideoDurationFn FindPageVideoDuration()
{
#ifdef _WIN32
  // The browser addon is loaded into this process by Kodi at startup: its
  // already-loaded copy is the one whose state counts.
  if (HMODULE mod = GetModuleHandleW(L"script.cefbrowser.dll"))
  {
    if (auto fn = reinterpret_cast<PageVideoDurationFn>(GetProcAddress(mod, "kodiweb_page_video_duration")))
      return fn;
  }
  kodi::Log(ADDON_LOG_INFO, "cefbridge: browser addon not found: no page video duration");
  return nullptr;
#else
  std::vector<std::string> paths;
  Dl_info self{};
  if (dladdr(reinterpret_cast<void*>(&FindPageVideoDuration), &self) && self.dli_fname)
  {
    // <addons>/inputstream.cefbridge/inputstream.cefbridge.so -> <addons>/script.cefbrowser/...
    std::string dir(self.dli_fname);
    for (int up = 0; up < 2 && dir.rfind('/') != std::string::npos; up++)
      dir.erase(dir.rfind('/'));
    paths.push_back(dir + "/script.cefbrowser/script.cefbrowser.so");
  }
  paths.push_back(kodi::vfs::TranslateSpecialProtocol("special://home/addons/script.cefbrowser/script.cefbrowser.so"));
  paths.push_back(kodi::vfs::TranslateSpecialProtocol("special://xbmc/addons/script.cefbrowser/script.cefbrowser.so"));
  for (const std::string& path : paths)
  {
    // RTLD_NOLOAD: only the copy Kodi loaded (its state is the one that counts).
    if (void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD))
    {
      auto fn = reinterpret_cast<PageVideoDurationFn>(dlsym(lib, "kodiweb_page_video_duration"));
      dlclose(lib);  // drops our extra reference only
      if (fn)
        return fn;
    }
  }
  kodi::Log(ADDON_LOG_INFO, "cefbridge: browser addon not found: no page video duration");
  return nullptr;
#endif
}

#ifdef _WIN32
using BridgeHandle = HANDLE;
inline const BridgeHandle kInvalidBridgeHandle = INVALID_HANDLE_VALUE;
#else
using BridgeHandle = int;
constexpr BridgeHandle kInvalidBridgeHandle = -1;
#endif

bool ReadFull(BridgeHandle handle, void* buf, size_t len
#ifdef _WIN32
              , HANDLE event, HANDLE stop
#endif
)
{
  auto* p = static_cast<uint8_t*>(buf);
  while (len)
  {
#ifdef _WIN32
    DWORD n = 0;
    if (!kodi_pipe::Transfer(handle, false, p, static_cast<DWORD>(len), event, stop, INFINITE, n))
      return false;
#else
    ssize_t n = recv(handle, p, len, 0);
    if (n <= 0)
      return false;
#endif
    p += n;
    len -= static_cast<size_t>(n);
  }
  return true;
}

class CBridgeStream : public kodi::addon::CInstanceInputStream
{
public:
  explicit CBridgeStream(const kodi::addon::IInstanceInfo& instance)
    : CInstanceInputStream(instance)
  {
  }
  ~CBridgeStream() override { Close(); }

  bool Open(const kodi::addon::InputstreamProperty& props) override
  {
    const std::string url = props.GetURL();
    const std::string prefix = "cefbridge://";
    if (url.rfind(prefix, 0) != 0)
      return false;
    std::string path = url.substr(prefix.size());
#ifdef _WIN32
    // Kodi normalizes a URL with only a hostname by appending a slash.
    if (!path.empty() && path.back() == '/')
      path.pop_back();
#endif
    kodi::Log(ADDON_LOG_INFO, "cefbridge: connecting to %s", path.c_str());
    m_path = path;
    m_pageVideoDuration = FindPageVideoDuration();

#ifdef _WIN32
    {
      if (path.compare(0, 11, "kodibridge-") != 0 ||
          path.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") !=
              std::string::npos)
        return false;
      const std::string full = "\\\\.\\pipe\\" + path;
      const std::wstring wname(full.begin(), full.end());
      // The browser creates and listens on this single-use pipe before
      // Player.Open. If it no longer exists, the request is stale.
      m_fd = CreateFileW(wname.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                         nullptr);
      if (m_fd == INVALID_HANDLE_VALUE)
      {
        kodi::Log(ADDON_LOG_ERROR, "cefbridge: connect failed: %lu", GetLastError());
        return false;
      }
      m_readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!m_readEvent || !m_stopEvent)
      {
        Close();
        return false;
      }
    }
#else
    m_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (m_fd < 0 || path.size() >= sizeof(addr.sun_path))
      return false;
    std::strcpy(addr.sun_path, path.c_str());
    if (connect(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
      kodi::Log(ADDON_LOG_ERROR, "cefbridge: connect failed: %s", strerror(errno));
      return false;
    }
#endif
    m_reader = std::thread([this] { ReadLoop(); });

    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait_for(lock, std::chrono::seconds(15),
                  [this] { return (m_configDone && !PendingExtradata()) || m_dead; });
    if (!m_configDone || PendingExtradata())
    {
      kodi::Log(ADDON_LOG_ERROR, "cefbridge: no stream config received");
      return false;
    }
    kodi::Log(ADDON_LOG_INFO, "cefbridge: opened with %zu stream(s)", m_streams.size());
    return true;
  }

  void Close() override
  {
    m_stop = true;
#ifndef _WIN32
    if (m_fd >= 0)
      shutdown(m_fd, SHUT_RDWR);
#else
    if (m_stopEvent)
      SetEvent(m_stopEvent);
#endif
    if (m_reader.joinable())
      m_reader.join();
#ifdef _WIN32
    if (m_fd != INVALID_HANDLE_VALUE)
      CloseHandle(m_fd);
    m_fd = INVALID_HANDLE_VALUE;
    if (m_readEvent)
      CloseHandle(m_readEvent);
    if (m_stopEvent)
      CloseHandle(m_stopEvent);
    m_readEvent = nullptr;
    m_stopEvent = nullptr;
#else
    if (m_fd >= 0)
      close(m_fd);
    m_fd = -1;
#endif
    m_cv.notify_all();
  }

  void GetCapabilities(kodi::addon::InputstreamCapabilities& caps) override
  {
    caps.SetMask(INPUTSTREAM_SUPPORTS_IDEMUX | INPUTSTREAM_SUPPORTS_SEEK |
                 INPUTSTREAM_SUPPORTS_PAUSE | INPUTSTREAM_SUPPORTS_ITIME);
  }

  // Player time = raw pts (the page's media timeline). The end is the page
  // video's duration (VideoPlayer asks again with every play state update, so
  // it follows changes); a live stream ends at the newest sample. Without the
  // browser addon's answer a large end keeps VideoPlayer's seeking enabled.
  bool GetTimes(kodi::addon::InputstreamTimes& times) override
  {
    const double duration = m_pageVideoDuration ? m_pageVideoDuration(m_path.c_str()) : -2;
    double end = 24.0 * 3600 * STREAM_TIME_BASE;
    if (duration > 0)
      end = duration * STREAM_TIME_BASE;
    else if (duration == -1)
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      if (m_maxPtsUs > 0)
        end = static_cast<double>(m_maxPtsUs);  // STREAM_TIME_BASE is microseconds
    }
    times.SetStartTime(0);
    times.SetPtsStart(0);
    times.SetPtsBegin(0);
    times.SetPtsEnd(end);
    return true;
  }

  bool IsRealTimeStream() override { return false; }

  bool GetStreamIds(std::vector<unsigned int>& ids) override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& s : m_streams)
      ids.push_back(s.first);
    return !ids.empty();
  }

  bool GetStream(int streamid, kodi::addon::InputstreamInfo& info) override
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    auto it = m_streams.find(static_cast<uint32_t>(streamid));
    if (it == m_streams.end())
      return false;
    const ConfigPayload& c = it->second.cfg;
    std::string codec(c.codec, strnlen(c.codec, sizeof(c.codec)));
    info.SetStreamType(c.kind == kVideo ? INPUTSTREAM_TYPE_VIDEO : INPUTSTREAM_TYPE_AUDIO);
    info.SetCodecName(codec);
    info.SetFlags(INPUTSTREAM_FLAG_DEFAULT);
    info.SetPhysicalIndex(c.stream_id);
    if (!it->second.extra.empty())
      info.SetExtraData(it->second.extra);
    if (c.kind == kVideo)
    {
      info.SetWidth(c.width);
      info.SetHeight(c.height);
      if (c.height)
        info.SetAspect(static_cast<float>(c.width) / c.height);
      const auto fps = VideoFps(lock, c.stream_id);
      if (fps.first > 0)
      {
        info.SetFpsRate(fps.first);
        info.SetFpsScale(fps.second);
        kodi::Log(ADDON_LOG_INFO, "cefbridge: stream %u fps %u/%u", c.stream_id, fps.first,
                  fps.second);
      }
    }
    else
    {
      info.SetChannels(c.channels);
      info.SetSampleRate(c.sample_rate);
      info.SetBitsPerSample(c.bits_per_sample);
    }
    return true;
  }

  void EnableStream(int streamid, bool enable) override {}
  bool OpenStream(int streamid) override { return true; }

  DEMUX_PACKET* DemuxRead() override
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_discard && m_discardSince != Clock::time_point{} &&
        Clock::now() - m_discardSince > std::chrono::seconds(3))
    {
      kodi::Log(ADDON_LOG_WARNING, "cefbridge: page did not follow Kodi's seek, resuming");
      m_discard = false;
      m_discardSince = {};
    }
    if (m_hold && Clock::now() - m_holdSince > std::chrono::milliseconds(1500))
    {
      kodi::Log(ADDON_LOG_WARNING, "cefbridge: no seek from Kodi after START, releasing");
      m_hold = false;
    }
    m_cv.wait_for(lock, std::chrono::milliseconds(50),
                  [this] { return (!m_queue.empty() && !m_hold) || m_dead || m_abort; });
    m_abort = false;
    // The renderer is gone (browser closed or crashed, page gone without
    // stopping us): end now. Playing out the queue would keep video and sound
    // going for as long as the page had buffered ahead.
    if (m_dead && !m_queue.empty())
    {
      kodi::Log(ADDON_LOG_INFO, "cefbridge: renderer gone, dropping %zu queued samples", m_queue.size());
      m_queue.clear();
    }
    if (!m_queue.empty() && !m_hold)
    {
      Sample s = std::move(m_queue.front());
      m_queue.pop_front();
      lock.unlock();
      DEMUX_PACKET* pkt = AllocateDemuxPacket(static_cast<int>(s.data.size()));
      if (!pkt)
        return nullptr;
      std::memcpy(pkt->pData, s.data.data(), s.data.size());
      pkt->iSize = static_cast<int>(s.data.size());
      pkt->iStreamId = static_cast<int>(s.stream);
      pkt->pts = static_cast<double>(s.pts);
      pkt->dts = STREAM_NOPTS_VALUE;
      pkt->duration = static_cast<double>(s.dur);
      m_delivered++;
      return pkt;
    }
    if (m_dead)
    {
      if (!m_endLogged)
        kodi::Log(ADDON_LOG_INFO, "cefbridge: renderer gone, end of stream, delivered %llu",
                  static_cast<unsigned long long>(m_delivered));
      m_endLogged = true;
      return nullptr;
    }
    // At the page's end of stream, do not end Kodi's player: VideoPlayer
    // closes it once its queues run dry, and a looping <video> or a seek back
    // after "ended" would then have nothing to seek. Chromium either loops
    // (FLUSH + START + Player.Seek) or pauses at the end; the player ends
    // when the renderer disconnects.
    bool allEos = !m_streams.empty();
    for (const auto& s : m_streams)
      allEos &= s.second.eos;
    if (allEos && !m_eosLogged)
    {
      kodi::Log(ADDON_LOG_INFO, "cefbridge: end of stream from renderer, holding player "
                "(delivered %llu)", static_cast<unsigned long long>(m_delivered));
      m_eosLogged = true;
    }
    return AllocateDemuxPacket(0);  // nothing (yet); not EOF
  }

  bool DemuxSeekTime(double time, bool backwards, double& startpts) override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    kodi::Log(ADDON_LOG_INFO, "cefbridge: DemuxSeekTime %.3f s (hold=%d, queued=%zu)",
              time / 1000.0, m_hold ? 1 : 0, m_queue.size());
    // Not the seek that follows the page's START: Kodi seeks on its own (its
    // OSD, a remote app). The browser makes the page follow; until its START,
    // queued and new samples are from the old position.
    if (m_started && !m_hold && std::abs(time * 1000.0 - m_lastStartUs) > 1e6)
    {
      kodi::Log(ADDON_LOG_INFO, "cefbridge: seek from Kodi, waiting for the page");
      m_queue.clear();
      m_discard = true;
      m_discardSince = Clock::now();
    }
    m_hold = false;
    startpts = time * 1000.0;  // ms -> STREAM_TIME_BASE (us)
    m_cv.notify_all();
    return true;
  }

  void DemuxAbort() override
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_abort = true;
    m_cv.notify_all();
  }

  void DemuxFlush() override {}
  void DemuxReset() override {}

private:
  bool PendingExtradata() const
  {
    for (const auto& s : m_streams)
      if (s.second.needsExtra)
        return true;
    return false;
  }

  // The video stream's frame rate as a rate/scale pair for
  // InputstreamInfo::SetFpsRate/SetFpsScale, from the median pts step of
  // the first queued video samples (snapped to a standard rate when
  // close). Without it Kodi opens the stream with an unknown rate and
  // reconfigures the renderer while CalcFrameRate settles. Waits briefly
  // for samples to arrive; {0, 0} when there is nothing to measure.
  // Caller holds m_mutex through lock.
  std::pair<unsigned int, unsigned int> VideoFps(std::unique_lock<std::mutex>& lock,
                                                 uint32_t videoId)
  {
    auto queued = [this, videoId] {
      unsigned int n = 0;
      for (const auto& s : m_queue)
        if (s.stream == videoId && ++n >= 16)
          break;
      return n;
    };
    if (queued() < 16 && !m_dead)
      m_cv.wait_for(lock, std::chrono::milliseconds(500),
                    [this, videoId, &queued] { return queued() >= 16 || m_dead; });

    // Samples queue in decode order; sort the first pts into presentation
    // order (B-frames) before measuring, else steps straddle GOPs.
    std::vector<int64_t> pts;
    int64_t firstDur = 0;
    for (const auto& s : m_queue)
    {
      if (s.stream != videoId)
        continue;
      if (!firstDur)
        firstDur = s.dur;
      pts.push_back(s.pts);
      if (pts.size() >= 32)
        break;
    }
    std::sort(pts.begin(), pts.end());
    std::vector<int64_t> steps;
    for (size_t i = 1; i < pts.size(); ++i)
      if (pts[i] > pts[i - 1])
        steps.push_back(pts[i] - pts[i - 1]);
    int64_t step = 0;
    if (!steps.empty())
    {
      std::sort(steps.begin(), steps.end());
      step = steps[steps.size() / 2];
    }
    else if (firstDur > 0)
    {
      step = firstDur;
    }
    if (step <= 0)
      return {0, 0};
    const struct
    {
      unsigned int rate;
      unsigned int scale;
    } standards[] = {{24000, 1001}, {24, 1},    {25, 1},    {30000, 1001}, {30, 1},
                     {48000, 1001}, {48, 1},    {50, 1},    {60000, 1001}, {60, 1},
                     {120000, 1001}, {120, 1}};
    for (const auto& f : standards)
    {
      const double stdStep = 1e6 * static_cast<double>(f.scale) / f.rate;
      if (std::abs(static_cast<double>(step) - stdStep) <= 1000.0)
        return {f.rate, f.scale};
    }
    return {static_cast<unsigned int>(std::llround(1e9 / static_cast<double>(step))), 1000};
  }

  void ReadLoop()
  {
    std::vector<uint8_t> buf;
    while (!m_stop)
    {
      MsgHeader h{};
      if (!ReadFull(m_fd, &h, sizeof(h)
#ifdef _WIN32
                    , m_readEvent, m_stopEvent
#endif
                    ) || h.magic != kMagic || h.len > kMaxPayload)
        break;
      buf.resize(h.len);
      if (h.len && !ReadFull(m_fd, buf.data(), h.len
#ifdef _WIN32
                             , m_readEvent, m_stopEvent
#endif
                             ))
        break;
      Handle(h.type, buf);
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_stop)
      kodi::Log(ADDON_LOG_INFO, "cefbridge: renderer disconnected");
    m_dead = true;
    m_cv.notify_all();
  }

  void Handle(uint16_t type, const std::vector<uint8_t>& p)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (type)
    {
      case kConfig:
      {
        if (p.size() < sizeof(ConfigPayload))
          return;
        StreamCfg s;
        std::memcpy(&s.cfg, p.data(), sizeof(ConfigPayload));
        s.extra.assign(p.begin() + sizeof(ConfigPayload),
                       p.begin() + sizeof(ConfigPayload) +
                           std::min<size_t>(s.cfg.extradata_len, p.size() - sizeof(ConfigPayload)));
        s.needsExtra = s.extra.empty() && s.cfg.kind == kVideo &&
                       (IsCodec(s.cfg, "h264") || IsCodec(s.cfg, "hevc") || IsCodec(s.cfg, "av1"));
        kodi::Log(ADDON_LOG_INFO, "cefbridge: stream %u %s %.16s %ux%u ch=%u rate=%u extra=%zu",
                  s.cfg.stream_id, s.cfg.kind == kVideo ? "video" : "audio", s.cfg.codec,
                  s.cfg.width, s.cfg.height, s.cfg.channels, s.cfg.sample_rate, s.extra.size());
        m_streams[s.cfg.stream_id] = std::move(s);
        break;
      }
      case kConfigEnd:
        m_configDone = true;
        break;
      case kSample:
      {
        if (m_discard || p.size() < sizeof(SamplePayload))
          return;
        SamplePayload sp;
        std::memcpy(&sp, p.data(), sizeof(sp));
        Sample s;
        s.stream = sp.stream_id;
        s.flags = sp.flags;
        s.pts = sp.pts_us;
        s.dur = sp.dur_us;
        s.data.assign(p.begin() + sizeof(sp), p.end());
        auto st = m_streams.find(s.stream);
        if (st != m_streams.end() && st->second.needsExtra && (s.flags & kKeyFrame))
        {
          st->second.extra = IsCodec(st->second.cfg, "av1")
                                 ? ExtractAv1SequenceHeader(s.data)
                                 : ExtractParameterSets(s.data, IsCodec(st->second.cfg, "hevc"));
          st->second.needsExtra = st->second.extra.empty();
          kodi::Log(ADDON_LOG_INFO, "cefbridge: stream %u extradata from keyframe: %zu bytes",
                    s.stream, st->second.extra.size());
        }
        m_maxPtsUs = std::max(m_maxPtsUs, s.pts + std::max<int64_t>(s.dur, 0));
        m_queue.push_back(std::move(s));
        break;
      }
      case kFlush:
        kodi::Log(ADDON_LOG_INFO, "cefbridge: FLUSH (dropping %zu queued)", m_queue.size());
        m_queue.clear();
        m_discard = true;
        m_discardSince = {};
        for (auto& s : m_streams)
          s.second.eos = false;
        m_eosLogged = false;
        break;
      case kStart:
      {
        StartPayload sp{};
        std::memcpy(&sp, p.data(), std::min(p.size(), sizeof(sp)));
        m_discard = false;
        m_discardSince = {};
        m_lastStartUs = sp.time_us;
        // After the first start, a new position means the renderer also asked
        // Kodi to seek: hold samples until DemuxSeekTime() so VideoPlayer's
        // seek flush does not throw them away.
        if (m_started)
        {
          m_hold = true;
          m_holdSince = Clock::now();
        }
        m_started = true;
        kodi::Log(ADDON_LOG_INFO, "cefbridge: START %.3f s (hold=%d)", sp.time_us / 1e6,
                  m_hold ? 1 : 0);
        break;
      }
      case kEos:
      {
        EosPayload ep{};
        std::memcpy(&ep, p.data(), std::min(p.size(), sizeof(ep)));
        auto it = m_streams.find(ep.stream_id);
        if (it != m_streams.end())
          it->second.eos = true;
        break;
      }
      default:
        break;
    }
    m_cv.notify_all();
  }

  BridgeHandle m_fd = kInvalidBridgeHandle;
#ifdef _WIN32
  HANDLE m_readEvent = nullptr;
  HANDLE m_stopEvent = nullptr;
#endif
  std::thread m_reader;
  std::atomic<bool> m_stop{false};
  std::mutex m_mutex;
  std::condition_variable m_cv;
  std::map<uint32_t, StreamCfg> m_streams;
  std::deque<Sample> m_queue;
  bool m_configDone = false;
  bool m_dead = false;
  bool m_eosLogged = false;  // demux thread / under m_mutex
  bool m_endLogged = false;
  bool m_abort = false;
  bool m_discard = false;
  bool m_started = false;
  bool m_hold = false;
  Clock::time_point m_holdSince;
  Clock::time_point m_discardSince;  // set while dropping samples after a seek from Kodi
  int64_t m_lastStartUs = 0;
  int64_t m_maxPtsUs = 0;  // end of the newest sample (live streams' end)
  uint64_t m_delivered = 0;
  std::string m_path;  // our unix socket, as the browser addon knows it
  PageVideoDurationFn m_pageVideoDuration = nullptr;
};

class CBridgeAddon : public kodi::addon::CAddonBase
{
public:
  ADDON_STATUS CreateInstance(const kodi::addon::IInstanceInfo& instance,
                              KODI_ADDON_INSTANCE_HDL& hdl) override
  {
    if (instance.IsType(ADDON_INSTANCE_INPUTSTREAM))
    {
      hdl = new CBridgeStream(instance);
      return ADDON_STATUS_OK;
    }
    return ADDON_STATUS_NOT_IMPLEMENTED;
  }
};

} // namespace

ADDONCREATOR(CBridgeAddon)
