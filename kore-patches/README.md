# Kore patches: Kodi web browser

[Kore](https://github.com/xbmc/Kore) is Kodi's Android remote. This
optional patch adds two things for KodiWeb (`script.cefbrowser`):

* **Web browser** in Kore's side menu, right under *Remote*.
  * It shows the browser remote (address bar, touchpad, keyboard, video controls) from the Web Browser Remote addon (`webinterface.cefbrowser`), inside Kore.
  * It signs in with the media center's saved web server user name and password.
  * If the addon is missing, it says so.
* A share target, **Open in Kodi browser**.
  * Open a page in the phone's browser, tap **Share**, then tap **Open in Kodi browser** (it has Kore's icon).
  * The page opens in Kodi's web browser, or loads in it if it is already open. Kore then shows its Web browser screen.
  * Shared text without a link is opened as a search.

Kore's normal remote also drives the browser: D-pad, OK, Back, the context menu (browser menu), and text entry when a page field opens Kodi's keyboard.

How sharing works: Kore calls `Addons.ExecuteAddon("script.cefbrowser", ["url=<percent-encoded address>"])`. The address is encoded because Kodi splits script arguments at commas.

## Files
* `0001-open-shared-web-pages-in-kodi-browser.patch`: the change against Kore `5c686f66`.
  * `ShareBrowserActivity`, plus its manifest entry.
  * `ui/sections/browser/` (`BrowserActivity`, `BrowserRemoteFragment`, a WebView of `/addons/webinterface.cefbrowser/`), plus its drawer entry and icon.
  * Strings.
  * `Addons.ExecuteAddon(addonId, params...)`.
  * `ShareOpenActivity.extractUriFromIntent` made protected.
* `build_kore.py`: optionally builds the debug APK on an SSH build host with Kore's Dockerfile, then downloads it.

## Build
From the KodiWeb checkout:

```sh
git clone https://github.com/xbmc/Kore.git Kore
git -C Kore checkout --detach 5c686f66235eb5b4bd606c01772da9daf1957c14
git -C Kore apply ../kore-patches/0001-open-shared-web-pages-in-kodi-browser.patch
(cd Kore && ./gradlew assembleDebug)
```

For the local Gradle build, use JDK 17 and the Android SDK. The APK is
written to `Kore/app/build/outputs/apk/debug/`. On Windows use `gradlew.bat`.

To build via Docker on an SSH host, install `paramiko`, add the host key to
`~/.ssh/known_hosts`, set `VM` and `VM_USER`, and run
`python kore-patches/build_kore.py`. It uses SSH keys or optional `VM_PW`,
stages the patched checkout (including its Git metadata for Gradle's
version calculation) in `~/kore`, and writes
`kore-patches/kore-kodiweb-debug.apk`.

## Install
The APK is signed with a debug key and keeps Kore's package name (`org.xbmc.kore`), because Kore's content-provider authority is fixed. Uninstall Kore from Google Play or F-Droid first, then install the APK. You have to add the Kodi host again. Later builds of this APK install over each other.

On Kodi, Kore needs the web server and, for live updates,
*Allow remote control from applications on other systems*. Both are in
**Settings → Services → Control**. The Web browser screen needs the bundled
Web Browser Remote addon installed and enabled.
