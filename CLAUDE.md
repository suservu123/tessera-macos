# CLAUDE.md: project brief for coding agents. Just read one time when I ask if I don't don't need ro read every time you run

Read this first. It replaces re-reading `docs/NOTES.md` (the lab notebook, newest at the
bottom). Open NOTES only for the history of a specific subsystem.

## What this is
- **Tessera-macos** (renamed from dx12-metal on 2026-12-02; env names `D3D12MTL_*`/`D3D12METAL_*`, library names and the local checkout `~/Tessera-macos` keep the
  old name): Direct3D 12 → **Metal 4** and **`d3d11-d3d10`** (Direct3D 10/11 → **Metal 4**, `TESSERA_D3D11_METAL4=0` / `-dxm-d3d11-metal3` falls back to Metal 3) for Windows games on Apple Silicon, under Wine, plus one Steam tool
  (`tessera-macos`, mode `auto`) that detects each game's API (`tools/steam-tool/detect_api.py`) and runs D3D12 on our
  D3D12 layer, D3D10/11 on our `d3d11-d3d10` Metal 4 layer, Vulkan on KosmicKrisp, D3D8/9/OpenGL on wined3d (the last two from Protium's runtime).
  `-dxm-api=…` forces; a D3D12 start failing within 30 s falls back to D3D11 (`<prefix>/tessera-api`). The old tools
  `d3d12-metal` (dx12) and `d3d12-metal-dx11` stay installed for games set to them.
- GPU families: detected up to Apple12; 64-bit atomic emulation below Apple9 (M1, M2), native from M3 (untested).
  HUD clock/power lines hidden by default (`D3D12MTL_HUD_POWER=1`).
- Built on **Protium** (github.com/0xLeathery/protium), standalone at play time since 2026-12-05 (`tools/install.sh`): its Wine 11 (ARM64EC + FEX, hardware TSO,
  macOS fsync) and Steam Play launcher. We replace only the D3D12 path.
- Target hardware: **MacBook Pro M1 Pro, 16-core GPU, 16 GB, macOS 27.3**. Apple7 GPU family: no
  64-bit atomics, no ray-tracing hardware, TBDR.
- Games: **Clair Obscur: Expedition 33** (`1903340`, UE 5.4), **Lies of P** (`1627720`, UE 4.27), **Cyberpunk 2077** (`1091500`, REDengine 4), **ELDEN RING** (`1245620`), **Stellar Blade** (`3489700`, UE 4.26 Denuvo), and **Black Myth: Wukong** (`2358720`, UE 5.0 Denuvo + USharp). All playable on M1 Pro with `0` GPU errors.
- Repo: github.com/suservu123/tessera-macos (public; renamed from dx12-metal, GitHub redirects the old URL). Licence LGPL-2.1.

## Working rules (from the user)
- **Reply in simple Vietnamese.** Code, comments, NOTES and README are in English
  (`docs/HUONG-DAN.md` is the Vietnamese guide).
- Make technical choices yourself. Ask before anything that needs sudo, money or an Apple ID.
  Never type passwords.
- **Push to GitHub after each finished batch of work** (`git push`, no need to ask). Keep this file
  and the README current.
- Every commit message ends with `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`.
- Log findings and measurements in `docs/NOTES.md`, but only work that is kept: an experiment that brings no gain is
  dropped (code and notes), not recorded.
- Check Metal 4 / MetalFX APIs against the SDK headers (`xcrun --show-sdk-path`).
- **GPU safety:** synchronisation experiments go into unit tests first. In a game, always run a
  watchdog that kills it on `GPU error`. Removing barriers once hung the GPU and WindowServer.

## Layout
- `include/d3d12mtl_abi.h`: frontend ↔ backend command stream and calls.
- `include/d3d12mtl_metalfx.h`: the private MetalFX commands (via `SetPrivateData` GUIDs).
- `src/frontend/`: D3D12 COM objects, command-list recording (ARM64X PE DLL `d3d12.dll` + Agility SDK `619` real-thunk `d3d12core.dll`, `ID3D12SDKConfiguration1` / `ID3D12DeviceFactory`, LUID singleton `Device`, real `MTL4CounterHeap` GPU timestamps).
- `src/common/`: shared headers (`formats.hpp`, `stages.hpp`, `metal4_safety.h` `archiveUsage.db` cleanup, `flight_recorder.h` lock-free ARM64 `cntvct_el0` TLS Flight Recorder).
- `src/dxgi/`: DXGI.
- `src/backend/`: the macOS side (`d3d12.so`).
  - `backend.mm`: replay, encoders, barriers, ExecuteIndirect, queue sync, cross-queue `zero_new_textures` sync, Apple Silicon P-core QoS steering, dispatch (`d3d12mtl_backend_call`).
  - `metalfx.mm`: Apple `MTL4FXTemporalScaler` + **`DXM-SR V4.2 TNR`** (`D3D12MTL_MFX_NEXT=3` default: Auto Bayer `2×2` De-Dither pre-pass, every-frame 16-ch context, pan anti-shimmer, YCoCg Chroma Lock, 5-tap Bounded RCAS; `metalfx_cnn.inc` + weights), MetalFX temporal denoised scaler (DLSS RR), FXAA (`-dxm-aa`).
  - `raytracing.mm`: DXR 1.1 BLAS/TLAS descriptors (Metal 4 + Metal 3 bridge), AS graveyard, `rt_prebuild_info`.
  - `resources.mm`: heaps, buffers, textures, tiled resources (Tier 4 sparse), views, samplers, resource graveyard.
  - `metalfx_cnn.inc`: **`DXM-SR`** post-MetalFX shaders: Next V2 TNR DeepReuse / MS2L-C8 (`metalfx_next_weights.inc`), v5 sep8 luma CNN (`metalfx_v5_weights.inc`), and v4 analytical landing + shadow stipple denoiser.
  - `shader.mm`: MSC 4.0.3 (optional flags, `Apple10` clamp, thread-local `dxbc_to_dxil`, fragment-only `D3D12MTL_RO_NOBOUNDS=1`, `D3D12MTL_NO_SAMPLE_NAN0=1`), persistent `.mtlar` `MTL4Archive` + LMDB-safe `PsoArchiveState` plain-compiler split (`D3D12MTL_PSO_ARCHIVE_MAX`), root signatures, GS/Tess->Mesh pipelines, E-core `QOS_CLASS_UTILITY` `PsoPool` (`<=4` workers on `<=16 GB`, `8 MB` stack), dedicated `d3d12mtl.pso_jobs` malloc zone + `SharedShaderBlob` in-flight DXIL interning + async `reclaim_pso_memory()`, pressure-evicted `MTLLibrary` cache.
  - `present.mm` / `present_internal.hpp`: swap chain, real `SetHDRMetaData` + **ITU-R BT.2390 Hermite EETF** + `ExtendedLinearDisplayP3` HDR10 shader (`present_pq_edr_fs`), zero-pass fused Post-FX (TPDF dithering, gamma/contrast/vibrance, LMS Daltonization, 33³ `.cube` 3D LUT), aspect/integer scale modes, `DXM`/`ANR` OSD badge, Cmd+Tab background P-core demotion + `BG_FPS=15`, Flight Recorder `stall_dump()`, safe drawable teardown.
  - `framegen.mm` + `anr_runtime.hpp` / `anr_runtime.mm`: **`DXM-FG Next v3.2` (default) & legacy `ANR FG-V.B20` neural multi-frame generation (`2x` & `3x`)**, async drawable presenter, live `Option+G` / `F9` hotkey toggling `2x ↔ 3x`.
  - present watchdog (`present.mm`): normal presents run on their own queue (`D3D12MTL_PRESENT_QUEUE`, default 1); if it makes no progress for 1 s (a drawable macOS never hands back, seen after Cmd+Tab), its event is signalled from the CPU so the game queue never hits a GPU timeout; `D3D12MTL_TEST_PQ_STALL=N` tests it.
  - `pacing.mm`: presentation pacing, PE↔Unix Reflex latency bridge, unified tearing-safe `mach_wait_until` FPS cap, `IOPMAssertion` display sleep guard, thermal/battery/low-wattage USB-C charger drain guard, battery EDR headroom cap, Carbon TIS auto-ABC Vietnamese/CJK IME guard + process-local `ApplePressAndHoldEnabled=NO`, display capture guard.
  - `hud.mm` (+ `src/common/hud_common.hpp`): Metal Performance HUD (`MTL_HUD_ENABLED=1`) shared across D3D12, D3D11, Vulkan, D3D9, D3D8. Minimal default (`-dxm-hud`, 3–6 lines: API, `CPU % + W`, `GPU % + W`, plus conditional `DXM-SR` input res, `DXM-FG` `2x`/`3x`, `HDR` only when active); optimization mode (`-dxm-hud-opt` / `-dxm-hud-full` / `D3D12MTL_HUD_DETAIL=1`, live) adds shader tasks, FEX, MHz, passes/render/barriers, draws/dispatches, `Submit CPU`, `1% Low`, `VRAM/Lib`, full SR/FG/HDR/Thermal.
  - `nanite.mm`: Nanite page-request filtering & readback debugging (`D3D12MTL_NANITE_FIX` / `NANITE_CHECK`).
  - `peek.mm`: per-render-pass frame debugging & thumbnail dumping (`D3D12MTL_PEEK_DIR`).
  - `dxil_patch.cpp`: DXIL rewrites through DXC (Nanite 64-bit atomic emulation, typed-buffer offsets, `MUL-03` 32-bit constant-dividend `Bfrev × 2` fix for macOS 27.3).
- `src/d3d11-d3d10/` (+ `d3d11.mk`, `tests/m4_d3d11.c`): **Direct3D 11 / 10 → Metal 4** unix library (`winemetal.so`, Objective-C MRC, LGPL-2.1+): `unix/winemetal_metal4.{h,m}` implements the Metal 4 backend (`TESSERA_D3D11_METAL4=1` default, `TESSERA_D3D11_METAL4=0` falls back to Metal 3 in `unix/winemetal_unix.c`); `airconv_dlopen.c` forwards `SM50*` shader conversion to `winemetal.so.protium` (or `TESSERA_D3D11_AIRCONV_PATH`). Installed into both `runtime-d3d12mtl` and `runtime-stock` by `make -f x64.mk install`.
- `src/ags_metal/ags.cpp`: drop-in `amd_ags_x64.dll` (AMD AGS 5.0.x) → HDR10 display + `agsSetDisplayMode` → swap chain colour space
  (Elden Ring offers HDR only through AGS on an AMD GPU; the tool swaps it in and reports vendor AMD).
- `tools/dxmfsr/`: **DXM-FSR** prototype, an own FP16 temporal upscaler (FSR 2 / TAAU family) to replace MetalFX one day; offline harness against MetalFX, not wired into the backend yet (README there).
- `src/ngx_metalfx/nvngx.cpp` (+ `src/dxgi/ngx_trust.hpp`, `src/nvapi`): NGX core (`nvngx.dll`) for every game that ships `nvngx_dlss.dll` (default on; `-dxm-no-dlss` to opt out): Super Resolution (including `DLSS.Input.Bias.Current.Color.Mask` reactive mask) through MetalFX's temporal scaler + `DXM-SR`, Ray Reconstruction via `MTL4FXTemporalDenoisedScaler`, and DLSS Frame Generation (`sl.dlss_g`, feature 11, 2x & 3x MFG) routed to ANR at present. Native AMD FSR and Intel XeSS DLLs run untouched. Tests `m4_ngx`, `m4_nvapi`, `m4_denoiser`.
- `src/linux_engine/` + `tools/linux-engine/`: the **Linux engine bridge** (games with Linux EAC, e.g. Elden Ring):
  x86-64 Linux Wine on voile-lkd/FEX in `~/projects/linux-engine`, our backend as a FEX thunk plugin
  (`libtessera_bridge.dylib`), swap chains through wsd memfd frames, Steam through Proton's lsteamclient + Valve's
  Linux steamclient.so (64-bit channel of the Mac's Steam build) talking to the Mac's Steam. ELDEN RING reaches its
  title screen with EAC on (301); presents are asynchronous (title 60 fps vs 39), gamepads through voile's
  `obelisk-input`, `-dxm-hud` shows the Metal HUD in wsd. The Steam tool uses it only with `-dxm-linux` (since 2026-12-04; before, games with an `EasyAntiCheat` folder went there) (NOTES, "Linux
  engine bridge", "Steam on the Linux engine", "ELDEN RING on the Linux engine").
- `tools/steam-tool/run` (+ `ue_config.sh`, `pad_config.sh`, `mods_hw.sh`, `detect_api.py`, `apple_hw.py`): the Steam Play tool. It handles:
  - options from `d3d12-metal.conf`, and the `-dxm-…` launch flags;
  - UE `Engine.ini` cvars & hardware profile (`ue_config.sh`), DualSense probe & `tessera-pad.conf` (`pad_config.sh`), auto proxy-DLL mod loader & Apple Silicon HW ID (`mods_hw.sh`);
  - installing our `nvngx.dll` / `nvapi64.dll` (DLSS) and `amd_ags_x64.dll` (AGS 5.0 HDR), while restoring any legacy `.orig` FSR/XeSS backups.
- **`tools/install.sh`** (1-click, `Install Tessera.command`): standalone install, no `Protium.app` at play time: `<root>/runtime-stock` (our runtime with the stock d3d12/dxgi back, for D3D11/Vulkan/wined3d), `<root>/steamplay` (Protium's launcher, vendored GPL-3 in `third_party/protium-steamplay`), `<root>/python`; Steam Play through NotProton's Steam hook (its app downloaded into /Applications when missing, the user clicks Install; no CrossOver needed: licence only gates its CrossOver tool; `--no-notproton` or no hook in 10 min →), else the platform switch + mappings (Protium's own `setup` cannot read Steam's split `appcache/appinfo/` since 2026); blocks Steam updates in `steam.cfg`. `tools/package.sh` packs the runtime for other Macs (`--runtime`). `tools/uninstall.sh` (`Uninstall Tessera.command`) undoes it (markers `<root>/.tessera-switch`, `.tessera-steamcfg`); saves kept unless `--all`.
- `tools/run_game.sh` (direct Shipping exe) hangs E33 in ~half the runs; the Steam path (its launcher) does not.
- `tools/update_upstream.sh [--check] [--no-push] [source…]`: new releases of Protium's launcher, DirectX-Headers,
  DXC → pins moved, rebuilt, both test suites, commit + push only if all pass.
- `tools/install_steam_tool.sh`, `tools/run_game.sh <appid> [secs]`, `tools/game_status.sh`,
  `tools/fetch_deps.sh`, `tools/doctor.py` (zero-sudo health check), `tools/cache_gc.py` (LRU/OS-build shader/PSO cache GC).
- `tests/`: `m1…m4_*` run by `make test`; `m5_drawbench` is a benchmark, not in the suite.

## Build and test
- `make && make test`: native macOS D3D12 lib + tests plus `d3d11-d3d10` (`make -f d3d11.mk test`, both `TESSERA_D3D11_METAL4=1` and `TESSERA_D3D11_METAL4=0`) under `MTL_DEBUG_LAYER=1`. All must pass.
- `make -f x64.mk install`: Windows DLLs plus `d3d12.so` and `d3d11-d3d10`'s `winemetal.so`, installed into
  `~/projects/protium-release/runtime-d3d12mtl` (and `winemetal.so` into `runtime-stock` if present, preserving Protium's original once as `winemetal.so.protium`; **Protium 0.7.0** since
  2026-12-05; 0.6.1 kept as `Protium-0.6.1.app` / `runtime-d3d12mtl-0.6.1`).
  New Protium release: its Wine commit is in `SharedSupport/licenses/SOURCE.txt`; apply & build the unified Wine patch stack via `tools/build_wine_patches.sh` (`patches/README.md`).
- `make -f x64.mk test`: the same tests as x86-64 Windows programs in Wine/FEX, plus `m4_ngx` and `m4_nvapi`.
- `make -f wine.mk test`: the arm64 Windows variant.
- `.inc` files are build dependencies; shader cache key changes need a version bump in
  `shader.mm`, or stale cached entries come back.
- After changing the tool: `tools/install_steam_tool.sh`.

## Defaults (Steam tool, as of 2026-12-02)
On by default:
- **`DXM-SR` (Next V2 DeepReuse / v5) + MetalFX upscaling through DLSS (`nvngx.dll`, `D3D12METAL_DLSS=1`, default on for games shipping `nvngx_dlss.dll`; `-dxm-no-dlss` opts out; live `D3D12MTL_MFX_SR=1`, `D3D12MTL_MFX_NEXT=3`, `D3D12MTL_MFX_NN=1`, `D3D12MTL_MFX_CRISP=0.5`, `D3D12MTL_MFX_AE=0`).** Native AMD FSR and Intel XeSS DLLs run untouched (custom `ffx_metalfx`/`xess_metalfx` hooks were removed on 2026-12-08). With `DXM-SR` active, UE5 gets `r.MipMapLODBias=-0.5`, smoother 2-ray×4-sample VSM SMRT penumbras (`r.Shadow.Virtual.SMRT.RayCountDirectional=2`, `SamplesPerRayDirectional=4`, `TexelDitherScaleDirectional=0.5`), and `r.Tonemapper.Sharpen=0` (0.5 without DXM-SR).
- **`ANR FG-V.B20` neural frame generation (`2x` default, live toggleable `2x ↔ 3x`)**: whenever
  `~/projects/protium-release/anr_runtime_v20/manifest.json` exists, `tools/steam-tool/run` automatically exports
  `FSR4_ANR_RUNTIME` with **zero Steam Launch Options needed**. Turning Frame Generation
  on/off is controlled by the game's own DLSS Frame Generation menu setting (or `-dxm-fg` for games without FG; HUD shows `Inactive` when off); when enabled,
  pressing **`Option + G`** or **`F9`** switches strictly between **`ANR 2x` ↔ `ANR 3x`** with a 2.6 s top-left Metal OSD badge.
  (`MetalFX 2x` FG and hotkey `Off` were removed per the user's choice; `ANR 4x` is intentionally disallowed because
  `CAMetalLayer`'s hard `maximumDrawableCount = 3` ceiling stalls `nextDrawable` and can lock exclusive display capture.)
- **Apple Silicon P-core QoS steering (`D3D12MTL_QOS=1`, `D3D12MTL_PCORE_QOS=1`)**: prevents macOS from scheduling game/TaskGraph threads onto M1 Pro's 2 Efficiency (`Icestorm`) cores.
- Nanite **on everywhere again since 2026-12-05** (emulated on M1/M2, `-dxm-no-nanite` off) with UE's own HW/compute raster split (compute-only, `r.Nanite.MinPixelsPerEdgeHW=100000`, dropped E33's far floors; the HW path is bit-exact against a DXIL interpreter and draws a real backdrop mountain whose shadow covers E33's canyon; shadowed areas with Lumen + emulated Nanite still come out too dark), `r.Nanite.MaxPixelsPerEdge=2` (`-dxm-nanite-edge=N`; +3 % in E33, same picture), foliage density `0.75` (`grass.DensityScale=0.75 foliage.DensityScale=0.75`)
- virtual shadow maps (`-dxm-fast-shadows` = cascaded)
- **the game's own GI and reflections (its Lumen), since 2026-12-04** (`D3D12METAL_LUMEN=game`): SSGI lost the sun's warm bounce and flashed at screen-space boundaries in E33's canyon (grey picture); Lumen + no Nanite: right picture, ~37 fps with DXM-SR at 50 %
- UE5 GPU skin cache **off** (`r.SkinCache.Mode=0`)
- full-screen windows capture the displays (Wine `CaptureDisplaysForFullscreen`, written into the prefix only when `user.reg` differs;
  `D3D12MTL_CAPTURE_GUARD` asks Wine to capture again when it did not after Cmd+Tab, logged as "display capture:")

Flags (after `%command%` in Steam Launch Options):

| Flag | Effect |
|---|---|
| `-dxm-no-nanite` / `-dxm-nanite` | Nanite off / on (default; emulated on M1/M2) |
| `-dxm-nanite-edge=N` | `r.Nanite.MaxPixelsPerEdge` (default 2; 1 = UE's own) |
| `-dxm-fast-shadows` / `-dxm-no-fast-shadows` | cascaded shadows / virtual shadow maps (default) |
| `-dxm-gi=game` / `-dxm-lumen` / `-dxm-no-lumen` | the game's own GI (default) / Lumen in light settings / SSGI + SSR |
| `-dxm-skincache` | GPU skin cache back on |
| `-dxm-dlss` / `-dxm-no-dlss` | DLSS -> MetalFX through our NGX core: **default for every game that ships `nvngx_dlss.dll` since 2026-12-07** (the user's choice; before: only without AMD FidelityFX / XeSS DLLs); no launch option needed, the game's DLSS (frame) generation settings drive ANR 2x/3x; `-dxm-no-dlss` keeps FSR / XeSS. Reports an NVIDIA GPU, the signature check accepts our core (`D3D12MTL_NGX_SIGNED_FILE`). Expedition 33 ships DLSS too, so it now takes this path (untested; the tool keeps a one-time copy `SharedGameUserSettings.sav.dxm-bak` because an NVIDIA GPU reruns its benchmark) |
| `-dxm-no-nvapi` | with DLSS: leave out our `nvapi64.dll` (NVIDIA Streamline: DLSS frame generation -> ANR, multi-frame up to 3x; `D3D12MTL_DLSSG=0` turns the frame generation offer off; NOTES 2026-12-06/07; tested in Cyberpunk) |
| `-dxm-no-nn` / `-dxm-nn=N` | v4 only / strength of the learned residual (default 1) |
| `-dxm-fsr` | **DXM-FSR** (own FP16 temporal upscaler, `src/backend/dxmfsr.mm` + `dxmfsr_shader.inc`) instead of MetalFX's scaler, followed by `DXM-SR` (`D3D12MTL_DXMFSR=1`, live; falls back to MetalFX when DXM-SR is off, at native DLAA, or on the M3 bridge; tunables `D3D12MTL_DXMFSR_KS` 4, `_EPS` 0.01, `_GAMMA` 2.5, `_MAXN` 16, `_DEPTH` 0.1; not game-tested yet) |
| `-dxm-no-sr` / `-dxm-sr-crisp=N` | DXM-SR off / detail gain (default `0.5`) |
| `-dxm-anr-fg=2x\|3x` / `-dxm-no-anr-fg` | start in ANR `2x` or `3x` (default: the mode last picked with the hotkey, per game in `<prefix dir>/anr-fg-mode`, `D3D12MTL_FG_STATE`; `Option+G` / `F9` toggles `2x ↔ 3x` live; `-dxm-no-anr-fg` bypasses ANR) |
| `-dxm-fg` | ANR FG for games without FSR FG (`D3D12MTL_FG_FORCE=1`): motion block-matched from the frames (`flow_frame`, framegen.mm), constant depth, static pixels (HUD) kept from the real frame (`D3D12MTL_FG_HUD=0` off); Elden Ring 32 → 56.8 shown 2x / 79.6 3x. With `-dxm-upscale` the network and generated frames stay at the back buffer's size and the presenter scales every shown frame (real or generated) to the window with MetalFX spatial + `DXM-SR` (Elden Ring 1168x755 -> 1728x1117: 27 -> 54 fps shown, about the same as full-size FG) |
| `-dxm-aa[=0..1]` | FXAA 3.11 (`dxm_fxaa`, metalfx_cnn.inc) on the game's image before `-dxm-upscale`'s MetalFX spatial scaler, for games whose own anti-aliasing is off or weak (`D3D12MTL_AA`, live; default off; no measurable fps cost in Elden Ring) |
| `-dxm-upscale` | games without an upscaler: the game set to a lower resolution, MetalFX spatial to the window size, then `DXM-SR` (`dxm_sr_encode`; `D3D12MTL_UPSCALE=1`, live; fullscreen keeps the desktop mode); Elden Ring 1168x755 36.8 fps vs ~32 native |
| `-dxm-anr-scale=N` | ANR network size as a fraction of the output (default `0.8`: +7 % real fps in 3x, slightly softer generated frames; `1` = full) |
| `-dxm-low-latency` | at most 1 presented frame unfinished on the GPU (UE already keeps ~0.8 extra; saves ~2 ms) |
| `-dxm-allow-tearing` | follow the game's VSync off (tears full screen); by default presents are display-synced |
| `-dxm-pad-xinput` / `-dxm-pad-raw` | PlayStation pads as Xbox (XInput) pads / as themselves (raw HID). Default: raw only when the game's executables name the DualSense (Cyberpunk, E33), else XInput (Elden Ring, Lies of P) |
| `-dxm-rumble=N` | rumble curve `out = in^N` (default `0.6`: stronger low/mid rumble; `1` = as the game sends it) |
| `-dxm-no-mouselook` | Wine warps the pointer as before (mouselook with raw `GCMouse` input is on by default for the game exe) |
| `-dxm-env:D3D12MTL_ANR_DEBUG=1` | tint generated ANR frames where motion/depth are doubtful (red halo, magenta un-vectored, cyan motion boundary); `D3D12MTL_ANR_GUARD=0` turns the default motion guards off (silhouette dilation, un-vectored fill); `-dxm-env:D3D12MTL_STALL_MS=N` logs a diagnostic dump when no Present completes for N ms (default 6000, 0 off) |
| `-dxm-no-sharpen` / `-dxm-sharpen=N` | Unreal sharpening after the upscale (default `0` with `DXM-SR`, `0.5` without) |
| `-dxm-hud` / `-dxm-hud-opt` | Minimal Metal HUD (`-dxm-hud`: API, `CPU % + W`, `GPU % + W`, conditional `DXM-SR` input res / `DXM-FG` `2x`/`3x` / `HDR`) vs full optimization HUD (`-dxm-hud-opt` / `-dxm-hud-full` / `D3D12MTL_HUD_DETAIL=1`: shader tasks, FEX with `FEX_PROFILESTATS=1`, MHz, passes/barriers, draws/dispatches, `Submit CPU`, `1% Low`, VRAM/Lib, full SR/FG/HDR/Thermal) via `MTLHUDService` |
| `-dxm-no-hdr` | SDR only (HDR10/scRGB via EDR are offered on HDR screens; also puts back a game's own AMD AGS DLL) |
| `-dxm-vendor-amd` | report an AMD GPU (`0x1002`) |
| `-dxm-profile[-ms=N]` | GPU profile in the log |
| `-dxm-no-fsync` | Wine fsync off |
| `-dxm-cvar:NAME=value` | an Unreal console variable written into Engine.ini (rewritten every launch) |
| `-dxm-d3d11-metal3` / `-dxm-d3d11-metal4` | D3D11/D3D10 (`d3d11-d3d10`): force Metal 3 fallback (`TESSERA_D3D11_METAL4=0`) / Metal 4 (`TESSERA_D3D11_METAL4=1`, default) |
| `-dxm-env:NAME=value` | any `D3D12MTL_*`, `D3D12METAL_*`, `TESSERA_*`, `MTL_*`, `WINE_FSYNC_*` or `FEX_*` variable |
| `-dxm-foliage=<0..1>` | UE5 grass/foliage density (default 1; 0.5: E33 +11 % at native) |
| `-dxm-no-capture` | full-screen windows do not capture the displays (default on: else WindowServer composites, ~22 % GPU) |
| `-dxm-linux` / `-dxm-no-linux` | force the Linux engine (EAC games) / keep the usual path (default: the usual path for every game) |
| `-dxm-print` | dry run, written to `logs/steam-tool.log` |

## Key mechanisms (one line each)
- Descriptors are MSC `IRDescriptorTableEntry`s in shared buffers. Root arguments go at argument-table
  index 2, the heaps at 0 and 1.
- Metal 4 barrier scoping, encoder fusion & cross-encoder overlap (`backend.mm`, live, default 1 since 2026-12-08; test `m4_stagebarrier`, `m4_queuewait`): `D3D12MTL_CMP_BARRIER_SCOPE=1` tracks per-consumer dirty stages inside open compute encoders (skipping Fragment-only/no-op barriers and folding pending `ClearUAV` barriers), and `D3D12MTL_STAGE_BARRIERS=1` narrows barrier-free `Render <-> Compute` queue barriers to intra-domain `kRender->kRender` / `kComp->kComp` plus Fragment-only `Compute -> Render` overlap (`MTLStageFragment | MTLStageTile`), paired with list-end producer barriers and `ResolveQueryData` guards. Paired with zero-read compute UAV texture clears (`D3D12MTL_CLEAR_UAV_CS=2`, promoted default since 2026-12-09: lazy 9-kernel MSL clear for all `level 0` texture UAV clears + Private `FILL_U64` `fillBuffer` fast-path), `Replayer` cached `live_value()` flags + `SET_COMPUTE_PSO`/root-arg dedup, `OpenBatch` `4 ms` `open_t0` cap, and mesh/object `ThreadgroupSizeIsMultipleOfThreadExecutionWidth=YES` (`shader.mm`). Promoted shader defaults (2026-12-09): **`D3D12MTL_RO_NOBOUNDS=1` strictly for read-only Fragment shaders with zero UAVs** (`=2` all read-only stages, `=0` off; preserves `m4_vsmraster` VS OOB zero-reads) and **`D3D12MTL_NO_SAMPLE_NAN0=1`** (`=0` off). `D3D12MTL_FUSE_EI_PREPASS=1`, `D3D12MTL_SKIP_MET_WAITS=1`, `D3D12MTL_FRAG_ONLY_FIX=1` remain default 1; `D3D12MTL_TBDR_DONTCARE=0` stays opt-in.
- Indirect dispatches: the pre-passes of a run of them (to the next barrier) are one batched dispatch
  (`D3D12MTL_EI_COMPUTE_BATCH`, +29 % in E33).
- ExecuteIndirect: unpatched indirect draws with no `pCountBuffer` (`!count_va && !num_patches && !emulated_mesh && kind != D3DMTL_EI_DISPATCH`, 4B-aligned) bypass the pre-pass compute encoder completely and invoke Metal 4 indirect draw commands directly (`D3D12MTL_EI_DIRECT=1`, live, default 1 since 2026-12-08; cuts EI pre-pass compute encoders `13 -> 2..6`/frame, `+0.63..+0.94 fps` / `-1.7..-2.4 ms` GPU / `-0.45 ms` CPU in E33). Indirect dispatches (`D3DMTL_EI_DISPATCH`) stay on the in-encoder `hoist_ei_dispatches`/`ei_prepare` path (direct indirect dispatches caused `64×64` tile checkerboard tearing during fast spins in Cyberpunk 2077). Remaining count-buffered or root-patched pre-passes of a render pass still run as **one** batched dispatch (`ei_prepare_batch`) before the pass. A cursor, not a search: 0.47 µs of CPU per command.
- Deferred clears become load actions. Kernel writes to game UAV textures from our own MSL are
  lost (found with the voxel GI experiment, removed 2026-11-30; see NOTES).
- Unaligned typed buffer views: the view width is `16k + elem_off`, and the DXIL adds
  `GetDimensions & 15` to the index. `m3_formats FORMATS_FIRST=3` tests it.
- Nanite on M1/M2 (`D3D12MTL_ATOMIC64_EMU`, below Apple9): 64-bit `UMax` on `RWTexture2D<uint64>` visibility buffers uses compact cache-staggered linear buffers (`D3D12MTL_A64_COMPACT=1`), `D3D12MTL_A64_EARLYZ=1`, **`D3D12MTL_A64_HSR=1`** (broadened `analyze_hsr_safe()` for UE 5.0 `add i64`/`shl nuw nsw`/`fmin`/`fmax`), **`D3D12MTL_A64_FBF=1`** (SM 6.6 tile-local framebuffer fetch `colorAttachments[0]`, promoted default 2026-12-09, `=0` opt-out; `-30%` `HWRasterizePS` in Wukong), **`D3D12MTL_A64_V2=1`** (promoted default 2026-12-09, `=0` opt-out), and **`D3D12MTL_VSM_EARLYZ=1`** (32-bit texture UMax early-z guard, promoted default 2026-12-09, `=0` opt-out; `-18%` `VSMProjection` in Wukong; `m4_vsmraster`). `D3D12MTL_A64_ROV=0` stays opt-in. `resource_destroy()` buries `a64_buf` alongside destroyed `RG32Uint` `a64` textures (fixing 15–67 MB leaks) and erases `heap_pads` on `MTLHeap` destroy.
- Large fixed-base / USharp / Denuvo bring-up (2026-12-09, *Black Myth: Wukong* `2358720`): Wine patch `0024-ntdll-arm64-stack-guard-and-slide.patch` trims XNU's `56 MB` `PROT_NONE` Stack Guard to `64 KB` + retries 4K-page ASLR slide (`POSIX_SPAWN_SETEXEC`) for `>600 MB` fixed-base PEs (`0xc0000018` fix); `mods_hw.sh` runs a seek-only PE check keeping `mscoree.dll` enabled for USharp/.NET; `ue_config.sh` detects Denuvo-encrypted UE5 via Agility SDK / `GameUserSettings.ini` and sets `r.RDG.TransientAllocator=0`; `features.cpp` reports `D3D12_FEATURE_D3D12_OPTIONS3`; `metal4_safety.h` cleans `com.apple.gpuarchiver/gpuarchiver-*` >60 s under `LOCK_EX`.
- **Upscaling & Neural Super-Resolution (`backend.mm` + `metalfx_cnn.inc`):**
  - FFX upscale dispatch runs `MTL4FXTemporalScaler` into an intermediate texture (`cnn_sc->mfx_out`), followed by the **`DXM-CleanSR-v4`** landing: gated detail gain `CRISP × foliage_crisp × (y − tent(y))` on mid-contrast texture, VSM stipple denoise, hard clamp to the 3×3 range ± 0.5 × range. Offline (`tools/sr/cleansr_eval`, 41 point-sampled MetalFX frames vs native): **+2.94 dB** vs MetalFX alone, 0.84 ms. In E33 34.5 fps vs 34.9 (off).
  - **Since 2026-12-02 night: noise-trained v5 weights + CRISP 0.5 by default (FSR 4.1.2 as the yardstick).** The game's per-pixel render noise (dithered foliage/hair, stochastic shadows) at 50 % scale was amplified by v5 into grit (foliage grain 9–10 vs FSR 4.1.2 Lite 3.6, MetalFX alone 4.3). Retrained the same net on pairs with `NOISE=0.15–0.3` (`mfxpairs.mm`: luma × (1 + a·u) per pixel and frame, scales 0.5 and 0.588): noisy held-out +2.0 dB over v4. In game, still foliage grain 9.3 → 7.05 (CRISP 1) → 6.03 (CRISP 0.5); walking face 5.07 → 3.80 (FSR4 3.19).
  - **v5 (default)**: v4 + a learned luma residual. Net: 3x3 1→8, 2× [dw 3x3 + pw 8×8], 1×1 8→1, LeakyReLU 0.125, on the mu-law luma of the MetalFX output (22×22 tile, 16×16 out); `dv` is added to the v4 output's mu-law luma, RGB scaled by the luma ratio, `|dv| ≤ 0.25`. Trained with MLX (`tools/sr/train5.py`, MSE in sRGB vs native) on 121 native E33 frames (`tools/sr/capture.sh`) → MetalFX pairs at 58.8 % (32 and 8 accumulated frames). Held-out session (41 frames): MetalFX 31.73 dB, v4 +2.94, **v5 +6.06**; 4-frame (unconverged) pairs: v4 +0.65, v5 +0.99. Offline 1.78 vs 0.81 ms; in E33 ~2–3 % fps below v4, visibly crisper (`docs/img/cmp_sr_v5_*.jpg`). Retrain: capture → `mkpairs.sh` → dump v4 (`cleansr_eval` `DUMPDIR`) → `train5.py STEPS out.npz` → `export5.py` → `gen_v5_weights.py`.
- **`ANR FG-V.B20` Neural Multi-Frame Generation (`framegen.mm` + `anr_runtime.mm`):**
  - Loads packed V2 graphs (`program_{srgb8,pq10,scrgb16}.json` + `weights_*.bin`, `33` dispatches per frame) from `$FSR4_ANR_RUNTIME` (`~/projects/protium-release/anr_runtime_v20`), compiling either `.metallib` or JIT `.metal` sources (`MTLLanguageVersion3_1` fallback when `xcrun metal` is absent; weights are external and never committed to git).
  - **In-order GPU compute + Async Drawable Presenter:** ANR compute runs **in-order on `q->mtl`** (4-slot import/export ring, 2-set ping-pong output textures) to avoid dual-queue GPU contention on M1 Pro, while `d3d12mtl.anr_present` (`QOS_CLASS_USER_INTERACTIVE`) + `A->pq` handle `[CAMetalLayer nextDrawable]`, 1-triangle drawable blit + OSD (`present_osd_fs`), and `presentAfterMinimumDuration:` pacing off the game thread (`0.0 ms` game-thread stall, `0.0 ms` GPU idle waiting for CPU).
  - **Reversed-Z & UI safety:** Clamps/swaps UE5 Reversed-Z camera planes (`nearPlane = FLT_MAX`, `farPlane = 0.1..1.0`) so `near < far` before packing ANR's 204-byte constant buffer; `anr_export` adaptively composites `HUDLessColor` + `src` so UI stays crisp across `t = 0.5` (`2x`) and `t = 0.333, 0.667` (`3x`).
  - **Network scale (`D3D12MTL_ANR_SCALE`, live, default 0.8; `D3D12MTL_ANR_SHARP` default 2):** `anr_import` downsamples colour (bilinear) and maps depth/motion to the network grid, `anr_export` upsamples the generated frame with contrast-adaptive sharpening and composites the UI at full size; direct import/export are off while scaled. `tests/bench/anr_bench.mm` times the runtime alone (`ANR_REPEAT=10`, 1728x1117: 2x 4.0 ms, 3x 6.0 ms per real frame since the simdgroup conv `tools/anr/k0_conv.metal` + fsr4-native-macos v4.7 kernels, put in by `tools/anr/patch_runtime.py`).
  - **3-Drawable Hardware Cap & Teardown Safety:** `CAMetalLayer.maximumDrawableCount` is `3` on macOS. Modes are strictly **`ANR 2x`**, **`ANR 3x`**, and **`Off (1x)`** (`Option + G` or `F9` via Win32 `GetAsyncKeyState` in `swapchain.cpp` -> `D3DMTL_PRESENT_FG_CYCLE`). `layer.allowsNextDrawableTimeout = YES` plus atomic `fg_shutting_down` / `shutting_down` flags abort pending `nextDrawable` calls immediately on `fg_queue_idle` / `swapchain_destroy` / `swapchain_resize` (never test-kill fullscreen games abruptly with `CaptureDisplaysForFullscreen=y`; pass `-dxm-no-capture` in automated scripts).
- **Apple Silicon P-Core QoS Steering (`backend.mm`, `D3D12MTL_QOS=1`, `D3D12MTL_PCORE_QOS=1`):**
  - Wine sets `sched_param` on Windows threads (making `pthread_set_qos_class_self_np` fail with `EPERM`) and maps UE5 `BELOW_NORMAL`/`SLIGHTLY_BELOW_NORMAL` TaskGraph workers to `UTILITY`/`BACKGROUND` QoS, which XNU's AMP scheduler sends straight to M1 Pro's 2 slow `Icestorm` E-cores even while P-cores sit idle.
  - `backend.mm` sets `TASK_FOREGROUND_APPLICATION` + Tier-0 latency/throughput policy on `mach_task_self()`, promotes **Game/Present**, **Render/Fence**, **RHI Submit**, and **ANR Presenter** threads to **Tier-1 `QOS_CLASS_USER_INTERACTIVE` (`prio 47`)** via `pthread_override_qos_class_start_np` + clearing `THREAD_BACKGROUND_POLICY`, and sweeps `task_threads()` every 2 s to lift non-system Wine/FEX/UE5 worker threads to **Tier-2 `QOS_CLASS_USER_INITIATED` (`prio >= 37`)** on the 8 `Firestorm` P-cores.
- **Mouselook (from Recall, Apache-2.0):** `patches/wine-winemac-mouselook-protium-0.6.1.patch` on Protium's Wine (0.7.0 since 2026-12-05)
  (`refs/protium` → worktree `~/projects/wine-protium-061`, built with a copy of Protium's `macos/build-wine.sh`,
  `BUILD_ROOT=~/projects/proton-macos-build-061 MAKE_TARGETS=dlls/winemac.drv/winemac.so`, no Vulkan). The patched
  `winemac.so` is installed in `runtime-d3d12mtl/lib/wine/aarch64-unix/` (Protium's kept as `winemac.so.protium`). While a
  game hides and confines/re-centres the cursor, the Mac pointer is frozen and `GCMouse` deltas go to the game at the
  mouse's report rate; the tool sets `WINEMAC_MOUSELOOK=<game exe>`. `WINEMAC_INPUT_STATS=<prefix>` logs JSON lines.
  Mouselook moves carry `raw_x`/`raw_y`: this Wine sends raw input (WM_INPUT) only from them, and Elden Ring's camera
  reads raw input (tested with the trackpad, 2026-12-04). Raw-input timing uses a real clock, not the stats one (0 with stats off dropped all trackpad motion). May need Input Monitoring for GCMouse.
- **PlayStation pads (winebus fixes, `patches/wine-winebus-pad-relations-protium-0.6.1.patch`):** a DualSense reaches games as
  raw HID (its own prompts and rumble) instead of an SDL-mapped Xbox pad; two winebus bugs (racing bus relation rebuilds,
  a double `list_remove`) had dropped the raw device. Patched `winebus.sys` in `runtime-d3d12mtl/lib/wine/aarch64-windows/`
  (Protium's kept as `.protium`). Protium sends every pad through SDL (`PROTON_DISABLE_HIDRAW=1`); the tool exports 0,
  `-dxm-pad-xinput` = 1 (Xbox layout). The tool picks raw only for games whose executables contain "DualSense" (ASCII or UTF-16);
  Elden Ring reads XInput + DirectInput and saw no raw pad.
- **Rumble strength (`patches/wine-winebus-rumble-protium-0.6.1.patch`, patched `winebus.so` in `runtime-d3d12mtl/lib/wine/aarch64-unix/`,
  Protium's kept as `.protium`):** motor values go through `in^0.6` (`WINEBUS_RUMBLE_GAMMA`, `-dxm-rumble=N`) on the SDL path
  and in DualSense raw output reports (USB 0x02 / BT 0x31 with its CRC redone), which also get the firmware's improved
  rumble bit (`EnableBits3 |= 0x04`, as SDL sets).
- **Quiet raw DualSense input (`patches/wine-winebus-pad-quiet-protium-0.6.1.patch`, applied after the rumble patch, same
  `winebus.so`):** stick values within `WINEBUS_PAD_DEADZONE` (20 of 128) of the centre become the centre, and a report with
  no real change (buttons, touch, sticks/triggers beyond 3) is replaced by the last one passed on (motion sensors,
  counters frozen; BT CRC redone). The user's worn right stick rests at (136, 114): E33's menus stayed in pad mode and
  the mouse never took over (XInput's own dead zone hid it). `WINEBUS_PAD_QUIET=0` passes reports as they come.
- The Steam tool waits for the game and then runs `wineserver -k` on its prefix (no leftover Wine).
- Native 16-bit shader ops reported (OPTIONS4; `D3D12MTL_NATIVE16=0` off). Packed int8 dot products are 3.5x slower
  than fp32 on M1 (no hardware for them).
- Memory budget (QueryVideoMemoryInfo): Metal's recommended working set, no RAM cap (the user's choice;
  `D3D12MTL_RAM_PERCENT=n` brings one back). A budget below CurrentUsage makes Unreal's residency manager
  wait for the GPU at every submit (E33 25 → 36 fps).
- HDR: DXGI output reports HDR10 when the screen has EDR headroom; `SetColorSpace1` sets the
  CAMetalLayer colour space + EDR. Sound is already CoreAudio (`winecoreaudio.drv`).
- Our FFX DLL logs to `<game log>.ffx` (a game's stderr goes nowhere under Wine).
- Command allocators (`MTL4CommandAllocator`) keep every byte they ever encoded into (`reset` gives none back): per-allocator cap `D3D12MTL_ALLOC_CAP_MB` (live, default `96`) and total idle pool cap `D3D12MTL_ALLOC_POOL_MB` (live, default **`128 MB` on `<= 16 GB` UMA Macs**, `256 MB` on `> 16 GB`; `trim_chunks()` uses `2.0 s` stale threshold under macOS memory pressure). Submits above the running average stream size take the largest finished allocator, the others the smallest (`D3D12MTL_ALLOC_FIT`). Temporary async PSO jobs and in-flight `SharedShaderBlob` DXIL blobs live in dedicated malloc zone **`d3d12mtl.pso_jobs`** (`pso_job_zone()` + `PsoZoneAllocator`), deduplicated via FNV-1a + `memcmp` `weak_ptr` interning (`>51.5%` dupes cut on Wukong's `33,117`-PSO burst) and reclaimed off-thread via `reclaim_pso_memory()` on burst drain, every `4096` jobs, every `20 s`, and under memory pressure — never cap `PsoPool` queue or throttle compilation. The fps log has a `memory:` line (device, residency, graves, upload chunks, allocators and their MB).
- Back-end mutexes and shared containers are never destroyed (exit races crashed games).
- The in-memory shader library cache keeps at most `D3D12MTL_LIB_CACHE_MB` (live, default 32) of metallibs, oldest out
  (Elden Ring 77 → 32 MB, same cache hits).
- Pipelines compile on worker threads (`D3D12MTL_ASYNC_PSO`, default 1): Create*PipelineState waits up to
  8 ms, else returns a proxy that command lists wait for at SetPipelineState. `D3D12MTL_SYNC_PSO=1` turns it off.
- Fewer clear passes (`D3D12MTL_CLEAR_BATCH`, live, default 1): flushed colour clears of one size share a pass, whole-rect
  clears are deferred, a list starting with markers continues the previous render pass (Cyberpunk +4 %, test `m4_clears`).
  Rect clears are drawn at the start of the pass that binds their target (`D3D12MTL_RECT_CLEAR_DEFER`, Cyberpunk +6.7 % more).
- WriteBufferImmediate markers left at the end of a submit go with the next submit's first compute encoder (`D3D12MTL_MARKER_CARRY`, Cyberpunk +2.2 %).
- Render passes go on through a ResourceBarrier that names none of the bound RTs/DSV (frontend flag `D3DMTL_BARRIER_PASS`,
  no UAV draws in the pass; `D3D12MTL_PASS_BARRIER_KEEP=0` off, test `m4_passbarrier`): +0.7 % E33, +0.3 % Elden Ring.
- Late vertex stages (from Mullion, default on, `D3D12MTL_LATE_VERTEX=0` off): after a barrier that only orders pixel work, a render
  pass's vertex stage waits on a fence the pass before updates after its own vertex stage, not on all work (~6 passes a frame in E33,
  no measurable fps change, 0 GPU errors). Since 2026-12-06 also after barriers that order vertex work (`D3D12MTL_LATE_FORCE`): the first draw whose
  vertex stage reads an SRV/UAV waits mid-pass for all earlier work (Elden Ring +3.8 %, test `m4_latetex`); late passes
  chain (`D3D12MTL_LATE_CHAIN`, an owed mid-pass barrier carried to the next pass, +1.3 %).
- Vertex shader inputs missing from the input layout read a zero buffer (buffer index 6 + 16), as D3D12 reads 0.
- Dual-source blending (`shader.mm`): single-target pipelines whose RT0 blend uses D3D12 `SRC1_*` factors (`16..19`, even when `num_rts > 1` with trailing `DXGI_FORMAT_UNKNOWN` slots) compile with MSC `IRCompilerSetDualSourceBlendingConfiguration(..., ForceEnabled)` (`"dsb 1|"` cache key, falling back to `ForceDisabled` if MSC rejects a single-output shader; `b.enable` guarded by `a->rt_format[i] != 0`). This fixes Cyberpunk 2077 rain/concrete decals (dual-source warnings `124 -> 0`, E33 `4 -> 0`). For pipelines Metal still cannot honour (several live targets or no second PS output), source 1 reads as 1 (`Source1 -> One`, `OneMinusSource1 -> Zero`; Cyberpunk's mirror glass `src + dst * SRC1_COLOR` was black with the old Source0 twins). `D3D12MTL_DUAL_SRC1_MISSING=src0` = old behaviour. Test `m4_dualsrc`.
- D3D12 logic ops (integer targets): the PS's SV_Target stores are rewritten (DXC, `dxil_emulate_logic_ops`) to read
  the target via MSC framebuffer fetch (SRV in space `kLogicOpSpace`) and store `op(value, target)`. Test `m4_logicop`.
- `SV_CullDistance` (dropped by MSC) is rewritten to `SV_ClipDistance` in the DXIL (`dxil_patch.cpp`, `D3D12MTL_CULL_TO_CLIP=0` off;
  test `m4_culldist`): exact when all vertices of a primitive agree (Elden Ring's LOD masks).
- Occlusion queries are measured (2026-12-04): a query heap owns a buffer that render passes use as their Metal
  `visibilityResultBuffer` (Accumulate; a query begun in a pass without it splits the pass), ResolveQueryData runs the
  `resolve_queries` kernel (copy, binary 0/1, zero). `D3D12MTL_OCCLUSION_FAKE=1` = the old constant 2^24 (live: resolves
  write it). Elden Ring: ~28 queries a frame, small fps gain, no fading objects reported. Test `m4_queries`.
- Occlusion query resolves inside an open render pass wait for the pass's end (next compute encoder, buffer/global barrier `D3DMTL_BARRIER_BUFFER`, a query
  begun on their slot, list end) and flush as a single batched `resolve_queries_batch` dispatch with one post-batch barrier instead of splitting passes (`D3D12MTL_QUERY_DEFER`, live; Elden Ring +19.7 %, Wukong `-53.6%` CPU submits; test `m4_queries`).
- Graphics PSO names end in ` h:<FNV-1a of the PS>` (stable across runs): use it with `D3D12MTL_DUMP_MATCH`,
  `D3D12MTL_SKIP` / live `D3D12MTL_SKIP_FILE=<file>` (skip a shader to see what it draws) and peek filters.
- ResolveSubresource(Region): a render pass with MultisampleResolve (scratch texture + blit when the target is not a render target).
- The FFX FG swap chain also hands out a real interpolation texture (Lies of P copies into it; null crashed it).
- D3D12 mesh/amplification shaders (Tier 1) → Metal mesh pipelines (`DispatchMesh`, ExecuteIndirect `DISPATCH_MESH`; test `m4_meshshader`).
- Geometry shaders and tessellation (hull/domain) → MSC mesh emulation (`draw_mesh`; ExecuteIndirect too, through `ei_mesh`; not GS + tessellation). DXBC (SM5) → `dxilconv` (DXC, ported in `patches/`).
- **2026-11-30 perf pass (native + x64 Wine tests + E33 75 s smoke pass, 0 GPU errors):**
  - `shader.mm`: set `threadGroupSizeIsMultipleOfThreadExecutionWidth=YES` when TG size % 32 == 0; in-memory `MTLLibrary` cache (`mem_lib_cache`) in `convert()` avoids redundant disk reads/`newLibraryWithData:` across PSOs sharing shaders.
  - `backend.mm` (EI): `ei_stats` buffer/atomics gated behind `D3D12MTL_EI_STATS=1`; `ei_prepare` copies root args as 32-bit `uint` and skips `i >= n || bad`; unhoisted fallback now uses `fill_ei_params` (fixes OOB `Params` read); skips redundant leading in-encoder barrier on newly opened compute encoders.
  - `backend.mm` (draw/submit): `zero_vb` bound once in `queue_create()` and stores static draw uniforms (`0/1/2` at +16/+32/+48), removing per-draw/EI uniform uploads; `rt_size()` called only when viewport/scissor dirty; root-arg/`FILL_U64` zeroing only clears padding; `zero_new_textures()` uses GPU-side `waitForEvent:` on the submit queue instead of blocking CPU.
  - `cmdlist.cpp` / `frontend.hpp`: skip pure read-only→read-only `ResourceBarrier` transitions (excluding `COMMON`); keep `gfx_`/`cmp_` root-arg vector capacity across `Reset()`; drop duplicate `memset` in `emit<T>()`.
  - `dxgi.cpp`: `GetDisplayModeList1` filters out modes larger than the current desktop (`rcMonitor`), preventing games from picking unswitchable Retina modes (e.g. 3456×2234) when `WINE_MAC_RETINA=0`.
  - `present.mm`: `capture_guard()` snaps screen-sized borderless windows displaced below the menu bar back to the screen frame, refreshes Wine fullscreen levels, and enforces `layer.opaque=YES`, `contentsScale` matching `drawableSize/bounds`, `win.opaque=YES`, `win.hasShadow=NO` for Direct-to-Display.
  - `ffx_metalfx/upscaler.cpp` + `tools/steam-tool/run`: single-DLL SDK 1.1 games (e.g. Lies of P's `amd_fidelityfx_dx12.dll`) now keep MetalFX upscaling and forward FG + swap chain calls (`>= 0x20000`) to `<self>.orig` (AMD's own FSR FG) unless ANR runs (`D3D12METAL_METALFX_FG=1`).
  - `dxgi.cpp` / `dxgi_common.hpp` / `swapchain.cpp` / `present.mm`: **10-bit SDR vs HDR10 PQ → Extended Linear EDR (`2026-12-02`):**
    - `DXGI_FORMAT_R10G10B10A2_UNORM` defaults to integer `MTLPixelFormatBGR10A2Unorm` (94) + `kCGColorSpaceSRGB` in SDR (`G22_NONE_P709`, e.g. Expedition 33 & Lies of P `HDR: OFF`) so macOS never double-gammas SDR pixels.
    - `dxgi.cpp` reports true ITU-R BT.2020 primaries alongside `G2084_NONE_P2020` plus `DXGI_HARDWARE_COMPOSITION_SUPPORT_FLAG_FULLSCREEN | WINDOWED` so Unreal `HDRGetMetaData` / `EnsureColorSpace` recognizes Rec.2020 HDR10.
    - When the game sets HDR10 PQ (`SetColorSpace1(12)` only; the old guess from an `RGBA16Float` SceneColor was removed on 2026-12-05: E33 at native AA renders one in SDR and came out burnt), `present.mm` switches `CAMetalLayer` to `MTLPixelFormatRGBA16Float` + `kCGColorSpaceExtendedLinearSRGB` + `wantsExtendedDynamicRangeContent = YES` and runs `present_pq_edr_fs`, decoding ST.2084 PQ (`nits / 203.0`) + BT.2020 → Extended Linear sRGB. This guarantees `0.0` = pure 0-nit mini-LED black and `> 1.0` = 1000-nit XDR highlights in **both Composited and Direct-to-Display** modes.
  - **2026-12-02 visual, stability & HUD fixes:**
    - **Lies of P black character skin on Medium/High fixed (`backend.mm` + `tools/steam-tool/run`):** `Queue::zero_waited` ensures *every* D3D12 queue waits for `d->zero_event` (`d->zero_serial`) even when another queue drained `d->zero_pending`, preventing `zero_queue` clears from racing and wiping once-initialized textures like UE4's `SubsurfaceProfile` skin LUT to `(0,0,0,0)`; `r.PostProcessing.PreferCompute=1` is now restricted to UE5 (`ue5=1`) and automatically removed from UE4 `Engine.ini` files.
    - **Cmd+Tab freeze fixed (`present.mm` + `framegen.mm`):** `NSNotificationCenter` app/window observers (`present_app_active()` / `present_fg_allowed()`) bypass `CAMetalLayer` drawable waits and ANR multi-drawable `presentAfterMinimumDuration:` while backgrounded or within `0.65 s` of reactivation, and bound `A->sem` waits so Win32 threads never deadlock against Wine's synchronous main-thread activation messages.
    - **Expedition 33 shadow stipple & grass clarity (`metalfx_cnn.inc` + `tools/steam-tool/run`):** `DXM-SR` (`apply_clean_landing`) removes the unconditional 35% 3×3 tent blur on textured pixels so grass/foliage stay crisp, while selectively denoising incoherent low-luma VSM shadow stipple + 1-px salt-and-pepper outliers; UE5 also gets 2-ray×4-sample VSM SMRT + `r.MipMapLODBias=-0.5`.
    - **Metal HUD telemetry (`hud.mm`):** unprivileged live CPU/GPU `MHz` + `W` via `IOKit` `pmgr` DVFS tables, `libIOReport.dylib` (`PCPU`/`ECPU`/`GPUPH` residency + `GPU Energy`), and `AppleSMC` (`PCPC`/`PHPC` CPU package Watts).

## Measured status (Expedition 33, M1 Pro, Low, 1728×1117, MetalFX)
- **2026-11-30, the user's settings (DLSS Performance, 864×559 → 1728×1117), greenhouse save, standing:**
  19.3 → 25.2 fps after batching indirect dispatch pre-passes → **36.1 fps** after the memory budget fix →
  **36.5** with CPU-written query results; with DLSS-G 17.9 → 22.0 → **30.5 real (~61 shown)**. GPU busy ~96 %.
  Lies of P unchanged (25.6–25.7).
  GPU ~25.5 ms of encoders a frame, flat (pass profile); idle ~20 %, mostly the game's CPU work.
- **Light views:** 35–40 fps. **Busy greenhouse view:** ~13 fps, GPU-bound on geometry (Nanite
  fallback meshes).
- **Load:** GPU 100 %, CPU ~3.4 of 10 cores. Clocks are not lowered by the translation layers.
- **Per-frame costs (light view):** base pass ~11.5 ms, translucency/copies ~3.8, depth pre-pass
  3.5, translucency lighting volume 3, SSGI 2.5.
- **Nanite emulated:** busy view 17.5 fps with the right picture. The Expedition 33 crash
  (out-of-range page requests for new meshes, unchecked in the shipping build) is filtered in
  d3d12.so (`D3D12MTL_NANITE_FIX`, known build only). Measured: 7 of 9 sessions crashed before;
  with the filter, 8 requests dropped and 0 crashes, including 15 min of continuous camera turns.
- **Lumen light:** −10 %. **Lumen full:** −25 %, and 8 fps in the busy view.
- **Lies of P:** ~27–31 fps on a cool Mac, ~22 after hours of tests; MetalFX upscaling +8 % over its FSR 3 (22.6/22.9 vs 21.1/21.0, alternating runs); MetalFX frame generation 45–49 shown, 23–25 rendered.
- **MetalFX is the default for every game** (the user's decision); do not switch games back to FSR.
- **Upscalers compared, 2026-11-30 (E33 greenhouse, mode 6 = 576×373 for FSR):** MetalFX via FSR 38.3, FSR 3.1 37.5,
  MetalFX + AMD FSR FG 64.1 shown, FSR 3.1 + AMD FG 62.3, (old) MetalFX via DLSS 864×559 31.5, TSR 23.5.
- **2026-12-01, `DXM-SR` + `ANR FG-V.B20` (`2x`/`3x`, async presenter), E33 greenhouse (1728×1117):**
  - Base (no FG): **`34.6–35.0 fps`**, 0 GPU errors.
  - **`ANR 2x`:** **`56.8–57.1 fps`** displayed (`28.4–28.6` rendered, `0.0 ms` game-thread wait).
  - **`ANR 3x`:** **`77.0–77.9 fps`** displayed (`25.7–26.0` rendered; **`99.0 fps`** peak at `33.0` rendered, `0.0 ms` GPU idle waiting for CPU). (`ANR 4x` rejected: exceeds 3-drawable `CAMetalLayer` pool, `54.4 ms` drawable wait, `72.6 fps`.)

## DLSS frame generation in Cyberpunk (state 2026-12-07, hand-over)
- Default (for every game with `nvngx_dlss.dll`), no launch option: the tool puts our `nvngx.dll` (+ `nvapi64.dll`) in, reports NVIDIA; the game's Streamline `sl.dlss_g` calls our NGX feature 11 once per generated frame; `src/ngx_metalfx/nvngx.cpp` `evaluate_fg` turns that into one FG prepare (`SetPrivateData(D3DMTL_METALFX_FG_GUID)`, flags `SKIP_ONE`/`SKIP_TWO`/`WANT_3X`), the swap chain drops Streamline's own extra presents, ANR (`framegen.mm`) generates the frames. The game's x2/x3 setting (`DLSSG.MultiFrameCount`) sets ANR's mode (`fg_game_mode`); Option+G / F9 override it until the game changes it.
- Fixed 2026-12-07 (found by dumping consecutive real frames + generated frames, `tools/fgcheck/gen_position.py`): generated frames were COPIES of the real frame (52 dB vs real; FSR FG puts them at t = 0.5). Causes: (1) Cyberpunk's HUD-less colour (RG11B10 float) already holds PQ codes like the back buffer, our "linear -> PQ" conversion made the whole picture look like UI (`D3D12MTL_ANR_CLEAN_LIN=1` brings it back); (2) the motion scale was negative, FFX's is positive for the same motion. Now the generated frame is 37-38 dB from both neighbours (neighbours 34 dB). Not yet confirmed by the user in play (they reported DLSS FG "high fps but not smooth" before this fix).
- Open: (a) the game's menu shows "DLSS Multi Frame Generation 3X" at every start although the saved value is x2 (UserSettings.json `DLSS_MultiFrameGeneration` = x2, the game and ANR really run x2): the menu starts on list index 1 whatever the list length (list = x2..x(MultiFrameCountMax+1); `D3D12MTL_DLSSG_MAXFRAMES` tests other lengths). Probably the saved value is read before Streamline reports its options. Pressing Apply with 3X shown saves x3. Not investigated further. (b) x3 was not re-checked after the fixes. (c) Reflex is greyed out in the menu while DLSS FG is on; our NVAPI `Sleep` is a no-op. (d) `D3D12MTL_PACE_LOG=1` logs real/shown frame cadence; on the 120 Hz screen 72 fps shown is displayed unevenly (1.67 refreshes per frame), a possible remaining smoothness limit.
- Expedition 33 on the DLSS path (fixed & verified 2026-12-07): settings are remembered; initial frame-generation artefacts and menu/gameplay FPS lock were caused by (1) `nvngx.cpp` `evaluate_fg` multiplying pixel-space `DLSSG.MvecScaleX/Y = (1.0, 1.0)` by `(-0.5 * mw, +0.5 * mh)` -> `(-501.5, +324.0)`, (2) `evaluate_fg` rejecting `MultiFrameIndex = 2` when Streamline passes `DLSSG.OutputReal = nullptr` in 3x MFG (desyncing `SKIP_TWO` present drops) plus `n & 1` not ping-ponging `g_fg_copies` in 3x, and (3) `framegen.mm` feeding `fg_wait_backlog` back into `fg_period` (`presentAfterMinimumDuration` self-lock at 51.4 fps in 3x / 80.0 fps in 2x on 120 Hz). Verified in-game (`864x559 -> 1728x1117`, 0 GPU errors): consecutive frames show symmetric interpolation (`PSNR(prev, real) = 23.5-27.2 dB` vs `PSNR(prev, gen) = 25.2-27.9 dB` and `PSNR(gen, real) = 25.5-27.7 dB`, crisp artefact-free output). `-dxm-no-dlss` remains available as FSR + ANR fallback.
- Debug aids: `D3D12MTL_SCREENSHOT_DIR` (+ `shot` file) dumps real + generated frames; `D3D12MTL_ANR_DEBUG=1` tints doubtful motion; `D3D12MTL_DLSSG_HUDLESS=0` leaves the HUD-less colour out; `NGX_METALFX_TRACE=1` logs the NGX parameters the game reads/writes; `<game log>.ngx` has the DLSS-G parameter dumps. Streamline's own DLLs are real (`sl.*.dll` in `bin/x64`), only NGX/NVAPI are ours.

## Open work, roughly by value
1. ANR FG: the four image kernels left (NOTES, "ANR optimisation: summary"), ~1.7 of 2.78 ms at scale 0.8.
1b. Use the pass profile (`D3D12MTL_PASS_PROFILE=1`) to pick GPU targets: HWRasterize (Nanite HW raster,
   ~2.8–18 ms before 2026-12-07 ROV+HSR+compact integration — live E33 A/B pending; next ceiling is linear `RG32Uint` framebuffer fetch `[[color(0)]]` and VSM 32-bit early-z/ROV, prototyped in `experiment/nanite/`), base pass 2.7, ReflectionTemporalReprojection 2.3, the batched indirect run 1.7, MetalFX 1.7,
   FILL_U64 (atomic64 emulation clears) 0.6 ms in 12.
   (Now GPU-bound at ~96 %.) History: GPU idle ~13 ms/frame in E33 (before the +29 %): the game's CPU work between its ~18 fence waits a frame, plus our encoding at
   ExecuteCommandLists (6.9 ms/frame on its submit thread). Fence wake-ups are fast (~0.1 ms, measured, not worth
   more). Chunked commits at encoder boundaries (once +2.3 %) are off since 2026-12-03 (cost Cyberpunk 20 %). Next: encode at Close() on the game's recording
   threads (item 5). Fewer encoders (~20-25 us of GPU each on M1, `tests/bench/encoder_bench.mm`; ~200 a frame):
   compute encoders continue across lists of one submit (2-6 %). Narrow barriers alone: at most ~0.7 ms a frame.
2. Cyberpunk: was CPU-bound on our replay (33 ms a frame); most of it was chunked commits at every encoder boundary,
   now off by default (`D3D12MTL_CHUNK_US`, 24 → 30.7 fps); then fewer passes/clears/marker encoders → **33.2 fps rendered**
   (2026-12-06, GPU 100 %). Left (per frame): ~18 passes end at submit ends (~16 submits; merging submits: +3-5 %?, risky
   sync), ~42 passes end at a ClearRTV of a bound target (drawing it in the open pass was tried: no gain), ~49 at barriers
   (narrowing: ≤0.7 ms, GPU-hang risk), MetalFX 1.2 ms + DXM-SR 0.75 ms. (The bathroom mirror was fixed on 2026-12-03:
   dual-source blending with no second output, see Key mechanisms.)
   It has no FSR 3.1 upscaling (FSR 2.1 is compiled in; FSR 4 is RX 9000 only); MetalFX + DXM-SR + ANR FG run behind its **DLSS** settings (`nvngx.dll` + `nvapi64.dll`), while native FSR and XeSS DLLs run untouched.
3. Nanite: Lumen's indirect light in shadowed areas comes out dark with emulated Nanite at `<100%` render scale (E33 greenhouse/canyon; NOTES 2026-12-04/05/07 — all backend opts/rewrites ruled out; `100%` render scale `1728x1117` DLAA is fully lit with `84.1%` lit world radiance probes, while `864x559`/`1017x658` drop to `30.8%` lit probes and surface-cache cvars did not recover it); the root cause of the bad page requests (hierarchy data of new meshes); freezes on load.
4. Transient allocator with MTLHeap aliasing (`-dxm-transient`): works since heaps are padded to a
   64 KB-aligned start; same fps, more memory. Worth more only with memoryless/DontCare use of discards.
5. Encode Metal in parallel at `Close()` (CPU-bound scenes, FG headroom; E33 is GPU-bound on M1).
6. Store DontCare: no safe case without discard hints; with the transient allocator Unreal sends
   DiscardResource, which could become DontCare.
7. The root cause of the skin-cache garbage weights (buffer copies are proven fine).
8. Linux engine: ELDEN RING past the menus into the game (fps, online check), HDR, the first-start shader compile.

## Testing in games (how it was done)
- **Never run E33 as another GPU vendor without backing up `SaveGames/<id>/SharedGameUserSettings.sav`:** it reruns
  its benchmark and saves Epic there (the user's levels are 0).
- **Fast A/B in one session:** `D3D12MTL_LIVE_FILE=<file>` re-reads NAME=value lines while the game runs
  (`live_value()` in the back end; `tag=x` labels the fps log). Load once, alternate variants every 25 s
  standing still: ±0.1 fps, ~6.5 min. Make new switches live where possible.
- Scripts lived in the session scratchpad. Rebuild them when needed.
- **Expedition 33:** `tools/run_game.sh 1903340`; load the save with `keysend` (`tools/keysend`);
  turn the camera through 4 views; then read the `fps:` and `profile` lines in
  `~/projects/protium-release/logs/1903340.log`.
  - Screenshots: `D3D12MTL_SCREENSHOT_DIR=<dir>`, then touch `<dir>/shot`.
  - Settings: `GameUserSettings.ini` in the prefix (`AppData/Local/Sandfall/...`). The game ignores
    `sg.*`; `CurrentSelectedUpscalerQualityMode` sets the render scale.
- **Lies of P:** run it with `-dx12`. Settings are in the install folder
  (`LiesofP/Saved/Config/WindowsNoEditor`).
- `tools/run_game.sh` for UE5 needs `D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1` (the Steam tool
  sets them); without them Expedition 33 falls back to D3D11 and stops at a dialog.
- **Cyberpunk:** launch `bin/x64/Cyberpunk2077.exe --launcher-skip` with the Steam prefix (testkit `cpshot.sh <tag>`,
  `cpks.sh` keys/`click:X:Y`, `cpnew.sh` = New Game flow; with a save the first menu item is Continue; the first click
  after the title screen is often ignored)
  (`steamapps/compatdata/1091500`).
- Results vary about 10 % from run to run. Repeat A/B runs before believing a small difference.
- Discard any run in the 3.5 fps slow mode or one that never reached gameplay.
