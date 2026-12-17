#!/bin/bash
# Run a Steam game on d3d12mtl through Protium's launcher (prefix, Steam bridge, install
# scripts), with our runtime copy and a prefix of our own (never NotProton's or Protium's).
#
#   tools/run_game.sh <appid> [seconds] [game args...]     log: ~/projects/protium-release/logs/<appid>.log
#
# Needs: Mac Steam running and signed in; `make -f x64.mk install` done.
set -euo pipefail
appid=$1; secs=${2:-0}; shift; [ $# -gt 0 ] && shift; game_args=("$@")
R=$HOME/projects/protium-release
S="$HOME/Library/Application Support/Steam"
L=$R/steamplay/steamplay-launch; [ -x "$L" ] || L=$R/Protium.app/Contents/Resources/steamplay/steamplay-launch
manifest="$S/steamapps/appmanifest_$appid.acf"
[ -f "$manifest" ] || { echo "app $appid is not installed"; exit 1; }
dir="$S/steamapps/common/$(sed -n 's/.*"installdir"[[:space:]]*"\(.*\)"/\1/p' "$manifest")"
# The game's own executable: the largest .exe under Binaries/Win64, else under the install folder
exe=$(find "$dir" -path "*Binaries/Win64/*.exe" -size +10M 2>/dev/null | head -1)
[ -n "$exe" ] || exe=$(find "$dir" -maxdepth 2 -name "*.exe" ! -iname "*CrashHandler*" ! -iname "unins*" -print0 | xargs -0 ls -S | head -1)
mkdir -p "$R/compatdata/$appid" "$R/logs"
echo "app $appid: $exe"
export WINE_INSTALL=${RUNTIME:-$R/runtime-d3d12mtl} PROTIUM_PYTHON=python3 STEAM_COMPAT_DATA_PATH=$R/compatdata/$appid
export WINE_MAC_RETINA=${WINE_MAC_RETINA:-0} # points on Retina screens, as the Steam tool
export SteamAppId=$appid SteamGameId=$appid STEAMPLAY_LOG=$R/logs/$appid.log D3D12MTL_LOG=${D3D12MTL_LOG:-1}
if [ "$secs" -gt 0 ]; then
  "$L" "$exe" ${game_args[@]+"${game_args[@]}"} > "$R/logs/$appid.launch.out" 2>&1 &
  sleep "$secs"
  echo "stopping after $secs s"
  pkill -f "$(basename "$exe")" || true
  sleep 2
  WINEPREFIX=$R/compatdata/$appid/pfx "$R/runtime-d3d12mtl/bin/wineserver" -k 2>/dev/null || true
else
  exec "$L" "$exe" ${game_args[@]+"${game_args[@]}"}
fi
