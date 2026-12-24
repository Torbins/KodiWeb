# Kodi 21.3 patches for KodiWeb

Apply `kodi-999.*.patch` in filename order to Kodi `21.3-Omega`. The
[desktop Linux](../../linux/README.md), [Windows](../../windows/README.md)
and [LibreELEC](../../libreelec/README.md) builds do this and apply any
additional platform patches from their own directories.

`kodi-999.01-kodiweb-browser-support.patch`:

* Addon GUI API 5.16.0: `kodi::gui::CWindow::SetControlPosition()`. The browser
  addon moves its `videowindow` under the page's `<video>` element.
* JSON-RPC 13.6.0: `Player.Open` option `"windowed": true`. Bridge playback
  starts without switching to fullscreen.

`kodi-999.02-kodiweb-stale-open.patch`:

* JSON-RPC 13.7.0: `Player.Open` option `"requirepath": "<local path>"`.
  `Player.Open` only queues the request for the GUI thread. If the path is gone
  by the time the request runs, Kodi drops it. Without this, a stale request
  stops the current video and shows "Playback failed". The media bridge passes
  local stream endpoint, which is removed when the bridge abandons the stream.

`kodi-999.03-kodiweb-addon-fullscreen.patch`:

* `ACTION_SHOW_GUI` (the "fullscreen" key) is offered to an active addon window
  first. The browser uses it for page (element) fullscreen, keeping the page's
  player UI. Other addon windows don't handle it, and Kodi switches to
  fullscreen video as before.

`kodi-999.04-kodiweb-raw-mouse.patch`:

* Addon GUI API 5.17.0: `kodi::gui::CWindow::OnMouseEvent(event, button, x, y)`.
  Kodi offers each raw mouse event (move, button down, button up, wheel notch
  as a button down) at screen pixels to the active window or dialog first
  (`CGUIWindow::OnRawMouseEvent`). When the addon returns true, Kodi makes no
  mouse actions for the event. Kodi's own mouse actions report a click only on
  release and a drag only after a threshold, and addon windows get no pointer
  position with them. The browser needs the real presses, releases and
  positions for web pages (text selection, sliders, double clicks).

`kodi-999.05-kodiweb-subpixel-mouse.patch`:

* The libinput pointer keeps the fractional part of each motion delta for
  the next event. Kodi truncated every delta to whole pixels, so a slowly moved
  mouse (libinput's acceleration is below 1 at low speed) or a high resolution
  mouse did not move the pointer at all.

`kodi-999.06-kodiweb-jsonrpc-tcp-race.patch`:

* Fixes a crash in Kodi's JSON-RPC TCP server (port 9090), segfaulting in
  `CTCPServer::Announce` on the announcement thread. The server thread
  erased and deleted clients in `m_connections` while `Announce()` iterated
  over the vector with no lock. A client that sends a request causing an
  announcement and hangs up at once, like `JSONRPC.NotifyAll` from the
  browser's session teardown or from `kjson.py`, could hit it. The clients
  are now shared pointers, the vector changes only under a lock, and
  `Announce()` sends to a copy. `CTCPClient::Send()` stops on errors.

`kodi-999.07-kodiweb-output-protection.patch`:

* JSON-RPC 13.8.0: `System.GetOutputProtection` returns the DRM connector Kodi
  drives (`connector` such as `HDMI-A-2`, `type` such as `HDMI-A` or `DP`) and
  its HDCP state (`hdcp`: `unsupported`, `undesired`, `desired` or `enabled`),
  read live from the kernel's "Content Protection" connector property.
  `System.SetOutputProtection {"hdcp": true|false}` requests HDCP or turns it
  off. It fails when the output has no such property (driver or chip without
  HDCP).
* HDCP only on the output Kodi drives: on GBM that is one connector, the
  Monitor setting (Settings > System > Display), else the first connected one,
  picked at DRM init. The other outputs never get a request. The kernel keeps
  the property across Kodi restarts and turns HDCP back on by itself on an
  output left at "Desired", e.g. the previous monitor after the user picked
  another one, or after a crash. So at DRM init Kodi resets it to "Undesired"
  on every connector where it is on.
* Kodi is DRM master, so only it can set the property. The value goes into
  Kodi's next atomic commit, as a modeset (i915 treats a change as one; the
  mode stays the same). A GUI redraw is queued so the commit comes soon.
* The browser's Widevine CDM host uses this to report the real link and its
  HDCP state (`../../cef-patches/apply_output_protection.py`).

`kodi-999.08-kodiweb-stream-volume.patch`:

* JSON-RPC 13.9.0: `Player.SetStreamVolume {"playerid": 1, "volume": 0..1}`.
  The volume of the player's own audio stream (`IAEStream::SetVolume`), on top
  of the master volume (`Application.SetVolume`), which it does not change.
  `IPlayer::SetStreamVolume` goes through VideoPlayer to `CAudioSinkAE`,
  which keeps it for audio streams it creates later. `OpenFile` resets it to
  1: Kodi reuses the player object for the next file.
* The browser's media bridge uses it to follow the page element's volume and
  mute (Chromium passes 0 for a muted element). Passthrough audio is not
  scaled.

`kodi-999.09-kodiweb-mouse-jitter-filter.patch`:

* Settings > System > Input > "Filter mouse jitter" (`input.mousejitterfilter`,
  off by default, shown on GBM builds only: setting condition `have_gbm`). When
  on, the libinput pointer drops each motion of less than a pixel, as stock
  Kodi did before 999.05. The pointer of an air mouse then stays put while it
  is held still. The cost: slow movements of a regular mouse may not move the
  pointer.
* The setting and its strings live in `settings.xml` and `strings.po`, so
  `deploy_kodi.py` bind-mounts those too.

`kodi-999.10-kodiweb-fullscreen-refresh-rate.patch`:

* `JSONRPC.NotifyAll` from `script.cefbrowser` with message `refresh-rate`:
  while the browser's page is fullscreen, switch the display to the
  same-size mode whose refresh rate is closest to the playing video's
  (or twice it), and restore the GUI mode when the page exits
  fullscreen. Windowed bridge playback never qualifies for the
  player's own refresh adjustment (windowed opens have
  `fullscreen=false`), so without this 59.94fps video judders on a
  165Hz GUI grid. Only actual fullscreen transitions notify — inline
  previews and ads never switch the display. Respects the
  adjust-refresh-rate setting. The closest-refresh search (instead of
  the stock whitelist picker) finds e.g. 60.00Hz for 59.94fps on
  displays with no 59.94Hz mode at the GUI size.

## Deploy a Kodi build to a LibreELEC development device

With the [LibreELEC build](../../libreelec/README.md) available over SSH,
the optional `deploy_kodi.py` helper installs its patched Kodi onto an existing
LibreELEC 12.2.1 development device. It expects the build host's
`build.LibreELEC-Generic.x86_64-12.2-devel/install_pkg/kodi-*/` output.
Set `VM`, `VM_USER`, and `BOX` as described in the LibreELEC guide, then run:

```sh
python cefbrowser/kodi-patches/deploy_kodi.py --restart
```

Use `--restart` whenever `kodi.bin` changed. It unmounts the old bind mount
before Kodi starts. Without it, the running mount still points at the old
binary.

This copies the patched Kodi binary, GUI manifest, input settings and strings
to `/storage/kodiweb/`, then bind-mounts them over the read-only originals from a
`kodi.service` drop-in (`/storage/.config/system.d/kodi.service.d/kodiweb.conf`).
To undo, delete that file and reboot.

It also replaces the addon dev-kit on the box (`/storage/spike/devkit-kodiweb/include`)
with the patched one from the build, for `../build_on_box.sh`.
