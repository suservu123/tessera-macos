#!/bin/bash
# Bundles Apple VideoToolbox / AudioToolbox GStreamer plugin (libgstapplemedia.dylib, vtdec_hw rank 257)
# into Tessera's Protium runtimes (runtime-d3d12mtl and runtime-stock) so H.264/HEVC game videos
# decode on Apple Silicon Media Engine hardware instead of CPU avdec_h264.
set -euo pipefail

R="${D3D12METAL_ROOT:-$HOME/projects/protium-release}"
SRC="${GST_APPLEMEDIA_SRC:-$HOME/projects/gst-src/prefix/lib/gstreamer-1.0/libgstapplemedia.dylib}"

while [ $# -gt 0 ]; do
  case "$1" in
    --src) SRC="$2"; shift 2 ;;
    --root) R="$2"; shift 2 ;;
    -h|--help)
      echo "Usage: $0 [--src <path/to/libgstapplemedia.dylib>] [--root <protium-release-dir>]"
      exit 0 ;;
    *) echo "Unknown arg: $1" >&2; exit 1 ;;
  esac
done

[ -f "$SRC" ] || { echo "libgstapplemedia.dylib not found at $SRC" >&2; exit 1; }

install_rt() {
  local rt="$1"
  local ext="$rt/lib/external"
  local dst="$ext/gstreamer-1.0/libgstapplemedia.dylib"
  [ -d "$ext/gstreamer-1.0" ] || return 0
  cp -f "$SRC" "$dst"
  chmod 755 "$dst"
  install_name_tool -id "@loader_path/libgstapplemedia.dylib" "$dst"
  for dep in $(otool -L "$dst" | tail -n +2 | awk '{print $1}'); do
    case "$dep" in
      /System/*|/usr/lib/*|@loader_path/*|@rpath/*) ;;
      *)
        local base
        base=$(basename "$dep")
        if [ -f "$ext/$base" ]; then
          install_name_tool -change "$dep" "@loader_path/../$base" "$dst"
        else
          echo "ERROR: missing dependency $base ($dep) in $ext" >&2
          exit 1
        fi
        ;;
    esac
  done
  codesign -f -s - "$dst" >/dev/null 2>&1
  echo "installed: $dst (vtdec_hw VideoToolbox HW decode)"
}

install_rt "$R/runtime-d3d12mtl"
install_rt "$R/runtime-stock"

rm -f "$HOME/.cache/gstreamer-1.0/registry.aarch64.bin"
echo "cleared GStreamer registry cache (~/.cache/gstreamer-1.0/registry.aarch64.bin)"
