#!/usr/bin/env bash
# Software replug of a Pinnacle box (700|500) by cutting port power with uhubctl.
# Usage: replug.sh [--dry-run] 700|500
# Needs uhubctl (brew install uhubctl) and a hub/port with per-port power switching (PPPS).
# Apple root ports and most cheap hubs (e.g. Terminus FE1.1) cannot switch power: then a manual
# replug is needed (or fx2-restore-vendor for a RAM-only reset).
set -u
dry=0
[ "${1:-}" = "--dry-run" ] && { dry=1; shift; }
box="${1:-}"
case "$box" in
  700) pid=0212 ;;
  500) pid=0213 ;;
  *) echo "usage: $0 [--dry-run] 700|500" >&2; exit 2 ;;
esac
vid=2304

run() { if [ "$dry" = 1 ]; then printf 'DRY-RUN:'; printf ' %q' "$@"; echo; else "$@"; fi; }

if ! command -v uhubctl >/dev/null 2>&1; then
  echo "uhubctl not installed (brew install uhubctl): manual replug of the $box needed."
  [ "$dry" = 1 ] || exit 3
  hub="<hub-location>"; port="<port>"
else
  # Find the hub location and port of the device: uhubctl lists "Current status for hub LOC [...]"
  # followed by "Port N: ... <vid>:<pid> ..." lines. Hubs without PPPS print "ppps" absent in the header.
  listing="$(uhubctl 2>&1)"
  hub=""; port=""; cur=""; curppps=0
  while IFS= read -r line; do
    case "$line" in
      "Current status for hub "*)
        cur="${line#Current status for hub }"; cur="${cur%% *}"
        case "$line" in *ppps*) curppps=1 ;; *) curppps=0 ;; esac ;;
      *"Port "*"${vid}:${pid}"*)
        port="${line#*Port }"; port="${port%%:*}"; hub="$cur"; ppps="$curppps" ;;
    esac
  done <<< "$listing"
  if [ -z "$hub" ]; then echo "box $box (${vid}:${pid}) not found by uhubctl: manual replug needed."; exit 3; fi
  if [ "${ppps:-0}" != 1 ]; then
    echo "hub $hub (port $port) has no per-port power switching: manual replug of the $box needed."
    [ "$dry" = 1 ] || exit 3
  fi
fi

echo "Power-cycling box $box on hub $hub port $port"
run uhubctl -l "$hub" -p "$port" -a off
run sleep 2
run uhubctl -l "$hub" -p "$port" -a on

if [ "$dry" = 1 ]; then
  echo "DRY-RUN: then wait up to 10 s for ${vid}:${pid} to re-enumerate (ioreg -p IOUSB -l -w0 | grep idProduct)"
  exit 0
fi
for _ in 1 2 3 4 5 6 7 8 9 10; do
  sleep 1
  if ioreg -p IOUSB -l -w0 | grep -q "\"idProduct\" = $((16#$pid))"; then
    echo "box $box is back"; exit 0
  fi
done
echo "box $box did not re-enumerate within 10 s" >&2
exit 1
