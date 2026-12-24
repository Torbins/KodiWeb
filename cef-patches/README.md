# Patched Chromium Embedded Framework

KodiWeb targets CEF `8c29be240971eebee960ac92114d3ecccb5780ff` (branch
8127, Chromium `158.0.8127.18`). The patch scripts match source anchors
in that revision. If a script reports a missing anchor, check the CEF
and Chromium revisions and use a clean source tree.

The browser runs in a separate CEF host in windowless mode. Kodi composites
the browser frame into its GUI. When using the media bridge, Chromium sends
demuxed audio and video to `inputstream.cefbridge`, while the Chromium
compositor reports where to place Kodi's video in the page. The browser
process sets up the transport for sandboxed renderers: Unix sockets on
Linux, named pipes on Windows.

## Build on Linux x86-64

Use a build host that meets [CEF's Linux requirements](https://chromiumembedded.github.io/cef/branches_and_building.html),
with Git, curl, Python 3, and room for the Chromium checkout and build
output. A clean sync and first build can take several hours. Install
Chromium's build prerequisites for your host distribution.

Set `repo` to the absolute path of your KodiWeb checkout, then:

```sh
work="$HOME/kodiweb-cef"
mkdir -p "$work"
curl -fL https://raw.githubusercontent.com/chromiumembedded/cef/8c29be240971eebee960ac92114d3ecccb5780ff/tools/automate/automate-git.py \
  -o "$work/automate-git.py"
python3 "$work/automate-git.py" \
  --download-dir="$work/chromium_git" --depot-tools-dir="$work/depot_tools" \
  --branch=8127 --checkout=8c29be240971eebee960ac92114d3ecccb5780ff \
  --x64-build --no-debug-build --no-build --no-distrib --no-chromium-history

src="$work/chromium_git/chromium/src"
export PATH="$work/depot_tools:$PATH"
export GN_DEFINES='use_sysroot=true is_official_build=true proprietary_codecs=true ffmpeg_branding=Chrome chrome_pgo_phase=0 use_thin_lto=false is_cfi=false symbol_level=0'
export GN_OUT_CONFIGS=Release_GN_x64
(cd "$src/cef" && python3 tools/gclient_hook.py)

for patch in headless_gbm kodi_bridge video_hole video_geometry wmpi_restart output_protection; do
  python3 "$repo/cef-patches/apply_$patch.py" "$src" || exit 1
done

autoninja -C "$src/out/Release_GN_x64" cefsimple chrome_sandbox
(cd "$src/cef/tools" && python3 make_distrib.py \
  --output-dir="$work/distrib" --allow-partial --ninja-build \
  --x64-build --minimal --no-docs)
```

Set `dist` to the resulting `*_linux64_minimal` directory under
`$work/distrib`. Stage a runtime with matching headers and binaries:

```sh
runtime="$work/runtime"
mkdir -p "$runtime/cef"
cp -a "$dist/include" "$runtime/"
cp -a "$dist/Release/." "$dist/Resources/." "$runtime/cef/"
cp -a "$dist/LICENSE.txt" "$dist/CREDITS.html" "$runtime/cef/"
```

Pass `runtime` to the [desktop Linux build](../linux/README.md), or stage it
as described in the [LibreELEC guide](../libreelec/README.md). For LibreELEC,
also supply the Linux shared libraries missing from the target image.

## Build on Windows x64

Follow the [Windows build guide](../windows/README.md).
`windows/build-cef.ps1` applies the Windows variants of video geometry,
renderer environment propagation and browser-scoped fonts alongside the
common bridge and video hole code.
