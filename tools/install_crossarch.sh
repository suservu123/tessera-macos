#!/bin/bash
# Stage Apple's CrossArchitecture ARM64EC x86-64 translator (CrossArchitecture.framework +
# libcrossarchitecture.so + libcrossarchitecture.dll from Evaluation environment for Windows
# games 4.0) into Tessera's Protium Wine runtimes (runtime-d3d12mtl and sibling runtime-stock)
# alongside FEX (libarm64ecfex.dll), preserving Apple's original code signatures on wine.app,
# CrossArchitecture.framework, and libcrossarchitecture.so.
#
# Usage:
#   tools/install_crossarch.sh [options]
#
# Options:
#   --dmg <path>          Path to GPTK 4.0 .dmg, GamePortingToolkit.tar.gz, or extracted Wine dir
#   --runtime <dir>       Target Tessera runtime (default: ~/projects/protium-release/runtime-d3d12mtl)
#   --prefix <dir>        Also configure a Wine prefix (HKLM\Software\Microsoft\Wow64\amd64)
#   --emu <crossarch|fex> Translator to set when --prefix is given (default: crossarch)
set -euo pipefail

RUNTIME=${RUNTIME:-$HOME/projects/protium-release/runtime-d3d12mtl}
SRC_PATH=${CROSSARCH_SRC:-}
PREFIX_DIR=""
EMU_MODE="crossarch"

while [ $# -gt 0 ]; do
    case $1 in
        --dmg|--src) SRC_PATH=$2; shift ;;
        --runtime) RUNTIME=$2; shift ;;
        --prefix) PREFIX_DIR=$2; shift ;;
        --emu) EMU_MODE=$2; shift ;;
        -h|--help) sed -n '2,17p' "$0"; exit 0 ;;
        *) echo "install_crossarch.sh: unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\033[1m==>\033[0m %s\n' "$*"; }
die() { printf 'install_crossarch.sh: error: %s\n' "$*" >&2; exit 1; }

[ -d "$RUNTIME/lib/wine/aarch64-unix" ] || die "Tessera runtime not found at $RUNTIME (run make -f x64.mk install first)"

has_crossarch() {
    local rt="$1"
    [ -d "$rt/lib/external/CrossArchitecture.framework" ] && \
    [ -f "$rt/lib/wine/aarch64-unix/libcrossarchitecture.so" ] && \
    [ -f "$rt/lib/wine/aarch64-windows/libcrossarchitecture.dll" ]
}

STOCK="$(dirname "$RUNTIME")/runtime-stock"

TMP_DIR=""
MNT_DIR=""
cleanup() {
    if [ -n "$MNT_DIR" ] && [ -d "$MNT_DIR" ]; then
        hdiutil detach "$MNT_DIR" -quiet 2>/dev/null || hdiutil detach "$MNT_DIR" -force -quiet 2>/dev/null || true
    fi
    [ -z "$TMP_DIR" ] || rm -rf "$TMP_DIR"
    return 0
}
trap cleanup EXIT

STAGE_ROOT=""
EXPLICIT_SRC="$SRC_PATH"

if [ -z "$EXPLICIT_SRC" ] && has_crossarch "$RUNTIME"; then
    STAGE_ROOT="$RUNTIME"
    say "CrossArchitecture already staged in $RUNTIME"
elif [ -z "$EXPLICIT_SRC" ] && [ -d "$STOCK" ] && has_crossarch "$STOCK"; then
    STAGE_ROOT="$STOCK"
    say "Reusing staged CrossArchitecture from $STOCK"
else
    if [ -z "$SRC_PATH" ]; then
        for cand in \
            "$HOME/Desktop/GPTK/Evaluation environment for Windows games 4.0 beta 4.dmg" \
            "$HOME/Desktop/GPTK"/Evaluation*4.0*.dmg \
            "$HOME/Downloads"/Evaluation*4.0*.dmg; do
            if [ -f "$cand" ]; then
                SRC_PATH="$cand"
                break
            fi
        done
    fi
fi

if [ -z "$STAGE_ROOT" ] && [ -n "$SRC_PATH" ]; then
    TMP_DIR=$(mktemp -d)
    TAR_PATH=""
    if [ -d "$SRC_PATH" ] && has_crossarch "$SRC_PATH"; then
        STAGE_ROOT="$SRC_PATH"
    elif [ -d "$SRC_PATH/redist" ] && has_crossarch "$SRC_PATH/redist"; then
        STAGE_ROOT="$SRC_PATH/redist"
    elif [ -d "$SRC_PATH" ] && [ -f "$SRC_PATH/Libraries/GamePortingToolkit.tar.gz" ]; then
        TAR_PATH="$SRC_PATH/Libraries/GamePortingToolkit.tar.gz"
    elif [[ "$SRC_PATH" == *.tar.gz ]] || [[ "$SRC_PATH" == *.tgz ]]; then
        [ -f "$SRC_PATH" ] || die "Archive not found: $SRC_PATH"
        TAR_PATH="$SRC_PATH"
    elif [[ "$SRC_PATH" == *.dmg ]]; then
        [ -f "$SRC_PATH" ] || die "DMG not found: $SRC_PATH"
        EXISTING_MNT=$(python3 - "$SRC_PATH" <<'PY'
import os, plistlib, subprocess, sys
dmg = os.path.realpath(sys.argv[1])
raw = subprocess.check_output(["hdiutil", "info", "-plist"])
info = plistlib.loads(raw)
for img in info.get("images", []):
    ip = img.get("image-path", "")
    if ip and os.path.realpath(ip) == dmg:
        for ent in img.get("system-entities", []):
            mp = ent.get("mount-point")
            if mp and os.path.isdir(mp):
                print(mp)
                sys.exit(0)
PY
        )
        if [ -n "$EXISTING_MNT" ]; then
            say "Using already-mounted $(basename "$SRC_PATH") at $EXISTING_MNT"
            ACTIVE_MNT="$EXISTING_MNT"
        else
            MNT_DIR="$TMP_DIR/mnt"
            mkdir -p "$MNT_DIR"
            say "Mounting $(basename "$SRC_PATH") read-only"
            hdiutil attach -readonly -nobrowse -mountpoint "$MNT_DIR" "$SRC_PATH" >/dev/null
            ACTIVE_MNT="$MNT_DIR"
        fi
        if [ -d "$ACTIVE_MNT/redist" ] && has_crossarch "$ACTIVE_MNT/redist"; then
            STAGE_ROOT="$ACTIVE_MNT/redist"
        elif has_crossarch "$ACTIVE_MNT"; then
            STAGE_ROOT="$ACTIVE_MNT"
        elif [ -f "$ACTIVE_MNT/Libraries/GamePortingToolkit.tar.gz" ]; then
            TAR_PATH="$ACTIVE_MNT/Libraries/GamePortingToolkit.tar.gz"
        else
            die "CrossArchitecture not found in $SRC_PATH (expected redist/lib/...)"
        fi
    else
        die "Unsupported --dmg/--src path: $SRC_PATH"
    fi

    if [ -n "$TAR_PATH" ]; then
        STAGE_ROOT="$TMP_DIR/stage"
        mkdir -p "$STAGE_ROOT"
        say "Extracting CrossArchitecture components from $(basename "$TAR_PATH")"
        tar -xpf "$TAR_PATH" -C "$STAGE_ROOT" \
            lib/external/CrossArchitecture.framework \
            lib/wine/aarch64-unix/libcrossarchitecture.so \
            lib/wine/aarch64-windows/libcrossarchitecture.dll
    fi
elif [ -z "$STAGE_ROOT" ]; then
    die "CrossArchitecture source DMG not found (pass --dmg '/path/to/Evaluation environment for Windows games 4.0.dmg')"
fi

has_crossarch "$STAGE_ROOT" || die "Extracted tree is missing CrossArchitecture components"

install_into_runtime() {
    local dst="$1"
    [ -d "$dst/lib/wine/aarch64-unix" ] || return 0
    if [ "$STAGE_ROOT" != "$dst" ]; then
        mkdir -p "$dst/lib/external" "$dst/lib/wine/aarch64-unix" "$dst/lib/wine/aarch64-windows"
        rm -rf "$dst/lib/external/CrossArchitecture.framework"
        cp -pR "$STAGE_ROOT/lib/external/CrossArchitecture.framework" "$dst/lib/external/"
        rm -f "$dst/lib/wine/aarch64-unix/libcrossarchitecture.so"
        cp -p "$STAGE_ROOT/lib/wine/aarch64-unix/libcrossarchitecture.so" "$dst/lib/wine/aarch64-unix/"
        rm -f "$dst/lib/wine/aarch64-windows/libcrossarchitecture.dll"
        cp -p "$STAGE_ROOT/lib/wine/aarch64-windows/libcrossarchitecture.dll" "$dst/lib/wine/aarch64-windows/"
        xattr -cr "$dst/lib/external/CrossArchitecture.framework" \
                  "$dst/lib/wine/aarch64-unix/libcrossarchitecture.so" \
                  "$dst/lib/wine/aarch64-windows/libcrossarchitecture.dll" 2>/dev/null || true
    fi
    codesign -v "$dst/lib/external/CrossArchitecture.framework"
    codesign -v "$dst/lib/wine/aarch64-unix/libcrossarchitecture.so"
    codesign -v "$dst/lib/wine/aarch64-unix/wine.app"
    say "Verified CrossArchitecture + wine.app signatures in $dst (FEX libarm64ecfex.dll preserved)"
}

install_into_runtime "$RUNTIME"
if [ -d "$STOCK/lib/wine/aarch64-unix" ]; then
    install_into_runtime "$STOCK"
fi

if [ -n "$PREFIX_DIR" ]; then
    case $EMU_MODE in
        crossarch) want_dll="libcrossarchitecture.dll" ;;
        fex) want_dll="libarm64ecfex.dll" ;;
        *) die "Invalid --emu '$EMU_MODE' (expected crossarch or fex)" ;;
    esac
    if [ ! -f "$PREFIX_DIR/system.reg" ]; then
        say "Initializing Wine prefix $PREFIX_DIR"
        WINEPREFIX="$PREFIX_DIR" WINEDEBUG=-all "$RUNTIME/bin/wine" wineboot -u >/dev/null 2>&1
    fi
    if [ "$want_dll" = "libcrossarchitecture.dll" ]; then
        mkdir -p "$PREFIX_DIR/drive_c/windows/system32"
        cp -p "$RUNTIME/lib/wine/aarch64-windows/libcrossarchitecture.dll" \
              "$PREFIX_DIR/drive_c/windows/system32/libcrossarchitecture.dll"
    fi
    WINEPREFIX="$PREFIX_DIR" WINEDEBUG=-all "$RUNTIME/bin/wine" \
        reg add 'HKLM\Software\Microsoft\Wow64\amd64' /ve /t REG_SZ /d "$want_dll" /f >/dev/null 2>&1
    WINEPREFIX="$PREFIX_DIR" "$RUNTIME/bin/wineserver" -w 2>/dev/null || true
    say "Configured $PREFIX_DIR -> HKLM\\Software\\Microsoft\\Wow64\\amd64 = $want_dll"
fi
