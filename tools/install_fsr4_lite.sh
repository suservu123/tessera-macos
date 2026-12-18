#!/bin/bash
set -euo pipefail

R="${D3D12METAL_ROOT:-$HOME/projects/protium-release}"
OUT="$R/fsr4_runtime"
VER="${FSR4_MAC_VERSION:-v4.7}"
URL="https://github.com/UzenUPoZiTiV4ik/fsr4-native-macos/releases/download/crossover-${VER}/fsr4-mac-${VER}-crossover.zip"
SRC_DIR=""
FORCE=0

while [ $# -gt 0 ]; do
  case "$1" in
    --src) SRC_DIR="$2"; shift 2 ;;
    --root) R="$2"; OUT="$R/fsr4_runtime"; shift 2 ;;
    --force) FORCE=1; shift ;;
    -h|--help)
      echo "Usage: $0 [--src <extracted-fsr4-mac-dir>] [--root <protium-release-dir>] [--force]"
      exit 0 ;;
    *) echo "Unknown arg: $1" >&2; exit 1 ;;
  esac
done

say() { printf '\033[1m==>\033[0m %s\n' "$*"; }

TMP=""
cleanup() { [ -n "$TMP" ] && rm -rf "$TMP" || true; }
trap cleanup EXIT

if [ -z "$SRC_DIR" ]; then
  TMP=$(mktemp -d /tmp/tessera-fsr4.XXXXXX)
  say "Downloading fsr4-native-macos ${VER}"
  curl -fsSL "$URL" -o "$TMP/fsr4.zip"
  unzip -q "$TMP/fsr4.zip" -d "$TMP/ext"
  SRC_DIR=$(find "$TMP/ext" -maxdepth 2 -name "Makefile" -exec dirname {} \; | head -n 1)
  [ -n "$SRC_DIR" ] || { echo "error: invalid fsr4-mac archive" >&2; exit 1; }
fi

mkdir -p "$OUT/build"
say "Staging FSR 4.1.2 INT8 Lite assets into $OUT"
rsync -a "$SRC_DIR/build/fsr412_model" "$OUT/build/"
rsync -a "$SRC_DIR/src" "$OUT/"
rsync -a "$SRC_DIR/tools" "$OUT/"
[ -d "$SRC_DIR/shaders" ] && rsync -a "$SRC_DIR/shaders" "$OUT/" || true
[ -d "$SRC_DIR/third_party" ] && rsync -a "$SRC_DIR/third_party" "$OUT/" || true

say "Enabling online Metal source compilation fallback (zero-Xcode support)"
python3 - "$OUT" <<'PY'
import pathlib, sys

out = pathlib.Path(sys.argv[1])

inc = out / "src/fsr41x/fsr412_session.inc"
s = inc.read_text()
old = '    auto lib=[device_ newLibraryWithURL:[NSURL fileURLWithPath:ns(dir+"/"+utf8(entry[@"library"]))] error:&e];'
new = '''    NSString *libPath = ns(dir+"/"+utf8(entry[@"library"]));
    id<MTLLibrary> lib = nil;
    if ([libPath hasSuffix:@".metal"]) {
        NSString *msl = [NSString stringWithContentsOfFile:libPath encoding:NSUTF8StringEncoding error:&e];
        MTLCompileOptions *co = [MTLCompileOptions new];
        co.mathMode = (stage == "pre" || stage == "pre_reuse" || stage == "post" || stage == "post_full" || stage == "post_reuse") ? MTLMathModeSafe : MTLMathModeFast;
        lib = msl ? [device_ newLibraryWithSource:msl options:co error:&e] : nil;
    } else {
        lib = [device_ newLibraryWithURL:[NSURL fileURLWithPath:libPath] error:&e];
    }'''
if old in s:
    inc.write_text(s.replace(old, new, 1))

c411 = out / "tools/fsr411/compile_fsr411.py"
s = c411.read_text()
if "HAS_XCRUN_METAL" not in s:
    s = s.replace(
        'def run(args: list[str], log: Path | None = None) -> bytes:',
        'HAS_XCRUN_METAL = subprocess.run(["xcrun", "--find", "metal"], capture_output=True).returncode == 0\n\ndef run(args: list[str], log: Path | None = None) -> bytes:',
        1,
    )
    s = s.replace(
        'digest.update(run(["xcrun", "metal", "--version"]))',
        'digest.update(run(["xcrun", "metal", "--version"]) if HAS_XCRUN_METAL else b"online-metal-source-v1")',
        1,
    )
    s = s.replace(
        '''        run(["xcrun", "metal", "-std=macos-metal2.3", optimization, *stage_math,
             "-c", metal, "-o", air], output / f"{name}.metal.log")
        run(["xcrun", "metallib", air, "-o", lib_path])
        buffers, textures, samplers = parse_signature(msl, metal_entry)
        kernels[name] = {**stage, "entry": metal_entry, "library": lib_path.name,''',
        '''        if HAS_XCRUN_METAL:
            run(["xcrun", "metal", "-std=macos-metal2.3", optimization, *stage_math,
                 "-c", metal, "-o", air], output / f"{name}.metal.log")
            run(["xcrun", "metallib", air, "-o", lib_path])
            lib_name = lib_path.name
        else:
            lib_path = metal
            lib_name = metal.name
        buffers, textures, samplers = parse_signature(msl, metal_entry)
        kernels[name] = {**stage, "entry": metal_entry, "library": lib_name,''',
        1,
    )
    c411.write_text(s)

c412 = out / "tools/fsr412/compile_fsr412.py"
s = c412.read_text()
if "HAS_XCRUN_METAL" not in s:
    s = s.replace(
        'def run(cmd, cwd=None):',
        'HAS_XCRUN_METAL = subprocess.run(["xcrun", "--find", "metal"], capture_output=True).returncode == 0\n\ndef run(cmd, cwd=None):',
        1,
    )
    s = s.replace(
        '''    air = out.with_suffix(".air")
    lib = out.with_suffix(".metallib")
    run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", generated, "-o", air])
    run(["xcrun", "metallib", air, "-o", lib])
    return generated, lib''',
        '''    if HAS_XCRUN_METAL:
        air = out.with_suffix(".air")
        lib = out.with_suffix(".metallib")
        run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", generated, "-o", air])
        run(["xcrun", "metallib", air, "-o", lib])
        return generated, lib
    return generated, generated''',
        1,
    )
    s = s.replace(
        'digest.update(run(["xcrun","metal","--version"]))',
        'digest.update(run(["xcrun","metal","--version"]) if HAS_XCRUN_METAL else b"online-metal-source-v1")',
        1,
    )
    s = s.replace(
        '''            run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", tile.with_suffix(".metal"), "-o", tile.with_suffix(".air")])
            run(["xcrun", "metallib", tile.with_suffix(".air"), "-o", tile.with_suffix(".metallib")])
            kernels["post_tile"] = dict(info, stage="post_tile", library="post_tile.metallib", tile_side=POST_TILE_SIDE)''',
        '''            if HAS_XCRUN_METAL:
                run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", tile.with_suffix(".metal"), "-o", tile.with_suffix(".air")])
                run(["xcrun", "metallib", tile.with_suffix(".air"), "-o", tile.with_suffix(".metallib")])
                tile_lib = "post_tile.metallib"
            else:
                tile_lib = "post_tile.metal"
            kernels["post_tile"] = dict(info, stage="post_tile", library=tile_lib, tile_side=POST_TILE_SIDE)''',
        1,
    )
    s = s.replace(
        '''                run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", tiled_base.with_suffix(".metal"), "-o", tiled_base.with_suffix(".air")])
                run(["xcrun", "metallib", tiled_base.with_suffix(".air"), "-o", tiled_base.with_suffix(".metallib")])
                kernels[tiled_stage] = dict(spec_info, stage=tiled_stage, library=tiled_stage + ".metallib", tile_side=POST_TILE_SIDE)''',
        '''                if HAS_XCRUN_METAL:
                    run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", tiled_base.with_suffix(".metal"), "-o", tiled_base.with_suffix(".air")])
                    run(["xcrun", "metallib", tiled_base.with_suffix(".air"), "-o", tiled_base.with_suffix(".metallib")])
                    tiled_lib = tiled_stage + ".metallib"
                else:
                    tiled_lib = tiled_stage + ".metal"
                kernels[tiled_stage] = dict(spec_info, stage=tiled_stage, library=tiled_lib, tile_side=POST_TILE_SIDE)''',
        1,
    )
    s = s.replace(
        '''        run(["xcrun","metal","-std=macos-metal2.3","-O3","-c",base.with_suffix(".metal"),"-o",base.with_suffix(".air")])
        run(["xcrun","metallib",base.with_suffix(".air"),"-o",base.with_suffix(".metallib")])
        kernels["prepare_color"]={"stage":"prepare_color","entry":"fsr412_prepare_color","library":"prepare_color.metallib",''',
        '''        if HAS_XCRUN_METAL:
            run(["xcrun","metal","-std=macos-metal2.3","-O3","-c",base.with_suffix(".metal"),"-o",base.with_suffix(".air")])
            run(["xcrun","metallib",base.with_suffix(".air"),"-o",base.with_suffix(".metallib")])
            prep_lib = "prepare_color.metallib"
        else:
            prep_lib = "prepare_color.metal"
        kernels["prepare_color"]={"stage":"prepare_color","entry":"fsr412_prepare_color","library":prep_lib,''',
        1,
    )
    c412.write_text(s)

popt = out / "tools/fsr412/pre_opt.py"
s = popt.read_text()
if "HAS_XCRUN_METAL" not in s:
    s = s.replace(
        '''    air = base.with_suffix(".air")
    lib = base.with_suffix(".metallib")
    run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", source, "-o", air])
    run(["xcrun", "metallib", air, "-o", lib])
    kernels[name] = dict(info, stage=name, library=lib.name, tile_side=PRE_TILE_SIDE)''',
        '''    import subprocess as _sp
    if _sp.run(["xcrun", "--find", "metal"], capture_output=True).returncode == 0:
        air = base.with_suffix(".air")
        lib = base.with_suffix(".metallib")
        run(["xcrun", "metal", "-std=macos-metal2.3", "-O3", "-c", source, "-o", air])
        run(["xcrun", "metallib", air, "-o", lib])
        lib_name = lib.name
    else:
        lib_name = source.name
    kernels[name] = dict(info, stage=name, library=lib_name, tile_side=PRE_TILE_SIDE)''',
        1,
    )
    popt.write_text(s)
PY

say "Compiling hookless arm64 libfsr4_live.dylib"
SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
clang++ -std=c++17 -O2 -fobjc-arc -dynamiclib -arch arm64 \
  -mmacosx-version-min=26.0 -isysroot "$SDKROOT" \
  -I"$OUT/src" -I"$OUT/src/common" -I"$OUT/src/live" \
  -I"$OUT/src/fsr402" -I"$OUT/src/fsr41x" -I"$OUT/src/anr" -I"$OUT/src/netal" \
  -install_name "@rpath/libfsr4_live.dylib" \
  "$OUT/src/live/fsr4_live.mm" \
  "$OUT/src/live/fsr4_panel.mm" \
  "$OUT/src/fsr41x/fsr411_live.mm" \
  "$OUT/src/fsr41x/fsr412_live.mm" \
  -framework Metal -framework Foundation -lz \
  -Wl,-U,_fsr4_netal_encode_live_frame -Wl,-U,_fsr4_netal_invalidate_owner -Wl,-U,_fsr4_netal_release_owner \
  -o "$OUT/libfsr4_live.dylib"
codesign -f -s - "$OUT/libfsr4_live.dylib"

say "Pre-generating FSR 4.1.2 INT8 Lite shader manifests (1080p & 2160p)"
for res in 1080 2160; do
  for di in 1 0; do
    python3 "$OUT/tools/fsr412/compile_fsr412.py" \
      --root "$OUT" --builddir "$OUT/build" \
      --res "$res" --depth-inverted "$di" --low-res-mv 1 --optimize 1 --external-post-cnb 1
  done
done

say "Installed FSR 4.1.2 INT8 Lite runtime into $OUT"
ls -lh "$OUT/libfsr4_live.dylib"
