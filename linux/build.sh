#!/usr/bin/env bash
# Build and install an isolated desktop Linux KodiWeb into WORK/install.
set -euo pipefail

if (( $# < 3 )); then
  echo "Usage: bash linux/build.sh KODI_21_3_TARBALL PATCHED_CEF_RUNTIME WORK [CMAKE_OPTIONS...]" >&2
  exit 2
fi

repo=$(cd "$(dirname "$0")/.." && pwd)
archive=$(realpath -e "$1")
cef=$(realpath -e "$2")
mkdir -p "$3"
work=$(realpath -e "$3")
shift 3

api=$(sed -n 's/^#define CEF_API_VERSION_LAST CEF_API_VERSION_\([0-9]*\)$/\1/p' \
  "$cef/include/cef_api_versions.h")
if [[ -z "$api" || ! -r "$cef/cef/libcef.so" ]]; then
  echo "Expected matching CEF headers in include/ and the patched runtime in cef/." >&2
  exit 1
fi

patches=("$repo"/cefbrowser/kodi-patches/kodi-999.*.patch "$repo"/linux/kodi-*.patch)
source_tree="$work/source"
source_id=$(sha256sum "$archive" "${patches[@]}" | cut -d ' ' -f1)
if [[ -e "$source_tree" ]]; then
  if [[ ! -f "$source_tree/.kodiweb-source" || $(cat "$source_tree/.kodiweb-source") != "$source_id" ]]; then
    echo "Existing source tree does not match the archive and patch stack. Use a new work directory." >&2
    exit 1
  fi
else
  mkdir "$source_tree"
  tar -xf "$archive" --strip-components=1 -C "$source_tree"
  for patch in "${patches[@]}"; do
    git -C "$source_tree" apply "$patch"
  done
  printf '%s\n' "$source_id" > "$source_tree/.kodiweb-source"
fi

build="$work/build"
prefix="$work/install"
cmake -S "$source_tree" -B "$build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCORE_PLATFORM_NAME=x11 -DAPP_RENDER_SYSTEM=gles -DENABLE_GOLD=OFF \
  -DCMAKE_DISABLE_FIND_PACKAGE_ClangFormat=ON \
  -DENABLE_INTERNAL_FFMPEG=ON -DENABLE_INTERNAL_FMT=ON -DENABLE_INTERNAL_NFS=ON \
  -DENABLE_INTERNAL_PCRE=ON -DENABLE_INTERNAL_TAGLIB=ON -DENABLE_TESTING=OFF "$@" \
  -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_DATAROOTDIR=share
cmake --build "$build" --parallel "${JOBS:-$(nproc)}"
cmake --install "$build"

addons="$prefix/share/kodi/addons"
sdk="$source_tree/xbmc/addons/kodi-dev-kit/include"
host_src="$repo/cefbrowser/cefhost"
browser_src="$repo/cefbrowser/script.cefbrowser"
bridge_src="$repo/inputstream.cefbridge"
remote_src="$repo/cefbrowser/webinterface.cefbrowser"
browser="$addons/script.cefbrowser"
bridge="$addons/inputstream.cefbridge"
remote="$addons/webinterface.cefbrowser"
runtime="$browser/cef"
mkdir -p "$runtime" "$bridge" "$remote"
cp -r "$browser_src"/{addon.xml,default.py,resources} "$browser/"
cp "$bridge_src/addon.xml" "$bridge/"
cp "$remote_src"/*.{xml,html,json,png} "$remote/"
tar -C "$cef/cef" --exclude='./cefhost' --exclude='./cefhost.env' --exclude='./libcef.so.pre-*' -cf - . \
  | tar -C "$runtime" -xf -

"${CC:-cc}" -O2 -std=gnu11 -DCEF_API_VERSION="$api" -I"$cef" \
  "$host_src/cefhost.c" -o "$runtime/cefhost" -L"$runtime" -lcef -pthread -ldl -lm \
  -Wl,--allow-shlib-undefined
"${CXX:-c++}" -O2 -std=c++17 -fPIC -shared -fvisibility=hidden -I"$sdk" -I"$host_src" \
  "$browser_src/src/addon.cpp" -o "$browser/script.cefbrowser.so" -pthread -ldl
"${CXX:-c++}" -O2 -std=c++17 -fPIC -shared -fvisibility=hidden -I"$sdk" -I"$repo/cef-patches/kodi" \
  "$bridge_src/src/main.cpp" -o "$bridge/inputstream.cefbridge.so" -pthread -ldl

python3 - "$prefix/share/kodi/system/addon-manifest.xml" <<'PY'
import sys
import xml.etree.ElementTree as ET

manifest = ET.parse(sys.argv[1])
root = manifest.getroot()
for addon in ("script.cefbrowser", "inputstream.cefbridge", "webinterface.cefbrowser"):
    if not any(node.text == addon for node in root.findall("addon")):
        ET.SubElement(root, "addon", optional="true").text = addon
ET.indent(root)
manifest.write(sys.argv[1], encoding="utf-8", xml_declaration=True)
PY

chorus="$addons/webinterface.default"
if [[ -f "$chorus/js/kodi-webinterface.js" ]] &&
   ! grep -Fq '/* kodiweb: browser remote */' "$chorus/js/kodi-webinterface.js"; then
  python3 "$repo/cefbrowser/chorus/patch_chorus.py" --in-place "$chorus"
fi
printf 'Run: KODI_DATA=%q %q\n' "$work/profile" "$prefix/bin/kodi"
