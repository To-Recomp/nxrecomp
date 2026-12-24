#!/usr/bin/env bash
# Fetch the logs (and pictures) of the runs started by run.sh (logs\<time>-<label>\ on the Windows machine).
#
#   tools/windows/fetch-logs.sh [--host win] [--dest nxwin] [--out DIR]
#
#   --out DIR   where to put them (default ${XDG_DATA_HOME:-~/.local/share}/nxrecomp/windows-logs); one folder per run
#
# The pictures are game frames: never commit any of it.
set -euo pipefail
host=win; dest=nxwin; out="${XDG_DATA_HOME:-$HOME/.local/share}/nxrecomp/windows-logs"
while [ $# -gt 0 ]; do
  case "$1" in
    --host) host="$2"; shift 2 ;;
    --dest) dest="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    -h|--help) sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
mkdir -p "$out"
if ssh "$host" "Get-Process nx-game -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Id" | grep -q '[0-9]'; then
  echo "[logs] the game is still running on $host: the logs below are partial"
fi
for attempt in 1 2 3; do
  rsync -az "$host:$dest/logs/" "$out/" && break
  [ "$attempt" = 3 ] && { echo "[logs] the transfer failed three times" >&2; exit 1; }
  sleep 3
done
echo "[logs] in $out:"; ls -1 "$out" | tail -5
