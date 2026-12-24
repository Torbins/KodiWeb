#!/bin/bash
# Downloads the fonts listed in fonts.txt (next to this script) into $1 and
# checks their SHA-256. Files already there with the right hash are kept, so
# it is cheap before every image build. Removes files fonts.txt no longer lists.
#
# usage: fetch_fonts.sh DEST_DIR
set -e
LIST="$(dirname "$(readlink -f "$0")")/fonts.txt"
DEST=${1:?usage: fetch_fonts.sh DEST_DIR}
mkdir -p "$DEST"
keep=()
while read -r sha size name url; do
  case "$sha" in ''|\#*) continue ;; esac
  keep+=("$name")
  f="$DEST/$name"
  if [ -f "$f" ] && echo "$sha  $f" | sha256sum -c --status; then
    continue
  fi
  echo "fetch_fonts: $name ($size bytes)"
  curl -sfL --retry 3 -o "$f.part" "$url" || { echo "fetch_fonts: download failed: $url" >&2; exit 1; }
  if ! echo "$sha  $f.part" | sha256sum -c --status; then
    echo "fetch_fonts: SHA-256 mismatch for $name ($url)" >&2
    rm -f "$f.part"
    exit 1
  fi
  mv "$f.part" "$f"
done < <(tr -d '\r' < "$LIST")
for f in "$DEST"/*; do
  name=$(basename "$f")
  [[ " ${keep[*]} " == *" $name "* ]] || { echo "fetch_fonts: removing $name"; rm -f "$f"; }
done
echo "fetch_fonts: ${#keep[@]} files in $DEST"
