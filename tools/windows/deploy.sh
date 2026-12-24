#!/usr/bin/env bash
# Send a Windows pack (tools/windows/build.sh) and, with --game, the player's plain game folders to a Windows machine over SSH (rsync from MSYS2 on
# the Windows side; an SSH alias such as `win`).
#
#   tools/windows/deploy.sh --pack DIR [--game DIR] [--host win] [--dest nxwin]
#
#   --pack DIR   the folder build.sh wrote (nx-game.exe, SDL2.dll)
#   --game DIR   a folder holding exefs/ and romfs/ (docs/INPUT.md): sent to <dest>/game (large: rsync only sends what changed)
#   --host H     the SSH alias of the Windows machine (default win)
#   --dest D     folder on the Windows machine, relative to the user's home (default nxwin). Not C:\...: rsync would read that as a host name.
#
# The pack holds the generated game: it is for the owner of the game, on his own machines; never commit it or put it in a release.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
pack=; game=; host=win; dest=nxwin
while [ $# -gt 0 ]; do
  case "$1" in
    --pack) pack="$2"; shift 2 ;;
    --game) game="$2"; shift 2 ;;
    --host) host="$2"; shift 2 ;;
    --dest) dest="$2"; shift 2 ;;
    -h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
[ -f "$pack/nx-game.exe" ] || { echo "--pack must hold nx-game.exe" >&2; exit 2; }
case "$dest" in [A-Za-z]:*|/*) echo "--dest is relative to the Windows home, not '$dest'" >&2; exit 2 ;; esac
ssh "$host" "New-Item -ItemType Directory -Force '$dest/game','$dest/logs' | Out-Null"
nice -n 19 rsync -az --partial "$pack/nx-game.exe" "$pack/SDL2.dll" "$here"/*.ps1 "$host:$dest/"
if [ -n "$game" ]; then
  [ -d "$game/exefs" ] && [ -d "$game/romfs" ] || { echo "$game has no exefs/ and romfs/" >&2; exit 2; }
  nice -n 19 ionice -c3 rsync -a --partial --info=stats1 "$game/exefs" "$game/romfs" "$host:$dest/game/"
fi
echo "sent to $host:$dest"
