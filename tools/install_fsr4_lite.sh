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
        co.mathMode = (std::getenv("FSR4_STRICT_MATH") && std::getenv("FSR4_STRICT_MATH")[0] == '1') ? MTLMathModeSafe : MTLMathModeFast;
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

rt = out / "src/fsr41x/fsr411_runtime.h"
s = rt.read_text()
if "reuseNetPrepared" not in s:
    s = s.replace(
        '''            const bool needRgPrepare = rgGeom.active && rgGeom.usePreTonemapped;
            if (needNetPrepare && !earlyPrepare) {
                // When rg_prepare_color runs right after, overlap both independent
                // colour-prep passes and let rg_prepare_color's barrier publish both.
                dispatch(enc, m4, *slot, *session, "prepare_color",
                         MTLSizeMake(ceil_div(p.rw, 16), ceil_div(p.rh, 16), 1), b, !needRgPrepare);
            }
            if (rgGeom.active) {
                if (!rgSkip && !p.lowResMV) {
                    rg_dispatch(enc, m4, *slot, "rg_motion_display", rgMotionDisplayPso_,
                                {{slot->constants, kRgMotionDisplay}},
                                {b.motion, view.rgMotionRender}, p.rw, p.rh, 8);
                    bNet.motion = view.rgMotionRender;
                }
                if (needRgPrepare) {
                    rg_dispatch(enc, m4, *slot, "rg_prepare_color", rgPreparePso_, {{slot->constants, kRgPrepare}},
                                {b.color, b.exposure, view.autoExposure, view.rgPreparedColor}, p.rw, p.rh, 16);
                }''',
        '''            const bool reuseNetPrepared = rgGeom.active && rgGeom.usePreTonemapped && !rgSkip && !rgGeom.nonLinear && session->preparedColor && view.preparedColor;
            const bool needRgPrepare = rgGeom.active && rgGeom.usePreTonemapped && !reuseNetPrepared;
            if (needNetPrepare && !earlyPrepare) {
                dispatch(enc, m4, *slot, *session, "prepare_color",
                         MTLSizeMake(ceil_div(p.rw, 16), ceil_div(p.rh, 16), 1), b, !needRgPrepare);
            }
            if (rgGeom.active) {
                if (!rgSkip && !p.lowResMV) {
                    rg_dispatch(enc, m4, *slot, "rg_motion_display", rgMotionDisplayPso_,
                                {{slot->constants, kRgMotionDisplay}},
                                {b.motion, view.rgMotionRender}, p.rw, p.rh, 8);
                    bNet.motion = view.rgMotionRender;
                }
                if (needRgPrepare) {
                    rg_dispatch(enc, m4, *slot, "rg_prepare_color", rgPreparePso_, {{slot->constants, kRgPrepare}},
                                {b.color, b.exposure, view.autoExposure, view.rgPreparedColor}, p.rw, p.rh, 16, !rgSkip);
                }''',
        1,
    )
    s = s.replace(
        '''                auto finalColor = rgGeom.usePreTonemapped
                    ? view.rgPreparedColor
                    : ((!rgSkip && !rgGeom.nonLinear && session->preparedColor) ? view.preparedColor : b.color);''',
        '''                auto finalColor = reuseNetPrepared
                    ? view.preparedColor
                    : (rgGeom.usePreTonemapped
                        ? view.rgPreparedColor
                        : ((!rgSkip && !rgGeom.nonLinear && session->preparedColor) ? view.preparedColor : b.color));''',
        1,
    )
    s = s.replace(
        '''    void rg_dispatch(id __strong &enc, bool m4, FrameSlot &slot, const std::string &name, id<MTLComputePipelineState> pso,
                     std::initializer_list<BufferBinding> buffers, std::initializer_list<id<MTLTexture>> textures,
                     uint32_t width, uint32_t height, uint32_t side) {
        if (slot.stageProfiler) slot.stageProfiler->begin_stage(enc, name);
        bind_dense(enc, m4, slot, name, buffers, textures);
        [enc setComputePipelineState:pso];
        [enc dispatchThreadgroups:MTLSizeMake(ceil_div(width, side), ceil_div(height, side), 1)
            threadsPerThreadgroup:MTLSizeMake(side, side, 1)];
        barrier(enc, m4);
        if (slot.stageProfiler) slot.stageProfiler->end_stage(enc);
    }''',
        '''    void rg_dispatch(id __strong &enc, bool m4, FrameSlot &slot, const std::string &name, id<MTLComputePipelineState> pso,
                     std::initializer_list<BufferBinding> buffers, std::initializer_list<id<MTLTexture>> textures,
                     uint32_t width, uint32_t height, uint32_t side, bool publish = true) {
        if (slot.stageProfiler) slot.stageProfiler->begin_stage(enc, name);
        bind_dense(enc, m4, slot, name, buffers, textures);
        [enc setComputePipelineState:pso];
        [enc dispatchThreadgroups:MTLSizeMake(ceil_div(width, side), ceil_div(height, side), 1)
            threadsPerThreadgroup:MTLSizeMake(side, side, 1)];
        if (publish || slot.stageProfiler) barrier(enc, m4);
        if (slot.stageProfiler) slot.stageProfiler->end_stage(enc);
    }''',
        1,
    )
    rt.write_text(s)

rg = out / "src/fsr41x/shaders/fsr41x_reduced_grid.metal"
s = rg.read_text()
if "sampleHistoryH" not in s:
    s = s.replace(
        '''static float3 historyTap(texture2d<float, access::sample> history, float x, float y) {
    return history.sample(linClamp, float2(x, y), level(0.0f)).rgb;
}

static float3 historyRow(texture2d<float, access::sample> history, float3 x, float y, float3 weights) {
    return historyTap(history, x.y, y) * weights.y + historyTap(history, x.x, y) * weights.x +
           historyTap(history, x.z, y) * weights.z;
}

static float3 sampleHistory(texture2d<float, access::sample> history, float2 pos, float2 size) {
    float2 base = floor(pos) + 0.5f;
    float2 f = fract(pos);
    float2 w0 = -0.5f * f * (1.0f - f) * (1.0f - f);
    float2 w3 = -0.5f * f * f * (1.0f - f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w12 = 1.0f - w0 - w3;
    float2 invSize = 1.0f / size;
    float2 lowUV = (base - 1.0f) * invSize;
    float2 midUV = (base + w2 / w12) * invSize;
    float2 highUV = (base + 2.0f) * invSize;
    if (kHistory5Tap) {
        float center = w12.x * w12.y;
        float left = w0.x * w12.y;
        float right = w3.x * w12.y;
        float top = w12.x * w0.y;
        float bottom = w12.x * w3.y;
        return (historyTap(history, midUV.x, midUV.y) * center + historyTap(history, lowUV.x, midUV.y) * left +
                historyTap(history, highUV.x, midUV.y) * right + historyTap(history, midUV.x, lowUV.y) * top +
                historyTap(history, midUV.x, highUV.y) * bottom) / (center + left + right + top + bottom);
    }
    float3 x = float3(lowUV.x, midUV.x, highUV.x);
    float3 weights = float3(w0.x, w12.x, w3.x);
    return historyRow(history, x, midUV.y, weights) * w12.y + historyRow(history, x, lowUV.y, weights) * w0.y +
           historyRow(history, x, highUV.y, weights) * w3.y;
}

static float2 jitteredPosition(uint2 pixel, float2 scale, float2 jitter) {
    return (scale * 0.5f - 0.5f) + scale * float2(pixel) + jitter;
}

static float3 loadColor(texture2d<float, access::read> color, uint2 pos, float gain) {
    float3 sample = color.read(pos).rgb;
    return (kNonLinear || kUsePreTonemapped) ? sample : tm(sample, gain);
}

kernel void fsr41x_rg_final(
    constant RgFinalConstants &c [[buffer(0)]],
    texture2d<float, access::sample> r_history [[texture(0)]],
    texture2d<float, access::read> r_mv [[texture(1)]],
    texture2d<float, access::read> r_depth [[texture(2)]],
    texture2d<float, access::read> r_color [[texture(3)]],
    texture2d<float, access::read> r_input_exposure [[texture(4)]],
    texture2d<float, access::sample> r_heads [[texture(5)]],
    texture2d<float, access::read> r_auto_exposure [[texture(6)]],
    texture2d<float, access::write> rw_history [[texture(7)]],
    texture2d<float, access::write> rw_output [[texture(8)]],''',
        '''static half3 historyTapH(texture2d<half, access::sample> history, float x, float y) {
    return history.sample(linClamp, float2(x, y), level(0.0f)).rgb;
}

static half3 historyRowH(texture2d<half, access::sample> history, float3 x, float y, half3 weights) {
    return historyTapH(history, x.y, y) * weights.y + historyTapH(history, x.x, y) * weights.x +
           historyTapH(history, x.z, y) * weights.z;
}

static half3 sampleHistoryH(texture2d<half, access::sample> history, float2 pos, float2 size) {
    float2 base = floor(pos) + 0.5f;
    float2 f = fract(pos);
    float2 w0 = -0.5f * f * (1.0f - f) * (1.0f - f);
    float2 w3 = -0.5f * f * f * (1.0f - f);
    float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
    float2 w12 = 1.0f - w0 - w3;
    float2 invSize = 1.0f / size;
    float2 lowUV = (base - 1.0f) * invSize;
    float2 midUV = (base + w2 / w12) * invSize;
    float2 highUV = (base + 2.0f) * invSize;
    if (kHistory5Tap) {
        half center = half(w12.x * w12.y);
        half left = half(w0.x * w12.y);
        half right = half(w3.x * w12.y);
        half top = half(w12.x * w0.y);
        half bottom = half(w12.x * w3.y);
        return (historyTapH(history, midUV.x, midUV.y) * center + historyTapH(history, lowUV.x, midUV.y) * left +
                historyTapH(history, highUV.x, midUV.y) * right + historyTapH(history, midUV.x, lowUV.y) * top +
                historyTapH(history, midUV.x, highUV.y) * bottom) / (center + left + right + top + bottom);
    }
    float3 x = float3(lowUV.x, midUV.x, highUV.x);
    half3 weights = half3(half(w0.x), half(w12.x), half(w3.x));
    return historyRowH(history, x, midUV.y, weights) * half(w12.y) + historyRowH(history, x, lowUV.y, weights) * half(w0.y) +
           historyRowH(history, x, highUV.y, weights) * half(w3.y);
}

static float2 jitteredPosition(uint2 pixel, float2 scale, float2 jitter) {
    return (scale * 0.5f - 0.5f) + scale * float2(pixel) + jitter;
}

static half3 loadColorH(texture2d<half, access::read> color, uint2 pos, float gain) {
    half3 sample = color.read(pos).rgb;
    return (kNonLinear || kUsePreTonemapped) ? sample : half3(tm(float3(sample), gain));
}

kernel void fsr41x_rg_final(
    constant RgFinalConstants &c [[buffer(0)]],
    texture2d<half, access::sample> r_history [[texture(0)]],
    texture2d<float, access::read> r_mv [[texture(1)]],
    texture2d<float, access::read> r_depth [[texture(2)]],
    texture2d<half, access::read> r_color [[texture(3)]],
    texture2d<float, access::read> r_input_exposure [[texture(4)]],
    texture2d<half, access::sample> r_heads [[texture(5)]],
    texture2d<float, access::read> r_auto_exposure [[texture(6)]],
    texture2d<half, access::write> rw_history [[texture(7)]],
    texture2d<half, access::write> rw_output [[texture(8)]],''',
        1,
    )
    s = s.replace(
        '''    threadgroup float3 colorTile[16][16];
    threadgroup float depthTile[16][16];
    int2 tileOrigin = 0;
    int2 depthOrigin = 0;
    bool tiled = false;
    bool depthTiled = false;
    if (kUseColorTile && all(groupSize == 16u)) {
        uint2 first = min(gid - lid, size - 1u);
        uint2 last = min(first + 15u, size - 1u);
        int2 firstCenter = int2(rint(jitteredPosition(first, scale, c.jitter)));
        int2 lastCenter = int2(rint(jitteredPosition(last, scale, c.jitter)));
        tileOrigin = clamp(firstCenter - 1, int2(0), renderMax);
        int2 extent = clamp(lastCenter + 1, int2(0), renderMax) - tileOrigin + 1;
        tiled = all(extent <= 16);
        if (tiled && all(int2(lid) < extent)) {
            colorTile[lid.y][lid.x] = loadColor(r_color, uint2(tileOrigin) + lid, gain);
        }
        if (kLowResMV) {
            depthOrigin = clamp(renderPixel(float2(first) - 1.0f, scale), int2(0), renderMax);
            int2 depthEnd = clamp(renderPixel(float2(last) + 1.0f, scale), int2(0), renderMax);
            int2 depthExtent = depthEnd - depthOrigin + 1;
            depthTiled = all(depthExtent <= 16);
            if (depthTiled && all(int2(lid) < depthExtent)) {
                depthTile[lid.y][lid.x] = r_depth.read(uint2(depthOrigin) + lid).x;
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (any(gid >= size)) return;

    float2 pos = float2(gid);
    Reprojection hp = kLowResMV
        ? reproject<true, true>(r_mv, r_depth, pos, outSize, renderSize, int2(c.mvWidth, c.mvHeight),
                                int2(gid), c.mvScale, c.jitterCancel, depthTiled ? depthTile : nullptr, depthOrigin)
        : reproject<true, false>(r_mv, r_depth, pos, outSize, renderSize, int2(c.mvWidth, c.mvHeight),
                                 int2(gid), c.mvScale, c.jitterCancel, depthTiled ? depthTile : nullptr, depthOrigin);
    float4 q = float4(0.0f, 0.0f, 0.0f, -30.0f);
    if (!kSkippedFrame || hp.inside) {
        float2 uv = ((kSkippedFrame ? hp.pos : pos) + 0.5f) / outSize;
        q = float4(r_heads.sample(linClamp, uv, level(0.0f)));
    }
    float e2x = exp2(2.0f * clamp(q.x, -10.0f, 10.0f));
    float corr = (e2x - 1.0f) / (e2x + 1.0f);
    float sx = 2.0f / (exp2(-q.y) + 1.0f);
    float sy = 2.0f / (exp2(-q.z) + 1.0f);
    float alpha = 1.0f / (exp2(-q.w) + 1.0f);
    float cross = corr * 2.0f * sx * sy;
    float sx2 = sx * sx;
    float sy2 = sy * sy;

    constexpr float gaussian = -3.2654933929443359375f;
    float2 j = jitteredPosition(gid, scale, c.jitter);
    int2 center = int2(rint(j));
    int2 topLeft = int2(floor(j));

    // Factorized 3x3 elliptical Gaussian (algebraically identical to per-tap ellipse).
    float3 dx = float3(center.x - 1, center.x, center.x + 1) - j.x;
    float3 dy = float3(center.y - 1, center.y, center.y + 1) - j.y;
    float3 scaledX = dx * c.kuScale.x;
    float3 scaledY = dy * c.kuScale.y;
    float3 gx = scaledX * scaledX * (gaussian * sx2);
    float3 gy = scaledY * scaledY * (gaussian * sy2);
    float gxy = gaussian * cross * c.kuScale.x * c.kuScale.y;
    float3 filterRows[3];
    #pragma clang loop unroll(full)
    for (int y = 0; y < 3; ++y) {
        filterRows[y] = exp2(gx + gy[y] + dx * (dy[y] * gxy));
    }

    // Factorized 2x2 current-frame Gaussian aligned with the rounded 3x3 stencil.
    float2 f = j - float2(topLeft);
    float2 gInv = gaussian * invScale * invScale;
    float2 w0 = exp2(gInv * f * f);
    float2 w1 = exp2(gInv * (1.0f - f) * (1.0f - f));
    float3 wx = center.x == topLeft.x ? float3(0.0f, w0.x, w1.x) : float3(w0.x, w1.x, 0.0f);
    float3 wy = center.y == topLeft.y ? float3(0.0f, w0.y, w1.y) : float3(w0.y, w1.y, 0.0f);
    float curNorm = (w0.x + w1.x) * (w0.y + w1.y);
    float2 peak1D = max(w0, w1);
    float peak = peak1D.x * peak1D.y;

    float3 filtSum = 0.0f;
    float filtNorm = 0.0f;
    float3 curSum = 0.0f;
    float3 boxMin = INFINITY;
    float3 boxMax = -INFINITY;
    float3 smpMid = 0.0f;
    float3 smpRow = -INFINITY;
    float3 smpCol = -INFINITY;
    #pragma clang loop unroll(full)
    for (int y = 0; y < 3; ++y) {
        #pragma clang loop unroll(full)
        for (int x = 0; x < 3; ++x) {
            int2 tap = center + int2(x, y) - 1;
            int2 source = clamp(tap, int2(0), renderMax);
            int2 offset = source - tileOrigin;
            float3 color = tiled ? colorTile[offset.y][offset.x] : loadColor(r_color, uint2(source), gain);
            boxMin = min(boxMin, color);
            boxMax = max(boxMax, color);
            if (kSkipParticleRule) {
                if (y == 1 && x == 1) smpMid = color;
                else if (y == 1) smpRow = max(smpRow, color);
                else if (x == 1) smpCol = max(smpCol, color);
            }

            // Upstream discards negative taps but repeats the right/bottom edge.
            float weight = all(tap >= 0) ? filterRows[y][x] : 0.0f;
            filtSum += weight * color;
            filtNorm += weight;
            curSum += (wx[x] * wy[y]) * color;
        }
    }
    float3 smpUp = kSkipParticleRule ? min(smpMid, min(smpRow, smpCol)) : float3(0.0f);
    // Extremely large jitter / scale can put every weighted tap outside or underflow it.
    float3 cur = curNorm > 0.0f ? curSum / curNorm : loadColor(r_color, uint2(clamp(center, int2(0), renderMax)), gain);
    float3 filt = filtNorm > 0.0f ? filtSum / filtNorm : cur;
    float wm = peak * 0.1f;

    float3 pre = c.reset ? cur : float3(0.0f);
    if (hp.valid && !c.reset) {
        int2 mvSize = int2(c.mvWidth, c.mvHeight);
        bool ghostRule = kSkippedFrame && c.motionClampGate > 0.0f && (c.skipRuleMask & 1u) != 0u;
        bool edgeDiff = false;
        if (ghostRule) {
            // Beta 2 U1 ghost fix: zero history trust on areas uncovered by a nearer moving occluder.
            // Reuse the 4 X+-8 motion comparisons for G1 below so those reads are never duplicated.
            bool cov = false;
            int2 depthPx = kLowResMV ? hp.pixel : clamp(renderPixel(pos, scale), int2(0), renderMax);
            float dX = loadDepth(r_depth, depthPx, renderMax, depthTiled ? depthTile : nullptr, depthOrigin);
            #pragma clang loop unroll(full)
            for (int ci = 0; ci < 5; ++ci) {
                float2 o = ci == 0 ? float2(0.0f)
                         : ci == 1 ? float2(8.0f, 0.0f)
                         : ci == 2 ? float2(-8.0f, 0.0f)
                         : ci == 3 ? float2(0.0f, 8.0f)
                                   : float2(0.0f, -8.0f);
                float2 src = ci == 0 ? hp.pos : pos + o;
                int2 mt = clamp(renderPixel(src, scale), int2(0), renderMax);
                float2 m2 = sampleMotion(r_mv, motionPixelForRender(mt, renderSize, mvSize),
                                         mvSize, c.mvScale, c.jitterCancel);
                bool diff = any(abs((m2 - hp.mv) * outSize) > 0.5f);
                if (ci > 0) edgeDiff = edgeDiff || diff;
                if (diff) {
                    int2 qt = renderPixel(hp.pos - m2 * outSize, scale);
                    if (all(qt >= 0) && all(qt <= renderMax)) {
                        float2 m3 = sampleMotion(r_mv, motionPixelForRender(qt, renderSize, mvSize),
                                                 mvSize, c.mvScale, c.jitterCancel);
                        float dq = r_depth.read(uint2(qt)).x;
                        bool nr = kInvertedDepth ? (dq > dX * 1.02f) : ((1.0f - dq) > (1.0f - dX) * 1.02f);
                        cov = cov || (nr && all(abs((m3 - m2) * outSize) <= 0.5f));
                    }
                }
            }
            if (cov) alpha = 0.0f;
        }
        if (alpha > 0.0f) {
            // Beta 3 EDGEH: clamp slightly off-screen history lookups to the nearest edge
            // instead of substituting black (eliminates dark edge lines during camera pans).
            float2 hpS = clamp(hp.pos, 0.0f, outSize - 1.0f);
            float3 sampled = hp.zeroMotion ? float3(r_history.sample(linClamp, (pos + 0.5f) / outSize, level(0.0f)).rgb)
                                           : sampleHistory(r_history, hpS, outSize);
            float3 hc = max(sampled, 0.0f);
            float3 mapped = hc;
            if (!kNonLinear) {
                // fsr411_exposure maintains (1,0) for manual exposure as well.
                float prevEx = r_auto_exposure.read(uint2(1, 0)).x;
                float pe = (prevEx > 0.0f ? prevEx : ex) /
                           (c.previousPreExposure > 0.0f ? c.previousPreExposure : c.preExposure);
                mapped = abs(k - pe) <= 1e-6f * max(k, 1.0f) ? hc : tm(itm(hc) / pe, gain);
            }
            pre = mapped * (1.0f - wm) + wm * cur;
            if (ghostRule) {
                // Beta 2 G1 + G1H plate fix: clamp history strictly to 3x3 box near motion edges at X or hp.
                bool df = edgeDiff;
                if (!df && !hp.zeroMotion) {
                    #pragma clang loop unroll(full)
                    for (int d = 0; d < 4; ++d) {
                        float2 o = d == 0 ? float2(8.0f, 0.0f)
                                 : d == 1 ? float2(-8.0f, 0.0f)
                                 : d == 2 ? float2(0.0f, 8.0f)
                                          : float2(0.0f, -8.0f);
                        int2 mt4 = clamp(renderPixel(hp.pos + o, scale), int2(0), renderMax);
                        float2 m4 = sampleMotion(r_mv, motionPixelForRender(mt4, renderSize, mvSize),
                                                 mvSize, c.mvScale, c.jitterCancel);
                        df = df || any(abs((m4 - hp.mv) * outSize) > 0.5f);
                    }
                }
                if (df) pre = clamp(pre, boxMin, boxMax);
            }
            if (c.motionClampGate > 0.0f && any(abs(hp.mv * outSize) > 0.25f)) {
                pre = clamp(pre, boxMin - c.motionClampGate, boxMax + c.motionClampGate);
            }
        }
    }
    if (kSkipParticleRule && hp.valid && !c.reset && c.motionClampGate > 0.0f && hp.inside
        && alpha > 0.0f && (c.skipRuleMask & 2u) != 0u) {
        // Beta 2 SMP + SMPUP + SMPHALF: bright changed content without MVs (sparks, particles).
        // Exact early-out: hmax >= hv_center and th >= 0.05, so if smpUp <= hv_center + 0.0499 in
        // every channel then (smpUp - hmax) - th <= 0 is guaranteed without reading the 8 neighbors.
        int2 outMax = int2(size) - 1;
        int2 hq = clamp(int2(rint(hp.pos)), int2(0), outMax);
        float3 hvCenter = r_history.read(uint2(hq)).rgb;
        if (any(smpUp > hvCenter + 0.0499f)) {
            float3 hmin = hvCenter;
            float3 hmax = hvCenter;
            for (int yy = -1; yy <= 1; ++yy) {
                for (int xx = -1; xx <= 1; ++xx) {
                    if (xx == 0 && yy == 0) continue;
                    float3 hv = r_history.read(uint2(clamp(hq + int2(xx, yy), int2(0), outMax))).rgb;
                    hmin = min(hmin, hv);
                    hmax = max(hmax, hv);
                }
            }
            float3 rg = hmax - hmin;
            float3 th = 2.0f * rg + 0.05f;
            float3 ov = max((smpUp - hmax) - th, 0.0f);
            float3 frac = saturate(ov / max(rg, 1e-4f)) * 0.5f;
            alpha *= 1.0f - max(frac.x, max(frac.y, frac.z));
        }
    }
    float3 hn = pre * alpha + (1.0f - alpha) * filt;
    rw_history.write(float4(hn * (1.0f - c.historyStoreBias), hn.x), gid);
    if (!kRcas) {
        float3 outColor = kNonLinear ? clamp(hn, 0.0f, 64000.0f) : clamp(itm(hn) / k, 0.0f, 64000.0f);
        rw_output.write(float4(outColor, 1.0f), gid);
    }''',
        '''    threadgroup half3 colorTile[16][16];
    threadgroup float depthTile[16][16];
    int2 tileOrigin = 0;
    int2 depthOrigin = 0;
    bool tiled = false;
    bool depthTiled = false;
    if (kUseColorTile && all(groupSize == 16u)) {
        uint2 first = min(gid - lid, size - 1u);
        uint2 last = min(first + 15u, size - 1u);
        int2 firstCenter = int2(rint(jitteredPosition(first, scale, c.jitter)));
        int2 lastCenter = int2(rint(jitteredPosition(last, scale, c.jitter)));
        tileOrigin = clamp(firstCenter - 1, int2(0), renderMax);
        int2 extent = clamp(lastCenter + 1, int2(0), renderMax) - tileOrigin + 1;
        tiled = all(extent <= 16);
        if (tiled && all(int2(lid) < extent)) {
            colorTile[lid.y][lid.x] = loadColorH(r_color, uint2(tileOrigin) + lid, gain);
        }
        if (kLowResMV) {
            depthOrigin = clamp(renderPixel(float2(first) - 1.0f, scale), int2(0), renderMax);
            int2 depthEnd = clamp(renderPixel(float2(last) + 1.0f, scale), int2(0), renderMax);
            int2 depthExtent = depthEnd - depthOrigin + 1;
            depthTiled = all(depthExtent <= 16);
            if (depthTiled && all(int2(lid) < depthExtent)) {
                depthTile[lid.y][lid.x] = r_depth.read(uint2(depthOrigin) + lid).x;
            }
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (any(gid >= size)) return;

    float2 pos = float2(gid);
    Reprojection hp = kLowResMV
        ? reproject<true, true>(r_mv, r_depth, pos, outSize, renderSize, int2(c.mvWidth, c.mvHeight),
                                int2(gid), c.mvScale, c.jitterCancel, depthTiled ? depthTile : nullptr, depthOrigin)
        : reproject<true, false>(r_mv, r_depth, pos, outSize, renderSize, int2(c.mvWidth, c.mvHeight),
                                 int2(gid), c.mvScale, c.jitterCancel, depthTiled ? depthTile : nullptr, depthOrigin);
    half4 q = half4(0.0h, 0.0h, 0.0h, -30.0h);
    if (!kSkippedFrame || hp.inside) {
        float2 uv = ((kSkippedFrame ? hp.pos : pos) + 0.5f) / outSize;
        q = r_heads.sample(linClamp, uv, level(0.0f));
    }
    half e2x = exp2(2.0h * clamp(q.x, -7.0h, 7.0h));
    half corr = (e2x - 1.0h) / (e2x + 1.0h);
    half sx = 2.0h / (exp2(clamp(-q.y, -14.0h, 14.0h)) + 1.0h);
    half sy = 2.0h / (exp2(clamp(-q.z, -14.0h, 14.0h)) + 1.0h);
    half alpha = 1.0h / (exp2(clamp(-q.w, -14.0h, 14.0h)) + 1.0h);
    half cross = corr * 2.0h * sx * sy;
    half sx2 = sx * sx;
    half sy2 = sy * sy;

    constexpr half gaussian = -3.265625h;
    float2 j = jitteredPosition(gid, scale, c.jitter);
    int2 center = int2(rint(j));
    int2 topLeft = int2(floor(j));

    half3 dx = half3(float3(center.x - 1, center.x, center.x + 1) - j.x);
    half3 dy = half3(float3(center.y - 1, center.y, center.y + 1) - j.y);
    half2 ku = half2(c.kuScale);
    half3 scaledX = dx * ku.x;
    half3 scaledY = dy * ku.y;
    half3 gx = scaledX * scaledX * (gaussian * sx2);
    half3 gy = scaledY * scaledY * (gaussian * sy2);
    half gxy = gaussian * cross * ku.x * ku.y;
    half3 filterRows[3];
    #pragma clang loop unroll(full)
    for (int y = 0; y < 3; ++y) {
        filterRows[y] = exp2(gx + gy[y] + dx * (dy[y] * gxy));
    }

    half2 f = half2(j - float2(topLeft));
    half2 gInv = gaussian * half2(invScale * invScale);
    half2 w0 = exp2(gInv * f * f);
    half2 w1 = exp2(gInv * (1.0h - f) * (1.0h - f));
    half3 wx = center.x == topLeft.x ? half3(0.0h, w0.x, w1.x) : half3(w0.x, w1.x, 0.0h);
    half3 wy = center.y == topLeft.y ? half3(0.0h, w0.y, w1.y) : half3(w0.y, w1.y, 0.0h);
    half curNorm = (w0.x + w1.x) * (w0.y + w1.y);
    half2 peak1D = max(w0, w1);
    half peak = peak1D.x * peak1D.y;

    half3 filtSum = 0.0h;
    half filtNorm = 0.0h;
    half3 curSum = 0.0h;
    half3 boxMin = half3(65504.0h);
    half3 boxMax = half3(-65504.0h);
    half3 smpMid = 0.0h;
    half3 smpRow = half3(-65504.0h);
    half3 smpCol = half3(-65504.0h);
    #pragma clang loop unroll(full)
    for (int y = 0; y < 3; ++y) {
        #pragma clang loop unroll(full)
        for (int x = 0; x < 3; ++x) {
            int2 tap = center + int2(x, y) - 1;
            int2 source = clamp(tap, int2(0), renderMax);
            int2 offset = source - tileOrigin;
            half3 color = tiled ? colorTile[offset.y][offset.x] : loadColorH(r_color, uint2(source), gain);
            boxMin = min(boxMin, color);
            boxMax = max(boxMax, color);
            if (kSkipParticleRule) {
                if (y == 1 && x == 1) smpMid = color;
                else if (y == 1) smpRow = max(smpRow, color);
                else if (x == 1) smpCol = max(smpCol, color);
            }
            half weight = all(tap >= 0) ? filterRows[y][x] : 0.0h;
            filtSum += weight * color;
            filtNorm += weight;
            curSum += (wx[x] * wy[y]) * color;
        }
    }
    half3 smpUp = kSkipParticleRule ? min(smpMid, min(smpRow, smpCol)) : half3(0.0h);
    half3 cur = curNorm > 0.0h ? curSum / curNorm : loadColorH(r_color, uint2(clamp(center, int2(0), renderMax)), gain);
    half3 filt = filtNorm > 0.0h ? filtSum / filtNorm : cur;
    half wm = peak * 0.1h;

    half3 pre = c.reset ? cur : half3(0.0h);
    if (hp.valid && !c.reset) {
        int2 mvSize = int2(c.mvWidth, c.mvHeight);
        bool ghostRule = kSkippedFrame && c.motionClampGate > 0.0f && (c.skipRuleMask & 1u) != 0u;
        bool edgeDiff = false;
        if (ghostRule) {
            bool cov = false;
            int2 depthPx = kLowResMV ? hp.pixel : clamp(renderPixel(pos, scale), int2(0), renderMax);
            float dX = loadDepth(r_depth, depthPx, renderMax, depthTiled ? depthTile : nullptr, depthOrigin);
            for (int ci = 0; ci < 5; ++ci) {
                float2 o = ci == 0 ? float2(0.0f)
                         : ci == 1 ? float2(8.0f, 0.0f)
                         : ci == 2 ? float2(-8.0f, 0.0f)
                         : ci == 3 ? float2(0.0f, 8.0f)
                                   : float2(0.0f, -8.0f);
                float2 src = ci == 0 ? hp.pos : pos + o;
                int2 mt = clamp(renderPixel(src, scale), int2(0), renderMax);
                float2 m2 = sampleMotion(r_mv, motionPixelForRender(mt, renderSize, mvSize),
                                         mvSize, c.mvScale, c.jitterCancel);
                bool diff = any(abs((m2 - hp.mv) * outSize) > 0.5f);
                if (ci > 0) edgeDiff = edgeDiff || diff;
                if (diff) {
                    int2 qt = renderPixel(hp.pos - m2 * outSize, scale);
                    if (all(qt >= 0) && all(qt <= renderMax)) {
                        float2 m3 = sampleMotion(r_mv, motionPixelForRender(qt, renderSize, mvSize),
                                                 mvSize, c.mvScale, c.jitterCancel);
                        float dq = r_depth.read(uint2(qt)).x;
                        bool nr = kInvertedDepth ? (dq > dX * 1.02f) : ((1.0f - dq) > (1.0f - dX) * 1.02f);
                        if (nr && all(abs((m3 - m2) * outSize) <= 0.5f)) {
                            cov = true;
                            break;
                        }
                    }
                }
            }
            if (cov) alpha = 0.0h;
        }
        if (alpha > 0.0h) {
            float2 hpS = clamp(hp.pos, 0.0f, outSize - 1.0f);
            half3 sampled = hp.zeroMotion ? r_history.sample(linClamp, (pos + 0.5f) / outSize, level(0.0f)).rgb
                                          : sampleHistoryH(r_history, hpS, outSize);
            half3 hc = max(sampled, 0.0h);
            half3 mapped = hc;
            if (!kNonLinear) {
                float prevEx = r_auto_exposure.read(uint2(1, 0)).x;
                float pe = (prevEx > 0.0f ? prevEx : ex) /
                           (c.previousPreExposure > 0.0f ? c.previousPreExposure : c.preExposure);
                mapped = abs(k - pe) <= 1e-6f * max(k, 1.0f) ? hc : half3(tm(itm(float3(hc)) / pe, gain));
            }
            pre = mapped * (1.0h - wm) + wm * cur;
            if (ghostRule) {
                bool df = edgeDiff;
                if (!df && !hp.zeroMotion) {
                    for (int d = 0; d < 4; ++d) {
                        float2 o = d == 0 ? float2(8.0f, 0.0f)
                                 : d == 1 ? float2(-8.0f, 0.0f)
                                 : d == 2 ? float2(0.0f, 8.0f)
                                          : float2(0.0f, -8.0f);
                        int2 mt4 = clamp(renderPixel(hp.pos + o, scale), int2(0), renderMax);
                        float2 m4 = sampleMotion(r_mv, motionPixelForRender(mt4, renderSize, mvSize),
                                                 mvSize, c.mvScale, c.jitterCancel);
                        if (any(abs((m4 - hp.mv) * outSize) > 0.5f)) {
                            df = true;
                            break;
                        }
                    }
                }
                if (df) pre = clamp(pre, boxMin, boxMax);
            }
            if (c.motionClampGate > 0.0f && any(abs(hp.mv * outSize) > 0.25f)) {
                half gate = half(c.motionClampGate);
                pre = clamp(pre, boxMin - gate, boxMax + gate);
            }
        }
    }
    if (kSkipParticleRule && hp.valid && !c.reset && c.motionClampGate > 0.0f && hp.inside
        && alpha > 0.0h && (c.skipRuleMask & 2u) != 0u) {
        int2 outMax = int2(size) - 1;
        int2 hq = clamp(int2(rint(hp.pos)), int2(0), outMax);
        half3 hvCenter = r_history.read(uint2(hq)).rgb;
        if (any(smpUp > hvCenter + 0.0499h)) {
            half3 hmin = hvCenter;
            half3 hmax = hvCenter;
            for (int yy = -1; yy <= 1; ++yy) {
                for (int xx = -1; xx <= 1; ++xx) {
                    if (xx == 0 && yy == 0) continue;
                    half3 hv = r_history.read(uint2(clamp(hq + int2(xx, yy), int2(0), outMax))).rgb;
                    hmin = min(hmin, hv);
                    hmax = max(hmax, hv);
                }
            }
            half3 rg = hmax - hmin;
            half3 th = 2.0h * rg + 0.05h;
            half3 ov = max((smpUp - hmax) - th, 0.0h);
            half3 frac = saturate(ov / max(rg, 1e-4h)) * 0.5h;
            alpha *= 1.0h - max(frac.x, max(frac.y, frac.z));
        }
    }
    half3 hn = pre * alpha + (1.0h - alpha) * filt;
    rw_history.write(half4(hn * half(1.0f - c.historyStoreBias), hn.x), gid);
    if (!kRcas) {
        float3 outColor = kNonLinear ? clamp(float3(hn), 0.0f, 64000.0f) : clamp(itm(float3(hn)) / k, 0.0f, 64000.0f);
        rw_output.write(half4(half3(outColor), 1.0h), gid);
    }''',
        1,
    )
    rg.write_text(s)

rgh = out / "src/fsr41x/fsr41x_reduced_grid.h"
s = rgh.read_text()
if "FSR4_UP_TUNE" not in s:
    s = s.replace("#include <cstdint>\n#include <string>", "#include <cstdint>\n#include <cstdlib>\n#include <string>", 1)
    s = s.replace(
        '''    if (geom.ultraPerformance) {
        geom.gw = rw;
        geom.gh = rh;
        geom.effectiveKu = 1.0f;
    } else {''',
        '''    if (geom.ultraPerformance) {
        geom.gw = rw;
        geom.gh = rh;
        const bool manualKu = cfg.filterWidth >= kMinFilterWidth && cfg.filterWidth <= kMaxFilterWidth;
        const bool upTune = !(std::getenv("FSR4_UP_TUNE") && std::getenv("FSR4_UP_TUNE")[0] == '0');
        geom.effectiveKu = manualKu ? cfg.filterWidth : (upTune ? 1.15f : 1.0f);
    } else {''',
        1,
    )
    rgh.write_text(s)

s = rt.read_text()
if "FSR4_UP_TUNE" not in s:
    s = s.replace(
        '''        const bool rcas = options.rcas && options.sharpness > 0;
        const bool lossy = profile_is_lossy(options.profile);
        const bool liteLossy = options.modelLite && options.profile==Profile::Int8LiteLossy;
        const bool exposureStable = p.previousPreExposure>0.f && p.preExposure>=p.previousPreExposure*.8f
            && p.preExposure<=p.previousPreExposure*1.25f;
        const uint32_t rgAge = p.reset ? 0u : view.rgFramesSinceReset;
        const bool rgSkip = fsr41x_rg::should_skip(options.reducedGrid, rgGeom, p.reset, p.rw, p.rh,
            view.rgPrevRW, view.rgPrevRH, p.uw, p.uh, rgAge, exposureStable);''',
        '''        const bool upTune = rgGeom.active && rgGeom.ultraPerformance &&
            !(std::getenv("FSR4_UP_TUNE") && std::getenv("FSR4_UP_TUNE")[0] == '0');
        float effSharpness = options.sharpness;
        bool rcas = options.rcas && effSharpness > 0;
        if (upTune && !rcas && !(std::getenv("FSR4_UP_RCAS") && std::getenv("FSR4_UP_RCAS")[0] == '0')) {
            const char *us = std::getenv("FSR4_UP_SHARPNESS");
            effSharpness = (us && *us) ? std::clamp((float)std::atof(us), 0.f, 1.f) : 0.55f;
            rcas = effSharpness > 0.f;
        }
        const bool lossy = profile_is_lossy(options.profile);
        const bool liteLossy = options.modelLite && options.profile==Profile::Int8LiteLossy;
        const bool exposureStable = p.previousPreExposure>0.f && p.preExposure>=p.previousPreExposure*.8f
            && p.preExposure<=p.previousPreExposure*1.25f;
        const uint32_t rgAge = p.reset ? 0u : view.rgFramesSinceReset;
        const bool rgSkip = upTune ? false : fsr41x_rg::should_skip(options.reducedGrid, rgGeom, p.reset, p.rw, p.rh,
            view.rgPrevRW, view.rgPrevRH, p.uw, p.uh, rgAge, exposureStable);''',
        1,
    )
    s = s.replace(
        '''            const uint32_t mask = rg_function_mask(options.reducedGrid, p, rgSkip, rcas,
                rgFinalPreTonemapped, rgGeom.nonLinear, rgSkipParticle);''',
        '''            fsr41x_rg::Config rgMaskCfg = options.reducedGrid;
            if (upTune) rgMaskCfg.history5Tap = false;
            const uint32_t mask = rg_function_mask(rgMaskCfg, p, rgSkip, rcas,
                rgFinalPreTonemapped, rgGeom.nonLinear, rgSkipParticle);''',
        1,
    )
    s = s.replace(
        '''        fill_constants(*slot, *session, pNet, sizes, !rgGeom.active && rcas, options.sharpness,
                       options.pixelFix ? std::clamp(options.pixelFixFloor, 0.f, 1.f) : 0.f);''',
        '''        fill_constants(*slot, *session, pNet, sizes, !rgGeom.active && rcas, effSharpness,
                       options.pixelFix ? std::clamp(options.pixelFixFloor, 0.f, 1.f) : 0.f);''',
        1,
    )
    rt.write_text(s)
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

say "Pre-generating FSR 4.1.2 INT8 Lite shader manifests (1080p & 2160p, normal & ultraperf)"
for res in 1080 2160; do
  for di in 1 0; do
    for up in 0 1; do
      python3 "$OUT/tools/fsr412/compile_fsr412.py" \
        --root "$OUT" --builddir "$OUT/build" \
        --res "$res" --depth-inverted "$di" --low-res-mv 1 --optimize 1 --ultra-performance "$up" --external-post-cnb 1
    done
  done
done

say "Installed FSR 4.1.2 INT8 Lite runtime into $OUT"
ls -lh "$OUT/libfsr4_live.dylib"
