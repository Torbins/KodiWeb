#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "win_pipe.h"

struct CloseWinHandle
{
  void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using WinHandle = std::unique_ptr<void, CloseWinHandle>;

class BrowserProcess
{
public:
  bool Start(const std::string& executable, const std::string& log,
             const std::vector<std::string>& settings)
  {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    WinHandle childRead, childWrite;
    if (!Pipe(childRead, m_write, inherit) || !Pipe(m_read, childWrite, inherit) ||
        !SetHandleInformation(m_write.get(), HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(m_read.get(), HANDLE_FLAG_INHERIT, 0))
      return false;

    const auto logfile = std::filesystem::u8path(log);
    HANDLE output = CreateFileW(logfile.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE)
      return false;
    WinHandle logHandle(output);
    auto env = Environment(settings);
    env[L"CEFHOST_COMMAND_PIPE"] = std::to_wstring(reinterpret_cast<uintptr_t>(childRead.get()));
    env[L"CEFHOST_EVENT_PIPE"] = std::to_wstring(reinterpret_cast<uintptr_t>(childWrite.get()));
    std::wstring block;
    for (const auto& entry : env)
    {
      block += entry.first + L"=" + entry.second;
      block.push_back(L'\0');
    }
    block.push_back(L'\0');

    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof(start);
    start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    start.StartupInfo.hStdOutput = start.StartupInfo.hStdError = output;
    const HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                     &inherit, OPEN_EXISTING, 0, nullptr);
    if (input == INVALID_HANDLE_VALUE)
      return false;
    WinHandle nullInput(input);
    start.StartupInfo.hStdInput = input;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> attributes(size);
    start.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(start.lpAttributeList, 1, 0, &size))
      return false;
    HANDLE handles[] = {childRead.get(), childWrite.get(), output, input};
    PROCESS_INFORMATION process{};
    const auto program = std::filesystem::u8path(executable);
    std::wstring command = L"\"" + program.native() +
        L"\" --disable-extensions --enable-spatial-navigation --disable-features=Translate,MediaRouter"
        L" --disable-chrome-login-prompt --renderer-process-limit=2";
    const BOOL launched =
        UpdateProcThreadAttribute(start.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  handles, sizeof(handles), nullptr, nullptr) &&
        CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE,
                       EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
                       block.data(), program.parent_path().c_str(), &start.StartupInfo, &process);
    DeleteProcThreadAttributeList(start.lpAttributeList);
    if (!launched)
      return false;
    CloseHandle(process.hThread);
    m_process.reset(process.hProcess);
    return true;
  }

  bool Send(int window, uint32_t type, const void* data, uint32_t len)
  {
    std::lock_guard<std::mutex> lock(m_sendMutex);
    return m_write && ch_win_send(m_write.get(), window, type, data, len);
  }

  int Receive(char* packet) { return ch_win_recv(m_read.get(), packet); }

  WinHandle ReadFrame(uint64_t source, bool texture)
  {
    HANDLE section = nullptr;
    DuplicateHandle(m_process.get(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(source)),
                    GetCurrentProcess(), &section, texture ? 0 : FILE_MAP_READ, FALSE,
                    texture ? DUPLICATE_SAME_ACCESS : 0);
    Send(0, CH_RELEASE_FRAME, &source, sizeof(source));
    return WinHandle(section);
  }

  void Stop()
  {
    if (WaitForSingleObject(m_process.get(), 3000) == WAIT_TIMEOUT)
    {
      TerminateProcess(m_process.get(), 1);
      WaitForSingleObject(m_process.get(), INFINITE);
    }
  }

private:
  static bool Pipe(WinHandle& read, WinHandle& write, SECURITY_ATTRIBUTES& inherit)
  {
    HANDLE r, w;
    if (!CreatePipe(&r, &w, &inherit, CH_MAX_MSG))
      return false;
    read.reset(r);
    write.reset(w);
    return true;
  }

  struct EnvLess
  {
    bool operator()(const std::wstring& lhs, const std::wstring& rhs) const
    {
      return CompareStringOrdinal(lhs.c_str(), -1, rhs.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
  };

  static std::map<std::wstring, std::wstring, EnvLess> Environment(const std::vector<std::string>& settings)
  {
    std::map<std::wstring, std::wstring, EnvLess> env;
    LPWCH inherited = GetEnvironmentStringsW();
    if (inherited)
    {
      for (const wchar_t* p = inherited; *p; p += wcslen(p) + 1)
      {
        std::wstring entry(p);
        const size_t split = entry.find(L'=', 1);
        if (split != std::wstring::npos)
          env.emplace(entry.substr(0, split), entry.substr(split + 1));
      }
      FreeEnvironmentStringsW(inherited);
    }
    for (const auto* key : {L"CHROME_USER_DATA_DIR", L"CHROME_CONFIG_HOME", L"CEFHOST_SWITCHES",
                            L"KODI_MEDIA_BRIDGE", L"KODI_VIDEO_HOLE", L"CEFHOST_POLICY_DIR",
                            L"CEFHOST_COMPAT_SITES", L"CEFHOST_SOFTWARE_FRAMES",
                            L"KODIWEB_FONTS_DIR", L"KODIWEB_CA_FILE", L"KODI_GEOMETRY_PIPE"})
      env.erase(key);
    for (const auto& value : settings)
    {
      const size_t split = value.find('=');
      const auto name = std::filesystem::u8path(value.substr(0, split)).native();
      const auto text = std::filesystem::u8path(value.substr(split + 1)).native();
      env[name] = text;
    }
    return env;
  }

  WinHandle m_process, m_read, m_write;
  std::mutex m_sendMutex;
};
