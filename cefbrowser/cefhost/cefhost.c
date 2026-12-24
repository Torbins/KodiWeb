// cefhost: headless CEF browser process driven by the Kodi addon script.cefbrowser.
//
// Started by the addon with the cefhost end of a SOCK_SEQPACKET socketpair as fd 3
// (protocol: cefhost_protocol.h). Renders one windowless browser with shared
// textures: every OnAcceleratedPaint dmabuf is passed to Kodi with SCM_RIGHTS,
// Kodi imports it as an EGLImage. Input, navigation and resize come back on the
// same socket. EOF on the socket ends the process.
//
// Env: CEFHOST_URL (start page), CEFHOST_W/CEFHOST_H (frame pixels, 1920x1080),
//      CEFHOST_SCALE (device scale factor, 1.0), CEFHOST_PROFILE (root_cache_path),
//      CEFHOST_SITES (per-site settings file), CEFHOST_ZOOM (default page zoom in
//      percent, 100), CEFHOST_MOBILE (1: mobile version of sites by default),
//      CEFHOST_DOWNLOADS (download folder, /storage/downloads),
//      CEFHOST_COMPAT_SITES (sites in compatibility mode, comma-separated).
//      Dev switches can also come from cefhost.env next to the binary (see main()).
// Chromium switches come from argv (the addon passes --ozone-platform=headless etc.).
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <uchar.h>
#include "include/cef_sandbox_win.h"
#include "win_pipe.h"
#define strncasecmp _strnicmp
#define strdup _strdup

static const wchar_t* wide_path(const char* path, wchar_t* wide, int cap) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, cap) ? wide : NULL;
}
static FILE* open_path(const char* path, const char* mode) {
  wchar_t wide[4096];
  return wide_path(path, wide, 4096) ? _wfopen(wide, *mode == 'r' ? L"r" : L"w") : NULL;
}
static int path_exists(const char* path) {
  wchar_t wide[4096];
  return wide_path(path, wide, 4096) && _waccess(wide, 0) == 0;
}
static void make_dir(const char* path) {
  wchar_t wide[4096];
  if (wide_path(path, wide, 4096)) _wmkdir(wide);
}
static void replace_path(const char* from, const char* to) {
  wchar_t a[4096], b[4096];
  if (wide_path(from, a, 4096) && wide_path(to, b, 4096))
    MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
}
static const char* host_getenv(const char* name) {
  static __declspec(thread) char values[4][CH_MAX_MSG];
  static __declspec(thread) unsigned index;
  wchar_t key[128], wide[32768];
  if (!wide_path(name, key, 128)) return NULL;
  DWORD count = GetEnvironmentVariableW(key, wide, 32768);
  if (!count || count >= 32768) return NULL;
  char* value = values[index++ % 4];
  return WideCharToMultiByte(CP_UTF8, 0, wide, -1, value, CH_MAX_MSG, NULL, NULL) ? value : NULL;
}
#define getenv host_getenv

static void monotonic_time(struct timespec* ts) {
  ULONGLONG ms = GetTickCount64();
  ts->tv_sec = (time_t)(ms / 1000);
  ts->tv_nsec = (long)(ms % 1000) * 1000000;
}
#else
#include <pthread.h>
#include <strings.h>
#include <grp.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
static void monotonic_time(struct timespec* ts) { clock_gettime(CLOCK_MONOTONIC, ts); }
static FILE* open_path(const char* path, const char* mode) { return fopen(path, mode); }
static int path_exists(const char* path) { return access(path, F_OK) == 0; }
static void make_dir(const char* path) { mkdir(path, 0755); }
static void replace_path(const char* from, const char* to) { rename(from, to); }
#endif

#include "include/cef_api_hash.h"
#include "include/capi/cef_app_capi.h"
#include "include/capi/cef_audio_handler_capi.h"
#include "include/capi/cef_browser_capi.h"
#include "include/capi/cef_client_capi.h"
#include "include/capi/cef_auth_callback_capi.h"
#include "include/capi/cef_dialog_handler_capi.h"
#include "include/capi/cef_display_handler_capi.h"
#include "include/capi/cef_jsdialog_handler_capi.h"
#include "include/capi/cef_download_handler_capi.h"
#include "include/capi/cef_download_item_capi.h"
#include "include/capi/cef_frame_capi.h"
#include "include/capi/cef_life_span_handler_capi.h"
#include "include/capi/cef_load_handler_capi.h"
#include "include/capi/cef_parser_capi.h"
#include "include/capi/cef_render_handler_capi.h"
#include "include/capi/cef_request_capi.h"
#include "include/capi/cef_request_context_capi.h"
#include "include/capi/cef_request_handler_capi.h"
#include "include/capi/cef_task_capi.h"
#include "include/capi/cef_values_capi.h"
#include "include/cef_version_info.h"

#include "cefhost_protocol.h"

#define LOG(...) do { fprintf(stderr, "[cefhost] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static int W = 1920, H = 1080;  // frame size in physical pixels
// Device scale factor: the base scale (CEFHOST_SCALE, CH_RESIZE) times the page
// zoom of the current site (see "per-site page zoom" below).
static float SCALE = 1.0f, g_base_scale = 1.0f;
static int g_zoom_pct = 100;
static cef_browser_t* g_browser;
static cef_browser_host_t* g_host;
static long n_frames, n_dropped;
static int g_shared_textures = 1;

struct view_input {
  int widget_open, text_multiline;
  int last_button, click_count, last_x, last_y;
  int64_t last_time;
};
static struct view_input g_input = {.last_button = -1};
static struct {
  cef_browser_t* browser;
  cef_browser_host_t* host;
  int id, pending, closing;
  int width, height;
  int zoom_pct, ua_mode;
  float scale;
  struct view_input input;
} g_window;
static int g_quitting;

/* ---------- socket ---------- */
#ifdef _WIN32
static HANDLE g_command_pipe, g_event_pipe;
static SRWLOCK g_event_lock = SRWLOCK_INIT;
static HANDLE g_sections[4];
#define MSG_DONTWAIT 1
#endif

static int send_view(int id, uint32_t type, const void* data, uint32_t len, const int* fds, int nfds, int flags) {
#ifdef _WIN32
  (void)fds;
  (void)nfds;
  if (flags == MSG_DONTWAIT) {
    if (!TryAcquireSRWLockExclusive(&g_event_lock)) return -1;
  } else {
    AcquireSRWLockExclusive(&g_event_lock);
  }
  const bool ok = ch_win_send(g_event_pipe, id, type, data, len);
  ReleaseSRWLockExclusive(&g_event_lock);
  return ok ? 0 : -1;
#else
  struct ch_window window = {id, type};
  struct ch_msg_header h = {id ? CH_WINDOW : type, len + (id ? sizeof window : 0)};
  struct iovec iov[] = {{&h, sizeof h}, {&window, id ? sizeof window : 0}, {(void*)data, len}};
  union {
    char buf[CMSG_SPACE(sizeof(int) * 4)];
    struct cmsghdr align;
  } u;
  struct msghdr m = {0};
  m.msg_iov = iov;
  m.msg_iovlen = len ? 3 : 2;
  if (nfds > 0) {
    m.msg_control = u.buf;
    m.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
    struct cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
    memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
  }
  ssize_t r = sendmsg(CH_FD, &m, MSG_NOSIGNAL | flags);
  return r < 0 ? -errno : 0;
#endif
}
static int send_msg(uint32_t type, const void* data, uint32_t len, const int* fds, int nfds, int flags) {
  return send_view(0, type, data, len, fds, nfds, flags);
}
static void send_str(int id, uint32_t type, const cef_string_t* s) {
  cef_string_utf8_t u = {0};
  if (s) cef_string_utf16_to_utf8(s->str, s->length, &u);
  send_view(id, type, u.str, u.str ? (uint32_t)(u.length < CH_MAX_MSG - 64 ? u.length : CH_MAX_MSG - 64) : 0,
            NULL, 0, 0);
  cef_string_utf8_clear(&u);
}

/* ---------- ref counting ---------- */
// Structs CEF passes to our callbacks carry a reference for us to release
// (older handlers here don't, a small leak).
#define RELEASE(p) ((p)->base.release(&(p)->base))

static int window_id(cef_browser_t* b) {
  return b->is_popup(b) ? b->get_identifier(b) : 0;
}
// Handlers are static singletons: no-op ref counting.
static void CEF_CALLBACK add_ref(cef_base_ref_counted_t* s) { (void)s; }
static int CEF_CALLBACK release(cef_base_ref_counted_t* s) { (void)s; return 0; }
static int CEF_CALLBACK one_ref(cef_base_ref_counted_t* s) { (void)s; return 1; }
#define INIT_BASE(o, T)                 \
  memset(&(o), 0, sizeof(o));           \
  (o).base.size = sizeof(T);            \
  (o).base.add_ref = add_ref;           \
  (o).base.release = release;           \
  (o).base.has_one_ref = one_ref;       \
  (o).base.has_at_least_one_ref = one_ref;

static void set_str(cef_string_t* s, const char* v, size_t n) { cef_string_utf8_to_utf16(v, n, s); }

// Heap task carrying one message from the socket thread to the UI thread.
typedef struct {
  cef_task_t task;
  atomic_int refs;
  uint32_t type, len;
  char data[];
} msg_task_t;
static void CEF_CALLBACK mt_add_ref(cef_base_ref_counted_t* s) { atomic_fetch_add(&((msg_task_t*)s)->refs, 1); }
static int CEF_CALLBACK mt_release(cef_base_ref_counted_t* s) {
  msg_task_t* t = (msg_task_t*)s;
  if (atomic_fetch_sub(&t->refs, 1) == 1) { free(t); return 1; }
  return 0;
}
static int CEF_CALLBACK mt_one(cef_base_ref_counted_t* s) { return atomic_load(&((msg_task_t*)s)->refs) == 1; }
static int CEF_CALLBACK mt_any(cef_base_ref_counted_t* s) { return atomic_load(&((msg_task_t*)s)->refs) >= 1; }
static void handle_msg(uint32_t type, const char* data, uint32_t len);
static void CEF_CALLBACK mt_execute(cef_task_t* t) {
  msg_task_t* m = (msg_task_t*)t;
  handle_msg(m->type, m->data, m->len);
}
static void post_msg(uint32_t type, const void* data, uint32_t len, int64_t delay_ms) {
  msg_task_t* t = calloc(1, sizeof(msg_task_t) + len + 1);
  t->task.base.size = sizeof(cef_task_t);
  t->task.base.add_ref = mt_add_ref;
  t->task.base.release = mt_release;
  t->task.base.has_one_ref = mt_one;
  t->task.base.has_at_least_one_ref = mt_any;
  t->task.execute = mt_execute;
  t->type = type;
  t->len = len;
  if (len) memcpy(t->data, data, len);
  mt_add_ref(&t->task.base);  // reference handed to CEF
  if (delay_ms > 0)
    cef_post_delayed_task(TID_UI, &t->task, delay_ms);
  else
    cef_post_task(TID_UI, &t->task);
}

/* ---------- input helpers ---------- */
static void key_press(cef_browser_host_t* host, int vk, int native, int mods) {
  cef_key_event_t e;
  memset(&e, 0, sizeof e);
  e.size = sizeof e;
  e.windows_key_code = vk;
#ifdef _WIN32
  UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
  e.native_key_code = 1 | ((scan & 0xff) << 16) | ((scan & 0xff00) ? (1 << 24) : 0);
#else
  e.native_key_code = native;
#endif
  e.modifiers = (uint32_t)mods;
  e.type = KEYEVENT_RAWKEYDOWN;
  host->send_key_event(host, &e);
  // Enter and Space need a CHAR event (implicit form submission, button activation).
  if (vk == 0x0D || vk == 0x20) {
    e.type = KEYEVENT_CHAR;
    e.character = e.unmodified_character = (char16_t)vk;
    host->send_key_event(host, &e);
  }
  e.type = KEYEVENT_KEYUP;
#ifdef _WIN32
  e.native_key_code |= (int)0xc0000000;
#endif
  host->send_key_event(host, &e);
}

static void run_js(cef_browser_t* browser, const char* js) {
  cef_frame_t* f = browser->get_focused_frame(browser);
  if (!f) f = browser->get_main_frame(browser);
  if (!f) return;
  cef_string_t c = {0}, u = {0};
  set_str(&c, js, strlen(js));
  set_str(&u, "kodi://cefhost", 14);
  f->execute_java_script(f, &c, &u, 0);
  cef_string_clear(&c);
  cef_string_clear(&u);
  RELEASE(f);
}

// Focused editable element (following open shadow roots). Reports back through
// console.log with the \x01kodi: prefix: "E<password><multiline><value>" or "enter".
static const char JS_FOCUSED[] =
    "function __kodiFocused(){var e=document.activeElement;"
    "while(e&&e.shadowRoot&&e.shadowRoot.activeElement)e=e.shadowRoot.activeElement;return e;}";
static const char JS_SELECT[] =
    "(function(q){var e=__kodiFocused(),t=e&&e.tagName,y=((e&&e.type)||'').toLowerCase();"
    "var ed=e&&(t=='TEXTAREA'||(t=='INPUT'&&!/^(button|submit|reset|checkbox|radio|file|image|range|color|hidden)$/.test(y))"
    "||e.isContentEditable);"
    "var pick=!q&&t=='SELECT'&&!e.multiple&&e.size<=1;"  // after a click it is open already
    "console.log('\\x01kodi:'+(ed?'E'+(y=='password'?1:0)+(t=='TEXTAREA'||e.isContentEditable?1:0)"
    "+(e.isContentEditable?e.innerText:e.value):pick?'pick':(q?'none':'enter')));})";

static void js_append_string(char* out, size_t cap, const char* s, uint32_t n) {
  size_t o = strlen(out);
  out[o++] = '"';
  for (uint32_t i = 0; i < n && o + 8 < cap; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
    else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
    else out[o++] = (char)c;
  }
  out[o++] = '"';
  out[o] = 0;
}

static int g_video_hole;  // KODI_VIDEO_HOLE: transparent page, video rect reporting
// Video rect from viz (cef-patches/apply_video_geometry.py): the GPU process
// sends the output geometry of the video holes to this datagram socket. Once a
// report has come, the JS agent's rect is only logged for comparison.
// CEFHOST_GEOMETRY=js keeps the JS rect.
static int g_geom_fd = -1;
static int g_viz_geom;

// Media agent, in every frame: tracks the "main" video of the frame and of its
// child frames: the playing <video> (Kodi plays one at a time, see
// kodi_video_switch.cc), else the largest one with media.
// The top frame reports on change
//   its viewport rect (CSS px): "\x01kodi:R<x> <y> <w> <h>" or "\x01kodi:Rnone"
//   its state: "\x01kodi:M<paused><ended><fullscreen> <time> <duration>" or "\x01kodi:M"
// A child frame posts the same to its parent ({__kodiR: [x,y,w,h] | null,
// __kodiM}), again on change and every second (the parent's agent may start
// later). The parent adds the <iframe>'s content box offset, so embedded
// players (cross-origin iframes) work like videos of the top page.
// Videos and iframes in open shadow roots count too (players built as web
// components, e.g. uaserials.com's <player-control>).
// (Player backgrounds below the video need no help: viz clears every layer
// below a video hole, see cef-patches/apply_video_hole.py.)
// window.__kodiMedia.cmd(op, arg) controls the main video (see CH_MEDIA); a
// video in a child frame gets the command by postMessage ({__kodiCmd, a}).
// Fullscreen of such a video is fullscreen of its <iframe>: only the top frame
// has the user activation. The k* ops come from Kodi's player and are ignored
// for 1.5 s after the page changed state itself: they are then the echo of the
// page's own command.
static const char JS_MEDIA[] =
    "(function(){if(window.__kodiMedia)return;var top=window.top===window,"
    "lastR='',lastM='',lastPost=0,cur=null,curKid=null,bound=null,localAt=0,kids=[],roots=[document],rootsAt=0;"
    // Players in web components keep their <video> or <iframe> in a shadow root.
    "function scan(){var r=[document];for(var i=0;i<r.length;i++)r[i].querySelectorAll('*').forEach(function(e){"
    "if(e.shadowRoot)r.push(e.shadowRoot);});roots=r;rootsAt=Date.now();}"
    "function all(sel){if(Date.now()-rootsAt>1000)scan();var l=[];roots.forEach(function(r){"
    "l.push.apply(l,r.querySelectorAll(sel));});return l;}"
    "function out(r,q){return q.left<r.left-4||q.top<r.top-4||q.right>r.right+4||q.bottom>r.bottom+4;}"
    // Player box: the outermost ancestor of the video's size (holds the player's UI).
    "function box(v){var r=v.getBoundingClientRect(),b=v,p=v.parentElement;"
    "while(p&&p!==document.body&&p!==document.documentElement){if(out(r,p.getBoundingClientRect()))break;"
    "b=p;p=p.parentElement;}return b;}"
    // The player's own fullscreen button: players lay out their video and UI for
    // fullscreen only in their own fullscreen path (YouTube resizes the <video>).
    "function fsButton(v){var l=box(v).querySelectorAll('button,[role=button]');for(var i=0;i<l.length;i++){"
    "var e=l[i],s=(e.getAttribute('aria-label')||'')+' '+(e.title||'')+' '+"
    "(e.getAttribute('data-title-no-tooltip')||'')+' '+(typeof e.className=='string'?e.className:'');"
    "if(/full.?screen/i.test(s))return e;}return null;}"
    "function frameEl(w){var l=all('iframe,frame');"
    "for(var i=0;i<l.length;i++)if(l[i].contentWindow===w)return l[i];return null;}"
    "document.addEventListener('fullscreenchange',function(){window.dispatchEvent(new Event('resize'));});"
    "window.addEventListener('message',function(e){var d=e.data;if(!d||typeof d!='object')return;"
    "if('__kodiR' in d){var k=null;for(var i=0;i<kids.length;i++)if(kids[i].w===e.source)k=kids[i];"
    "if(!k){k={w:e.source};kids.push(k);}k.r=d.__kodiR;k.m=String(d.__kodiM||'M');}"
    "else if(d.__kodiCmd&&e.source===window.parent)window.__kodiMedia.cmd(String(d.__kodiCmd),+d.a||0);});"
    "function mark(){localAt=Date.now();}"
    "function bind(v){if(bound===v)return;bound=v;['play','pause','seeking'].forEach(function(e){"
    "v.addEventListener(e,mark);});}"
    "function tick(){var b=null,ba=0,bv=null,bk=null;all('video').forEach(function(v){"
    // Score: area, plus 1e9 while playing.
    "if(v.readyState<1)return;var r=v.getBoundingClientRect(),a=r.width*r.height+(v.paused?0:1e9);"
    "if(a>ba){b=r;ba=a;bv=v;}});"
    "kids=kids.filter(function(k){var f=frameEl(k.w);if(!f)return false;if(!k.r)return true;"
    "var fr=f.getBoundingClientRect(),cs=getComputedStyle(f),"
    "x=fr.left+f.clientLeft+parseFloat(cs.paddingLeft),y=fr.top+f.clientTop+parseFloat(cs.paddingTop),"
    "w=k.r[2],h=k.r[3],ka=w*h+(k.m[1]=='0'?1e9:0);if(ka>ba){ba=ka;bv=null;bk=k;"
    "b={left:x+k.r[0],top:y+k.r[1],width:w,height:h,right:x+k.r[0]+w,bottom:y+k.r[1]+h};k.f=f;}return true;});"
    "cur=bv;curKid=bk;if(bv)bind(bv);"
    "var s=b?[b.left,b.top,b.width,b.height].map(Math.round).join(' '):'none';"
    "var fs=document.fullscreenElement?1:0,m=bv?'M'+(bv.paused?1:0)+(bv.ended?1:0)+fs+' '+"
    "Math.floor(bv.currentTime)+' '+(isFinite(bv.duration)?Math.floor(bv.duration):-1):"
    "bk&&bk.m.length>4?'M'+bk.m[1]+bk.m[2]+(fs||bk.m[3]=='1'?1:0)+bk.m.slice(4):'M';"
    "if(top){if(s!==lastR)console.log('\x01kodi:R'+s);if(m!==lastM)console.log('\x01kodi:'+m);}"
    "else if(s!==lastR||m!==lastM||Date.now()-lastPost>1000){lastPost=Date.now();"
    "window.parent.postMessage({__kodiR:b?[b.left,b.top,b.width,b.height]:null,__kodiM:m},'*');}"
    "lastR=s;lastM=m;requestAnimationFrame(tick);}"
    "window.__kodiMedia={cmd:function(op,a){var v=cur;"
    "if(op=='fs'){var fb=v&&fsButton(v);if(fb)fb.click();"
    "else if(document.fullscreenElement)document.exitFullscreen();else if(v)box(v).requestFullscreen();"
    "else if(curKid&&curKid.f)curKid.f.requestFullscreen();return;}"
    "if(!v&&curKid){curKid.w.postMessage({__kodiCmd:op,a:a},'*');if(op!='exitfs')return;}"
    "if(op=='exitfs'){if(document.fullscreenElement)document.exitFullscreen();return;}"
    "if(!v)return;"
    "if(op[0]=='k'){if(Date.now()-localAt<1500)return;"
    "if(op=='kseek'){if(Math.abs(v.currentTime-a)>1.5)v.currentTime=a;return;}op=op=='kplay'?'play':'pause';}"
    "if(op=='toggle')op=v.paused||v.ended?'play':'pause';"
    "if(op=='play'){var p=v.play();if(p&&p.catch)p.catch(function(){});}"
    "else if(op=='pause')v.pause();"
    "else if(op=='seek')v.currentTime=Math.max(0,Math.min(v.currentTime+a,"
    "isFinite(v.duration)?v.duration-0.5:v.currentTime+a));"
    "else if(op=='seekto')v.currentTime=a;}};"
    "requestAnimationFrame(tick);})()";

// Main video rect in CSS px (for CH_MEDIA_WAKE), UI thread.
static float g_vx, g_vy, g_vw, g_vh;

// Dictionary helpers for DevTools method parameters.
static void dict_str(cef_dictionary_value_t* d, const char* key, const char* val) {
  cef_string_t k = {0}, v = {0};
  set_str(&k, key, strlen(key));
  set_str(&v, val, strlen(val));
  d->set_string(d, &k, &v);
  cef_string_clear(&k);
  cef_string_clear(&v);
}
static void dict_bool(cef_dictionary_value_t* d, const char* key, int val) {
  cef_string_t k = {0};
  set_str(&k, key, strlen(key));
  d->set_bool(d, &k, val);
  cef_string_clear(&k);
}
// Runs a DevTools protocol method; takes the reference to `params`. Methods
// handled in the browser process (Emulation.*) take effect before this returns.
static void devtools_call(cef_browser_host_t* host, const char* method, cef_dictionary_value_t* params) {
  static int msg_id;
  cef_string_t m = {0};
  set_str(&m, method, strlen(method));
  host->execute_dev_tools_method(host, ++msg_id, &m, params);
  cef_string_clear(&m);
}

// Runs `expr` in the main frame as if the user did it (user activation, which
// requestFullscreen() and some players' play() need): DevTools Runtime.evaluate.
static void run_js_gesture(cef_browser_host_t* host, const char* expr) {
  if (!host) return;
  cef_dictionary_value_t* p = cef_dictionary_value_create();
  dict_str(p, "expression", expr);
  dict_bool(p, "userGesture", 1);
  devtools_call(host, "Runtime.evaluate", p);
}

/* ---------- per-site page zoom, mobile version, compatibility mode ---------- */
// The user's choices per site (see struct ch_site), kept in CEFHOST_SITES as
// "<site> <zoom percent, 0: default> <mobile 1/0, -1: default>" lines.
// The mobile version is a mobile user agent (DevTools Emulation, so it covers
// navigator.userAgent and client hints too), switched in OnBeforeBrowse of each
// main frame navigation, before its request is made.
// Compatibility mode, for sites that break with the media bridge or with our
// user agent token: the browser addon's list (CEFHOST_COMPAT_SITES). Such a
// site gets Chromium's own user agent (switched like the mobile version), and
// libcef's media bridge (--kodi-compat-sites) leaves its media and codecs to
// Chromium.
// The page zoom is a device scale factor, not Chromium's zoom level: also set in
// OnBeforeBrowse, so the new page starts at its zoom (Chromium would apply a
// zoom level for a new host only after the page committed: first layout and
// scripts at 100%). Chromium's own zoom levels are kept at 0.
#define MAX_SITES 1024
struct site { char key[128]; int zoom; int mobile; };
static struct site g_sites[MAX_SITES];
static int g_nsites;
static char g_sites_path[1024];
static int g_default_zoom = 100, g_default_mobile;
enum { UA_MOBILE = 1, UA_PLAIN = 2 };  // user agent modes (bits), 0: desktop with our token
static int g_ua_mode = -1;  // user agent in effect: -1 not set yet (desktop)
static char g_cur_site[128];  // site of the committed main frame page
static char* g_restart_url;   // navigation cancelled to start again (version switch), until it does

static int clamp_zoom(int pct) { return pct < 25 ? 25 : pct > 500 ? 500 : pct; }

// Host of `url` (lower case, no port), empty for URLs without one.
static void url_host(const char* url, char* host, size_t cap) {
  host[0] = 0;
  const char* p = strstr(url, "://");
  if (!p || cap < 2) return;
  p += 3;
  size_t n = strcspn(p, "/?#");
  const char* at = memchr(p, '@', n);
  if (at) { n -= (size_t)(at + 1 - p); p = at + 1; }
  if (n >= cap) n = cap - 1;
  memcpy(host, p, n);
  host[n] = 0;
  char* colon = host[0] == '[' ? strchr(host, ']') : host;  // [IPv6]:port
  if (colon && (colon = strchr(colon, ':'))) *colon = 0;
  for (char* c = host; *c; c++) *c = (char)tolower((unsigned char)*c);
  size_t l = strlen(host);
  if (l && host[l - 1] == '.') host[l - 1] = 0;
}

// Registrable domain of the URL's host, without a public suffix list: the last
// two labels, three under a country code with a generic second level (co.uk,
// com.ua). IP addresses and single-label hosts as they are.
static void site_key(const char* url, char* out, size_t cap) {
  char host[256];
  url_host(url, host, sizeof host);
  out[0] = 0;
  if (!host[0]) return;
  const char* dot[3] = {NULL, NULL, NULL};
  int nd = 0;
  for (const char* q = host + strlen(host); q > host && nd < 3;)
    if (*--q == '.') dot[nd++] = q;
  const char* start = host;
  if (host[0] != '[' && strspn(host, "0123456789.") != strlen(host) && nd >= 2) {
    start = dot[1] + 1;
    static const char* sld[] = {"co", "com", "net", "org", "gov", "edu", "ac", "or", "ne", "go", "gv", "in", "ltd", "plc", "kiev", NULL};
    const size_t tld = strlen(dot[0] + 1), sl = (size_t)(dot[0] - start);
    if (tld == 2)
      for (int i = 0; sld[i]; i++)
        if (strlen(sld[i]) == sl && memcmp(start, sld[i], sl) == 0) {
          start = nd >= 3 ? dot[2] + 1 : host;
          break;
        }
  }
  snprintf(out, cap, "%s", start);
}

static struct site* site_find(const char* key, int create) {
  if (!key[0]) return NULL;
  for (int i = 0; i < g_nsites; i++)
    if (strcmp(g_sites[i].key, key) == 0) return &g_sites[i];
  if (!create) return NULL;
  if (g_nsites == MAX_SITES) memmove(g_sites, g_sites + 1, sizeof g_sites[0] * --g_nsites);  // forget the oldest
  struct site* s = &g_sites[g_nsites++];
  snprintf(s->key, sizeof s->key, "%s", key);
  s->zoom = 0;
  s->mobile = -1;
  return s;
}
static int site_zoom(const char* key) {
  const struct site* s = site_find(key, 0);
  return s && s->zoom > 0 ? s->zoom : g_default_zoom;
}
static int site_mobile(const char* key) {
  const struct site* s = site_find(key, 0);
  return s && s->mobile >= 0 ? s->mobile : g_default_mobile;
}
#define MAX_COMPAT_SITES 64
static char g_compat[MAX_COMPAT_SITES][128];  // site keys in compatibility mode
static int g_ncompat;
static char g_compat_list[MAX_COMPAT_SITES * 128];  // the same, comma-separated
// CEFHOST_COMPAT_SITES: hosts or URLs, separated by commas, spaces or
// semicolons; each becomes its site key (www.netflix.com: netflix.com).
static void compat_load(const char* list) {
  char tok[512], url[600], key[128];
  while (list && *list && g_ncompat < MAX_COMPAT_SITES) {
    list += strspn(list, ", ;\t\r\n");
    size_t n = strcspn(list, ", ;\t\r\n");
    if (n && n < sizeof tok) {
      memcpy(tok, list, n);
      tok[n] = 0;
      snprintf(url, sizeof url, "%s%s", strstr(tok, "://") ? "" : "https://", tok);
      site_key(url, key, sizeof key);
      if (key[0]) {
        snprintf(g_compat[g_ncompat++], sizeof g_compat[0], "%s", key);
        if (g_compat_list[0]) strcat(g_compat_list, ",");
        strcat(g_compat_list, key);
      }
    }
    list += n;
  }
  if (g_ncompat) LOG("compatibility mode: %s", g_compat_list);
}
static int site_compat(const char* key) {
  for (int i = 0; key[0] && i < g_ncompat; i++)
    if (strcmp(g_compat[i], key) == 0) return 1;
  return 0;
}
// User agent mode of a site (UA_*).
static int site_ua(const char* key) {
  return (site_mobile(key) ? UA_MOBILE : 0) | (site_compat(key) ? UA_PLAIN : 0);
}

static void sites_load(void) {
  FILE* f = g_sites_path[0] ? open_path(g_sites_path, "r") : NULL;
  if (!f) return;
  char line[256], key[128];
  int zoom, mobile;
  while (fgets(line, sizeof line, f) && g_nsites < MAX_SITES)
    if (line[0] != '#' && sscanf(line, "%127s %d %d", key, &zoom, &mobile) == 3) {
      struct site* s = site_find(key, 1);
      s->zoom = zoom > 0 ? clamp_zoom(zoom) : 0;
      s->mobile = mobile < 0 ? -1 : mobile != 0;
    }
  fclose(f);
  LOG("%d site settings from %s", g_nsites, g_sites_path);
}

static void sites_save(void) {
  if (!g_sites_path[0]) return;
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s.tmp", g_sites_path);
  FILE* f = open_path(tmp, "w");
  if (!f) { LOG("cannot write %s: %s", tmp, strerror(errno)); return; }
  fputs("# KodiWeb per-site settings: <site> <zoom percent, 0: default> <mobile 1/0, -1: default>\n", f);
  for (int i = 0; i < g_nsites; i++)
    if (g_sites[i].zoom > 0 || g_sites[i].mobile >= 0)
      fprintf(f, "%s %d %d\n", g_sites[i].key, g_sites[i].zoom, g_sites[i].mobile);
  if (fclose(f) == 0) replace_path(tmp, g_sites_path);
}

// Product token in our user agents, after Chrome's. The image build passes the
// package version (libreelec/packages/kodiweb/package.mk).
#ifndef KODIWEB_VERSION
#define KODIWEB_VERSION "0.1.0"
#endif
#define KODIWEB_UA_TOKEN "KodiWeb/" KODIWEB_VERSION

// The user agent of a mode (UA_* bits).
// Desktop: no override (the default is cef_settings_t.user_agent_product, set
// in main(): Chromium's own with our token after Chrome's).
// Mobile: an Android phone's Chrome of our version.
// Plain (compatibility mode): without our token, for sites that refuse an
// unknown browser (Netflix). Desktop plain is Chromium's own Linux user agent.
// The client hints stay consistent: the metadata fields not given here
// (brands, full versions, bitness, form factors) keep Chromium's values.
static void set_user_agent(cef_browser_host_t* host, int mode) {
  const int mobile = mode & UA_MOBILE, plain = mode & UA_PLAIN;
  const char* token = plain ? "" : KODIWEB_UA_TOKEN " ";
  cef_dictionary_value_t* p = cef_dictionary_value_create();
  if (mode) {
    char ua[256];
    if (mobile)
      snprintf(ua, sizeof ua,
               "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/%d.0.0.0 "
               "%sMobile Safari/537.36",
               cef_version_info(4), token);  // CHROME_VERSION_MAJOR
    else
      snprintf(ua, sizeof ua,
               "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/%d.0.0.0 "
               "Safari/537.36",
               cef_version_info(4));
    dict_str(p, "userAgent", ua);
    cef_dictionary_value_t* md = cef_dictionary_value_create();
    dict_str(md, "platform", mobile ? "Android" : "Linux");
    dict_str(md, "platformVersion", mobile ? "10.0.0" : "");  // Linux Chrome reports none
    dict_str(md, "architecture", mobile ? "" : "x86");
    dict_str(md, "model", mobile ? "K" : "");
    dict_bool(md, "mobile", mobile != 0);
    cef_string_t k = {0};
    set_str(&k, "userAgentMetadata", 17);
    p->set_dictionary(p, &k, md);  // takes the reference to md
    cef_string_clear(&k);
  } else {
    dict_str(p, "userAgent", "");  // empty: back to Chromium's own
  }
  devtools_call(host, "Emulation.setUserAgentOverride", p);
  LOG("%s%s user agent", mobile ? "mobile" : "desktop", plain ? " plain" : "");
}

static void apply_user_agent(cef_browser_host_t* host, int mode) {
  if (!host) return;
  if (mode != (g_ua_mode < 0 ? 0 : g_ua_mode)) set_user_agent(host, mode);
  g_ua_mode = mode;
}

static void reset_native_zoom(cef_browser_host_t* host) {
  // Zoom levels Chromium remembers per host (from older versions, Ctrl+wheel).
  if (host && fabs(host->get_zoom_level(host)) > 0.001) host->set_zoom_level(host, 0);
}

static void apply_zoom(cef_browser_host_t* host, int pct) {
  if (pct != g_zoom_pct) {
    g_zoom_pct = pct;
    SCALE = g_base_scale * (float)pct / 100.0f;
    LOG("page zoom %d%%: scale %.2f", pct, SCALE);
    if (host) {
      host->notify_screen_info_changed(host);
      host->was_resized(host);
    }
  }
  reset_native_zoom(host);
}

static void send_site(void) {
  struct {
    struct ch_site s;
    char key[128];
  } m;
  const struct site* s = site_find(g_cur_site, 0);
  m.s.zoom = site_zoom(g_cur_site);
  m.s.mobile = site_mobile(g_cur_site);
  m.s.custom = (s && s->zoom > 0 ? CH_SITE_ZOOM : 0) | (s && s->mobile >= 0 ? CH_SITE_MOBILE : 0);
  size_t n = strlen(g_cur_site);
  memcpy(m.key, g_cur_site, n);
  send_msg(CH_SITE, &m, (uint32_t)(sizeof m.s + n), NULL, 0, 0);
}

// A main frame page committed (also same-document navigations).
static void site_commit(const char* url) {
  site_key(url, g_cur_site, sizeof g_cur_site);
  apply_zoom(g_host, site_zoom(g_cur_site));
  apply_user_agent(g_host, site_ua(g_cur_site));  // e.g. pages from the back/forward cache
  send_site();
}

// The desktop page of a mobile host: without its "m" / "mobile" / "touch" label
// (m.youtube.com, en.m.wikipedia.org); NULL when the host has none.
static char* desktop_url(const char* url) {
  const char* p = strstr(url, "://");
  if (!p) return NULL;
  p += 3;
  const size_t hn = strcspn(p, "/?#:@");
  static const char* labels[] = {"m.", "mobile.", "touch.", NULL};
  for (const char* l = p; l < p + hn; l = (const char*)memchr(l, '.', (size_t)(p + hn - l)) + 1) {
    for (int i = 0; labels[i]; i++) {
      const size_t ln = strlen(labels[i]);
      // Not the registrable domain itself (m.example would be a site of its own).
      if ((size_t)(p + hn - l) > ln && strncasecmp(l, labels[i], ln) == 0 && memchr(l + ln, '.', (size_t)(p + hn - l - ln))) {
        char* out = malloc(strlen(url) + 1);
        const size_t pre = (size_t)(l - url);
        memcpy(out, url, pre);
        strcpy(out + pre, l + ln);
        return out;
      }
    }
    if (!memchr(l, '.', (size_t)(p + hn - l))) break;
  }
  return NULL;
}

// The user switched the current site's version: remember it, switch the user
// agent and load the page again in that version.
static void set_site_mobile(int value) {
  struct site* s = site_find(g_cur_site, 1);
  if (s) {
    s->mobile = value < 0 ? -1 : value != 0;
    sites_save();
  }
  const int mobile = s ? site_mobile(g_cur_site) : value < 0 ? g_default_mobile : value != 0;
  apply_user_agent(g_host, (mobile ? UA_MOBILE : 0) | (site_compat(g_cur_site) ? UA_PLAIN : 0));
  send_site();
  cef_frame_t* f = g_browser->get_main_frame(g_browser);
  cef_string_userfree_t u = f ? f->get_url(f) : NULL;
  char* desktop = NULL;
  if (u) {
    cef_string_utf8_t u8 = {0};
    cef_string_utf16_to_utf8(u->str, u->length, &u8);
    if (!mobile && u8.str) desktop = desktop_url(u8.str);
    cef_string_utf8_clear(&u8);
    cef_string_userfree_free(u);
  }
  if (desktop) {
    LOG("desktop version: %s", desktop);
    cef_string_t d = {0};
    set_str(&d, desktop, strlen(desktop));
    f->load_url(f, &d);
    cef_string_clear(&d);
    free(desktop);
  } else {
    // Bypass the cache: responses need not vary by user agent.
    g_browser->reload_ignore_cache(g_browser);
  }
}

static void set_site_zoom(int percent) {
  struct site* s = site_find(g_cur_site, 1);
  if (s) {
    s->zoom = percent > 0 ? clamp_zoom(percent) : 0;
    sites_save();
  }
  apply_zoom(g_host, s ? site_zoom(g_cur_site) : percent > 0 ? clamp_zoom(percent) : g_default_zoom);
  send_site();
}

static void media_cmd(const struct ch_media_cmd* c) {
  static const char* ops[] = {NULL,     "toggle", "play", "pause",  "seek", "seekto",
                              "fs",     "exitfs", NULL,   "kpause", "kplay", "kseek"};
  if (c->op == CH_MEDIA_WAKE) {
    // Real pointer moves over the player: sites show their controls on mousemove.
    static int alt;
    if (g_vw <= 0 || g_vh <= 0) return;
    cef_mouse_event_t e = {(int)(g_vx + g_vw / 2) + (alt ^= 1), (int)(g_vy + g_vh / 2), 0};
    g_host->send_mouse_move_event(g_host, &e, 0);
    return;
  }
  if (c->op < 1 || c->op >= (int)(sizeof ops / sizeof *ops) || !ops[c->op]) return;
  char js[256];
  snprintf(js, sizeof js, "window.__kodiMedia&&window.__kodiMedia.cmd('%s',%.3f)", ops[c->op], c->arg);
  run_js_gesture(g_host, js);
}

// Real mouse: button state flags on every event, click count for double and
// triple clicks (same button, within 500 ms and 4 CSS px of the last press).
static void send_mouse_input(cef_browser_host_t* host, struct view_input* input, float scale, const struct ch_mouse* m) {
  cef_mouse_event_t e = {(int)(m->x / scale), (int)(m->y / scale), 0};
  if (m->buttons & 1) e.modifiers |= EVENTFLAG_LEFT_MOUSE_BUTTON;
  if (m->buttons & 2) e.modifiers |= EVENTFLAG_MIDDLE_MOUSE_BUTTON;
  if (m->buttons & 4) e.modifiers |= EVENTFLAG_RIGHT_MOUSE_BUTTON;
  if (m->type == CH_MOUSE_MOVED || m->type == CH_MOUSE_LEAVE) {
    host->send_mouse_move_event(host, &e, m->type == CH_MOUSE_LEAVE);
    return;
  }
  if (m->button < MBT_LEFT || m->button > MBT_RIGHT) return;
  if (m->type == CH_MOUSE_DOWN) {
    struct timespec ts;
    monotonic_time(&ts);
    const int64_t now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (m->button == input->last_button && now - input->last_time < 500 &&
        abs(e.x - input->last_x) <= 4 && abs(e.y - input->last_y) <= 4)
      input->click_count = input->click_count < 3 ? input->click_count + 1 : 1;
    else
      input->click_count = 1;
    input->last_button = m->button;
    input->last_time = now;
    input->last_x = e.x;
    input->last_y = e.y;
    host->set_focus(host, 1);
    host->send_mouse_click_event(host, &e, (cef_mouse_button_type_t)m->button, 0, input->click_count);
  } else if (m->type == CH_MOUSE_UP) {
    host->send_mouse_click_event(host, &e, (cef_mouse_button_type_t)m->button, 1,
                                 m->button == input->last_button ? input->click_count : 1);
  }
}

/* ---------- video geometry from viz ---------- */
#define CH_INT_GEOMETRY 0x7001        // internal: socket thread -> UI thread
#define CH_INT_GEOMETRY_FLUSH 0x7002  // internal: send a held rect without a frame
#define MAX_HOLES 8

// Video holes of each display (OSR popups have their own) by overlay plane id.
// A display without holes, or a destroyed one, reports an empty set.
struct hole { char id[40]; float x, y, w, h, area; };
static struct { uint64_t renderer; int n; struct hole h[MAX_HOLES]; } g_geom[4];
// Plane id of the video Kodi plays (CH_VIDEO_PLANE): only that hole is placed.
// Empty (unknown, e.g. an older libcef): the hole with the largest visible part.
static char g_plane[40];
// The rect is computed when viz starts drawing a frame and reaches Kodi before
// that frame does: hold it until the next frame is sent (at most 50 ms).
static struct ch_rect g_rect_held, g_rect_sent = {-1, -1, -1, -1, -1};
static int g_rect_dirty, g_log_geom;
static uint32_t g_rect_seq;  // ties a CH_INT_GEOMETRY_FLUSH to the rect it was posted for
static struct timespec g_rect_at;
static int kround(float v) { return (int)(v < 0 ? v - 0.5f : v + 0.5f); }
static double ms_since(const struct timespec* t) {
  struct timespec n;
  monotonic_time(&n);
  return (n.tv_sec - t->tv_sec) * 1e3 + (n.tv_nsec - t->tv_nsec) / 1e6;
}

static void geometry_flush(const char* why) {
  if (!g_rect_dirty) return;
  g_rect_dirty = 0;
  if (memcmp(&g_rect_held, &g_rect_sent, sizeof g_rect_held) == 0) return;
  g_rect_sent = g_rect_held;
  if (g_log_geom)
    LOG("viz rect %d %d %d %d (%s, held %.1f ms)", g_rect_sent.x, g_rect_sent.y, g_rect_sent.w, g_rect_sent.h, why,
        ms_since(&g_rect_at));
  send_msg(CH_VIDEO_RECT, &g_rect_sent, sizeof g_rect_sent, NULL, 0, 0);
}

static void geometry_select(void) {
  const struct hole* best = NULL;
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < g_geom[i].n; j++) {
      const struct hole* h = &g_geom[i].h[j];
      if (g_plane[0] && strcmp(h->id, g_plane) != 0) continue;
      if (h->area > 0 && (!best || h->area > best->area)) best = h;
    }
  struct ch_rect r = {0, 0, 0, 0, CH_RECT_VIZ};
  g_vw = g_vh = 0;
  if (best) {
    r.x = kround(best->x);
    r.y = kround(best->y);
    r.w = kround(best->w);
    r.h = kround(best->h);
    g_vx = best->x / SCALE; g_vy = best->y / SCALE;
    g_vw = best->w / SCALE; g_vh = best->h / SCALE;
  }
  if (memcmp(&r, &g_rect_sent, sizeof r) == 0) {
    g_rect_dirty = 0;  // back to what Kodi has
    return;
  }
  g_rect_held = r;
  if (!g_rect_dirty) {
    g_rect_dirty = 1;
    monotonic_time(&g_rect_at);
    g_rect_seq++;
    post_msg(CH_INT_GEOMETRY_FLUSH, &g_rect_seq, sizeof g_rect_seq, 50);
  }
}

static void geometry_msg(const char* d, uint32_t len) {
  char buf[4096];
  if (len >= sizeof buf) len = sizeof buf - 1;
  memcpy(buf, d, len);
  buf[len] = 0;
  unsigned long long renderer;
  unsigned count;
  if (sscanf(buf, "KG1 %llx %u", &renderer, &count) != 2) return;
  if (g_log_geom) LOG("viz: %.*s", (int)strcspn(buf, "\n"), buf);
  int slot = -1;
  for (int i = 0; i < 4 && slot < 0; i++)
    if (g_geom[i].renderer == renderer) slot = i;
  for (int i = 0; i < 4 && slot < 0; i++)
    if (!g_geom[i].renderer) slot = i;
  if (slot < 0) slot = 0;
  memset(&g_geom[slot], 0, sizeof g_geom[slot]);
  g_geom[slot].renderer = count ? renderer : 0;  // no holes, or the display is gone: free the slot
  for (char* line = strchr(buf, '\n'); line && line[1] && g_geom[slot].n < MAX_HOLES; line = strchr(line + 1, '\n')) {
    struct hole* h = &g_geom[slot].h[g_geom[slot].n];
    float cx, cy, cw, ch;
    if (sscanf(line + 1, "%39s %f %f %f %f %f %f %f %f", h->id, &h->x, &h->y, &h->w, &h->h, &cx, &cy, &cw, &ch) != 9)
      continue;
    h->area = cw * ch;
    g_geom[slot].n++;
  }
  if (!g_viz_geom) LOG("video geometry from viz");
  g_viz_geom = 1;
  geometry_select();
}

#ifdef _WIN32
static HANDLE g_geom_read, g_geom_write, g_geom_thread;

static DWORD WINAPI geometry_thread(void* arg) {
  char message[4096];
  DWORD len;
  while (ReadFile(g_geom_read, message, sizeof message, &len, NULL) && len)
    post_msg(CH_INT_GEOMETRY, message, len, 0);
  return 0;
}

static void geometry_init(void) {
  SetEnvironmentVariableW(L"KODI_GEOMETRY_PIPE", NULL);
  if (!g_video_hole) return;
  LARGE_INTEGER tick;
  QueryPerformanceCounter(&tick);
  wchar_t name[96];
  swprintf(name, sizeof name / sizeof *name, L"\\\\.\\pipe\\kodiweb-geometry-%lu-%llx",
           GetCurrentProcessId(), (unsigned long long)tick.QuadPart);
  HANDLE writer = CreateNamedPipeW(name, PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
      PIPE_TYPE_MESSAGE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 0, 0, NULL);
  if (writer == INVALID_HANDLE_VALUE) return;
  HANDLE reader = CreateFileW(name, GENERIC_READ | FILE_WRITE_ATTRIBUTES, 0, NULL, OPEN_EXISTING,
                              SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
  DWORD mode = PIPE_READMODE_MESSAGE;
  wchar_t value[32];
  swprintf(value, sizeof value / sizeof *value, L"%llu", (unsigned long long)(uintptr_t)writer);
  if (reader != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(reader, &mode, NULL, NULL) &&
      SetHandleInformation(writer, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) &&
      SetEnvironmentVariableW(L"KODI_GEOMETRY_PIPE", value)) {
    g_geom_read = reader;
    g_geom_write = writer;
    return;
  }
  if (reader != INVALID_HANDLE_VALUE) CloseHandle(reader);
  CloseHandle(writer);
}
#else
static void* geometry_thread(void* arg) {
  (void)arg;
  char buf[4096];
  for (;;) {
    ssize_t n = recv(g_geom_fd, buf, sizeof buf, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return NULL;
    post_msg(CH_INT_GEOMETRY, buf, (uint32_t)n, 0);
  }
}

// Abstract datagram socket for the GPU process; its name goes in
// KODI_VIDEO_GEOMETRY, which the CEF subprocesses inherit.
static void geometry_init(void) {
  const char* mode = getenv("CEFHOST_GEOMETRY");
  if (!g_video_hole || (mode && strcmp(mode, "js") == 0)) return;
  struct sockaddr_un a;
  memset(&a, 0, sizeof a);
  a.sun_family = AF_UNIX;
  char name[64];
  snprintf(name, sizeof name, "@kodiweb-geometry-%d", (int)getpid());
  size_t n = strlen(name);
  memcpy(a.sun_path, name, n);
  a.sun_path[0] = 0;
  g_geom_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (g_geom_fd < 0 || bind(g_geom_fd, (struct sockaddr*)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n)) < 0) {
    LOG("video geometry socket: %s", strerror(errno));
    if (g_geom_fd >= 0) close(g_geom_fd);
    g_geom_fd = -1;
    return;
  }
  setenv("KODI_VIDEO_GEOMETRY", name, 1);
  pthread_t th;
  pthread_create(&th, NULL, geometry_thread, NULL);
}
#endif

/* ---------- message handling (UI thread) ---------- */
static void download_cancel(uint32_t id);
static void dialog_reply(const char* d, uint32_t len);

static int handle_input(cef_browser_t* browser, cef_browser_host_t* host, struct view_input* input,
                        float scale, int popup, uint32_t type, const char* d, uint32_t len) {
  switch (type) {
    case CH_KEY: {
      const struct ch_key* k = (const void*)d;
      if (len >= sizeof *k) key_press(host, k->vk, k->native, k->modifiers);
      break;
    }
    case CH_MOUSE_MOVE:
    case CH_CLICK: {
      const struct ch_point* p = (const void*)d;
      if (len < sizeof *p) break;
      cef_mouse_event_t e = {(int)(p->x / scale), (int)(p->y / scale), 0};
      host->send_mouse_move_event(host, &e, 0);
      if (type == CH_CLICK) {
        host->set_focus(host, 1);
        host->send_mouse_click_event(host, &e, MBT_LEFT, 0, 1);
        host->send_mouse_click_event(host, &e, MBT_LEFT, 1, 1);
      }
      break;
    }
    case CH_MOUSE: {
      const struct ch_mouse* m = (const void*)d;
      if (len < sizeof *m) break;
      send_mouse_input(host, input, scale, m);
      break;
    }
    case CH_WHEEL: {
      const struct ch_wheel* w = (const void*)d;
      if (len < sizeof *w) break;
      cef_mouse_event_t e = {(int)(w->x / scale), (int)(w->y / scale), 0};
      host->send_mouse_wheel_event(host, &e, w->dx, w->dy);
      break;
    }
    case CH_SELECT: {
      const struct ch_flag* q = (const void*)d;
      const int edit_only = len >= sizeof *q && q->value;
      if (input->widget_open) {
        if (!edit_only) key_press(host, 0x0D, 36, 0);  // choose the highlighted entry
        break;
      }
      char js[2048];
      snprintf(js, sizeof js, "%s%s(%d)", JS_FOCUSED, JS_SELECT, edit_only);
      run_js(browser, js);
      break;
    }
    case CH_TEXT:
    case CH_TEXT_SUBMIT: {
      size_t cap = (size_t)len * 6 + 1024;
      char* js = malloc(cap);
      snprintf(js, cap, "%s(function(v){var e=__kodiFocused();if(!e)return;e.focus();"
               "if(e.isContentEditable)document.execCommand('selectAll');else if(e.select)e.select();"
               "if(!document.execCommand('insertText',false,v)){"
               "var p=Object.getOwnPropertyDescriptor(Object.getPrototypeOf(e),'value');"
               "if(p&&p.set)p.set.call(e,v);else e.value=v;"
               "e.dispatchEvent(new Event('input',{bubbles:true}));}"
               "e.dispatchEvent(new Event('change',{bubbles:true}));})(",
               JS_FOCUSED);
      js_append_string(js, cap - 4, d, len);
      strcat(js, type == CH_TEXT_SUBMIT ? ");console.log('\\x01kodi:enter')" : ")");
      run_js(browser, js);
      free(js);
      // A login often has several fields; accepting Kodi's keyboard fills
      // the popup's field and leaves submission to the page's own controls.
      if (!popup && !input->text_multiline) {
        struct ch_key k = {0x0D, 36, 0};
        post_msg(CH_KEY, &k, sizeof k, 100);  // submit after the page saw the input
      }
      break;
    }
    case CH_INSERT_TEXT: {
      // As an IME would: works in any editable element, keeps the rest of its text.
      cef_string_t t = {0};
      set_str(&t, d, len);
      cef_range_t keep = {UINT32_MAX, UINT32_MAX};  // invalid range: insert at the caret
      host->set_focus(host, 1);
      host->ime_commit_text(host, &t, &keep, 0);
      cef_string_clear(&t);
      break;
    }
    default: return 0;
  }
  return 1;
}

static void close_popup(void) {
  if (g_window.host && !g_window.closing) {
    g_window.closing = 1;
    g_window.host->close_browser(g_window.host, 1);
  }
}

static void handle_window(const char* d, uint32_t len) {
  struct ch_window w;
  if (len < sizeof w) return;
  memcpy(&w, d, sizeof w);
  if (!g_window.host || g_window.closing || w.id != g_window.id) return;
  d += sizeof w;
  len -= sizeof w;
  cef_browser_host_t* host = g_window.host;
  if (handle_input(g_window.browser, host, &g_window.input, g_window.scale, 1, w.type, d, len)) return;
  switch (w.type) {
    case CH_RESIZE: {
      const struct ch_size* s = (const void*)d;
      if (len < sizeof *s || s->width <= 0 || s->height <= 0) break;
      g_window.width = s->width;
      g_window.height = s->height;
      if (s->scale > 0.1f) g_window.scale = s->scale * (float)g_window.zoom_pct / 100.0f;
      host->notify_screen_info_changed(host);
      host->was_resized(host);
      break;
    }
    case CH_INVALIDATE: host->invalidate(host, PET_VIEW); break;
    case CH_RELOAD: g_window.browser->reload(g_window.browser); break;
    case CH_STOP: g_window.browser->stop_load(g_window.browser); break;
    case CH_FORWARD: g_window.browser->go_forward(g_window.browser); break;
    case CH_QUIT: close_popup(); break;
  }
}

static void handle_msg(uint32_t type, const char* d, uint32_t len) {
#ifdef _WIN32
  if (type == CH_RELEASE_FRAME && len == sizeof(uint64_t)) {
    uint64_t value;
    memcpy(&value, d, sizeof value);
    for (size_t slot = 0; slot < sizeof g_sections / sizeof g_sections[0]; ++slot) {
      if (g_sections[slot] != (HANDLE)(uintptr_t)value || !g_sections[slot]) continue;
      CloseHandle(g_sections[slot]);
      g_sections[slot] = NULL;
      break;
    }
    return;
  }
#endif
  if (type == CH_QUIT) {
    g_quitting = 1;
    close_popup();
    if (g_host) g_host->close_browser(g_host, 1);
    else if (!g_window.host) cef_quit_message_loop();
    return;
  }
  if (type == CH_WINDOW) {
    handle_window(d, len);
    return;
  }
  if (type == CH_INT_GEOMETRY) {
    geometry_msg(d, len);
    return;
  }
  if (type == CH_INT_GEOMETRY_FLUSH) {
    uint32_t seq;
    if (len < sizeof seq) return;
    memcpy(&seq, d, sizeof seq);
    if (seq == g_rect_seq) geometry_flush("no frame");  // else: sent with a frame already
    return;
  }
  if (type == CH_VIDEO_PLANE) {
    size_t n = len < sizeof g_plane - 1 ? len : sizeof g_plane - 1;
    memcpy(g_plane, d, n);
    g_plane[n] = 0;
    LOG("Kodi plays video plane '%s'", g_plane);
    if (g_viz_geom) geometry_select();
    return;
  }
  if (!g_browser || !g_host) return;
  if (handle_input(g_browser, g_host, &g_input, SCALE, 0, type, d, len)) return;
  switch (type) {
    case CH_RESIZE: {
      const struct ch_size* s = (const void*)d;
      if (len < sizeof *s) break;
      W = s->width; H = s->height;
      if (s->scale > 0.1f) g_base_scale = s->scale;
      SCALE = g_base_scale * (float)g_zoom_pct / 100.0f;
      LOG("resize %dx%d scale %.2f", W, H, SCALE);
      g_host->notify_screen_info_changed(g_host);
      g_host->was_resized(g_host);
      break;
    }
    case CH_NAVIGATE: {
      cef_frame_t* f = g_browser->get_main_frame(g_browser);
      cef_string_t u = {0};
      set_str(&u, d, len);
      if (f) f->load_url(f, &u);
      cef_string_clear(&u);
      break;
    }
    case CH_BACK: g_browser->go_back(g_browser); break;
    case CH_FORWARD: g_browser->go_forward(g_browser); break;
    case CH_RELOAD: g_browser->reload(g_browser); break;
    case CH_STOP: g_browser->stop_load(g_browser); break;
    case CH_HIDDEN: {
      const struct ch_flag* f = (const void*)d;
      if (len >= sizeof *f) g_host->was_hidden(g_host, f->value);
      break;
    }
    case CH_INVALIDATE: g_host->invalidate(g_host, PET_VIEW); break;
    case CH_MEDIA: {
      const struct ch_media_cmd* c = (const void*)d;
      if (len >= sizeof *c) media_cmd(c);
      break;
    }
    case CH_ZOOM: {
      const struct ch_zoom* z = (const void*)d;
      if (len >= sizeof *z) set_site_zoom(z->percent);
      break;
    }
    case CH_MOBILE: {
      const struct ch_flag* f = (const void*)d;
      if (len >= sizeof *f) set_site_mobile(f->value);
      break;
    }
    case CH_DIALOG_REPLY: dialog_reply(d, len); break;
    case CH_DOWNLOAD_CANCEL: {
      const struct ch_flag* f = (const void*)d;
      if (len >= sizeof *f) download_cancel((uint32_t)f->value);
      break;
    }
  }
}

#ifdef _WIN32
static DWORD WINAPI reader_thread(void* arg) {
#else
static void* reader_thread(void* arg) {
#endif
  (void)arg;
  char* buf = malloc(CH_MAX_MSG);
  for (;;) {
#ifdef _WIN32
    int n = ch_win_recv(g_command_pipe, buf);
    if (n <= 0) {
      post_msg(CH_QUIT, NULL, 0, 0);
      break;
    }
#else
    ssize_t n = recv(CH_FD, buf, CH_MAX_MSG, 0);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      LOG("socket closed, exiting");
      _exit(0);  // Kodi side is gone
    }
#endif
    if ((size_t)n < sizeof(struct ch_msg_header)) continue;
    struct ch_msg_header* h = (void*)buf;
    uint32_t len = h->len;
    if (len > (size_t)n - sizeof *h) len = (uint32_t)((size_t)n - sizeof *h);
    post_msg(h->type, buf + sizeof *h, len, 0);
  }
#ifdef _WIN32
  free(buf);
  return 0;
#else
  return NULL;
#endif
}

/* ---------- render handler ---------- */
static cef_render_handler_t rh;
static void view_rect(int popup, cef_rect_t* r) {
  const float scale = popup ? g_window.scale : SCALE;
  r->x = 0; r->y = 0;
  r->width = (int)((popup ? g_window.width : W) / scale + 0.5f);
  r->height = (int)((popup ? g_window.height : H) / scale + 0.5f);
}
static void CEF_CALLBACK get_view_rect(cef_render_handler_t* s, cef_browser_t* b, cef_rect_t* r) {
  view_rect(window_id(b), r);
  RELEASE(b);
}
static int CEF_CALLBACK get_screen_info(cef_render_handler_t* s, cef_browser_t* b, cef_screen_info_t* si) {
  const int id = window_id(b);
  si->device_scale_factor = id ? g_window.scale : SCALE;
  si->depth = 24;
  si->depth_per_component = 8;
  view_rect(id, &si->rect);
  si->available_rect = si->rect;
  RELEASE(b);
  return 1;
}
static void send_frame(int id, cef_paint_element_type_t type, const struct ch_frame* f, const int* fds) {
  if (!id && type == PET_VIEW) geometry_flush("frame");  // the video moves with the page frame
  const int rc = send_view(id, type == PET_POPUP ? CH_POPUP_FRAME : CH_FRAME, f, sizeof *f, fds,
                           (int)f->nplanes, MSG_DONTWAIT);
  if (!id && type == PET_VIEW) {
    if (rc < 0) n_dropped++;
    if (++n_frames == 1 || n_frames % 600 == 0) {
      if (f->fourcc == CH_FRAME_BGRA)
        LOG("frames=%ld dropped=%ld last %dx%d shared BGRA", n_frames, n_dropped, f->width, f->height);
      else
        LOG("frames=%ld dropped=%ld last %dx%d DMA-BUF planes=%u mod=0x%llx", n_frames, n_dropped,
            f->width, f->height, f->nplanes, (unsigned long long)f->modifier);
    }
  }
}

static void CEF_CALLBACK on_paint(cef_render_handler_t* s, cef_browser_t* b, cef_paint_element_type_t t,
                                  size_t nd, const cef_rect_t* d, const void* buf, int w, int h) {
  const int id = window_id(b);
  RELEASE(b);
  if ((id && id != g_window.id) || !buf || w <= 0 || h <= 0 ||
      (uint64_t)w * h > CH_FRAME_MAX_BYTES / 4) return;

  // CEF owns the pixels only until the callback returns. Kodi receives a
  // sealed snapshot, so the next paint cannot overwrite a pending upload.
#ifdef _WIN32
  const DWORD size = (DWORD)((size_t)w * h * 4);
  for (size_t slot = 0; slot < sizeof g_sections / sizeof g_sections[0]; ++slot) {
    if (g_sections[slot]) continue;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, size, NULL);
    if (!section) return;
    void* pixels = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, size);
    if (!pixels) {
      CloseHandle(section);
      return;
    }
    memcpy(pixels, buf, size);
    UnmapViewOfFile(pixels);
    struct ch_windows_frame f = {
      .info = {.width = w, .height = h, .vis_w = w, .vis_h = h,
               .fourcc = CH_FRAME_BGRA, .nplanes = 1, .stride = {(uint32_t)w * 4}},
      .section = (uintptr_t)section
    };
    if (send_view(id, t == PET_POPUP ? CH_POPUP_FRAME : CH_FRAME, &f, sizeof f, NULL, 0, MSG_DONTWAIT) == 0) {
      g_sections[slot] = section;
      if (!id && t == PET_VIEW && ++n_frames == 1) LOG("first Windows frame %dx%d BGRA", w, h);
    } else {
      CloseHandle(section);
    }
    return;
  }
#else
  const int fd = memfd_create("kodiweb-bgra", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (fd < 0) return;
  const size_t size = (size_t)w * h * 4;
  size_t offset = 0;
  while (offset < size) {
    ssize_t n = write(fd, (const char*)buf + offset, size - offset);
    if (n > 0) offset += (size_t)n;
    else if (n == 0 || errno != EINTR) break;
  }
  if (offset == size && fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) == 0) {
    struct ch_frame f = {.width = w, .height = h, .vis_w = w, .vis_h = h,
                         .fourcc = CH_FRAME_BGRA, .nplanes = 1, .stride = {(uint32_t)w * 4}};
    send_frame(id, t, &f, &fd);
  }
  close(fd);
#endif
}
// Popup widgets (<select> lists, date and color pickers, autofill) are a
// separate layer in OSR: its own frames (PET_POPUP), drawn by Kodi over the page
// at this rect. Input inside the rect reaches the popup by itself.
static void send_popup_rect(int id, const cef_rect_t* r) {
  if (id && id != g_window.id) return;
  struct view_input* input = id ? &g_window.input : &g_input;
  const float scale = id ? g_window.scale : SCALE;
  struct ch_rect m = {0, 0, 0, 0, 0};
  input->widget_open = r && r->width > 0 && r->height > 0;
  if (input->widget_open) {
    m.x = kround(r->x * scale);
    m.y = kround(r->y * scale);
    m.w = kround(r->width * scale);
    m.h = kround(r->height * scale);
  }
  send_view(id, CH_POPUP, &m, sizeof m, NULL, 0, 0);
}
static void CEF_CALLBACK on_popup_show(cef_render_handler_t* s, cef_browser_t* b, int show) {
  if (!show) send_popup_rect(window_id(b), NULL);
  RELEASE(b);
}
static void CEF_CALLBACK on_popup_size(cef_render_handler_t* s, cef_browser_t* b, const cef_rect_t* rect) {
  send_popup_rect(window_id(b), rect);
  RELEASE(b);
}

#ifdef _WIN32
extern HANDLE kodiweb_snapshot_texture(HANDLE source, int x, int y, int w, int h);

static void CEF_CALLBACK on_accel(cef_render_handler_t* s, cef_browser_t* b, cef_paint_element_type_t t,
                                  size_t nd, const cef_rect_t* d, const cef_accelerated_paint_info_t* info) {
  const int id = window_id(b);
  RELEASE(b);
  if (id && id != g_window.id) return;
  const cef_rect_t r = info->extra.visible_rect;
  for (size_t slot = 0; slot < sizeof g_sections / sizeof g_sections[0]; ++slot) {
    if (g_sections[slot]) continue;
    HANDLE texture = kodiweb_snapshot_texture(info->shared_texture_handle, r.x, r.y, r.width, r.height);
    if (!texture) {
      static int warned;
      if (!warned) {
        warned = 1;
        LOG("cannot share D3D11 browser frames");
      }
      return;
    }
    struct ch_windows_frame f = {
      .info = {.width = r.width, .height = r.height, .vis_w = r.width, .vis_h = r.height,
               .fourcc = CH_FRAME_D3D11, .nplanes = 1},
      .section = (uintptr_t)texture
    };
    if (send_view(id, t == PET_POPUP ? CH_POPUP_FRAME : CH_FRAME, &f, sizeof f, NULL, 0, MSG_DONTWAIT) == 0) {
      g_sections[slot] = texture;
      if (!id && t == PET_VIEW && ++n_frames == 1) LOG("first Windows frame %dx%d D3D11", r.width, r.height);
    } else {
      CloseHandle(texture);
    }
    return;
  }
}
#else
static void CEF_CALLBACK on_accel(cef_render_handler_t* s, cef_browser_t* b, cef_paint_element_type_t t,
                                  size_t nd, const cef_rect_t* d, const cef_accelerated_paint_info_t* info) {
  const int id = window_id(b);
  RELEASE(b);
  if (info->plane_count < 1 || (id && id != g_window.id)) return;
  struct ch_frame f;
  memset(&f, 0, sizeof f);
  f.width = info->extra.coded_size.width ? info->extra.coded_size.width : id ? g_window.width : W;
  f.height = info->extra.coded_size.height ? info->extra.coded_size.height : id ? g_window.height : H;
  f.vis_w = f.width;
  f.vis_h = f.height;
  if (info->extra.visible_rect.width) {
    f.vis_x = info->extra.visible_rect.x;
    f.vis_y = info->extra.visible_rect.y;
    f.vis_w = info->extra.visible_rect.width;
    f.vis_h = info->extra.visible_rect.height;
  }
  // CEF_COLOR_TYPE_BGRA_8888 -> DRM_FORMAT_ARGB8888 ('AR24'), RGBA -> ABGR8888 ('AB24')
  f.fourcc = info->format == CEF_COLOR_TYPE_BGRA_8888 ? 0x34325241 : 0x34324241;
  f.modifier = info->modifier;
  int fds[4], n = info->plane_count > 4 ? 4 : info->plane_count;
  for (int i = 0; i < n; i++) {
    f.stride[i] = info->planes[i].stride;
    f.offset[i] = (uint32_t)info->planes[i].offset;
    fds[i] = info->planes[i].fd;  // sendmsg duplicates them into Kodi
  }
  f.nplanes = (uint32_t)n;
  send_frame(id, t, &f, fds);
}
#endif
static cef_render_handler_t* CEF_CALLBACK get_rh(cef_client_t* c) { return &rh; }

/* ---------- display handler ---------- */
static cef_display_handler_t dh;
static int CEF_CALLBACK on_console(cef_display_handler_t* s, cef_browser_t* b, cef_log_severity_t l,
                                    const cef_string_t* msg, const cef_string_t* src, int line) {
  const int id = window_id(b);
  cef_browser_host_t* host = !id ? g_host : (id == g_window.id ? g_window.host : NULL);
  cef_string_utf8_t u = {0};
  cef_string_utf16_to_utf8(msg->str, msg->length, &u);
  int handled = 0;
  if (u.str && u.length >= 6 && memcmp(u.str, "\x01kodi:", 6) == 0) {
    handled = 1;
    const char* p = u.str + 6;
    size_t n = u.length - 6;
    if (!id && n >= 1 && p[0] == 'R' && g_viz_geom) {
      if (g_log_geom) LOG("js rect (css px) %.*s, viz rect (frame px) %.0f %.0f %.0f %.0f", (int)(n - 1), p + 1,
          g_vx * SCALE, g_vy * SCALE, g_vw * SCALE, g_vh * SCALE);
    } else if (!id && n >= 1 && p[0] == 'R') {
      struct ch_rect r = {0, 0, 0, 0};
      float x, y, w, h;
      g_vw = g_vh = 0;
      if (sscanf(p + 1, "%f %f %f %f", &x, &y, &w, &h) == 4 && w > 0 && h > 0) {
        g_vx = x; g_vy = y; g_vw = w; g_vh = h;
        r.x = (int)(x * SCALE + 0.5f);
        r.y = (int)(y * SCALE + 0.5f);
        r.w = (int)(w * SCALE + 0.5f);
        r.h = (int)(h * SCALE + 0.5f);
      }
      send_msg(CH_VIDEO_RECT, &r, sizeof r, NULL, 0, 0);
    } else if (!id && n >= 1 && p[0] == 'M') {
      struct ch_media_state m;
      memset(&m, 0, sizeof m);
      char st[4] = {0};
      double t = 0, dur = -1;
      if (sscanf(p + 1, "%3s %lf %lf", st, &t, &dur) == 3 && strlen(st) == 3) {
        m.has_video = 1;
        m.paused = st[0] == '1';
        m.ended = st[1] == '1';
        m.fullscreen = st[2] == '1';
        m.time = t;
        m.duration = dur;
      }
      send_msg(CH_MEDIA_STATE, &m, sizeof m, NULL, 0, 0);
    } else if (host && n >= 3 && p[0] == 'E') {
      struct ch_edit* e = malloc(sizeof *e + n);
      e->password = p[1] == '1';
      e->multiline = p[2] == '1';
      (id ? &g_window.input : &g_input)->text_multiline = e->multiline;
      memcpy((char*)(e + 1), p + 3, n - 3);
      send_view(id, CH_EDIT, e, (uint32_t)(sizeof *e + n - 3), NULL, 0, 0);
      free(e);
    } else if (host && n >= 5 && memcmp(p, "enter", 5) == 0) {
      key_press(host, 0x0D, 36, 0);
    } else if (host && n >= 4 && memcmp(p, "pick", 4) == 0) {
      // showPicker() needs user activation: DevTools with userGesture.
      run_js_gesture(host, "(function(){var e=document.activeElement;"
                     "while(e&&e.shadowRoot&&e.shadowRoot.activeElement)e=e.shadowRoot.activeElement;"
                     "if(e&&e.tagName=='SELECT'&&e.showPicker)try{e.showPicker();}catch(x){}})()");
      // In a cross-origin iframe the main frame cannot reach it: the key, as a last try.
      cef_frame_t* fo = b->get_focused_frame(b);
      if (fo) {
        if (!fo->is_main(fo)) key_press(host, 0x28, 116, EVENTFLAG_ALT_DOWN);
        RELEASE(fo);
      }
    }
  }
  cef_string_utf8_clear(&u);
  RELEASE(b);
  return handled;
}
static void CEF_CALLBACK on_title(cef_display_handler_t* s, cef_browser_t* b, const cef_string_t* t) {
  if (!window_id(b)) send_str(0, CH_TITLE, t);
  RELEASE(b);
}
static void send_origin(int id, const cef_string_t* url) {
  cef_urlparts_t parts = {.size = sizeof parts};
  if (url) cef_parse_url(url, &parts);
  send_str(id, CH_URL, parts.host.length ? &parts.origin : NULL);
  cef_string_t* strings[] = {&parts.spec, &parts.scheme, &parts.username, &parts.password, &parts.host,
                             &parts.port, &parts.origin, &parts.path, &parts.query, &parts.fragment};
  for (size_t i = 0; i < sizeof strings / sizeof *strings; ++i) cef_string_clear(strings[i]);
}
static void CEF_CALLBACK on_address(cef_display_handler_t* s, cef_browser_t* b, cef_frame_t* f,
                                    const cef_string_t* url) {
  if (f->is_main(f)) {
    const int id = window_id(b);
    if (id) {
      if (id == g_window.id) send_origin(id, url);
    } else {
      send_str(0, CH_URL, url);
      cef_string_utf8_t u = {0};
      if (url) cef_string_utf16_to_utf8(url->str, url->length, &u);
      site_commit(u.str ? u.str : "");
      cef_string_utf8_clear(&u);
    }
  }
  RELEASE(f);
  RELEASE(b);
}
static void CEF_CALLBACK on_fullscreen(cef_display_handler_t* s, cef_browser_t* b, int fullscreen) {
  LOG("page fullscreen %d", fullscreen);
  RELEASE(b);
}
static cef_display_handler_t* CEF_CALLBACK get_dh(cef_client_t* c) { return &dh; }

/* ---------- load handler ---------- */
static cef_load_handler_t lh;
static void CEF_CALLBACK on_load_end(cef_load_handler_t* s, cef_browser_t* b, cef_frame_t* f, int code) {
  // Every frame: embedded players are often cross-origin iframes.
  if (!window_id(b) && g_video_hole) {
    cef_string_t c = {0}, u = {0};
    set_str(&c, JS_MEDIA, strlen(JS_MEDIA));
    set_str(&u, "kodi://cefhost", 14);
    f->execute_java_script(f, &c, &u, 0);
    cef_string_clear(&c);
    cef_string_clear(&u);
  }
  RELEASE(f);
  RELEASE(b);
}
static void CEF_CALLBACK on_loading_state(cef_load_handler_t* s, cef_browser_t* b, int loading, int back, int fwd) {
  const int id = window_id(b);
  RELEASE(b);
  if (id) {
    if (!loading && id == g_window.id) reset_native_zoom(g_window.host);
    return;
  }
  // A navigation that committed no page (download, 204, cancelled) may have
  // switched zoom and user agent in OnBeforeBrowse: back to the page's site.
  if (!loading && g_host && !g_restart_url) {
    apply_zoom(g_host, site_zoom(g_cur_site));
    apply_user_agent(g_host, site_ua(g_cur_site));
  }
  struct ch_state st = {loading, back, fwd};
  send_msg(CH_STATE, &st, sizeof st, NULL, 0, 0);
}
static cef_load_handler_t* CEF_CALLBACK get_lh(cef_client_t* c) { return &lh; }

/* ---------- download handler ---------- */
// Without a handler a windowless (Alloy style) browser cancels every download.
// Files go to g_dl_dir under the name the page suggests, never over an existing
// file. Progress goes to the addon (CH_DOWNLOAD), which can cancel (CH_DOWNLOAD_CANCEL).
// Structs CEF passes to these callbacks carry a reference for us to release.
#define MAX_DOWNLOADS 16
static char g_dl_dir[1024] = "/storage/downloads";
static struct dl {
  uint32_t id;
  cef_download_item_callback_t* cb;  // latest one, for cancelling
  int state, percent;
} g_dl[MAX_DOWNLOADS];

static struct dl* dl_find(uint32_t id, int create) {
  for (int i = 0; i < MAX_DOWNLOADS; i++)
    if (g_dl[i].id == id) return &g_dl[i];
  // A finished download keeps its slot (later updates for it change nothing)
  // until the slot is needed.
  if (create)
    for (int i = 0; i < MAX_DOWNLOADS; i++)
      if (!g_dl[i].id || g_dl[i].state >= CH_DL_DONE) {
        memset(&g_dl[i], 0, sizeof g_dl[i]);
        g_dl[i].id = id;
        g_dl[i].state = g_dl[i].percent = -2;
        return &g_dl[i];
      }
  return NULL;
}

static void mkdirs(const char* path) {
  char p[1024];
  snprintf(p, sizeof p, "%s", path);
  for (char* s = p + 1; *s; s++)
    if (*s == '/' || *s == '\\') { char sep = *s; *s = 0; make_dir(p); *s = sep; }
  make_dir(p);
}

static int path_taken(const char* path) {
  char part[1100];
  snprintf(part, sizeof part, "%s.crdownload", path);  // Chromium's file while downloading
  return path_exists(path) || path_exists(part);
}

// g_dl_dir/<name>, or "<name> (n).<ext>" when taken. `name` is untrusted (from the page).
static void download_target(const char* name, char* out, size_t cap) {
  const char* b = strrchr(name, '/');
  b = b ? b + 1 : name;
  while (*b == '.' || *b == ' ') b++;  // no hidden files, no "..", no leading blanks
  if (!*b) b = "download";
  const char* dot = strrchr(b, '.');
  if (!dot || dot == b) dot = b + strlen(b);
  snprintf(out, cap, "%s/%s", g_dl_dir, b);
  for (int n = 1; n < 1000 && path_taken(out); n++)
    snprintf(out, cap, "%s/%.*s (%d)%s", g_dl_dir, (int)(dot - b), b, n, dot);
}

static void send_download(cef_download_item_t* item, int state) {
  struct {
    struct ch_download d;
    char path[1024];
  } m;
  memset(&m.d, 0, sizeof m.d);
  m.d.id = item->get_id(item);
  m.d.state = state;
  m.d.percent = item->get_percent_complete(item);
  m.d.reason = state == CH_DL_FAILED ? (int32_t)item->get_interrupt_reason(item) : 0;
  m.d.received = item->get_received_bytes(item);
  m.d.total = item->get_total_bytes(item);
  if (m.d.total <= 0) m.d.total = -1;
  size_t n = 0;
  cef_string_userfree_t p = item->get_full_path(item);
  if (p) {
    cef_string_utf8_t u = {0};
    cef_string_utf16_to_utf8(p->str, p->length, &u);
    n = u.length < sizeof m.path ? u.length : sizeof m.path;
    if (n) memcpy(m.path, u.str, n);
    cef_string_utf8_clear(&u);
    cef_string_userfree_free(p);
  }
  send_msg(CH_DOWNLOAD, &m, (uint32_t)(sizeof m.d + n), NULL, 0, 0);
}

static cef_download_handler_t dlh;
// Required: without it CEF's C wrapper denies every download.
static int CEF_CALLBACK can_download(cef_download_handler_t* s, cef_browser_t* b, const cef_string_t* url,
                                     const cef_string_t* method) {
  RELEASE(b);
  return 1;
}
static int CEF_CALLBACK on_before_download(cef_download_handler_t* s, cef_browser_t* b, cef_download_item_t* item,
                                           const cef_string_t* suggested, cef_before_download_callback_t* cb) {
  cef_string_utf8_t u = {0};
  if (suggested) cef_string_utf16_to_utf8(suggested->str, suggested->length, &u);
  char path[1024];
  mkdirs(g_dl_dir);
  download_target(u.str ? u.str : "", path, sizeof path);
  cef_string_utf8_clear(&u);
  LOG("download %u -> %s", item->get_id(item), path);
  cef_string_t p = {0};
  set_str(&p, path, strlen(path));
  cb->cont(cb, &p, 0);
  cef_string_clear(&p);
  RELEASE(cb);
  RELEASE(item);
  RELEASE(b);
  return 1;
}

static void CEF_CALLBACK on_download_updated(cef_download_handler_t* s, cef_browser_t* b, cef_download_item_t* item,
                                             cef_download_item_callback_t* cb) {
  const uint32_t id = item->get_id(item);
  const int state = item->is_complete(item)     ? CH_DL_DONE
                    : item->is_canceled(item)    ? CH_DL_CANCELED
                    : item->is_interrupted(item) ? CH_DL_FAILED
                                                 : CH_DL_PROGRESS;
  struct dl* d = dl_find(id, 1);  // a small file may be done in its first update
  cef_string_userfree_t p = item->get_full_path(item);
  const int has_path = p && p->length > 0;  // none before on_before_download
  if (p) cef_string_userfree_free(p);
  if (d) {
    if (d->cb) RELEASE(d->cb);
    d->cb = cb;
    cb = NULL;
    const int pct = item->get_percent_complete(item);
    // A canceled download has no path any more: the addon knows its name.
    const int announced = d->state == CH_DL_PROGRESS;
    if ((has_path || (announced && state != CH_DL_PROGRESS)) && (state != d->state || pct != d->percent)) {
      send_download(item, d->state == -2 && state == CH_DL_PROGRESS ? CH_DL_STARTED : state);
      if (state != CH_DL_PROGRESS)
        LOG("download %u %s (reason %d)", id, state == CH_DL_DONE ? "done" : state == CH_DL_CANCELED ? "canceled" : "failed",
            state == CH_DL_FAILED ? (int)item->get_interrupt_reason(item) : 0);
      d->state = state;
      d->percent = pct;
    }
    if (state != CH_DL_PROGRESS && d->state >= CH_DL_DONE) {
      RELEASE(d->cb);
      d->cb = NULL;
    }
  }
  if (cb) RELEASE(cb);
  RELEASE(item);
  RELEASE(b);
}
static cef_download_handler_t* CEF_CALLBACK get_dlh(cef_client_t* c) { return &dlh; }

static void download_cancel(uint32_t id) {
  struct dl* d = dl_find(id, 0);
  if (d && d->cb) {
    LOG("download %u: cancel", id);
    d->cb->cancel(d->cb);
  }
}

/* ---------- dialogs ---------- */
// JavaScript dialogs, HTTP authentication and file choosers: windowless CEF
// shows none of them (JS dialogs answer "cancel" at once, the others fail).
// They become Kodi dialogs: CH_DIALOG to the addon, CH_DIALOG_REPLY back, the
// CEF callback waits here meanwhile.
#define MAX_DIALOGS 8
static struct pending_dialog {
  uint32_t id;
  int kind;
  void* cb;  // cef_jsdialog_callback_t / cef_auth_callback_t / cef_file_dialog_callback_t
  int window;
} g_dialogs[MAX_DIALOGS];
static uint32_t g_dialog_seq;
static int g_dialog_popup;
// HTTP auth can arrive on the IO thread.
#ifdef _WIN32
static SRWLOCK g_dialog_mutex = SRWLOCK_INIT;
static void lock_dialogs(void) { AcquireSRWLockExclusive(&g_dialog_mutex); }
static void unlock_dialogs(void) { ReleaseSRWLockExclusive(&g_dialog_mutex); }
#else
static pthread_mutex_t g_dialog_mutex = PTHREAD_MUTEX_INITIALIZER;
static void lock_dialogs(void) { pthread_mutex_lock(&g_dialog_mutex); }
static void unlock_dialogs(void) { pthread_mutex_unlock(&g_dialog_mutex); }
#endif

static int is_js_dialog(int kind) { return kind <= CH_DLG_BEFOREUNLOAD; }

// Answers a pending dialog's callback and releases it. The slot is free before
// CEF is called: answering a JS dialog may call on_reset_dialog_state at once.
static void dialog_finish(const struct pending_dialog* p, int ok, const char* const* s, int ns) {
  if (is_js_dialog(p->kind)) {
    cef_jsdialog_callback_t* cb = p->cb;
    cef_string_t text = {0};
    if (ok && p->kind == CH_DLG_PROMPT && ns >= 1) set_str(&text, s[0], strlen(s[0]));
    cb->cont(cb, ok, &text);
    cef_string_clear(&text);
    RELEASE(cb);
  } else if (p->kind == CH_DLG_AUTH) {
    cef_auth_callback_t* cb = p->cb;
    if (ok && ns >= 2) {
      cef_string_t u = {0}, pw = {0};
      set_str(&u, s[0], strlen(s[0]));
      set_str(&pw, s[1], strlen(s[1]));
      cb->cont(cb, &u, &pw);
      cef_string_clear(&u);
      cef_string_clear(&pw);
    } else {
      cb->cancel(cb);
    }
    RELEASE(cb);
  } else {
    cef_file_dialog_callback_t* cb = p->cb;
    if (ok && ns >= 1) {
      cef_string_list_t list = cef_string_list_alloc();
      for (int i = 0; i < ns; i++) {
        cef_string_t v = {0};
        set_str(&v, s[i], strlen(s[i]));
        cef_string_list_append(list, &v);
        cef_string_clear(&v);
      }
      cb->cont(cb, list);
      cef_string_list_free(list);
    } else {
      cb->cancel(cb);
    }
    RELEASE(cb);
  }
}

// Takes the reference to `cb`. Strings: UTF-8, may be NULL (sent empty).
static void dialog_open(int window, int kind, void* cb, const char* const* s, int ns) {
  struct pending_dialog dialog = {.kind = kind, .cb = cb, .window = window};
  lock_dialogs();
  if (!window || window == g_dialog_popup) {
    for (int i = 0; i < MAX_DIALOGS; i++)
      if (!g_dialogs[i].cb) {
        dialog.id = ++g_dialog_seq;
        g_dialogs[i] = dialog;
        break;
      }
  }
  unlock_dialogs();
  if (!dialog.id) {  // the popup closed or the addon stopped answering
    dialog_finish(&dialog, 0, NULL, 0);
    return;
  }
  char* buf = malloc(CH_MAX_MSG);
  struct ch_dialog h = {dialog.id, kind};
  memcpy(buf, &h, sizeof h);
  size_t o = sizeof h;
  for (int i = 0; i < ns; i++) {
    const char* v = s[i] ? s[i] : "";
    size_t n = strlen(v);
    if (n > 4000) n = 4000;  // page text: keep the message within one packet
    memcpy(buf + o, v, n);
    o += n;
    buf[o++] = 0;
  }
  LOG("dialog %u kind %d", dialog.id, kind);
  send_view(window, CH_DIALOG, buf, (uint32_t)o, NULL, 0, 0);
  free(buf);
}

static void dialog_reply(const char* d, uint32_t len) {
  struct ch_dialog h;
  if (len < sizeof h) return;
  memcpy(&h, d, sizeof h);
  const char* s[8];
  int ns = 0;
  for (uint32_t o = sizeof h; o < len && ns < 8;) {
    s[ns++] = d + o;
    const char* z = memchr(d + o, 0, len - o);
    if (!z) break;  // the packet ends in NUL (post_msg adds one)
    o = (uint32_t)(z - d) + 1;
  }
  struct pending_dialog reply = {0};
  lock_dialogs();
  for (int i = 0; i < MAX_DIALOGS; i++)
    if (g_dialogs[i].cb && g_dialogs[i].id == h.id) {
      reply = g_dialogs[i];
      g_dialogs[i] = (struct pending_dialog){0};
      break;
    }
  unlock_dialogs();
  if (reply.cb) {
    LOG("dialog %u: %s", h.id, h.kind ? "ok" : "cancel");
    dialog_finish(&reply, h.kind != 0, s, ns);
  }
}

static char* utf8(const cef_string_t* s) {
  cef_string_utf8_t u = {0};
  if (s) cef_string_utf16_to_utf8(s->str, s->length, &u);
  char* r = strdup(u.str ? u.str : "");
  cef_string_utf8_clear(&u);
  return r;
}

static cef_jsdialog_handler_t jh;
static int CEF_CALLBACK on_jsdialog(cef_jsdialog_handler_t* s, cef_browser_t* b, const cef_string_t* origin,
                                    cef_jsdialog_type_t type, const cef_string_t* msg, const cef_string_t* def,
                                    cef_jsdialog_callback_t* cb, int* suppress) {
  char* v[3] = {utf8(origin), utf8(msg), utf8(def)};
  dialog_open(window_id(b),
              type == JSDIALOGTYPE_PROMPT ? CH_DLG_PROMPT : type == JSDIALOGTYPE_CONFIRM ? CH_DLG_CONFIRM : CH_DLG_ALERT,
              cb, (const char* const*)v, 3);
  for (int i = 0; i < 3; i++) free(v[i]);
  RELEASE(b);
  return 1;
}
static int CEF_CALLBACK on_before_unload(cef_jsdialog_handler_t* s, cef_browser_t* b, const cef_string_t* msg,
                                         int reload, cef_jsdialog_callback_t* cb) {
  char* m = utf8(msg);
  const char* v[2] = {m, reload ? "1" : "0"};
  dialog_open(window_id(b), CH_DLG_BEFOREUNLOAD, cb, v, 2);
  free(m);
  RELEASE(b);
  return 1;
}
static void cancel_dialogs(int window, int js_only) {
  struct pending_dialog pending[MAX_DIALOGS];
  int count = 0;
  lock_dialogs();
  if (window && !js_only && g_dialog_popup == window) g_dialog_popup = 0;
  for (int i = 0; i < MAX_DIALOGS; i++)
    if (g_dialogs[i].cb && g_dialogs[i].window == window && (!js_only || is_js_dialog(g_dialogs[i].kind))) {
      pending[count++] = g_dialogs[i];
      g_dialogs[i] = (struct pending_dialog){0};
    }
  unlock_dialogs();
  for (int i = 0; i < count; i++) dialog_finish(&pending[i], 0, NULL, 0);
}
// Navigation etc.: pending JS dialogs are void (the addon's answer finds no id).
static void CEF_CALLBACK on_reset_dialog_state(cef_jsdialog_handler_t* s, cef_browser_t* b) {
  cancel_dialogs(window_id(b), 1);
  RELEASE(b);
}
static cef_jsdialog_handler_t* CEF_CALLBACK get_jh(cef_client_t* c) { return &jh; }

static cef_dialog_handler_t fdh;
static int CEF_CALLBACK on_file_dialog(cef_dialog_handler_t* s, cef_browser_t* b, cef_file_dialog_mode_t mode,
                                       const cef_string_t* title, const cef_string_t* def, cef_string_list_t filters,
                                       cef_string_list_t extensions, cef_string_list_t descriptions,
                                       cef_file_dialog_callback_t* cb) {
  // Kodi's file mask: ".jpg|.png". Filters are MIME types or extensions; each
  // entry of `extensions` lists a filter's extensions (".jpg;.jpeg").
  char mask[1024] = "";
  cef_string_list_t lists[2] = {filters, extensions};
  for (int l = 0; l < 2; l++)
    for (size_t i = 0; lists[l] && i < cef_string_list_size(lists[l]); i++) {
      cef_string_t v = {0};
      if (!cef_string_list_value(lists[l], i, &v)) continue;
      char* e = utf8(&v);
      cef_string_clear(&v);
      for (char* t = strtok(e, ";"); t; t = strtok(NULL, ";"))
        if (t[0] == '.' && strlen(mask) + strlen(t) + 2 < sizeof mask) {
          if (mask[0]) strcat(mask, "|");
          strcat(mask, t);
        }
      free(e);
    }
  char m[8];
  snprintf(m, sizeof m, "%d", (int)mode);
  char *t = utf8(title), *d = utf8(def);
  const char* v[4] = {m, t, mask, d};
  dialog_open(window_id(b), CH_DLG_FILE, cb, v, 4);
  free(t);
  free(d);
  RELEASE(b);
  return 1;
}
static cef_dialog_handler_t* CEF_CALLBACK get_fdh(cef_client_t* c) { return &fdh; }

/* ---------- request handler ---------- */
static cef_request_handler_t qh;
// Main frame navigations (and their redirects): the user agent and zoom of the
// target site. Synchronous, before Chromium builds the request headers, but
// after it added the client hints (Sec-CH-UA-Mobile) to the first request: a
// navigation that switches the version starts again with the new user agent
// in effect (plain GETs only: not history navigations, form posts, redirects).
static int CEF_CALLBACK on_before_browse(cef_request_handler_t* s, cef_browser_t* b, cef_frame_t* f,
                                         cef_request_t* r, int gesture, int redirect) {
  if (window_id(b) || !f->is_main(f)) {
    RELEASE(r);
    RELEASE(f);
    RELEASE(b);
    return 0;
  }
  cef_string_userfree_t u = r->get_url(r);
  cef_string_utf8_t u8 = {0};
  if (u) cef_string_utf16_to_utf8(u->str, u->length, &u8);
  if (u) cef_string_userfree_free(u);
  char key[128];
  site_key(u8.str ? u8.str : "", key, sizeof key);
  cef_browser_host_t* host = g_host ? g_host : b->get_host(b);
  const int ua = site_ua(key), switching = ua != (g_ua_mode < 0 ? 0 : g_ua_mode);
  apply_user_agent(host, ua);
  apply_zoom(host, site_zoom(key));
  int restart = 0;
  const int again = g_restart_url && u8.str && strcmp(g_restart_url, u8.str) == 0;
  free(g_restart_url);
  g_restart_url = NULL;
  if (switching && !again && !redirect && g_browser && u8.str) {
    cef_string_userfree_t m = r->get_method(r);
    const int get = !m || (m->length == 3 && m->str[0] == 'G' && m->str[1] == 'E' && m->str[2] == 'T');
    if (m) cef_string_userfree_free(m);
    restart = get && !(r->get_transition_type(r) & TT_FORWARD_BACK_FLAG);
  }
  if (restart) {
    LOG("navigation restarted for the %s%s user agent", ua & UA_MOBILE ? "mobile" : "desktop",
        ua & UA_PLAIN ? " plain" : "");
    g_restart_url = strdup(u8.str);
    // Not at once: a navigation started right after the cancel is dropped.
    post_msg(CH_NAVIGATE, u8.str, (uint32_t)u8.length, 100);
  }
  cef_string_utf8_clear(&u8);
  if (host != g_host) RELEASE(host);
  RELEASE(r);
  RELEASE(f);
  RELEASE(b);
  return restart;  // 1: cancelled
}
// HTTP authentication (server or proxy): the user types name and password in Kodi.
static int CEF_CALLBACK get_auth_credentials(cef_request_handler_t* s, cef_browser_t* b, const cef_string_t* origin,
                                             int proxy, const cef_string_t* host, int port, const cef_string_t* realm,
                                             const cef_string_t* scheme, cef_auth_callback_t* cb) {
  char *h = utf8(host), *r = utf8(realm);
  const char* v[3] = {h, r, proxy ? "1" : "0"};
  dialog_open(window_id(b), CH_DLG_AUTH, cb, v, 3);
  free(h);
  free(r);
  RELEASE(b);
  return 1;
}

// The page's renderer died (crash, out of memory, killed): the view would keep
// its last frame and ignore input. Reload, unless it died again within 15 s.
static void CEF_CALLBACK on_render_process_terminated(cef_request_handler_t* s, cef_browser_t* b,
                                                      cef_termination_status_t status, int code,
                                                      const cef_string_t* err) {
  const int id = window_id(b);
  if (id) {
    if (id == g_window.id) {
      send_view(id, CH_CRASHED, NULL, 0, NULL, 0, 0);
      close_popup();
    }
    RELEASE(b);
    return;
  }
  close_popup();  // the opener's renderer (and its WindowProxy) is gone
  static struct timespec last;
  const int again = last.tv_sec && ms_since(&last) < 15000;
  monotonic_time(&last);
  LOG("renderer terminated (status %d, code %d)%s", (int)status, code, again ? ", again: not reloading" : "");
  send_popup_rect(0, NULL);
  cancel_dialogs(0, 1);
  if (!again) b->reload(b);
  struct ch_flag f = {!again};
  send_msg(CH_CRASHED, &f, sizeof f, NULL, 0, 0);
  RELEASE(b);
}
static cef_request_handler_t* CEF_CALLBACK get_qh(cef_client_t* c) { return &qh; }

/* ---------- page audio ---------- */
// Chromium plays sound through PulseAudio, but LibreELEC's PulseAudio has no
// real output (only a null sink: Kodi holds the HDMI device itself), so the
// page's own sound went nowhere. With an audio handler CEF captures the
// browser's audio instead of playing it, and the addon plays the PCM through a
// Kodi audio stream: Kodi's output device and volume. Media the bridge sends
// to Kodi's player is not affected (Chromium does not play it).
static cef_audio_handler_t ah;
static atomic_int g_audio_channels[2];  // main and popup streams, 0: none
static int CEF_CALLBACK ah_get_parameters(cef_audio_handler_t* s, cef_browser_t* b,
                                          cef_audio_parameters_t* p) {
  (void)s;
  p->channel_layout = CEF_CHANNEL_LAYOUT_STEREO;
  p->sample_rate = 48000;
  p->frames_per_buffer = 1024;  // 21 ms; a packet is 8 KB
  RELEASE(b);
  return 1;
}
static void CEF_CALLBACK ah_started(cef_audio_handler_t* s, cef_browser_t* b,
                                    const cef_audio_parameters_t* p, int channels) {
  (void)s;
  const int id = window_id(b);
  struct ch_audio_format f = {p->sample_rate, channels};
  atomic_store(&g_audio_channels[!!id], channels);
  send_view(id, CH_AUDIO_START, &f, sizeof f, NULL, 0, 0);
  LOG("page audio started: %d Hz, %d channels", p->sample_rate, channels);
  RELEASE(b);
}
static void CEF_CALLBACK ah_packet(cef_audio_handler_t* s, cef_browser_t* b, const float** data,
                                   int frames, int64_t pts) {
  (void)s;
  const int id = window_id(b);
  const int ch = atomic_load(&g_audio_channels[!!id]);
  const size_t plane = (size_t)frames * sizeof(float);
  struct ch_audio_packet h = {frames, ch, pts};
  if (ch > 0 && frames > 0 &&
      sizeof h + plane * (size_t)ch <= CH_MAX_MSG - sizeof(struct ch_msg_header) - sizeof(struct ch_window)) {
    char buf[CH_MAX_MSG];
    memcpy(buf, &h, sizeof h);
    for (int c = 0; c < ch; c++) memcpy(buf + sizeof h + plane * (size_t)c, data[c], plane);
    // Never block the capture thread: a packet the addon cannot take now is dropped.
    send_view(id, CH_AUDIO, buf, (uint32_t)(sizeof h + plane * (size_t)ch), NULL, 0, MSG_DONTWAIT);
  }
  RELEASE(b);
}
static void CEF_CALLBACK ah_stopped(cef_audio_handler_t* s, cef_browser_t* b) {
  (void)s;
  const int id = window_id(b);
  atomic_store(&g_audio_channels[!!id], 0);
  send_view(id, CH_AUDIO_STOP, NULL, 0, NULL, 0, 0);
  LOG("page audio stopped");
  RELEASE(b);
}
static void CEF_CALLBACK ah_error(cef_audio_handler_t* s, cef_browser_t* b, const cef_string_t* msg) {
  (void)s;
  cef_string_utf8_t u = {0};
  if (msg) cef_string_utf16_to_utf8(msg->str, msg->length, &u);
  LOG("page audio error: %s", u.str ? u.str : "");
  cef_string_utf8_clear(&u);
  const int id = window_id(b);
  atomic_store(&g_audio_channels[!!id], 0);
  send_view(id, CH_AUDIO_STOP, NULL, 0, NULL, 0, 0);
  RELEASE(b);
}
static cef_audio_handler_t* CEF_CALLBACK get_ah(cef_client_t* c) { return &ah; }

/* ---------- life span handler ---------- */
static cef_life_span_handler_t lsh;
static int CEF_CALLBACK on_before_popup(cef_life_span_handler_t* s, cef_browser_t* b, cef_frame_t* fr,
                                        int popup_id, const cef_string_t* url, const cef_string_t* name,
                                        cef_window_open_disposition_t disp, int gesture,
                                        const cef_popup_features_t* feat, cef_window_info_t* wi,
                                        cef_client_t** cl, cef_browser_settings_t* bs,
                                        cef_dictionary_value_t** extra, int* no_js) {
  // Let Chromium create the browsing context with its own opener/noopener
  // semantics, rather than making an unrelated browser or following its URL.
  const int allow = gesture && !g_quitting && !window_id(b) && !g_window.host && !g_window.pending;
  if (allow) {
    g_window.pending = popup_id;
    g_window.width = W * 2 / 3;
    g_window.height = H * 4 / 5;
    // Take the opener's effective display settings. Popup navigations may
    // cross sites during sign-in and must keep the inherited settings.
    g_window.zoom_pct = g_zoom_pct;
    g_window.ua_mode = g_ua_mode < 0 ? 0 : g_ua_mode;
    g_window.scale = SCALE;
    g_window.input = (struct view_input){.last_button = -1};
    wi->windowless_rendering_enabled = 1;
    wi->shared_texture_enabled = g_shared_textures;
  }
  RELEASE(fr);
  RELEASE(b);
  return !allow;
}
static void CEF_CALLBACK on_before_popup_aborted(cef_life_span_handler_t* s, cef_browser_t* b, int popup_id) {
  if (!window_id(b) && g_window.pending == popup_id) g_window.pending = 0;
  RELEASE(b);
}
static void CEF_CALLBACK on_after_created(cef_life_span_handler_t* s, cef_browser_t* b) {
  const int id = window_id(b);
  if (id) {
    g_window.pending = 0;
    g_window.id = id;
    g_window.browser = b;
    g_window.host = b->get_host(b);
    if (g_quitting) {
      close_popup();
      return;
    }
    if (g_window.ua_mode) set_user_agent(g_window.host, g_window.ua_mode);
    reset_native_zoom(g_window.host);
    LOG("popup browser %d created", id);
    send_view(id, CH_READY, NULL, 0, NULL, 0, 0);
    lock_dialogs();
    g_dialog_popup = id;
    unlock_dialogs();
    if (g_host) g_host->set_focus(g_host, 0);
    g_window.host->set_focus(g_window.host, 1);
    return;
  }
  g_browser = b;  // keeps the reference CEF passed
  g_host = b->get_host(b);
  g_host->set_focus(g_host, 1);
  apply_user_agent(g_host, site_ua(g_cur_site));  // the start page's site (main())
  LOG("browser created");
  send_msg(CH_READY, NULL, 0, NULL, 0, 0);
}
static void CEF_CALLBACK on_before_close(cef_life_span_handler_t* s, cef_browser_t* b) {
  const int id = window_id(b);
  if (id) {
    cancel_dialogs(id, 0);
    RELEASE(g_window.host);
    RELEASE(g_window.browser);
    g_window.host = NULL;
    g_window.browser = NULL;
    g_window.id = 0;
    g_window.closing = 0;
    if (g_host && !g_quitting) g_host->set_focus(g_host, 1);
    LOG("popup browser %d closed", id);
    send_view(id, CH_CLOSED, NULL, 0, NULL, 0, 0);
    RELEASE(b);
    if (!g_host) cef_quit_message_loop();
    return;
  }
  g_quitting = 1;
  cancel_dialogs(0, 0);
  LOG("browser closed");
  send_msg(CH_CLOSED, NULL, 0, NULL, 0, 0);
  RELEASE(g_host);
  RELEASE(g_browser);
  g_host = NULL;
  g_browser = NULL;
  RELEASE(b);
  if (g_window.host) close_popup();
  else cef_quit_message_loop();
}
static cef_life_span_handler_t* CEF_CALLBACK get_lsh(cef_client_t* c) { return &lsh; }

static cef_client_t client;

// Started as root (by Kodi) with CEFHOST_UID set: become that user before
// anything else, so the whole CEF process tree runs unprivileged and Chromium
// can sandbox its children (it refuses to as root). CEFHOST_GID and
// CEFHOST_GROUPS (comma-separated, e.g. audio and render) come with it.
// Failing to drop is fatal: never go on as root by accident.
#ifndef _WIN32
static void drop_privileges(int argc, char** argv) {
  // Sub-processes (--type=...) inherit the environment, and inside a user
  // namespace they may see uid 0: only the browser process drops.
  for (int i = 1; i < argc; i++)
    if (strncmp(argv[i], "--type=", 7) == 0) return;
  const char* u = getenv("CEFHOST_UID");
  if (getuid() != 0 || !u || !*u) return;
  const uid_t uid = (uid_t)strtoul(u, NULL, 10);
  const gid_t gid = getenv("CEFHOST_GID") ? (gid_t)strtoul(getenv("CEFHOST_GID"), NULL, 10) : (gid_t)uid;
  gid_t groups[16];
  size_t n = 0;
  groups[n++] = gid;
  const char* g = getenv("CEFHOST_GROUPS");
  while (g && *g && n < sizeof groups / sizeof groups[0]) {
    char* end;
    const unsigned long v = strtoul(g, &end, 10);
    if (end == g) break;
    groups[n++] = (gid_t)v;
    g = *end == ',' ? end + 1 : end;
  }
  if (uid == 0 || setgroups(n, groups) != 0 || setresgid(gid, gid, gid) != 0 || setresuid(uid, uid, uid) != 0 ||
      getuid() != uid || geteuid() != uid) {
    LOG("cannot run as uid %u: %s", (unsigned)uid, strerror(errno));
    exit(1);
  }
  // A setuid() clears "dumpable": /proc/self then stays owned by root, and
  // Chromium's namespace sandbox cannot write its children's uid_map.
  prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
}
#endif

// Page languages on the profile's request context (UI thread, before the
// browser is created): Chrome keeps the list in its preferences, which win
// over cef_settings_t.accept_language_list once the profile has them.
static void apply_accept_languages(const char* langs) {
  cef_request_context_t* ctx = cef_request_context_get_global_context();
  if (!ctx) {
    LOG("page languages: no request context");
    return;
  }
  static const char* const prefs[] = {"intl.accept_languages", "intl.selected_languages"};
  for (size_t i = 0; i < sizeof prefs / sizeof *prefs; i++) {
    cef_string_t name = {0}, val = {0}, err = {0};
    set_str(&name, prefs[i], strlen(prefs[i]));
    if (ctx->base.has_preference(&ctx->base, &name)) {
      cef_value_t* v = cef_value_create();
      set_str(&val, langs, strlen(langs));
      v->set_string(v, &val);
      const int ok = ctx->base.set_preference(&ctx->base, &name, v, &err);  // takes the reference to v
      cef_string_utf8_t e = {0};
      if (err.length) cef_string_utf16_to_utf8(err.str, err.length, &e);
      LOG("page languages: %s=%s %s%s", prefs[i], langs, ok ? "set" : "FAILED ", e.str ? e.str : "");
      cef_string_utf8_clear(&e);
    }
    cef_string_clear(&name);
    cef_string_clear(&val);
    cef_string_clear(&err);
  }
  ctx->base.base.release(&ctx->base.base);
}

#ifdef _WIN32
// Chromium's profile preference feeds the same constrained trust anchors as
// CACertificates policy. Do not modify the Windows certificate store.
static void apply_user_certificates(void) {
  const wchar_t* path = _wgetenv(L"KODIWEB_CA_FILE");
  cef_value_t* list = NULL;
  if (path && *path) {
    FILE* f = _wfopen(path, L"rb");
    if (f) {
      const size_t limit = 8 * 1024 * 1024;
      char* data = malloc(limit + 1);
      if (data) {
        const size_t len = fread(data, 1, limit + 1, f);
        if (!ferror(f) && len <= limit) {
          cef_string_t json = {0};
          set_str(&json, data, len);
          cef_value_t* root = cef_parse_json(&json, JSON_PARSER_RFC);
          cef_string_clear(&json);
          if (root && root->get_type(root) == VTYPE_DICTIONARY) {
            cef_dictionary_value_t* dict = root->get_dictionary(root);
            cef_string_t key = {0};
            set_str(&key, "CACertificates", sizeof("CACertificates") - 1);
            if (dict->get_type(dict, &key) == VTYPE_LIST) {
              cef_value_t* value = dict->get_value(dict, &key);
              list = value->copy(value);
              RELEASE(value);
            }
            cef_string_clear(&key);
            RELEASE(dict);
          }
          if (root) RELEASE(root);
        }
        free(data);
      }
      fclose(f);
    }
    if (!list) LOG("could not load the certificates folder policy");
  }
  cef_request_context_t* ctx = cef_request_context_get_global_context();
  if (ctx) {
    static const char pref[] = "certificates.ca_certificates";
    cef_string_t name = {0}, error = {0};
    set_str(&name, pref, sizeof pref - 1);
    if (ctx->base.can_set_preference(&ctx->base, &name)) {
      if (!ctx->base.set_preference(&ctx->base, &name, list, &error))
        LOG("could not apply the certificates folder preference");
    } else if (list) {
      LOG("the certificates folder preference is managed or unavailable");
      RELEASE(list);
    }
    cef_string_clear(&name);
    cef_string_clear(&error);
    ctx->base.base.release(&ctx->base.base);
  } else if (list) {
    RELEASE(list);
  }
}
#endif

// CEFHOST_SWITCHES (e.g. a line in cefhost.env): extra Chromium switches for
// the browser process, "--name" or "--name=value", separated by spaces.
static cef_app_t g_app;
static void CEF_CALLBACK on_before_command_line_processing(cef_app_t* self, const cef_string_t* process_type,
                                                           cef_command_line_t* cl) {
  // Ozone headless has no input devices, so pages would match (pointer: none)
  // and (hover: none). We do drive a mouse cursor (remote, air mouse), so tell
  // Blink there is a fine pointer that hovers (ui::PointerType kPointerFineType
  // = 4, ui::HoverType kHoverHoverType = 2). It matters: YouTube treats a
  // desktop browser without a pointer as a bot and stops serving video after
  // ~30-45 s ("attestation required"). A --blink-settings in CEFHOST_SWITCHES
  // replaces this one.
  {
    static const char kName[] = "blink-settings";
    static const char kValue[] =
        "primaryPointerType=4,availablePointerTypes=4,primaryHoverType=2,availableHoverTypes=2";
    cef_string_t k = {0}, v = {0};
    set_str(&k, kName, strlen(kName));
    set_str(&v, kValue, strlen(kValue));
    cl->append_switch_with_value(cl, &k, &v);
    cef_string_utf16_clear(&k);
    cef_string_utf16_clear(&v);
  }
  // libcef's media bridge: sites in compatibility mode (their media and
  // codecs are Chromium's, not Kodi's); see compat_load().
  if (g_compat_list[0]) {
    cef_string_t k = {0}, v = {0};
    set_str(&k, "kodi-compat-sites", 17);
    set_str(&v, g_compat_list, strlen(g_compat_list));
    cl->append_switch_with_value(cl, &k, &v);
    cef_string_utf16_clear(&k);
    cef_string_utf16_clear(&v);
  }
  const char* s = getenv("CEFHOST_SWITCHES");
  char tok[512];
  while (s && *s) {
    while (*s == ' ') s++;
    size_t n = strcspn(s, " ");
    if (n && n < sizeof tok) {
      memcpy(tok, s, n);
      tok[n] = 0;
      char* name = tok;
      while (*name == '-') name++;
      char* eq = strchr(name, '=');
      if (eq) *eq = 0;
      cef_string_t k = {0}, v = {0};
      set_str(&k, name, strlen(name));
      if (eq) {
        set_str(&v, eq + 1, strlen(eq + 1));
        cl->append_switch_with_value(cl, &k, &v);
      } else {
        cl->append_switch(cl, &k);
      }
      LOG("switch --%s%s%s", name, eq ? "=" : "", eq ? eq + 1 : "");
      cef_string_utf16_clear(&k);
      cef_string_utf16_clear(&v);
    }
    s += n;
  }
  RELEASE(cl);
}

#ifdef _WIN32
CEF_BOOTSTRAP_EXPORT int RunConsoleMain(int argc, char** argv, void* sandbox, cef_version_info_t* version) {
  cef_main_args_t args = {GetModuleHandleW(NULL)};
#else
int main(int argc, char** argv) {
  drop_privileges(argc, argv);
  cef_main_args_t args = {argc, argv};
  void* sandbox = NULL;
#endif
  cef_api_hash(CEF_API_VERSION, 0);
  int code = cef_execute_process(&args, NULL, sandbox);
  if (code >= 0) return code;  // sub-process

  char exe[4096] = {0}, dir[4096], tmp[4200];
#ifdef _WIN32
  const char* cmd = getenv("CEFHOST_COMMAND_PIPE");
  const char* events = getenv("CEFHOST_EVENT_PIPE");
  if (!sandbox || !cmd || !events || !getenv("CEFHOST_PROFILE")) return 1;
  g_command_pipe = (HANDLE)(uintptr_t)strtoull(cmd, NULL, 10);
  g_event_pipe = (HANDLE)(uintptr_t)strtoull(events, NULL, 10);
  if (GetFileType(g_command_pipe) != FILE_TYPE_PIPE || GetFileType(g_event_pipe) != FILE_TYPE_PIPE)
    return 1;
  SetHandleInformation(g_command_pipe, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(g_event_pipe, HANDLE_FLAG_INHERIT, 0);
  wchar_t path[4096];
  DWORD length = GetModuleFileNameW(NULL, path, 4096);
  if (!length || length >= 4096 ||
      !WideCharToMultiByte(CP_UTF8, 0, path, -1, exe, sizeof exe, NULL, NULL)) return 1;
  strcpy(dir, exe);
  *strrchr(dir, '\\') = 0;
#else
  // Browser process: drop everything inherited from Kodi except stdio and the socket.
  for (int fd = CH_FD + 1; fd < 4096; fd++) close(fd);
  setvbuf(stderr, NULL, _IOLBF, 0);

  readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  strcpy(dir, exe);
  *strrchr(dir, '/') = 0;

  // Development switches: NAME=value lines in cefhost.env next to cefhost
  // (e.g. CEFHOST_GEOMETRY=js, CEFHOST_GEOMETRY_LOG=1) override the environment.
  snprintf(tmp, sizeof tmp, "%s/cefhost.env", dir);
  FILE* envf = fopen(tmp, "r");
  if (envf) {
    char line[512];
    while (fgets(line, sizeof line, envf)) {
      line[strcspn(line, "\r\n")] = 0;
      char* eq = strchr(line, '=');
      if (line[0] == '#' || !eq) continue;
      *eq = 0;
      setenv(line, eq + 1, 1);
      LOG("cefhost.env: %s=%s", line, eq + 1);
    }
    fclose(envf);
  }
#endif

  if (getenv("CEFHOST_W")) W = atoi(getenv("CEFHOST_W"));
  if (getenv("CEFHOST_H")) H = atoi(getenv("CEFHOST_H"));
  if (getenv("CEFHOST_SCALE")) g_base_scale = (float)atof(getenv("CEFHOST_SCALE"));
  if (g_base_scale < 0.1f) g_base_scale = 1.0f;
  SCALE = g_base_scale;
  const char* software_frames = getenv("CEFHOST_SOFTWARE_FRAMES");
  g_shared_textures = !software_frames || atoi(software_frames) == 0;
  g_video_hole = getenv("KODI_VIDEO_HOLE") && atoi(getenv("KODI_VIDEO_HOLE")) > 0;
  g_log_geom = getenv("CEFHOST_GEOMETRY_LOG") != NULL;
  geometry_init();
  if (getenv("CEFHOST_ZOOM") && atoi(getenv("CEFHOST_ZOOM")) > 0) g_default_zoom = clamp_zoom(atoi(getenv("CEFHOST_ZOOM")));
  g_default_mobile = getenv("CEFHOST_MOBILE") && atoi(getenv("CEFHOST_MOBILE")) > 0;
  if (getenv("CEFHOST_SITES")) snprintf(g_sites_path, sizeof g_sites_path, "%s", getenv("CEFHOST_SITES"));
  sites_load();
  compat_load(getenv("CEFHOST_COMPAT_SITES"));
  if (getenv("CEFHOST_DOWNLOADS") && *getenv("CEFHOST_DOWNLOADS"))
    snprintf(g_dl_dir, sizeof g_dl_dir, "%s", getenv("CEFHOST_DOWNLOADS"));
  {
    // The start page's zoom from the first frame on (OnBeforeBrowse may come
    // after the browser's first screen info).
    site_key(getenv("CEFHOST_URL") ? getenv("CEFHOST_URL") : "", g_cur_site, sizeof g_cur_site);
    apply_zoom(NULL, site_zoom(g_cur_site));
  }
  // strdup: Chromium modifies the environment during cef_initialize().
  const char* url = strdup(getenv("CEFHOST_URL") ? getenv("CEFHOST_URL") : "https://www.youtube.com/");
  const char* profile = getenv("CEFHOST_PROFILE") ? strdup(getenv("CEFHOST_PROFILE")) : NULL;

  cef_settings_t st;
  memset(&st, 0, sizeof st);
  st.size = sizeof st;
#ifdef _WIN32
  LOG("sandbox on (CEF bootstrap)");
#else
  int sndbuf = 32 * 1024;  // queued frames pin dmabufs: keep the queue short
  setsockopt(CH_FD, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
  // Sandboxed children (seccomp-bpf, namespaces) unless we still run as root
  // (started by hand, or without CEFHOST_UID), where Chromium refuses it.
  // CEFHOST_NO_SANDBOX=1 turns it off for debugging.
  st.no_sandbox = getuid() == 0 || (getenv("CEFHOST_NO_SANDBOX") && atoi(getenv("CEFHOST_NO_SANDBOX")) > 0);
  LOG("sandbox %s (uid %u)", st.no_sandbox ? "off" : "on", (unsigned)getuid());
  set_str(&st.browser_subprocess_path, exe, strlen(exe));
#endif
  st.windowless_rendering_enabled = 1;
  st.log_severity = LOGSEVERITY_WARNING;
  set_str(&st.resources_dir_path, dir, strlen(dir));
  snprintf(tmp, sizeof tmp, "%s/locales", dir);
  set_str(&st.locales_dir_path, tmp, strlen(tmp));
  snprintf(tmp, sizeof tmp, "%s", profile ? profile : "/storage/.kodi/userdata/addon_data/script.cefbrowser/profile");
  set_str(&st.root_cache_path, tmp, strlen(tmp));
  snprintf(tmp, sizeof tmp, "%s/cef.log", profile ? profile : "/tmp");
  set_str(&st.log_file, tmp, strlen(tmp));
  // Chromium's own desktop user agent with our product token after Chrome's,
  // as Electron does: "... Chrome/158.0.0.0 KodiWeb/0.1.0 Safari/537.36".
  // Only the product part: a whole user_agent (or --user-agent) makes Chromium
  // blank the high-entropy client hints (architecture, full version list, form
  // factors). The platform part and client hints stay native. Sites in compatibility
  // mode get it without the token (apply_user_agent).
  snprintf(tmp, sizeof tmp, "Chrome/%d.0.0.0 " KODIWEB_UA_TOKEN, cef_version_info(4));  // CHROME_VERSION_MAJOR
  set_str(&st.user_agent_product, tmp, strlen(tmp));
  // CEFHOST_ACCEPT_LANG (the addon's "page languages", e.g. "uk,en-US,en"):
  // Accept-Language and navigator.languages. Also set as preferences on the
  // profile before the browser starts (apply_accept_languages): the profile
  // keeps its own list, which this setting alone would not change.
  const char* accept_lang = getenv("CEFHOST_ACCEPT_LANG");
  if (accept_lang && *accept_lang) set_str(&st.accept_language_list, accept_lang, strlen(accept_lang));
  // CEFHOST_POLICY_DIR: Chrome policies (a directory with managed/*.json; on
  // Linux CEF takes chrome_policy_id as that path). The addon puts the user's
  // CA certificates there (CACertificates).
  const char* policy_dir = getenv("CEFHOST_POLICY_DIR");
  if (policy_dir && *policy_dir) {
    set_str(&st.chrome_policy_id, policy_dir, strlen(policy_dir));
    LOG("policies from %s", policy_dir);
  }

  INIT_BASE(g_app, cef_app_t);
  g_app.on_before_command_line_processing = on_before_command_line_processing;
  if (!cef_initialize(&args, &st, &g_app, sandbox)) {
    LOG("cef_initialize failed");
    return 1;
  }
#ifdef _WIN32
  if (g_geom_read) g_geom_thread = CreateThread(NULL, 0, geometry_thread, NULL, 0, NULL);
#endif
  // (The URL can be a long data: URL, e.g. the addon's favorites screen.)
  LOG("initialized: url=%.160s%s size=%dx%d scale=%.2f zoom=%d%% %s", url, strlen(url) > 160 ? "..." : "", W, H,
      SCALE, g_default_zoom, g_default_mobile ? "mobile" : "desktop");

  INIT_BASE(rh, cef_render_handler_t);
  rh.get_view_rect = get_view_rect;
  rh.get_screen_info = get_screen_info;
  rh.on_paint = on_paint;
  rh.on_accelerated_paint = on_accel;
  rh.on_popup_show = on_popup_show;
  rh.on_popup_size = on_popup_size;
  INIT_BASE(dh, cef_display_handler_t);
  dh.on_console_message = on_console;
  dh.on_title_change = on_title;
  dh.on_address_change = on_address;
  dh.on_fullscreen_mode_change = on_fullscreen;
  INIT_BASE(lh, cef_load_handler_t);
  lh.on_loading_state_change = on_loading_state;
  lh.on_load_end = on_load_end;
  INIT_BASE(lsh, cef_life_span_handler_t);
  lsh.on_before_popup = on_before_popup;
  lsh.on_before_popup_aborted = on_before_popup_aborted;
  lsh.on_after_created = on_after_created;
  lsh.on_before_close = on_before_close;
  INIT_BASE(ah, cef_audio_handler_t);
  ah.get_audio_parameters = ah_get_parameters;
  ah.on_audio_stream_started = ah_started;
  ah.on_audio_stream_packet = ah_packet;
  ah.on_audio_stream_stopped = ah_stopped;
  ah.on_audio_stream_error = ah_error;
  INIT_BASE(qh, cef_request_handler_t);
  qh.on_before_browse = on_before_browse;
  qh.get_auth_credentials = get_auth_credentials;
  qh.on_render_process_terminated = on_render_process_terminated;
  INIT_BASE(jh, cef_jsdialog_handler_t);
  jh.on_jsdialog = on_jsdialog;
  jh.on_before_unload_dialog = on_before_unload;
  jh.on_reset_dialog_state = on_reset_dialog_state;
  INIT_BASE(fdh, cef_dialog_handler_t);
  fdh.on_file_dialog = on_file_dialog;
  INIT_BASE(dlh, cef_download_handler_t);
  dlh.can_download = can_download;
  dlh.on_before_download = on_before_download;
  dlh.on_download_updated = on_download_updated;
  INIT_BASE(client, cef_client_t);
  client.get_download_handler = get_dlh;
  client.get_jsdialog_handler = get_jh;
  client.get_dialog_handler = get_fdh;
  client.get_request_handler = get_qh;
  client.get_render_handler = get_rh;
  client.get_display_handler = get_dh;
  client.get_load_handler = get_lh;
  client.get_life_span_handler = get_lsh;
  client.get_audio_handler = get_ah;

#ifdef _WIN32
  HANDLE thread = CreateThread(NULL, 0, reader_thread, NULL, 0, NULL);
  if (!thread) {
    cef_shutdown();
    return 1;
  }
  CloseHandle(thread);
#else
  pthread_t th;
  pthread_create(&th, NULL, reader_thread, NULL);
#endif

  cef_window_info_t wi;
  memset(&wi, 0, sizeof wi);
  wi.size = sizeof wi;
  wi.windowless_rendering_enabled = 1;
  wi.shared_texture_enabled = g_shared_textures;
  cef_browser_settings_t bs;
  memset(&bs, 0, sizeof bs);
  bs.size = sizeof bs;
  bs.windowless_frame_rate = 60;
  // Opaque, also in hole mode: viz clears the video holes to transparent
  // (apply_video_hole.py), and an opaque page hides Kodi's video wherever the
  // page clips it (overflow, rounded boxes) even on pages without a
  // background. CEFHOST_TRANSPARENT=1: the old transparent background.
  bs.background_color = g_video_hole && getenv("CEFHOST_TRANSPARENT") ? 0x00000000 : 0xFFFFFFFF;
  if (accept_lang && *accept_lang) apply_accept_languages(accept_lang);
#ifdef _WIN32
  apply_user_certificates();
#endif
  cef_string_t u = {0};
  set_str(&u, url, strlen(url));
  if (!cef_browser_host_create_browser(&wi, &client, &u, &bs, NULL, NULL)) {
    LOG("create_browser failed");
    return 1;
  }
  cef_run_message_loop();
  LOG("shutdown");
  cef_shutdown();
#ifdef _WIN32
  if (g_geom_write) CloseHandle(g_geom_write);
  if (g_geom_thread) {
    WaitForSingleObject(g_geom_thread, INFINITE);
    CloseHandle(g_geom_thread);
  }
  if (g_geom_read) CloseHandle(g_geom_read);
#endif
  return 0;
}
