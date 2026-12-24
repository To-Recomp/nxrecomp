#!/usr/bin/env bash
# Run nx-game.exe on a Windows machine over SSH and fetch the logs (and pictures) back. The pack and the game files are already there
# (deploy.sh). Everything after `--` is the command line of nx-game.exe, relative to the folder on the Windows machine; {RUN} stands for the
# log folder of the run.
#
#   tools/windows/run.sh [--host win] [--dest nxwin] [--label NAME] [--minutes N] [--desktop] [--no-wait] -- game/exefs --romfs game/romfs --save save --headless ...
#
#   --host H      the SSH alias of the Windows machine (default win)
#   --dest D      folder on the Windows machine, relative to the user's home (default nxwin)
#   --label NAME  a word in the log folder's name (default run)
#   --minutes N   end the game by force after N minutes (default 30; 0: no limit)
#   --env LIST    'NAME=VALUE;NAME=VALUE': environment variables for the game
#   --desktop     start it in the logged-in user's desktop session (a window appears; the user must be logged in) instead of a session of its own
#   --no-wait     only start it; fetch later with tools/windows/fetch-logs.sh
#   --args-file F take the command line from this file instead of the words after `--`
#
# Headless runs (--headless) need no desktop. Logs land in ${XDG_DATA_HOME:-~/.local/share}/nxrecomp/windows-logs/<run>/.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
host=win; dest=nxwin; label=run; minutes=30; desktop=0; wait=1; argsfile=; env=
while [ $# -gt 0 ]; do
  case "$1" in
    --host) host="$2"; shift 2 ;;
    --dest) dest="$2"; shift 2 ;;
    --label) label="$2"; shift 2 ;;
    --minutes) minutes="$2"; shift 2 ;;
    --env) env="$2"; shift 2 ;;
    --desktop) desktop=1; shift ;;
    --no-wait) wait=0; shift ;;
    --args-file) argsfile="$2"; shift 2 ;;
    --) shift; break ;;
    -h|--help) sed -n '2,17p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1 (the nx-game arguments come after --)" >&2; exit 2 ;;
  esac
done
extra=""; [ -z "$env" ] || extra=" -GameEnv '$env'"   # an empty value would be dropped from a command line and swallow the next parameter
tmp="$(mktemp)"; trap 'rm -f "$tmp"' EXIT
if [ -n "$argsfile" ]; then cat "$argsfile" >"$tmp"; else printf '%s\n' "$*" >"$tmp"; fi
rsync -a "$here"/*.ps1 "$host:$dest/"
rsync -a "$tmp" "$host:$dest/args.txt"
# The game runs as a scheduled task (start-in-session.ps1): it survives the end of this SSH connection, which would end a direct child.
nodesktop=" -NoDesktop"; [ "$desktop" = 0 ] || nodesktop=""
ssh "$host" "powershell -NoProfile -ExecutionPolicy Bypass -File '$dest/start-in-session.ps1' -Label $label -Minutes $minutes$extra$nodesktop" >/dev/null
[ "$wait" = 1 ] || { echo "started; fetch the logs with tools/windows/fetch-logs.sh"; exit 0; }
sleep 10
while ssh "$host" "if (Get-Process nx-game -ErrorAction SilentlyContinue) { 'running' }" | grep -q running; do sleep 20; done
"$here/fetch-logs.sh" --host "$host" --dest "$dest"
