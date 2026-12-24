#!/bin/sh
# On the box: open the browser, kill -9 the cefhost browser process (not its
# renderers), check that Kodi survives the session teardown. Stops at the first
# Kodi crash (5 crashes in 15 min put LibreELEC into safe mode).
# usage: killtest.sh [ROUNDS] [URL] [dismiss]
#   dismiss: after the kill, press Select to close a dialog the page left open
#   (an alert()), so its reply goes to a session that is gone.
ROUNDS=${1:-5}
URL=${2:-file:///storage/spike/mouse.html}
K="python3 /storage/spike/kjson.py"
LOG=/storage/.kodi/temp/kodi.log
KODI=$(pidof kodi.bin)
echo "kodi pid $KODI"
i=1
while [ $i -le $ROUNDS ]; do
  L=$(wc -l < $LOG)
  $K Addons.ExecuteAddon "{\"addonid\":\"script.cefbrowser\",\"params\":[\"$URL\"]}" >/dev/null
  sleep 7
  PID=$(tail -n +$L $LOG | grep -a -o "started cefhost pid [0-9]*" | tail -1 | grep -o "[0-9]*$")
  if [ -z "$PID" ] || [ ! -d /proc/$PID ]; then
    echo "round $i: no cefhost found"; tail -n +$L $LOG | grep -a cefbrowser | cut -c25-200 | tail -5; exit 1
  fi
  kill -9 $PID
  sleep 4
  if [ "$3" = dismiss ]; then
    $K Input.Select >/dev/null
    sleep 2
  fi
  sleep 2
  NOW=$(pidof kodi.bin)
  echo "round $i: killed cefhost $PID, kodi pid ${NOW:-DEAD}"
  tail -n +$L $LOG | grep -a -E "cefbrowser: (cefhost|closing|session)|dialog" | cut -c25-160
  if [ "$NOW" != "$KODI" ]; then
    echo "KODI DIED"; ls -t /storage/.kodi/temp | grep crashlog | head -1; exit 2
  fi
  i=$((i + 1))
done
echo "kodi survived $ROUNDS kills"
