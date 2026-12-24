#!/bin/sh
# Build and install the browser on a LibreELEC development device using Zig.
# Sources are expected in /storage/spike/cefbrowser (this directory).
#   cefhost              -> $RUN/cefhost (next to libcef.so)
#   script.cefbrowser.so -> /storage/.kodi/addons/script.cefbrowser/
set -e
SRC=/storage/spike/cefbrowser
RUN=${RUN:-/storage/spike/run-c2}
CEF=${CEF:-/storage/spike/cef-c2}
ZIG=/storage/spike/zig/zig
# Use a portable x86-64 baseline rather than Zig's native CPU default.
CPU=-mcpu=x86_64_v2
# Kodi 21.3 dev-kit with kodi-patches/ applied (CWindow::SetControlPosition,
# CWindow::OnMouseEvent), installed by kodi-patches/deploy_kodi.py
DEVKIT=/storage/spike/devkit-kodiweb/include
ADDON=/storage/.kodi/addons/script.cefbrowser

API=$(grep -o "define CEF_API_VERSION_LAST CEF_API_VERSION_[0-9]*" "$CEF/include/cef_api_versions.h" | grep -o "[0-9]*$")
$ZIG cc $CPU -O2 -std=gnu11 -Wall -Wno-unused-parameter -DCEF_API_VERSION=$API -I"$CEF" -I$SRC/cefhost \
  -o "$RUN/cefhost" $SRC/cefhost/cefhost.c -L"$RUN" -lcef -lpthread -ldl -lm -Wl,--allow-shlib-undefined
echo "built $RUN/cefhost (CEF API $API)"

mkdir -p $ADDON
rm -rf $ADDON/htdocs  # the remote page moved to webinterface.cefbrowser
cp -r $SRC/script.cefbrowser/addon.xml $SRC/script.cefbrowser/default.py $SRC/script.cefbrowser/resources $ADDON/
$ZIG c++ $CPU -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -Wall -Wno-unused-parameter \
  -I$DEVKIT -I$SRC/cefhost -o $ADDON/script.cefbrowser.so $SRC/script.cefbrowser/src/addon.cpp
echo "built $ADDON/script.cefbrowser.so"

# Phone remote (web interface addon), and Chorus with a menu item for it.
WEB=/storage/.kodi/addons/webinterface.cefbrowser
rm -rf $WEB && mkdir -p $WEB
cp $SRC/webinterface.cefbrowser/addon.xml $SRC/webinterface.cefbrowser/index.html \
  $SRC/webinterface.cefbrowser/manifest.json $SRC/webinterface.cefbrowser/*.png $WEB/
echo "installed $WEB"
python3 $SRC/chorus/patch_chorus.py
