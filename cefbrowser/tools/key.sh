#!/bin/sh
# On the box: send Kodi actions (Input.ExecuteAction names), then screenshot.  usage: key.sh action [action...]
K="python3 /storage/spike/kjson.py"
for a in "$@"; do
  case $a in
    sleep*) sleep ${a#sleep} ;;
    *) $K Input.ExecuteAction "{\"action\":\"$a\"}" >/dev/null; sleep 0.3 ;;
  esac
done
rm -f /storage/screenshots/*.png
sleep 1; $K Input.ExecuteAction '{"action":"screenshot"}' >/dev/null; sleep 2; ls /storage/screenshots/
