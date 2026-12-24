# Opens the browser window. The window is implemented by this addon's native
# VFS part; listing cefbrowser://open/ blocks until the browser is closed. If the
# browser is open already, it loads the address instead (and returns at once).
#
# Arguments: an address (URL, host name or search), or "url=<percent-encoded
# address>". Kodi splits script arguments at commas, also inside quotes
# (Addons.ExecuteAddon -> RunAddon -> RunScript): remote apps should send the
# encoded form; plain arguments are joined back with commas.
#
# "action=clear_cookies" / "action=reset_profile": the buttons in the addon
# settings (Privacy): delete the browser's cookies, or all its browsing data.
#
# "nowplaying=<file>" "title=<title>" (both percent-encoded): from the browser
# while Kodi plays a page video (cefbridge://...): gives Kodi's playing item the
# page title, which remote apps show instead of the socket name. Kodi's
# JSON-RPC cannot change the playing item; Player.updateInfoTag can.
import json
import os
import sys
import time
import urllib.parse

import xbmc
import xbmcaddon
import xbmcgui
import xbmcvfs

ADDON = xbmcaddon.Addon()
DATA = xbmcvfs.translatePath(ADDON.getAddonInfo("profile"))
PROFILE = os.path.join(DATA, "profile")  # cefhost's profile (root_cache_path)


def browser_running():
    if os.name == "nt":
        return xbmcvfs.exists("cefbrowser://active/")
    for pid in os.listdir("/proc"):
        if pid.isdigit():
            try:
                with open("/proc/%s/comm" % pid) as f:
                    if f.read().strip() == "cefhost":
                        return True
            except OSError:
                pass
    return False


def close_browser():
    """Closes the browser (its files are in use while it runs); True when it is gone."""
    if not browser_running():
        return True
    xbmc.executeJSONRPC(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "JSONRPC.NotifyAll",
                                    "params": {"sender": "script.cefbrowser.remote", "message": "close"}}))
    for _ in range(100):
        if not browser_running():
            return True
        time.sleep(0.1)
    return False


def remove(path):
    if os.path.isdir(path) and not os.path.islink(path):
        for name in os.listdir(path):
            remove(os.path.join(path, name))
        os.rmdir(path)
    elif os.path.lexists(path):
        os.remove(path)


def clear(action):
    dialog = xbmcgui.Dialog()
    if action == "clear_cookies":
        heading, text, done = ("Delete cookies",
                               "Delete the browser's cookies? You will be signed out of web sites.",
                               "Cookies deleted")
    else:
        heading, text, done = ("Delete all browsing data",
                               "Delete everything the browser keeps: cookies, sign-ins, saved site data, cache, "
                               "history and the downloaded DRM module? Favorites and settings stay.",
                               "Browsing data deleted")
    if browser_running():
        text += " The browser will be closed."
    if not dialog.yesno(heading, text, nolabel="Cancel", yeslabel="Delete"):
        return
    if not close_browser():
        dialog.ok(heading, "The browser did not close: nothing was deleted.")
        return
    try:
        if action == "clear_cookies":
            for parent in (("Default",), ("Default", "Network")):
                for name in ("Cookies", "Cookies-journal"):
                    remove(os.path.join(PROFILE, *parent, name))
        else:
            # The directory stays: it belongs to the browser's own user.
            if os.path.isdir(PROFILE):
                for name in os.listdir(PROFILE):
                    remove(os.path.join(PROFILE, name))
            remove(os.path.join(DATA, "last_page.txt"))
    except OSError as e:
        xbmc.log("cefbrowser: %s failed: %s" % (action, e), xbmc.LOGERROR)
        dialog.ok(heading, "Could not delete everything: %s" % e)
        return
    xbmc.log("cefbrowser: %s done" % action, xbmc.LOGINFO)
    dialog.notification("Web browser", done, xbmcgui.NOTIFICATION_INFO, 4000)


def now_playing(file, title):
    player = xbmc.Player()
    # The page video may have ended, or another item taken over, meanwhile.
    if not player.isPlayingVideo() or player.getPlayingFile() != file:
        return
    item = xbmcgui.ListItem(label=title, path=file)
    item.getVideoInfoTag().setTitle(title)
    player.updateInfoTag(item)


def open_browser(url):
    player = xbmc.Player()
    if player.isPlaying() and not xbmcvfs.exists("cefbrowser://active/"):
        # Kodi may restore its previous window when playback stops. Let it
        # finish before the native session shows the browser window.
        player.stop()
    xbmcvfs.listdir("cefbrowser://open/?url=" + urllib.parse.quote(url, safe=""))


args = sys.argv[1:]
if args and args[0] in ("action=clear_cookies", "action=reset_profile"):
    clear(args[0][len("action="):])
elif len(args) == 2 and args[0].startswith("nowplaying=") and args[1].startswith("title="):
    now_playing(urllib.parse.unquote(args[0][len("nowplaying="):]), urllib.parse.unquote(args[1][len("title="):]))
else:
    if args and args[0].startswith("url="):
        url = urllib.parse.unquote_plus(args[0][4:])
    else:
        url = ",".join(args)
    open_browser(url)
