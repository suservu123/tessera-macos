#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
R=${D3D12METAL_ROOT:-$HOME/projects/protium-release}

ACTION="apply"
MODE="${D3D12METAL_FSR_HOOK:-auto}"
RUNTIME_DIR="${WINE_INSTALL:-$R/runtime-d3d12mtl}"
GAME_DIR=""
GAME_BIN_DIR=""
DRY_RUN=0

usage() {
    cat <<'EOF'
Usage: hook_upscaler_fg.sh <game_dir> [options]

Automatically detects DLSS Super Resolution, DLSS Frame Generation, and AMD FSR 3.1
DLLs inside <game_dir>. If either DLSS SR or DLSS FG is missing (1 of 2 or both),
hooks AMD FSR 3.1 to route upscaling to MetalFX/DXM-SR and FrameGen to DXM-FG Next
instead of DLSS.

Options:
  --apply                 Apply hook/restore decisions (default)
  --env                   Apply and emit shell assignments for eval
  --status                Inspect game directory without modifying files
  --restore               Restore all *.orig AMD FSR DLLs and remove our hook
  --dry-run               Show planned changes without modifying files
  --mode auto|fsr|dlss|off
  --runtime <dir>         Runtime directory containing lib/wine/fsr_metalfx/amd_fidelityfx_dx12.dll
  --game-bin-dir <dir>    Specific game binary directory containing nvngx.dll (optional)
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --apply) ACTION="apply" ;;
        --env) ACTION="env" ;;
        --status) ACTION="status" ;;
        --restore) ACTION="restore" ;;
        --dry-run) DRY_RUN=1 ;;
        --mode) shift; MODE="${1:-auto}" ;;
        --mode=*) MODE="${1#--mode=}" ;;
        --force-fsr) MODE="fsr" ;;
        --force-dlss) MODE="dlss" ;;
        --runtime) shift; RUNTIME_DIR="${1:-$RUNTIME_DIR}" ;;
        --runtime=*) RUNTIME_DIR="${1#--runtime=}" ;;
        --game-bin-dir) shift; GAME_BIN_DIR="${1:-}" ;;
        --game-bin-dir=*) GAME_BIN_DIR="${1#--game-bin-dir=}" ;;
        -h|--help) usage; exit 0 ;;
        -*) echo "hook_upscaler_fg: unknown option $1" >&2; exit 2 ;;
        *)
            if [ -z "$GAME_DIR" ]; then
                GAME_DIR="$1"
            else
                echo "hook_upscaler_fg: unexpected argument $1" >&2
                exit 2
            fi
            ;;
    esac
    shift
done

if [ -z "$GAME_DIR" ] || [ ! -d "$GAME_DIR" ]; then
    echo "hook_upscaler_fg: game directory not found: ${GAME_DIR:-<empty>}" >&2
    exit 1
fi

case "$MODE" in
    0|off|disable|disabled) MODE="off" ;;
    1|force|fsr) MODE="fsr" ;;
    dlss) MODE="dlss" ;;
    auto|*) MODE="auto" ;;
esac

FSR_OURS=""
for cand in \
    "$RUNTIME_DIR/lib/wine/fsr_metalfx/amd_fidelityfx_dx12.dll" \
    "$REPO_ROOT/build/x64/fsr_metalfx/amd_fidelityfx_dx12.dll" \
    "$R/runtime-d3d12mtl/lib/wine/fsr_metalfx/amd_fidelityfx_dx12.dll"; do
    if [ -f "$cand" ]; then
        FSR_OURS="$cand"
        break
    fi
done

SEARCH_DIRS=("$GAME_DIR")
if [ -n "$GAME_BIN_DIR" ] && [ -d "$GAME_BIN_DIR" ] && [ "$GAME_BIN_DIR" != "$GAME_DIR" ]; then
    SEARCH_DIRS+=("$GAME_BIN_DIR")
fi

is_ours_fsr() {
    [ -f "$1" ] && LC_ALL=C grep -q -a -E "fsr-metalfx|ffx-metalfx" "$1" 2>/dev/null
}

is_legacy_ffx() {
    [ -f "$1" ] && LC_ALL=C grep -q -a "ffx-metalfx" "$1" 2>/dev/null
}

is_ours_ngx() {
    [ -f "$1" ] && LC_ALL=C grep -q -a "ngx-metalfx" "$1" 2>/dev/null
}

DLSS_SR_DLL=$(find "${SEARCH_DIRS[@]}" -maxdepth 9 \( -iname 'nvngx_dlss.dll' -o -iname 'sl.dlss.dll' \) -type f 2>/dev/null | head -1 || true)
DLSS_SIGNED_DLL=$(find "${SEARCH_DIRS[@]}" -maxdepth 9 -iname 'nvngx_dlss.dll' -type f 2>/dev/null | head -1 || true)
DLSS_FG_DLL=$(find "${SEARCH_DIRS[@]}" -maxdepth 9 \( -iname 'nvngx_dlssg.dll' -o -iname 'sl.dlss_g.dll' \) -type f 2>/dev/null | head -1 || true)

FSR_DLLS=()
while IFS= read -r f; do
    [ -n "$f" ] && FSR_DLLS+=("$f")
done < <(find "${SEARCH_DIRS[@]}" -maxdepth 9 \
    \( -iname 'amd_fidelityfx_dx12.dll' \
    -o -iname 'amd_fidelityfx_upscaler_dx12.dll' \
    -o -iname 'amd_fidelityfx_framegeneration_dx12.dll' \
    -o -iname 'amd_fidelityfx_loader_dx12.dll' \) \
    -type f 2>/dev/null | sort -u)

HAS_DLSS_SR=0; [ -n "$DLSS_SR_DLL" ] && HAS_DLSS_SR=1
HAS_DLSS_FG=0; [ -n "$DLSS_FG_DLL" ] && HAS_DLSS_FG=1
HAS_FSR=0; [ "${#FSR_DLLS[@]}" -gt 0 ] && HAS_FSR=1

restore_fsr_dlls() {
    local restored=0
    for dll in "${FSR_DLLS[@]+"${FSR_DLLS[@]}"}"; do
        if [ -f "$dll.orig" ]; then
            if [ "$DRY_RUN" = 1 ]; then
                [ "$ACTION" != "env" ] && echo "[dry-run] restore $dll.orig -> $dll"
            else
                mv -f "$dll.orig" "$dll"
            fi
            restored=$((restored + 1))
        elif is_ours_fsr "$dll" && [ -n "$FSR_OURS" ]; then
            if [ "$DRY_RUN" = 1 ]; then
                [ "$ACTION" != "env" ] && echo "[dry-run] keep/upgrade orphaned hook $dll <- $FSR_OURS"
            else
                cmp -s "$FSR_OURS" "$dll" 2>/dev/null || cp "$FSR_OURS" "$dll"
            fi
            ORPHAN_UPGRADED=1
            restored=$((restored + 1))
        fi
    done
    while IFS= read -r orig; do
        [ -n "$orig" ] || continue
        local target="${orig%.orig}"
        if [ "$DRY_RUN" = 1 ]; then
            [ "$ACTION" != "env" ] && echo "[dry-run] restore $orig -> $target"
        else
            mv -f "$orig" "$target"
        fi
        restored=$((restored + 1))
    done < <(find "${SEARCH_DIRS[@]}" -maxdepth 9 \
        \( -iname 'amd_fidelityfx_dx12.dll.orig' \
        -o -iname 'amd_fidelityfx_upscaler_dx12.dll.orig' \
        -o -iname 'amd_fidelityfx_framegeneration_dx12.dll.orig' \
        -o -iname 'amd_fidelityfx_loader_dx12.dll.orig' \) \
        -type f 2>/dev/null | sort -u)
    RESTORED_COUNT=$restored
}

RESTORED_COUNT=0
HOOKED_COUNT=0
ORPHAN_UPGRADED=0

if [ "$ACTION" = "restore" ]; then
    restore_fsr_dlls
    echo "hook_upscaler_fg: restored $RESTORED_COUNT AMD FidelityFX DLL(s) in $GAME_DIR"
    exit 0
fi

BACKEND="none"
USE_DLSS=0
USE_FSR=0
FSR_HOOK_UPSCALER=0
FSR_HOOK_FG=0
REASON=""

case "$MODE" in
    off)
        BACKEND="off"
        if [ "$HAS_DLSS_SR" = 1 ]; then
            USE_DLSS=1
            REASON="fsr hook disabled; using DLSS"
        else
            REASON="fsr hook disabled"
        fi
        ;;
    dlss)
        if [ "$HAS_DLSS_SR" = 1 ] || [ "$HAS_DLSS_FG" = 1 ]; then
            BACKEND="dlss"
            USE_DLSS=1
            REASON="forced DLSS mode"
        else
            BACKEND="none"
            REASON="forced DLSS mode, no DLSS DLL found"
        fi
        ;;
    fsr)
        if [ "$HAS_FSR" = 1 ] && [ -n "$FSR_OURS" ]; then
            BACKEND="fsr"
            USE_FSR=1
            FSR_HOOK_UPSCALER=1
            FSR_HOOK_FG=1
            REASON="forced FSR hook mode"
        else
            BACKEND="none"
            REASON="forced FSR hook mode, but no AMD FidelityFX DLL or hook binary found"
        fi
        ;;
    auto)
        if [ "$HAS_DLSS_SR" = 1 ] && [ "$HAS_DLSS_FG" = 1 ]; then
            BACKEND="dlss"
            USE_DLSS=1
            REASON="both DLSS SR and DLSS FG present; keeping DLSS"
        elif [ "$HAS_FSR" = 1 ] && [ -n "$FSR_OURS" ]; then
            BACKEND="fsr"
            USE_FSR=1
            FSR_HOOK_UPSCALER=1
            FSR_HOOK_FG=1
            if [ "$HAS_DLSS_SR" = 1 ] && [ "$HAS_DLSS_FG" = 0 ]; then
                REASON="DLSS FG missing (has DLSS SR only) -> auto-hooking FSR instead of DLSS"
            elif [ "$HAS_DLSS_SR" = 0 ] && [ "$HAS_DLSS_FG" = 1 ]; then
                REASON="DLSS SR missing (has DLSS FG only) -> auto-hooking FSR instead of DLSS"
            else
                REASON="DLSS SR and DLSS FG missing -> auto-hooking FSR"
            fi
        elif [ "$HAS_DLSS_SR" = 1 ]; then
            BACKEND="dlss_sr_only"
            USE_DLSS=1
            REASON="DLSS SR present, no DLSS FG and no FSR DLLs -> keeping DLSS SR"
        else
            BACKEND="none"
            REASON="neither DLSS nor FSR 3.1 DLLs detected"
        fi
        ;;
esac

if [ "$ACTION" != "status" ]; then
    if [ "$USE_FSR" = 1 ]; then
        for dll in "${FSR_DLLS[@]+"${FSR_DLLS[@]}"}"; do
            if ! is_ours_fsr "$dll"; then
                if [ ! -f "$dll.orig" ]; then
                    if [ "$DRY_RUN" = 1 ]; then
                        [ "$ACTION" != "env" ] && echo "[dry-run] backup $dll -> $dll.orig"
                    else
                        cp -p "$dll" "$dll.orig"
                    fi
                fi
            fi
            if [ "$DRY_RUN" = 1 ]; then
                [ "$ACTION" != "env" ] && echo "[dry-run] hook $dll <- $FSR_OURS"
            else
                cmp -s "$FSR_OURS" "$dll" 2>/dev/null || cp "$FSR_OURS" "$dll"
            fi
            HOOKED_COUNT=$((HOOKED_COUNT + 1))
        done
        if [ -n "$GAME_BIN_DIR" ] && is_ours_ngx "$GAME_BIN_DIR/nvngx.dll"; then
            if [ "$DRY_RUN" = 1 ]; then
                [ "$ACTION" != "env" ] && echo "[dry-run] remove our $GAME_BIN_DIR/nvngx.dll"
            else
                rm -f "$GAME_BIN_DIR/nvngx.dll"
            fi
        fi
    else
        restore_fsr_dlls
        if [ "$ORPHAN_UPGRADED" = 1 ]; then
            FSR_HOOK_UPSCALER=1
            FSR_HOOK_FG=1
        fi
    fi
fi

if [ "$ACTION" = "env" ]; then
    printf 'DXM_HOOK_BACKEND=%q\n' "$BACKEND"
    printf 'DXM_HOOK_REASON=%q\n' "$REASON"
    printf 'DXM_USE_DLSS=%d\n' "$USE_DLSS"
    printf 'DXM_USE_FSR=%d\n' "$USE_FSR"
    printf 'DXM_HAS_DLSS_SR=%d\n' "$HAS_DLSS_SR"
    printf 'DXM_HAS_DLSS_FG=%d\n' "$HAS_DLSS_FG"
    printf 'DXM_HAS_FSR=%d\n' "$HAS_FSR"
    printf 'DXM_FSR_HOOKED_COUNT=%d\n' "$HOOKED_COUNT"
    printf 'DXM_DLSS_SIGNED_DLL=%q\n' "$DLSS_SIGNED_DLL"
    printf 'export D3D12MTL_FSR_HOOK_UPSCALER=%d\n' "$FSR_HOOK_UPSCALER"
    printf 'export D3D12MTL_FSR_HOOK_FG=%d\n' "$FSR_HOOK_FG"
else
    echo "hook_upscaler_fg: backend=$BACKEND (dlss_sr=$HAS_DLSS_SR dlss_fg=$HAS_DLSS_FG fsr=$HAS_FSR hooked=$HOOKED_COUNT restored=$RESTORED_COUNT)"
    echo "  reason: $REASON"
    [ -n "$DLSS_SR_DLL" ] && echo "  dlss_sr: $DLSS_SR_DLL"
    [ -n "$DLSS_FG_DLL" ] && echo "  dlss_fg: $DLSS_FG_DLL"
    for dll in "${FSR_DLLS[@]+"${FSR_DLLS[@]}"}"; do
        echo "  fsr_dll: $dll"
    done
fi
