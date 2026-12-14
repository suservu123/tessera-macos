# DXM-FSR: an own temporal upscaler in FP16 (prototype, offline)

`dxmfsr.metal` is a temporal upscaler of the FSR 2 / TAAU family written for this project, meant to replace MetalFX's
`MTL4FXTemporalScaler` (a closed box) in `src/backend/metalfx.mm` one day. It takes what MetalFX takes: low-res colour,
depth, motion (prev - cur), jitter, pre-exposure; history lives at output size. Colour maths is half, HDR goes through
`c / (1 + max(c))`.

- `dxmfsr_prep`: motion and depth of the closest sample of each 3x3 (edges follow the foreground).
- `dxmfsr_accum`: per output pixel, a 4x4 reconstruction of the current frame with a *narrow* Lanczos-2 (`pad0` = 3x narrower
  than one render pixel) plus a small wide-kernel prior (`pad1` = 0.07 weight, fills the holes of the first frames);
  the history (Catmull-Rom, 5 taps) is reprojected, dropped on depth disocclusion, variance-clipped (`gamma` 2.5) to the 3x3
  of the current frame (anti-ghosting) and blended by *accumulated kernel weight* (history alpha = weight, cap `max_n` 16),
  so sparse, sharp samples add up instead of each frame being normalised to the same weight (that change was worth +4 dB).

`dxmfsr_eval.mm` is the harness (no game): one native frame becomes a sequence, each frame point-sampled at the low
resolution with a Halton jitter, the scene panning by an integer number of output pixels per frame, optionally with a
nearer foreground patch moving the other way (`FG=vx,vy`, tests disocclusion). It runs MetalFX on the same inputs.

    clang++ -std=c++17 -O2 -fobjc-arc -framework Metal -framework MetalFX -framework Foundation $PWD/tools/dxmfsr/dxmfsr_eval.mm -o /tmp/dxmfsr_eval
    /tmp/dxmfsr_eval native.ppm [scale=0.5] [frames=16] [panx] [pany]      # env: FG, NOISE, KS, EPS, GAMMA, MAXN, OUT=<dir>, BENCH=<n>

**Update 2026-12-14 (long runs):** with the first defaults (`pad0` 3, wide prior 0.07) DXM-FSR plateaued at 36.5 dB and MetalFX overtook it after ~40 frames (38.6 at frame 120). The wide prior blurred every frame; with `KS=4`, `EPS=0.01` (now the defaults) it reaches 41.3 dB by frame 60 and stays at 41.3 over 180 frames (pan 2 px/frame), MetalFX 38.5. Variance-clip `GAMMA` and `MAXN` change nothing. The table below is from the old defaults (16 frames) and is out of date.

Results (Expedition 33 frame, 1728x1117, M1 Pro, 2026-12-14; PSNR in 8-bit sRGB against the exact ground truth):

| case (scale 0.5, frame 15) | Lanczos 1 frame | MetalFX | DXM-FSR |
|---|---:|---:|---:|
| static | 30.3 | 34.4 | **36.7** |
| pan (2,0) + foreground (-4,3), whole frame | 29.2 | 32.7 | **35.7** |
| same, band around the foreground's edges | | 28.0 | **33.4** |
| frame 1 / 3 (static) | 30.7 | 31.7 / 32.7 | 32.0 / 34.0 |

Other scales (static, frame 15): 0.667 38.2 vs MetalFX 36.1; 0.333 32.9 vs 32.0. Static flicker (mean abs frame change) 0.10
vs MetalFX 0.07. GPU (back-to-back, warm clocks, 864x559 -> 1728x1117): DXM-FSR prep + accumulate 1.93 ms, MetalFX 2.4 ms.

Caveats: synthetic sequences (global pan + one rigid patch, flat depth per layer, point-sampled native pixels as the "scene",
SDR): MetalFX may be at a disadvantage in such a test, and real games have HDR, transparency, particles, animated
shaders, reactive masks, camera cuts and a depth convention to honour. Not wired into the backend; no game test yet.
Next: reactive mask and reversed-depth paths, scale-aware kernel narrowing, merge with the DXM-SR V4 pass (that pass would
follow this one), then `D3D12MTL_UPSCALER=dxmfsr` in `metalfx.mm` and an A/B in a real game with the watchdog.
