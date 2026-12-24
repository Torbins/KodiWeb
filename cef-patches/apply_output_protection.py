#!/usr/bin/env python3
"""Output protection for the Widevine CDM in windowless CEF inside Kodi (idempotent).

1. KODI_OUTPUT_PROTECTION: Chrome's OutputProtectionProxy answers (false, 0, 0)
   ("query failed") when the frame has no native view, which is always the
   case for a windowless (OSR) CEF browser. Desktop Linux uses the view only on
   ChromeOS; elsewhere Chrome answers (true, 0, 0) for any live frame. So off
   ChromeOS check only that the frame exists.

2. KODI_OUTPUT_PROTECTION_HDCP (Linux): report the real video output link and
   its real HDCP state, and turn HDCP on. Kodi owns the display (DRM master),
   so the browser asks Kodi over JSON-RPC: System.GetOutputProtection and
   System.SetOutputProtection (Kodi patch kodi-999.07). HDCP is requested
   while any frame's CDM uses output protection: when the CDM asks for it
   (EnableProtection) and also on its first status query, because the
   Widevine CDM queries once at init and does not ask. A query waits up to
   3 s for the kernel to finish the HDCP handshake. The protection bit is
   set only when the kernel reports the link protected ("enabled"). Without
   that Kodi (no answer), this behaves like 1.: (true, 0, 0).

Only report HDCP when the output is protected. The Kodi-side connector
selection and JSON-RPC methods are documented in cefbrowser/kodi-patches/README.md.

Usage: apply_output_protection.py <chromium/src>
"""
import pathlib
import sys

SRC = pathlib.Path(sys.argv[1])
rel = "chrome/browser/media/output_protection_proxy.cc"
p = SRC / rel
s = p.read_text()


def replace_once(s, old, new):
    if s.count(old) != 1:
        sys.exit(f"anchor not unique/found in {rel}:\n{old}")
    return s.replace(old, new)


# --- 1. a live frame is enough off ChromeOS ---------------------------------
MARK1 = "KODI_OUTPUT_PROTECTION:"
if MARK1 in s:
    print(f"skip (already patched): {rel} [frame check]")
else:
    s = replace_once(
        s, """  if (!GetRenderFrameView(render_process_id_, render_frame_id_)) {""",
        """  // KODI_OUTPUT_PROTECTION: a windowless (OSR) CEF frame has no native view.
  // Off ChromeOS the view is not used, so only require a live frame.
#if BUILDFLAG(IS_CHROMEOS)
  if (!GetRenderFrameView(render_process_id_, render_frame_id_)) {
#else
  if (!content::RenderFrameHost::FromID(render_process_id_,
                                        render_frame_id_)) {
#endif""")
    # Used only on ChromeOS now (-Werror,-Wunused-function).
    helper = "gfx::NativeView GetRenderFrameView(int render_process_id, int render_frame_id) {"
    s = replace_once(s, helper, "[[maybe_unused]] " + helper)
    print(f"patched: {rel} [frame check]")

# --- 2. real HDMI/HDCP state through Kodi -----------------------------------
MARK2 = "KODI_OUTPUT_PROTECTION_HDCP"
if MARK2 in s:
    print(f"skip (already patched): {rel} [hdcp]")
    p.write_text(s)
    sys.exit(0)

s = replace_once(s, '#include "chrome/browser/media/output_protection_proxy.h"\n',
                 '''#ifdef UNSAFE_BUFFERS_BUILD
// KODI_OUTPUT_PROTECTION_HDCP: socket I/O with plain buffers.
#pragma allow_unsafe_buffers
#endif

#include "chrome/browser/media/output_protection_proxy.h"
''')

s = replace_once(s, '#include "ui/display/types/display_constants.h"\n',
                 '''#include "ui/display/types/display_constants.h"

#if BUILDFLAG(IS_LINUX)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <set>
#include <string>
#include <string_view>

#include "base/files/scoped_file.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/threading/platform_thread.h"
#include "base/threading/scoped_blocking_call.h"
#include "base/time/time.h"
#include "base/values.h"
#endif  // BUILDFLAG(IS_LINUX)
''')

HELPERS = r'''
#if BUILDFLAG(IS_LINUX)
namespace {

// KODI_OUTPUT_PROTECTION_HDCP: the video output link and its HDCP state come
// from Kodi, which owns the display (System.Get/SetOutputProtection, Kodi
// patch kodi-999.07). See cef-patches/apply_output_protection.py.

constexpr int kKodiTimeoutMs = 1000;
// How long a status query waits for the HDCP handshake to finish.
constexpr base::TimeDelta kHdcpWait = base::Seconds(3);
// After a wait that timed out (a sink without HDCP), don't wait again soon.
constexpr base::TimeDelta kHdcpRetryWaitAfter = base::Seconds(30);

struct KodiLinkStatus {
  uint32_t link_mask = 0;
  uint32_t protection_mask = 0;
};

// Kodi's tasks: one sequence keeps enable/disable/query in order.
scoped_refptr<base::SequencedTaskRunner> KodiTaskRunner() {
  static base::NoDestructor<scoped_refptr<base::SequencedTaskRunner>> runner(
      base::ThreadPool::CreateSequencedTaskRunner(
          {base::MayBlock(), base::TaskPriority::USER_VISIBLE,
           base::TaskShutdownBehavior::BLOCK_SHUTDOWN}));
  return *runner;
}

// Proxies (UI thread) whose CDM uses output protection. HDCP stays requested
// while there is one.
std::set<const void*>& HdcpClients() {
  static base::NoDestructor<std::set<const void*>> clients;
  return *clients;
}

// Length of the JSON object at the start of |buf|, or 0 if not complete yet.
size_t CompleteObjectLength(const std::string& buf) {
  int depth = 0;
  bool in_string = false;
  bool escape = false;
  for (size_t i = 0; i < buf.size(); ++i) {
    const char c = buf[i];
    if (in_string) {
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}' && --depth == 0) {
      return i + 1;
    }
  }
  return 0;
}

// One blocking JSON-RPC call to Kodi at 127.0.0.1:9090. Returns its "result",
// or nothing on any failure (no Kodi, an error reply, a timeout).
std::optional<base::Value> KodiCall(const std::string& method,
                                    base::DictValue params) {
  base::ScopedBlockingCall blocking(FROM_HERE, base::BlockingType::MAY_BLOCK);
  base::ScopedFD fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(9090);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (!fd.is_valid() ||
      connect(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
    return std::nullopt;
  }
  base::DictValue request;
  request.Set("jsonrpc", "2.0");
  request.Set("method", method);
  request.Set("params", std::move(params));
  request.Set("id", 1);
  std::string out;
  if (!base::JSONWriter::Write(request, &out) ||
      send(fd.get(), out.data(), out.size(), MSG_NOSIGNAL) !=
          static_cast<ssize_t>(out.size())) {
    return std::nullopt;
  }
  const base::TimeTicks deadline =
      base::TimeTicks::Now() + base::Milliseconds(kKodiTimeoutMs);
  std::string buf;
  for (;;) {
    // Kodi may send notifications first: skip objects without our id.
    while (size_t n = CompleteObjectLength(buf)) {
      std::optional<base::DictValue> reply =
          base::JSONReader::ReadDict(std::string_view(buf).substr(0, n),
                                     base::JSON_PARSE_RFC);
      buf.erase(0, n);
      if (!reply || reply->FindInt("id") != 1) {
        continue;
      }
      const base::Value* result = reply->Find("result");
      if (!result) {
        return std::nullopt;
      }
      return result->Clone();
    }
    const int ms = static_cast<int>(
        (deadline - base::TimeTicks::Now()).InMilliseconds());
    pollfd pfd{fd.get(), POLLIN, 0};
    if (ms <= 0 || poll(&pfd, 1, ms) <= 0) {
      return std::nullopt;
    }
    char chunk[4096];
    const ssize_t got = recv(fd.get(), chunk, sizeof(chunk), 0);
    if (got <= 0) {
      return std::nullopt;
    }
    buf.append(chunk, static_cast<size_t>(got));
  }
}

uint32_t LinkMaskForConnectorType(const std::string& type) {
  // Kodi's names for DRM connector types (CDRMConnector::GetType()).
  if (type == "HDMI-A" || type == "HDMI-B") {
    return display::DISPLAY_CONNECTION_TYPE_HDMI;
  }
  if (type == "DP") {
    return display::DISPLAY_CONNECTION_TYPE_DISPLAYPORT;
  }
  if (type == "DVI-I" || type == "DVI-D" || type == "DVI-A") {
    return display::DISPLAY_CONNECTION_TYPE_DVI;
  }
  if (type == "VGA") {
    return display::DISPLAY_CONNECTION_TYPE_VGA;
  }
  if (type == "eDP" || type == "LVDS" || type == "DSI") {
    return display::DISPLAY_CONNECTION_TYPE_INTERNAL;
  }
  return display::DISPLAY_CONNECTION_TYPE_UNKNOWN;
}

bool SetKodiHdcp(bool enable) {
  base::DictValue params;
  params.Set("hdcp", enable);
  std::optional<base::Value> result =
      KodiCall("System.SetOutputProtection", std::move(params));
  const bool ok = result && result->is_string() && result->GetString() == "OK";
  LOG(WARNING) << "[kodi-hdcp] " << (enable ? "enable" : "disable")
               << (ok ? " requested" : " failed (no Kodi, or no HDCP here)");
  return ok;
}

// The output as Kodi reports it: connector name, type and HDCP state.
struct KodiOutput {
  bool known = false;
  std::string connector;
  std::string type;
  std::string hdcp;
};

KodiOutput GetKodiOutput() {
  KodiOutput output;
  std::optional<base::Value> result =
      KodiCall("System.GetOutputProtection", base::DictValue());
  if (!result || !result->is_dict()) {
    return output;
  }
  const base::DictValue& dict = result->GetDict();
  const std::string* connector = dict.FindString("connector");
  const std::string* type = dict.FindString("type");
  const std::string* hdcp = dict.FindString("hdcp");
  if (!connector || !type || !hdcp) {
    return output;
  }
  output.known = true;
  output.connector = *connector;
  output.type = *type;
  output.hdcp = *hdcp;
  return output;
}

// On the Kodi sequence. |want_hdcp|: a CDM uses output protection, so
// request HDCP if it is off, and wait a little for the handshake.
KodiLinkStatus QueryKodiLink(bool want_hdcp) {
  static base::NoDestructor<std::string> last_logged;
  static base::TimeTicks last_wait_timeout;

  KodiOutput output = GetKodiOutput();
  if (output.known && want_hdcp && output.hdcp == "undesired") {
    SetKodiHdcp(true);
    output.hdcp = "desired";
  }
  if (output.known && want_hdcp && output.hdcp == "desired" &&
      (last_wait_timeout.is_null() ||
       base::TimeTicks::Now() - last_wait_timeout > kHdcpRetryWaitAfter)) {
    const base::TimeTicks deadline = base::TimeTicks::Now() + kHdcpWait;
    while (output.known && output.hdcp != "enabled" &&
           base::TimeTicks::Now() < deadline) {
      base::PlatformThread::Sleep(base::Milliseconds(100));
      output = GetKodiOutput();
    }
    if (output.hdcp != "enabled") {
      last_wait_timeout = base::TimeTicks::Now();
    }
  }

  KodiLinkStatus status;
  if (!output.known) {
    // Not our Kodi: answer like desktop Chrome on Linux.
    return status;
  }
  if (!output.connector.empty()) {
    status.link_mask = LinkMaskForConnectorType(output.type);
  }
  if (output.hdcp == "enabled") {
    status.protection_mask = display::CONTENT_PROTECTION_METHOD_HDCP;
  }
  // The CDM may query often: log changes only.
  const std::string now = output.connector + " (" + output.type + "), hdcp " +
                          output.hdcp + ", link_mask " +
                          base::NumberToString(status.link_mask) +
                          ", protection_mask " +
                          base::NumberToString(status.protection_mask);
  if (now != *last_logged) {
    LOG(WARNING) << "[kodi-hdcp] output " << now;
    *last_logged = now;
  }
  return status;
}

}  // namespace
#endif  // BUILDFLAG(IS_LINUX)
'''
s = replace_once(s, "}  // namespace\n\nOutputProtectionProxy::OutputProtectionProxy(",
                 "}  // namespace\n" + HELPERS + "\nOutputProtectionProxy::OutputProtectionProxy(")
s = replace_once(s, '#include "base/notimplemented.h"\n',
                 '#include "base/notimplemented.h"\n#include "base/strings/string_number_conversions.h"\n')

s = replace_once(s, """OutputProtectionProxy::~OutputProtectionProxy() {
  CHECK_CURRENTLY_ON(content::BrowserThread::UI, base::NotFatalUntil::M161);
}""", """OutputProtectionProxy::~OutputProtectionProxy() {
  CHECK_CURRENTLY_ON(content::BrowserThread::UI, base::NotFatalUntil::M161);
#if BUILDFLAG(IS_LINUX)
  // KODI_OUTPUT_PROTECTION_HDCP: the last CDM that used it is gone.
  if (HdcpClients().erase(this) && HdcpClients().empty()) {
    KodiTaskRunner()->PostTask(
        FROM_HERE, base::BindOnce(base::IgnoreResult(&SetKodiHdcp), false));
  }
#endif
}""")

s = replace_once(s, """#else
  ProcessQueryStatusResult(std::move(callback), true, 0, 0);
#endif  // BUILDFLAG(IS_CHROMEOS)""", """#elif BUILDFLAG(IS_LINUX)
  // KODI_OUTPUT_PROTECTION_HDCP: a CDM that checks the link wants it
  // protected (the Widevine CDM queries once at init and does not ask).
  if (HdcpClients().insert(this).second) {
    LOG(WARNING) << "[kodi-hdcp] a CDM queries the output: requesting HDCP";
  }
  KodiTaskRunner()->PostTaskAndReplyWithResult(
      FROM_HERE, base::BindOnce(&QueryKodiLink, true),
      base::BindOnce(
          [](base::OnceCallback<void(bool, uint32_t, uint32_t)> done,
             KodiLinkStatus status) {
            std::move(done).Run(true, status.link_mask,
                                status.protection_mask);
          },
          base::BindOnce(&OutputProtectionProxy::ProcessQueryStatusResult,
                         weak_ptr_factory_.GetWeakPtr(),
                         std::move(callback))));
#else
  ProcessQueryStatusResult(std::move(callback), true, 0, 0);
#endif  // BUILDFLAG(IS_CHROMEOS)""")

s = replace_once(s, """#else   // BUILDFLAG(IS_CHROMEOS)
  NOTIMPLEMENTED();
  std::move(callback).Run(false);
#endif  // BUILDFLAG(IS_CHROMEOS)""", """#elif BUILDFLAG(IS_LINUX)
  // KODI_OUTPUT_PROTECTION_HDCP: HDCP is on while any CDM wants it.
  LOG(WARNING) << "[kodi-hdcp] a CDM asks for protection mask "
               << desired_method_mask;
  auto& clients = HdcpClients();
  const bool was_wanted = !clients.empty();
  if (desired_method_mask & display::CONTENT_PROTECTION_METHOD_HDCP) {
    clients.insert(this);
  } else {
    clients.erase(this);
  }
  const bool wanted = !clients.empty();
  if (!wanted && !was_wanted) {
    std::move(callback).Run(true);
    return;
  }
  KodiTaskRunner()->PostTaskAndReplyWithResult(
      FROM_HERE, base::BindOnce(&SetKodiHdcp, wanted), std::move(callback));
#else   // BUILDFLAG(IS_CHROMEOS)
  NOTIMPLEMENTED();
  std::move(callback).Run(false);
#endif  // BUILDFLAG(IS_CHROMEOS)""")

p.write_text(s)
print(f"patched: {rel} [hdcp]")
