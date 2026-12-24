# KodiWeb on desktop Linux

This builds a private x86-64 installation of Kodi 21.3 Omega with the same
[KodiWeb patches](../cefbrowser/kodi-patches/README.md) and browser/media
addons used by the LibreELEC image. The default desktop build uses X11
(including XWayland) and OpenGL ES.

## Build and run

Install Kodi's Linux build dependencies as listed in the [Kodi 21.3 Linux
build guide](https://github.com/xbmc/xbmc/blob/21.3-Omega/docs/README.Linux.md).
Use CMake 3.x with HTTPS support, Ninja, a C/C++ compiler, Python 3 with
its development headers, SWIG, and Java 17. Kodi 21.3's bundled PCRE 8
still needs a policy removed in CMake 4, and its Python bindings generator
does not work with Java 25.
On distributions with several JREs, pass
`-DJava_JAVA_EXECUTABLE=/path/to/java-17/bin/java` to the build script.

Use the Kodi **21.3-Omega** source archive and the existing
[patched CEF runtime](../cef-patches/README.md), including matching `include/`
headers and `cef/libcef.so` next to the `.pak` files, `locales/`, and
SwiftShader files. Install any missing shared libraries reported by
`ldd /path/to/runtime/cef/libcef.so` on the machine that will run Kodi.

```sh
bash linux/build.sh /path/to/kodi-21.3-Omega.tar.gz /path/to/runtime "$HOME/kodiweb-linux"
KODI_DATA="$HOME/kodiweb-linux/profile" "$HOME/kodiweb-linux/install/bin/kodi"
```

The script uses the specified work directory for source, build, and install
files, and does not install into a system prefix. Additional arguments are
passed to Kodi's CMake configure step. Use a new work directory if the source
archive or patch stack changes.

Open **Add-ons → Program add-ons → Web Browser**. For Kodi-managed page video,
enable **Settings → Services → Control → Allow remote control from
applications on this system**: the media bridge connects to Kodi's local
JSON-RPC server on TCP 9090. The bundled web remote is also available through
Kodi's HTTP server when that server is enabled.

The browser keeps its Chromium profile under
`$KODI_DATA/userdata/addon_data/script.cefbrowser/profile`. Its home and XDG
configuration, data, and cache paths are also in that addon's own data
directory. They do not use the installed Chromium profile.

## Graphics and media

In the browser's advanced settings, **Browser frame transfer** defaults to
**Auto**. It tries DMA-BUF first and reopens the current page once using
software copy if CEF returns CPU-composited frames, Kodi cannot import a
buffer, or the browser fails to produce a usable frame at startup.
**Hardware copy** requires DMA-BUF; **Software
copy** uses shared-memory BGRA uploads from the start. Software copy uses
SwiftShader for browser compositing so the patched media bridge can still
display Kodi's video inside the page.

On desktop X11 the compositor controls display outputs, so Kodi cannot use
its GBM-only HDCP control there. Protected playback and hardware decoding
still depend on the platform and driver.
