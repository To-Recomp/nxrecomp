#!/usr/bin/env bash
# Cross-compile a recompiled title for Windows (x86_64) on Linux with Zig: the generated program (nx-gen output) linked with the
# run-time and SDL2, as nx-game.exe next to SDL2.dll. Nothing runs under Windows here: send the pack with tools/windows/deploy.sh.
#
#   tools/windows/build.sh --gen DIR [--work DIR] [--zig PATH] [--jobs N] [--out DIR]
#
#   --gen DIR    the nx-gen output folder (gen_*.cpp, gen_program.cpp, CMakeLists.txt), written on this machine from the player's own game
#   --work DIR   scratch folder: Zig, SDL2, the build tree, Zig's compile cache (default /var/tmp/nxrt-win). Several GB: delete it when done.
#   --zig PATH   a full (untrimmed) Zig executable; default: the version pinned in pins.txt, downloaded into DIR/zig
#   --jobs N     build parallelism (default 4)
#   --out DIR    the pack folder to write: nx-game.exe, SDL2.dll (default DIR/pack in --work)
#
# The executable holds the generated code of the game: it stays on the machines of the owner of the game, never in git or a release.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
gen=; work=/var/tmp/nxrt-win; zig=; jobs=4; out=
while [ $# -gt 0 ]; do
  case "$1" in
    --gen) gen="$2"; shift 2 ;;
    --work) work="$2"; shift 2 ;;
    --zig) zig="$2"; shift 2 ;;
    --jobs) jobs="$2"; shift 2 ;;
    --out) out="$2"; shift 2 ;;
    -h|--help) sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
[ -n "$gen" ] && [ -f "$gen/gen_program.cpp" ] || { echo "--gen must be an nx-gen output folder (gen_program.cpp missing)" >&2; exit 2; }
gen="$(cd "$gen" && pwd)"
mkdir -p "$work"; work="$(cd "$work" && pwd)"
out="${out:-$work/pack}"

# Download a package of pins.txt into $work/dl and unpack it into $work/<name>; prints the unpacked folder.
fetch() {
  local name="$1" sha size url file
  read -r sha size url < <(awk -v n="$name" '$1==n{print $2, $3, $4}' "$here/pins.txt")
  [ -n "${url:-}" ] || { echo "no pin $name in pins.txt" >&2; exit 1; }
  mkdir -p "$work/dl"; file="$work/dl/$(basename "$url")"
  if [ ! -f "$file" ] || [ "$(sha256sum "$file" | cut -d' ' -f1)" != "$sha" ]; then
    echo "downloading $url" >&2
    curl -fL --retry 2 -o "$file.part" "$url" && mv "$file.part" "$file"
  fi
  [ "$(sha256sum "$file" | cut -d' ' -f1)" = "$sha" ] || { echo "SHA-256 of $file differs from pins.txt" >&2; rm -f "$file"; exit 1; }
  if [ ! -d "$work/$name" ]; then
    mkdir -p "$work/$name.part"; tar -C "$work/$name.part" -xf "$file" --strip-components=1; mv "$work/$name.part" "$work/$name"
  fi
  echo "$work/$name"
}

[ -n "$zig" ] || zig="$(fetch zig-x86_64-linux-0.17.1)/zig"
[ -x "$zig" ] || { echo "no zig executable at $zig" >&2; exit 1; }
sdl="$(fetch sdl2-mingw-2.32.10)/x86_64-w64-mingw32"

export NXRT_ZIG="$zig" NXRT_ZIG_TARGET=x86_64-windows-gnu
export ZIG_GLOBAL_CACHE_DIR="$work/zig-cache" ZIG_LOCAL_CACHE_DIR="$work/zig-cache"
build="$work/build"
nice -n 19 cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$here/zig-toolchain.cmake" -DSDL2_DIR="$sdl/lib/cmake/SDL2" -DNXRT_GENERATED_DIR="$gen" \
  >"$work/configure.log" 2>&1 || { tail -30 "$work/configure.log" >&2; exit 1; }
nice -n 19 cmake --build "$build" -j "$jobs" --target nx-game
mkdir -p "$out"
cp "$build/nx-game.exe" "$sdl/bin/SDL2.dll" "$out/"
file "$out/nx-game.exe" | cut -c1-120
echo "wrote $out/nx-game.exe ($(du -h "$out/nx-game.exe" | cut -f1)); work files are in $work (delete them when done)"
