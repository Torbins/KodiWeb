# KodiWeb

KodiWeb brings a Chromium-based web browser into Kodi. It runs in a Kodi
window and works with the usual remote controls, a mouse and keyboard, or
a phone. Supported page video can use Kodi's player and hardware decoding
while the page's controls stay on screen.

## Build and install

KodiWeb requires patched **Kodi 21.3 Omega** and **Chromium Embedded
Framework (CEF) 158**. Choose a build for your platform:

| Platform | Build guide |
| --- | --- |
| LibreELEC 12.2.1 Generic x86-64 | [Build a LibreELEC image](libreelec/README.md) |
| Desktop Linux x86-64 (X11/OpenGL ES) | [Build a private Kodi installation](linux/README.md) |
| Windows x64 (Direct3D 11) | [Build a portable Kodi installation](windows/README.md) |

The [CEF guide](cef-patches/README.md) identifies the source revision and
patches. These addons rely on the [Kodi patch stack](cefbrowser/kodi-patches/README.md)
and are not drop-in addons for stock Kodi.

## Use the browser

* Open **Add-ons → Program add-ons → Web Browser**. Browser settings cover
  the start page, favorites, search engine, page languages and zoom. The
  browser keeps its own profile under Kodi's
  `userdata/addon_data/script.cefbrowser/`.
* For Kodi-managed page video, enable **Allow remote control from applications
  on this system** in Kodi's **Settings → Services → Control**. The browser
  and media bridge use Kodi's local JSON-RPC service on TCP port 9090.
* For phone controls, enable Kodi's web server and choose **Web browser
  remote** in Chorus, or visit `/addons/webinterface.cefbrowser/` on that
  web server. An optional [Kore patch](kore-patches/README.md) adds the
  same controls to the Android app and lets you share links to KodiWeb.

Chromium handles protected sites using Widevine where supported. The
browser's **Compatibility mode sites** setting can keep selected hosts
on Chromium's playback path. Site support, available codecs and output
protection vary by platform and hardware.

## Project layout

* `cefbrowser/`: CEF host, Kodi browser addon, web remote and Chorus integration.
* `inputstream.cefbridge/`: Kodi inputstream addon for the browser's media stream.
* `cef-patches/`: Chromium/CEF integration and media bridge.
* `libreelec/`, `linux/`, `windows/`: platform builds and packaging.
* `kore-patches/`: optional Android remote integration.

## Licensing

The KodiWeb addons and the LibreELEC package declare **GPL-2.0-or-later**;
see [COPYING](COPYING) for the GPL version 2 text. Upstream projects and
runtime components have their own licenses and notices. The source tree
does not include the CEF runtime or the Widevine CDM.
