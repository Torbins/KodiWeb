# KodiWeb on LibreELEC (Generic x86-64)

This builds a custom LibreELEC **12.2.1** image. It includes patched Kodi
21.3, the CEF runtime and `cefhost`, the three KodiWeb addons, Noto fonts,
and a **Web browser remote** link in Chorus. The image identifies itself
as **LibreELEC (kodiweb)**. Open **Web Browser** under **Add-ons → Program
add-ons** after installation. Kodi uses `/usr/lib/kodiweb/cef` when the
addon's **CEF directory** setting is empty.

The image does not ship a Widevine CDM. Chromium's component updater can
download it to the browser profile. Protected playback depends on the
site and on the display path's output protection.

## Build the image

Use a Linux host with Docker (the build uses the `docker` group and
LibreELEC's Jammy container), Git, curl and enough disk space for the image
build. Start with a dedicated checkout:

```sh
git clone --branch 12.2.1 --single-branch https://github.com/LibreELEC/LibreELEC.tv.git "$HOME/le-12.2.1"
```

Set `repo` to the absolute path of your KodiWeb checkout and `runtime` to
the staged Linux x86-64 runtime from the [CEF guide](../cef-patches/README.md).
The LibreELEC runtime needs its own copies of shared libraries that the
image lacks, such as X11, ATK, Pango and CUPS, plus their transitive
dependencies. Put the compatible `.so` files in `runtime/cef/` alongside
`libcef.so`. Resolve missing libraries against the target LibreELEC
system, since `ldd` on a full Linux desktop can find libraries the image
doesn't provide.

```sh
export LE="$HOME/le-12.2.1"
stage="$LE/kodiweb"
mkdir -p "$stage/src/cef-patches/kodi"
cp -a "$repo/cefbrowser" "$repo/inputstream.cefbridge" "$stage/src/"
cp "$repo/cef-patches/kodi/kodi_bridge_protocol.h" "$stage/src/cef-patches/kodi/"
cp -a "$repo/libreelec/packages/kodiweb" "$stage/package"
cp -a "$repo/libreelec/fonts" "$stage/fontlist"
cp -a "$runtime" "$stage/runtime"
bash "$repo/libreelec/build_image.sh"
```

These staging commands are for an empty `kodiweb/` directory. For rebuilds,
update the contents of the existing staged directories in place.
`build_image.sh` fetches the pinned fonts, installs the package and Kodi
patches in the LibreELEC tree, sets `ADDITIONAL_PACKAGES` in
`.libreelec/options`, and rebuilds the `kodiweb` package. Find the resulting
`.img.gz` (new install) and `.tar` (update) under `$LE/target/`.

## Optional SSH helpers

The Python scripts require `paramiko` and expect the SSH host keys to be in
your `~/.ssh/known_hosts`. Set `VM` and `VM_USER` for the build host, `BOX`
for a LibreELEC development device where needed, and optionally `LE` to the
absolute path of the LibreELEC checkout on the build host (default
`~/le-12.2.1`). They support SSH keys or passwords supplied via `VM_PW` and
`BOX_PW`.

* `python libreelec/stage.py` uploads source and package files to a build
  host with `$LE/kodiweb/runtime` already in place and starts the build.
  Use `--no-build` to stage only. Build output is in `~/kodiweb_image.log`.
* `python libreelec/fetch_runtime.py` stages a runtime from an existing
  development device with a CEF distribution at `/storage/spike/cef-c2`
  and its extra Linux libraries at `/storage/spike/run-c2`.
* See the [Kodi patch guide](../cefbrowser/kodi-patches/README.md) for
  deploying patched Kodi to an existing development device.
