#!/bin/bash
# Apply, build, sign, and install Tessera's Wine 11.0 (Protium 0.7.0) patch stack:
#   - Recall mouselook (patches/wine-winemac-mouselook-protium-0.6.1.patch)
#   - Tessera winebus relations fix (patches/wine-winebus-pad-relations-protium-0.6.1.patch)
#   - MacGameFix DualSense USB + Bluetooth haptics/triggers/XInput/DS4 + Tessera quiet/rumble (patches/dualsense/)
#   - MacGameFix + MetalSharp-Wine ARM64 engine fixes (patches/wine-engine/)
#
# Usage:
#   tools/build_wine_patches.sh [options]
#
# Options:
#   --wine-src <dir>      Protium Wine git checkout (default: ~/projects/wine-protium-061)
#   --build-root <dir>    Protium Wine build root (default: ~/projects/proton-macos-build-061)
#   --runtime <dir>       Target Tessera runtime (default: ~/projects/protium-release/runtime-d3d12mtl)
#   --toolchain <dir>     llvm-mingw dir (default: ~/projects/proton-macos-toolchain/llvm-mingw-20261020-ucrt-macos-universal)
#   --dualsense-only      Apply & build only mouselook + DualSense USB/BT patches
#   --engine-only         Apply & build only wine-engine patches
#   --unix-only           Build & install only pure-ARM64 .so unixlibs, wineserver, and winebus.sys (skip ARM64X PE DLLs)
#   --arm64ec-build-dir   Optional ARM64EC/ARM64X Wine build dir for PE DLLs (prevents pure-ARM64 overwrite)
#   --apply-only          Only apply patches to --wine-src (no build or install)
#   --no-install          Build modules, skip copying into --runtime
#   --check               Dry-run git apply --check on --wine-src without modifying it
#   -j <N>                Parallel make jobs (default: 10)
set -euo pipefail

REPO=$(cd "$(dirname "$0")/.." && pwd)
WINE_SRC=${WINE_SRC:-$HOME/projects/wine-protium-061}
BUILD_ROOT=${BUILD_ROOT:-$HOME/projects/proton-macos-build-061}
RUNTIME=${RUNTIME:-$HOME/projects/protium-release/runtime-d3d12mtl}
TOOLCHAIN=${TOOLCHAIN:-$HOME/projects/proton-macos-toolchain/llvm-mingw-20261020-ucrt-macos-universal}
JOBS=${JOBS:-10}

DO_DUALSENSE=1
DO_ENGINE=1
UNIX_ONLY=0
ARM64EC_BUILD_DIR=${ARM64EC_BUILD_DIR:-}
if [ -z "$ARM64EC_BUILD_DIR" ] && [ -d "$HOME/projects/proton-macos-build/wine-arm64ec" ]; then
    ARM64EC_BUILD_DIR="$HOME/projects/proton-macos-build/wine-arm64ec"
fi
APPLY_ONLY=0
DO_INSTALL=1
CHECK_ONLY=0

while [ $# -gt 0 ]; do
    case $1 in
        --wine-src) WINE_SRC=$2; shift ;;
        --build-root) BUILD_ROOT=$2; shift ;;
        --arm64ec-build-dir) ARM64EC_BUILD_DIR=$2; shift ;;
        --runtime) RUNTIME=$2; shift ;;
        --toolchain) TOOLCHAIN=$2; shift ;;
        --dualsense-only) DO_ENGINE=0 ;;
        --engine-only) DO_DUALSENSE=0 ;;
        --unix-only) UNIX_ONLY=1 ;;
        --apply-only) APPLY_ONLY=1 ;;
        --no-install) DO_INSTALL=0 ;;
        --check) CHECK_ONLY=1 ;;
        -j) JOBS=$2; shift ;;
        -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\033[1m==>\033[0m %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

[ -d "$WINE_SRC" ] || die "Wine source tree not found: $WINE_SRC"

PATCHES=()
if [ "$DO_DUALSENSE" = 1 ]; then
    PATCHES+=("$REPO/patches/wine-winemac-mouselook-protium-0.6.1.patch")
    PATCHES+=("$REPO/patches/wine-winebus-pad-relations-protium-0.6.1.patch")
    for p in "$REPO"/patches/dualsense/*.patch; do
        [ -f "$p" ] && PATCHES+=("$p")
    done
fi
if [ "$DO_ENGINE" = 1 ]; then
    for p in "$REPO"/patches/wine-engine/*.patch; do
        [ -f "$p" ] || continue
        # 0018/0022/0025/0026/0037/0038/0040/0052/0053 build on mouselook/DualSense patches; skip if --engine-only
        if [ "$DO_DUALSENSE" = 0 ] && { [[ "$(basename "$p")" == 0018-* ]] || [[ "$(basename "$p")" == 0022-* ]] || [[ "$(basename "$p")" == 0025-* ]] || [[ "$(basename "$p")" == 0026-* ]] || [[ "$(basename "$p")" == 0037-* ]] || [[ "$(basename "$p")" == 0038-* ]] || [[ "$(basename "$p")" == 0040-* ]] || [[ "$(basename "$p")" == 0052-* ]] || [[ "$(basename "$p")" == 0053-* ]]; }; then
            continue
        fi
        PATCHES+=("$p")
    done
fi

if [ "$CHECK_ONLY" = 1 ]; then
    say "Dry-run checking ${#PATCHES[@]} patches in a temporary worktree of $WINE_SRC"
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    git -C "$WINE_SRC" worktree add --detach -q "$tmp/wine" HEAD
    trap 'git -C "$WINE_SRC" worktree remove --force "$tmp/wine" 2>/dev/null || true; rm -rf "$tmp"' EXIT
    for p in "${PATCHES[@]}"; do
        git -C "$tmp/wine" apply "$p" || die "Failed on $(basename "$p")"
        printf '  OK  %s\n' "$(basename "$p")"
    done
    say "All ${#PATCHES[@]} patches apply cleanly!"
    exit 0
fi

say "Applying ${#PATCHES[@]} patches to $WINE_SRC"
for p in "${PATCHES[@]}"; do
    if git -C "$WINE_SRC" apply --reverse --check "$p" >/dev/null 2>&1; then
        printf '  SKIP (already applied)  %s\n' "$(basename "$p")"
    else
        git -C "$WINE_SRC" apply "$p" || die "Failed applying $(basename "$p")"
        printf '  APPLIED                 %s\n' "$(basename "$p")"
    fi
done

[ "$APPLY_ONLY" = 1 ] && { say "Done (--apply-only)."; exit 0; }

BUILD_SRC="$BUILD_ROOT/wine-src"
BUILD_DIR="$BUILD_ROOT/wine-aarch64"
[ -d "$BUILD_DIR" ] || die "Wine build dir not found: $BUILD_DIR (run Protium's macos/build-wine.sh once first)"

say "Syncing modified files into $BUILD_SRC"
mkdir -p "$BUILD_SRC"
while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    [ -f "$WINE_SRC/$rel" ] || continue
    mkdir -p "$BUILD_SRC/$(dirname "$rel")"
    cp -f "$WINE_SRC/$rel" "$BUILD_SRC/$rel"
done < <(git -C "$WINE_SRC" status --porcelain -uall | awk '{print $NF}')

# Build targets
UNIX_TARGETS=()
PE_TARGETS=()
BIN_TARGETS=()
if [ "$DO_DUALSENSE" = 1 ]; then
    UNIX_TARGETS+=(
        dlls/winemac.drv/winemac.so
        dlls/winebus.sys/winebus.so
        dlls/winecoreaudio.drv/winecoreaudio.so
    )
    PE_TARGETS+=(
        dlls/winebus.sys/aarch64-windows/winebus.sys
        dlls/mmdevapi/aarch64-windows/mmdevapi.dll
        dlls/hidclass.sys/aarch64-windows/hidclass.sys
        dlls/xinput1_1/aarch64-windows/xinput1_1.dll
        dlls/xinput1_2/aarch64-windows/xinput1_2.dll
        dlls/xinput1_3/aarch64-windows/xinput1_3.dll
        dlls/xinput1_4/aarch64-windows/xinput1_4.dll
        dlls/xinput9_1_0/aarch64-windows/xinput9_1_0.dll
        dlls/xinputuap/aarch64-windows/xinputuap.dll
        dlls/setupapi/aarch64-windows/setupapi.dll
        dlls/xaudio2_9/aarch64-windows/xaudio2_9.dll
    )
fi
if [ "$DO_ENGINE" = 1 ]; then
    UNIX_TARGETS+=(
        dlls/ntdll/ntdll.so
        dlls/win32u/win32u.so
        dlls/winemac.drv/winemac.so
        dlls/mountmgr.sys/mountmgr.so
    )
    BIN_TARGETS+=(
        server/wineserver
    )
    PE_TARGETS+=(
        dlls/ntdll/aarch64-windows/ntdll.dll
        dlls/wow64/aarch64-windows/wow64.dll
        dlls/kernelbase/aarch64-windows/kernelbase.dll
        dlls/kernel32/aarch64-windows/kernel32.dll
        dlls/dwrite/aarch64-windows/dwrite.dll
        dlls/directmanipulation/aarch64-windows/directmanipulation.dll
        dlls/mountmgr.sys/aarch64-windows/mountmgr.sys
        dlls/windows.gaming.input/aarch64-windows/windows.gaming.input.dll
        dlls/windows.networking.connectivity/aarch64-windows/windows.networking.connectivity.dll
        dlls/ws2_32/aarch64-windows/ws2_32.dll
        dlls/wmvcore/aarch64-windows/wmvcore.dll
        dlls/mfsrcsnk/aarch64-windows/mfsrcsnk.dll
        dlls/mf/aarch64-windows/mf.dll
        dlls/quartz/aarch64-windows/quartz.dll
    )
fi

if [ "$UNIX_ONLY" = 1 ]; then
    # Keep only pure-ARM64 winebus.sys in PE_TARGETS when --unix-only is requested.
    NEW_PE=()
    for t in ${PE_TARGETS[@]+"${PE_TARGETS[@]}"}; do
        [[ "$(basename "$t")" == "winebus.sys" ]] && NEW_PE+=("$t")
    done
    PE_TARGETS=(${NEW_PE[@]+"${NEW_PE[@]}"})
fi

# Deduplicate target list
ALL_TARGETS=($(printf '%s\n' "${UNIX_TARGETS[@]}" ${PE_TARGETS[@]+"${PE_TARGETS[@]}"} ${BIN_TARGETS[@]+"${BIN_TARGETS[@]}"} | awk '!seen[$0]++'))

export PATH="$TOOLCHAIN/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:/opt/homebrew/bin:$PATH"
if [ -n "$ARM64EC_BUILD_DIR" ] && [ -d "$ARM64EC_BUILD_DIR" ] && [ "${#PE_TARGETS[@]}" -gt 0 ]; then
    ARM64EC_SRC="$(dirname "$ARM64EC_BUILD_DIR")/wine-src"
    if [ -d "$ARM64EC_SRC" ] && [ "$ARM64EC_SRC" != "$BUILD_SRC" ]; then
        say "Syncing modified files into $ARM64EC_SRC"
        while IFS= read -r rel; do
            [ -n "$rel" ] && [ -f "$WINE_SRC/$rel" ] || continue
            mkdir -p "$ARM64EC_SRC/$(dirname "$rel")"
            cp -f "$WINE_SRC/$rel" "$ARM64EC_SRC/$rel"
        done < <(git -C "$WINE_SRC" status --porcelain -uall | awk '{print $NF}')
    fi
    NON_PE_TARGETS=($(printf '%s\n' "${UNIX_TARGETS[@]}" ${BIN_TARGETS[@]+"${BIN_TARGETS[@]}"} | awk 'NF && !seen[$0]++'))
    DEDUP_PE_TARGETS=($(printf '%s\n' "${PE_TARGETS[@]}" | awk 'NF && !seen[$0]++'))
    say "Building ${#NON_PE_TARGETS[@]} Unix/bin Wine modules in $BUILD_DIR (-j$JOBS)"
    make -C "$BUILD_DIR" Makefile >/dev/null
    make -C "$BUILD_DIR" -j"$JOBS" "${NON_PE_TARGETS[@]}"
    say "Building ${#DEDUP_PE_TARGETS[@]} ARM64X PE Wine modules in $ARM64EC_BUILD_DIR (-j$JOBS)"
    make -C "$ARM64EC_BUILD_DIR" Makefile >/dev/null
    make -C "$ARM64EC_BUILD_DIR" -j"$JOBS" "${DEDUP_PE_TARGETS[@]}"
else
    say "Building ${#ALL_TARGETS[@]} Wine modules in $BUILD_DIR (-j$JOBS)"
    make -C "$BUILD_DIR" -j"$JOBS" "${ALL_TARGETS[@]}"
fi

[ "$DO_INSTALL" = 1 ] || { say "Done (--no-install)."; exit 0; }

LIB="$RUNTIME/lib/wine"
[ -d "$LIB/aarch64-unix" ] || die "Runtime lib dir not found: $LIB/aarch64-unix"

pe_is_arm64x() {
    python3 - "$1" <<'PY'
import struct, sys
p = sys.argv[1]
try:
    d = open(p, 'rb').read()
    if len(d) < 0x40 or d[:2] != b'MZ': sys.exit(1)
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    if d[pe:pe+4] != b'PE\0\0': sys.exit(1)
    opt = pe + 24
    magic = struct.unpack_from('<H', d, opt)[0]
    if magic != 0x20b: sys.exit(1)
    dd = opt + 112
    lc_rva, lc_sz = struct.unpack_from('<II', d, dd + 10 * 8)
    if not lc_rva or lc_sz < 0xd0: sys.exit(1)
    nsec = struct.unpack_from('<H', d, pe + 6)[0]
    optsz = struct.unpack_from('<H', d, pe + 20)[0]
    sec0 = opt + optsz
    lc_off = None
    for i in range(nsec):
        vsize, va, rsize, raw = struct.unpack_from('<IIII', d, sec0 + i * 40 + 8)
        if va <= lc_rva < va + max(vsize, rsize):
            lc_off = lc_rva - va + raw; break
    if lc_off is None or lc_off + 0xd0 > len(d): sys.exit(1)
    chpe = struct.unpack_from('<Q', d, lc_off + 0xc8)[0]
    sys.exit(0 if chpe != 0 else 1)
except Exception:
    sys.exit(1)
PY
}

install_mod() {
    local rel="$1"
    local dst="$2"
    local src="$BUILD_DIR/$rel"
    if [[ "$dst" == *.dll ]] || [[ "$dst" == *.sys ]]; then
        if [ -n "$ARM64EC_BUILD_DIR" ] && [ -f "$ARM64EC_BUILD_DIR/$rel" ]; then
            src="$ARM64EC_BUILD_DIR/$rel"
        fi
        if [ -f "$dst" ] && pe_is_arm64x "$dst" && ! pe_is_arm64x "$src"; then
            printf '  SKIP (ARM64X guard: refusing pure-ARM64 overwrite)  %s\n' "${dst#$RUNTIME/}" >&2
            return 0
        fi
    fi
    [ -f "$src" ] || die "Built module missing: $src"
    [ -f "$dst.protium" ] || [ ! -f "$dst" ] || cp -p "$dst" "$dst.protium"
    rm -f "$dst"
    cp "$src" "$dst"
    if [[ "$dst" == *.so ]] || [[ "$dst" == */bin/* ]]; then
        codesign -f -s - "$dst" >/dev/null 2>&1
    fi
    printf '  INSTALLED  %s\n' "${dst#$RUNTIME/}"
}

say "Installing built modules into $RUNTIME"
for t in "${UNIX_TARGETS[@]}"; do
    base=$(basename "$t")
    install_mod "$t" "$LIB/aarch64-unix/$base"
done
for t in ${PE_TARGETS[@]+"${PE_TARGETS[@]}"}; do
    base=$(basename "$t")
    install_mod "$t" "$LIB/aarch64-windows/$base"
done
for t in ${BIN_TARGETS[@]+"${BIN_TARGETS[@]}"}; do
    base=$(basename "$t")
    install_mod "$t" "$RUNTIME/bin/$base"
done

# Refresh runtime-stock if sibling exists (keep stock d3d12/dxgi, share patched Wine modules)
STOCK="$(dirname "$RUNTIME")/runtime-stock"
if [ -d "$STOCK/lib/wine/aarch64-unix" ]; then
    say "Updating sibling $STOCK with patched Wine modules"
    for t in "${UNIX_TARGETS[@]}"; do
        base=$(basename "$t")
        install_mod "$t" "$STOCK/lib/wine/aarch64-unix/$base"
    done
    for t in ${PE_TARGETS[@]+"${PE_TARGETS[@]}"}; do
        base=$(basename "$t")
        install_mod "$t" "$STOCK/lib/wine/aarch64-windows/$base"
    done
    for t in ${BIN_TARGETS[@]+"${BIN_TARGETS[@]}"}; do
        base=$(basename "$t")
        [ -d "$STOCK/bin" ] && install_mod "$t" "$STOCK/bin/$base"
    done
fi

say "All Wine patches built and installed cleanly."
