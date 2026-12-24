"""On the box: install a copy of Chorus (Kodi's default web interface) with a "Web browser remote"
menu item that opens webinterface.cefbrowser.

Chorus has no setting for links to other pages, so the copy goes to the home addons folder with
a higher version; Kodi then uses it instead of the built-in one (same addon id). Re-run it after
a LibreELEC update that changes Chorus. Undo: rm -rf /storage/.kodi/addons/webinterface.default
and restart Kodi.

usage: python3 patch_chorus.py
       python3 patch_chorus.py --in-place DIR   (image build: patch DIR itself, version unchanged)
"""
import os, re, shutil, sys

SRC = "/usr/share/kodi/addons/webinterface.default"
DST = "/storage/.kodi/addons/webinterface.default"
REMOTE = "/addons/webinterface.cefbrowser/"
MARK = "/* kodiweb: browser remote */"

IN_PLACE = len(sys.argv) == 3 and sys.argv[1] == "--in-place"
if IN_PLACE:
    SRC = DST = sys.argv[2]
else:
    if os.path.isdir(DST):
        shutil.rmtree(DST)
    shutil.copytree(SRC, DST)

js_path = os.path.join(DST, "js", "kodi-webinterface.js")
js = open(js_path, encoding="utf-8").read()
if IN_PLACE and MARK in js:
    print("patch_chorus: already patched", DST)
    sys.exit(0)


def patch(old, new):
    global js
    if js.count(old) != 1:
        sys.exit("patch_chorus: Chorus changed, cannot find: " + old.splitlines()[0])
    js = js.replace(old, new)


# Route #browser-remote -> the remote page (a full page load, it is not part of Chorus).
patch('''      "addon/execute/:id": "execute"
    };''', '''      "addon/execute/:id": "execute",
      "browser-remote": "browserRemote" %s
    };''' % MARK)
patch('''  API = {
    list: function(type) {
      return new AddonApp.List.Controller({''', '''  API = {
    browserRemote: function() { %s
      window.location.href = "%s";
    },
    list: function(type) {
      return new AddonApp.List.Controller({''' % (MARK, REMOTE))
# Main menu item, after "Add-ons" and its children (inserted before "Thumbs up").
patch('''      nav.push({
        id: 41,''', '''      nav.push({ %s
        id: 79,
        title: "Web browser remote",
        path: 'browser-remote',
        icon: 'mdi-action-language',
        classes: 'nav-browser-remote',
        parent: 0
      });
      nav.push({
        id: 41,''' % MARK)
open(js_path, "w", encoding="utf-8").write(js)

if IN_PLACE:
    print("patch_chorus: patched", DST)
    sys.exit(0)

# Higher version than the built-in copy, so Kodi picks this one.
xml_path = os.path.join(DST, "addon.xml")
xml = open(xml_path, encoding="utf-8").read()
xml, n = re.subn(r'(<addon[^>]*?\bversion=")([^"]+)(")', lambda m: m.group(1) + m.group(2) + ".1" + m.group(3), xml, count=1)
if n != 1:
    sys.exit("patch_chorus: no version in addon.xml")
open(xml_path, "w", encoding="utf-8").write(xml)
print("patch_chorus: installed", DST, re.search(r'<addon[^>]*?\bversion="([^"]+)"', xml).group(1))
