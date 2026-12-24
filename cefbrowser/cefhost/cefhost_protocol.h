/* Wire protocol between the Kodi addon (script.cefbrowser) and cefhost.
 *
 * Transport: an AF_UNIX SOCK_SEQPACKET socketpair created by the addon; the
 * cefhost end is inherited as fd 3. One packet = one message:
 *   struct ch_msg_header + payload (header.len bytes).
 * FRAME messages carry DMA-BUF planes or a sealed BGRA buffer via SCM_RIGHTS.
 * Strings are UTF-8, not NUL-terminated (length = header.len).
 * Coordinates sent to cefhost are in frame pixels (physical), cefhost scales
 * them to CSS pixels.
 */
#ifndef CEFHOST_PROTOCOL_H
#define CEFHOST_PROTOCOL_H

#include <stdint.h>

#define CH_FD 3
#define CH_MAX_MSG 65536
#define CH_FRAME_MAX_BYTES (128u * 1024 * 1024)
#define CH_FRAME_BGRA 0  /* one sealed memfd, tightly packed premultiplied BGRA */
#define CH_FRAME_D3D11 1 /* Windows only: read-only shared texture snapshot */

enum ch_msg_type {
  /* cefhost -> addon */
  CH_FRAME = 1,   /* struct ch_frame + fds */
  CH_STATE = 2,   /* struct ch_state */
  CH_TITLE = 3,   /* string */
  CH_URL = 4,     /* string */
  CH_EDIT = 5,    /* struct ch_edit + current value string: focused field wants text */
  CH_READY = 6,   /* browser created */
  CH_CLOSED = 7,  /* browser closed, cefhost exits */
  CH_VIDEO_RECT = 8, /* struct ch_rect: main video element (frame pixels), w=0: none.
                        flags CH_RECT_VIZ: from viz (the video hole is composited
                        there), so w=0 means "not visible", not "not found" */
  CH_MEDIA_STATE = 9, /* struct ch_media_state: main video element state, on change */
  CH_SITE = 10,       /* struct ch_site + site key string: page zoom and version of the
                         committed main frame's site, on navigation and on change */
  CH_DOWNLOAD = 11,   /* struct ch_download + file path: a download started, progressed
                         (percent changed) or ended */
  CH_POPUP = 12,      /* struct ch_rect: popup widget (<select> list, date picker,
                         autofill) in frame pixels, w=0: hidden */
  CH_POPUP_FRAME = 13, /* struct ch_frame + fds: a frame of the popup widget */
  CH_DIALOG = 14,     /* struct ch_dialog + strings: the page asks the user (reply:
                         CH_DIALOG_REPLY with the same id) */
  CH_CRASHED = 15,    /* struct ch_flag: the page's renderer died, value 1: reloaded */
  CH_AUDIO_START = 16, /* struct ch_audio_format: the page's sound starts (Chromium's own
                          output, captured instead of played; see cefhost.c "page audio") */
  CH_AUDIO = 17,      /* struct ch_audio_packet + planar float PCM */
  CH_AUDIO_STOP = 18, /* the page's sound stopped */
  CH_WINDOW = 19,     /* struct ch_window + payload: traffic for a browser popup window.
                         CH_READY/CH_CLOSED open/close it; CH_URL contains only its origin.
                         Frame, widget, edit, dialog, audio and crash messages are scoped to it. */

  /* addon -> cefhost */
  CH_RESIZE = 100,     /* struct ch_size */
  CH_KEY = 101,        /* struct ch_key */
  CH_MOUSE_MOVE = 102, /* struct ch_point */
  CH_CLICK = 103,      /* struct ch_point */
  CH_WHEEL = 104,      /* struct ch_wheel */
  CH_SELECT = 105,     /* OK pressed: edit focused text field or press Enter.
                          Optional struct ch_flag value=1: only edit, never press Enter
                          (after a pointer click) */
  CH_TEXT = 106,       /* string: replace focused field's value and submit */
  CH_NAVIGATE = 107,   /* string: URL */
  CH_BACK = 108,
  CH_FORWARD = 109,
  CH_RELOAD = 110,
  CH_STOP = 111,
  CH_HIDDEN = 112,     /* struct ch_flag: page hidden (window not visible) */
  CH_ZOOM = 113,       /* struct ch_zoom: zoom of the current site, remembered for it */
  CH_QUIT = 114,
  CH_INVALIDATE = 115, /* repaint the whole view (a new Kodi view has no frame) */
  CH_MEDIA = 116,      /* struct ch_media_cmd: control the main video element */
  CH_MOUSE = 117,      /* struct ch_mouse: real mouse (move, button down/up) */
  CH_INSERT_TEXT = 118, /* string: type text into the focused field at the caret (IME commit) */
  CH_VIDEO_PLANE = 119, /* string: overlay plane id of the video Kodi plays (from its
                           cefbridge:// socket name), empty: none or unknown */
  CH_MOBILE = 120,      /* struct ch_flag: 1 mobile, 0 desktop version of the current
                           site (remembered for it, the page is reloaded), -1: default */
  CH_DOWNLOAD_CANCEL = 121, /* struct ch_flag: id of the download to cancel */
  CH_DIALOG_REPLY = 122, /* struct ch_dialog (kind: 1 OK, 0 cancel) + strings */
  CH_TEXT_SUBMIT = 123,  /* string: fill a popup's focused field and press Enter */
  CH_RELEASE_FRAME = 124, /* Windows: uint64_t section handle, duplicated by Kodi */
};

/* CH_WINDOW in either direction. Commands for an obsolete id are ignored.
   Addon commands include resize, input, invalidation, and CH_QUIT (close just
   this popup). CH_DIALOG_REPLY still uses the session-wide dialog id. */
struct ch_window {
  int32_t id;  /* CEF browser identifier, positive */
  uint32_t type;
};

/* Dialogs: the strings after struct ch_dialog are NUL-terminated, in this order.
   Request                                        Reply (OK)
   ALERT, CONFIRM, PROMPT: origin, message, default text   PROMPT: text
   BEFOREUNLOAD: message, "1" if reloading                 -
   AUTH: host, realm, "1" if a proxy                       user, password
   FILE: mode (cef_file_dialog_mode_t), title,             path (one per string)
         extensions (".jpg|.png", empty: any), default path */
enum ch_dialog_kind {
  CH_DLG_ALERT = 0,
  CH_DLG_CONFIRM = 1,
  CH_DLG_PROMPT = 2,
  CH_DLG_BEFOREUNLOAD = 3,
  CH_DLG_AUTH = 4,
  CH_DLG_FILE = 5,
};
enum { CH_FILE_OPEN = 0, CH_FILE_OPEN_MULTIPLE = 1, CH_FILE_OPEN_FOLDER = 2, CH_FILE_SAVE = 3 }; /* = cef_file_dialog_mode_t */
struct ch_dialog {
  uint32_t id;
  int32_t kind; /* enum ch_dialog_kind; in a reply: 1 OK, 0 cancel */
};

struct ch_msg_header {
  uint32_t type;
  uint32_t len;
};

struct ch_frame {
  int32_t width, height;           /* buffer (coded) size */
  int32_t vis_x, vis_y, vis_w, vis_h; /* page content inside the buffer */
  uint32_t fourcc;    /* DRM fourcc or CH_FRAME_BGRA for software frames */
  uint32_t nplanes;   /* number of fds attached */
  uint64_t modifier;  /* DRM_FORMAT_MOD_INVALID (0x00ffffffffffffff) = implicit */
  uint32_t stride[4];
  uint32_t offset[4];
};

/* Windows sends a mapping or read-only DXGI handle in the cefhost process.
 * Kodi duplicates it before acknowledging the snapshot. */
struct ch_windows_frame {
  struct ch_frame info;
  uint64_t section;
};

struct ch_state {
  int32_t loading, can_back, can_forward;
};

struct ch_edit {
  int32_t password;
  int32_t multiline;
};

struct ch_size {
  int32_t width, height; /* frame pixels */
  float scale;           /* base device scale factor (cefhost multiplies it by the page zoom) */
};

/* Key: Windows virtual key code + X11 keycode (evdev + 8). */
struct ch_key {
  int32_t vk;
  int32_t native;
  int32_t modifiers; /* cef_event_flags_t */
};

struct ch_point {
  int32_t x, y;
};

enum ch_mouse_type {
  CH_MOUSE_MOVED = 0,
  CH_MOUSE_DOWN = 1,
  CH_MOUSE_UP = 2,
  CH_MOUSE_LEAVE = 3,
};

/* Real mouse event. cefhost counts clicks (double/triple click). */
struct ch_mouse {
  int32_t type;    /* enum ch_mouse_type */
  int32_t x, y;    /* frame pixels */
  int32_t button;  /* down/up: 0 left, 1 middle, 2 right (cef_mouse_button_type_t) */
  int32_t buttons; /* buttons held after the event: bit 0 left, 1 middle, 2 right */
};

struct ch_wheel {
  int32_t x, y, dx, dy;
};

struct ch_flag {
  int32_t value;
};

enum { CH_RECT_VIZ = 1 };
struct ch_rect {
  int32_t x, y, w, h;
  int32_t flags; /* CH_RECT_* */
};

struct ch_audio_format {
  int32_t sample_rate;
  int32_t channels; /* 1 mono, 2 stereo: FL FR, ... (Chromium's channel order) */
};

/* Followed by `channels` planes of `frames` floats each (-1..1). */
struct ch_audio_packet {
  int32_t frames;
  int32_t channels;
  int64_t pts_ms; /* capture time, milliseconds */
};

struct ch_media_state {
  int32_t has_video;
  int32_t paused, ended, fullscreen; /* fullscreen: the page is in element fullscreen */
  double time, duration;             /* seconds; duration < 0: unknown or live */
};

enum ch_media_op {
  CH_MEDIA_TOGGLE = 1,  /* play/pause */
  CH_MEDIA_PLAY,
  CH_MEDIA_PAUSE,
  CH_MEDIA_SEEK_REL,    /* arg: seconds */
  CH_MEDIA_SEEK_TO,     /* arg: seconds */
  CH_MEDIA_FULLSCREEN,  /* toggle element fullscreen of the player */
  CH_MEDIA_EXIT_FULLSCREEN,
  CH_MEDIA_WAKE,        /* pointer activity over the video: shows the page's player UI */
  /* Kodi's player changed on its own (its OSD, remote apps): follow it unless the
     page itself just changed state (then this is the echo of the page's command). */
  CH_MEDIA_KODI_PAUSE,
  CH_MEDIA_KODI_PLAY,
  CH_MEDIA_KODI_SEEK,   /* arg: seconds */
};

struct ch_media_cmd {
  int32_t op; /* enum ch_media_op */
  int32_t reserved;
  double arg;
};

/* Per-site settings (cefhost keeps them in CEFHOST_SITES): a site is the
   registrable domain of the page (www.youtube.com, m.youtube.com: youtube.com),
   so the mobile and desktop hosts of a site share them. Defaults: CEFHOST_ZOOM
   (percent), CEFHOST_MOBILE (0/1). */
struct ch_zoom {
  int32_t percent; /* page zoom in percent, 0: back to the default */
};

/* Downloads go to CEFHOST_DOWNLOADS (a file that exists is not overwritten:
   "name (1).ext"). */
enum ch_download_state {
  CH_DL_STARTED = 0,
  CH_DL_PROGRESS = 1,
  CH_DL_DONE = 2,
  CH_DL_FAILED = 3,   /* interrupted: network, disk full, ... (reason: cef_download_interrupt_reason_t) */
  CH_DL_CANCELED = 4,
};
struct ch_download {
  uint32_t id;
  int32_t state;   /* enum ch_download_state */
  int32_t percent; /* -1: unknown (no Content-Length) */
  int32_t reason;  /* CH_DL_FAILED */
  int64_t received, total; /* bytes, total -1: unknown */
};

enum { CH_SITE_ZOOM = 1, CH_SITE_MOBILE = 2 };
struct ch_site {
  int32_t zoom;   /* effective page zoom, percent */
  int32_t mobile; /* effective version: 1 mobile, 0 desktop */
  int32_t custom; /* CH_SITE_*: set for this site, not the default */
};

#endif
