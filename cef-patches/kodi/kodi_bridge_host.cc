// Kodi media bridge host (browser process). See kodi_bridge_host.h and
// kodi_bridge.mojom.

#ifdef UNSAFE_BUFFERS_BUILD
#pragma allow_unsafe_buffers
#endif

#include "cef/libcef/browser/kodi/kodi_bridge_host.h"

#include "build/build_config.h"
#if BUILDFLAG(IS_WIN)
#include <winsock2.h>
#include <windows.h>

#include <mutex>
#include <thread>
#include <utility>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <string>

#include "base/command_line.h"
#include "base/files/scoped_file.h"
#include "base/functional/bind.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/process/process.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#if BUILDFLAG(IS_WIN)
#include "base/win/scoped_handle.h"
#include "cef/libcef/common/kodi_pipe_io_win.h"
#endif
#include "base/task/thread_pool.h"
#include "base/threading/scoped_blocking_call.h"
#include "cef/libcef/common/mojom/kodi_bridge.mojom.h"
#include "cef/libcef/renderer/kodi/kodi_media_bridge.h"
#include "content/browser/process_lock.h"
#include "content/browser/security/cpsp/child_process_security_policy_impl.h"
#include "mojo/public/cpp/bindings/self_owned_receiver.h"
#include "mojo/public/cpp/platform/platform_handle.h"

namespace kodi {
namespace {

// A page has few videos; a renderer asking for more is misbehaving.
constexpr size_t kMaxListeners = 8;
// Accept() blocks this render process's host sequence: keep each wait short,
// the renderer calls again until its own deadline.
constexpr uint32_t kMaxAcceptWaitMs = 250;

std::atomic<int> g_socket_counter{0};

bool IsPlaneId(const std::string& s) {
  return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) {
           return base::IsHexDigit(c);
         });
}

void Log(const std::string& msg) {
  LOG(WARNING) << "[kodi-bridge host] " << msg;
}

#if BUILDFLAG(IS_WIN)
bool EnsureWinsock() {
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, [] {
    WSADATA data{};
    ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  });
  return ok;
}

std::wstring PipePath(const std::string& token) {
  const std::string full = "\\\\.\\pipe\\" + token;
  return std::wstring(full.begin(), full.end());  // tokens are ASCII
}

// Forwards between Kodi's TCP JSON-RPC socket and the named-pipe client end
// the renderer holds: a socket HANDLE cannot travel over Mojo on Windows
// (handles are duplicated with DuplicateHandle, which sockets reject), but
// a pipe handle can. The browser side keeps the server end and pumps bytes.
struct RpcProxy {
  SOCKET tcp;
  base::win::ScopedHandle pipe;
  base::win::ScopedHandle stop;

  void Stop() {
    SetEvent(stop.get());
    shutdown(tcp, SD_BOTH);
  }
};

void RunRpcProxy(std::shared_ptr<RpcProxy> proxy) {
  std::thread to_pipe([proxy] {
    base::win::ScopedHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    char buf[16384];
    while (event.is_valid()) {
      const int n = recv(proxy->tcp, buf, sizeof(buf), 0);
      if (n <= 0) {
        break;
      }
      for (DWORD offset = 0; offset < static_cast<DWORD>(n);) {
        DWORD put = 0;
        if (!kodi_pipe::Transfer(proxy->pipe.get(), true, buf + offset,
                                 n - offset, event.get(), proxy->stop.get(),
                                 INFINITE, put)) {
          proxy->Stop();
          return;
        }
        offset += put;
      }
    }
    proxy->Stop();
  });
  {
    base::win::ScopedHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    char buf[16384];
    DWORD got = 0;
    while (event.is_valid() &&
           kodi_pipe::Transfer(proxy->pipe.get(), false, buf, sizeof(buf),
                               event.get(), proxy->stop.get(), INFINITE, got)) {
      size_t left = got;
      const char* p = buf;
      bool sent = true;
      while (left > 0) {
        const int n = send(proxy->tcp, p, static_cast<int>(left), 0);
        if (n <= 0) {
          sent = false;
          break;
        }
        p += n;
        left -= static_cast<size_t>(n);
      }
      if (!sent) {
        break;
      }
    }
    proxy->Stop();
  }
  to_pipe.join();
  closesocket(proxy->tcp);
}
#endif  // BUILDFLAG(IS_WIN)

// Compatibility mode list: --kodi-compat-sites (cefhost, from the browser
// addon's settings): registrable domains, comma-separated, as cefhost's
// site_key() makes them. A domain covers its subdomains.
bool InCompatibilityList(const std::string& host) {
  static const base::NoDestructor<std::vector<std::string>> sites([] {
    return base::SplitString(
        base::CommandLine::ForCurrentProcess()->GetSwitchValueASCII(
            "kodi-compat-sites"),
        ",", base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
  }());
  const std::string h = base::ToLowerASCII(host);
  for (const std::string& site : *sites) {
    if (h == site || (h.size() > site.size() && base::EndsWith(h, site) &&
                      h[h.size() - site.size() - 1] == '.')) {
      return true;
    }
  }
  return false;
}

// One per render process; the process lock comes from the security policy,
// which any thread may ask.
class SiteHost : public mojom::KodiSiteHost {
 public:
  explicit SiteHost(int render_process_id)
      : render_process_id_(render_process_id) {}

  void UseChromiumMedia(UseChromiumMediaCallback callback) override {
    const content::ProcessLock lock =
        content::ChildProcessSecurityPolicyImpl::GetInstance()->GetProcessLock(
            render_process_id_);
    if (lock.is_invalid() || !lock.IsASiteOrOrigin()) {
      std::move(callback).Run(false, false);
      return;
    }
    const std::string host(lock.GetProcessLockURL().host());
    const bool chromium = InCompatibilityList(host);
    if (chromium) {
      Log(host + ": compatibility mode, Chromium plays its media");
    }
    std::move(callback).Run(true, chromium);
  }

 private:
  const int render_process_id_;
};

// One per render process, on its own sequence that may block (thread pool).
class BridgeHost : public mojom::KodiBridgeHost {
 public:
  BridgeHost() = default;
  BridgeHost(const BridgeHost&) = delete;
  BridgeHost& operator=(const BridgeHost&) = delete;

  ~BridgeHost() override {
    // The render process is gone: no stream for its pending Player.Opens.
#if BUILDFLAG(IS_WIN)
    for (auto& entry : listeners_) {
      entry.second.Cancel();
    }
#else
    for (const auto& [path, fd] : listeners_) {
      unlink(path.c_str());
    }
#endif
  }

  void ConnectJsonRpc(ConnectJsonRpcCallback callback) override {
    base::ScopedBlockingCall blocking(FROM_HERE, base::BlockingType::MAY_BLOCK);
#if BUILDFLAG(IS_WIN)
    SOCKET tcp = INVALID_SOCKET;
    if (EnsureWinsock()) {
      tcp = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_port = htons(9090);
      a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      if (tcp != INVALID_SOCKET &&
          connect(tcp, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        closesocket(tcp);
        tcp = INVALID_SOCKET;
      }
    }
    base::win::ScopedHandle server;
    base::win::ScopedHandle client;
    if (tcp != INVALID_SOCKET) {
      const std::string token = base::StringPrintf(
          "kodirpc-%d-%d", base::Process::Current().Pid(), ++g_socket_counter);
      const std::wstring name = PipePath(token);
      server = base::win::ScopedHandle(CreateNamedPipeW(
          name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
          PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64 * 1024,
          64 * 1024, 0, nullptr));
      if (server.is_valid()) {
        client = base::win::ScopedHandle(CreateFileW(
            name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
      }
      // CreateFile connects the client even before ConnectNamedPipe is called.
    }
    base::win::ScopedHandle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!client.is_valid() || !stop.is_valid()) {
      if (tcp != INVALID_SOCKET) {
        closesocket(tcp);
      }
      Log("cannot connect to Kodi JSON-RPC 127.0.0.1:9090");
      std::move(callback).Run(mojo::PlatformHandle());
      return;
    }
    auto proxy = std::make_shared<RpcProxy>();
    proxy->tcp = tcp;
    proxy->pipe = std::move(server);
    proxy->stop = std::move(stop);
    std::thread([proxy] { RunRpcProxy(proxy); }).detach();
    std::move(callback).Run(mojo::PlatformHandle(std::move(client)));
#else
    base::ScopedFD fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9090);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!fd.is_valid() ||
        connect(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
      Log("cannot connect to Kodi JSON-RPC 127.0.0.1:9090");
      std::move(callback).Run(mojo::PlatformHandle());
      return;
    }
    std::move(callback).Run(mojo::PlatformHandle(std::move(fd)));
#endif
  }

  void Listen(const std::string& plane_id, ListenCallback callback) override {
    if (listeners_.size() >= kMaxListeners) {
      Log("too many listening sockets");
      std::move(callback).Run(std::string());
      return;
    }
#if BUILDFLAG(IS_WIN)
    // The browser addon takes the plane id from the name
    // (kodibridge-<pid>-<n>-<plane id>) to place the video hole; the pipe is
    // \\.\pipe\<name>.
    const std::string token = base::StringPrintf(
        "kodibridge-%d-%d-%s", base::Process::Current().Pid(),
        ++g_socket_counter, IsPlaneId(plane_id) ? plane_id.c_str() : "0");
    auto it = listeners_.try_emplace(token).first;
    Listener& listener = it->second;
    listener.server = base::win::ScopedHandle(CreateNamedPipeW(
        PipePath(token).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                                    FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
            PIPE_REJECT_REMOTE_CLIENTS, 1, 256 * 1024, 0, 0, nullptr));
    listener.event = base::win::ScopedHandle(
        CreateEventW(nullptr, TRUE, FALSE, nullptr));
    bool ok = listener.server.is_valid() && listener.event.is_valid();
    if (ok) {
      listener.overlapped = {};
      listener.overlapped.hEvent = listener.event.get();
      if (ConnectNamedPipe(listener.server.get(), &listener.overlapped)) {
        listener.pending = false;
      } else if (GetLastError() == ERROR_IO_PENDING) {
        listener.pending = true;
      } else if (GetLastError() == ERROR_PIPE_CONNECTED) {
        listener.pending = false;
      } else {
        ok = false;
      }
    }
    if (!ok) {
      listeners_.erase(it);
      Log("cannot listen on " + token);
      std::move(callback).Run(std::string());
      return;
    }
    std::move(callback).Run(token);
#else
    // The browser addon takes the plane id from the name
    // (kodibridge-<pid>-<n>-<plane id>.sock) to place the video hole.
    const std::string path = base::StringPrintf(
        "/tmp/kodibridge-%d-%d-%s.sock", getpid(), ++g_socket_counter,
        IsPlaneId(plane_id) ? plane_id.c_str() : "0");
    unlink(path.c_str());
    base::ScopedFD fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (!fd.is_valid() ||
        bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(fd.get(), 1) != 0) {
      Log("cannot listen on " + path);
      unlink(path.c_str());
      std::move(callback).Run(std::string());
      return;
    }
    listeners_[path] = std::move(fd);
    std::move(callback).Run(path);
#endif
  }

  void Accept(const std::string& path,
              uint32_t timeout_ms,
              AcceptCallback callback) override {
    auto it = listeners_.find(path);
    if (it == listeners_.end()) {
      std::move(callback).Run(mojo::PlatformHandle());
      return;
    }
    base::ScopedBlockingCall blocking(FROM_HERE, base::BlockingType::MAY_BLOCK);
#if BUILDFLAG(IS_WIN)
    Listener& listener = it->second;
    if (listener.pending) {
      const DWORD ms = std::min(timeout_ms, kMaxAcceptWaitMs);
      if (WaitForSingleObject(listener.event.get(), ms) != WAIT_OBJECT_0) {
        std::move(callback).Run(mojo::PlatformHandle());
        return;
      }
      DWORD bytes = 0;
      const BOOL ok = GetOverlappedResult(listener.server.get(),
                                          &listener.overlapped, &bytes, FALSE);
      if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
        // The client went away before connecting: listen again.
        DisconnectNamedPipe(listener.server.get());
        ResetEvent(listener.event.get());
        listener.overlapped = {};
        listener.overlapped.hEvent = listener.event.get();
        listener.pending = false;
        if (!ConnectNamedPipe(listener.server.get(), &listener.overlapped)) {
          const DWORD error = GetLastError();
          listener.pending = error == ERROR_IO_PENDING;
          if (!listener.pending && error != ERROR_PIPE_CONNECTED) {
            listeners_.erase(it);
          }
        }
        std::move(callback).Run(mojo::PlatformHandle());
        return;
      }
      listener.pending = false;
    }
    // One stream per element: the name is no longer needed.
    base::win::ScopedHandle server = std::move(listener.server);
    listeners_.erase(it);
    std::move(callback).Run(mojo::PlatformHandle(std::move(server)));
#else
    pollfd p{it->second.get(), POLLIN, 0};
    const int ms = static_cast<int>(std::min(timeout_ms, kMaxAcceptWaitMs));
    if (poll(&p, 1, ms) <= 0) {
      std::move(callback).Run(mojo::PlatformHandle());
      return;
    }
    base::ScopedFD stream(
        accept4(it->second.get(), nullptr, nullptr, SOCK_CLOEXEC));
    if (!stream.is_valid()) {
      std::move(callback).Run(mojo::PlatformHandle());
      return;
    }
    // One stream per element: the name is no longer needed.
    unlink(path.c_str());
    listeners_.erase(it);
    std::move(callback).Run(mojo::PlatformHandle(std::move(stream)));
#endif
  }

  void Unlisten(const std::string& path) override {
    auto it = listeners_.find(path);
    if (it == listeners_.end()) {
      return;
    }
#if BUILDFLAG(IS_WIN)
    it->second.Cancel();
#else
    unlink(path.c_str());
#endif
    listeners_.erase(it);
  }

 private:
#if BUILDFLAG(IS_WIN)
  struct Listener {
    base::win::ScopedHandle server;
    base::win::ScopedHandle event;  // signalled when the connect completes
    OVERLAPPED overlapped{};
    bool pending = false;

    void Cancel() {
      if (pending) {
        CancelIoEx(server.get(), &overlapped);
        DWORD bytes = 0;
        GetOverlappedResult(server.get(), &overlapped, &bytes, TRUE);
      }
    }
  };
  std::map<std::string, Listener> listeners_;
#else
  std::map<std::string, base::ScopedFD> listeners_;
#endif
};

}  // namespace

void ExposeBridgeHost(service_manager::BinderRegistry* registry,
                      int render_process_id) {
  if (!IsMediaBridgeEnabled()) {
    return;
  }
  registry->AddInterface<mojom::KodiSiteHost>(
      base::BindRepeating(
          [](int id, mojo::PendingReceiver<mojom::KodiSiteHost> receiver) {
            mojo::MakeSelfOwnedReceiver(std::make_unique<SiteHost>(id),
                                        std::move(receiver));
          },
          render_process_id),
      base::ThreadPool::CreateSequencedTaskRunner(
          {base::TaskPriority::USER_BLOCKING}));
  registry->AddInterface<mojom::KodiBridgeHost>(
      base::BindRepeating(
          [](mojo::PendingReceiver<mojom::KodiBridgeHost> receiver) {
            mojo::MakeSelfOwnedReceiver(std::make_unique<BridgeHost>(),
                                        std::move(receiver));
          }),
      base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskPriority::USER_BLOCKING}));
}

}  // namespace kodi
