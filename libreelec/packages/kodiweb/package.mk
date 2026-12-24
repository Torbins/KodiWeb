# SPDX-License-Identifier: GPL-2.0-or-later
# KodiWeb: a Chromium (CEF) web browser inside Kodi.
#
# Installs, into the SYSTEM image:
#   /usr/lib/kodiweb/cef/                      CEF runtime (libcef.so, resources, bundled
#                                              Debian libraries) and cefhost
#   /usr/share/kodi/addons/script.cefbrowser   the browser addon
#   /usr/share/kodi/addons/inputstream.cefbridge  plays page media in Kodi
#   /usr/share/kodi/addons/webinterface.cefbrowser  phone remote
# and patches Chorus (webinterface.default) with a "Web browser remote" menu item.
# The three addons go into addon-manifest.xml as optional system addons: Kodi
# enables them at first start, and users can still disable them.
#
# Needs the patched Kodi (kodi-999.*-kodiweb-*.patch in packages/mediacenter/kodi/patches).
# and adds fonts for web pages (LibreELEC has only Liberation): Noto fonts for more
# scripts, CJK and emoji in /usr/share/fonts/noto, and a fontconfig rule for the CSS
# system UI families (fontconfig/56-kodiweb-ui-fonts.conf).
#
# Sources come from ${ROOT}/kodiweb (filled by build_image.sh, see ../../README.md):
#   kodiweb/src/      the KodiWeb repository's cefbrowser/ and inputstream.cefbridge/
#   kodiweb/runtime/  cef/ (the CEF runtime) and include/ (CEF headers)
#   kodiweb/fonts/    the fonts of ../../fonts/fonts.txt (fetch_fonts.sh, checked SHA-256)

PKG_NAME="kodiweb"
PKG_VERSION="0.1.0"
PKG_LICENSE="GPL-2.0-or-later"
PKG_SITE=""
PKG_URL=""
PKG_DEPENDS_TARGET="toolchain kodi fontconfig xmlstarlet:host"
PKG_LONGDESC="KodiWeb: web browser (Chromium Embedded Framework) inside Kodi"
PKG_TOOLCHAIN="manual"

KODIWEB_DIR="${ROOT}/kodiweb"

unpack() {
  mkdir -p ${PKG_BUILD}
  cp -a ${KODIWEB_DIR}/src/. ${PKG_BUILD}/
}

make_target() {
  local cef=${KODIWEB_DIR}/runtime
  local api=$(grep -o "define CEF_API_VERSION_LAST CEF_API_VERSION_[0-9]*" \
                ${cef}/include/cef_api_versions.h | grep -o "[0-9]*$")
  [ -n "${api}" ] || die "kodiweb: no CEF API version in ${cef}/include"

  ${CC} ${CFLAGS} -std=gnu11 -Wall -Wno-unused-parameter -DCEF_API_VERSION=${api} \
    -DKODIWEB_VERSION=\"${PKG_VERSION}\" \
    -I${cef} -Icefbrowser/cefhost -o cefhost cefbrowser/cefhost/cefhost.c \
    ${LDFLAGS} -L${cef}/cef -Wl,-rpath-link=${cef}/cef -lcef -lpthread -ldl -lm \
    -Wl,--allow-shlib-undefined

  # The addons use the patched Kodi dev-kit from the sysroot (installed by kodi).
  ${CXX} ${CXXFLAGS} -std=c++17 -fPIC -shared -fvisibility=hidden -Wall -Wno-unused-parameter \
    -Icefbrowser/cefhost -o script.cefbrowser.so cefbrowser/script.cefbrowser/src/addon.cpp ${LDFLAGS}

  cp cef-patches/kodi/kodi_bridge_protocol.h inputstream.cefbridge/src/
  ${CXX} ${CXXFLAGS} -std=c++17 -fPIC -shared -fvisibility=hidden -Wall -Wno-unused-parameter \
    -Iinputstream.cefbridge/src -o inputstream.cefbridge.so inputstream.cefbridge/src/main.cpp ${LDFLAGS}
}

makeinstall_target() {
  local cefdir=${INSTALL}/usr/lib/kodiweb/cef
  mkdir -p ${cefdir}
  cp -a ${KODIWEB_DIR}/runtime/cef/. ${cefdir}/
  cp cefhost ${cefdir}/

  local addons=${INSTALL}/usr/share/kodi/addons
  mkdir -p ${addons}/script.cefbrowser ${addons}/inputstream.cefbridge ${addons}/webinterface.cefbrowser
  cp -a cefbrowser/script.cefbrowser/addon.xml cefbrowser/script.cefbrowser/default.py \
        cefbrowser/script.cefbrowser/resources script.cefbrowser.so ${addons}/script.cefbrowser/
  cp -a inputstream.cefbridge/addon.xml inputstream.cefbridge.so ${addons}/inputstream.cefbridge/
  cp -a cefbrowser/webinterface.cefbrowser/addon.xml cefbrowser/webinterface.cefbrowser/index.html \
        cefbrowser/webinterface.cefbrowser/manifest.json cefbrowser/webinterface.cefbrowser/*.png \
        ${addons}/webinterface.cefbrowser/

  # Fonts for web pages, and the license they share.
  mkdir -p ${INSTALL}/usr/share/fonts/noto
  cp -a ${KODIWEB_DIR}/fonts/. ${INSTALL}/usr/share/fonts/noto/
  [ -n "$(ls ${INSTALL}/usr/share/fonts/noto/*.tt[fc] 2>/dev/null)" ] || die "kodiweb: no fonts in ${KODIWEB_DIR}/fonts"
  mkdir -p ${INSTALL}/usr/share/fontconfig/conf.avail ${INSTALL}/etc/fonts/conf.d
  cp ${PKG_DIR}/fontconfig/56-kodiweb-ui-fonts.conf ${INSTALL}/usr/share/fontconfig/conf.avail/
  ln -sf ../../../usr/share/fontconfig/conf.avail/56-kodiweb-ui-fonts.conf ${INSTALL}/etc/fonts/conf.d/

  # For post_install, which runs on the assembled image.
  mkdir -p ${INSTALL}/usr/share/kodiweb
  cp cefbrowser/chorus/patch_chorus.py ${INSTALL}/usr/share/kodiweb/
}

post_install() {
  # kodi (a dependency) is in the image already: patch its Chorus and manifest.
  python3 ${INSTALL}/usr/share/kodiweb/patch_chorus.py --in-place \
    ${INSTALL}/usr/share/kodi/addons/webinterface.default

  local manifest=${INSTALL}/usr/share/kodi/system/addon-manifest.xml
  for addon in inputstream.cefbridge script.cefbrowser webinterface.cefbrowser; do
    xmlstarlet ed -L -d "/addons/addon[text()='${addon}']" ${manifest}
    xmlstarlet ed -L --subnode "/addons" -t elem -n "addon" -v "${addon}" \
      -i "/addons/addon[text()='${addon}']" -t attr -n "optional" -v "true" ${manifest}
  done
}
