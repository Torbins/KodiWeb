#!/bin/sh
# On the box: (re)open the browser at URL for SECS, then print the media bridge log,
# renderer crashes and Kodi log lines. Serves /storage/spike on http://127.0.0.1:8765
# (EME needs a secure origin). usage: runtest.sh URL SECS   (N=lines of bridge log)
URL=$1; SECS=$2
P=/storage/.kodi/userdata/addon_data/script.cefbrowser
systemctl is-active drmhttp >/dev/null || systemd-run --unit=drmhttp --working-directory=/storage/spike python3 -m http.server 8765 --bind 127.0.0.1 >/dev/null; sleep 1
python3 /storage/spike/kjson.py JSONRPC.NotifyAll '{"sender":"script.cefbrowser.remote","message":"close"}' >/dev/null; sleep 5
L=$(wc -l < $P/profile/chrome_debug.log); D=$(dmesg | wc -l); KL=$(wc -l < /storage/.kodi/temp/kodi.log)
sh /storage/spike/open.sh "$URL" $SECS >/dev/null
echo "--- bridge"; tail -n +$L $P/profile/chrome_debug.log | grep -a "kodi-bridge" | sed 's/^.*\] \[kodi/[kodi/' | cut -c1-200 | head -${N:-25}
echo "--- crashes"; grep -a "renderer terminated" $P/cefhost.log | tail -1; dmesg | tail -n +$((D+1)) | grep segfault | cut -c1-100
echo "--- kodi"; tail -n +$KL /storage/.kodi/temp/kodi.log | grep -a -i -E "VAAPI|Creating video codec|ERROR|cefbridge.*open" | cut -c25-200 | head -8
python3 /storage/spike/kjson.py Player.GetProperties '{"playerid":1,"properties":["time","speed"]}'
