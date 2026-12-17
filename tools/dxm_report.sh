#!/bin/bash
set -euo pipefail

APPID="${1:-${SteamAppId:-${STEAM_COMPAT_APP_ID:-unknown}}}"
ROOT="${D3D12METAL_ROOT:-$HOME/projects/protium-release}"
TS="$(date '+%Y%m%d-%H%M%S')"
OUT_ZIP="${2:-$HOME/Desktop/tessera-report-${APPID}-${TS}.zip}"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/tessera-report.XXXXXX")"
trap 'rm -rf "$TMP_DIR"' EXIT

USER_ESC="$(printf '%s' "$USER" | sed 's/[\/&]/\\&/g')"

copy_scrubbed() {
    local src="$1" dst="$2"
    [ -f "$src" ] || return 0
    tail -c 2097152 "$src" | sed -E \
        -e "s|/Users/${USER_ESC}|/Users/USER|g" \
        -e "s|C:\\\\users\\\\${USER_ESC}|C:\\\\users\\\\USER|gi" \
        -e "s|C:/users/${USER_ESC}|C:/users/USER|gi" \
        > "$dst" 2>/dev/null || true
}

{
    echo "Tessera-macos diagnostic report"
    echo "Timestamp: $(date '+%F %T %z')"
    echo "AppID: $APPID"
    echo "macOS: $(sw_vers -productVersion 2>/dev/null) ($(sw_vers -buildVersion 2>/dev/null))"
    echo "Hardware: $(sysctl -n hw.model 2>/dev/null) / $(sysctl -n machdep.cpu.brand_string 2>/dev/null)"
    echo "RAM: $(( $(sysctl -n hw.memsize 2>/dev/null || echo 0) / 1073741824 )) GB"
    system_profiler SPDisplaysDataType 2>/dev/null | sed -n '1,30p' || true
} > "$TMP_DIR/system.txt"

copy_scrubbed "$ROOT/logs/steam-tool.log" "$TMP_DIR/steam-tool.log"
for ext in "" ".ngx" ".fsr" ".ffx" ".nvapi" ".crash"; do
    copy_scrubbed "$ROOT/logs/${APPID}.log${ext}" "$TMP_DIR/${APPID}.log${ext}"
done

mkdir -p "$TMP_DIR/flight" "$TMP_DIR/crashes"
for f in $(ls -t "$HOME/Library/Logs/Tessera/"*.flight /tmp/d3d12mtl*.flight 2>/dev/null | head -n 3); do
    copy_scrubbed "$f" "$TMP_DIR/flight/$(basename "$f")"
done
for c in $(ls -t "$HOME/Library/Logs/DiagnosticReports/"*wine* "$HOME/Library/Logs/DiagnosticReports/"*d3d12* "$HOME/Library/Logs/DiagnosticReports/"*SandFall* 2>/dev/null | head -n 3); do
    copy_scrubbed "$c" "$TMP_DIR/crashes/$(basename "$c")"
done

mkdir -p "$(dirname "$OUT_ZIP")"
(cd "$TMP_DIR" && zip -q -r "$OUT_ZIP" .)
echo "$OUT_ZIP"
