#!/bin/sh
# On the box: (optionally restart Kodi,) open the browser at URL, wait, screenshot, show logs.
# usage: open.sh URL [SECS] [restart]
URL=$1; SECS=${2:-10}
K="python3 /storage/spike/kjson.py"
if [ "$3" = restart ]; then systemctl restart kodi; sleep 12; fi
L=$(wc -l < /storage/.kodi/temp/kodi.log)
rm -f /storage/screenshots/*.png
$K Addons.ExecuteAddon "{\"addonid\":\"script.cefbrowser\",\"params\":[\"$URL\"]}" >/dev/null
sleep $SECS
$K GUI.GetProperties '{"properties":["currentwindow"]}'
$K Input.ExecuteAction '{"action":"screenshot"}' >/dev/null; sleep 2
ls /storage/screenshots/
tail -n +$L /storage/.kodi/temp/kodi.log | grep -a -E "cefbrowser|ERROR|error" | grep -v "Exists - Error" | cut -c25-230 | head -${LINES_MAX:-25}
grep "^\[cefhost\]" /storage/.kodi/userdata/addon_data/script.cefbrowser/cefhost.log | tail -5
