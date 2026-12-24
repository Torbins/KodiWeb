#!/bin/bash
# On the dev VM: build the KodiWeb LibreELEC Generic x86_64 image.
# Expects $LE/kodiweb/{src,runtime,package} (stage.py uploads src and package,
# fetch_runtime.py the CEF runtime). The image lands in $LE/target/.
set -e
LE=${LE:-$HOME/le-12.2.1}
cd "$LE"
export LE="$PWD"
echo IMAGE_START $(date -Is)

# Fonts for the browser (fonts.txt, checked SHA-256; kept between builds).
bash kodiweb/fontlist/fetch_fonts.sh kodiweb/fonts || { echo IMAGE_FAIL fonts; exit 1; }

# The kodiweb package and the Kodi patches it needs.
rm -rf packages/mediacenter/kodiweb
cp -r kodiweb/package packages/mediacenter/kodiweb
cp kodiweb/src/cefbrowser/kodi-patches/kodi-999.*-kodiweb-*.patch packages/mediacenter/kodi/patches/

# distributions/LibreELEC/options sets ADDITIONAL_PACKAGES="" (an env var is
# overridden); .libreelec/options in the tree is read after it.
mkdir -p .libreelec
touch .libreelec/options
sed -i '/^ADDITIONAL_PACKAGES=/d' .libreelec/options
echo 'ADDITIONAL_PACKAGES="kodiweb"' >> .libreelec/options

sg docker -c 'docker build -q -t libreelec-jammy tools/docker/jammy' >/dev/null || { echo IMAGE_FAIL docker; exit 1; }
# kodiweb's sources live outside its package directory, so LibreELEC's build
# stamps don't see changes there: always rebuild it.
sg docker -c 'docker run --rm --log-driver none -v "$LE:/build" -w /build \
  -e PROJECT=Generic -e DEVICE=Generic -e ARCH=x86_64 \
  -e BUILDER_NAME=kodiweb \
  libreelec-jammy sh -c "scripts/clean kodiweb && make image"' || rc=$?
rc=${rc:-0}
echo IMAGE_EXIT=$rc $(date -Is)
ls -la target/ 2>/dev/null | tail -5
exit $rc
