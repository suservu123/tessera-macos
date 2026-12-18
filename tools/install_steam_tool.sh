#!/bin/bash
# Installs the Tessera-macos Steam Play tool into Steam's compatibilitytools.d (your user folder, no
# admin rights). Restart Steam afterwards, then pick it in a game's Properties -> Compatibility:
#   tessera-macos    "Tessera-macos (D3D12 / D3D11 / Vulkan -> Metal)"  picks the path from the game
# The two older tools stay installed for games already set to them (fixed paths):
#   d3d12-metal      D3D12 -> Metal 4 only;  d3d12-metal-dx11  d3d11-d3d10 (D3D11/D3D10 -> Metal 4) only
set -euo pipefail
src=$(cd "$(dirname "$0")/steam-tool" && pwd)
base="${TESSERA_STEAM_ROOT:-$HOME/Library/Application Support/Steam}/compatibilitytools.d"
root=${D3D12METAL_ROOT:-$HOME/projects/protium-release}
# "macos" when a Steam hook (NotProton's dylib) runs compatibility tools on Mac Steam; "linux" under Steam's
# platform switch (@sSteamCmdForcePlatformType linux, tools/install.sh)
to_os=${TESSERA_TO_OSLIST:-macos}
install_one() { # <folder> <display name> <mode>
  local dst="$base/$1"
  mkdir -p "$dst"
  cp "$src/toolmanifest.vdf" "$src/run" "$src/ue_config.sh" "$src/pad_config.sh" "$src/mods_hw.sh" "$src/detect_api.py" "$src/apple_hw.py" "$src/pe_probes.py" "$src/../cache_gc.py" "$src/../cpu_topology.sh" "$dst/"
  chmod +x "$dst/run" "$dst/apple_hw.py" "$dst/cache_gc.py" "$dst/cpu_topology.sh"
  local rs_bin="$src/../../rust/tessera-tools/target/release/tessera-tools"
  if [ -x "$rs_bin" ]; then
    cp "$rs_bin" "$dst/tessera-tools"
    chmod +x "$dst/tessera-tools"
    codesign -f -s - "$dst/tessera-tools" >/dev/null 2>&1 || true
  fi
  mkdir -p "$dst/linux-engine" && cp "$src/../linux-engine/run.sh" "$dst/linux-engine/"  # the Linux engine (EAC games)
  chmod +x "$dst/run"
  sed -e "s|\"d3d12-metal\"|\"$1\"|" -e "s|\"display_name\" \".*\"|\"display_name\" \"$2\"|" -e "s|\"to_oslist\" \".*\"|\"to_oslist\" \"$to_os\"|" \
    "$src/compatibilitytool.vdf" > "$dst/compatibilitytool.vdf"
  # keep the player's own settings (D3D12METAL_HUD=1 ...) across reinstalls
  keep=$(grep -v '^D3D12METAL_ROOT=\|^D3D12METAL_MODE=' "$dst/d3d12-metal.conf" 2>/dev/null || true)
  # a new tool starts with the player's settings from the old d3d12-metal tool
  [ -z "$keep" ] && [ ! -f "$dst/d3d12-metal.conf" ] && keep=$(grep -v '^D3D12METAL_ROOT=\|^D3D12METAL_MODE=' "$base/d3d12-metal/d3d12-metal.conf" 2>/dev/null || true)
  printf 'D3D12METAL_ROOT="%s"\nD3D12METAL_MODE=%s\n' "$root" "$3" > "$dst/d3d12-metal.conf"
  [ -n "$keep" ] && printf '%s\n' "$keep" >> "$dst/d3d12-metal.conf"
  echo "installed: $dst ($3)"
}
install_one tessera-macos "Tessera-macos (D3D12 / D3D11 / Vulkan -> Metal)" auto
install_one d3d12-metal "Tessera-macos: D3D12 only (old name d3d12-metal)" dx12
install_one d3d12-metal-dx11 "Tessera-macos: D3D11/D3D10 -> Metal 4 only (old name)" dx11
