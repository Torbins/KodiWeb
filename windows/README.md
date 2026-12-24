# KodiWeb on Windows x64

The Windows browser addon uses Kodi 21.3 Omega's Direct3D 11 renderer. It
launches CEF through its sandbox bootstrap. The main page and login popups
share D3D11 frame snapshots with Kodi.

Page video is played by Kodi through `inputstream.cefbridge`, as on Linux:
the patched CEF hands demuxed streams to Kodi over a named pipe, and the
video hole in the page shows Kodi's windowed playback underneath. That
needs the patched CEF build below, which also reports the page's video
position from Chromium's compositor.

The addon's **Fonts folder** adds `.ttf`, `.otf`, and `.ttc` files to the
browser's font collection. **Certificates folder** adds `.crt`, `.pem`,
`.cer`, and `.der` certificates to its browser profile. Neither setting
installs fonts or certificates in Windows. Changes apply when the browser
reopens. Kodi's **Settings → System → Input → Filter mouse jitter** is
available for air mice and is off by default.

## Build

Use an x64 Visual Studio C++ toolchain and CMake with a matching Visual
Studio generator. The default is Visual Studio 2026 with CMake 4.2 or later.
Install the Windows SDK 10.0.28000.0, Python 3.12, Git for Windows, and Java
17 or 21. Use the [Kodi 21.3 source
archive](https://github.com/xbmc/xbmc/archive/refs/tags/21.3-Omega.tar.gz)
and a patched Windows x64 CEF 158 build (below) with `include/`,
`Release/`, and `Resources/`. In particular, `Release/` must contain
`libcef.lib`, `libcef.dll`, and `bootstrapc.exe`.

First build the patched CEF (one-time, hours; needs ~100 GB for the sync):

```powershell
$env:vs2026_install = 'C:\Program Files\Microsoft Visual Studio\18\Community'
.\windows\build-cef.ps1 -Work D:\src
```

The build uses the [pinned CEF revision](../cef-patches/README.md).
It prints `CEF_ROOT`, the versioned distribution directory to pass as
`-CefRoot`. Use that directory, which contains `Release` and `Resources`:

```powershell
.\windows\build.ps1 `
  -KodiArchive C:\src\kodi-21.3-Omega.tar.gz `
  -CefRoot '<directory printed as CEF_ROOT>' `
  -Work C:\kw `
  -Python "$env:LOCALAPPDATA\Programs\Python\Python312\python.exe"
```

Use a short work path without spaces. If `cmake` is not on `PATH`, pass its
full executable path with `-CMake`. If CMake finds the wrong Java
installation, pass its executable with `-Java`.

The script applies the KodiWeb patch stack, then uses the
[Kodi Windows dependency scripts](https://github.com/xbmc/xbmc/blob/21.3-Omega/docs/README.Windows.md)
for version-matched packages (including LibXml2) and FFmpeg. Set
`KODI_MIRROR` to a direct Kodi mirror if the default redirects to an
unreachable server. `-UsePreparedDependencies` skips the dependency steps
when they have already run in the same work directory.

## Run

```powershell
& C:\kw\install\kodi.exe -p
```

Open **Add-ons → Program add-ons → Web Browser**. The `-p` flag keeps Kodi's
data in `install\portable_data`. CEF's profile is inside
`portable_data\userdata\addon_data\script.cefbrowser\profile`, separate from
any installed Chromium browser. Use Kodi's local JSON-RPC service when
testing the bundled browser remote. The media bridge also uses that local
service. Leave **Settings → Services → Control → Allow remote control from
applications on this system** enabled.

Enable Kodi's HTTP web server to use **Web browser remote** from Chorus.

Windows uses D3D11 shared frames with a software fallback. The
**Browser frame transfer** setting is available on Linux only.

Kodi selects the video decoder. For GPU decoding, enable **Allow hardware
acceleration - DXVA2** in Kodi's player settings. The browser's automatic
codec filter probes the GPU's DXVA2 decoder profiles (as it probes VA-API
on Linux) and uses the detected hardware support to choose which codecs
to advertise to sites.
