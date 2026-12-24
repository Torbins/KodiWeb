// script.cefbrowser: web browser window inside Kodi.
//
// Kodi 21 has no addon type for a native program, so the native part is a VFS
// addon (instantiated by Kodi at startup). default.py opens the browser by
// listing cefbrowser://open/?url=..., which runs a browser session on that
// Python thread until the window closes.
//
// A session starts cefhost (headless CEF) with one end of a SOCK_SEQPACKET
// socketpair as fd 3. cefhost sends each page frame as dmabuf fds; the window's
// renderaddon control imports them as EGLImages in Kodi's GLES context and draws
// them. Remote/keyboard actions are mapped to browser input. Page video goes to
// Kodi's VideoPlayer through the CEF media bridge (inputstream.cefbridge).
//
// Video in the page (needs Kodi with CWindow::SetControlPosition and the
// Player.Open "windowed" option): Kodi plays the bridge's stream windowed in a
// videowindow below the page, moved to the rect of the page's <video>; the page
// has a transparent hole there (video hole frames, KODI_VIDEO_HOLE).

#ifdef _WIN32
#include <winsock2.h>
#endif

#include <kodi/AddonBase.h>
#include <kodi/AudioEngine.h>
#include <kodi/Filesystem.h>
#include <kodi/General.h>
#include <kodi/addon-instance/VFS.h>
#include <kodi/gui/General.h>
#include <kodi/gui/Window.h>
#include <kodi/gui/controls/Rendering.h>
#include <kodi/gui/dialogs/ContextMenu.h>
#include <kodi/gui/dialogs/FileBrowser.h>
#include <kodi/gui/dialogs/Keyboard.h>
#include <kodi/gui/dialogs/OK.h>
#include <kodi/gui/dialogs/Select.h>
#include <kodi/gui/dialogs/YesNo.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "cefhost_protocol.h"

#ifdef _WIN32
#include "win_process.h"
#include "win_renderer.h"
#else
extern char** environ;
#endif

namespace
{

using Clock = std::chrono::steady_clock;

#ifdef _WIN32
using EventSocket = SOCKET;
constexpr EventSocket INVALID_EVENT_SOCKET = INVALID_SOCKET;
constexpr int EVENT_SOCKET_FLAGS = 0, EVENT_SEND_FLAGS = 0, EVENT_SHUTDOWN = SD_BOTH;
void CloseEventSocket(EventSocket fd) { closesocket(fd); }
#else
using EventSocket = int;
constexpr EventSocket INVALID_EVENT_SOCKET = -1;
constexpr int EVENT_SOCKET_FLAGS = SOCK_CLOEXEC, EVENT_SEND_FLAGS = MSG_NOSIGNAL, EVENT_SHUTDOWN = SHUT_RDWR;
void CloseEventSocket(EventSocket fd) { close(fd); }
#endif

constexpr int CONTROL_VIEW = 100;
constexpr int CONTROL_VIDEO = 200;  // videowindow below the page
constexpr int CONTROL_OSD_PROGRESS = 301;  // Kodi player OSD: progress bar fill
constexpr float OSD_PROGRESS_X = 60, OSD_PROGRESS_Y = 1000, OSD_PROGRESS_W = 1800, OSD_PROGRESS_H = 8;
constexpr int WINDOW_FULLSCREEN_VIDEO = 12005;
constexpr uint64_t DRM_FORMAT_MOD_INVALID = 0x00ffffffffffffffULL;
// JSONRPC.NotifyAll sender of remote control commands (htdocs/ page, apps).
const std::string REMOTE_SENDER = "script.cefbrowser.remote";

// The page video Kodi plays (its cefbridge:// file) and its duration in
// seconds (-1: live or not known yet), for inputstream.cefbridge in the same
// process (kodiweb_page_video_duration at the end of this file): Chromium's
// media renderer never learns the duration, the page's media agent reports it.
std::mutex g_pageVideoMutex;
std::string g_pageVideoFile;
double g_pageVideoDuration = -1;

void SetPageVideo(const std::string& file, double duration)
{
  std::lock_guard<std::mutex> lock(g_pageVideoMutex);
  g_pageVideoFile = file;
  g_pageVideoDuration = duration > 0 ? duration : -1;
}

/* ---------------- browser user ---------------- */

#ifndef _WIN32
// cefhost runs as this user (no passwd entry: LibreELEC's /etc is read-only),
// so Chromium sandboxes its renderer and GPU processes. Kodi runs as root.
constexpr uid_t BROWSER_UID = 2001;
constexpr gid_t BROWSER_GID = 2001;

// Supplementary groups of the browser user: sound, the GPU render node and
// video devices, by name from /etc/group.
std::string BrowserGroups()
{
  std::string out;
  for (const char* name : {"audio", "video", "render"})
  {
    if (const group* g = getgrnam(name))
      out += (out.empty() ? "" : ",") + std::to_string(g->gr_gid);
  }
  return out;
}

// Gives a tree to the browser user. Walks with directory fds and never follows
// symlinks, so links planted in the tree cannot redirect it; files with other
// hard links are left alone. Only run while no cefhost runs.
void ChownTree(int dirfd, const char* name, uid_t uid, gid_t gid)
{
  struct stat st;
  if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
    return;
  if (!S_ISDIR(st.st_mode) && st.st_nlink > 1)
    return;
  if (st.st_uid != uid || st.st_gid != gid)
    fchownat(dirfd, name, uid, gid, AT_SYMLINK_NOFOLLOW);
  if (!S_ISDIR(st.st_mode))
    return;
  const int fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return;
  DIR* d = fdopendir(fd);
  if (!d)
  {
    close(fd);
    return;
  }
  while (const dirent* e = readdir(d))
  {
    if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
      ChownTree(fd, e->d_name, uid, gid);
  }
  closedir(d);
}

// Owner of a path (not following a symlink), or -1.
long long OwnerOf(const std::string& path)
{
  struct stat st;
  return lstat(path.c_str(), &st) == 0 ? static_cast<long long>(st.st_uid) : -1;
}

// Removes what an earlier session left in the download staging directory
// (downloads cut off by a crash). Plain names only: unlinkat never follows.
void ClearStaging(const std::string& dir)
{
  const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0)
    return;
  DIR* d = fdopendir(fd);
  if (!d)
  {
    close(fd);
    return;
  }
  while (const dirent* e = readdir(d))
  {
    if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
      unlinkat(fd, e->d_name, 0);
  }
  closedir(d);
}

// LibreELEC's PulseAudio runs system-wide and lets in only root and clients
// with its cookie (new at each start). Gives the browser user a copy in its
// directory; false if there is no system PulseAudio. The directory belongs to
// the browser user: the old name is removed first, and the new file is
// created exclusively, without following links.
const char PULSE_SYSTEM_COOKIE[] = "/var/run/pulse/.config/pulse/cookie";
const char PULSE_SYSTEM_SOCKET[] = "/var/run/pulse/native";

bool CopyPulseCookie(const std::string& dir, const std::string& name)
{
  const int in = open(PULSE_SYSTEM_COOKIE, O_RDONLY | O_CLOEXEC);
  if (in < 0)
    return false;
  char buf[1024];
  const ssize_t n = read(in, buf, sizeof(buf));
  close(in);
  const int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (n <= 0 || dfd < 0)
  {
    if (dfd >= 0)
      close(dfd);
    return false;
  }
  unlinkat(dfd, name.c_str(), 0);
  const int out = openat(dfd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  close(dfd);
  if (out < 0)
    return false;
  const bool ok = write(out, buf, static_cast<size_t>(n)) == n && fchown(out, BROWSER_UID, BROWSER_GID) == 0;
  close(out);
  return ok;
}

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

// A finished download moves from the staging directory (where the browser user
// wrote it) to the user's download folder, owned by root like what is there
// already. `name` comes from cefhost: only a plain file directly in staging,
// written by the browser user, is taken. Its own thread: copying to another
// file system takes a while. Returns nothing; notifies the user.
void DeliverDownload(std::string staging, std::string name, std::string dest)
{
  auto fail = [&](const char* why) {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: download %s not delivered: %s", name.c_str(), why);
    kodi::QueueNotification(QUEUE_ERROR, "Download failed", name, "", 8000);
  };
  if (name.empty() || name.find('/') != std::string::npos || name[0] == '.')
    return fail("bad name");
  const int sdir = open(staging.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  kodi::vfs::CreateDirectory(dest);
  const int ddir = open(dest.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  const int in = sdir >= 0 ? openat(sdir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : -1;
  struct stat st;
  auto done = [&] {
    if (in >= 0)
      close(in);
    if (sdir >= 0)
      close(sdir);
    if (ddir >= 0)
      close(ddir);
  };
  if (in < 0 || ddir < 0 || fstat(in, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != BROWSER_UID ||
      st.st_nlink != 1)
  {
    done();
    return fail("not a plain file of the browser in its staging directory");
  }
  // "name", else "name (1).ext", ... (never over a file that is there).
  const size_t dot = name.rfind('.') == std::string::npos || name.rfind('.') == 0 ? name.size() : name.rfind('.');
  std::string target;
  bool moved = false, copied = false;
  for (int n = 0; n < 1000 && !moved && !copied; n++)
  {
    target = n == 0 ? name : name.substr(0, dot) + " (" + std::to_string(n) + ")" + name.substr(dot);
    if (syscall(SYS_renameat2, sdir, name.c_str(), ddir, target.c_str(), RENAME_NOREPLACE) == 0)
    {
      // The same file we checked? (A swap between the check and the rename
      // would otherwise land in the user's folder.)
      struct stat now;
      if (fstatat(ddir, target.c_str(), &now, AT_SYMLINK_NOFOLLOW) != 0 || now.st_ino != st.st_ino ||
          now.st_dev != st.st_dev)
      {
        unlinkat(ddir, target.c_str(), 0);
        done();
        return fail("file changed while it was moved");
      }
      fchown(in, 0, 0);
      fchmod(in, 0644);
      moved = true;
    }
    else if (errno == EXDEV)
    {
      // Another file system (a USB disk): copy, then remove the staged file.
      const int out = openat(ddir, target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
      if (out < 0)
      {
        if (errno == EEXIST)
          continue;
        done();
        return fail(strerror(errno));
      }
      char buf[1 << 16];
      ssize_t r;
      bool ok = true;
      fcntl(in, F_SETFL, 0);
      while ((r = read(in, buf, sizeof(buf))) > 0 && ok)
      {
        for (ssize_t off = 0; off < r && ok;)
        {
          const ssize_t w = write(out, buf + off, static_cast<size_t>(r - off));
          ok = w > 0;
          off += w > 0 ? w : 0;
        }
      }
      ok = ok && r == 0 && close(out) == 0;
      if (!ok)
      {
        unlinkat(ddir, target.c_str(), 0);
        done();
        return fail("copy failed");
      }
      unlinkat(sdir, name.c_str(), 0);
      copied = true;
    }
    else if (errno != EEXIST)
    {
      done();
      return fail(strerror(errno));
    }
  }
  done();
  if (!moved && !copied)
    return fail("no free name");
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: download delivered: %s/%s", dest.c_str(), target.c_str());
  kodi::QueueNotification(QUEUE_INFO, "Download complete", target + " (in " + dest + ")", "", 8000);
}

#endif

std::string FormatTime(double s)
{
  const int t = s > 0 ? static_cast<int>(s) : 0;
  char buf[32];
  if (t >= 3600)
    snprintf(buf, sizeof(buf), "%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
  else
    snprintf(buf, sizeof(buf), "%d:%02d", t / 60, t % 60);
  return buf;
}

// Integer value of "key": in a JSON text from `from` on, or 0.
int JsonInt(const std::string& json, size_t from, const char* key)
{
  const std::string k = std::string("\"") + key + "\":";
  const size_t p = json.find(k, from);
  return p == std::string::npos ? 0 : atoi(json.c_str() + p + k.size());
}

std::string UrlDecode(const std::string& s)
{
  std::string out;
  for (size_t i = 0; i < s.size(); ++i)
  {
    if (s[i] == '%' && i + 2 < s.size())
    {
      out += static_cast<char>(strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
      i += 2;
    }
    else
      out += s[i] == '+' ? ' ' : s[i];
  }
  return out;
}

std::string UrlEncode(const std::string& s)
{
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s)
  {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
      out += static_cast<char>(c);
    else
    {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

// String value of "key": in a JSON text from `from` on (escapes decoded), or "".
std::string JsonString(const std::string& json, size_t from, const char* key)
{
  const std::string k = std::string("\"") + key + "\":\"";
  size_t i = json.find(k, from);
  if (i == std::string::npos)
    return std::string();
  std::string out;
  auto utf8 = [&out](unsigned cp) {
    if (cp < 0x80)
      out += static_cast<char>(cp);
    else if (cp < 0x800)
    {
      out += static_cast<char>(0xC0 | cp >> 6);
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000)
    {
      out += static_cast<char>(0xE0 | cp >> 12);
      out += static_cast<char>(0x80 | (cp >> 6 & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else
    {
      out += static_cast<char>(0xF0 | cp >> 18);
      out += static_cast<char>(0x80 | (cp >> 12 & 0x3F));
      out += static_cast<char>(0x80 | (cp >> 6 & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  };
  for (i += k.size(); i < json.size() && json[i] != '"'; ++i)
  {
    if (json[i] != '\\' || i + 1 >= json.size())
    {
      out += json[i];
      continue;
    }
    const char c = json[++i];
    switch (c)
    {
      case 'n': out += '\n'; break;
      case 't': out += '\t'; break;
      case 'r': out += '\r'; break;
      case 'b': out += '\b'; break;
      case 'f': out += '\f'; break;
      case 'u':
      {
        if (i + 4 >= json.size())
          return out;
        unsigned cp = static_cast<unsigned>(strtoul(json.substr(i + 1, 4).c_str(), nullptr, 16));
        i += 4;
        if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < json.size() && json[i + 1] == '\\' && json[i + 2] == 'u')
        {
          const unsigned lo = static_cast<unsigned>(strtoul(json.substr(i + 3, 4).c_str(), nullptr, 16));
          if (lo >= 0xDC00 && lo < 0xE000)
          {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            i += 6;
          }
        }
        utf8(cp);
        break;
      }
      default: out += c; break;  // " \\ /
    }
  }
  return out;
}

// Number value of "key": in a JSON text from `from` on, or `def`.
double JsonNumber(const std::string& json, size_t from, const char* key, double def = 0)
{
  const std::string k = std::string("\"") + key + "\":";
  const size_t p = json.find(k, from);
  if (p == std::string::npos)
    return def;
  char* end = nullptr;
  const double v = strtod(json.c_str() + p + k.size(), &end);
  return end == json.c_str() + p + k.size() ? def : v;
}

bool JsonBool(const std::string& json, size_t from, const char* key)
{
  const std::string k = std::string("\"") + key + "\":true";
  return json.find(k, from) != std::string::npos;
}

std::string JsonEscape(const std::string& s)
{
  std::string out = "\"";
  for (unsigned char c : s)
  {
    if (c == '"' || c == '\\')
    {
      out += '\\';
      out += static_cast<char>(c);
    }
    else if (c < 0x20)
    {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    }
    else
      out += static_cast<char>(c);
  }
  return out + "\"";
}

// Search engine for address bar input that is no address: "search_engine"
// setting (SEARCH_* order), or its "search_url" (%s: the words) for Custom.
// Set by LoadSearchEngine() when a browser session starts.
static const char* const kSearchEngines[] = {
    "https://www.google.com/search?q=%s",      "https://duckduckgo.com/?q=%s",
    "https://www.bing.com/search?q=%s",        "https://search.brave.com/search?q=%s",
    "https://www.ecosia.org/search?q=%s",      "https://www.startpage.com/do/search?q=%s",
};
static const int SEARCH_CUSTOM = 6;
static std::mutex g_searchMutex;
static std::string g_searchUrl = kSearchEngines[0];

static void LoadSearchEngine()
{
  const int engine = kodi::addon::GetSettingInt("search_engine", 0);
  std::string url = kSearchEngines[0];
  if (engine >= 0 && engine < static_cast<int>(std::size(kSearchEngines)))
    url = kSearchEngines[engine];
  else if (engine == SEARCH_CUSTOM)
  {
    std::string custom = kodi::addon::GetSettingString("search_url");
    while (!custom.empty() && isspace(static_cast<unsigned char>(custom.back())))
      custom.pop_back();
    while (!custom.empty() && isspace(static_cast<unsigned char>(custom.front())))
      custom.erase(0, 1);
    if (custom.rfind("https://", 0) == 0 || custom.rfind("http://", 0) == 0)
      url = custom.find("%s") == std::string::npos ? custom + "%s" : custom;
    else
      kodi::Log(ADDON_LOG_WARNING, "cefbrowser: custom search address '%s' is no http(s) address: using Google",
                custom.c_str());
  }
  std::lock_guard<std::mutex> lock(g_searchMutex);
  g_searchUrl = url;
}

static std::string SearchUrl(const std::string& words)
{
  std::string url;
  {
    std::lock_guard<std::mutex> lock(g_searchMutex);
    url = g_searchUrl;
  }
  const size_t at = url.find("%s");
  return url.substr(0, at) + UrlEncode(words) + url.substr(at + 2);
}

// Languages pages are asked for (Accept-Language, navigator.languages), as
// cefhost takes them: "page_languages" setting ("uk, en-US" -> "uk,en-US"),
// or when it is empty Kodi's language with its region, the language, and
// English ("de-DE,de,en"; "en-GB,en").
static std::string PageLanguages()
{
  std::string out;
  const auto add = [&out](const std::string& tag) {
    if (!tag.empty() && ("," + out + ",").find("," + tag + ",") == std::string::npos)
      out += (out.empty() ? "" : ",") + tag;
  };
  std::string custom = kodi::addon::GetSettingString("page_languages");
  std::string tag;
  for (char c : custom + ",")
  {
    if (c == ',' || c == ';' || isspace(static_cast<unsigned char>(c)))
    {
      add(tag);
      tag.clear();
    }
    else if (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
      tag += c == '_' ? '-' : c;
  }
  if (!out.empty())
    return out;
  // Kodi: "en-gb" (or "en" without a region setting).
  std::string kodi = kodi::GetLanguage(LANG_FMT_ISO_639_1, true);
  std::string lang = kodi.substr(0, kodi.find('-')), region;
  for (char& c : lang)
    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  if (kodi.find('-') != std::string::npos)
    for (char c : kodi.substr(kodi.find('-') + 1))
      region += static_cast<char>(toupper(static_cast<unsigned char>(c)));
  if (!lang.empty() && !region.empty())
    add(lang + "-" + region);
  add(lang);
  add("en");
  return out;
}

// Address bar input: URL as typed, host name, or a search (*search: true).
std::string NormalizeAddress(const std::string& in, bool* search = nullptr)
{
  if (search)
    *search = false;
  std::string s = in;
  while (!s.empty() && isspace(static_cast<unsigned char>(s.back())))
    s.pop_back();
  while (!s.empty() && isspace(static_cast<unsigned char>(s.front())))
    s.erase(0, 1);
  if (s.find("://") != std::string::npos || s.rfind("about:", 0) == 0 || s.rfind("chrome:", 0) == 0)
    return s;
  if (s.find(' ') == std::string::npos && s.find('.') != std::string::npos)
    return "https://" + s;
  if (search)
    *search = true;
  return SearchUrl(s);
}

/* ---------------- Favorites ---------------- */
// The user's favorite sites, in favorites.txt in the addon data directory: one
// "<url>\t<name>" line each, in display order. The favorites screen is a page
// we generate (tiles the remote's arrows move between: Chromium's spatial
// navigation), loaded as a data: URL that FavoritesPageUrl() marks.

struct Favorite
{
  std::string url, name;
};

// "start_screen" setting.
enum
{
  START_HOME = 0,
  START_FAVORITES = 1,
  START_LAST_PAGE = 2,
};

// Address that opens the favorites screen (the address bar, the remote, the
// addon's argument).
static const char kFavoritesAddress[] = "about:favorites";

static const char kFavoritesUrlPrefix[] = "data:text/html;charset=utf-8;x-kodiweb=favorites;base64,";

static bool IsFavoritesPage(const std::string& url)
{
  return url.rfind(kFavoritesUrlPrefix, 0) == 0;
}

// What to show (address bar, menu, remote) for a page's URL.
static std::string DisplayUrl(const std::string& url)
{
  return IsFavoritesPage(url) ? std::string() : url;
}

// Pages worth keeping as favorites: web addresses, not our own or internal ones.
static bool CanBeFavorite(const std::string& url)
{
  return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

static std::string FavoritesPath()
{
  return kodi::addon::GetUserPath("favorites.txt");
}

static FILE* OpenUserFile(const std::string& path, const char* mode)
{
#ifdef _WIN32
  return _wfopen(std::filesystem::u8path(path).c_str(), *mode == 'r' ? L"r" : L"w");
#else
  return fopen(path.c_str(), mode);
#endif
}

static bool ReplaceUserFile(const std::string& from, const std::string& to)
{
#ifdef _WIN32
  return MoveFileExW(std::filesystem::u8path(from).c_str(), std::filesystem::u8path(to).c_str(),
                     MOVEFILE_REPLACE_EXISTING);
#else
  return rename(from.c_str(), to.c_str()) == 0;
#endif
}

static std::vector<Favorite> LoadFavorites()
{
  std::vector<Favorite> favs;
  FILE* f = OpenUserFile(FavoritesPath(), "r");
  if (!f)
    return favs;
  char line[4096];
  while (fgets(line, sizeof(line), f))
  {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
      s.pop_back();
    const size_t tab = s.find('\t');
    Favorite fav{s.substr(0, tab), tab == std::string::npos ? std::string() : s.substr(tab + 1)};
    if (!fav.url.empty())
      favs.push_back(std::move(fav));
  }
  fclose(f);
  return favs;
}

static bool SaveFavorites(const std::vector<Favorite>& favs)
{
  const std::string path = FavoritesPath(), tmp = path + ".tmp";
  FILE* f = OpenUserFile(tmp, "w");
  if (!f)
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot write %s: %s", tmp.c_str(), strerror(errno));
    return false;
  }
  for (const auto& fav : favs)
  {
    std::string name = fav.name;
    for (char& c : name)
      if (c == '\t' || c == '\n' || c == '\r')
        c = ' ';
    fprintf(f, "%s\t%s\n", fav.url.c_str(), name.c_str());
  }
  const bool ok = fclose(f) == 0 && ReplaceUserFile(tmp, path);
  if (!ok)
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot save %s: %s", path.c_str(), strerror(errno));
  return ok;
}

// The last web page shown (start screen "Last visited page"): last_page.txt in
// the addon data directory, written on every navigation.
static std::string LastPagePath()
{
  return kodi::addon::GetUserPath("last_page.txt");
}

static void SaveLastPage(const std::string& url)
{
  if (!CanBeFavorite(url))  // web pages only: not the favorites screen, about: or data:
    return;
  const std::string path = LastPagePath(), tmp = path + ".tmp";
  FILE* f = OpenUserFile(tmp, "w");
  if (!f)
    return;
  fprintf(f, "%s\n", url.c_str());
  if (fclose(f) == 0)
    ReplaceUserFile(tmp, path);
}

static std::string LoadLastPage()
{
  FILE* f = OpenUserFile(LastPagePath(), "r");
  if (!f)
    return std::string();
  char line[8192] = "";
  const bool ok = fgets(line, sizeof(line), f) != nullptr;
  fclose(f);
  std::string url = ok ? line : "";
  while (!url.empty() && (url.back() == '\n' || url.back() == '\r'))
    url.pop_back();
  return CanBeFavorite(url) ? url : std::string();
}

static int FindFavorite(const std::vector<Favorite>& favs, const std::string& url)
{
  for (size_t i = 0; i < favs.size(); i++)
    if (favs[i].url == url)
      return static_cast<int>(i);
  return -1;
}

// Host of a URL ("https://www.example.com/x" -> "www.example.com"), for
// favorites and dialog headings ("" for data:, file: and the like).
static std::string UrlHost(const std::string& url)
{
  const size_t p = url.find("://");
  if (p == std::string::npos)
    return std::string();
  const size_t b = p + 3, e = url.find_first_of("/?#", b);
  std::string host = url.substr(b, e == std::string::npos ? std::string::npos : e - b);
  const size_t at = host.rfind('@');
  return at == std::string::npos ? host : host.substr(at + 1);
}

// Percent-encoding of everything but unreserved characters (script arguments:
// Kodi splits them at commas).
static std::string PercentEncode(const std::string& s)
{
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s)
  {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
      out += static_cast<char>(c);
    else
    {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

static std::string HtmlEscape(const std::string& s)
{
  std::string out;
  for (char c : s)
    switch (c)
    {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c;
    }
  return out;
}

static std::string Base64(const std::string& in)
{
  static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3)
  {
    const uint32_t n = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) | uint8_t(in[i + 2]);
    out += t[n >> 18];
    out += t[(n >> 12) & 63];
    out += t[(n >> 6) & 63];
    out += t[n & 63];
  }
  if (i < in.size())
  {
    const uint32_t n = (uint8_t(in[i]) << 16) | (i + 1 < in.size() ? uint8_t(in[i + 1]) << 8 : 0);
    out += t[n >> 18];
    out += t[(n >> 12) & 63];
    out += i + 1 < in.size() ? t[(n >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

// The favorites screen: the home page first (the page menu has no home page
// item), then a tile per favorite (the site's own icon over a coloured
// initial), focused in order by the remote's arrows. The tile of `current`
// (the page the user comes from: same address, else same site) starts
// focused, else the first one.
static std::string FavoritesPageUrl(const std::string& homepage, const std::string& current = std::string())
{
  const std::vector<Favorite> favs = LoadFavorites();
  std::string html =
      "<!doctype html><html><head><meta charset=\"utf-8\"><title>Favorites</title>"
      "<meta name=\"color-scheme\" content=\"dark\"><style>"
      // Named fonts: the generic families may map to a monospace font.
      "body{margin:0;background:#101418;color:#e8eaed;"
      "font:16px 'Liberation Sans',Roboto,'Noto Sans','DejaVu Sans',Arial,sans-serif}"
      "h1{font-weight:500;font-size:26px;margin:28px 40px 18px}"
      ".grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:18px;padding:0 40px 40px}"
      "a{display:flex;flex-direction:column;align-items:center;gap:8px;padding:18px 10px 14px;border-radius:14px;"
      "background:#1c232b;color:inherit;text-decoration:none;outline:none;border:3px solid transparent;"
      "transition:transform .1s}"
      "a:focus,a:hover{border-color:#3d9be9;background:#243241;transform:scale(1.05)}"
      ".ic{position:relative;width:64px;height:64px;border-radius:16px;display:grid;place-items:center;"
      "font-size:30px;font-weight:600;color:#fff;overflow:hidden}"
      ".ic img{position:absolute;inset:0;width:100%;height:100%;object-fit:contain;padding:8px;box-sizing:border-box;"
      "background:#fff;visibility:hidden}"
      ".t,.h{max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
      ".h{font-size:12px;color:#9aa0a6}"
      ".empty{margin:0 40px 24px;color:#9aa0a6;font-size:18px;line-height:1.5}"
      "</style></head><body><h1>Favorites</h1>";
  if (favs.empty())
    html += "<p class=\"empty\">No favorites yet. Open a site, press Menu and choose \"Add to favorites\".</p>";
  std::vector<Favorite> tiles;
  if (!homepage.empty() && FindFavorite(favs, homepage) < 0)  // else its favorite tile is there
    tiles.push_back({homepage, "Home page"});
  tiles.insert(tiles.end(), favs.begin(), favs.end());
  size_t focus = 0;
  if (CanBeFavorite(current))
  {
    const std::string currentHost = UrlHost(current);
    size_t sameSite = tiles.size();
    for (size_t i = 0; i < tiles.size(); i++)
    {
      if (tiles[i].url == current)
      {
        sameSite = i;
        break;
      }
      if (sameSite == tiles.size() && UrlHost(tiles[i].url) == currentHost)
        sameSite = i;
    }
    if (sameSite < tiles.size())
      focus = sameSite;
  }
  html += "<div class=\"grid\">";
  for (size_t i = 0; i < tiles.size(); i++)
  {
    const Favorite& fav = tiles[i];
    const std::string host = UrlHost(fav.url);
    const std::string name = fav.name.empty() ? host : fav.name;
    unsigned hash = 0;
    for (char c : host)
      hash = hash * 31 + static_cast<unsigned char>(c);
    std::string initial = "?";
    for (char c : name)
      if (isalnum(static_cast<unsigned char>(c)))
      {
        initial = std::string(1, static_cast<char>(toupper(static_cast<unsigned char>(c))));
        break;
      }
    const std::string origin = (fav.url.rfind("http://", 0) == 0 ? "http://" : "https://") + host;
    // The site's own icon: apple-touch-icon.png (large), else favicon.ico,
    // else just the initial.
    html += "<a href=\"" + HtmlEscape(fav.url) + "\"" + (i == focus ? " id=\"focus\"" : "") +
            "><div class=\"ic\" style=\"background:hsl(" +
            std::to_string(hash % 360) + ",45%,38%)\">" + HtmlEscape(initial) + "<img src=\"" +
            HtmlEscape(origin) + "/apple-touch-icon.png\" data-next=\"" + HtmlEscape(origin) +
            "/favicon.ico\" alt=\"\" onload=\"this.style.visibility='visible'\" "
            "onerror=\"if(this.dataset.next){this.src=this.dataset.next;this.dataset.next=''}else this.remove()\">"
            "</div><div class=\"t\">" +
            HtmlEscape(name) + "</div><div class=\"h\">" + HtmlEscape(host) + "</div></a>";
  }
  html += "</div><script>var a=document.getElementById('focus');"
          "if(a){a.focus();a.scrollIntoView({block:'nearest'});}</script></body></html>";
  return kFavoritesUrlPrefix + Base64(html);
}

/* ---------------- GL (functions resolved from Kodi's EGL/GLES) ---------------- */

#ifndef _WIN32
using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLsizei = int;
using GLboolean = unsigned char;
using EGLDisplay = void*;
using EGLImage = void*;
using EGLint = int32_t;

constexpr GLenum GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE0 = 0x84C0, GL_TEXTURE_MIN_FILTER = 0x2801,
                 GL_TEXTURE_MAG_FILTER = 0x2800, GL_LINEAR = 0x2601, GL_TEXTURE_WRAP_S = 0x2802,
                 GL_TEXTURE_WRAP_T = 0x2803, GL_CLAMP_TO_EDGE = 0x812F, GL_BLEND = 0x0BE2,
                 GL_FLOAT = 0x1406, GL_TRIANGLE_STRIP = 0x0005, GL_VERTEX_SHADER = 0x8B31,
                 GL_FRAGMENT_SHADER = 0x8B30, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82,
                 GL_CURRENT_PROGRAM = 0x8B8D, GL_ARRAY_BUFFER = 0x8892,
                 GL_ARRAY_BUFFER_BINDING = 0x8894, GL_TEXTURE_BINDING_2D = 0x8069,
                 GL_ACTIVE_TEXTURE = 0x84E0, GL_SRC_ALPHA = 0x0302,
                 GL_ONE_MINUS_SRC_ALPHA = 0x0303, GL_BLEND_SRC_RGB = 0x80C9,
                 GL_BLEND_DST_RGB = 0x80C8, GL_BLEND_SRC_ALPHA = 0x80CB,
                 GL_BLEND_DST_ALPHA = 0x80CA, GL_VERTEX_ARRAY_BINDING = 0x85B5,
                 GL_RGBA = 0x1908, GL_UNSIGNED_BYTE = 0x1401, GL_UNPACK_ALIGNMENT = 0x0CF5;

struct GL
{
  bool ok = false;
  EGLDisplay (*eglGetCurrentDisplay)() = nullptr;
  EGLImage (*eglCreateImageKHR)(EGLDisplay, void*, GLenum, void*, const EGLint*) = nullptr;
  unsigned (*eglDestroyImageKHR)(EGLDisplay, EGLImage) = nullptr;
  EGLint (*eglGetError)() = nullptr;
  void (*EGLImageTargetTexture2DOES)(GLenum, void*) = nullptr;
  void (*GenTextures)(GLsizei, GLuint*) = nullptr;
  void (*DeleteTextures)(GLsizei, const GLuint*) = nullptr;
  GLenum (*GetError)() = nullptr;
  void (*BindTexture)(GLenum, GLuint) = nullptr;
  void (*ActiveTexture)(GLenum) = nullptr;
  void (*TexParameteri)(GLenum, GLenum, GLint) = nullptr;
  void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
  void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*) = nullptr;
  void (*PixelStorei)(GLenum, GLint) = nullptr;
  GLuint (*CreateShader)(GLenum) = nullptr;
  void (*ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*) = nullptr;
  void (*CompileShader)(GLuint) = nullptr;
  void (*GetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
  void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, char*) = nullptr;
  void (*DeleteShader)(GLuint) = nullptr;
  GLuint (*CreateProgram)() = nullptr;
  void (*AttachShader)(GLuint, GLuint) = nullptr;
  void (*BindAttribLocation)(GLuint, GLuint, const char*) = nullptr;
  void (*LinkProgram)(GLuint) = nullptr;
  void (*GetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
  void (*DeleteProgram)(GLuint) = nullptr;
  void (*UseProgram)(GLuint) = nullptr;
  GLint (*GetUniformLocation)(GLuint, const char*) = nullptr;
  void (*Uniform1i)(GLint, GLint) = nullptr;
  void (*Uniform4f)(GLint, float, float, float, float) = nullptr;
  void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
  void (*EnableVertexAttribArray)(GLuint) = nullptr;
  void (*DisableVertexAttribArray)(GLuint) = nullptr;
  void (*BindBuffer)(GLenum, GLuint) = nullptr;
  void (*BindVertexArray)(GLuint) = nullptr;
  void (*DrawArrays)(GLenum, GLint, GLsizei) = nullptr;
  void (*Enable)(GLenum) = nullptr;
  void (*Disable)(GLenum) = nullptr;
  GLboolean (*IsEnabled)(GLenum) = nullptr;
  void (*BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
  void (*GetIntegerv)(GLenum, GLint*) = nullptr;

  bool Load()
  {
    if (ok)
      return true;
    using GPA = void* (*)(const char*);
    auto gpa = reinterpret_cast<GPA>(dlsym(RTLD_DEFAULT, "eglGetProcAddress"));
    if (!gpa)
    {
      kodi::Log(ADDON_LOG_ERROR, "cefbrowser: eglGetProcAddress not found");
      return false;
    }
    bool all = true;
    auto get = [&](auto& fn, const char* name, bool required = true) {
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(gpa(name));
      if (!fn)
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(RTLD_DEFAULT, name));
      if (!fn && required)
      {
        kodi::Log(ADDON_LOG_ERROR, "cefbrowser: missing %s", name);
        all = false;
      }
    };
    get(eglGetCurrentDisplay, "eglGetCurrentDisplay");
    get(eglCreateImageKHR, "eglCreateImageKHR", false);
    get(eglDestroyImageKHR, "eglDestroyImageKHR", false);
    get(eglGetError, "eglGetError");
    get(EGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES", false);
    get(GenTextures, "glGenTextures");
    get(DeleteTextures, "glDeleteTextures");
    get(GetError, "glGetError");
    get(BindTexture, "glBindTexture");
    get(ActiveTexture, "glActiveTexture");
    get(TexParameteri, "glTexParameteri");
    get(TexImage2D, "glTexImage2D");
    get(TexSubImage2D, "glTexSubImage2D");
    get(PixelStorei, "glPixelStorei");
    get(CreateShader, "glCreateShader");
    get(ShaderSource, "glShaderSource");
    get(CompileShader, "glCompileShader");
    get(GetShaderiv, "glGetShaderiv");
    get(GetShaderInfoLog, "glGetShaderInfoLog");
    get(DeleteShader, "glDeleteShader");
    get(CreateProgram, "glCreateProgram");
    get(AttachShader, "glAttachShader");
    get(BindAttribLocation, "glBindAttribLocation");
    get(LinkProgram, "glLinkProgram");
    get(GetProgramiv, "glGetProgramiv");
    get(DeleteProgram, "glDeleteProgram");
    get(UseProgram, "glUseProgram");
    get(GetUniformLocation, "glGetUniformLocation");
    get(Uniform1i, "glUniform1i");
    get(Uniform4f, "glUniform4f");
    get(VertexAttribPointer, "glVertexAttribPointer");
    get(EnableVertexAttribArray, "glEnableVertexAttribArray");
    get(DisableVertexAttribArray, "glDisableVertexAttribArray");
    get(BindBuffer, "glBindBuffer");
    get(BindVertexArray, "glBindVertexArray", false);
    get(DrawArrays, "glDrawArrays");
    get(Enable, "glEnable");
    get(Disable, "glDisable");
    get(IsEnabled, "glIsEnabled");
    get(BlendFuncSeparate, "glBlendFuncSeparate");
    get(GetIntegerv, "glGetIntegerv");
    ok = all;
    return ok;
  }
} gl;

#endif

/* ---------------- frames from cefhost ---------------- */

struct Frame
{
  ch_frame info{};
#ifdef _WIN32
  WinHandle section;
  void Close() { section.reset(); }
#else
  int fds[4] = {-1, -1, -1, -1};

  void Close()
  {
    for (int& fd : fds)
    {
      if (fd >= 0)
        close(fd);
      fd = -1;
    }
  }
#endif
};

// The latest view and widget frames for one browser. The reader replaces
// queued buffers; Kodi takes both layers and the widget geometry together.
class BrowserFrames
{
public:
  ~BrowserFrames()
  {
    m_page.Close();
    m_widget.Close();
  }

  void Receive(uint32_t type, const char* data, uint32_t len,
#ifdef _WIN32
               WinHandle section)
#else
               int (&fds)[4], int nfds)
#endif
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (type == CH_POPUP)
    {
      if (len < sizeof(m_rect))
        return;
      memcpy(&m_rect, data, sizeof(m_rect));
      if (m_rect.w <= 0)
      {
        m_widget.Close();
        m_widgetReset = true;
      }
    }
    else
    {
      ch_frame info;
      if (len < sizeof(info))
        return;
      memcpy(&info, data, sizeof(info));
#ifdef _WIN32
      if (!section || (info.fourcc != CH_FRAME_BGRA && info.fourcc != CH_FRAME_D3D11) || info.nplanes != 1 ||
          info.width <= 0 || info.height <= 0)
        return;
      Frame& frame = type == CH_FRAME ? m_page : m_widget;
      frame.info = info;
      frame.section = std::move(section);
#else
      if (nfds < 1 || info.nplanes != static_cast<uint32_t>(nfds) || info.width <= 0 || info.height <= 0)
        return;
      Frame& frame = type == CH_FRAME ? m_page : m_widget;
      frame.Close();
      frame.info = info;
      for (int i = 0; i < nfds; ++i)
      {
        frame.fds[i] = fds[i];
        fds[i] = -1;
      }
#endif
    }
    m_changed = true;
  }

  ch_rect Take(Frame& page, Frame& widget, bool& reset)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    page = std::move(m_page);
    widget = std::move(m_widget);
    m_page = Frame();
    m_widget = Frame();
    reset = m_widgetReset;
    m_widgetReset = false;
    m_changed = false;
    return m_rect;
  }

  bool Changed() const { return m_changed; }

  bool WidgetOpen()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_rect.w > 0;
  }

private:
  std::mutex m_mutex;
  Frame m_page, m_widget;
  ch_rect m_rect{};
  bool m_widgetReset = false;
  std::atomic<bool> m_changed{false};
};

struct BrowserPopup
{
  explicit BrowserPopup(int id) : id(id) {}

  const int id;
  BrowserFrames frames;
  std::atomic<Clock::rep> editQuietUntil{0};
  std::mutex mutex;  // origin and remote pointer, shared by the reader and GUI
  std::string origin;
  ch_rect viewport{};
  ch_point pointer{};
  bool showPointer = false;
  std::atomic<bool> pointerChanged{false};
  std::condition_variable shown;
  bool initialized = false;
  bool closed = false;
  std::atomic<int> nativeDialogs{0};

  void End()
  {
    std::lock_guard<std::mutex> lock(mutex);
    closed = true;
    shown.notify_all();
  }

  bool Closed()
  {
    std::lock_guard<std::mutex> lock(mutex);
    return closed;
  }
};

class PopupNativeDialog
{
public:
  explicit PopupNativeDialog(std::shared_ptr<BrowserPopup> popup) : m_popup(std::move(popup))
  {
    if (m_popup)
    {
      std::lock_guard<std::mutex> lock(m_popup->mutex);
      m_open = !m_popup->closed;
      if (m_open)
        ++m_popup->nativeDialogs;
    }
  }
  ~PopupNativeDialog()
  {
    if (m_popup && m_open)
      --m_popup->nativeDialogs;
  }
  explicit operator bool() const { return m_open; }

private:
  std::shared_ptr<BrowserPopup> m_popup;
  bool m_open = true;
};

// One imported dmabuf. Chromium cycles through a small pool of buffers, so
// imports are cached by the dmabuf inode (stable while our EGLImage holds it).
#ifndef _WIN32
struct ImportedBuffer
{
  ino_t ino = 0;
  ch_frame info{};
  EGLImage image = nullptr;
  GLuint tex = 0;
};
#endif

class CBrowserSession;

/* ---------------- page audio ---------------- */
// The page's own sound (everything Chromium plays itself; media the bridge
// sends to Kodi's player is not part of it). cefhost captures it with CEF's
// audio handler and sends planar float PCM; it plays through a Kodi audio
// stream, so Kodi's output device and volume apply. Chromium's own output,
// PulseAudio, has no real sink on LibreELEC. Reader thread only.
class CPageAudio
{
public:
  ~CPageAudio() { Stop(); }

  void Start(const ch_audio_format& f)
  {
    Stop();
    if (f.sample_rate <= 0 || f.channels < 1 || f.channels > 8)
      return;
    // Chromium's channel order for its layouts up to 5.1 (+ back pair for 7.1).
    static const AudioEngineChannel order[8] = {AUDIOENGINE_CH_FL,  AUDIOENGINE_CH_FR,
                                                AUDIOENGINE_CH_FC,  AUDIOENGINE_CH_LFE,
                                                AUDIOENGINE_CH_BL,  AUDIOENGINE_CH_BR,
                                                AUDIOENGINE_CH_SL,  AUDIOENGINE_CH_SR};
    std::vector<AudioEngineChannel> layout;
    if (f.channels == 1)
      layout = {AUDIOENGINE_CH_FC};
    else
      layout.assign(order, order + f.channels);
    kodi::audioengine::AudioEngineFormat format;
    format.SetDataFormat(AUDIOENGINE_FMT_FLOATP);
    format.SetSampleRate(static_cast<unsigned int>(f.sample_rate));
    format.SetChannelLayout(layout);
    m_stream = std::make_unique<kodi::audioengine::CAEStream>(format, AUDIO_STREAM_AUTOSTART);
    m_channels = f.channels;
    m_dropped = 0;
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: page audio %d Hz, %d channels", f.sample_rate,
              f.channels);
  }

  void Packet(const char* d, uint32_t len)
  {
    ch_audio_packet p;
    if (!m_stream || len < sizeof(p))
      return;
    memcpy(&p, d, sizeof(p));
    const size_t plane = static_cast<size_t>(p.frames) * sizeof(float);
    if (p.frames <= 0 || p.channels != m_channels || len < sizeof(p) + plane * p.channels)
      return;
    uint8_t* planes[8];
    for (int c = 0; c < p.channels; c++)
      planes[c] = reinterpret_cast<uint8_t*>(const_cast<char*>(d + sizeof(p) + plane * c));
    // The stream takes what fits; wait a little for room (Kodi drains it in
    // real time, as cefhost produces), then drop the rest.
    unsigned int done = 0;
    for (int tries = 0; done < static_cast<unsigned int>(p.frames) && tries < 10; )
    {
      const unsigned int n = m_stream->AddData(planes, done, p.frames - done);
      done += n;
      if (n == 0)
      {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        tries++;
      }
    }
    if (done < static_cast<unsigned int>(p.frames) && m_dropped++ % 100 == 0)
      kodi::Log(ADDON_LOG_DEBUG, "cefbrowser: page audio: dropped frames (%u)", m_dropped);
  }

  void Stop()
  {
    if (!m_stream)
      return;
    m_stream->Drain(false);
    m_stream.reset();
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: page audio stopped");
  }

private:
  std::unique_ptr<kodi::audioengine::CAEStream> m_stream;
  int m_channels = 0;
  unsigned int m_dropped = 0;
};

/* ---------------- renderaddon control ---------------- */

class CBrowserView : public kodi::gui::controls::CRendering
{
public:
  CBrowserView(kodi::gui::CWindow* window, CBrowserSession& session, BrowserFrames& frames,
               BrowserPopup* popup = nullptr)
    : CRendering(window, CONTROL_VIEW), m_session(session), m_frames(frames), m_browserPopup(popup)
  {
  }

  bool Create(int x, int y, int w, int h, kodi::HardwareContext device) override;
  void Render() override;
  void Stop() override;
  bool Dirty() override;

  void MarkDirty() { m_dirty = true; }
  bool Stopped() const { return m_stopped; }

  // Kodi calls Create() from inside the CRendering constructor, where the
  // override is not dispatched yet: register again once fully constructed.
  void Attach()
  {
    SetIndependentCallbacks(
        this,
        [](kodi::gui::ClientHandle h, int x, int y, int w, int hh, kodi::HardwareContext d) {
          return static_cast<CBrowserView*>(h)->Create(x, y, w, hh, d);
        },
        [](kodi::gui::ClientHandle h) { static_cast<CBrowserView*>(h)->Render(); },
        [](kodi::gui::ClientHandle h) { static_cast<CBrowserView*>(h)->Stop(); },
        [](kodi::gui::ClientHandle h) { return static_cast<CBrowserView*>(h)->Dirty(); });
  }

private:
#ifndef _WIN32
  bool InitGL();
  ImportedBuffer* PrepareFrame(Frame& frame, ImportedBuffer& softwareTexture);
  ImportedBuffer* Import(Frame& frame);
  ImportedBuffer* UploadBGRA(const Frame& frame, ImportedBuffer& texture);
  void CreateTexture(GLuint& texture);
  void FreeGL();
#endif

  CBrowserSession& m_session;
  BrowserFrames& m_frames;
  BrowserPopup* const m_browserPopup;
  std::string m_origin;
  int m_width = 0, m_height = 0;
  std::atomic<bool> m_dirty{true};
#ifdef _WIN32
  BrowserD3D m_d3d;
  BrowserD3D::Texture m_page, m_widget;
#else
  GLuint m_program = 0;
  GLint m_uMode = -1, m_uColor = -1, m_uTex = -1, m_uBGRA = -1;
  std::list<ImportedBuffer> m_cache;
  ImportedBuffer m_softwarePage, m_softwareWidget;
  ImportedBuffer* m_current = nullptr;
  ImportedBuffer* m_popup = nullptr;
  void DrawLayer(const ImportedBuffer& b, const float pos[8]);
  long m_imports = 0, m_failures = 0;
#endif
  bool m_stopped = false;
};

/* ---------------- window ---------------- */

class CBrowserWindow : public kodi::gui::CWindow
{
public:
  explicit CBrowserWindow(CBrowserSession& session)
    : CWindow("cefbrowser.xml", "Default", false, false), m_session(session)
  {
  }

  bool OnInit() override;
  bool OnAction(ADDON_ACTION actionId) override;
  bool OnMouseEvent(int event, int button, int x, int y) override;

private:
  CBrowserSession& m_session;
};

class CPopupWindow : public kodi::gui::CWindow
{
public:
  CPopupWindow(CBrowserSession& session, std::shared_ptr<BrowserPopup> popup)
    : CWindow("cefbrowser-popup.xml", "Default", true), m_session(session), m_popup(std::move(popup))
  {
  }

  bool OnInit() override;
  bool OnAction(ADDON_ACTION action) override;
  bool OnClick(int controlId) override;
  bool OnMouseEvent(int event, int button, int x, int y) override;
  void Run();
  void Dismiss();
  int BrowserId() const { return m_popup->id; }
  bool Finished() const { return m_finished; }
  const std::shared_ptr<BrowserPopup>& Popup() const { return m_popup; }
  std::unique_ptr<CBrowserView> TakeView() { return std::move(m_view); }

private:
  CBrowserSession& m_session;
  const std::shared_ptr<BrowserPopup> m_popup;
  std::unique_ptr<CBrowserView> m_view;
  std::mutex m_mutex;
  std::condition_variable m_modal;
  bool m_initialized = false;
  std::atomic<bool> m_finished{false};
  int m_buttons = 0;
  ch_point m_down{};
  bool m_mouseInside = false;
};

/* ---------------- session ---------------- */

// Detached threads (modal dialogs, delayed sends) can outlive the session: when
// cefhost dies while a dialog is open, Run() ends and the session is deleted
// before the user answers. They reach the session only through this link,
// which Run() clears before tearing the session down.
struct CSessionLink
{
  explicit CSessionLink(CBrowserSession* s) : session(s) {}
  std::mutex mutex;
  CBrowserSession* session;  // nullptr: the session has ended
};

enum class FrameTransfer
{
  Auto = 0,
  Hardware = 1,
  Software = 2,
};

FrameTransfer BrowserFrameTransfer()
{
  const bool legacySoftware = kodi::addon::GetSettingBoolean("software_frames", false);
#ifdef _WIN32
  return legacySoftware ? FrameTransfer::Software : FrameTransfer::Hardware;
#else
  int mode = kodi::addon::GetSettingInt("frame_transfer");
  if (legacySoftware)
  {
    if (mode == static_cast<int>(FrameTransfer::Auto))
    {
      mode = static_cast<int>(FrameTransfer::Software);
      kodi::addon::SetSettingInt("frame_transfer", mode);
    }
    kodi::addon::SetSettingBoolean("software_frames", false);
  }
  if (mode == static_cast<int>(FrameTransfer::Hardware))
    return FrameTransfer::Hardware;
  if (mode == static_cast<int>(FrameTransfer::Software))
    return FrameTransfer::Software;
  return FrameTransfer::Auto;
#endif
}

class CBrowserSession
{
 public:
  explicit CBrowserSession(FrameTransfer transfer)
    : m_frameTransfer(transfer), m_link(std::make_shared<CSessionLink>(this))
  {
  }
  ~CBrowserSession()
  {
    std::lock_guard<std::mutex> lock(m_link->mutex);
    m_link->session = nullptr;
  }

  // Returns the resolved URL to reopen if Auto needs to retry in software.
  std::string Run(const std::string& url, bool resolved = false);
  void QueueNavigation(const std::string& address);
  std::string TakeQueuedNavigation();

  // GUI / render thread side
  void SetViewSize(int x, int y, int w, int h);
  bool OnAction(ADDON_ACTION action);
  bool OnMouse(int event, int button, int x, int y);
  void OnWindowInit();
  bool VideoInPage() const { return m_videoInPage; }
  bool HasVideo()
  {
    std::lock_guard<std::mutex> lock(m_mediaMutex);
    return m_media.has_video != 0;
  }
  // Our pointer (remote "mouse" mode), hidden while a real mouse is used:
  // Kodi draws its own pointer then.
  // The remote page's touchpad shows it too, until a key is pressed.
  bool PointerMode() const { return (m_pointerMode || m_padPointer) && !m_realMouse; }
  int PointerX() const { return m_px; }
  int PointerY() const { return m_py; }

private:
  friend class CPopupWindow;
  friend class CBrowserView;
  bool Spawn(const std::string& url);
  void ReaderLoop();
  void Navigate(const std::string& address);
  void Send(uint32_t type, const void* data = nullptr, uint32_t len = 0, int window = 0);
  void SendString(uint32_t type, const std::string& s, int window = 0)
  {
    Send(type, s.data(), static_cast<uint32_t>(s.size()), window);
  }
  void Key(int vk, int native, int mods = 0, int window = 0);
  std::shared_ptr<BrowserPopup> Popup();
  void UpdatePopup(bool visible);
  void DismissPopup();
  void MovePointer(int dx, int dy);
  void ShowMenu();
  // Favorites (GUI thread): the favorites screen, adding / removing the
  // current page, and (menu of the favorites screen only) editing them.
  // `current`: the tile to focus (the page the user comes from).
  void ShowFavorites(const std::string& current)
  {
    SendString(CH_NAVIGATE, FavoritesPageUrl(m_homepage, current));
  }
  void ToggleFavorite(const std::string& url, const std::string& title);
  // The remote adds (named there: no Kodi keyboard) or removes the current page.
  void RemoteFavorite(bool add, std::string name);
  void EditFavorites(const std::string& currentUrl);
  // To the remote pages: the home page and the favorites (Other.favorites).
  void BroadcastFavorites();
  // To the remote pages: a page text field got the focus (Other.edit).
  void BroadcastEdit(bool password, bool multiline, const std::string& text, int window);
  // Remote touchpad tap: if it went into a text field, report the field to
  // the remote instead of opening Kodi's keyboard.
  void QueryEditSoon(int window = 0);
  // The remote starts something else: close our Kodi dialogs (menu,
  // keyboard, lists) over the browser. Events thread.
  void CloseDialogs();
  std::atomic<int> m_dialogEpoch{0};             // CloseDialogs() count: loops of dialogs stop
  std::atomic<Clock::rep> m_ignoreBackUntil{0};  // Back actions CloseDialogs() sent
  std::atomic<Clock::rep> m_editQuietUntil{0};   // QueryEditSoon(): no Kodi keyboard
  static void EditText(std::shared_ptr<CSessionLink> link, int window, bool password, std::string text);
  // From a detached thread: fn(session) if the session still exists.
  template <class F>
  static void WithSession(const std::shared_ptr<CSessionLink>& link, F fn)
  {
    std::lock_guard<std::mutex> lock(link->mutex);
    if (link->session)
      fn(*link->session);
  }
  // In 150 ms, if the session still exists: offer the keyboard if the click
  // went into a text field.
  void SelectEditSoon(int window = 0);
  void Close();
  bool OnMediaAction(ADDON_ACTION action);
  void Media(int op, double arg = 0);
  void RevealPlayerUi();
  void OnMediaState(const ch_media_state& m);
  void KodiEventsLoop();
  // Remote control (web interface page, apps): commands arrive as JSON-RPC
  // notifications Other.<command> from sender REMOTE_SENDER, the state goes out
  // as Other.state from sender "script.cefbrowser" (JSONRPC.NotifyAll).
  void RemoteCommand(const std::string& cmd, const std::string& obj, size_t data);
  void BroadcastState(bool open = true);
  // Activity Kodi doesn't see as input (remote page, page video): its
  // screensaver timer starts again, an active screensaver goes away.
  void KeepAwake(std::chrono::seconds every);
  // Remote apps (Kore, the web interface) show Kodi's item: the page title
  // instead of the socket name.
  void UpdateNowPlaying();
  void KodiRequest(const std::string& method, const std::string& params, int id = 1);
  void Wheel(int dx, int dy);

  const FrameTransfer m_frameTransfer;
#ifdef _WIN32
  BrowserProcess m_process;
#else
  int m_sock = -1;
  pid_t m_pid = -1;
  std::atomic<Clock::rep> m_browserReady{0};
  std::atomic<bool> m_frameDrawn{false};
  std::atomic<bool> m_drewSoftwareFrame{false};
  std::atomic<bool> m_dmaBufFailed{false};
#endif
  std::thread m_reader;
  CPageAudio m_audio;  // reader thread
  std::atomic<bool> m_hostAlive{false};
  std::atomic<bool> m_closeRequested{false};

  BrowserFrames m_frames;
  std::mutex m_popupMutex;
  std::shared_ptr<BrowserPopup> m_popup;
  std::shared_ptr<CPopupWindow> m_popupDialog;  // held by the session and the modal loop

  // The page asks the user (JS dialogs, HTTP login, file chooser): Kodi dialog,
  // on its own thread (modal), answered with CH_DIALOG_REPLY.
  static void PageDialog(std::shared_ptr<CSessionLink> link, std::shared_ptr<BrowserPopup> popup, uint32_t id, int kind,
                         std::vector<std::string> s);
  void DialogReply(uint32_t id, bool ok, const std::vector<std::string>& s = {});

  std::mutex m_stateMutex;
  std::string m_title, m_url, m_homepage;
  std::string m_queuedAddress;  // guarded by m_stateMutex
  bool m_canBack = false, m_canForward = false, m_loading = false;
  Clock::time_point m_showBarUntil{};

  int m_viewX = 0, m_viewY = 0, m_viewW = 0, m_viewH = 0;
  float m_scale = 1.0f;
  // Page zoom and version of the current site (CH_SITE from cefhost, which
  // keeps the per-site settings).
  int m_defaultZoom = 200;
  bool m_defaultMobile = false;
  std::atomic<int> m_zoomPct{100};
  std::atomic<bool> m_mobile{false};
  std::atomic<int> m_siteCustom{0};  // CH_SITE_*
  std::string m_site;                // m_stateMutex
  void Zoom(int dir);                // +1 in, -1 out, 0 default
  void ToggleMobile();

  // Downloads in progress. cefhost saves them to the "download_dir" setting,
  // or, running as the browser user, to m_staging, from where finished ones
  // are moved to m_downloadDir (DeliverDownload). Set by Spawn().
  std::string m_staging;
  std::string m_downloadDir;
  // Prepares the browser user's files (as root); false: run cefhost as root.
  bool PrepareBrowserUser(const std::string& profile, const std::string& home);
  struct Download
  {
    std::string name;
    int percent = -1;
    int64_t received = 0;
  };
  std::mutex m_downloadsMutex;
  std::map<uint32_t, Download> m_downloads;
  void OnDownload(const ch_download& d, const std::string& path);
  size_t ActiveDownloads()
  {
    std::lock_guard<std::mutex> lock(m_downloadsMutex);
    return m_downloads.size();
  }

  bool m_videoInPage = true;
  std::mutex m_rectMutex;
  ch_rect m_videoRect{};
  void ApplyVideoRect();

  // Fullscreen fallback: Kodi plays a bridge stream (a page video) but the
  // page's media agent found no <video> to place it under (a player it cannot
  // see into), so only the sound would be heard. FALLBACK_DELAY after the start
  // without a video rect, Kodi's fullscreen video window shows it. Back from
  // there pauses Kodi's player (it is the page video's clock, so the page
  // stops too); when it plays again (the page's play button, the remote's
  // Play key) the video goes fullscreen again.
  static constexpr int ID_GET_ITEM = 2;  // JSON-RPC id of our Player.GetItem
  std::atomic<bool> m_bridgePlaying{false};
  std::atomic<bool> m_refreshRate{false};  // display refresh follows page fullscreen
  std::atomic<int> m_bridgePlayer{1};
  std::atomic<bool> m_rectSeen{false};
  std::atomic<bool> m_fallbackArmed{false};   // go fullscreen when due
  std::atomic<bool> m_fallbackShown{false};   // we put the video fullscreen
  std::atomic<bool> m_fallbackPaused{false};  // paused by Back from there
  std::atomic<Clock::rep> m_bridgeSince{0};
  int m_lastActive = -1;  // window id at the previous session loop tick
  void CheckVideoFallback(int ourWindow, int active);
  // A rect from viz (CH_RECT_VIZ) is exact: no rect then means the video is not
  // visible (scrolled away, covered), not that it cannot be found.
  std::atomic<bool> m_vizRect{false};
  bool FallbackActive() const { return m_videoInPage && m_bridgePlaying && !m_rectSeen && !m_vizRect; }
  // Overlay plane id of the playing page video, from its cefbridge:// socket
  // name (/tmp/kodibridge-<pid>-<n>-<plane id>.sock): cefhost places that hole.
  void SendVideoPlane(const std::string& file);
  void UpdateRefreshRate();
  void KodiPlay(bool play)
  {
    KodiRequest("Player.PlayPause", "{\"playerid\":" + std::to_string(m_bridgePlayer.load()) +
                                        ",\"play\":" + (play ? "true" : "false") + "}");
  }

  // Main page video, reported by cefhost's media agent. The page is the master
  // of playback: remote keys and Kodi's own player changes go to the page.
  enum PlayerUi
  {
    UI_PAGE = 0,  // the page's own controls (revealed by pointer activity)
    UI_KODI = 1,  // a Kodi OSD in the browser window
    UI_BOTH = 2,
  };
  int m_playerUi = UI_PAGE;
  std::mutex m_mediaMutex;
  ch_media_state m_media{};
  std::atomic<Clock::rep> m_osdUntil{0};
  std::thread m_events;  // Kodi JSON-RPC notifications -> page
  std::atomic<EventSocket> m_eventsFd{INVALID_EVENT_SOCKET};
  std::mutex m_eventsWriteMutex;
  std::mutex m_broadcastMutex;
  std::string m_lastBroadcast;
  Clock::time_point m_lastMediaBroadcast{};
  std::atomic<Clock::rep> m_lastKeepAwake{0};
  // Kodi's item for the page video (cefbridge://...) and the title it was
  // last given (UpdateNowPlaying). Guarded by m_stateMutex.
  std::string m_bridgeFile;
  std::string m_nowPlayingSent;
  std::atomic<bool> m_padPointer{false};
  std::atomic<bool> m_ending{false};

  bool m_pointerMode = false;
  int m_px = 0, m_py = 0;
  // Real mouse (Kodi's raw mouse events): held buttons (bit 0 left, 1 middle),
  // where the left button went down (a press and release there is a click).
  std::atomic<bool> m_realMouse{false};
  int m_mouseButtons = 0;
  int m_downX = 0, m_downY = 0;
  Clock::time_point m_lastMove{};
  std::atomic<Clock::rep> m_activatedAt{0};
  int m_moveRun = 0;

  CBrowserWindow* m_window = nullptr;
  // A new view per window activation: Kodi reloads the window's controls on
  // every init and frees the render control on deinit. Old views are kept
  // until the session ends (the reader thread may still hold them).
  std::atomic<CBrowserView*> m_view{nullptr};
  std::vector<CBrowserView*> m_oldViews;

  const std::shared_ptr<CSessionLink> m_link;
};

std::mutex g_sessionMutex;
CBrowserSession* g_session = nullptr;

/* ---------------- CBrowserView ---------------- */

bool CBrowserView::Create(int x, int y, int w, int h, kodi::HardwareContext device)
{
#ifdef _WIN32
  Stop();
  // The render control passes the device; the GUI interface exposes Kodi's
  // immediate context, including its active render target and viewport.
  if (!m_d3d.Init(static_cast<ID3D11DeviceContext*>(kodi::gui::GetHWContext())))
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: could not initialize the D3D11 browser view");
    return false;
  }
  m_stopped = false;
#endif
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: view %dx%d at %d,%d", w, h, x, y);
  m_width = w;
  m_height = h;
  if (m_browserPopup)
  {
    {
      std::lock_guard<std::mutex> lock(m_browserPopup->mutex);
      if (m_browserPopup->viewport.w <= 0)
        m_browserPopup->pointer = {w / 2, h / 2};
      m_browserPopup->viewport = {x, y, w, h, 0};
    }
    ch_size size{w, h, m_session.m_scale};
    m_session.Send(CH_RESIZE, &size, sizeof(size), m_browserPopup->id);
    m_session.Send(CH_INVALIDATE, nullptr, 0, m_browserPopup->id);
  }
  else
    m_session.SetViewSize(x, y, w, h);
  m_dirty = true;
  return true;
}

bool CBrowserView::Dirty()
{
  bool pointer = false, originChanged = false;
  if (m_browserPopup)
  {
    pointer = m_browserPopup->pointerChanged.exchange(false);
    std::string origin;
    {
      std::lock_guard<std::mutex> lock(m_browserPopup->mutex);
      origin = m_browserPopup->origin;
    }
    if (origin.empty())
      origin = "No web origin";
    if (origin != m_origin)
    {
      // Refresh the trusted header in the GUI, alongside the page repaint.
      static_cast<kodi::gui::CWindow*>(m_Window)->SetProperty("origin", origin);
      m_origin = std::move(origin);
      originChanged = true;
    }
  }
  return m_dirty.exchange(false) || m_frames.Changed() || pointer || originChanged;
}

#ifdef _WIN32
void CBrowserView::Render()
{
  Frame page, widget;
  bool reset = false;
  const ch_rect rect = m_frames.Take(page, widget, reset);
  if (page.section)
  {
    const bool first = !m_page.view;
    m_d3d.Upload(m_page, page.info, page.section.get());
    if (first && m_page.view)
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: D3D11 %s frame (%dx%d)",
                m_page.shared ? "shared" : "BGRA", m_page.width, m_page.height);
  }
  if (reset)
    m_widget = {};
  if (widget.section)
    m_d3d.Upload(m_widget, widget.info, widget.section.get());
  if (!m_page.view || m_width <= 0 || m_height <= 0 || !m_d3d.Begin())
    return;
  m_d3d.Draw(m_page, 0, 0, 1, 1, !m_browserPopup && m_session.VideoInPage());
  const float width = static_cast<float>(m_width), height = static_cast<float>(m_height);
  if (m_widget.view && rect.w > 0 && rect.h > 0)
    m_d3d.Draw(m_widget, rect.x / width, rect.y / height, (rect.x + rect.w) / width,
               (rect.y + rect.h) / height, 1);

  bool showPointer = m_session.PointerMode();
  ch_point pointer{m_session.PointerX(), m_session.PointerY()};
  if (m_browserPopup)
  {
    std::lock_guard<std::mutex> lock(m_browserPopup->mutex);
    showPointer = m_browserPopup->showPointer;
    pointer = m_browserPopup->pointer;
  }
  if (showPointer)
  {
    constexpr float radius = 14;
    m_d3d.Draw({}, (pointer.x - radius) / width, (pointer.y - radius) / height,
               (pointer.x + radius) / width, (pointer.y + radius) / height, 2);
  }
  m_d3d.End();
}

void CBrowserView::Stop()
{
  m_page = {};
  m_widget = {};
  m_d3d = {};
  m_stopped = true;
}
#else
bool CBrowserView::InitGL()
{
  if (m_program)
    return true;
  if (!gl.Load())
    return false;
  static const char* vs = "attribute vec2 aPos; attribute vec2 aUV; varying vec2 vUV;\n"
                          "void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
  static const char* fs =
      "precision mediump float; varying vec2 vUV; uniform sampler2D uTex;\n"
      "uniform int uMode; uniform bool uBGRA; uniform vec4 uColor;\n"
      "void main() {\n"
      "  if (uMode != 1) {\n"
      "    vec4 color = texture2D(uTex, vUV);\n"
      "    if (uBGRA) color = color.bgra;\n"
      "    gl_FragColor = uMode == 0 ? vec4(color.rgb, 1.0) : color;\n"
      "    return;\n"
      "  }\n"
      "  float d = length(vUV - vec2(0.5)) * 2.0;\n"
      "  if (d > 1.0) discard;\n"
      "  gl_FragColor = d > 0.65 ? vec4(0.0, 0.0, 0.0, 0.85) : uColor;\n"
      "}\n";
  auto compile = [](GLenum type, const char* src) {
    GLuint s = gl.CreateShader(type);
    gl.ShaderSource(s, 1, &src, nullptr);
    gl.CompileShader(s);
    GLint ok = 0;
    gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok)
    {
      char log[512] = {};
      gl.GetShaderInfoLog(s, sizeof(log), nullptr, log);
      kodi::Log(ADDON_LOG_ERROR, "cefbrowser: shader: %s", log);
    }
    return s;
  };
  GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
  m_program = gl.CreateProgram();
  gl.AttachShader(m_program, v);
  gl.AttachShader(m_program, f);
  gl.BindAttribLocation(m_program, 0, "aPos");
  gl.BindAttribLocation(m_program, 1, "aUV");
  gl.LinkProgram(m_program);
  gl.DeleteShader(v);
  gl.DeleteShader(f);
  GLint linked = 0;
  gl.GetProgramiv(m_program, GL_LINK_STATUS, &linked);
  if (!linked)
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: program link failed");
    gl.DeleteProgram(m_program);
    m_program = 0;
    return false;
  }
  m_uMode = gl.GetUniformLocation(m_program, "uMode");
  m_uColor = gl.GetUniformLocation(m_program, "uColor");
  m_uTex = gl.GetUniformLocation(m_program, "uTex");
  m_uBGRA = gl.GetUniformLocation(m_program, "uBGRA");
  return true;
}

void CBrowserView::CreateTexture(GLuint& texture)
{
  gl.GenTextures(1, &texture);
  gl.BindTexture(GL_TEXTURE_2D, texture);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

ImportedBuffer* CBrowserView::UploadBGRA(const Frame& frame, ImportedBuffer& texture)
{
  const ch_frame& fi = frame.info;
  const uint64_t size = static_cast<uint64_t>(fi.width) * fi.height * 4;
  constexpr int requiredSeals = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
  const int seals = fcntl(frame.fds[0], F_GET_SEALS);
  struct stat st{};
  if (size > CH_FRAME_MAX_BYTES || fi.nplanes != 1 || fi.stride[0] != static_cast<uint32_t>(fi.width) * 4 ||
      seals < 0 || (seals & requiredSeals) != requiredSeals ||
      fstat(frame.fds[0], &st) != 0 || st.st_size != static_cast<off_t>(size))
    return nullptr;

  void* pixels = mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_SHARED, frame.fds[0], 0);
  if (pixels == MAP_FAILED)
    return nullptr;

  GLint previous = 0, alignment = 0;
  gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
  gl.GetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
  gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (!texture.tex)
  {
    CreateTexture(texture.tex);
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: software frame upload (%dx%d BGRA)", fi.width, fi.height);
  }
  else
    gl.BindTexture(GL_TEXTURE_2D, texture.tex);
  if (fi.width != texture.info.width || fi.height != texture.info.height)
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, fi.width, fi.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  else
    gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fi.width, fi.height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
  gl.BindTexture(GL_TEXTURE_2D, previous);
  gl.PixelStorei(GL_UNPACK_ALIGNMENT, alignment);
  munmap(pixels, static_cast<size_t>(size));
  texture.info = fi;
  return &texture;
}

ImportedBuffer* CBrowserView::PrepareFrame(Frame& frame, ImportedBuffer& softwareTexture)
{
  if (frame.info.fourcc == CH_FRAME_BGRA)
  {
    if (m_session.m_frameTransfer == FrameTransfer::Hardware)
      return nullptr;
    return UploadBGRA(frame, softwareTexture);
  }
  ImportedBuffer* buffer = Import(frame);
  if (!buffer)
    m_session.m_dmaBufFailed = true;
  return buffer;
}

ImportedBuffer* CBrowserView::Import(Frame& frame)
{
  if (!gl.eglCreateImageKHR || !gl.eglDestroyImageKHR || !gl.EGLImageTargetTexture2DOES)
  {
    if (m_failures++ == 0)
      kodi::Log(ADDON_LOG_ERROR, "cefbrowser: EGL image import unavailable");
    return nullptr;
  }
  struct stat st{};
  if (frame.fds[0] < 0 || fstat(frame.fds[0], &st) != 0)
    return nullptr;
  const ch_frame& fi = frame.info;
  for (auto it = m_cache.begin(); it != m_cache.end(); ++it)
  {
    if (it->ino == st.st_ino && it->info.width == fi.width && it->info.height == fi.height &&
        it->info.fourcc == fi.fourcc)
    {
      it->info = fi;
      m_cache.splice(m_cache.begin(), m_cache, it);  // most recently used first
      return &m_cache.front();
    }
  }

  EGLint a[64];
  int k = 0;
  a[k++] = 0x3057; a[k++] = fi.width;   // EGL_WIDTH
  a[k++] = 0x3056; a[k++] = fi.height;  // EGL_HEIGHT
  a[k++] = 0x3271; a[k++] = static_cast<EGLint>(fi.fourcc);  // EGL_LINUX_DRM_FOURCC_EXT
  static const EGLint fdA[] = {0x3272, 0x3275, 0x3278, 0x3440};
  static const EGLint offA[] = {0x3273, 0x3276, 0x3279, 0x3441};
  static const EGLint pitA[] = {0x3274, 0x3277, 0x327A, 0x3442};
  static const EGLint modLo[] = {0x3443, 0x3445, 0x3447, 0x3449};
  static const EGLint modHi[] = {0x3444, 0x3446, 0x3448, 0x344A};
  for (uint32_t i = 0; i < fi.nplanes && i < 4; i++)
  {
    a[k++] = fdA[i]; a[k++] = frame.fds[i];
    a[k++] = offA[i]; a[k++] = static_cast<EGLint>(fi.offset[i]);
    a[k++] = pitA[i]; a[k++] = static_cast<EGLint>(fi.stride[i]);
    if (fi.modifier != DRM_FORMAT_MOD_INVALID)
    {
      a[k++] = modLo[i]; a[k++] = static_cast<EGLint>(fi.modifier & 0xffffffff);
      a[k++] = modHi[i]; a[k++] = static_cast<EGLint>(fi.modifier >> 32);
    }
  }
  a[k++] = 0x3038;  // EGL_NONE

  EGLImage img = gl.eglCreateImageKHR(gl.eglGetCurrentDisplay(), nullptr, 0x3270 /* EGL_LINUX_DMA_BUF_EXT */,
                                      nullptr, a);
  if (!img)
  {
    if (m_failures++ < 5)
      kodi::Log(ADDON_LOG_ERROR, "cefbrowser: eglCreateImageKHR failed 0x%x (%dx%d fourcc 0x%x mod 0x%llx)",
                gl.eglGetError(), fi.width, fi.height, fi.fourcc,
                static_cast<unsigned long long>(fi.modifier));
    return nullptr;
  }
  ImportedBuffer b;
  b.ino = st.st_ino;
  b.info = fi;
  b.image = img;
  GLint previous = 0;
  gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
  gl.GetError();
  CreateTexture(b.tex);
  gl.EGLImageTargetTexture2DOES(GL_TEXTURE_2D, img);
  const GLenum error = gl.GetError();
  gl.BindTexture(GL_TEXTURE_2D, previous);
  if (error)
  {
    gl.DeleteTextures(1, &b.tex);
    gl.eglDestroyImageKHR(gl.eglGetCurrentDisplay(), img);
    if (m_failures++ < 5)
      kodi::Log(ADDON_LOG_ERROR, "cefbrowser: could not bind DMA-BUF image to texture (GL error 0x%x)", error);
    return nullptr;
  }
  if (++m_imports <= 3 || m_imports % 50 == 0)
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: imported buffer #%ld %dx%d planes=%u mod=0x%llx", m_imports,
              fi.width, fi.height, fi.nplanes, static_cast<unsigned long long>(fi.modifier));
  m_cache.push_front(b);
  while (m_cache.size() > 12)  // the page's buffer pool and the popup's
  {
    ImportedBuffer& old = m_cache.back();
    if (&old == m_current)
      m_current = nullptr;
    if (&old == m_popup)
      m_popup = nullptr;
    gl.DeleteTextures(1, &old.tex);
    gl.eglDestroyImageKHR(gl.eglGetCurrentDisplay(), old.image);
    m_cache.pop_back();
  }
  return &m_cache.front();
}

void CBrowserView::Render()
{
  if (!InitGL())
    return;

  Frame page, widget;
  bool popupReset = false;
  const ch_rect popupRect = m_frames.Take(page, widget, popupReset);
  if (page.fds[0] >= 0)
  {
    if (ImportedBuffer* b = PrepareFrame(page, m_softwarePage))
      m_current = b;
    page.Close();
  }
  if (popupReset)
    m_popup = nullptr;  // before taking a frame: it may be the next popup's
  if (widget.fds[0] >= 0)
  {
    if (ImportedBuffer* b = PrepareFrame(widget, m_softwareWidget))
      m_popup = b;
    widget.Close();
  }
  if (!m_current)
    return;

  GLint prevProgram = 0, prevArrayBuffer = 0, prevTex = 0, prevActive = 0, prevVao = 0;
  GLint bs = 0, bd = 0, bsa = 0, bda = 0;
  gl.GetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
  gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrayBuffer);
  gl.GetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
  if (gl.BindVertexArray)
    gl.GetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
  gl.GetIntegerv(GL_BLEND_SRC_RGB, &bs);
  gl.GetIntegerv(GL_BLEND_DST_RGB, &bd);
  gl.GetIntegerv(GL_BLEND_SRC_ALPHA, &bsa);
  gl.GetIntegerv(GL_BLEND_DST_ALPHA, &bda);
  const bool blend = gl.IsEnabled(GL_BLEND);

  gl.ActiveTexture(GL_TEXTURE0);
  gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
  if (gl.BindVertexArray)
    gl.BindVertexArray(0);
  gl.BindBuffer(GL_ARRAY_BUFFER, 0);
  gl.UseProgram(m_program);
  gl.Uniform1i(m_uTex, 0);
  gl.EnableVertexAttribArray(0);
  gl.EnableVertexAttribArray(1);

  const float pos[] = {-1, 1, 1, 1, -1, -1, 1, -1};
  if (!m_browserPopup && m_session.VideoInPage())
  {
    // Premultiplied page over the video rendered below it.
    gl.Enable(GL_BLEND);
    gl.BlendFuncSeparate(1 /* GL_ONE */, GL_ONE_MINUS_SRC_ALPHA, 1, GL_ONE_MINUS_SRC_ALPHA);
    gl.Uniform1i(m_uMode, 2);
  }
  else
  {
    gl.Disable(GL_BLEND);
    gl.Uniform1i(m_uMode, 0);
  }
  DrawLayer(*m_current, pos);
  if (!m_browserPopup)
  {
    m_session.m_drewSoftwareFrame = m_current->info.fourcc == CH_FRAME_BGRA;
    m_session.m_frameDrawn = true;
  }

  // Popup widget over the page (same blending as the page).
  const int vw = m_width, vh = m_height;
  if (m_popup && popupRect.w > 0 && popupRect.h > 0 && vw > 0 && vh > 0)
  {
    const float x0 = static_cast<float>(popupRect.x) / vw * 2 - 1;
    const float x1 = static_cast<float>(popupRect.x + popupRect.w) / vw * 2 - 1;
    const float y0 = 1 - static_cast<float>(popupRect.y) / vh * 2;
    const float y1 = 1 - static_cast<float>(popupRect.y + popupRect.h) / vh * 2;
    const float ppos[] = {x0, y0, x1, y0, x0, y1, x1, y1};
    DrawLayer(*m_popup, ppos);
  }

  // Pointer (remote "mouse" mode).
  bool showPointer;
  ch_point pointer;
  if (m_browserPopup)
  {
    std::lock_guard<std::mutex> lock(m_browserPopup->mutex);
    showPointer = m_browserPopup->showPointer;
    pointer = m_browserPopup->pointer;
  }
  else
  {
    showPointer = m_session.PointerMode();
    pointer = {m_session.PointerX(), m_session.PointerY()};
  }
  if (showPointer && vw > 0 && vh > 0)
  {
    const float width = static_cast<float>(vw);
    const float height = static_cast<float>(vh);
    const float r = 14.0f;
    const float x0 = (pointer.x - r) / width * 2 - 1, x1 = (pointer.x + r) / width * 2 - 1;
    const float y0 = 1 - (pointer.y - r) / height * 2, y1 = 1 - (pointer.y + r) / height * 2;
    const float ppos[] = {x0, y0, x1, y0, x0, y1, x1, y1};
    const float puv[] = {0, 0, 1, 0, 0, 1, 1, 1};
    gl.Enable(GL_BLEND);
    gl.BlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    gl.Uniform1i(m_uMode, 1);
    gl.Uniform4f(m_uColor, 1.0f, 1.0f, 1.0f, 0.9f);
    gl.VertexAttribPointer(0, 2, GL_FLOAT, 0, 0, ppos);
    gl.VertexAttribPointer(1, 2, GL_FLOAT, 0, 0, puv);
    gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  }

  gl.DisableVertexAttribArray(0);
  gl.DisableVertexAttribArray(1);
  gl.BindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
  gl.ActiveTexture(static_cast<GLenum>(prevActive));
  gl.UseProgram(static_cast<GLuint>(prevProgram));
  gl.BindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(prevArrayBuffer));
  if (gl.BindVertexArray)
    gl.BindVertexArray(static_cast<GLuint>(prevVao));
  gl.BlendFuncSeparate(bs, bd, bsa, bda);
  if (blend)
    gl.Enable(GL_BLEND);
  else
    gl.Disable(GL_BLEND);
}

// The visible rect of a buffer (row 0 = top) at `pos` (NDC triangle strip).
void CBrowserView::DrawLayer(const ImportedBuffer& b, const float pos[8])
{
  const ch_frame& fi = b.info;
  gl.Uniform1i(m_uBGRA, fi.fourcc == CH_FRAME_BGRA);
  const float u0 = static_cast<float>(fi.vis_x) / fi.width;
  const float u1 = static_cast<float>(fi.vis_x + fi.vis_w) / fi.width;
  const float v0 = static_cast<float>(fi.vis_y) / fi.height;
  const float v1 = static_cast<float>(fi.vis_y + fi.vis_h) / fi.height;
  const float uv[] = {u0, v0, u1, v0, u0, v1, u1, v1};
  gl.BindTexture(GL_TEXTURE_2D, b.tex);
  gl.VertexAttribPointer(0, 2, GL_FLOAT, 0, 0, pos);
  gl.VertexAttribPointer(1, 2, GL_FLOAT, 0, 0, uv);
  gl.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void CBrowserView::FreeGL()
{
  if (!gl.ok)
    return;
  gl.DeleteTextures(1, &m_softwarePage.tex);
  gl.DeleteTextures(1, &m_softwareWidget.tex);
  m_softwarePage = {};
  m_softwareWidget = {};
  for (auto& b : m_cache)
  {
    gl.DeleteTextures(1, &b.tex);
    gl.eglDestroyImageKHR(gl.eglGetCurrentDisplay(), b.image);
  }
  m_cache.clear();
  m_current = nullptr;
  m_popup = nullptr;
  if (m_program)
    gl.DeleteProgram(m_program);
  m_program = 0;
}

void CBrowserView::Stop()
{
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: view stopped (%ld imports)", m_imports);
  FreeGL();
  // Kodi deletes its side of the control after Stop(): the session must not
  // delete this object afterwards (~CRendering would destroy that handle).
  m_stopped = true;
}

#endif

/* ---------------- CBrowserWindow ---------------- */

bool CBrowserWindow::OnInit()
{
  m_session.OnWindowInit();
  return true;
}

bool CBrowserWindow::OnAction(ADDON_ACTION actionId)
{
  return m_session.OnAction(actionId);
}

bool CBrowserWindow::OnMouseEvent(int event, int button, int x, int y)
{
  return m_session.OnMouse(event, button, x, y);
}

/* ---------------- popup dialog ---------------- */

bool CPopupWindow::OnInit()
{
  m_view = std::make_unique<CBrowserView>(this, m_session, m_popup->frames, m_popup.get());
  m_view->Attach();
  m_session.m_mouseButtons = 0;
  {
    std::lock_guard<std::mutex> lock(m_popup->mutex);
    m_popup->initialized = true;
    m_popup->shown.notify_all();
  }
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_initialized = true;
    m_modal.notify_all();
  }
  return true;
}

void CPopupWindow::Run()
{
  DoModal();
  std::lock_guard<std::mutex> lock(m_mutex);
  m_finished = true;
  m_modal.notify_all();
}

void CPopupWindow::Dismiss()
{
  std::unique_lock<std::mutex> lock(m_mutex);
  m_modal.wait(lock, [this] { return m_initialized || m_finished; });
  const bool running = !m_finished;
  lock.unlock();
  if (running)
    Close();
}

bool CPopupWindow::OnAction(ADDON_ACTION action)
{
  const int id = BrowserId();
  switch (action)
  {
    case ADDON_ACTION_PARENT_DIR:
    case ADDON_ACTION_PREVIOUS_MENU:
    case ADDON_ACTION_NAV_BACK:
      if (Clock::now().time_since_epoch().count() >= m_session.m_ignoreBackUntil)
        m_session.Send(CH_QUIT, nullptr, 0, id);
      return true;
    case ADDON_ACTION_SELECT_ITEM:
    case ADDON_ACTION_ENTER:
      m_session.Send(CH_SELECT, nullptr, 0, id);
      return true;
    case ADDON_ACTION_MOVE_LEFT: m_session.Key(0x25, 113, 0, id); return true;
    case ADDON_ACTION_MOVE_RIGHT: m_session.Key(0x27, 114, 0, id); return true;
    case ADDON_ACTION_MOVE_UP: m_session.Key(0x26, 111, 0, id); return true;
    case ADDON_ACTION_MOVE_DOWN: m_session.Key(0x28, 116, 0, id); return true;
    case ADDON_ACTION_PAGE_UP: m_session.Key(0x21, 112, 0, id); return true;
    case ADDON_ACTION_PAGE_DOWN: m_session.Key(0x22, 117, 0, id); return true;
    case ADDON_ACTION_BACKSPACE: m_session.Key(0x08, 22, 0, id); return true;
    case ADDON_ACTION_NEXT_CONTROL: m_session.Key(0x09, 23, 0, id); return true;
    case ADDON_ACTION_PREV_CONTROL: m_session.Key(0x09, 23, 2, id); return true;  // Shift
    default: return false;
  }
}

bool CPopupWindow::OnClick(int controlId)
{
  if (controlId != 101)
    return false;
  m_session.Send(CH_QUIT, nullptr, 0, BrowserId());
  return true;
}

bool CPopupWindow::OnMouseEvent(int event, int button, int sx, int sy)
{
  ch_rect view;
  {
    std::lock_guard<std::mutex> lock(m_popup->mutex);
    view = m_popup->viewport;
    if (m_popup->showPointer)
    {
      m_popup->showPointer = false;
      m_popup->pointerChanged = true;
    }
  }
  const int x = sx - view.x, y = sy - view.y;
  const int id = BrowserId();
  const bool inside = x >= 0 && y >= 0 && x < view.w && y < view.h;
  if (event == ADDON_MOUSE_MOVE)
  {
    if (inside || m_buttons || m_mouseInside)
    {
      ch_mouse move{inside || m_buttons ? CH_MOUSE_MOVED : CH_MOUSE_LEAVE, x, y, 0, m_buttons};
      m_session.Send(CH_MOUSE, &move, sizeof(move), id);
    }
    m_mouseInside = inside;
    return inside || m_buttons;
  }
  const bool down = event == ADDON_MOUSE_DOWN;
  if (button == ADDON_MOUSE_BUTTON_WHEEL_UP || button == ADDON_MOUSE_BUTTON_WHEEL_DOWN)
  {
    if (down && inside)
    {
      ch_wheel wheel{x, y, 0, button == ADDON_MOUSE_BUTTON_WHEEL_UP ? 120 : -120};
      m_session.Send(CH_WHEEL, &wheel, sizeof(wheel), id);
    }
    return inside;
  }
  if (button < ADDON_MOUSE_BUTTON_LEFT || button > ADDON_MOUSE_BUTTON_RIGHT)
    return inside;
  const int mouseButton = button - ADDON_MOUSE_BUTTON_LEFT;
  const int bit = 1 << mouseButton;
  if (down ? !inside : !(m_buttons & bit))
    return inside;
  m_buttons = down ? m_buttons | bit : m_buttons & ~bit;
  ch_mouse click{down ? CH_MOUSE_DOWN : CH_MOUSE_UP, x, y, mouseButton, m_buttons};
  m_session.Send(CH_MOUSE, &click, sizeof(click), id);
  if (!inside && !m_buttons)
  {
    ch_mouse leave{CH_MOUSE_LEAVE, x, y, 0, 0};
    m_session.Send(CH_MOUSE, &leave, sizeof(leave), id);
  }
  if (mouseButton == 0 && down)
    m_down = {x, y};
  else if (mouseButton == 0 && inside && std::abs(x - m_down.x) <= 8 && std::abs(y - m_down.y) <= 8)
    m_session.SelectEditSoon(id);
  return true;
}

/* ---------------- CBrowserSession ---------------- */

#ifndef _WIN32
bool CBrowserSession::PrepareBrowserUser(const std::string& profile, const std::string& home)
{
  if (geteuid() != 0)
    return false;  // Kodi itself runs unprivileged: cefhost does too
  mkdir(home.c_str(), 0700);
  mkdir((home + "/downloads").c_str(), 0700);
  // sites.txt (per-site zoom and version) lived in the addon data directory,
  // which the browser user may not write: it moves once.
  const std::string sites = home + "/sites.txt";
  if (OwnerOf(sites) < 0)
    rename(kodi::addon::GetUserPath("sites.txt").c_str(), sites.c_str());
  // Hand the trees over when something in them is not the browser's yet: the
  // first time, or after a root run. cefhost is not running now.
  std::string prof = profile;
  while (prof.size() > 1 && prof.back() == '/')
    prof.pop_back();
  for (const std::string& dir : {home, prof})
  {
    if (OwnerOf(dir) != BROWSER_UID || OwnerOf(sites) == 0 || OwnerOf(home + "/downloads") != BROWSER_UID)
    {
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: giving %s to the browser user %u", dir.c_str(), BROWSER_UID);
      ChownTree(AT_FDCWD, dir.c_str(), BROWSER_UID, BROWSER_GID);
    }
  }
  if (OwnerOf(home) != BROWSER_UID || OwnerOf(prof) != BROWSER_UID)
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot prepare the browser user's files: cefhost runs as root");
    return false;
  }
  ClearStaging(home + "/downloads");
  return true;
}
#endif

// Video codecs the media bridge reports to pages (KODI_VIDEO_CODECS, read by
// kodi_media_bridge.cc). Every bridged video is decoded by Kodi, so a codec
// the GPU cannot decode lands on the CPU. YouTube picks AV1 over VP9 over
// H.264 when they are reported: hiding codecs steers it to one the GPU has.
enum CodecFilter
{
  CODEC_FILTER_AUTO = 0,  // hide only the codecs the GPU cannot decode
  CODEC_FILTER_OFF = 1,   // report every codec
  CODEC_FILTER_H264 = 2,  // report H.264 and HEVC only: YouTube serves H.264
};
static const char* const kAllVideoCodecs = "h264,hevc,vp8,vp9,av1";
static const char* const kH264VideoCodecs = "h264,hevc";

#ifndef _WIN32
// Codecs the GPU decodes, from VA-API (Intel, AMD), as a KODI_VIDEO_CODECS
// list ("" if it decodes none of them), or "?" when there is no VA-API or it
// knows no device. libva is loaded
// with dlopen: the addon needs no libva headers to build.
static std::string ProbeHardwareVideoCodecs()
{
  typedef void* VADisplay;
  void* va = dlopen("libva.so.2", RTLD_NOW | RTLD_LOCAL);
  void* vadrm = va ? dlopen("libva-drm.so.2", RTLD_NOW | RTLD_LOCAL) : nullptr;
  if (!va || !vadrm)
  {
    if (va)
      dlclose(va);
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: no libva: cannot tell which codecs the GPU decodes");
    return "?";
  }
  auto getDisplay = reinterpret_cast<VADisplay (*)(int)>(dlsym(vadrm, "vaGetDisplayDRM"));
  auto init = reinterpret_cast<int (*)(VADisplay, int*, int*)>(dlsym(va, "vaInitialize"));
  auto term = reinterpret_cast<int (*)(VADisplay)>(dlsym(va, "vaTerminate"));
  auto maxProfiles = reinterpret_cast<int (*)(VADisplay)>(dlsym(va, "vaMaxNumProfiles"));
  auto queryProfiles = reinterpret_cast<int (*)(VADisplay, int*, int*)>(dlsym(va, "vaQueryConfigProfiles"));
  auto maxEntry = reinterpret_cast<int (*)(VADisplay)>(dlsym(va, "vaMaxNumEntrypoints"));
  auto queryEntry = reinterpret_cast<int (*)(VADisplay, int, int*, int*)>(dlsym(va, "vaQueryConfigEntrypoints"));
  auto setInfo = reinterpret_cast<void* (*)(VADisplay, void*, void*)>(dlsym(va, "vaSetInfoCallback"));
  std::string result;
  bool found = false;
  if (getDisplay && init && term && maxProfiles && queryProfiles && maxEntry && queryEntry)
  {
    for (int n = 128; n < 136 && !found; ++n)
    {
      const std::string node = "/dev/dri/renderD" + std::to_string(n);
      int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0)
        continue;
      VADisplay dpy = getDisplay(fd);
      int major = 0, minor = 0;
      if (dpy && setInfo)
        setInfo(dpy, nullptr, nullptr);  // no "libva info" lines on Kodi's stderr
      if (dpy && init(dpy, &major, &minor) == 0)
      {
        found = true;
        // VAProfile / VAEntrypoint values from va.h (stable libva ABI).
        enum
        {
          H264Main = 6,
          H264High = 7,
          VP8 = 14,
          HEVCMain = 17,
          VP9Profile0 = 19,
          AV1Profile0 = 32,
          EntrypointVLD = 1,
        };
        std::vector<int> profiles(std::max(maxProfiles(dpy), 1));
        int count = 0;
        if (queryProfiles(dpy, profiles.data(), &count) != 0)
          count = 0;
        std::vector<int> entry(std::max(maxEntry(dpy), 1));
        auto decodes = [&](int profile) {
          for (int i = 0; i < count; ++i)
          {
            if (profiles[i] != profile)
              continue;
            int ne = 0;
            if (queryEntry(dpy, profile, entry.data(), &ne) != 0)
              return false;
            for (int j = 0; j < ne; ++j)
              if (entry[j] == EntrypointVLD)
                return true;
          }
          return false;
        };
        const struct
        {
          const char* name;
          int profile;
          int alt;
        } codecs[] = {{"h264", H264High, H264Main},
                      {"hevc", HEVCMain, -2},
                      {"vp8", VP8, -2},
                      {"vp9", VP9Profile0, -2},
                      {"av1", AV1Profile0, -2}};
        for (const auto& c : codecs)
        {
          if (decodes(c.profile) || decodes(c.alt))
          {
            if (!result.empty())
              result += ",";
            result += c.name;
          }
        }
        kodi::Log(ADDON_LOG_INFO, "cefbrowser: VA-API %d.%d on %s decodes: %s", major, minor,
                  node.c_str(), result.empty() ? "nothing" : result.c_str());
        term(dpy);
      }
      close(fd);
    }
  }
  dlclose(vadrm);
  dlclose(va);
  if (!found)
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: no VA-API device: cannot tell which codecs the GPU decodes");
  return found ? result : std::string("?");
}
#else
// Codecs the GPU decodes, from DXVA2 (the Windows counterpart of the VA-API
// probe above): a D3D11 hardware device creates a video decoder for a
// profile GUID exactly when the GPU decodes that codec in hardware, and
// these are the profiles Kodi's DXVA2 decoder uses. Same contract: a
// KODI_VIDEO_CODECS list ("" if it decodes none of them), or "?" when
// there is no D3D11 device.
static std::string ProbeHardwareVideoCodecs()
{
  Microsoft::WRL::ComPtr<ID3D11Device> device;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                               static_cast<UINT>(ARRAYSIZE(levels)), D3D11_SDK_VERSION, &device, &level,
                               nullptr)) ||
      !device)
  {
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: no D3D11 device: cannot tell which codecs the GPU decodes");
    return "?";
  }
  Microsoft::WRL::ComPtr<ID3D11VideoDevice> video;
  if (FAILED(device.As(&video)))
  {
    kodi::Log(ADDON_LOG_INFO,
              "cefbrowser: D3D11 device has no video decoder: cannot tell which codecs the GPU decodes");
    return "?";
  }

  std::string adapter = "unknown adapter";
  Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
  Microsoft::WRL::ComPtr<IDXGIAdapter> dxgi;
  DXGI_ADAPTER_DESC ad{};
  if (SUCCEEDED(device.As(&dxgiDevice)))
    dxgiDevice->GetAdapter(&dxgi);
  if (dxgi && SUCCEEDED(dxgi->GetDesc(&ad)))
  {
    adapter.clear();
    for (const WCHAR* p = ad.Description; p < ad.Description + ARRAYSIZE(ad.Description) && *p; ++p)
      adapter += (*p < 128) ? static_cast<char>(*p) : '?';
  }

  // 8-bit VLD decoder profile GUIDs (d3d11.h / dxva2api.h); alt is a second
  // GUID some drivers expose for the same codec, GUID{} for none.
  const struct
  {
    const char* name;
    GUID guid;
    GUID alt;
  } codecs[] = {
      {"h264",
       {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}},
       {0x1b81be69, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}}},
      {"hevc", {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}}, {}},
      {"vp8", {0x90b899ea, 0x3a62, 0x4705, {0x88, 0xb3, 0x8d, 0xf0, 0x4b, 0x27, 0x44, 0xe7}}, {}},
      {"vp9", {0x463707f8, 0xa1d0, 0x4585, {0x87, 0x6d, 0x83, 0xaa, 0x6d, 0x60, 0xb8, 0x9e}}, {}},
      {"av1", {0xb8be4ccb, 0xcf53, 0x46ba, {0x8d, 0x59, 0xd6, 0xb8, 0xa6, 0xda, 0x5d, 0x2a}}, {}}};

  auto decodes = [&](const GUID& guid) {
    D3D11_VIDEO_DECODER_DESC desc{};
    desc.Guid = guid;
    desc.SampleWidth = 1920;
    desc.SampleHeight = 1080;
    desc.OutputFormat = DXGI_FORMAT_NV12;
    UINT configs = 0;
    if (FAILED(video->GetVideoDecoderConfigCount(&desc, &configs)))
      return false;
    for (UINT i = 0; i < configs; ++i)
    {
      D3D11_VIDEO_DECODER_CONFIG config{};
      Microsoft::WRL::ComPtr<ID3D11VideoDecoder> decoder;
      if (SUCCEEDED(video->GetVideoDecoderConfig(&desc, i, &config)) &&
          SUCCEEDED(video->CreateVideoDecoder(&desc, &config, &decoder)))
        return true;
    }
    return false;
  };

  std::string result;
  for (const auto& c : codecs)
  {
    if (decodes(c.guid) || (!IsEqualGUID(c.alt, GUID{}) && decodes(c.alt)))
    {
      if (!result.empty())
        result += ",";
      result += c.name;
    }
  }
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: DXVA2 on %s decodes: %s", adapter.c_str(),
            result.empty() ? "nothing" : result.c_str());
  return result;
}
#endif

static std::string VideoCodecsFor(int filter)
{
  if (filter == CODEC_FILTER_OFF)
    return kAllVideoCodecs;
  if (filter == CODEC_FILTER_H264)
    return kH264VideoCodecs;
  // The GPU does not change while Kodi runs: probe once.
  static const std::string hw = ProbeHardwareVideoCodecs();
  if (hw == "?")
    return kH264VideoCodecs;  // unknown hardware: what the bridge always did
  // No H.264 in hardware: everything is decoded on the CPU anyway, so let the
  // site pick its best codec. Otherwise report only what the GPU decodes (all
  // of it, if it decodes every codec YouTube uses).
  if (hw.compare(0, 4, "h264") != 0)
    return kAllVideoCodecs;
  return hw;
}

#ifndef _WIN32
#define SYSTEM_CEF_DIR "/usr/lib/kodiweb/cef"
#endif

static std::string SettingPath(const char* id)
{
  std::string s = kodi::addon::GetSettingString(id);
  while (!s.empty() && isspace(static_cast<unsigned char>(s.back())))
    s.pop_back();
  while (!s.empty() && isspace(static_cast<unsigned char>(s.front())))
    s.erase(0, 1);
  while (s.size() > 1 && s.back() == '/')
    s.pop_back();
  return s;
}

static std::string DownloadPath()
{
  const std::string path = SettingPath("download_dir");
#ifdef _WIN32
  if (!path.empty() && path != "/storage/downloads")
    return path;
#else
  if (!path.empty() && (path != "/storage/downloads" || access("/storage", F_OK) == 0))
    return path;
  if (access("/storage", F_OK) == 0)
    return "/storage/downloads";
#endif
  return kodi::addon::GetUserPath("downloads");
}

static bool IsLocalPath(const std::string& path)
{
#ifdef _WIN32
  return path.size() >= 3 && path[1] == ':' && std::filesystem::u8path(path).is_absolute();
#else
  return !path.empty() && path.front() == '/';
#endif
}

#ifndef _WIN32
// "fonts_dir" setting: a folder of the user's fonts for web pages, added to
// the browser user's fontconfig (~/.config/fontconfig/conf.d, which the
// system's 50-user.conf reads). Fonts stay where the user keeps them.
static void WriteUserFontsConf(const std::string& home)
{
  const std::string confd = home + "/.config/fontconfig/conf.d";
  const std::string path = confd + "/60-kodiweb-user-fonts.conf";
  const std::string fonts = SettingPath("fonts_dir");
  if (fonts.empty())
  {
    unlink(path.c_str());
    return;
  }
  for (const std::string& d : {home + "/.config", home + "/.config/fontconfig", confd})
    if (mkdir(d.c_str(), 0755) == 0 && geteuid() == 0)
      chown(d.c_str(), BROWSER_UID, BROWSER_GID);
  const std::string xml = "<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"urn:fontconfig:fonts.dtd\">\n"
                          "<!-- Written by script.cefbrowser at every browser start (setting \"fonts_dir\"). -->\n"
                          "<fontconfig>\n  <dir>" +
                          HtmlEscape(fonts) + "</dir>\n</fontconfig>\n";
  FILE* f = fopen(path.c_str(), "w");
  if (!f || fwrite(xml.data(), 1, xml.size(), f) != xml.size() || fclose(f) != 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot write %s: %s", path.c_str(), strerror(errno));
    return;
  }
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: fonts from %s%s", fonts.c_str(),
            access(fonts.c_str(), F_OK) == 0 ? "" : " (missing)");
}
#endif

// "certs_dir" setting: the user's CA certificates (.crt .pem .cer .der, PEM or
// DER; a PEM file may hold several), trusted for HTTPS servers through the
// Chrome policy CACertificates. Written to the addon data directory
// (policies/managed/kodiweb.json), which the browser user can read but not
// change. Returns the policy directory for cefhost, or "" without certificates.
static std::string WritePolicies()
{
  std::string dir = kodi::addon::GetUserPath("policies");
  while (dir.size() > 1 && dir.back() == '/')
    dir.pop_back();
  const auto managed = std::filesystem::u8path(dir) / "managed";
  const auto file = managed / "kodiweb.json";
  std::vector<std::string> certs;  // base64 DER
  const std::string certsDir = SettingPath("certs_dir");
  std::error_code error;
  if (!certsDir.empty())
  {
    std::vector<std::filesystem::path> names;
    for (std::filesystem::directory_iterator it(std::filesystem::u8path(certsDir), error), end;
         !error && it != end; it.increment(error))
    {
      std::error_code typeError;
      if (it->is_regular_file(typeError))
        names.push_back(it->path());
    }
    if (error)
      kodi::Log(ADDON_LOG_WARNING, "cefbrowser: cannot read the certificates folder %s", certsDir.c_str());
    std::sort(names.begin(), names.end());
    for (const auto& name : names)
    {
      std::string ext = name.extension().u8string();
      for (char& c : ext)
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
      if (ext != ".crt" && ext != ".pem" && ext != ".cer" && ext != ".der")
        continue;
      std::ifstream f(name, std::ios::binary);
      if (!f)
        continue;
      std::string data;
      char buf[4096];
      while (f && data.size() <= (1 << 20))
      {
        f.read(buf, sizeof(buf));
        data.append(buf, static_cast<size_t>(f.gcount()));
      }
      if (f.bad() || data.size() > (1 << 20))
        continue;
      const size_t before = certs.size();
      static const std::string kBegin = "-----BEGIN CERTIFICATE-----", kEnd = "-----END CERTIFICATE-----";
      for (size_t at = data.find(kBegin); at != std::string::npos; at = data.find(kBegin, at))
      {
        const size_t end = data.find(kEnd, at);
        if (end == std::string::npos)
          break;
        std::string b64;
        for (size_t i = at + kBegin.size(); i < end; i++)
          if (isalnum(static_cast<unsigned char>(data[i])) || data[i] == '+' || data[i] == '/' || data[i] == '=')
            b64 += data[i];
        if (!b64.empty())
          certs.push_back(b64);
        at = end + kEnd.size();
      }
      if (certs.size() == before && !data.empty() && static_cast<unsigned char>(data[0]) == 0x30)
        certs.push_back(Base64(data));  // DER
      if (certs.size() == before)
        kodi::Log(ADDON_LOG_WARNING, "cefbrowser: no certificate in %s", name.u8string().c_str());
    }
  }
  error.clear();
  if (certs.empty())
  {
    std::filesystem::remove(file, error);
    return std::string();
  }
  std::filesystem::create_directories(managed, error);
  std::string json = "{\"CACertificates\":[";
  for (size_t i = 0; i < certs.size(); i++)
    json += (i ? ",\"" : "\"") + certs[i] + "\"";
  json += "]}\n";
  std::ofstream f(file, std::ios::binary);
  f << json;
  f.close();
  if (!f)
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot write %s", file.u8string().c_str());
    return std::string();
  }
#ifndef _WIN32
  chmod(file.c_str(), 0644);
#endif
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: %zu CA certificate(s) from %s", certs.size(), certsDir.c_str());
  return dir;
}

bool CBrowserSession::Spawn(const std::string& url)
{
  std::string dir = SettingPath("cef_dir");
  const bool softwareFrames = m_frameTransfer == FrameTransfer::Software;
#ifdef _WIN32
  if (dir.empty())
    dir = kodi::addon::GetAddonPath("cef");
  const std::string exe = dir + "/cefhost.exe";
  const std::string profile = kodi::addon::GetUserPath("profile");
  const std::string home = kodi::addon::GetUserPath("browser");
  const std::string log = kodi::addon::GetUserPath("cefhost.log");
  m_downloadDir = DownloadPath();
  std::error_code error;
  for (const auto& path : {profile, home})
  {
    std::filesystem::create_directories(std::filesystem::u8path(path), error);
    if (!error)
      continue;
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot create %s: %s", path.c_str(), error.message().c_str());
    return false;
  }

  std::vector<std::string> env = {
      "CEFHOST_URL=" + url, "CEFHOST_PROFILE=" + profile,
      "HOME=" + home, "CEFHOST_SITES=" + kodi::addon::GetUserPath("sites.txt"),
      "CEFHOST_DOWNLOADS=" + m_downloadDir, "CEFHOST_ACCEPT_LANG=" + PageLanguages(),
      "CEFHOST_W=" + std::to_string(m_viewW > 0 ? m_viewW : kodi::gui::GetScreenWidth()),
      "CEFHOST_H=" + std::to_string(m_viewH > 0 ? m_viewH : kodi::gui::GetScreenHeight()),
      "CEFHOST_SCALE=" + std::to_string(m_scale), "CEFHOST_ZOOM=" + std::to_string(m_defaultZoom),
      "CEFHOST_MOBILE=" + std::to_string(m_defaultMobile ? 1 : 0),
      "CEFHOST_COMPAT_SITES=" + kodi::addon::GetSettingString("compat_sites")};
  const std::string fonts = SettingPath("fonts_dir");
  if (!fonts.empty())
    env.push_back("KODIWEB_FONTS_DIR=" + fonts);
  const std::string policies = WritePolicies();
  if (!policies.empty())
    env.push_back("KODIWEB_CA_FILE=" + policies + "/managed/kodiweb.json");
  if (softwareFrames)
    env.push_back("CEFHOST_SOFTWARE_FRAMES=1");
  if (kodi::addon::GetSettingBoolean("media_bridge", true))
  {
    env.push_back("KODI_MEDIA_BRIDGE=1");
    const int filter = kodi::addon::GetSettingInt("codec_filter", CODEC_FILTER_AUTO);
    const std::string codecs = VideoCodecsFor(filter);
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: codec filter %d: pages see video codecs %s", filter,
              codecs.c_str());
    env.push_back("KODI_VIDEO_CODECS=" + codecs);
  }
  if (m_videoInPage)
    env.push_back("KODI_VIDEO_HOLE=1");
  if (!m_process.Start(exe, log, env))
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot start %s", exe.c_str());
    return false;
  }
  m_hostAlive = true;
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: started cefhost, log %s", log.c_str());
  return true;
#else
  if (dir.empty())
  {
    const std::string bundled = kodi::addon::GetAddonPath("cef");
    if (access((bundled + "/cefhost").c_str(), X_OK) == 0)
      dir = bundled;
    else
      dir = access(SYSTEM_CEF_DIR "/cefhost", X_OK) == 0 ? SYSTEM_CEF_DIR : "/storage/spike/run-c2";
  }
  const std::string exe = dir + "/cefhost";
  const std::string profile = kodi::addon::GetUserPath("profile");
  const std::string log = kodi::addon::GetUserPath("cefhost.log");
  kodi::vfs::CreateDirectory(profile);

  int sv[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
    return false;
  // dup2 onto fd 3 must not be a no-op (that would keep CLOEXEC).
  if (sv[1] == CH_FD)
  {
    int d = fcntl(sv[1], F_DUPFD_CLOEXEC, 10);
    close(sv[1]);
    sv[1] = d;
  }

  std::vector<std::string> env;
  for (char** e = environ; *e; ++e)
  {
    if (strncmp(*e, "LD_LIBRARY_PATH=", 16) && strncmp(*e, "LD_PRELOAD=", 11) &&
        strncmp(*e, "HOME=", 5) && strncmp(*e, "CEFHOST_PROFILE=", 16) &&
        strncmp(*e, "CEFHOST_SOFTWARE_FRAMES=", 24) &&
        strncmp(*e, "CHROME_USER_DATA_DIR=", 21) && strncmp(*e, "CHROME_CONFIG_HOME=", 19) &&
        strncmp(*e, "XDG_CONFIG_HOME=", 16) && strncmp(*e, "XDG_DATA_HOME=", 14) &&
        strncmp(*e, "XDG_CACHE_HOME=", 15))
      env.emplace_back(*e);
  }
  env.push_back("LD_LIBRARY_PATH=" + dir);
  env.push_back("CEFHOST_URL=" + url);
  env.push_back("CEFHOST_PROFILE=" + profile);
  if (softwareFrames)
    env.push_back("CEFHOST_SOFTWARE_FRAMES=1");
  env.push_back("CEFHOST_W=" + std::to_string(m_viewW > 0 ? m_viewW : kodi::gui::GetScreenWidth()));
  env.push_back("CEFHOST_H=" + std::to_string(m_viewH > 0 ? m_viewH : kodi::gui::GetScreenHeight()));
  env.push_back("CEFHOST_SCALE=" + std::to_string(m_scale));
  env.push_back("CEFHOST_ZOOM=" + std::to_string(m_defaultZoom));
  env.push_back(std::string("CEFHOST_MOBILE=") + (m_defaultMobile ? "1" : "0"));
  // Compatibility mode sites: cefhost gives them Chromium's user agent and
  // tells libcef, which leaves their media and codecs to Chromium.
  env.push_back("CEFHOST_COMPAT_SITES=" + kodi::addon::GetSettingString("compat_sites"));
  m_downloadDir = DownloadPath();
  // The browser's own directory: its home, sites.txt and download staging.
  // Not the addon data directory itself: Kodi reads settings.xml there as
  // root, and the browser user must not be able to change it.
  std::string home = kodi::addon::GetUserPath("browser");
  while (home.size() > 1 && home.back() == '/')
    home.pop_back();
  mkdir(home.c_str(), 0700);
  env.push_back("HOME=" + home);
  env.push_back("XDG_CONFIG_HOME=" + home + "/.config");
  env.push_back("XDG_DATA_HOME=" + home + "/.local/share");
  env.push_back("XDG_CACHE_HOME=" + home + "/.cache");
  if (PrepareBrowserUser(profile, home))
  {
    m_staging = home + "/downloads";
    env.push_back("CEFHOST_UID=" + std::to_string(BROWSER_UID));
    env.push_back("CEFHOST_GID=" + std::to_string(BROWSER_GID));
    env.push_back("CEFHOST_GROUPS=" + BrowserGroups());
    // Sound: Chromium's audio service connects to PulseAudio as this user.
    if (access(PULSE_SYSTEM_SOCKET, F_OK) == 0 && CopyPulseCookie(home, "pulse-cookie"))
    {
      env.push_back(std::string("PULSE_SERVER=unix:") + PULSE_SYSTEM_SOCKET);
      env.push_back("PULSE_COOKIE=" + home + "/pulse-cookie");
    }
    env.push_back("CEFHOST_SITES=" + home + "/sites.txt");
    env.push_back("CEFHOST_DOWNLOADS=" + m_staging);
  }
  else
  {
    m_staging.clear();
    env.push_back("CEFHOST_SITES=" + kodi::addon::GetUserPath("sites.txt"));
    env.push_back("CEFHOST_DOWNLOADS=" + m_downloadDir);
  }
  WriteUserFontsConf(home);
  const std::string policies = WritePolicies();
  if (!policies.empty())
    env.push_back("CEFHOST_POLICY_DIR=" + policies);
  env.push_back("OZONE_HEADLESS_RENDER_NODE=auto");
  if (kodi::addon::GetSettingBoolean("media_bridge", true))
  {
    env.push_back("KODI_MEDIA_BRIDGE=1");
    const int filter = kodi::addon::GetSettingInt("codec_filter", CODEC_FILTER_AUTO);
    const std::string codecs = VideoCodecsFor(filter);
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: codec filter %d: pages see video codecs %s", filter,
              codecs.c_str());
    env.push_back("KODI_VIDEO_CODECS=" + codecs);
  }
  if (m_videoInPage)
    env.push_back("KODI_VIDEO_HOLE=1");
  env.push_back("CEFHOST_ACCEPT_LANG=" + PageLanguages());
  std::vector<char*> envp;
  for (auto& s : env)
    envp.push_back(s.data());
  envp.push_back(nullptr);

  // Chromium's default autoplay policy: pages and embedded players start
  // playback with sound only after user input (remote keys and mouse clicks
  // are user input), not on their own when loaded.
  std::vector<std::string> args = {exe,
                                   "--ozone-platform=headless",
                                   softwareFrames ? "--use-angle=swiftshader" : "--use-angle=gl-egl",
                                   "--enable-spatial-navigation",
                                   "--disable-features=Translate,MediaRouter",
                                   "--password-store=basic",
                                   // HTTP login: CEF's GetAuthCredentials (a Kodi dialog), not
                                   // Chrome's own prompt (never shown in a windowless browser)
                                   "--disable-chrome-login-prompt",
                                   "--renderer-process-limit=2"};
  // The patched Skia compositor clears the holes for Kodi's in-page video.
  // Keep it active with SwiftShader when the driver cannot share textures.
  if (softwareFrames)
    args.emplace_back("--enable-gpu");
  std::vector<char*> argv;
  for (auto& s : args)
    argv.push_back(s.data());
  argv.push_back(nullptr);

  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  posix_spawn_file_actions_adddup2(&fa, 1, 2);
  posix_spawn_file_actions_adddup2(&fa, sv[1], CH_FD);
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  // Own process group, so the whole CEF process tree can be signalled at once.
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK);
  posix_spawnattr_setpgroup(&attr, 0);
  sigset_t none;
  sigemptyset(&none);
  posix_spawnattr_setsigmask(&attr, &none);
  int rc = posix_spawn(&m_pid, exe.c_str(), &fa, &attr, argv.data(), envp.data());
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  close(sv[1]);
  if (rc != 0)
  {
    kodi::Log(ADDON_LOG_ERROR, "cefbrowser: cannot start %s: %s", exe.c_str(), strerror(rc));
    close(sv[0]);
    m_pid = -1;
    return false;
  }
  m_sock = sv[0];
  m_hostAlive = true;
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: started cefhost pid %d (%s), log %s", m_pid,
            IsFavoritesPage(url) ? "favorites" : url.c_str(), log.c_str());
  return true;
#endif
}

void CBrowserSession::Send(uint32_t type, const void* data, uint32_t len, int window)
{
#ifdef _WIN32
  if (m_hostAlive)
    m_process.Send(window, type, data, len);
#else
  if (m_sock < 0 || !m_hostAlive)
    return;
  const uint32_t extra = window ? sizeof(ch_window) : 0;
  ch_window target{window, type};
  ch_msg_header h{window ? CH_WINDOW : type, len + extra};
  iovec iov[] = {{&h, sizeof(h)}, {&target, extra}, {const_cast<void*>(data), len}};
  msghdr m{};
  m.msg_iov = iov;
  m.msg_iovlen = len ? 3 : 2;
  sendmsg(m_sock, &m, MSG_NOSIGNAL);
#endif
}

void CBrowserSession::ReaderLoop()
{
  std::vector<char> buf(CH_MAX_MSG);
  CPageAudio popupAudio;
  while (true)
  {
#ifdef _WIN32
    const int n = m_process.Receive(buf.data());
    if (n <= 0)
      break;
#else
    union
    {
      char b[CMSG_SPACE(sizeof(int) * 4)];
      cmsghdr align;
    } ctl;
    iovec iov{buf.data(), buf.size()};
    msghdr m{};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl.b;
    m.msg_controllen = sizeof(ctl.b);
    ssize_t n = recvmsg(m_sock, &m, MSG_CMSG_CLOEXEC);
    if (n <= 0)
    {
      if (n < 0 && errno == EINTR)
        continue;
      break;
    }
    int fds[4] = {-1, -1, -1, -1};
    int nfds = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
    {
      if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
      {
        int cnt = static_cast<int>((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (int i = 0; i < cnt; i++)
        {
          int fd;
          memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
          if (nfds < 4)
            fds[nfds++] = fd;
          else
            close(fd);
        }
      }
    }
#endif
    ch_msg_header h{};
    const char* d = buf.data();
    uint32_t len = 0;
    std::shared_ptr<BrowserPopup> popup;
    if (static_cast<size_t>(n) >= sizeof(h))
    {
      memcpy(&h, d, sizeof(h));
      d += sizeof(h);
      len = std::min<uint32_t>(h.len, static_cast<uint32_t>(n - sizeof(h)));
    }
#ifdef _WIN32
    uint32_t frameType = h.type;
#endif
    if (h.type == CH_WINDOW)
    {
      h.type = 0;
      ch_window window;
      if (len >= sizeof(window))
      {
        memcpy(&window, d, sizeof(window));
#ifdef _WIN32
        frameType = window.type;
#endif
        d += sizeof(window);
        len -= sizeof(window);
        if (window.id > 0)
        {
          std::lock_guard<std::mutex> lock(m_popupMutex);
          if (window.type == CH_READY && !m_popup)
            m_popup = std::make_shared<BrowserPopup>(window.id);
          if (m_popup && m_popup->id == window.id)
          {
            popup = m_popup;
            h.type = window.type;
            if (h.type == CH_CLOSED)
              m_popup.reset();
          }
        }
      }
    }

#ifdef _WIN32
    WinHandle section;
    if ((frameType == CH_FRAME || frameType == CH_POPUP_FRAME) && len == sizeof(ch_windows_frame))
    {
      ch_windows_frame wire{};
      memcpy(&wire, d, sizeof(wire));
      section = m_process.ReadFrame(wire.section, wire.info.fourcc == CH_FRAME_D3D11);
    }
#endif
    switch (h.type)
    {
      case CH_FRAME:
      case CH_POPUP_FRAME:
      case CH_POPUP:
#ifdef _WIN32
        (popup ? popup->frames : m_frames).Receive(h.type, d, len, std::move(section));
#else
        (popup ? popup->frames : m_frames).Receive(h.type, d, len, fds, nfds);
#endif
        break;
      case CH_DIALOG:
      {
        if (len < sizeof(ch_dialog))
          break;
        ch_dialog dh;
        memcpy(&dh, d, sizeof(dh));
        std::vector<std::string> s;
        for (uint32_t o = sizeof(dh); o < len;)
        {
          const char* z = static_cast<const char*>(memchr(d + o, 0, len - o));
          const uint32_t n = z ? static_cast<uint32_t>(z - (d + o)) : len - o;
          s.emplace_back(d + o, n);
          o += n + 1;
        }
        // Modal dialog: not on the reader thread, frames must keep flowing.
        std::thread(&CBrowserSession::PageDialog, m_link, popup, dh.id, dh.kind, std::move(s)).detach();
        break;
      }
      case CH_AUDIO_START:
        if (len >= sizeof(ch_audio_format))
        {
          ch_audio_format f;
          memcpy(&f, d, sizeof(f));
          (popup ? popupAudio : m_audio).Start(f);
        }
        break;
      case CH_AUDIO:
        (popup ? popupAudio : m_audio).Packet(d, len);
        break;
      case CH_AUDIO_STOP:
        (popup ? popupAudio : m_audio).Stop();
        break;
      case CH_CRASHED:
      {
        if (popup)
        {
          kodi::QueueNotification(QUEUE_WARNING, "Web browser", "The popup page crashed");
          break;
        }
        ch_flag f{};
        memcpy(&f, d, std::min<uint32_t>(len, sizeof(f)));
        kodi::Log(ADDON_LOG_WARNING, "cefbrowser: page renderer died%s", f.value ? ", reloading" : "");
        kodi::QueueNotification(QUEUE_WARNING, "Web browser",
                                f.value ? "The page crashed and was reloaded" : "The page keeps crashing");
        break;
      }
      case CH_STATE:
      {
        if (len < sizeof(ch_state))
          break;
        ch_state st;
        memcpy(&st, d, sizeof(st));
        {
          std::lock_guard<std::mutex> lock(m_stateMutex);
          m_loading = st.loading;
          m_canBack = st.can_back;
          m_canForward = st.can_forward;
          if (m_window)
            m_window->SetPropertyBool("loading", m_loading);
        }
        BroadcastState();
        break;
      }
      case CH_TITLE:
      case CH_URL:
      {
        std::string s(d, len);
        if (popup)
        {
          if (h.type == CH_URL)
          {
            std::lock_guard<std::mutex> lock(popup->mutex);
            popup->origin = std::move(s);
          }
          break;
        }
        {
          std::lock_guard<std::mutex> lock(m_stateMutex);
          (h.type == CH_TITLE ? m_title : m_url) = s;
          if (m_window)
          {
            m_window->SetProperty(h.type == CH_TITLE ? "title" : "url", h.type == CH_TITLE ? s : DisplayUrl(s));
            if (h.type == CH_URL)
              SaveLastPage(s);
            if (h.type == CH_URL)
            {
              m_window->SetPropertyBool("showbar", true);
              m_showBarUntil = Clock::now() + std::chrono::seconds(4);
            }
          }
        }
        BroadcastState();
        if (h.type == CH_TITLE)
          UpdateNowPlaying();
        break;
      }
      case CH_EDIT:
      {
        if (len < sizeof(ch_edit))
          break;
        ch_edit e;
        memcpy(&e, d, sizeof(e));
        std::string text(d + sizeof(e), len - sizeof(e));
        const auto until = (popup ? popup->editQuietUntil : m_editQuietUntil).exchange(0);
        // The remote shows the field's text in its keyboard section. On the TV
        // popup, credentials stay in its own Kodi keyboard.
        const bool remote = Clock::now().time_since_epoch().count() < until;
        if (!popup || remote)
          BroadcastEdit(e.password != 0, e.multiline != 0, text, popup ? popup->id : 0);
        // A remote tap asked: the remote edits the field, not Kodi's keyboard.
        if (remote)
          break;
        // Modal dialog: not on the reader thread, frames must keep flowing.
        std::thread(&CBrowserSession::EditText, m_link, popup ? popup->id : 0, e.password != 0, std::move(text)).detach();
        break;
      }
      case CH_READY:
      {
        if (popup)
        {
          BroadcastState();
          break;
        }
        kodi::Log(ADDON_LOG_INFO, "cefbrowser: browser ready");
#ifndef _WIN32
        m_browserReady = Clock::now().time_since_epoch().count();
#endif
        if (m_viewW > 0)
        {
          ch_size s{m_viewW, m_viewH, m_scale};
          Send(CH_RESIZE, &s, sizeof(s));
        }
        break;
      }
      case CH_CLOSED:
        if (popup)
        {
          popup->End();
          popupAudio.Stop();
          BroadcastState();
        }
        else
          kodi::Log(ADDON_LOG_INFO, "cefbrowser: browser closed");
        break;
      case CH_SITE:
      {
        if (len < sizeof(ch_site))
          break;
        ch_site s;
        memcpy(&s, d, sizeof(s));
        m_zoomPct = s.zoom;
        m_mobile = s.mobile != 0;
        m_siteCustom = s.custom;
        {
          std::lock_guard<std::mutex> lock(m_stateMutex);
          m_site.assign(d + sizeof(s), len - sizeof(s));
        }
        BroadcastState();
        break;
      }
      case CH_DOWNLOAD:
      {
        if (len < sizeof(ch_download))
          break;
        ch_download dl;
        memcpy(&dl, d, sizeof(dl));
        OnDownload(dl, std::string(d + sizeof(dl), len - sizeof(dl)));
        break;
      }
      case CH_MEDIA_STATE:
      {
        if (len < sizeof(ch_media_state))
          break;
        ch_media_state ms;
        memcpy(&ms, d, sizeof(ms));
        OnMediaState(ms);
        break;
      }
      case CH_VIDEO_RECT:
      {
        if (len < sizeof(ch_rect))
          break;
        {
          std::lock_guard<std::mutex> lock(m_rectMutex);
          memcpy(&m_videoRect, d, sizeof(ch_rect));
          if (m_videoRect.w > 0 && m_videoRect.h > 0)
            m_rectSeen = true;
          m_vizRect = (m_videoRect.flags & CH_RECT_VIZ) != 0;
        }
        ApplyVideoRect();
        break;
      }
    }
#ifndef _WIN32
    for (int& fd : fds)
      if (fd >= 0)
        close(fd);
#endif
  }
  m_hostAlive = false;
  {
    std::lock_guard<std::mutex> lock(m_popupMutex);
    if (m_popup)
      m_popup->End();
    m_popup.reset();
  }
  popupAudio.Stop();
  m_audio.Stop();
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: cefhost connection closed");
}

void CBrowserSession::OnWindowInit()
{
  // GUI thread, controls of this activation are loaded now.
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: window init");
  m_activatedAt = Clock::now().time_since_epoch().count();
  if (CBrowserView* old = m_view.exchange(nullptr))
    m_oldViews.push_back(old);
  CBrowserView* view = new CBrowserView(m_window, *this, m_frames);
  view->Attach();
  m_view = view;
  ApplyVideoRect();
  // The new view has no texture yet and a static page sends no frames.
  Send(CH_INVALIDATE);
}

void CBrowserSession::ApplyVideoRect()
{
  ch_rect r;
  {
    std::lock_guard<std::mutex> lock(m_rectMutex);
    r = m_videoRect;
  }
  CBrowserWindow* window = m_window;
  if (!window || !m_videoInPage)
    return;
  if (r.w <= 0 || r.h <= 0 || m_viewW <= 0 || m_viewH <= 0)
  {
    window->SetControlVisible(CONTROL_VIDEO, false);
    return;
  }
  // Frame pixels -> the window's 1920x1080 skin coordinates.
  const float sx = 1920.0f / m_viewW, sy = 1080.0f / m_viewH;
  kodi::Log(ADDON_LOG_DEBUG, "cefbrowser: video rect %d,%d %dx%d", r.x, r.y, r.w, r.h);
  window->SetControlPosition(CONTROL_VIDEO, r.x * sx, r.y * sy, r.w * sx, r.h * sy);
  window->SetControlVisible(CONTROL_VIDEO, true);
}

void CBrowserSession::SendVideoPlane(const std::string& file)
{
  std::string plane;
  size_t end = file.size();
  if (end > 0 && file.back() == '/')
    --end;
  const size_t slash = end > 0 ? file.rfind('/', end - 1) : std::string::npos;
  const size_t start = slash == std::string::npos ? 0 : slash + 1;
  const std::string name = file.substr(start, end - start);
  const size_t dot = name.rfind(".sock");
  const size_t dash = name.rfind('-', dot);
  if (name.compare(0, 11, "kodibridge-") == 0 && dot != std::string::npos && dash != std::string::npos &&
      dot - dash - 1 == 32)
    plane = name.substr(dash + 1, 32);
  else if (name.compare(0, 11, "kodibridge-") == 0 && name.size() > 32)
  {
    // Windows pipe token kodibridge-<pid>-<n>-<plane id>: no extension.
    const size_t last = name.rfind('-');
    if (last != std::string::npos && name.size() - last - 1 == 32)
      plane = name.substr(last + 1, 32);
  }
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: page video plane '%s'", plane.c_str());
  SendString(CH_VIDEO_PLANE, plane);
}

void CBrowserSession::CheckVideoFallback(int ourWindow, int active)
{
  constexpr auto FALLBACK_DELAY = std::chrono::seconds(2);
  const int last = m_lastActive;
  m_lastActive = active;
  if (m_fallbackShown && last == WINDOW_FULLSCREEN_VIDEO && active == ourWindow)
  {
    // Back from the fallback: the page cannot show the video, so it pauses.
    m_fallbackShown = false;
    m_fallbackArmed = false;
    if (FallbackActive())
    {
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: back from fullscreen page video, pausing it");
      m_fallbackPaused = true;
      KodiPlay(false);
    }
    return;
  }
  if (!FallbackActive() || !m_fallbackArmed || active != ourWindow)
    return;
  if (Clock::now() - Clock::time_point(Clock::duration(m_bridgeSince.load())) < FALLBACK_DELAY)
    return;
  m_fallbackArmed = false;
  m_fallbackShown = true;
  m_fallbackPaused = false;
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: page video not found in the page, showing it fullscreen");
  KodiRequest("GUI.SetFullscreen", "{\"fullscreen\":true}");
}

void CBrowserSession::OnMediaState(const ch_media_state& m)
{
  bool changed;
  {
    std::lock_guard<std::mutex> lock(m_mediaMutex);
    changed = m.has_video != m_media.has_video || m.paused != m_media.paused || m.ended != m_media.ended ||
              m.fullscreen != m_media.fullscreen || std::abs(m.time - m_media.time) > 3 ||
              m.duration != m_media.duration;
    m_media = m;
  }
  // Remote pages show the play state: changes at once, the time every few seconds.
  if (changed || Clock::now() - m_lastMediaBroadcast > std::chrono::seconds(5))
  {
    m_lastMediaBroadcast = Clock::now();
    BroadcastState();
  }
  if (changed)
  {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (!m_bridgeFile.empty())
      SetPageVideo(m_bridgeFile, m.has_video ? m.duration : -1);
  }
  UpdateRefreshRate();
  // Video in Kodi's player keeps the screensaver away; video in the page must
  // do it itself (Kodi's shortest screensaver delay is a minute).
  if (m.has_video && !m.paused && !m.ended)
    KeepAwake(std::chrono::seconds(30));
  CBrowserWindow* window = m_window;
  if (!window)
    return;
  window->SetPropertyBool("hasvideo", m.has_video != 0);
  window->SetPropertyBool("paused", m.has_video && m.paused);
  window->SetProperty("mediastate", m.ended ? "Ended" : m.paused ? "Paused" : "Playing");
  window->SetProperty("mediatime", m.duration > 0 ? FormatTime(m.time) + " / " + FormatTime(m.duration)
                                                  : FormatTime(m.time));
  const float frac = m.duration > 0 ? static_cast<float>(std::min(1.0, std::max(0.0, m.time / m.duration))) : 0.0f;
  window->SetControlPosition(CONTROL_OSD_PROGRESS, OSD_PROGRESS_X, OSD_PROGRESS_Y,
                             std::max(1.0f, OSD_PROGRESS_W * frac), OSD_PROGRESS_H);
}

void CBrowserSession::RevealPlayerUi()
{
  if (m_playerUi != UI_KODI && !m_pointerMode && !m_realMouse)
  {
    ch_media_cmd c{CH_MEDIA_WAKE, 0, 0};
    Send(CH_MEDIA, &c, sizeof(c));
  }
  if (m_playerUi != UI_PAGE && m_window)
  {
    m_osdUntil = (Clock::now() + std::chrono::seconds(4)).time_since_epoch().count();
    m_window->SetPropertyBool("osd", true);
  }
}

void CBrowserSession::Media(int op, double arg)
{
  ch_media_cmd c{op, 0, arg};
  Send(CH_MEDIA, &c, sizeof(c));
  RevealPlayerUi();
}

// Remote keys for the page's main video. Media keys always control it; while
// the player is fullscreen in the page, arrows seek and OK toggles pause.
bool CBrowserSession::OnMediaAction(ADDON_ACTION action)
{
  ch_media_state m;
  {
    std::lock_guard<std::mutex> lock(m_mediaMutex);
    m = m_media;
  }
  if (!m.has_video)
  {
    // Page video in the fullscreen fallback, paused by Back: Play resumes it.
    if (m_fallbackPaused && FallbackActive() &&
        (action == ADDON_ACTION_PAUSE || action == ADDON_ACTION_PLAYER_PLAY))
    {
      KodiPlay(true);
      return true;
    }
    return false;
  }
  switch (action)
  {
    case ADDON_ACTION_PAUSE:
    case ADDON_ACTION_PLAYER_PLAY:  // Kodi turns PLAYPAUSE into one of these two
      Media(CH_MEDIA_TOGGLE);
      return true;
    case ADDON_ACTION_STOP:
      Media(CH_MEDIA_PAUSE);
      if (m.fullscreen)
        Media(CH_MEDIA_EXIT_FULLSCREEN);
      return true;
    case ADDON_ACTION_PLAYER_FORWARD:
    case ADDON_ACTION_STEP_FORWARD:
      Media(CH_MEDIA_SEEK_REL, 10);
      return true;
    case ADDON_ACTION_PLAYER_REWIND:
    case ADDON_ACTION_STEP_BACK:
      Media(CH_MEDIA_SEEK_REL, -10);
      return true;
    case ADDON_ACTION_BIG_STEP_FORWARD:
    case ADDON_ACTION_CHAPTER_OR_BIG_STEP_FORWARD:
      Media(CH_MEDIA_SEEK_REL, 60);
      return true;
    case ADDON_ACTION_BIG_STEP_BACK:
    case ADDON_ACTION_CHAPTER_OR_BIG_STEP_BACK:
      Media(CH_MEDIA_SEEK_REL, -60);
      return true;
    case ADDON_ACTION_SHOW_GUI:  // "fullscreen" (reaches addon windows with kodi-999.03)
      Media(CH_MEDIA_FULLSCREEN);
      return true;
    case ADDON_ACTION_SHOW_OSD:
      RevealPlayerUi();
      return true;
    default:
      break;
  }
  if (!m.fullscreen || m_pointerMode)
    return false;
  switch (action)
  {
    case ADDON_ACTION_MOVE_LEFT:
      Media(CH_MEDIA_SEEK_REL, -10);
      return true;
    case ADDON_ACTION_MOVE_RIGHT:
      Media(CH_MEDIA_SEEK_REL, 10);
      return true;
    case ADDON_ACTION_MOVE_UP:
    case ADDON_ACTION_MOVE_DOWN:
      RevealPlayerUi();
      return true;
    case ADDON_ACTION_SELECT_ITEM:
    case ADDON_ACTION_ENTER:
      Media(CH_MEDIA_TOGGLE);
      return true;
    case ADDON_ACTION_NAV_BACK:
    case ADDON_ACTION_BACKSPACE:
    case ADDON_ACTION_PREVIOUS_MENU:
      Media(CH_MEDIA_EXIT_FULLSCREEN);
      return true;
    default:
      return false;
  }
}

// Kodi's player can change without the page: its fullscreen OSD, remote apps
// (JSON-RPC). The page follows Kodi's pause, resume and seek notifications;
// the page's media agent ignores the echoes of its own commands.
void CBrowserSession::KodiEventsLoop()
{
  std::string buf;
  while (!m_ending)
  {
    EventSocket fd = socket(AF_INET, SOCK_STREAM | EVENT_SOCKET_FLAGS, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9090);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd == INVALID_EVENT_SOCKET || connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
    {
      if (fd != INVALID_EVENT_SOCKET)
        CloseEventSocket(fd);
      for (int i = 0; i < 20 && !m_ending; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    m_eventsFd = fd;
    buf.clear();
    {
      std::lock_guard<std::mutex> lock(m_broadcastMutex);
      m_lastBroadcast.clear();  // a remote page may be waiting for it
    }
    BroadcastState();
    while (!m_ending)
    {
      char chunk[8192];
      const auto n = recv(fd, chunk, sizeof(chunk), 0);
      if (n <= 0)
        break;
      buf.append(chunk, static_cast<size_t>(n));
      // Notifications are concatenated top-level JSON objects.
      size_t start;
      while ((start = buf.find('{')) != std::string::npos)
      {
        int depth = 0;
        bool str = false, esc = false;
        size_t end = std::string::npos;
        for (size_t i = start; i < buf.size() && end == std::string::npos; ++i)
        {
          const char c = buf[i];
          if (str)
          {
            if (esc)
              esc = false;
            else if (c == '\\')
              esc = true;
            else if (c == '"')
              str = false;
          }
          else if (c == '"')
            str = true;
          else if (c == '{')
            ++depth;
          else if (c == '}' && --depth == 0)
            end = i;
        }
        if (end == std::string::npos)
          break;
        const std::string obj = buf.substr(start, end - start + 1);
        buf.erase(0, end + 1);
        static const std::string other = "\"method\":\"Other.";
        const size_t om = obj.find(other);
        if (om != std::string::npos)
        {
          const size_t params = obj.find("\"params\":");
          if (params != std::string::npos && JsonString(obj, params, "sender") == REMOTE_SENDER)
          {
            const size_t from = om + other.size();
            const std::string cmd = obj.substr(from, obj.find('"', from) - from);
            const size_t data = obj.find("\"data\":", params);
            RemoteCommand(cmd, obj, data == std::string::npos ? obj.size() : data);
          }
          continue;
        }
        if (obj.find("\"Player.OnAVStart\"") != std::string::npos)
        {
          // Is it a page video? Ask for the file (answer: id ID_GET_ITEM).
          const size_t player = obj.find("\"player\":");
          const int id = player == std::string::npos ? 1 : JsonInt(obj, player, "playerid");
          m_bridgePlayer = id;
          KodiRequest("Player.GetItem", "{\"playerid\":" + std::to_string(id) + ",\"properties\":[\"file\"]}",
                      ID_GET_ITEM);
          continue;
        }
        if (obj.find("\"id\":" + std::to_string(ID_GET_ITEM) + ",") != std::string::npos &&
            obj.find("\"result\"") != std::string::npos)
        {
          const bool bridge = obj.find("cefbridge:") != std::string::npos;
          SendVideoPlane(bridge ? JsonString(obj, 0, "file") : std::string());
          if (bridge && !m_bridgePlaying)
          {
            std::lock_guard<std::mutex> lock(m_rectMutex);
            m_rectSeen = m_videoRect.w > 0 && m_videoRect.h > 0;
            m_fallbackArmed = true;
            m_fallbackShown = false;
            m_fallbackPaused = false;
            m_bridgeSince = Clock::now().time_since_epoch().count();
          }
          double duration;
          {
            std::lock_guard<std::mutex> lock(m_mediaMutex);
            duration = m_media.has_video ? m_media.duration : -1;
          }
          {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_bridgeFile = bridge ? JsonString(obj, 0, "file") : std::string();
            SetPageVideo(m_bridgeFile, duration);
          }
          m_bridgePlaying = bridge;
          UpdateRefreshRate();
          UpdateNowPlaying();
          continue;
        }
        if (obj.find("\"Player.OnStop\"") != std::string::npos)
        {
          if (m_bridgePlaying)
            SendVideoPlane(std::string());
          m_bridgePlaying = false;
          {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_bridgeFile.clear();
          }
          SetPageVideo(std::string(), -1);
          m_fallbackArmed = m_fallbackShown = m_fallbackPaused = false;
          UpdateRefreshRate();
          continue;
        }
        if (obj.find("\"Player.OnResume\"") != std::string::npos && FallbackActive() && m_fallbackPaused)
        {
          // Plays again after Back paused it: fullscreen again, now.
          m_fallbackPaused = false;
          m_bridgeSince = 0;
          m_fallbackArmed = true;
        }
        if (!HasVideo())
          continue;
        ch_media_cmd c{0, 0, 0};
        if (obj.find("\"Player.OnPause\"") != std::string::npos)
          c.op = CH_MEDIA_KODI_PAUSE;
        else if (obj.find("\"Player.OnResume\"") != std::string::npos)
          c.op = CH_MEDIA_KODI_PLAY;
        else if (obj.find("\"Player.OnSeek\"") != std::string::npos)
        {
          const size_t player = obj.find("\"player\":");
          const size_t t = player == std::string::npos ? player : obj.find("\"time\":{", player);
          if (t == std::string::npos)
            continue;
          c.op = CH_MEDIA_KODI_SEEK;
          c.arg = JsonInt(obj, t, "hours") * 3600.0 + JsonInt(obj, t, "minutes") * 60.0 +
                  JsonInt(obj, t, "seconds") + JsonInt(obj, t, "milliseconds") / 1000.0;
        }
        if (c.op)
        {
          kodi::Log(ADDON_LOG_INFO, "cefbrowser: Kodi player event %d %.3f -> page", c.op, c.arg);
          Send(CH_MEDIA, &c, sizeof(c));
        }
      }
    }
    m_eventsFd = INVALID_EVENT_SOCKET;
    CloseEventSocket(fd);
  }
}

void CBrowserSession::KodiRequest(const std::string& method, const std::string& params, int id)
{
  const EventSocket fd = m_eventsFd;
  if (fd == INVALID_EVENT_SOCKET)
    return;
  const std::string req = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + method + "\",\"params\":" + params + "}";
  std::lock_guard<std::mutex> lock(m_eventsWriteMutex);
  for (size_t off = 0; off < req.size();)
  {
    const auto n = send(fd, req.data() + off, static_cast<int>(req.size() - off), EVENT_SEND_FLAGS);
    if (n <= 0)
      return;
    off += static_cast<size_t>(n);
  }
}

// While the page video is fullscreen in the page, the display refresh rate
// should follow it (59.94fps on a 165Hz GUI grid judders); Kodi switches
// and restores it on our notification (kodi-999.10). Inline playback
// (hover previews, ads) never qualifies: only an actual fullscreen page
// video that the bridge plays in Kodi switches the display.
void CBrowserSession::UpdateRefreshRate()
{
  bool want;
  {
    std::lock_guard<std::mutex> lock(m_mediaMutex);
    want = m_media.fullscreen && m_media.has_video;
  }
  want = want && m_bridgePlaying.load();
  if (m_refreshRate.exchange(want) == want)
    return;
  KodiRequest("JSONRPC.NotifyAll",
              "{\"sender\":\"script.cefbrowser\",\"message\":\"refresh-rate\",\"data\":{\"fullscreen\":" +
                  std::string(want ? "true" : "false") + "}}");
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: display refresh rate follows page fullscreen: %s",
            want ? "on" : "off");
}

void CBrowserSession::BroadcastState(bool open)
{
  std::string data;
  if (open)
  {
    const auto popup = Popup();
    const int popupId = popup ? popup->id : 0;
    ch_media_state m;
    {
      std::lock_guard<std::mutex> lock(m_mediaMutex);
      m = m_media;
    }
    std::lock_guard<std::mutex> lock(m_stateMutex);
    char media[256];
    snprintf(media, sizeof(media),
             ",\"video\":%s,\"paused\":%s,\"ended\":%s,\"fullscreen\":%s,\"time\":%.1f,\"duration\":%.1f",
             m.has_video ? "true" : "false", m.paused ? "true" : "false", m.ended ? "true" : "false",
             m.fullscreen ? "true" : "false", m.time, m.duration);
    data = "{\"open\":true,\"url\":" + JsonEscape(DisplayUrl(m_url)) + ",\"title\":" + JsonEscape(m_title) +
           ",\"loading\":" + (m_loading ? "true" : "false") + ",\"canBack\":" + (m_canBack ? "true" : "false") +
           ",\"canForward\":" + (m_canForward ? "true" : "false") +
           ",\"zoomPercent\":" + std::to_string(m_zoomPct.load()) +
           ",\"defaultZoom\":" + std::to_string(m_defaultZoom) + ",\"mobile\":" + (m_mobile ? "true" : "false") +
           ",\"popup\":" + std::to_string(popupId) +
           media + "}";
    // Remote pages without the WebSocket poll this (url and title are properties too).
    if (m_window)
    {
      m_window->SetProperty("zoom", "{\"zoomPercent\":" + std::to_string(m_zoomPct.load()) +
                                         ",\"defaultZoom\":" + std::to_string(m_defaultZoom) + "}");
      m_window->SetProperty("popup", std::to_string(popupId));
    }
  }
  else
    data = "{\"open\":false}";
  {
    std::lock_guard<std::mutex> lock(m_broadcastMutex);
    if (data == m_lastBroadcast)
      return;
    m_lastBroadcast = data;
  }
  KodiRequest("JSONRPC.NotifyAll", "{\"sender\":\"script.cefbrowser\",\"message\":\"state\",\"data\":" + data + "}");
}

// Kodi's JSON-RPC input methods reset its idle timer and wake the screensaver
// (and DPMS). The "noop" action that also reaches the active window is ignored
// there (OnAction). Throttled: touchpad moves come every few milliseconds.
void CBrowserSession::KeepAwake(std::chrono::seconds every)
{
  const Clock::rep now = Clock::now().time_since_epoch().count();
  Clock::rep last = m_lastKeepAwake.load();
  if (now - last < std::chrono::duration_cast<Clock::duration>(every).count() ||
      !m_lastKeepAwake.compare_exchange_strong(last, now))
    return;
  KodiRequest("Input.ExecuteAction", "{\"action\":\"noop\"}");
}

// Kodi names a stream by its file: its JSON-RPC cannot rename the playing
// item, Python's Player.updateInfoTag can (default.py "nowplaying=").
void CBrowserSession::UpdateNowPlaying()
{
  std::string file, title;
  {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (!m_bridgePlaying || m_bridgeFile.empty())
      return;
    file = m_bridgeFile;
    title = m_title.empty() ? UrlHost(m_url) : m_title;
    if (title.empty() || file + '\n' + title == m_nowPlayingSent)
      return;
    m_nowPlayingSent = file + '\n' + title;
  }
  KodiRequest("Addons.ExecuteAddon", "{\"addonid\":\"script.cefbrowser\",\"params\":[" +
                                         JsonEscape("nowplaying=" + PercentEncode(file)) + "," +
                                         JsonEscape("title=" + PercentEncode(title)) + "]}");
}

void CBrowserSession::QueueNavigation(const std::string& address)
{
  std::lock_guard<std::mutex> lock(m_stateMutex);
  m_queuedAddress = address;
}

std::string CBrowserSession::TakeQueuedNavigation()
{
  std::lock_guard<std::mutex> lock(m_stateMutex);
  std::string address;
  address.swap(m_queuedAddress);
  return address;
}

void CBrowserSession::Navigate(const std::string& address)
{
  if (const auto popup = Popup())
    Send(CH_QUIT, nullptr, 0, popup->id);
  if (NormalizeAddress(address) == kFavoritesAddress)
  {
    std::string current;
    {
      std::lock_guard<std::mutex> lock(m_stateMutex);
      current = m_url;
    }
    ShowFavorites(current);
    return;
  }
  const std::string url = NormalizeAddress(address);
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: navigate '%s'", url.c_str());
  if (!url.empty())
    SendString(CH_NAVIGATE, url);
}

void CBrowserSession::Wheel(int dx, int dy)
{
  ch_wheel w{m_px, m_py, dx, dy};
  Send(CH_WHEEL, &w, sizeof(w));
}

// A command from a remote page (events thread). `data` is where its "data"
// object starts in `obj` (obj.size(): none).
void CBrowserSession::RemoteCommand(const std::string& cmd, const std::string& obj, size_t data)
{
  kodi::Log(ADDON_LOG_DEBUG, "cefbrowser: remote %s", cmd.c_str());
  const auto popup = Popup();
  const int window = popup ? popup->id : 0;
  // A keyboard reply belongs to the browser that owned the field, even if
  // that popup has closed and the opener now has focus.
  if (cmd == "text" && JsonNumber(obj, data, "window", window) != window)
    return;
  // The user is doing something (pages only ask for the state when they open).
  if (cmd != "getstate" && cmd != "getfavorites")
    KeepAwake(std::chrono::seconds(2));
  // Commands that go somewhere else or edit the page: Kodi menus and
  // keyboards the user left open on the TV would only be in the way (and a
  // keyboard's OK would overwrite what the remote typed).
  static const char* const kCloseDialogs[] = {"navigate", "back",  "forward", "reload", "stop",
                                              "home",     "favorites", "text", "close"};
  for (const char* c : kCloseDialogs)
    if (cmd == c)
    {
      CloseDialogs();
      break;
    }
  if (cmd == "getstate")
  {
    {
      std::lock_guard<std::mutex> lock(m_broadcastMutex);
      m_lastBroadcast.clear();
    }
    BroadcastState();
  }
  else if (cmd == "navigate")
    Navigate(JsonString(obj, data, "url"));
  else if (cmd == "back")
    Send(popup ? CH_QUIT : CH_BACK, nullptr, 0, window);
  else if (cmd == "forward")
    Send(CH_FORWARD, nullptr, 0, window);
  else if (cmd == "reload")
    Send(CH_RELOAD, nullptr, 0, window);
  else if (cmd == "stop")
    Send(CH_STOP, nullptr, 0, window);
  else if (cmd == "home")
    Navigate(m_homepage);
  else if (cmd == "favorites")
  {
    if (popup)
      Send(CH_QUIT, nullptr, 0, window);
    std::string url;
    {
      std::lock_guard<std::mutex> lock(m_stateMutex);
      url = m_url;
    }
    ShowFavorites(url);
  }
  else if (cmd == "getfavorites")
    BroadcastFavorites();
  else if (cmd == "addfavorite" || cmd == "removefavorite")
    RemoteFavorite(cmd == "addfavorite", JsonString(obj, data, "name"));
  else if (cmd == "close")
    m_closeRequested = true;
  else if (cmd == "text")
  {
    // replace: the remote edited the field's text (Other.edit): it becomes the
    // field's whole value. Else: typed at the caret.
    const std::string text = JsonString(obj, data, "text");
    const bool enter = JsonBool(obj, data, "enter");
    if (JsonBool(obj, data, "replace"))
    {
      SendString(popup && enter ? CH_TEXT_SUBMIT : CH_TEXT, text, window);
      if (popup)
        return;
    }
    else if (!text.empty())
      SendString(CH_INSERT_TEXT, text, window);
    if (enter)
      Key(0x0D, 36, 0, window);
  }
  else if (cmd == "key")
  {
    // Windows VK + X11 keycode (evdev + 8), as in OnAction.
    static const struct
    {
      const char* name;
      int vk, native;
    } keys[] = {{"Enter", 0x0D, 36},   {"Backspace", 0x08, 22}, {"Delete", 0x2E, 119}, {"Tab", 0x09, 23},
                {"Escape", 0x1B, 9},   {"Space", 0x20, 65},     {"Left", 0x25, 113},   {"Up", 0x26, 111},
                {"Right", 0x27, 114},  {"Down", 0x28, 116},     {"PageUp", 0x21, 112}, {"PageDown", 0x22, 117},
                {"Home", 0x24, 110},   {"End", 0x23, 115}};
    const std::string name = JsonString(obj, data, "key");
    const int mods = JsonBool(obj, data, "shift") ? 2 : 0;  // EVENTFLAG_SHIFT_DOWN
    for (const auto& k : keys)
    {
      if (name == k.name)
      {
        if (popup)
        {
          std::lock_guard<std::mutex> lock(popup->mutex);
          popup->showPointer = false;
          popup->pointerChanged = true;
        }
        else
        {
          m_padPointer = false;
          if (CBrowserView* view = m_view.load())
            view->MarkDirty();
        }
        Key(k.vk, k.native, mods, window);
        break;
      }
    }
  }
  else if (popup && (cmd == "move" || cmd == "click" || cmd == "scroll"))
  {
    ch_point point;
    {
      std::lock_guard<std::mutex> lock(popup->mutex);
      if (popup->viewport.w <= 0 || popup->viewport.h <= 0)
        return;
      if (cmd == "move")
      {
        popup->pointer.x = std::clamp(popup->pointer.x + static_cast<int>(JsonNumber(obj, data, "dx")),
                                     0, popup->viewport.w - 1);
        popup->pointer.y = std::clamp(popup->pointer.y + static_cast<int>(JsonNumber(obj, data, "dy")),
                                     0, popup->viewport.h - 1);
        popup->showPointer = true;
        popup->pointerChanged = true;
      }
      point = popup->pointer;
    }
    if (cmd == "move")
      Send(CH_MOUSE_MOVE, &point, sizeof(point), window);
    else if (cmd == "click")
    {
      Send(CH_CLICK, &point, sizeof(point), window);
      QueryEditSoon(window);
    }
    else
    {
      ch_wheel wheel{point.x, point.y, static_cast<int>(JsonNumber(obj, data, "dx")),
                     static_cast<int>(JsonNumber(obj, data, "dy"))};
      Send(CH_WHEEL, &wheel, sizeof(wheel), window);
    }
  }
  else if (cmd == "move")
  {
    // Touchpad: relative motion in frame pixels; our pointer shows where it is.
    if (m_viewW <= 0 || m_viewH <= 0)
      return;
    m_realMouse = false;
    m_padPointer = true;
    m_px = std::max(0, std::min(m_viewW - 1, m_px + static_cast<int>(JsonNumber(obj, data, "dx"))));
    m_py = std::max(0, std::min(m_viewH - 1, m_py + static_cast<int>(JsonNumber(obj, data, "dy"))));
    ch_point p{m_px, m_py};
    Send(CH_MOUSE_MOVE, &p, sizeof(p));
    if (CBrowserView* view = m_view.load())
      view->MarkDirty();
    if (m_playerUi != UI_PAGE && HasVideo())
      RevealPlayerUi();
  }
  else if (cmd == "click")
  {
    ch_point p{m_px, m_py};
    Send(CH_CLICK, &p, sizeof(p));
    QueryEditSoon();
  }
  else if (cmd == "scroll")
    Wheel(static_cast<int>(JsonNumber(obj, data, "dx")), static_cast<int>(JsonNumber(obj, data, "dy")));
  else if (cmd == "zoom")
  {
    const std::string dir = JsonString(obj, data, "dir");
    Zoom(dir == "reset" ? 0 : dir == "in" ? 1 : -1);
  }
  else if (cmd == "mobile")
    ToggleMobile();
  else if (cmd == "media")
  {
    const std::string op = JsonString(obj, data, "op");
    if (op == "toggle")
      Media(CH_MEDIA_TOGGLE);
    else if (op == "seek")
      Media(CH_MEDIA_SEEK_REL, JsonNumber(obj, data, "seconds"));
    else if (op == "fullscreen")
      Media(CH_MEDIA_FULLSCREEN);
  }
}

void CBrowserSession::Close()
{
  // The Back press that leaves fullscreen video also reaches this window
  // right after it is activated again: don't let it close the browser.
  const auto since = Clock::now() - Clock::time_point(Clock::duration(m_activatedAt.load()));
  if (since < std::chrono::milliseconds(800))
  {
    kodi::Log(ADDON_LOG_DEBUG, "cefbrowser: ignoring close right after activation");
    return;
  }
  // Closing the browser ends cefhost, and with it unfinished downloads.
  if (const size_t n = ActiveDownloads())
  {
    bool canceled = false;
    const std::string text = n == 1 ? "A download is in progress. Closing the browser stops it."
                                    : std::to_string(n) + " downloads are in progress. Closing the browser stops them.";
    if (!kodi::gui::dialogs::YesNo::ShowAndGetInput("Close browser", text, canceled, "Keep browsing", "Close"))
      return;
  }
  m_closeRequested = true;
}

std::shared_ptr<BrowserPopup> CBrowserSession::Popup()
{
  std::lock_guard<std::mutex> lock(m_popupMutex);
  return m_popup;
}

void CBrowserSession::UpdatePopup(bool visible)
{
  const auto popup = Popup();
  if (m_popupDialog && (!popup || m_popupDialog->BrowserId() != popup->id || m_popupDialog->Finished()))
  {
    const bool stillOpen = popup && m_popupDialog->BrowserId() == popup->id;
    DismissPopup();
    if (stillOpen)  // Kodi dismissed the dialog (e.g. changing windows)
    {
      Send(CH_QUIT, nullptr, 0, popup->id);
      return;
    }
  }
  if (!m_popupDialog && popup && !popup->Closed() && visible)
  {
    m_popupDialog = std::shared_ptr<CPopupWindow>(new CPopupWindow(*this, popup), [](CPopupWindow* dialog) {
      // The window may still call Stop() on the live view as it frees its controls.
      auto view = dialog->TakeView();
      delete dialog;
    });
    // A nested Kodi keyboard can keep the modal loop on the stack after Close().
    // Keep the window alive until the loop returns without blocking the session.
    std::thread([dialog = m_popupDialog] { dialog->Run(); }).detach();
  }
}

void CBrowserSession::DismissPopup()
{
  if (!m_popupDialog)
    return;
  const auto popup = m_popupDialog->Popup();
  popup->End();
  if (popup->nativeDialogs)
    CloseDialogs();
  m_popupDialog->Dismiss();
  m_popupDialog.reset();
}

void CBrowserSession::SetViewSize(int x, int y, int w, int h)
{
  m_viewX = x;
  m_viewY = y;
  if (w == m_viewW && h == m_viewH)
    return;
  m_viewW = w;
  m_viewH = h;
  if (m_px == 0 && m_py == 0)
  {
    m_px = w / 2;
    m_py = h / 2;
  }
  ch_size s{w, h, m_scale};
  Send(CH_RESIZE, &s, sizeof(s));
}

void CBrowserSession::Key(int vk, int native, int mods, int window)
{
  ch_key k{vk, native, mods};
  Send(CH_KEY, &k, sizeof(k), window);
}

void CBrowserSession::MovePointer(int dx, int dy)
{
  // Accelerate while a direction key is held (repeats arrive every ~100 ms).
  const auto now = Clock::now();
  m_moveRun = now - m_lastMove < std::chrono::milliseconds(400) ? std::min(m_moveRun + 1, 12) : 0;
  m_lastMove = now;
  const int step = 16 + m_moveRun * 10;
  int nx = m_px + dx * step, ny = m_py + dy * step;
  const int margin = 4;
  // Pushing against the top/bottom edge scrolls the page.
  if (ny < margin || ny > m_viewH - margin)
  {
    ch_wheel w{m_px, m_py, 0, ny < margin ? 120 : -120};
    Send(CH_WHEEL, &w, sizeof(w));
  }
  m_px = std::max(margin, std::min(m_viewW - margin, nx));
  m_py = std::max(margin, std::min(m_viewH - margin, ny));
  ch_point p{m_px, m_py};
  Send(CH_MOUSE_MOVE, &p, sizeof(p));
  if (CBrowserView* view = m_view.load())
    view->MarkDirty();
}

void CBrowserSession::EditText(std::shared_ptr<CSessionLink> link, int window, bool password, std::string text)
{
  bool active = false;
  std::shared_ptr<BrowserPopup> popup;
  WithSession(link, [&](CBrowserSession& s) {
    popup = s.Popup();
    active = popup ? popup->id == window : window == 0;
  });
  if (!active)
    return;
  const PopupNativeDialog native(popup);
  if (!native)
    return;
  if (kodi::gui::dialogs::Keyboard::ShowAndGetInput(text, std::string(), true, password))
    WithSession(link, [&](CBrowserSession& s) { s.SendString(CH_TEXT, text, window); });
}

void CBrowserSession::SelectEditSoon(int window)
{
  std::thread([link = m_link, window] {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    ch_flag editOnly{1};
    WithSession(link, [&](CBrowserSession& s) {
      const auto popup = s.Popup();
      if (popup ? popup->id == window : window == 0)
        s.Send(CH_SELECT, &editOnly, sizeof(editOnly), window);
    });
  }).detach();
}

void CBrowserSession::QueryEditSoon(int window)
{
  std::thread([link = m_link, window] {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    WithSession(link, [&](CBrowserSession& s) {
      const auto popup = s.Popup();
      if ((popup ? popup->id != window : window != 0) ||
          (popup ? popup->frames : s.m_frames).WidgetOpen())
        return;
      (popup ? popup->editQuietUntil : s.m_editQuietUntil) =
          (Clock::now() + std::chrono::seconds(1)).time_since_epoch().count();
      ch_flag editOnly{1};
      s.Send(CH_SELECT, &editOnly, sizeof(editOnly), window);
    });
  }).detach();
}

// Both go out as notifications (remote pages on Kodi's WebSocket) and as
// browser window properties "edit" / "favorites" (remote pages without the
// WebSocket poll them with XBMC.GetInfoLabels).
void CBrowserSession::BroadcastEdit(bool password, bool multiline, const std::string& text, int window)
{
  // Never a password's value: every remote page connected to Kodi gets this.
  static std::atomic<int> seq{0};
  const std::string data = "{\"seq\":" + std::to_string(++seq) + ",\"password\":" + (password ? "true" : "false") +
                           ",\"window\":" + std::to_string(window) +
                           ",\"multiline\":" + (multiline ? "true" : "false") +
                           ",\"text\":" + JsonEscape(password ? std::string() : text) + "}";
  if (m_window)
    m_window->SetProperty("edit", data);
  KodiRequest("JSONRPC.NotifyAll", "{\"sender\":\"script.cefbrowser\",\"message\":\"edit\",\"data\":" + data + "}");
}

void CBrowserSession::BroadcastFavorites()
{
  std::string items;
  for (const auto& fav : LoadFavorites())
    items += std::string(items.empty() ? "" : ",") + "{\"url\":" + JsonEscape(fav.url) +
             ",\"name\":" + JsonEscape(fav.name.empty() ? UrlHost(fav.url) : fav.name) + "}";
  const std::string data = "{\"home\":" + JsonEscape(m_homepage) + ",\"items\":[" + items + "]}";
  if (m_window)
    m_window->SetProperty("favorites", data);
  KodiRequest("JSONRPC.NotifyAll", "{\"sender\":\"script.cefbrowser\",\"message\":\"favorites\",\"data\":" + data + "}");
}

void CBrowserSession::CloseDialogs()
{
  // Kodi's dialogs the browser opens (ShowMenu, keyboards, favorites, page
  // dialogs). Others (settings, Kodi's own) stay.
  static const int ours[] = {10100 /* yes/no */,  10103 /* keyboard */, 10106 /* context menu */,
                             10109 /* numeric */, 12000 /* select */,   12002 /* OK */};
  ++m_dialogEpoch;  // a loop of dialogs (EditFavorites) ends instead of reopening one
  for (int i = 0; i < 6; i++)
  {
    const int id = kodi::gui::GetCurrentWindowDialogId();
    if (std::find(std::begin(ours), std::end(ours), id) == std::end(ours))
      break;
    // Back closes (cancels) the dialog. Should the dialog be gone before
    // Kodi handles it, the browser window ignores it (OnAction).
    m_ignoreBackUntil = (Clock::now() + std::chrono::milliseconds(700)).time_since_epoch().count();
    KodiRequest("Input.ExecuteAction", "{\"action\":\"back\"}");
    for (int w = 0; w < 20 && kodi::gui::GetCurrentWindowDialogId() == id; w++)
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
}

void CBrowserSession::DialogReply(uint32_t id, bool ok, const std::vector<std::string>& s)
{
  std::string buf(sizeof(ch_dialog), '\0');
  const ch_dialog h{id, ok ? 1 : 0};
  memcpy(buf.data(), &h, sizeof(h));
  for (const auto& v : s)
  {
    buf += v;
    buf += '\0';
  }
  Send(CH_DIALOG_REPLY, buf.data(), static_cast<uint32_t>(buf.size()));
}

// Own thread: the dialogs are modal. Strings as in cefhost_protocol.h.
void CBrowserSession::PageDialog(std::shared_ptr<CSessionLink> link, std::shared_ptr<BrowserPopup> popup,
                                 uint32_t id, int kind, std::vector<std::string> s)
{
  if (popup)
  {
    // An initial HTTP auth challenge can arrive before the popup is visible.
    std::unique_lock<std::mutex> lock(popup->mutex);
    popup->shown.wait(lock, [&] { return popup->initialized || popup->closed; });
    if (popup->closed)
      return;
  }
  const PopupNativeDialog native(popup);
  if (!native)
    return;
  // Answered only if the session (and its cefhost) is still there.
  const auto DialogReply = [&link](uint32_t id, bool ok, const std::vector<std::string>& v = {}) {
    WithSession(link, [&](CBrowserSession& b) { b.DialogReply(id, ok, v); });
  };
  s.resize(4);
  using namespace kodi::gui::dialogs;
  bool canceled = false;
  switch (kind)
  {
    case CH_DLG_ALERT:
    case CH_DLG_CONFIRM:
    case CH_DLG_PROMPT:
    {
      const std::string host = UrlHost(s[0]);
      const std::string heading = host.empty() ? "The page says" : host + " says";
      if (kind == CH_DLG_ALERT)
      {
        OK::ShowAndGetInput(heading, s[1]);
        DialogReply(id, true);
      }
      else if (kind == CH_DLG_CONFIRM)
        DialogReply(id, YesNo::ShowAndGetInput(heading, s[1], canceled, "Cancel", "OK"));
      else
      {
        std::string text = s[2];
        const bool ok = Keyboard::ShowAndGetInput(text, s[1].empty() ? heading : s[1], true);
        DialogReply(id, ok, {text});
      }
      break;
    }
    case CH_DLG_BEFOREUNLOAD:
    {
      const bool reload = s[1] == "1";
      DialogReply(id, YesNo::ShowAndGetInput(reload ? "Reload this page?" : "Leave this page?",
                                             "Changes you made may not be saved.", canceled, "Stay",
                                             reload ? "Reload" : "Leave"));
      break;
    }
    case CH_DLG_AUTH:
    {
      // The site's realm is its own text: shown, but after our wording.
      std::string what = (s[2] == "1" ? "Proxy " : "") + s[0];
      if (!s[1].empty())
        what += " (" + s[1] + ")";
      std::string user, password;
      if (!Keyboard::ShowAndGetInput(user, "Sign in to " + what + ": user name", true) ||
          !Keyboard::ShowAndGetInput(password, "Sign in to " + what + ": password", true, true))
      {
        DialogReply(id, false);
        break;
      }
      DialogReply(id, true, {user, password});
      break;
    }
    case CH_DLG_FILE:
    {
      const int mode = atoi(s[0].c_str());
      const std::string heading = s[1].empty() ? (mode == CH_FILE_OPEN_FOLDER ? "Choose a folder" : "Choose a file") : s[1];
      std::string path = s[3];
      if (!IsLocalPath(path))
      {
        path = DownloadPath();
      }
      if (path.back() != '/' && path.back() != '\\')
        path += '/';
      bool ok = false;
      if (mode == CH_FILE_OPEN || mode == CH_FILE_OPEN_MULTIPLE)
        ok = FileBrowser::ShowAndGetFile("local", s[2], heading, path);
      else if (mode == CH_FILE_OPEN_FOLDER)
        ok = FileBrowser::ShowAndGetDirectory("local", heading, path);
      else
        kodi::QueueNotification(QUEUE_WARNING, "Web browser", "Saving files from this page is not supported");
      // Chromium reads the file itself: only local paths, not smb:// etc.
      if (ok && !IsLocalPath(path))
      {
        kodi::QueueNotification(QUEUE_WARNING, "Web browser", "Choose a file on this device");
        ok = false;
      }
#ifdef _WIN32
      if (ok)
        path = std::filesystem::u8path(path).make_preferred().u8string();
#else
      while (ok && path.size() > 1 && path.back() == '/')
        path.pop_back();
#endif
      DialogReply(id, ok, {path});
      break;
    }
    default:
      DialogReply(id, false);
  }
}

void CBrowserSession::ShowMenu()
{
  bool canBack, canForward;
  std::string url, title;
  {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    canBack = m_canBack;
    canForward = m_canForward;
    url = m_url;
    title = m_title;
  }
  enum
  {
    ADDRESS,
    BACK,
    FORWARD,
    RELOAD,
    FAVORITES,
    TOGGLE_FAVORITE,
    EDIT_FAVORITES,
    POINTER,
    ZOOM_IN,
    ZOOM_OUT,
    ZOOM_RESET,
    MOBILE,
    CLOSE,
    CANCEL_DOWNLOAD = 1000,
  };
  std::vector<std::pair<int, std::string>> items;
  items.emplace_back(ADDRESS, "Go to address / search...");
  if (canBack)
    items.emplace_back(BACK, "Back");
  if (canForward)
    items.emplace_back(FORWARD, "Forward");
  items.emplace_back(RELOAD, "Reload");
  const std::vector<Favorite> favs = LoadFavorites();
  if (!IsFavoritesPage(url))
    items.emplace_back(FAVORITES, "Favorites");  // the screen's first tile is the home page
  if (CanBeFavorite(url))
    items.emplace_back(TOGGLE_FAVORITE, FindFavorite(favs, url) < 0 ? "Add to favorites" : "Remove from favorites");
  if (IsFavoritesPage(url) && !favs.empty())
    items.emplace_back(EDIT_FAVORITES, "Edit favorites...");
  items.emplace_back(POINTER, m_pointerMode ? "Pointer off (arrows move focus)" : "Pointer on (arrows move pointer)");
  const int zoom = m_zoomPct;
  items.emplace_back(ZOOM_IN, "Zoom in (" + std::to_string(zoom) + "%)");
  items.emplace_back(ZOOM_OUT, "Zoom out (" + std::to_string(zoom) + "%)");
  if (m_siteCustom & CH_SITE_ZOOM)
    items.emplace_back(ZOOM_RESET, "Default zoom (" + std::to_string(m_defaultZoom) + "%)");
  items.emplace_back(MOBILE, m_mobile ? "Switch to desktop version" : "Switch to mobile version");
  std::vector<std::pair<uint32_t, std::string>> downloads;  // menu id CANCEL_DOWNLOAD + index
  {
    std::lock_guard<std::mutex> lock(m_downloadsMutex);
    for (const auto& [id, dl] : m_downloads)
    {
      char progress[32];
      if (dl.percent >= 0)
        snprintf(progress, sizeof(progress), "%d%%", dl.percent);
      else
        snprintf(progress, sizeof(progress), "%.1f MB", dl.received / 1048576.0);
      downloads.emplace_back(id, dl.name);
      items.emplace_back(CANCEL_DOWNLOAD + static_cast<int>(downloads.size()) - 1,
                         std::string("Stop download (") + progress + "): " + dl.name);
    }
  }
  items.emplace_back(CLOSE, "Close browser");

  int sel = kodi::gui::dialogs::ContextMenu::Show(IsFavoritesPage(url) ? "Favorites" : url, items);
  if (sel < 0)
    return;
  if (items[sel].first >= CANCEL_DOWNLOAD)
  {
    const auto& dl = downloads[items[sel].first - CANCEL_DOWNLOAD];
    bool canceled = false;
    if (kodi::gui::dialogs::YesNo::ShowAndGetInput("Cancel download", "Stop downloading " + dl.second + "?",
                                                   canceled, "Continue", "Stop"))
    {
      ch_flag f{static_cast<int32_t>(dl.first)};
      Send(CH_DOWNLOAD_CANCEL, &f, sizeof(f));
    }
    return;
  }
  switch (items[sel].first)
  {
    case ADDRESS:
    {
      std::string text = DisplayUrl(url);
      if (kodi::gui::dialogs::Keyboard::ShowAndGetInput(text, std::string("Address or search"), false))
        Navigate(text);
      break;
    }
    case BACK: Send(CH_BACK); break;
    case FORWARD: Send(CH_FORWARD); break;
    case RELOAD:
      if (IsFavoritesPage(url))
        ShowFavorites(std::string());  // regenerated: the list may have changed
      else
        Send(CH_RELOAD);
      break;
    case FAVORITES: ShowFavorites(url); break;
    case TOGGLE_FAVORITE: ToggleFavorite(url, title); break;
    case EDIT_FAVORITES: EditFavorites(url); break;
    case POINTER:
      m_pointerMode = !m_pointerMode;
      if (m_window)
        m_window->SetPropertyBool("pointer", m_pointerMode);
      if (m_pointerMode)
      {
        ch_point p{m_px, m_py};
        Send(CH_MOUSE_MOVE, &p, sizeof(p));
      }
      if (CBrowserView* view = m_view.load())
        view->MarkDirty();
      break;
    case ZOOM_IN: Zoom(1); break;
    case ZOOM_OUT: Zoom(-1); break;
    case ZOOM_RESET: Zoom(0); break;
    case MOBILE: ToggleMobile(); break;
    case CLOSE: Close(); break;
  }
}

void CBrowserSession::ToggleFavorite(const std::string& url, const std::string& title)
{
  std::vector<Favorite> favs = LoadFavorites();
  const int i = FindFavorite(favs, url);
  if (i >= 0)
  {
    const std::string name = favs[i].name;
    favs.erase(favs.begin() + i);
    if (SaveFavorites(favs))
    {
      kodi::QueueNotification(QUEUE_INFO, "Removed from favorites", name);
      BroadcastFavorites();
    }
    return;
  }
  std::string name = title.empty() ? UrlHost(url) : title;
  if (!kodi::gui::dialogs::Keyboard::ShowAndGetInput(name, std::string("Name of the favorite"), true))
    return;
  if (name.empty())
    name = UrlHost(url);
  favs.push_back({url, name});
  if (SaveFavorites(favs))
  {
    kodi::QueueNotification(QUEUE_INFO, "Added to favorites", name);
    BroadcastFavorites();
  }
}

void CBrowserSession::RemoteFavorite(bool add, std::string name)
{
  std::string url, title;
  {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    url = m_url;
    title = m_title;
  }
  std::vector<Favorite> favs = LoadFavorites();
  const int i = FindFavorite(favs, url);
  if (add)
  {
    if (!CanBeFavorite(url) || i >= 0)
    {
      BroadcastFavorites();  // the remote's list was out of date
      return;
    }
    if (name.empty())
      name = title.empty() ? UrlHost(url) : title;
    favs.push_back({url, name});
  }
  else
  {
    if (i < 0)
    {
      BroadcastFavorites();
      return;
    }
    name = favs[i].name;
    favs.erase(favs.begin() + i);
  }
  if (SaveFavorites(favs))
    kodi::QueueNotification(QUEUE_INFO, add ? "Added to favorites" : "Removed from favorites", name);
  BroadcastFavorites();
}

// Pick a favorite, then open, rename, re-address, move or remove it; back to
// the list until the user leaves it.
void CBrowserSession::EditFavorites(const std::string& currentUrl)
{
  using namespace kodi::gui::dialogs;
  int pick = 0;
  bool changed = false;
  std::string lastEdited;
  const int epoch = m_dialogEpoch;  // the remote closing our dialogs ends the loop
  for (;;)
  {
    if (m_dialogEpoch != epoch)
      break;
    std::vector<Favorite> favs = LoadFavorites();
    if (favs.empty())
      break;
    std::vector<std::string> names;
    for (const auto& fav : favs)
    {
      // "Name  (kodi.tv/download)": the address without its scheme, shortened.
      std::string addr = fav.url.substr(fav.url.find("://") == std::string::npos ? 0 : fav.url.find("://") + 3);
      if (!addr.empty() && addr.back() == '/')
        addr.pop_back();
      if (addr.size() > 60)
        addr = addr.substr(0, 57) + "...";
      names.push_back((fav.name.empty() ? UrlHost(fav.url) : fav.name) + "  (" + addr + ")");
    }
    pick = Select::Show("Edit favorites", names, std::min(pick, static_cast<int>(favs.size()) - 1));
    if (pick < 0)
      break;
    enum
    {
      OPEN,
      RENAME,
      ADDRESS,
      UP,
      DOWN,
      REMOVE
    };
    std::vector<std::pair<int, std::string>> items;
    items.emplace_back(OPEN, "Open");
    items.emplace_back(RENAME, "Rename...");
    items.emplace_back(ADDRESS, "Edit address...");
    if (pick > 0)
      items.emplace_back(UP, "Move up");
    if (pick + 1 < static_cast<int>(favs.size()))
      items.emplace_back(DOWN, "Move down");
    items.emplace_back(REMOVE, "Remove");
    const int sel = ContextMenu::Show(favs[pick].name, items);
    if (sel < 0)
      continue;
    Favorite& fav = favs[pick];
    switch (items[sel].first)
    {
      case OPEN:
        SendString(CH_NAVIGATE, fav.url);  // leaves the (maybe outdated) favorites screen too
        return;
      case RENAME:
      {
        std::string name = fav.name;
        if (!Keyboard::ShowAndGetInput(name, std::string("Name of the favorite"), true) || name.empty())
          continue;
        fav.name = name;
        break;
      }
      case ADDRESS:
      {
        // Typed like the address bar: a host name gets https://. Searches and
        // non-web addresses are refused.
        std::string text = fav.url;
        if (!Keyboard::ShowAndGetInput(text, std::string("Address of ") + fav.name, true))
          continue;
        bool search = false;
        const std::string url = NormalizeAddress(text, &search);
        if (url == fav.url)
          continue;
        if (search || !CanBeFavorite(url))
        {
          OK::ShowAndGetInput("Edit address", "\"" + text + "\" is not a web address (http:// or https://).");
          continue;
        }
        const int other = FindFavorite(favs, url);
        if (other >= 0)
        {
          OK::ShowAndGetInput("Edit address", url + " is already in favorites as " + favs[other].name + ".");
          continue;
        }
        fav.url = url;
        break;
      }
      case UP:
        std::swap(favs[pick], favs[pick - 1]);
        pick--;
        break;
      case DOWN:
        std::swap(favs[pick], favs[pick + 1]);
        pick++;
        break;
      case REMOVE:
      {
        bool canceled = false;
        if (!YesNo::ShowAndGetInput("Remove favorite", "Remove " + fav.name + " from favorites?", canceled,
                                    "Keep", "Remove"))
          continue;
        favs.erase(favs.begin() + pick);
        break;
      }
    }
    if (SaveFavorites(favs))
    {
      changed = true;
      if (pick < static_cast<int>(favs.size()))
        lastEdited = favs[pick].url;
    }
  }
  if (changed)
    BroadcastFavorites();
  // The favorites screen shows the old list: show the new one, focused on
  // the favorite edited last (unless the remote went elsewhere meanwhile).
  if (changed && m_dialogEpoch == epoch && IsFavoritesPage(currentUrl))
    ShowFavorites(lastEdited);
}

// Zoom steps as in Chrome. The new zoom is remembered for the current site.
void CBrowserSession::Zoom(int dir)
{
  static const int steps[] = {25, 33, 50, 67, 75, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300, 400, 500};
  const int cur = m_zoomPct;
  int pct = 0;  // default
  if (dir > 0)
  {
    pct = steps[std::size(steps) - 1];
    for (int s : steps)
      if (s > cur)
      {
        pct = s;
        break;
      }
  }
  else if (dir < 0)
  {
    pct = steps[0];
    for (int s : steps)
      if (s < cur)
        pct = s;
  }
  // Shown at once; cefhost confirms with CH_SITE.
  m_zoomPct = pct ? pct : m_defaultZoom;
  ch_zoom z{pct};
  Send(CH_ZOOM, &z, sizeof(z));
  BroadcastState();
}

// Reader thread: a download started, progressed or ended.
void CBrowserSession::OnDownload(const ch_download& d, const std::string& path)
{
#ifdef _WIN32
  const size_t slash = path.find_last_of("/\\");
#else
  const size_t slash = path.rfind('/');
#endif
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const std::string dir = slash == std::string::npos ? std::string() : path.substr(0, slash);
  {
    std::lock_guard<std::mutex> lock(m_downloadsMutex);
    const auto known = m_downloads.find(d.id);
    if (name.empty() && known != m_downloads.end())
      name = known->second.name;  // canceled: cefhost sends no path
    if (d.state == CH_DL_STARTED || d.state == CH_DL_PROGRESS)
    {
      Download& dl = m_downloads[d.id];
      dl.name = name;
      dl.percent = d.percent;
      dl.received = d.received;
    }
    else
      m_downloads.erase(d.id);
  }
  switch (d.state)
  {
    case CH_DL_STARTED:
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: download %u started: %s", d.id, path.c_str());
      kodi::QueueNotification(QUEUE_INFO, "Downloading", name);
      break;
    case CH_DL_DONE:
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: download %u done: %s", d.id, path.c_str());
#ifndef _WIN32
      if (!m_staging.empty())
      {
        // Written by the browser user in its staging directory: move it to
        // the download folder (DeliverDownload notifies).
        if (dir != m_staging)
        {
          kodi::Log(ADDON_LOG_ERROR, "cefbrowser: download %u outside the staging directory, ignored", d.id);
          break;
        }
        std::thread(DeliverDownload, m_staging, name, m_downloadDir).detach();
        break;
      }
#endif
      kodi::QueueNotification(QUEUE_INFO, "Download complete", name + " (in " + dir + ")", "", 8000);
      break;
    case CH_DL_FAILED:
      kodi::Log(ADDON_LOG_ERROR, "cefbrowser: download %u failed (reason %d): %s", d.id, d.reason, path.c_str());
      kodi::QueueNotification(QUEUE_ERROR, "Download failed", name, "", 8000);
      break;
    case CH_DL_CANCELED:
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: download %u canceled: %s", d.id, path.c_str());
      kodi::QueueNotification(QUEUE_WARNING, "Download canceled", name);
      break;
  }
}

// Desktop <-> mobile version of the current site, remembered for it.
void CBrowserSession::ToggleMobile()
{
  const bool mobile = !m_mobile;
  m_mobile = mobile;
  ch_flag f{mobile ? 1 : 0};
  Send(CH_MOBILE, &f, sizeof(f));
  BroadcastState();
}

// Real mouse, GUI thread (Kodi with raw mouse events for addon windows). Left
// and middle buttons go to the page; right button: browser menu; wheel scrolls
// under the pointer; side buttons: back / forward. All events are taken, so
// Kodi makes no mouse actions (clicks, long press menu) for this window.
bool CBrowserSession::OnMouse(int event, int button, int sx, int sy)
{
  if (m_viewW <= 0 || m_viewH <= 0)
    return false;
  const int x = std::max(0, std::min(m_viewW - 1, sx - m_viewX));
  const int y = std::max(0, std::min(m_viewH - 1, sy - m_viewY));
  if (!m_realMouse.exchange(true) && m_pointerMode)
  {
    if (CBrowserView* view = m_view.load())
      view->MarkDirty();  // remove our pointer
  }
  m_px = x;
  m_py = y;

  ch_mouse m{CH_MOUSE_MOVED, x, y, 0, m_mouseButtons};
  switch (event)
  {
    case ADDON_MOUSE_MOVE:
      Send(CH_MOUSE, &m, sizeof(m));
      if (m_playerUi != UI_PAGE && HasVideo())
        RevealPlayerUi();
      return true;
    case ADDON_MOUSE_DOWN:
    case ADDON_MOUSE_UP:
      break;
    default:
      return false;
  }
  const bool down = event == ADDON_MOUSE_DOWN;
  kodi::Log(ADDON_LOG_DEBUG, "cefbrowser: mouse %s %d at %d,%d", down ? "down" : "up", button, x, y);
  switch (button)
  {
    case ADDON_MOUSE_BUTTON_LEFT:
    case ADDON_MOUSE_BUTTON_MIDDLE:
    {
      const int bit = button == ADDON_MOUSE_BUTTON_LEFT ? 1 : 2;
      if (down == ((m_mouseButtons & bit) != 0))
        return true;  // press began outside the window, or release lost
      m_mouseButtons = down ? (m_mouseButtons | bit) : (m_mouseButtons & ~bit);
      m.type = down ? CH_MOUSE_DOWN : CH_MOUSE_UP;
      m.button = button == ADDON_MOUSE_BUTTON_LEFT ? 0 : 1;  // MBT_LEFT, MBT_MIDDLE
      m.buttons = m_mouseButtons;
      Send(CH_MOUSE, &m, sizeof(m));
      if (bit == 1 && down)
      {
        m_downX = x;
        m_downY = y;
      }
      else if (bit == 1 && std::abs(x - m_downX) <= 8 && std::abs(y - m_downY) <= 8)
      {
        // A click into a text field: offer the keyboard (as for remote clicks).
        SelectEditSoon();
      }
      return true;
    }
    case ADDON_MOUSE_BUTTON_RIGHT:
      if (!down)
        ShowMenu();
      return true;
    case ADDON_MOUSE_BUTTON_WHEEL_UP:
    case ADDON_MOUSE_BUTTON_WHEEL_DOWN:
      if (down)
      {
        ch_wheel w{x, y, 0, button == ADDON_MOUSE_BUTTON_WHEEL_UP ? 120 : -120};
        Send(CH_WHEEL, &w, sizeof(w));
      }
      return true;
    case ADDON_MOUSE_BUTTON_X1:
      if (!down)
        Send(CH_BACK);
      return true;
    case ADDON_MOUSE_BUTTON_X2:
      if (!down)
        Send(CH_FORWARD);
      return true;
    default:
      return true;
  }
}

bool CBrowserSession::OnAction(ADDON_ACTION action)
{
  if (action == ADDON_ACTION_NOOP)
    return true;  // KeepAwake's
  // Keys and remote buttons: back to our pointer in pointer mode, the remote
  // page's touchpad pointer goes away (on navigation keys only: Kodi also sends
  // the window other actions, e.g. "screenshot").
  bool navKey = false;
  switch (action)
  {
    case ADDON_ACTION_MOVE_LEFT:
    case ADDON_ACTION_MOVE_RIGHT:
    case ADDON_ACTION_MOVE_UP:
    case ADDON_ACTION_MOVE_DOWN:
    case ADDON_ACTION_SELECT_ITEM:
    case ADDON_ACTION_ENTER:
    case ADDON_ACTION_PAGE_UP:
    case ADDON_ACTION_PAGE_DOWN:
    case ADDON_ACTION_NAV_BACK:
    case ADDON_ACTION_BACKSPACE:
      navKey = true;
      break;
    default:
      break;
  }
  const bool padPointer = navKey && m_padPointer.exchange(false);
  if ((m_realMouse.exchange(false) && m_pointerMode) || padPointer)
  {
    if (CBrowserView* view = m_view.load())
      view->MarkDirty();
  }
  if (OnMediaAction(action))
    return true;
  // X11 keycodes (evdev + 8) go with the Windows VK codes for DOM code/key.
  switch (action)
  {
    case ADDON_ACTION_MOVE_LEFT:
      m_pointerMode ? MovePointer(-1, 0) : Key(0x25, 113);
      return true;
    case ADDON_ACTION_MOVE_RIGHT:
      m_pointerMode ? MovePointer(1, 0) : Key(0x27, 114);
      return true;
    case ADDON_ACTION_MOVE_UP:
      m_pointerMode ? MovePointer(0, -1) : Key(0x26, 111);
      return true;
    case ADDON_ACTION_MOVE_DOWN:
      m_pointerMode ? MovePointer(0, 1) : Key(0x28, 116);
      return true;
    case ADDON_ACTION_SELECT_ITEM:
    case ADDON_ACTION_ENTER:
      if (m_pointerMode)
      {
        ch_point p{m_px, m_py};
        Send(CH_CLICK, &p, sizeof(p));
        // A click into a text field: offer the keyboard right away.
        SelectEditSoon();
      }
      else
        Send(CH_SELECT);
      return true;
    case ADDON_ACTION_PAGE_UP:
    case ADDON_ACTION_SCROLL_UP:
    case ADDON_ACTION_CHANNEL_UP:
    case ADDON_ACTION_MOUSE_WHEEL_UP:
      Key(0x21, 112);
      return true;
    case ADDON_ACTION_PAGE_DOWN:
    case ADDON_ACTION_SCROLL_DOWN:
    case ADDON_ACTION_CHANNEL_DOWN:
    case ADDON_ACTION_MOUSE_WHEEL_DOWN:
      Key(0x22, 117);
      return true;
    case ADDON_ACTION_FIRST_PAGE:
      Key(0x24, 110);
      return true;
    case ADDON_ACTION_LAST_PAGE:
      Key(0x23, 115);
      return true;
    case ADDON_ACTION_PLAYER_PLAY:
    case ADDON_ACTION_PAUSE:
    case ADDON_ACTION_PLAYER_PLAYPAUSE:
      Key(0x4B, 45);  // no <video> in the page: 'k' (play/pause on many players)
      return true;
    case ADDON_ACTION_NAV_BACK:
    case ADDON_ACTION_BACKSPACE:
    {
      // CloseDialogs() meant it for a dialog that was gone already.
      if (Clock::now().time_since_epoch().count() < m_ignoreBackUntil)
        return true;
      bool back;
      {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        back = m_canBack;
      }
      if (back)
        Send(CH_BACK);
      else
        Close();
      return true;
    }
    case ADDON_ACTION_PREVIOUS_MENU:
      Close();
      return true;
    case ADDON_ACTION_CONTEXT_MENU:
    case ADDON_ACTION_MENU:
    case ADDON_ACTION_SHOW_INFO:
      ShowMenu();
      return true;
    case ADDON_ACTION_ZOOM_IN:
    case ADDON_ACTION_ZOOM_OUT:
      Zoom(action == ADDON_ACTION_ZOOM_IN ? 1 : -1);
      return true;
    default:
      return false;
  }
}

std::string CBrowserSession::Run(const std::string& url, bool resolved)
{
  LoadSearchEngine();
  m_homepage = kodi::addon::GetSettingString("homepage");
  if (m_homepage.empty())
    m_homepage = "https://www.youtube.com/";
  m_videoInPage = kodi::addon::GetSettingBoolean("video_in_page", true);
  m_playerUi = kodi::addon::GetSettingInt("player_ui", UI_PAGE);
  float scale = kodi::addon::GetSettingFloat("scale", 1.0f);
  m_scale = scale >= 0.5f && scale <= 3.0f ? scale : 1.0f;
  const int zoom = kodi::addon::GetSettingInt("zoom", 200);
  m_defaultZoom = zoom >= 25 && zoom <= 500 ? zoom : 200;
  m_zoomPct = m_defaultZoom;
  m_defaultMobile = kodi::addon::GetSettingInt("mobile", 0) == 1;
  m_mobile = m_defaultMobile;

  // Opened without an address: the start screen, home page or favorites.
  std::string start = resolved ? url : NormalizeAddress(url);
  if (!resolved && start == kFavoritesAddress)
    start = FavoritesPageUrl(m_homepage);
  else if (url.empty())
  {
    const int screen = kodi::addon::GetSettingInt("start_screen", START_HOME);
    const std::string last = screen == START_LAST_PAGE ? LoadLastPage() : std::string();
    start = screen == START_FAVORITES ? FavoritesPageUrl(m_homepage) : !last.empty() ? last : m_homepage;
  }
  // Test Auto's initial frame before loading the page. Starting playback
  // during the probe could leave a queued Player.Open for the host we replace.
  bool waitingForFrame = m_frameTransfer == FrameTransfer::Auto;
  if (!Spawn(waitingForFrame ? "about:blank" : start))
  {
    kodi::QueueNotification(QUEUE_ERROR, "Web browser", "Cannot start cefhost (see log)");
    return {};
  }
  m_reader = std::thread(&CBrowserSession::ReaderLoop, this);

  m_window = new CBrowserWindow(*this);
  m_window->SetProperty("url", url);
  m_window->SetPropertyBool("showbar", true);
  m_window->SetPropertyBool("kodiui", m_playerUi != UI_PAGE);
  BroadcastFavorites();  // the "favorites" window property, for remote pages without the WebSocket
  m_showBarUntil = Clock::now() + std::chrono::seconds(4);
  m_events = std::thread(&CBrowserSession::KodiEventsLoop, this);
  m_window->Show();
  const int ourWindow = kodi::gui::GetCurrentWindowId();
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: window %d shown", ourWindow);

  // Hiding the page while Kodi shows fullscreen video saves the compositing
  // CPU, but throttles the page (YouTube stops feeding the bridge): opt-in.
  const bool hideDuringVideo = kodi::addon::GetSettingBoolean("hide_during_video", false);
  bool hidden = false;
  const char* retryReason = nullptr;
#ifndef _WIN32
  const auto startupDeadline = Clock::now() + std::chrono::seconds(15);
#endif
  while (!m_closeRequested)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    if (m_closeRequested)
      break;
    const int active = kodi::gui::GetCurrentWindowId();
    // Page video plays in Kodi's fullscreen video window: keep the page alive.
    if (active != ourWindow && active != WINDOW_FULLSCREEN_VIDEO)
    {
      kodi::Log(ADDON_LOG_INFO, "cefbrowser: window %d replaced by %d, closing", ourWindow, active);
      break;
    }
#ifndef _WIN32
    if (m_frameTransfer == FrameTransfer::Auto && active == ourWindow)
    {
      if (m_dmaBufFailed)
        retryReason = "DMA-BUF import failed";
      // CEF may fall back to CPU compositing on its own. Those frames display
      // the page but bypass the Skia video holes that the SwiftShader path uses.
      else if (m_drewSoftwareFrame)
        retryReason = "CEF returned a software frame instead of DMA-BUF";
      else if (!m_frameDrawn)
      {
        const auto ready = m_browserReady.load();
        const auto deadline = ready ? Clock::time_point(Clock::duration(ready)) + std::chrono::seconds(5)
                                    : startupDeadline;
        if (!m_hostAlive)
          retryReason = "cefhost exited before producing a usable frame";
        else if (Clock::now() >= deadline)
          retryReason = "no usable browser frame at startup";
      }
      if (retryReason)
      {
        kodi::Log(ADDON_LOG_WARNING, "cefbrowser: %s; retrying in software copy mode", retryReason);
        break;
      }
      if (waitingForFrame)
      {
        if (!m_frameDrawn)
          continue;
        waitingForFrame = false;
        const std::string address = TakeQueuedNavigation();
        if (address.empty())
          SendString(CH_NAVIGATE, start);
        else
          Navigate(address);
      }
    }
#endif
    if (!m_hostAlive)
      break;
    const std::string address = TakeQueuedNavigation();
    if (!address.empty())
      Navigate(address);
    UpdatePopup(active == ourWindow);
    if (!m_popupDialog)
      CheckVideoFallback(ourWindow, active);
    const bool nowHidden = hideDuringVideo && active != ourWindow;
    if (nowHidden != hidden)
    {
      hidden = nowHidden;
      ch_flag f{hidden};
      Send(CH_HIDDEN, &f, sizeof(f));
    }
    const Clock::rep osdUntil = m_osdUntil;
    if (osdUntil && Clock::now().time_since_epoch().count() > osdUntil)
    {
      m_osdUntil = 0;
      m_window->SetPropertyBool("osd", false);
    }
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (m_showBarUntil != Clock::time_point{} && Clock::now() > m_showBarUntil)
    {
      m_showBarUntil = {};
      m_window->SetPropertyBool("showbar", false);
    }
  }

  kodi::Log(ADDON_LOG_INFO, "cefbrowser: closing session");
  if (const auto popup = Popup())
    popup->End();
  DismissPopup();
  SetPageVideo(std::string(), -1);
  // Page video in Kodi's player ends with the browser. The renderer stops it
  // when its video goes away normally, but not when the browser quits or
  // crashes, and a paused player never reads the end of the stream: it would
  // stay, paused or playing what it has buffered.
  if (m_bridgePlaying)
  {
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: stopping page video in Kodi's player");
    KodiRequest("Player.Stop", "{\"playerid\":" + std::to_string(m_bridgePlayer.load()) + "}");
  }
  m_bridgePlaying = false;
  UpdateRefreshRate();  // restore the GUI refresh rate if fullscreen had switched it
  if (kodi::gui::GetCurrentWindowId() == ourWindow)
    m_window->Close();
  Send(CH_QUIT);
#ifdef _WIN32
  m_process.Stop();
#else
  for (int i = 0; i < 30 && m_pid > 0; i++)
  {
    if (waitpid(m_pid, nullptr, WNOHANG) == m_pid)
    {
      m_pid = -1;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (m_pid > 0)
  {
    kodi::Log(ADDON_LOG_WARNING, "cefbrowser: cefhost did not exit, killing");
    kill(-m_pid, SIGKILL);
    waitpid(m_pid, nullptr, 0);
  }
#endif
  BroadcastState(false);
  m_ending = true;
  const EventSocket efd = m_eventsFd;
  if (efd != INVALID_EVENT_SOCKET)
    shutdown(efd, EVENT_SHUTDOWN);
  if (m_events.joinable())
    m_events.join();
#ifndef _WIN32
  shutdown(m_sock, SHUT_RDWR);
#endif
  if (m_reader.joinable())
    m_reader.join();
  {
    // Dialogs still open (cefhost died under them) answer nobody now.
    std::lock_guard<std::mutex> lock(m_link->mutex);
    m_link->session = nullptr;
  }
#ifndef _WIN32
  close(m_sock);
  m_sock = -1;
#endif
  {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (CBrowserView* view = m_view.exchange(nullptr))
      m_oldViews.push_back(view);
    // The window first: destroying it frees its render control, which calls
    // back into the live view (Stop). The views are then intentionally leaked
    // (a few hundred bytes per window activation): Kodi owns their controls
    // and deleting a view would call into a freed control.
    CBrowserWindow* window = m_window;
    m_window = nullptr;
    delete window;
    m_oldViews.clear();
  }
  kodi::Log(ADDON_LOG_INFO, "cefbrowser: session ended");
  if (retryReason && !m_closeRequested)
  {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return waitingForFrame || m_url.empty() ? start : m_url;
  }
  return {};
}

/* ---------------- VFS entry point ---------------- */

class CBrowserVFS : public kodi::addon::CInstanceVFS
{
public:
  explicit CBrowserVFS(const kodi::addon::IInstanceInfo& instance) : CInstanceVFS(instance) {}

  bool DirectoryExists(const kodi::addon::VFSUrl& url) override
  {
    if (url.GetHostname() != "active")
      return true;
    std::lock_guard<std::mutex> lock(g_sessionMutex);
    return g_session != nullptr;
  }

  bool GetDirectory(const kodi::addon::VFSUrl& url,
                    std::vector<kodi::vfs::CDirEntry>& entries,
                    CVFSCallbacks callbacks) override
  {
    const std::string full = url.GetURL();
    std::string target;
    const size_t p = full.find("url=");
    if (p != std::string::npos)
      target = UrlDecode(full.substr(p + 4, full.find('&', p) - (p + 4)));
    CBrowserSession* session;
    {
      std::lock_guard<std::mutex> lock(g_sessionMutex);
      if (g_session)
      {
        // Opened again (address from a remote app, Kore's "Open in Kodi
        // browser"): load it in the running browser.
        kodi::Log(ADDON_LOG_INFO, "cefbrowser: session already running");
        if (!target.empty())
          g_session->QueueNavigation(target);
        return true;
      }
      session = g_session = new CBrowserSession(BrowserFrameTransfer());
    }
    kodi::Log(ADDON_LOG_INFO, "cefbrowser: open '%s'", target.c_str());
    std::string retryUrl = session->Run(target);
    if (!retryUrl.empty())
    {
      {
        std::lock_guard<std::mutex> lock(g_sessionMutex);
        const std::string queued = session->TakeQueuedNavigation();
        delete session;
        session = g_session = new CBrowserSession(FrameTransfer::Software);
        if (!queued.empty())
          session->QueueNavigation(queued);
      }
      session->Run(retryUrl, true);
    }
    {
      std::lock_guard<std::mutex> lock(g_sessionMutex);
      delete session;
      g_session = nullptr;
    }
    return true;
  }
};

class CBrowserAddon : public kodi::addon::CAddonBase
{
public:
  ADDON_STATUS CreateInstance(const kodi::addon::IInstanceInfo& instance,
                              KODI_ADDON_INSTANCE_HDL& hdl) override
  {
    if (instance.IsType(ADDON_INSTANCE_VFS))
    {
      hdl = new CBrowserVFS(instance);
      return ADDON_STATUS_OK;
    }
    return ADDON_STATUS_NOT_IMPLEMENTED;
  }
};

} // namespace

ADDONCREATOR(CBrowserAddon)

// inputstream.cefbridge looks up this export in the same Kodi process.
// Returns the page video's duration in seconds for this socket path or pipe
// token; -1 if live or unknown, -2 if it is not the current page video.
#ifdef _WIN32
extern "C" __declspec(dllexport) double kodiweb_page_video_duration(const char* path)
#else
extern "C" __attribute__((visibility("default"))) double kodiweb_page_video_duration(const char* path)
#endif
{
  std::lock_guard<std::mutex> lock(g_pageVideoMutex);
  if (!path || !*path || g_pageVideoFile.find(path) == std::string::npos)
    return -2;
  return g_pageVideoDuration;
}

// Run this library's static destructors when Kodi dlclose()s it.
// Zig links the .so without crtbeginS.o, so nothing calls __cxa_finalize for
// our __dso_handle: the destructors registered with __cxa_atexit (globals,
// function-local statics, libc++ internals) stayed in libc's exit list and ran
// from exit() after the library was unmapped, so every Kodi stop segfaulted.
// GCC builds (the LibreELEC image) link crtbeginS.o, which does this itself;
// GCC also declares __dso_handle on its own. Calling __cxa_finalize twice
// would be harmless, so a clang build with crtbeginS.o is fine too.
#if defined(__clang__) && !defined(_WIN32)
extern "C" void __cxa_finalize(void*);
extern "C" void* __dso_handle;
__attribute__((destructor)) static void CefBrowserFinalize()
{
  __cxa_finalize(&__dso_handle);
}
#endif
