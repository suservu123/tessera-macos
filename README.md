<div align="center">

# Tessera-macos

**Native DirectX / Vulkan → Metal 4 translation stack (Direct3D 12, 11/10, 9/8 & Vulkan) for Windows games on Apple Silicon.**

<p align="center">
  <a href="#2-core-subsystems"><img src="docs/img/badges/d3d12.svg" alt="Direct3D 12: Metal 4" height="22"></a>
  <a href="#2-core-subsystems"><img src="docs/img/badges/d3d11.svg" alt="Direct3D 11/10: Metal 4" height="22"></a>
  <a href="#1-system-architecture"><img src="docs/img/badges/abi.svg" alt="ABI: ARM64X + FEX" height="22"></a>
  <a href="#2-core-subsystems"><img src="docs/img/badges/upscaler.svg" alt="Upscaler: DXM-SR Next" height="22"></a>
  <a href="#2-core-subsystems"><img src="docs/img/badges/framegen.svg" alt="Frame Gen: ANR 2x / 3x" height="22"></a>
  <a href="LICENSE"><img src="docs/img/badges/license.svg" alt="License: LGPL-2.1+" height="22"></a>
</p>

[Architecture](#1-system-architecture) · [Core Subsystems](#2-core-subsystems) · [Benchmarks](#4-compatibility-and-benchmarks) · [Quick Start](#5-quick-start-and-build) · [Launch Flags](#6-controls-and-launch-flags) · [Layout & Tests](#7-repository-layout-and-tests)

🇻🇳 [Hướng dẫn tiếng Việt](docs/HUONG-DAN.md) · 📓 [Lab Notebook](docs/NOTES.md) · 🏛️ [Initial Architecture](ARCHITECTURE.md) · 🔌 [D3D11/D3D10 Layer](src/d3d11-d3d10/README.md) · 🩹 [Wine Patches](patches/README.md)

</div>

---

> [!IMPORTANT]
> **One standalone Steam Play tool — zero extra apps needed at play time.**
> `Install Tessera.command` installs Wine 11 (`ARM64EC + FEX` with hardware TSO & macOS `fsync`), the bundled Steam Play launcher, and our two native **Metal 4** backends (**`d3d12mtl`** for Direct3D 12 and **`d3d11-d3d10`** for Direct3D 11/10) — replacing `vkd3d-proton → Vulkan → MoltenVK` and legacy Metal 3 translation layers. `Uninstall Tessera.command` cleanly removes it while keeping your saves. Built on [Protium](https://github.com/0xLeathery/protium). Experimental research project; not affiliated with Apple, Microsoft, AMD, NVIDIA, Valve, or Epic Games.

## At a Glance: Unified API Auto-Routing

Select **`Tessera-macos (D3D12 / D3D11 / Vulkan -> Metal)`** once in Steam. At launch, [`detect_api.py`](tools/steam-tool/detect_api.py) inspects the game's PE imports and dynamically loaded DLLs and picks the optimal path automatically:

| Game Graphics API | Runtime Path in Tessera-macos | Key Capabilities |
|---|---|---|
| **Direct3D 12** | Native **`d3d12mtl`** → **Metal 4** (`d3d12.dll` + `d3d12core.dll` 619 + `dxgi.dll` + `d3d12.so`) | Agility SDK 619, persistent `.mtlar` `MTL4Archive`, Enhanced Barriers, Tiled Tier 4, real `MTL4CounterHeap` GPU timestamps, opt-in DXR 1.1 Inline RayQuery, Apple7 64-bit atomic emulation, BT.2390 Display P3 HDR10, `DXM-SR Next`, `MTL4FX` RR, `DXM-FG Next v3.2` `2x/3x` |
| **Direct3D 10 / 11** | Native **`d3d11-d3d10`** → **Metal 4** (`winemetal.so`) | `MTL4CommandQueue`, device-level global `MTLResidencySet` + GPU-timeline deferred eviction, MRU pooled `MTL4CommandAllocator`s, shared `MTL4Compiler`, zero-stall 3-slot snap ring + GPU `waitForEvent` post-chain, stage-scoped hazard barriers (`~4.2×` faster CPU draw encode vs Metal 3); instant Metal 3 fallback (`-dxm-d3d11-metal3`) |
| **Vulkan** | **KosmicKrisp** + **`VK_LAYER_TESSERA_metal4`** | Metal 4 post-chain (`DXM-SR`, `DXM-FG Next`, BT.2390 P3 HDR10), async pipeline cache flush, P-core QoS |
| **Direct3D 8 / 9** | Native **`mtld3d`** → **Metal 4** (`mtld3d.so`, default on) / WineD3D-Vulkan fallback | Direct 64/32-bit D3D9 & 32-bit D3D8 → Metal 4 (`MTL4CommandQueue`, per-CB metadata/state caches, `MTL4Compiler`, `MTL4FX`); `-dxm-mtld3d-metal3` for Metal 3, `-dxm-no-mtld3d` for WineD3D-Vulkan / OpenGL |

- **Override or auto-recover:** pass `-dxm-api=dx12|dx11|vulkan|dx9|dx8|auto` (or `-dxm-dx11`) to force a path. If a D3D12 launch crashes within `30 s`, the next launch automatically falls back to D3D11 (`<prefix>/tessera-api`).
- **Apple Silicon scaling:** detects GPU families from **Apple7 (M1)** through **Apple12**; 64-bit texture atomics are automatically emulated below Apple9 (`M1`/`M2`) and native from `M3+`. Developed and measured on **MacBook Pro 16" M1 Pro (16-core GPU, 16 GB RAM, macOS 26/27+)**.

---

## 1. System Architecture

Tessera-macos splits work cleanly across Wine's PE/Unix boundary: `x86-64` Windows games run under Apple's **`CrossArchitecture` (`rosetta_xtajit`)** ARM64EC translator by default on macOS 26/27+ (with one-flag `-dxm-fex` toggle/fallback to **FEX**, while 32-bit WoW64 stays on `libwow64fex.dll`). High-frequency Direct3D 12 & SwapChain COM calls execute directly inside our **in-JIT `x86-64` recording frontend (`d3d12x64.dll`)** at `~1.9–2.6 ns/call` (`0` `x86-64 ↔ ARM64EC` boundary crossings while recording), crossing through the `ARM64X` `d3d12.dll` bridge into macOS `arm64` Metal 4 unix libraries (`d3d12.so` and `winemetal.so`) only at submission boundaries (`~10` calls/frame).

<p align="center">
  <img src="docs/img/architecture.svg" alt="Tessera-macos System Architecture" width="780">
</p>

---

## 2. Core Subsystems

### Native Metal 4 Graphics Backends

| Subsystem | Technical Design | Measured Impact / Status |
|---|---|---|
| **Direct3D 12 → Metal 4 Core** (`src/frontend/`, `src/wine/`, `src/backend/`) | Hybrid **in-JIT `x86-64` frontend (`d3d12x64.dll`) + `ARM64X` Unix bridge (`d3d12.dll`)** records `ID3D12GraphicsCommandList` calls into a `64 KB` pre-reserved bump-pointer binary stream (`0` `x86-64 ↔ ARM64EC` crossings per draw/state call, compact `32 B` `IASetVertexBuffers` records, per-list viewport/scissor deduplication, `O(1)` splitmix64 `Resource::views_` lookup) and replays into `MTL4CommandBuffer`s (`OpenBatch` cross-submit merging with `4 ms` flush cap, `setColorAttachmentMap:` pass merging, `D3D12_FEATURE_D3D12_OPTIONS3`). Bindless descriptor heaps map 1:1 to MSC `IRDescriptorTableEntry` buffers. Supports **Enhanced Barriers (`Barrier()`)**, **Tiled Resources Tier 4** (`MTLHeap` sparse mapping + `UpdateTileMappings`), **opt-in DXR 1.1 Inline RayQuery** (BLAS/TLAS + `-dxm-rt`), bindless-safe cross-list **TBDR `LoadActionDontCare`/`StoreActionDontCare`** + `BeginRenderPass`/`EndRenderPass` `DISCARD` (`D3D12MTL_TBDR_DONTCARE=1`), **fine-grained stage-scoped queue barriers** (`D3D12MTL_FINE_BARRIERS=1`), multi-dispatch direct `ExecuteIndirect` (`max_count >= 1`) + ObjC IMP-hoisted indirect draw loops, batched `resolve_queries_batch` + `D3DMTL_BARRIER_BUFFER` deferred occlusion resolves, zero-read compute UAV clears (`D3D12MTL_CLEAR_UAV_CS=2`), deferred TBDR clears, and cross-queue `zero_event` synchronization. | **`1.9–2.6 ns`** COM/state dispatch (`10.5–14.5×` faster than ARM64EC thunking); `0.47 µs` CPU per `ExecuteIndirect` draw (batched GPU pre-pass); `+44%` FPS after aligning `QueryVideoMemoryInfo`; `+29%` FPS from batched indirect compute runs; **`-53.6%`** CPU submit time in *Black Myth: Wukong*; **`-8.0%`** GPU time (`-17%` `qbar_all`) in *Red Dead Redemption 2* (`m4_phase2_core`). |
| **Shader Pipeline & Apple7 Emulation** (`shader.mm`, `dxil_patch.cpp`) | Converts legacy `SM5` (`DXBC`) via macOS-ported `dxilconv`. Before Apple's **Metal Shader Converter (MSC)** runs, `dxil_patch.cpp` rewrites DXIL via per-thread DXC instances to: **(1)** emulate missing M1/M2 64-bit `InterlockedMax` using compact cache-staggered linear buffers (`D3D12MTL_A64_COMPACT`, `EarlyZ`, `A64_HSR`, `A64_FBF`, `A64_SW_XCHG`, `A64_V2`, `VSM_EARLYZ` default on; `=0` opt-out, saving `343–391 MB` VRAM) and `3 × 32-bit` atomics; **(2)** encode sub-16B `Buffer<T>` offsets and emulated `DXGI_FORMAT_R32G32B32_{FLOAT,UINT,SINT}` (`3× R32`) views into width (`32k + (rgb32 ? 16 : 0) + off`) with hoisted `getDimensions`, branchless 1-component loads/stores, and coalesced multi-loads; **(3)** collapse SM 5 & SM 6.x pass-through Geometry Shaders (`SV_RenderTargetArrayIndex`) and 6-face cubemap projection Geometry Shaders (`OnePassPointShadowProjection`, `6×` instanced) directly into native Metal 4 Vertex Shaders; **(4)** emulate **Stream Output** (`VS-only` & `VS + GS` with 64-bit `BufferFilledSizeLocation` writeback); and **(5)** run a **single-pass DXIL IR optimizer** (`D3D12MTL_DXIL_OPT=1`, combined with MUL-03 const-div guard: bit-exact pow2 `fdiv` → `fmul`, `fast`/`arcp` const `fdiv` → `fmul`, pow2 `udiv`/`urem` → `lshr`/`and`) with **stage-exact MSC compatibility flags** (stripping vertex-only flags on fragment/compute). Promoted fragment-only read-only bounds-check elision (`D3D12MTL_RO_NOBOUNDS=1`, `=2` all read-only stages, `=0` off) and `D3D12MTL_NO_SAMPLE_NAN0=1` (`=0` off). Real geometry-amplifying GS, tessellation, combined **`VS + HS + DS + GS + PS`** pipelines (with Metal 4 mesh/object threadgroup size hints), and D3D12 Mesh/Amplification Shaders (Tier 1) run on Metal 4 **Mesh Pipelines**. Async `PsoPool` (`8 ms` grace, `8 MB` demand-paged worker stack) + LMDB-safe `PsoArchiveState` plain-compiler split + disk cache. | Enables **UE5 Nanite** on M1 GPUs (`13 → 17.5 fps` in heavy geometry with full foliage) and full **NVIDIA HairWorks** in *The Witcher 3*, delivers **`+22.8%`** on *Expedition 33* Native AA (`-13.57 ms/f`), **`+69–73%`** on *Stellar Blade*, **`+85.8%`** on *Lies of P* Native (`17.92 → 33.3 fps` uncapped / locked `30.0 fps` paced at `sd 0.00 ms`), **`-34.8%`** mean frame time (`HWRasterizePS -30%`, `VSMProjection -18%`) on *Black Myth: Wukong* Native Low, and **`+90%`** on *Red Dead Redemption 2* DX12 (`17.2–23.2 → 37.6–39.3 fps`). |
| **Direct3D 11 / 10 → Metal 4** (`src/d3d11-d3d10/`, `d3d11.mk`) | Drop-in `winemetal.so` (146 `__wine_unix_call` thunks, LGPL-2.1+). Implements `MTL4CommandQueue`, device-level global `MTLResidencySet` with GPU-timeline deferred eviction (cutting per-CB residency commits `-97%` to drawable-only), pooled `MTL4CommandAllocator`s + reusable `slot->cb`, lazy `256 KB` bump buffer + `8` warm slots (`28 MB → 768 KB` startup), `MTL4Compiler`, `MTL4ArgumentTable` (`slot->bump_gpu` cache), cached resource `gpuAddress`/`gpuResourceID` + `512`-entry seen table, per-encoder state shadow caches, **stage-scoped hazard barriers** with lockless `hz_active` fast path (`0` `MTLStageAll` barriers) and `MTLStageFragment`-scoped `visibility_buffer` (TBDR vertex/tiling overlap), inline wait/signal/present arrays, triple-buffered `maximumDrawableCount = 3`, `MTL4CounterHeap`, `MTL4PipelineDataSetSerializer`, and `MTL4FX`. [`airconv_dlopen.c`](src/d3d11-d3d10/airconv_dlopen.c) forwards all 12 `SM50*` shader-conversion calls to `winemetal.so.protium`. Installed into both `runtime-d3d12mtl` and `runtime-stock`. | **`~4.2×` faster CPU draw encoding** at 2000 draws/frame (`1.08 ms` vs `4.58 ms` CPU encode+commit); **`50.7 fps`** (`+12.9%`, `19.48 ms/f` GPU, `99%` busy) in *Control Ultimate Edition*; **`88.8–103.1 fps`** (`99%` GPU, `0` stutters >50 ms) in *Devil May Cry 5* 3D gameplay; **`118.3 fps`** (`0` stutters) in *Grim Dawn*. Instant Metal 3 fallback via `-dxm-d3d11-metal3` (`TESSERA_D3D11_METAL4=0`). |
| **Direct3D 9 / 8 → Metal 4** (`patches/mtld3d-v0.18.0-metal4.patch`, `mtld3d.so`) | Upgrades `athei/mtld3d` `v0.18.0` for 64/32-bit D3D9 & 32-bit D3D8 directly to **Metal 4**: `MTL4CommandQueue`, pooled `MTL4CommandAllocator`s, per-CB lockless `512`-entry `MtlD3DM4ResEntry` metadata table, full render/compute state shadow caches + 16-entry sampler ID cache, batched `local_draws`, `bump_gpu` cache, inline `presents`, `hz_active` hazard fast path, `commitPending:` pruning, `MTL4Compiler`, and `MTL4FXSpatialScaler`. Installed into both `runtime-d3d12mtl` and `runtime-stock`. | Locked **`120.0 fps`** at **`173k draws/s`** (`1,443 draws/f`) with **`-11.6%` CPU** (`118.1% → 104.4%`, saving `1.0 ms` CPU/frame) in *Grim Dawn* `/d3d9`. Instant Metal 3 fallback via `-dxm-mtld3d-metal3` (`TESSERA_MTLD3D_METAL4=0`). |

### Upscaling, Ray Reconstruction & Neural Frame Generation

| Subsystem | Technical Design | Measured Impact / Status |
|---|---|---|
| **`DXM-SR V4.2 TNR`** (`nvngx.cpp`, `metalfx.mm`, `metalfx_cnn.inc`) | Drop-in `nvngx.dll` hooks game **DLSS Super Resolution** (`Color`, `Depth`, `MotionVectors`, `Jitter`, `PreExposure`, and reactive mask). Defaults to **`DXM-SR V4.2 TNR` (`D3D12MTL_MFX_NEXT=3`)**: render-res strict **`2×2` Auto Bayer De-Dither** pre-pass (`D3D12MTL_SR_DEDITH=1`, clears hair/beard dither polka dots even when `reactive == 0`) → Apple **`MTL4FXTemporalScaler`** → every-frame 16-ch context (`~0.072 ms`) + all-preset camera-pan anti-shimmer + dynamic `hist_exp_ratio` compensation + **Decoupled YCoCg Chroma Lock** + zero-bandwidth 5-tap **Bounded RCAS** from SRAM. Native AMD FSR / Intel XeSS DLLs remain untouched. | Zero falling-leaf ghosting, clean camera pans across Quality–Ultra Perf, Bayer `2×2` beard/hair dither eliminated; **`30.23–47.47 dB`** across all 6 presets in `m4_sr_tier`; zero `RG11B10Float +Inf` black-core artifacts in `m4_ngx`. |
| **DLSS Ray Reconstruction** (`nvngx.cpp`, `metalfx.mm`) | Routes NGX `SuperSamplingDenoising` calls through Apple's **`MTL4FXTemporalDenoisedScaler`** (albedo, normals, roughness, specular/diffuse inputs). | Validated end-to-end in `m4_denoiser` with `MTL_DEBUG_LAYER=1`. |
| **`ANR FG-V.B20` `2x / 3x` Frame Gen** (`framegen.mm`, `anr_runtime.mm`, `nvapi.cpp`) | 33-dispatch packed FP16 optical-flow + frame-synthesis network running in-order on `q->mtl` (zero dual-queue contention on M1), paired with an async `USER_INTERACTIVE` presenter (`CAMetalLayer` 3-drawable cap). Driven natively by the game's **DLSS Frame Generation** (`sl.dlss_g`, `2x` & `3x` MFG via `nvngx.dll` + `nvapi64.dll`), or via `-dxm-fg` (block-matched optical flow + static-HUD preservation) for games without FG. Reversed-Z camera guard, HUD-less compositing, and live **`Option + G` / `F9`** `2x ↔ 3x` toggle with top-left Metal OSD badge. | *Expedition 33*: `~35 fps` base → **`~57 fps` (`2x`)** → **`77–99 fps` (`3x`)**; *ELDEN RING* (`-dxm-fg`): `32 fps` → **`56.8` (`2x`)** / **`79.6 fps` (`3x`)**; `0.0 ms` game-thread stall. |

### Display, Scheduling & Telemetry

| Subsystem | Technical Design | Measured Impact / Status |
|---|---|---|
| **Apple Low Latency (`DXM-LL`)** (`nvapi.cpp`, `reflex_pacer.hpp`, `pacing.mm`, `present.mm`, `framegen.mm`, `backend.mm`) | Controlled live 1:1 by in-game **NVIDIA Reflex (`Off` / `On` / `On + Boost`)** (auto-`On` for non-Reflex games; override via `-dxm-low-latency=off\|on\|boost`). Combines a 16-frame Wine/FEX-spike-resistant pre-input `ReflexPacer` (`600 µs` On / `300 µs` Boost cushion) with live FG queue depth switching (`2 ↔ 1`), non-FG `CAMetalLayer.maximumDrawableCount` `3 → 2`, and zero speculative `presentAfterMinimumDuration` holds. **`On + Boost`** adds 1-VBlank real-frame trim across 24–60+ FPS in `FgPacer`, honors game VSync OFF (`D3D12MTL_LL_BOOST_NOSYNC=1`), submits non-FG presents directly on `q->mtl`, pins Present to `QOS_CLASS_USER_INTERACTIVE`, and activates **Early-Kick OpenBatch** (`1.0 ms` / `4` submits / `20` encoders; `0.5 ms` fence poll). Measures true hardware `MTLDrawable.presentedTime` latency on the Metal HUD (`DXM-LL`). | Cuts **`~30–60+ ms`** click-to-photon latency with FG + Upscale, zero FEX 1-frame spike resets (`m4_fg_pacer` 13/13 + `AppleLowLatency_DXM_LL_v2` PASS), and zero Metal Validation errors (`m4_nvapi`, `m4_ngx`, `m1c_window`). |
| **HDR10 EDR (BT.2390 P3), Post-FX & Power/IME** (`present.mm`, `pacing.mm`, `ags.cpp`) | Decodes HDR10 PQ via **ITU-R BT.2390 Hermite EETF** directly into `kCGColorSpaceExtendedLinearDisplayP3` using real `SetHDRMetaData` MaxCLL/Mastering nits; fuses TPDF dithering, gamma/contrast/vibrance, LMS colorblind Daltonization, 33³ `.cube` 3D LUT, and aspect/integer scaling with 0 extra passes. Includes `IOPMAssertion` display sleep guard, battery EDR cap (`~1.85×`), thermal/low-battery/low-wattage USB-C charger drain guard, OBS/Moonlight `-dxm-stream-safe`, and Carbon TIS auto-ABC Vietnamese/CJK IME guard. | Wide-gamut XDR HDR with pure 0-nit blacks, 0-pass visual tuning, freeze-free `Cmd+Tab` (`BG_FPS=15` + P-core demotion), and no IME key hijacking. |
| **P-Core QoS, E-Core Compiler, UMA MRU & HUD** (`backend.mm`, `shader.mm`, `resources.mm`, `hud.mm`) | Two-tier Mach/pthread QoS steering with dead-TID pruning pins Game/Present/Submit threads to P-cores while pinning background `PsoPool` compilation (`<=4` workers on `<=16 GB`, `8 MB` stack) to E-cores (`QOS_CLASS_UTILITY`) and blacklisting shader/audio threads from P-core sweeps. Dedicated **`d3d12mtl.pso_jobs`** malloc zone + in-flight DXIL `SharedShaderBlob` interning + async `reclaim_pso_memory()` keep startup compile bursts from fragmenting `DefaultMallocZone`; reverse-MRU staging/upload pools, `128 MB` idle `MTL4CommandAllocator` cap on `<=16 GB` Macs (`256 MB` on `>16 GB`), `a64_buf`/`heap_pads` destroy burial, and macOS memory-pressure queue trimming bound 16 GB UMA usage. Unprivileged HUD adds live **1% Low FPS** and **Thermal/Power** status alongside CPU/GPU telemetry. | **`96%` P-core residency**, **`>51.5%`** queued DXIL copies eliminated (`41,579` intern hits on Wukong's `33,117`-PSO burst), `131 MB` idle allocator pool, stutter-free background shader compiles, and zero-`sudo` diagnostics (`tools/doctor.py`, `tools/cache_gc.py`). |

### Wine 11 Platform, DualSense, Modding & Optional Linux Engine

| Subsystem | Technical Design | Key Capabilities |
|---|---|---|
| **DualSense / Edge Full Stack** (`patches/dualsense/`, 16 patches + `pad_config.sh`) | Ported from [MacGameFix](https://github.com/MathiasKowoll/MacGameFix) + Tessera integration (`0017`). Shows Bluetooth DualSense/Edge as a wired USB pad (`-dxm-pad-bt-wired`, default on) with virtual 4-channel audio endpoint and **3 kHz Bluetooth haptics** (`257-tap` windowed-sinc filter), adaptive trigger presets (`-dxm-trigger-l2`/`r2`), DualShock 4 emulation (`-dxm-pad-ds4`), rumble-to-haptics synth, XInput bridge modes, quiet stick deadzone, and `in^N` rumble gamma (`-dxm-rumble`). | Native PlayStation prompts, 3 kHz haptics, and adaptive triggers over both USB and Bluetooth; live `pad.conf` reload. |
| **Apple `CrossArchitecture` + 30 Wine Engine Patches** (`tools/install_crossarch.sh`, `patches/wine-engine/`, `build_wine_patches.sh`) | Stages Apple's official **`CrossArchitecture` (`rosetta_xtajit`)** ARM64EC `x86-64` translator alongside **FEX** (`-dxm-crossarch` default on macOS 26/27+, `-dxm-fex` fallback, `0030` `CHPE_V2_CPU_AREA_INFO` stack-limit & 256 KB thread-exit leak fix). Includes [Recall](https://github.com/AsherJN/recall) raw `GCMouse` mouselook, [MacGameFix](https://github.com/MathiasKowoll/MacGameFix), and [MetalSharp-Wine](https://github.com/metalsharp/MetalSharp-Wine) fixes plus Tessera's **DXMsync v3.3** (`0019`–`0021`), **CoreAudio HQ/BT-HFP/BS.775/Spatial Audio** (`0022`, `0025`), **BSD Socket QoS** (`0023`), **ARM64 Stack-Guard Trim & ASLR Slide Retry** (`0024`, fixing `0xc0000018` on `>600 MB` fixed-base PEs like *Black Myth: Wukong*), `winemac`/`ntdll` game-thread & AutoFill/GL Core fixes (`0026`), **`thcache` 512-slot per-handle invalidation fix** (`0027`), **client-side 2 ms non-RT priority coalescing** (`0028`), and **1000 Hz idle DualSense USB/BT report drop** (`0029`). | **`1.32×` faster SSE SIMD** and **`24.7×` faster Win32/NTDLL** (`QueryPerformanceCounter`/locks) under `CrossArchitecture` vs FEX; single-command dry-run verify (`--check`) and rebuild via `tools/build_wine_patches.sh` (48 patches total). |
| **Auto Proxy-DLL Mod Loader & HW Identity** (`mods_hw.sh`, `ue_config.sh`, `apple_hw.py`) | Automatically scans game directories for drop-in proxy mods (`dinput8.dll`, `winmm.dll`, `version.dll`, `dwmapi.dll`, etc. — e.g. translations, CET, REFramework) and registers Wine `n,b` overrides (`-dxm-dll=` to add more, `-dxm-no-mods` to disable), auto-enables `mscoree.dll` via seek-only PE header inspection for USharp/.NET games (*Black Myth: Wukong*), and detects Denuvo-encrypted UE5 games via Agility SDK / config layout. Auto-reports real Apple Silicon GPU/CPU names and clocks in DXGI and Wine Registry/WMI (`-dxm-gpu-name`, `-dxm-cpu-name`, `-dxm-no-hw-id`). | Zero-config mod loading, automatic USharp/.NET & Denuvo UE5 support, and accurate system info out of the box. |
| **Optional Linux Engine** (`src/linux_engine/`, `tools/linux-engine/`, `-dxm-linux`) | Runs `x86-64` Linux Wine on `voile-lkd`/FEX with our D3D12 backend as a FEX thunk plugin (`libtessera_bridge.dylib`), presenting through `wsd` memfd frames and Valve's Linux `steamclient.so` bridged to Mac Steam. | Enables games whose **Easy Anti-Cheat** ships a Linux module (*ELDEN RING* reaches title screen at 60 fps with EAC on). |

---

## 3. Deep-Dive Pipelines

<details>
<summary><b>🔬 Click to expand Frame Execution, Shader Translation &amp; HDR10 EDR pipelines</b></summary>

<p align="center">
  <img src="docs/img/pipelines.svg" alt="Frame Execution, DXM-SR Next, ANR 2x/3x, and Shader Pipelines" width="780">
</p>

### Color Management & HDR10 → macOS Extended Linear EDR

| Game Swapchain Input | Present Shader | `CAMetalLayer` Output | XDR Display Result |
|---|---|---|---|
| **8-bit SDR** (`RGBA8` / `BGRA8`) | `present_fs` (1:1) | `BGRA8Unorm` + `kCGColorSpaceSRGB` | Accurate sRGB SDR, pure `0-nit` blacks |
| **10-bit SDR** (`RGB10A2`, `G22_P709`) | `present_fs` (1:1, no FP16 double-gamma) | `BGR10A2Unorm` + `kCGColorSpaceSRGB` | 10-bit SDR without washed-out gamma lift |
| **10-bit HDR10** (`RGB10A2`, `ST.2084 PQ` + `BT.2020`) | `present_pq_edr_fs` (`PQ → nits/203`, `BT.2020 → 709`) | `RGBA16Float` + `ExtendedLinearSRGB` (EDR) | True `1000-nit` HDR10 highlights + `0-nit` mini-LED blacks |
| **16-bit scRGB** (`RGBA16Float` Linear) | `present_fs` (Linear pass-through) | `RGBA16Float` + `ExtendedLinearSRGB` (EDR) | Native linear EDR output |

</details>

---

## 4. Compatibility and Benchmarks

Measured on **MacBook Pro 16" M1 Pro (16-core GPU, 16 GB RAM, macOS 27.3)** at `1728×1117`, `0` GPU errors across all runs.

### Tested AAA Titles (Direct3D 12 → Metal 4)

| Game | Engine | Key Features Exercised | Performance (M1 Pro) | Status |
|---|---|---|---|---|
| **Clair Obscur: Expedition 33** (`1903340`) | Unreal Engine 5.4 | Emulated 64-bit Nanite (+ page-request guard), VSM SMRT, SM 6.x pass-through GS → native VS collapse (`WriteToSliceMainVS`, all 11 PSOs), `late_pass_` mid-pass barrier keeping (`D3D12MTL_KEEP_LATE_PASS`), `DXM-SR Next`, `ANR 2x/3x` FG, Direct Display Capture, P-Core QoS, raw DualSense | **`16.80 fps`** Native AA (`1728×1117` Spring Meadows cave, `59.69 ms` GPU, **`+22.8%` / `-13.57 ms`** vs `13.68 fps` / `73.26 ms` baseline) · **`32–38 fps`** base (`DXM-SR Next`, Quality–Ultra Perf) · **`~57 fps`** (`ANR 2x`) · **`77–99 fps`** (`ANR 3x`); heavy Nanite greenhouse `17.5 fps` (vs `13 fps` fallback) | **Playable** *(100% pixel-exact visuals, `0` GPU errors)* |
| **Lies of P** (`1627720`) | Unreal Engine 4.27 | `SM5` (`dxilconv`), layered 3D/2DArray `clear_rtv`, pass-through & 6-face cubemap projection GS → `6×` instanced native VS collapse (all `355` `OnePassPointShadowProjection` shaders), `gsInstanceCount` `N²` overdraw fix, cross-list UAV render-pass continuation, `SubsurfaceProfile` skin LUTs, HDR10 PQ → XDR EDR, `DXM-SR` + FG | **`33.3 fps`** uncapped / locked **`30.0 fps`** paced (`sd 0.00 ms`, `min_dur 27.97 ms`) native `1728×1080` High (`DLSS/FSR` off, Hotel Krat Lobby, **`+85.8%` / `-25.7 ms`** vs `17.92 fps` / `55.8 ms` baseline; `206 → 113–117` passes) · **`48–58+ fps`** with Frame Generation | **Playable** *(100% pixel-identical visuals, `0` GPU errors)* |
| **Cyberpunk 2077** (`1091500`) | REDengine 4 | `WriteBufferImmediate`, pipeline libraries, missing-input zero VB, MSAA resolve, dual-source blend (mirror glass), logic ops (XOR via framebuffer fetch), DLSS SR + Reactive Mask + `2x/3x` MFG (`nvngx.dll` + `nvapi64.dll`), raw DualSense | **`~30–40 fps`** base (`1728×1117`, DLSS Quality `40.3 fps` with `DXM-SR Next` `-28.6%` lower grain vs raw MetalFX) · **`~56+ fps`** (`ANR 2x`) · **`75+ fps`** (`ANR 3x`); native FSR/XeSS run untouched | **Playable** |
| **ELDEN RING** (`1245620`) | FromSoftware Engine | Cross-submit `OpenBatch` + multi-plane `D32_FLOAT_S8X24_UINT` TBDR pass merging (18 G-Buffer passes → 1 on-chip pass, 8K shadow atlas loads `8× → 2×/f`), adaptive hardware frame pacing, GS embers via `ExecuteIndirect`, `SV_CullDistance`, real occlusion queries, HDR10 via `amd_ags_x64.dll`, `-dxm-fg` & `-dxm-upscale`, optional `-dxm-linux` EAC engine | **`33.5–33.8 fps`** native (`1728×1117` Limgrave outdoor, `+25%` vs pre-optimization `26.8 fps`, `30.6–30.8 ms` GPU; `33.9–34.4 fps` with opt-in `RO_NOBOUNDS=1` + `NO_SAMPLE_NAN0=1`; `60 fps` menu locked at `sd 0.00 ms`) · **`36.8+ fps`** (`-dxm-upscale`) · **`56.8` (`2x`) / `79.6+ fps` (`3x`)** (`-dxm-fg`) | **Playable** *(clean visuals, paced frametimes; offline / optional `-dxm-linux` for EAC)* |
| **Stellar Blade** (`3489700`) | Unreal Engine 4.26 (Denuvo) | Auto `MallocSpaceEfficient=1` (avoids macOS ARM64 XZone `0xc0000018` fixed-base collision), `128 KB` chunked hardware occlusion `QueryHeap` (zero distant-scenery flicker), pass-through triangle GS → native VS collapse (`WriteToSliceMainVS` `8.6×` faster, `InjectMainPS` `26.2×` faster), direct `ExecuteIndirect` continuation, Compute→Render `frag_only` barrier overlap, `DXM-SR Next` + DLSS/MetalFX + `ANR` FG | **`23.1–23.6 fps`** (`42.4–43.3 ms` GPU, `+69–73%` vs initial `13.4–13.7 fps` / `73.3 ms`) at heavy Eidos 7 Beach **`1728×1117` Native AA** (`DXM-SR Next`, `DXM-FG` off; `11.6 ms` GPU at title screen) — scales smoothly with in-game DLSS/MetalFX Quality/Balanced or `ANR 2x` FG | **Playable** *(100% clean visuals, zero distant pop-in/flicker, boots out of the box)* |
| **Black Myth: Wukong** (`2358720`) | Unreal Engine 5.0 (Denuvo + USharp) | ARM64 stack-guard trim & ASLR slide retry (`0024` fixes `707.8 MB` fixed-base `0xc0000018`), auto `mscoree.dll` CLR detection, Denuvo UE5 probe, `8 MB` `PsoPool` worker stack, LMDB-safe `PsoArchiveState` plain-compiler split (`65,237` PSOs), `A64_FBF`/`A64_V2`/`VSM_EARLYZ`/fragment `RO_NOBOUNDS`/`NO_SAMPLE_NAN0`, `resolve_queries_batch`, dedicated `d3d12mtl.pso_jobs` zone + DXIL interning (`>51.5%` dupes cut) | **`17.7–18.3 fps`** Native `1728×1117` Low, FG Off (Keeper's Shrine, **`16 fps`** 1% Low; mean frame time **`-34.8%`** `129.3 → 84.3 ms`, `HWRasterizePS` **`-30%`**, `VSMProjection` **`-18%`**, `CPU in submits` **`-53.6%`** `10.92 → 5.07 ms/f`; `76 fps` Main Menu); scales smoothly with in-game DLSS/MetalFX + `ANR` FG | **Playable** *(100% clean visuals, `0` GPU errors, boots out of the box)* |
| **The Witcher 3: Wild Hunt (Next-Gen)** (`292030`) | REDengine 3 (DX12 only on Patch 5.0) | Combined `VS + HS + DS + GS + PS` tessellation+GS Mesh Pipelines, `DXGI_FORMAT_R32G32B32_*` RGB32 typed buffers (hoisted/coalesced), `VS + GS` Stream Output (`SOSetTargets` + filled-size writeback) for full **NVIDIA HairWorks**, TBDR `DontCare`, heap aliasing, HDR10 PQ → XDR EDR, MetalFX DLAA/DLSS | **`16.8 fps`** (`58.4 ms` GPU, `3.56 GB` VRAM) at `1728×1117` **Ultra+ Native DLAA** with HairWorks **Off** · **`8.6 fps`** (`113.3 ms` GPU) with HairWorks **All** (scales smoothly higher with DLSS Quality/Balanced or Medium/High) | **Playable** *(full HairWorks works with `0` GPU errors; **keeping NVIDIA HairWorks Off is strongly recommended**)* |
| **Control Ultimate Edition** (`870780`) | Northlight Engine (DX12) | Auto-bypass `Control.exe` → `Control_DX12.exe` (`-dxm-control-launcher` opt-out), auto `FEX_DISKCACHEANONCACHING=0` (CoherentGTJS JIT crash fix), heap-disjoint `CopyBufferRegion` deferred clear retention (`copy_buf` flushes `331–396 → 0`), `<50 fps` `pacing_heavy_gpu()` hysteresis (`limit 2`), MetalFX Native AA + HDR scRGB | **`40.5–46.0 fps`** (`21.8–24.7 ms`, **1% Low `34 fps`** vs `12 fps` before, **`99–100%` GPU busy**, `0.0 ms` Present Wait, **`+15–25%`** vs `35.3–36.8 fps` baseline) at `1728×1117` FBC Lobby Native AA + HDR scRGB | **Playable** *(100% clean visuals, `0` GPU errors, boots straight into DX12)* |
| **Devil May Cry 5** (`601150`) | RE Engine (DX12, `-dxm-api=dx12`) | Generic `RootSignature::remap_to` compatibility remapping (fixes RE Engine dark-gray screen, `m4_rootsig_remap`), `A8_UNORM` UAV clear alpha fix, `ReflexPacer` (`DXM-LL`) timer-oversleep anti-runaway (`17.6 → 119.1 fps` menus), cross-list `hoist_ei_prepass` (`0% → 100%` render-pass continuation, 4 G-Buffer passes → 1), `D3DMTL_BARRIER_CLEARED_TEX` smart clear retention (`clear RTV 6.0 → 4.0/f`), flat 1D `ei_prepare_batch_flat` (`m4_dmc5_opts`) | **`56.3–60.6 fps`** (`16.5–17.7 ms` GPU, worst **`25.5 ms`** vs `33.5 ms`, **`4.20 GB`** Metal 4 / `8.27 GB` RAM) at `1728×1117` Prologue Qliphoth (`HIGHEST`, `RenderingMethod=Normal`, `16× AF`, `FXAA_TAA`, `SSR`/`AO`/`ContactShadow`) · **`119.1 fps`** menus | **Playable** *(100% clean visuals, `0` artifacts; **DX11 recommended** — default auto-route uses DX11 Metal 4 for `88.8–103.1 fps` and `~2 GB` less RAM; pass `-dxm-api=dx12` only if you specifically want DX12)* |
| **Red Dead Redemption 2** (`1174180`) | RAGE Engine (DX12 default & Vulkan `-dxm-api=vulkan`) | **DX12:** UMA `GetCustomHeapProperties`, CPU-visible shared textures, `WriteToSubresource`/`ReadFromSubresource` + texture `Map`/`Unmap`, `ClearState` (`m4_uma_texture`, fixes Story Mode `0xc0000005` & magenta slides), `pacing.mm` `pace_work_ema` ratchet-trap fix, global Phase 2 DX12 core upgrades (`D3D12MTL_TBDR_DONTCARE=1`, `D3D12MTL_FINE_BARRIERS=1`, `D3D12MTL_DXIL_OPT=1`, multi-dispatch direct `ExecuteIndirect` + IMP-hoisted draw loops, `m4_phase2_core`), HDR10 PQ → XDR EDR, DLSS → MetalFX (`DXM-SR`), Rockstar Launcher `ServicesPipeTimeout`/`dxgm` fixes · **Vulkan:** `VK_LAYER_TESSERA_metal4` AGX EI uniform ABI guard (`TESSERA_VK_NO_ICB=1`), zero-copy pass-through HUD (`present 49.5 → 0.22 ms`) · **Shared:** `TESSERA_BG_HELPER_FPS=4` background `SocialClubHelper.exe` throttle (`-88%` CPU, `-94%` wineserver RPCs), `WINE_YIELD_COALESCE=1` | **DX12 Native (`1728×1117` all Medium, outdoor):** **`30 fps`** · **DX12 Native (`1280×720` Ultra textures, HDR10, Colter cabin 3D):** **`37.6–39.3 fps`** (peak **`39.6 fps`**, **`+90%`** vs `17.2–23.2 fps` baseline; **`24.3–25.6 ms`** GPU at `98–100%` GPU, **`3.53–3.56 GB`** Metal 4 / **`7.92–8.04 GB`** App) · **DX12 DLSS Quality → MetalFX (`853×480`):** **`37.0–37.3 fps`** (`7.98 GB` App) · **Vulkan (`-dxm-api=vulkan`, SDR, `1280×720`):** **`22.7–23.0 fps`** (**`+43%`** vs `15.7–16.3 fps` baseline, `100%` GPU, `10.13 GB` App) | **Playable** *(100% clean visuals on both APIs, `0` GPU errors; **DX12 recommended & auto-selected** — `+68%` higher FPS, `-2.1 GB` RAM, HDR10 & DLSS → MetalFX)* |
| **007 First Light** (`3768760`) | Glacier Engine 2 (DX12, Enhanced Barriers) | SM 6.6 `float16_t` signature validation (`comp_type 1..9`, fixing `28,476 → 0` PSO rejections), urgent PSO priority lane + `QOS_CLASS_USER_INITIATED` 8 MB-stack worker (`d3d12mtl.pso.urgent` preventing Frame #1 starvation behind `~38k` FIFO `PipelineCache.bin` PSOs), scoped Enhanced Barrier `kVisibilityResourceAlias` + intra-encoder Metal 4 alias compute barriers, `SET_VIEW_INSTANCE_MASK`/`SET_DEPTH_BOUNDS`/`DISCARD` pass continuation, HDR10 PQ → XDR EDR, Streamline DLSS/FSR ready | **`56.7 fps`** (`17.6 ms` avg, `22.4 ms` worst; **`+13.6%` / `+6.8 fps`** vs `49.9 fps` baseline, near 60 Hz VSync ceiling) at **Native `1728×1117` Borderless HDR10 PQ, VSync On, Upscaling/FG Off, `QualityProfile=0` (Default/Low–Med: `Shadow=1`, `Atmo=1`, `ScreenspaceShadows=1`, `AF/Filter=2`, `Mirror=2`, `RT/PT=Off`, `AA=On`)** · encoders **`182 → 43.4/f` (`-76.2%`)**, barriers **`590 → 215/f` (`-63.5%`)**, GPU **`23.9 → 20.2 ms/f` (`-15.5%`)**, CPU submits **`3.6 → 3.0 ms/f` (`-16.7%`)**, `2.88 GB` Metal 4 / `6.08 GB` App | **Playable** *(100% clean visuals, `0` GPU errors, `0` STALLs, boots out of the box)* |

### Game Notes: Expedition 33, Lies of P, ELDEN RING, Stellar Blade, Black Myth: Wukong, The Witcher 3, Control Ultimate Edition, Devil May Cry 5 (DX12), Red Dead Redemption 2 & 007 First Light

- **Clair Obscur: Expedition 33 (`1903340`):**
  - **Performance (M1 Pro, `1728×1117` Native AA, Spring Meadows cave):** Improved **`+22.8%`** from **`13.68 fps` (`73.26 ms` GPU)** to **`16.80 fps` (`59.69 ms` GPU, `-13.57 ms/frame`, `5.89 GB` Metal 4 VRAM)** with 100% pixel-exact visual parity (`0` GPU errors, `0` implausible across 3,501 Nanite scans) by extending pass-through Geometry Shader → native Vertex Shader collapse to **SM 6.x** (`kDxilAutoBindingSpaceTag == 5`, collapsing all `11` `WriteToSliceMainVS` Volumetric Fog / Light Grid PSOs directly onto native `SV_RenderTargetArrayIndex` vertex shaders), keeping `late_pass_` open across mid-pass non-target barriers (`D3D12MTL_KEEP_LATE_PASS=1`, cutting UAV-draw barrier pass splits `-44%` and `~2` render passes/frame), and expanding `hoist_ei_dispatches` look-ahead.
  - **Bottleneck & Bug Fixes (Wine CPU/RPC & Heavy-GPU Utilization):**
    1. **`DXM-LL` / `OpenBatch` heavy-GPU pipeline bubbles (`pacing.mm`, `backend.mm`):** When heavily GPU-bound (`> 20 ms/f`, `< 50 fps`), `DXM-LL`'s `MAX_FRAME_LATENCY=1` cap, held `OpenBatch` submits (`CB_BATCH=16`), and `EARLY_KICK` splits created GPU idle bubbles while engine RHI threads waited on fences (limiting GPU utilization to `~78–93%`). Fixed with `pacing_heavy_gpu()` hysteresis (`> 20 ms` EMA on / `< 17 ms` EMA off): automatically raises in-flight frames `1 → 2` for CPU/GPU overlap, commits immediately (`cb_batch_limit = 1`), and pauses `EARLY_KICK` (`D3D12MTL_LL_EARLY_KICK=2` to force).
    2. **`ntdll` `WINE_THREAD_INFO_CACHE` global invalidation thrashing & priority RPC storm (`0027`, `0028`):** Single-handle `NtSetInformationThread` writes previously incremented global generation counters and thrashed the 64-slot cache across 100+ UE5 threads; fixed by expanding `thcache` `64 → 512`, scoping invalidation per-handle, hashing `ThreadNameInformation`, and coalescing non-realtime priority oscillations client-side (`2 ms` via `mach_approximate_time()`).
    3. **1000 Hz idle DualSense `winebus` report storm (`0029`):** Resting DualSense Edge USB polling flooded `winedevice.exe` (`~217k` `wineserver` RPCs / `~1.8M` syscalls / `~6.8 s` CPU per 30 s); fixed by dropping byte-identical idle reports above `30 Hz` and capping pure analog micro-changes at `250 Hz` (`0 ms` latency for buttons/dpad/touchpad).
    4. **UE5 streaming pool & `MTLTextureViewPool` (`ue_config.sh`, `resources.mm`):** Removed stale low `r.Nanite.Streaming.StreamingPoolSize=256` / `r.Streaming.PoolSize=1500` caps (`r.Streaming.PoolSize=2500`, `r.Shadow.Virtual.MaxPhysicalPages=2048` on 16 GB Macs) to preserve Epic texture/Nanite detail, and added `MTLTextureViewPool` (`D3D12MTL_VIEW_POOL=1`).
    5. **`Resource::views_` `O(N)` long-session FPS collapse fix (`src/frontend/frontend.hpp`, `src/frontend/objects.cpp`), lossless `RT_REMAP` / `OpenBatch` & default `D3D12MTL_A64_SW_XCHG` (`backend.mm`, `dxil_patch.cpp`, `shader.mm`):** UE5 allocates `~225` unique typed buffer views/frame on persistent ring buffers (`~658k–663k` views after 3 min), causing the previous `std::vector<View>` linear scan in `Resource::typed_view()` / `view_id()` / `view_handle()` to starve the GPU and collapse FPS monotonically from **`29.1 → 11.0 fps`** (`gpu idle 0.8 → 53.4 ms/f`, GPU busy `98% → 40%`). Adding `O(1)` hash indices (`views_map_` / `views_obj_map_`) completely eliminated the degradation — keeping FPS rock-solid flat at **`27.0 fps`** past `658k` views (**`2.45×`** recovery at 3 min, `gpu idle 53.4 → 0.6 ms/f`, `~98.4%` GPU busy, `0` GPU errors). Combined with lossless `OpenBatch` Nanite unblocking (`m4_nanite_batch`) and Metal 4 `setColorAttachmentMap:` pass merging (`D3D12MTL_RT_REMAP=1`, `rt_remapped=40–114`/2 s, `m4_rt_remap`), backend `CPU in submits` drops **`-24.5%`** (`9.0 → 6.7–6.8 ms/f`, `+2.0%` lossless FPS `26.50 → 27.04 fps`); single-branch compute Nanite atomic64 (`D3D12MTL_A64_SW_XCHG=1`, default on; `=0` for `A64_V2`; `1.14×–1.47×` in `nanite_sw_bench`) further trims frame time to **`27.18 fps`** (`36.78 ms`, peak `27.5 fps` / `36.3 ms`, `0` GPU errors, identical visuals).
  - **Scaling & Known Native Epic Ceiling:** Reaches `95–99%` GPU busy whenever CPU stays ahead (Spring Meadows Native AA, menu/upscaled views). In extreme Native Epic UE5.4 scenes (`20–22 fps`, `~128k–137k` `ExecuteIndirect`/2 s, `~2,900` submits/s, `~10.2–11.6 ms/f` CPU submits), UE5's per-frame RHI fence/submit churn can still cap GPU busy around `~79–87%`; pair with in-game **DLSS / `DXM-SR Next` Quality–Ultra Perf** (`32–38 fps` base) and **`ANR 2x / 3x` FG** (`~57` / `77–99 fps`).
- **Lies of P (`1627720`):**
  - **Performance (M1 Pro, `1728×1080` Native, all `sg.*Quality=3`, DLSS/FSR/MetalFX Off, Hotel Krat Lobby):** Improved **`+85.8%`** from **`17.92 fps` (`55.8 ms` avg, `62.43 ms/f` pass profile, `206` HUD passes)** to **`33.3 fps` (`30.1 ms` avg uncapped, `30.84 ms/f` pass profile, `113–117` HUD passes)** — locking cleanly to **`30.0 fps` (`33.33 ms`, `sd 0.00 ms`, `min_dur 27.97 ms`)** under default adaptive hardware frame pacing (`mode 1`), with 100% pixel-identical visuals (`0` Metal GPU errors, `0.02–0.03 s` clean exit).
  - **Key Optimizations:** **(1)** Layered 3D/2DArray `clear_rtv` (`D3D12MTL_LAYERED_CLEAR=1`, `206 → 129` passes, `+9.0%`); **(2)** fixed the emulated GS `gsInstanceCount` `N²` dispatch bug (eliminating 79× fog and 16–64× translucency overdraw, `→ 22.5 fps`); **(3)** extended SM5 `dxbc2dxil` pass-through GS→VS collapse (`→ 23.5 fps`); **(4)** enabled cross-list UAV render-pass continuations (`D3D12MTL_RENDER_LIST_UAV=1`), `queue_wait` met/self-wait fast path, and `PsoPool::shutdown()` via `std::atexit` (`→ 25.6 fps`); and **(5)** collapsed UE4's 6-face cubemap point-shadow Geometry Shaders (`OnePassPointShadowProjection`, all `355/355` shaders including `TEXCOORD6→7` `pos_copies` and existing `SV_InstanceID` `udiv 6` remapping) into native `6×` instanced Metal 4 Vertex Shaders (`D3D12MTL_GS_CUBEMAP_COLLAPSE=1`, `-9.43 ms/f`, `25.6 → 33.3 fps`). Runs at `100–105%` GPU busy (`4.5 ms/f` CPU submits); scales smoothly higher with in-game DLSS/`DXM-SR` or Frame Generation.
- **ELDEN RING (`1245620`):**
  - **Runtime & Performance (M1 Pro, `1728×1117`, Native AA, Limgrave outdoor):** Runs out of the box with `0` GPU errors and 100% clean visuals. Native performance improved **`+25%`** from **`26.8 fps`** (`35.7 ms` GPU, `263` HUD passes, `16.7 ms/f` CPU submits) to **`33.5–33.8 fps`** (`30.7 ms` GPU, `219` HUD passes, `5.2 ms/f` CPU submits) via cross-submit `OpenBatch` command-buffer merging, multi-plane `D32_FLOAT_S8X24_UINT` symmetric barrier pass merging (fusing all `18` G-Buffer passes into `1` on-chip TBDR pass, cutting attachment stores `-33%` and 8K shadow atlas loads `8× → 2×/f`), and allocator pooling.
  - **Frame Pacing & Optional Tuning:** Adaptive hardware frame pacing (`D3D12MTL_FRAME_PACE=1`, on by default) eliminates `<33.3 ms` burst / `>41.7 ms` spike pairs (`sd 1.75 ms` in-game, `sd 0.00 ms` at `60 fps` menu). Use `-dxm-fg` for **`56.8 fps (2x)` / `79.6+ fps (3x)`** or `-dxm-upscale` for lower internal resolution (`D3D12MTL_RO_NOBOUNDS=1` fragment-only and `D3D12MTL_NO_SAMPLE_NAN0=1` are now enabled by default, adding `+0.5 fps` → `33.9–34.4 fps`; pass `=0` to opt out). Play offline or pass `-dxm-linux` for Linux Easy Anti-Cheat.
- **Stellar Blade (`3489700`):**
  - **Runtime & Stability (macOS ARM64):** Boots cleanly out of the box — `-dxm-malloc-compact` (auto-enabled) sets `MallocSpaceEfficient=1` so macOS ARM64 XZone Malloc does not collide with Denuvo's fixed `0x140000000` image base (`STATUS_CONFLICTING_ADDRESSES / 0xc0000018`). Splitting large occlusion `ID3D12QueryHeap`s into `128 KB` Metal visibility chunks eliminates distant-scenery pop-in/flickering while keeping real hardware occlusion queries active.
  - **Performance & Optional Tuning (M1 Pro, `1728×1117` Native AA, Eidos 7 Beach):** Improved **`+69–73%`** from **`13.4–13.7 fps` (`73.3 ms`) → `23.1–23.6 fps` (`42.4–43.3 ms`)** with 100% visual parity (`11.6 ms` GPU at title screen) by collapsing UE4 pass-through triangle Geometry Shaders (`WriteToSliceMainVS`) directly into native Metal 4 vertex shaders (`-24.1 ms/frame`, `26.2×` faster on `InjectMainPS`), unblocking cross-list render-pass continuations (`199 → 176` passes), removing `10.3/f` hoisted `ExecuteIndirect` pre-passes, and unlocking Compute→Render `frag_only` barrier overlap (`0 → 945/2s`). Enabling in-game **DLSS/MetalFX Quality or Balanced** and/or **Frame Generation (`ANR 2x`)** scales cleanly on top of this native baseline (`D3D12MTL_NO_SAMPLE_NAN0=1` is now on by default, saving an extra `0.6–1.0 ms/frame`).
- **Black Myth: Wukong (`2358720`):**
  - **Runtime & Stability (macOS ARM64):** Boots and enters gameplay cleanly out of the box via: **(1)** Wine patch `0024-ntdll-arm64-stack-guard-and-slide.patch` (trims XNU's `56 MB` `PROT_NONE` Stack Guard down to `64 KB` and retries 4K-page `POSIX_SPAWN_SETEXEC` ASLR slide so the `707.8 MB` fixed-base `b1-Win64-Shipping.exe` at `0x140000000..0x16c3d0000` never hits `0xc0000018`); **(2)** seek-only PE import scan in `mods_hw.sh` keeping `mscoree.dll` enabled for USharp/.NET (`0xc0000135` fix); **(3)** Denuvo-safe UE5 detection + `r.RDG.TransientAllocator=0` in `ue_config.sh`; **(4)** `8 MB` demand-paged `PsoPool` worker stacks (preventing LLVM/MSC stack overflows on `~50 KB` SM 6.6 shaders) and `PsoArchiveState` plain-compiler split (immune to Apple `gpuarchiver` LMDB caps across `65,237` PSOs).
  - **Performance & Memory (M1 Pro, `1728×1117` Native Low, No FG, Keeper's Shrine):** Warm-cache steady FPS improved to **`17.7–18.3 fps`** (`1% Low` `15 → 16 fps`, `67.3 → 64.2 ms`), 50 s mean frame time cut **`-34.8%`** (`129.32 → 84.30 ms`), `HWRasterizePS` **`-30%`** (`1.34 → 0.94 ms`), `VSMProjection` **`-18%`** (`1.25 → 1.03 ms`), `ReflectionEnvironmentSkyLighting` **`-15%`** (`1.12 → 0.95 ms`), `CPU in submits` **`-53.6%`** (`10.92 → 5.07 ms/f`), `throttle waits` `39.9 → 0.0 ms`, and pre-GC `App Memory` `17.67 → 16.70 GB` (`-970 MB`) with `0` GPU errors and 100% clean visuals. Dedicated `d3d12mtl.pso_jobs` malloc zone + in-flight DXIL `SharedShaderBlob` interning eliminated **`41,579` duplicate shader copies (`>51.5%`)** across the `33,117`-PSO startup burst and cut idle allocators to **`131 MB`** (`14` allocators, `128 MB` pool cap on `<=16 GB` Macs).
- **The Witcher 3: Wild Hunt — Next-Gen (`292030`):**
  - **NVIDIA HairWorks Support (and Why We Recommend Keeping It Off):** Tessera-macos fully implements the three D3D12 features required by `GfSDK_HairWorks` — combined `VS + HS + DS + GS + PS` tessellation+GS Metal 4 Mesh Pipelines, `DXGI_FORMAT_R32G32B32_{FLOAT,UINT,SINT}` typed buffer views (`3× R32` with hoisted `getDimensions` and coalesced multi-loads), and `VS`/`GS` Stream Output with 64-bit `BufferFilledSizeLocation` writeback — so Geralt's HairWorks hair renders cleanly with `0` GPU errors and `0` missing strands. **However, we strongly recommend keeping NVIDIA HairWorks OFF even though you can enable it:** Apple Silicon has no fixed-function hardware tessellator or geometry shader, so emulating HairWorks's 64× tessellation + GS ribbon expansion and 4,700-line overdrawn hair pixel shaders adds **`~54 ms/frame`** on M1 Pro (nearly halving FPS from **`16.8 fps` (`58.4 ms`) → `8.6 fps` (`113.3 ms`)** at `1728×1117` Ultra+ Native DLAA).
  - **Recommended Settings & DX11 Note:** For smooth performance on M1 Pro, leave **NVIDIA HairWorks Off**, switch **DLSS** from Native DLAA to **Quality or Balanced** (accelerating both the `~17.2 ms` Ultra+ SSR/post compute chain and `~6.0 ms` GTAO pass), and lower **GTAO/SSR** if targeting higher FPS. Note that Steam's Next-Gen Patch 5.0 installation only ships the DirectX 12 executable (`bin/x64_dx12/witcher3.exe`; there is no DX11 binary).
- **Control Ultimate Edition (`870780`) — Direct3D 12:**
  - **Runtime & Launcher Fixes (`tools/steam-tool/run`):** Added `d3d_rmdwin10_f.dll` (`d3d_*.dll`) to `detect-api` so Control auto-detects as `dx12`, auto-bypasses the `.NET` `Control.exe` chooser directly into `Control_DX12.exe` (or `Control_DX11.exe` with `-dxm-api=dx11`; pass `-dxm-control-launcher` to keep the chooser) while setting `WINEMAC_MOUSELOOK=Control_DX12.exe`, and auto-exports `FEX_DISKCACHEANONCACHING=0` for AppID `870780` / `CoherentGTJS.dll` (fixing the FEX `DiskCache::Store` JIT crash).
  - **Performance (M1 Pro, `1728×1117`, FBC Lobby 3D, MetalFX Native AA + HDR scRGB):** Preserving deferred RTV/DSV clears across heap-disjoint `D3DMTL_CMD_COPY_BUFFER` (`copy_buf_aliases_clear()` in `backend.mm`, eliminating `331–396 → 0` forced `copy_buf` clear flushes and cutting `qbar_all` `64.7–68.8 → 45.6–55.6/f`) plus lowering `pacing_heavy_gpu()` hysteresis to `< 50 fps` (`0.020/0.017 s` in `pacing.mm`, cutting Present Wait `5.6–7.4 → 0.0 ms/f` at `limit 2`) lifted live gameplay from **`35.3–36.8 fps`** (`27.1–28.3 ms`, 1% Low `12 fps`, `89–93%` GPU, `2.6–3.9 ms` GPU idle) to **`40.5–46.0 fps`** (`21.8–24.7 ms`, **1% Low `34 fps`**, **`99–100%` GPU busy**, `0.4–0.9 ms` GPU idle, `0` GPU errors, 100% clean visuals).
- **Devil May Cry 5 (`601150`) — Direct3D 12 (`-dxm-api=dx12`):**
  - **Dark-Gray Screen & Pacer Fixes (`pipeline.cpp`, `cmdlist.cpp`, `reflex_pacer.hpp`, `pacing.mm`):** RE Engine compiles all `425` compute PSOs (including `fastCopy`) with a 4-parameter uber root signature, then binds a reordered 2-parameter specialized root signature (`[0] UAV, [1] SRV`) at `SetComputeRootSignature`, which previously shifted every dynamic buffer copy by 1 slot into the wrong buffer. Implemented generic cached `RootSignature::remap_to` compatibility remapping (zero backend calls during recording, verified by `m4_rootsig_remap`), fixed `DXGI_FORMAT_A8_UNORM` UAV clear alpha channel selection, and fixed a project-wide `ReflexPacer` (`DXM-LL`) timer-oversleep runaway bug where macOS `mach_wait_until` coalescing ratcheted sleep to `49.4 ms` (`17.6 → 119.1 fps` menus).
  - **Metal 4 Performance Optimizations (`backend.mm`, `cmdlist.cpp`, `m4_dmc5_opts`):** Cross-list `hoist_ei_prepass()` (`D3D12MTL_EI_HOIST_XLIST=1`, lifting cross-list render-pass continuation **`0% → 100%`** `116/116`, eliminating `op23=114` splits, and merging 4 G-Buffer passes `4.47 → 4.09 ms`), smart pending clear retention across unrelated `Dispatch`/`ClearUAV`/`CopyTex` (`D3DMTL_BARRIER_CLEARED_TEX` / `D3D12MTL_SMART_CLEAR_FLUSH=1`, cutting standalone `clear RTV` `6.0 → 4.0/f` and raising load-action clears `279 → 684`/2 s), flat 1D `ei_prepare_batch_flat` dispatch, and targeted `execute_indirect` argument-table cache invalidation lifted live 3D Prologue Qliphoth (`1728×1117`, `HIGHEST`, `RenderingMethod=Normal`, `16× AF`) to **`56.3–60.6 fps`** (`16.5–17.7 ms`, worst frame `33.5 → 25.5 ms`, encoders `83.0 → 77.8/f`, `0` visual artifacts).
  - **Why DX12 Uses More Memory & Gets Lower FPS — Note: Use DX11 (Recommended):** Keep the **default DX11 Metal 4 auto-route** (`88.8–103.1 fps`, `9.61–11.12 ms/f`, `2.27 GB` graphics / `6.40 GB` RAM) rather than `-dxm-api=dx12` for identical `HIGHEST` + `16× AF` visuals at **~1.6× higher FPS and ~2 GB lower RAM**:
    1. **Higher RAM/VRAM (`+~2 GB`: `4.20 GB` Metal / `8.27 GB` App):** In DX12, RE Engine pre-allocates large fixed `ID3D12Heap` pools (`~3,026` resident allocations including a 32-slice `2048×2048` shadow atlas) and compiles `>70,000` PSOs (`43,454` shader tasks on Prologue load).
    2. **Lower FPS (`56.3–60.6` vs `88.8–103.1 fps`):** RE Engine's 2019 DX12 path issues `~467` GPU-counted `ExecuteIndirect` calls (`~4,400` indirect draws/f) and `~622` compute dispatches/f, splits work across `~78` encoders / `~110` barriers / `~79` TBDR attachment stores per frame (G-Buffer alone `4.09 ms`), emulates displacement tessellation via Object+Mesh shaders (`1.27 ms/f`), and carries heavier bindless MSC (`libmetalirconverter`) shader/register overhead than `d3d11-d3d10`'s direct DXBC → DXMT → AIR path. Pass `-dxm-api=dx12` (auto-sets `TargetPlatform=DirectX12` in `dmc5config.ini`) only if you specifically want to test DX12.
- **Red Dead Redemption 2 (`1174180`) — Direct3D 12 (Default) & Vulkan (`-dxm-api=vulkan`):**
  - **Direct3D 12 Story Mode Crash & Magenta Slide Fixes (`device.cpp`, `objects.cpp`, `cmdlist.cpp`, `resources.mm`, `m4_uma_texture`):** RAGE Engine uses D3D12 UMA custom CPU-visible textures, `Resource::Map` / `WriteToSubresource` / `ReadFromSubresource`, and `CommandList::ClearState` during Story Mode streaming and loading slides; previously those stubs caused a `0xc0000005` (`memset(NULL)`) crash on Story load and magenta loading slides. Implemented full `GetCustomHeapProperties`, `D3DMTL_STORAGE_SHARED` for CPU-visible textures, direct/blit `D3DMTL_CALL_TEXTURE_{WRITE,READ}_SUBRESOURCE`, staging texture `Map`/`Unmap`, and `CommandList::ClearState` (verified by `m4_uma_texture` under `MTL_DEBUG_LAYER=1` and Wine x86-64).
  - **Vulkan macOS 27.3 AGX Compiler Crash Fix (`src/vulkan/vk_layer.mm`):** KosmicKrisp speculatively compiles graphics pipelines with `supportIndirectCommandBuffers = Enabled` expecting `nil + NSError` to fall back to non-ICB; on macOS 27.3 `AGXG13XFamilyCompiler` calls `exit(1)` (`AGX: second-level indirections not handled in EI uniform ABI`). `VK_LAYER_TESSERA_metal4` now installs an ObjC guard (`TESSERA_VK_NO_ICB=1`, default on) that cleanly returns `nil + NSError` so KosmicKrisp takes its native non-ICB fallback with `0` crashes.
  - **Shared & API Performance Optimizations (`pacing.mm`, `vk_layer.mm`, `post_metal4.mm`, `winemetal_unix.c`, `tools/steam-tool/run`):**
    1. **Eliminated `pacing.mm` `pace_ema` VBlank ratchet trap (DX12):** RDR2 calls `NvAPI_D3D_SetSleepMode(Off)` (`ll_mode = 0`), which previously fed CoreAnimation's own `presentAfterMinimumDuration` hold back into `pace_ema` and locked even a `1.15 ms` menu at `40.0 fps` (`min_dur 17.85 ms`) and `28.8 ms` 3D scenes at `17.2–23.2 fps` (`48–62%` GPU). Tracking unheld work time (`pace_work_ema = dt - present_hold_s`) and skipping speculative holds when `sync_interval == 0` jumped Main Menu `40.0 → 61.1 fps` (`hold 0.00 ms`) and live 3D **`17.2–23.2 → 36.4–37.8 fps` (`+84%`, `100%` GPU busy, `gpu idle 0.2 ms/f`)**.
    2. **Zero-copy pass-through Vulkan HUD (`vk_layer.mm`):** Removed `TESSERA_VK_HUD` from forcing virtual Metal 4 swapchain readbacks and ticked `tessera_post_hud_tick_simple()` directly on pass-through `vkQueuePresentKHR`, cutting Vulkan `present` time **`42.3–50.7 ms → 0.20–0.27 ms` (`-99.5%`)** and lifting Vulkan 3D **`15.7–16.3 → 22.7–23.0 fps` (`+43%`, `100%` GPU)**.
    3. **Background launcher helper throttling & fast boot (`post_metal4.mm`, `winemetal_unix.c`, `vk_layer.mm`, `tools/steam-tool/run`):** Added shared `tessera_bg_helper_pace()` (`TESSERA_BG_HELPER_FPS=4`, default on; `0` disables) gated on an active Wine game process (`NSWorkspace.runningApplications` excluding Wine/Steam infra & launchers) so launcher helpers stay unthrottled during boot/auth (`98 → 69 s` Protium → `RDR2.exe`, **`-29 s / -30%`** faster, `0` `fixme:` spam via default `WINEDEBUG="fixme-all,+msgbox"` when `D3D12METAL_LOG=0`) and drop to `4 FPS` `~2.8 s` after the game launches — cutting `SocialClubHelper.exe` CPU **`22.9 → 2.7 s / 30 s` (`-88%`)**, `wineserver` calls **`261k → 15.6k` (`-94%`)**, and `wineserver` CPU **`2.59 → 0.38 s` (`-85%`)** across both DX12 and Vulkan.
    4. **Global `d3d12mtl` DX12 Core Upgrades (`cmdlist.cpp`, `backend.mm`, `dxil_patch.cpp`, `shader.mm`, `m4_phase2_core`):** Promoted four project-wide Metal 4 DX12 optimizations (all default on): **(a)** bindless-safe cross-list **TBDR `LoadActionDontCare`/`StoreActionDontCare`** (`D3D12MTL_TBDR_DONTCARE=1`) + `BeginRenderPass`/`EndRenderPass` `DISCARD` wiring (`tbdr_dc=36–116` load skips / 5 s); **(b)** **fine-grained stage-scoped queue barriers** (`D3D12MTL_FINE_BARRIERS=1`, cutting full-pipeline `qbar_all` stalls `105.3 → 87.7–88.2/f` with `qbar_scoped=14.0–14.3/f`); **(c)** **single-pass DXIL IR optimizer** (`D3D12MTL_DXIL_OPT=1`: bit-exact pow2 `fdiv` → `fmul`, `fast`/`arcp` const `fdiv` → `fmul`, pow2 `udiv`/`urem` → `lshr`/`and` merged with MUL-03) + stage-exact MSC compatibility flags; and **(d)** **multi-dispatch direct `ExecuteIndirect`** (`max_count >= 1`) + ObjC IMP-hoisted indirect draw loops (explicitly avoiding Metal 4 ICB on MSC bindless PSOs due to the macOS 27.3 `AGXG13XFamilyCompiler` `exit(1)` bug). On live 3D Colter cabin, these four core upgrades trimmed GPU frame time a further **`-2.2 ms` (`-8.0%`: `26.6–27.7 → 24.3–25.6 ms`)**, lifted steady FPS to **`37.6–39.3 fps`** (peak **`39.6 fps`** HUD / `39.3–40.0 fps` profiled, `gpu idle 0.0–0.2 ms/f`), and cut memory **`-140 MB` Metal 4 / `-200 MB` App** with `0` MSC/DXIL errors and 100% clean visuals.
- **007 First Light (`3768760`) — Direct3D 12 (Glacier Engine 2):**
  - **Tested Settings (M1 Pro 16 GB, macOS 27.3, `HKCU\Software\IO Interactive\007 First Light`):** `1728×1117` Borderless Fullscreen (`Fullscreen=1`, `ExclusiveFullscreen=0`), **HDR10 PQ On** (`250 nits`), **VSync On** (`60 Hz`), **Native 100%** (`SuperSampling=1000`, `DLSSQuality=0` Off, `FSRResolution=0` Off, `DLSSFrameGen=0` Off, `FSRFrameGen=0` Off, `AntiAliasing=1`), `QualityProfile=0` (`LevelOfDetail=0`, `TextureResolution=0`, `TextureFilter=2`, `ShadowQuality=1`, `ScreenspaceShadows=1`, `AtmosphericQuality=1`, `GlobalIlluminationQuality=0`, `ReflectionQuality=0`, `SSRQuality=0`, `MirrorQuality=2`, `TerrainQuality=0`, `SimulationQuality=0`, `RTPathTracingMode=0` Off, `MotionBlur=1`).
  - **Boot Fixes (`dxbc_validate.cpp`, `shader.mm`):** **(1)** Expanded `ISG1`/`OSG1` `D3D_REGISTER_COMPONENT_TYPE` validation from `1..3` to `1..9` so Glacier Engine 2's SM 6.6 `float16_t` (`comp_type = 6`) shaders pass validation (`28,476 → 0` `CreateGraphicsPipelineState` rejections). **(2)** Added an urgent priority queue (`urgent_jobs_`) + dedicated `QOS_CLASS_USER_INITIATED` `8 MB`-stack worker (`d3d12mtl.pso.urgent`) in `PsoPool` when `resolve_pso()` waits from a `< 4 MB`-stack Wine thread — preventing Frame #1 from starving behind `~38,000` background `PipelineCache.bin` PSOs.
  - **Enhanced Barrier & Metal 4 Compute Encoder Optimizations (`cmdlist.cpp`, `backend.mm`):** Scoped `kVisibilityResourceAlias` in `CommandList::Barrier` strictly to aliasing/init barriers (`NO_ACCESS` / `DISCARD` / `LAYOUT_UNDEFINED`), kept Metal 4 compute encoders open across `MTL4VisibilityOptionResourceAlias` via intra-encoder barriers, and added `SET_DEPTH_BOUNDS` / `SET_VIEW_INSTANCE_MASK` (`op45`) / `DISCARD` support to `list_continues_pass()`. Lifted live **007 First Light** from **`49.9 fps`** (`20.0 ms` avg / `25.4 ms` worst, `182` encoders/f, `590` barriers/f, `23.9 ms/f` GPU, `3.6 ms/f` CPU submits) to **`56.7 fps`** (**`+13.6%` / `+6.8 fps`**, `17.6 ms` avg / `22.4 ms` worst, **`43.4`** encoders/f **`-76.2%`**, **`215`** barriers/f **`-63.5%`**, **`20.2 ms/f`** GPU **`-15.5%`**, **`3.0 ms/f`** CPU submits **`-16.7%`**, `2.88 GB` Metal 4 / `6.08 GB` App RAM, `0` GPU errors, `0` STALLs).
  - **Recommended API: Direct3D 12 (Auto-Selected Default):** At **`1728×1117` with all Medium settings**, **DX12** delivers **`30 fps` outdoors**. In apples-to-apples live 3D Story Mode (`SRDR30015`, Colter cabin, `1280×720`, Ultra textures, VSync Off), **DX12 (`d3d12mtl` Metal 4)** reaches **`37.6–39.3 fps`** (peak **`39.6 fps`**, `24.3–25.6 ms` GPU, `98–100%` GPU, **`HDR10`**, `3.53–3.56 GB` Metal 4 / `7.92–8.04 GB` App RAM, plus clean **DLSS Quality → MetalFX `DXM-SR`** `853×480 → 1280×720` at **`37.0–37.3 fps`**, `7.98 GB` App), outperforming **Vulkan (`-dxm-api=vulkan`)** (`22.7–23.0 fps`, SDR, `10.13 GB` App) by **`+68%` FPS** and **`-2.1 GB` RAM**. `tools/steam-tool/run` auto-selects DX12, exports `WINE_YIELD_COALESCE=1`, and syncs `Settings/system.xml`'s `<API>` tag whenever switching between DX12 and `-dxm-api=vulkan` (never overriding `vulkan-1=b`).

### Tested Titles (Direct3D 11 & Direct3D 9 → Metal 4)

| Game | Engine / API | Key Features Exercised | Performance (M1 Pro) | Status |
|---|---|---|---|---|
| **Batman: Arkham Knight** (`208650`) | Unreal Engine 3 (D3D11) | `d3d11-d3d10` Metal 4 (`TESSERA_D3D11_METAL4=1`), NVIDIA GameWorks **Enhanced Rain** (`bEnableRainFX=True`) & **Enhanced Light Shafts** (`GFSDK_GodraysLib`, `bEnableVolumetricLighting=True`), warm shader cache (`2,353` cached / `0` compiled), `0` GPU waits | **`57.11 fps`** avg (**`35.71 fps`** min / **`90.43 fps`** max, `17.0 ms` median, `33.5 ms` 99% / ~30 fps 1% Low, `13` frames >50 ms in 90 s) at **`1728×1117` Fullscreen Max Settings** (High LOD/Shadow/Texture, 16× Aniso, AA/Motion Blur/CA/Film Grain On) + Enhanced Rain & Enhanced Light Shafts On (`V-Sync Off`, `MaxFPS 90`; `7.48 GB` peak RAM / `2.18 GB` graphics, `thermal = 0`) | **Playable** *(smooth ~57 fps native Max + 2 D3D11 GameWorks effects, `0` GPU errors; CUDA-only Interactive Smoke/Paper Debris stay Off)* |
| **Devil May Cry 5** (`601150`) | RE Engine (D3D11 auto-route) | Auto-routed to `d3d11-d3d10` Metal 4 (`TargetPlatform=DirectX11`, `UseOptimizeShader=Enable`), `winemetal_metal4.m` fast-path resource/state caches + triple buffering, Wine `0027`–`0029` synced to `runtime-stock`, all **`HIGHEST`** + `Anisotropic16` + `FXAA_TAA` + `SSR` + `AO HIGH` + `ContactShadow` | **`88.8–103.1 fps`** live 3D gameplay (Prologue Qliphoth, Nero, `1734×1129`, **`99%` GPU busy**, `9.61–11.12 ms/f` GPU, **`2.24–2.49 ms/f`** pure CPU encode, **`0`** stutters >50 ms steady, `0.00 ms` GPU waits, `6.40 GB` RAM / `2.27 GB` graphics, `thermal = 0`) · **`117.2–119.8 fps`** menu (`p99 10.5 ms`, `0.49 ms/f` encode) | **Playable** *(99% GPU-saturated at `HIGHEST` + `16× AF`, crisp visuals, `0` GPU errors)* |
| **Grim Dawn** (`219990`) | Crate Engine (D3D11 `/x64` & D3D9 `/d3d9`) | Auto sibling-DLL D3D11 detection, auto `/x64` flag on root `Grim Dawn.exe` (prevents `x64/` CWD crash `0xc0000005`), `options.txt` multithreading (`maxResourceThreads=4`, `tripleBuffer=true`, High/Ultra preserved); **D3D9** runs directly on native **`mtld3d.so` Metal 4** (`-dxm-api=dx9 /d3d9`) | **D3D11:** **`118.3 fps`** (`3,549` frames/30 s, **`0`** stutters >50 ms steady, `4.32–4.84 ms/f` GPU at `51–57%` busy, `975 MB` RAM / `0 MB` compressed) · **D3D9 (`mtld3d` Metal 4):** locked **`120.0 fps`** at **`173k draws/s`** (`1,443 draws/f`), CPU **`-11.6%`** (`118.1% → 104.4%`, `-1.0 ms` CPU/f), `1.12–1.20 GB` RAM / `0 MB` compressed | **Playable** *(near-locked 120 fps on both D3D11 & D3D9 Metal 4, `0` GPU errors)* |
| **Control Ultimate Edition** (`870780`) | Northlight Engine (D3D11, `-dxm-api=dx11`) | Auto-bypass `Control.exe` → `Control_DX11.exe`, device-level global `MTLResidencySet` with GPU-timeline deferred eviction (`cb_res_commits` `~32/f → 1.00/f` drawable-only, `-97%`), `MTLStageFragment` `visibility_buffer` (TBDR vertex/tiling overlap), lazy `256 KB` bump + `8` warm slots (`28 MB → 768 KB` startup) | **`50.7 fps`** (`1,521` frames/30 s, **`+12.9%`** vs `44.9 fps` baseline; **`19.48 ms/f`** GPU vs `22.08 ms/f` **`-11.8%`**, **`99%` GPU busy**, `winemetal_metal4` commit `60.5–74.9 µs/cb` / `~1.0 ms/f`, `0.00 ms` GPU waits, `0` shaders compiled) at `1728×1117` FBC Lobby SDR | **Playable** *(fastest raw FPS on M1 Pro; clean visuals, `0` GPU errors)* |

- **Batman: Arkham Knight (`208650`):**
  - **Built-In Benchmark (M1 Pro, `1728×1117` Fullscreen, Max Settings + Enhanced Rain & Enhanced Light Shafts On, V-Sync Off, `MaxFPS 90`):** On an idle system with warm shader cache (`0` shaders compiled / `2,353` cached, `110.2 ms` total pipeline wait, `0.00 ms` GPU waits), `d3d11-d3d10` Metal 4 achieved **`57.11 fps` avg / `35.71 fps` min / `90.43 fps` max** (`17.0 ms` median, `33.5 ms` 99% frame time, only `13` frames >50 ms over 90 s, `19.40 ms` peak GPU/frame at `93–95%` GPU busy, `7,478 MB` peak RAM / `2,182 MB` graphics, `thermal = 0`, `0` GPU errors) — up **`+32.2%` avg / `+58.4%` min** over the earlier busy-system Metal 4 run (`43.20` avg / `22.54` min) and ahead of Metal 3 (`42.59` avg / `18.69` min).
  - **NVIDIA GameWorks Note:** The two D3D11 GameWorks effects (**Enhanced Rain** and **Enhanced Light Shafts** via `GFSDK_GodraysLib.x64.dll`) run cleanly at full speed on Metal 4; **Interactive Smoke/Fog** and **Interactive Paper Debris** require NVIDIA GPU PhysX/CUDA and remain Off on Apple Silicon.
- **Devil May Cry 5 (`601150`):**
  - **Auto-Routing & D3D11 Metal 4 Tuning (`tools/steam-tool/run`, `winemetal_metal4.m`, `winemetal_unix.c`):** Automatically routes `601150` to `d3d11-d3d10` Metal 4 and ensures `TargetPlatform=DirectX11` + `UseOptimizeShader=Enable` in `dmc5config.ini` while keeping every visual option at `HIGHEST` + `Anisotropic16`. Caching `gpuAddress`/`gpuResourceID`, expanding `D3D11_M4_SEEN_CAP` (`128 → 512`), adding per-encoder state shadow caches + lockless `hz_active` hazard fast paths, enabling triple buffering (`maximumDrawableCount = 3`), and syncing Wine `0027`–`0029` into `runtime-stock` cut menu CPU `-16 to -24%`, `wineserver` `-48%`, RAM `-453 MB`, `p99` `18.5 → 10.5 ms`, and pure encode `0.66 → 0.49 ms/f`.
  - **Live 3D Gameplay (M1 Pro, `1734×1129`, Prologue — Qliphoth, Nero, `HIGHEST` + `16× AF`):** Sustained **`88.8–103.1 fps`** (`3,094` frames/30 s steady, **`0`** stutters >50 ms, **`99%` GPU busy** at `9.61–11.12 ms/f`, only **`2.24–2.49 ms/f`** pure CPU encode, `0.00 ms` GPU waits/commit, `wineserver` `4.4%` CPU, `6,395 MB` RAM / `2,273 MB` graphics, `thermal = 0`, `0` GPU errors, zero visual artifacts).
  - **Recommended API: DX11 (default)** — delivers **~1.6× higher FPS** and **~2 GB lower RAM** than DX12 (`-dxm-api=dx12`, `56.3–60.6 fps`, `4.20 GB` Metal / `8.27 GB` App) at identical `HIGHEST` quality.
- **Grim Dawn (`219990`):**
  - **Auto-Launch Fix & D3D11 Metal 4 (`tools/steam-tool/run`):** Fixed sibling `*direct3d*.dll` detection (`api=dx11`), auto-appends `/x64` onto root `Grim Dawn.exe` (preventing the `x64/Grim Dawn.exe` CWD crash `0xc0000005` missing `database/`), and sets `forceSingleProcessorMode=false`, `maxResourceThreads=4`, and `tripleBuffer=true` in `options.txt` while preserving `High`/`Ultra` settings. Runs at **`118.3 fps`** (`3,549` frames/30 s, `0` stutters >50 ms steady, `4.32–4.84 ms/f` GPU, `975 MB` RAM / `0 MB` compressed).
  - **Direct3D 9 → Metal 4 (`mtld3d.so`, `-dxm-api=dx9 /d3d9`):** With our Metal 4 `mtl4_bridge.m` optimizations (`patches/mtld3d-v0.18.0-metal4.patch`: lockless `512`-entry per-CB resource metadata table, state shadow & 16-slot sampler caches, batched `local_draws`, `hz_active` hazard fast path, `commitPending:` pruning), Grim Dawn DX9 locks at **`120.0 fps`** while pushing **`173k draws/s`** (`1,443 draws/f`) and cutting CPU load **`-11.6%`** (`118.1% → 104.4%`, `-1.0 ms` CPU/frame, `0 MB` compressed RAM, `0` GPU errors).
- **Control Ultimate Edition (`870780`) — Direct3D 11 (`-dxm-api=dx11`):**
  - **D3D11 → Metal 4 Optimizations (`winemetal_metal4.m`):** Adding a device-level global `MTLResidencySet` with GPU-timeline deferred eviction cut per-CB residency commits **`-97%`** (`~32/f → 1.00/f` drawable-only, `394k–638k` skips/5 s, `winemetal_metal4` commit `~192–230 → 60.5–74.9 µs/cb` / `~1.0 ms/f`), narrowing `visibility_buffer` to `MTLStageFragment` unlocked Apple TBDR Vertex/Tiling overlap across occlusion-queried passes (**`-2.60 ms/f` GPU**), and lazy `256 KB` bump + `8` warm slots + `slot->cb` reuse cut startup bump allocations `28 MB → 768 KB` (`slots_new=0`, `bump_kb=0` steady-state).
  - **DX11 vs DX12 Choice (`1728×1117` FBC Lobby):** Live 3D gameplay jumped from `44.9 fps` (`22.08 ms/f` GPU) to **`50.7 fps`** (`1,521` frames/30 s, **`+12.9%`**, `19.48 ms/f` GPU at `99%` busy, `0.00 ms` GPU waits, `0` GPU errors). Use **`-dxm-api=dx11`** when you want the highest raw FPS (`~50+ fps` SDR); keep default **DX12** (`40.5–46.0 fps`) when you want **MetalFX Native AA / DLSS** upscaling and **HDR scRGB**.

### `d3d11-d3d10` Micro-Benchmark (`m4_d3d11`, 2000 draws/frame, `MTL_DEBUG_LAYER=1`)

| Backend Mode | CPU Encode + Commit / Frame | Wall Time / Frame | Stage-Scoped Barriers / `MTLStageAll` |
|---|---|---|---|
| **Metal 4 (`TESSERA_D3D11_METAL4=1`, default)** | **`1.079 ms`** (`~4.2×` faster) | **`2.398 ms`** | `266` stage-scoped / **`0`** `MTLStageAll` (`14` Metal 4 PSOs) |
| **Metal 3 (`TESSERA_D3D11_METAL4=0`, `-dxm-d3d11-metal3`)** | `4.577 ms` | `5.951 ms` | Metal 3 implicit tracking |

<details>
<summary><b>📸 Visual Comparisons & GPU Frame-Time Breakdown (click to expand)</b></summary>

### `DXM-SR Next` (`V2 DeepReuse 1:2`) vs Raw MetalFX — *Expedition 33* (`1728×1120`)
`+75%` sharper detail and `-15%` lower grain at `0.95–0.97 ms` GPU cost (`~1.31×` faster than `v5`).
![MetalFX Raw vs DXM-SR Next V2 DeepReuse 1:2](docs/img/cmp_sr_next_vs_metalfx.png)

### `DXM-SR Next` (`V2.2 Decoupled` + Reactive Mask) vs Raw MetalFX — *Cyberpunk 2077* (`1728×1117`, DLSS Quality)
`-28.6%` lower flat grain, smoother 45° diagonal wire mesh/chevrons, zero ghosting, zero color shift.
![MetalFX Raw vs DXM-SR Next V2.2 (Cyberpunk 2077)](docs/img/cmp_cp2077_v22_vs_metalfx.png)

### Legacy Progression: Raw MetalFX vs `v4` vs `v5` (2× crops, *Expedition 33*)
Held-out PSNR vs native: MetalFX `31.73 dB`, `v4` `+2.94 dB`, `v5` **`+6.06 dB`**.
![MetalFX vs v4 vs v5, flowers](docs/img/cmp_sr_v5_flowers.jpg)
![MetalFX vs v4 vs v5, railing](docs/img/cmp_sr_v5_rail.jpg)

### Upscaling Overview (`1728×1117`) & ANR Network Scale (`-dxm-anr-scale`, 3×)
Generated frames left to right: full size `77.6 shown / 25.9 real` · **`0.8` (default) `83.2 / 27.7`** · `2/3` `87.9 / 29.3`.
![Upscaling comparison](docs/img/cmp_upscale.jpg)
![ANR network size](docs/img/cmp_anr_scale.jpg)

### Nanite on Apple7 (M1): Fallback Meshes vs 64-Bit Atomic Emulation
![Nanite comparison](docs/img/cmp_nanite.jpg)
![Expedition 33 emulated Nanite](docs/img/e33_nanite_emulated.png)

### Global Illumination, Virtual Shadow Maps, UE4 GS Shadows & Linux Engine EAC
![GI comparison](docs/img/cmp_gi.jpg)
![Shadows comparison](docs/img/cmp_shadows.jpg)
![Lies of P GS shadows](docs/img/lies_of_p_gs_shadows.png)
![ELDEN RING Linux engine EAC title screen](docs/img/eldenring_linux_engine_title.jpg)

### Per-Frame GPU Pass Breakdown (*Expedition 33*, M1 Pro)
![GPU time per frame](docs/img/gpu_time.svg)

</details>

---

## 5. Quick Start and Build

### Install for Players (One Click)

1. Install **Steam for Mac** and sign in once.
2. Place the runtime archive (`tessera-runtime-*.tar.xz`, built with `tools/package.sh`) next to **`Install Tessera.command`** and double-click it (or run `tools/install.sh --runtime <archive>`).
3. Restart Steam. Windows games default to **`Tessera-macos`** (or choose it per game under **Properties → Compatibility**).

The installer stores everything cleanly under its root (`~/Library/Application Support/Tessera`, or `~/projects/protium-release` on a developer Mac):

| Directory in Root | Contents |
|---|---|
| `runtime-d3d12mtl` | Wine 11 (`ARM64EC + FEX`) with our `d3d12.dll`/`dxgi.dll`/`d3d12.so`, `d3d11-d3d10` `winemetal.so`, NGX/NVAPI/AGS shims, and 42 DualSense/Wine patches |
| `runtime-stock` | APFS clone (zero extra space) with stock `d3d12.dll`/`dxgi.dll` + our `d3d11-d3d10` Metal 4 `winemetal.so`, KosmicKrisp (Vulkan), and `wined3d` |
| `steamplay` | Bundled Steam Play launcher (`third_party/protium-steamplay`, GPL-3) |
| `python` | Standalone `arm64` Python for `detect_api.py` and `apple_hw.py` |
| `compatdata/<appid>` | Per-game Wine prefix (saves & settings) |

Steam Play is enabled via [NotProton](https://github.com/NotProtonNot/NotProton)'s Steam hook (GPL-3; no CrossOver license required). With `--no-notproton` (or if the hook isn't installed within 10 min), the installer falls back to Steam's `@sSteamCmdForcePlatformType linux` switch and pins `steam.cfg` (`--allow-steam-updates` reverts that).

**Uninstall:** Double-click **`Uninstall Tessera.command`** (or run `tools/uninstall.sh`). Restores Steam and removes the tools/runtime while preserving game prefixes & saves (`--all` deletes everything after prompting).

### Build from Source (Developers)

**Prerequisites:**
- **Mac & OS:** Apple Silicon (`M1` or newer), **macOS 26+** (developed on `macOS 27.3`), Xcode Command Line Tools, CMake, Ninja, Python 3.
- **[Apple Metal Shader Converter](https://developer.apple.com/metal/shader-converter/):** `/usr/local/lib/libmetalirconverter.dylib` and `/usr/local/include/metal_irconverter`.
- **[llvm-mingw](https://github.com/mstorsjo/llvm-mingw)** (`20261020` `ucrt` `macos-universal`) & an `ARM64EC` Wine import-lib tree (`winecrt0`, `ntdll`).
- **Base signed Wine runtime:** an existing `runtime-d3d12mtl` or `Protium.app` (`PROTIUM_APP=<Protium.app>`, Protium 0.7.0) providing Apple's `cross-architecture-support` entitlement for FEX hardware TSO.
- *(Optional)* External `ANR FG-V.B20` weights at `<root>/anr_runtime_v20` for neural `2x/3x` Frame Generation (auto-detected).

```bash
# 1. Fetch pinned DirectX-Headers and DirectXShaderCompiler sources
tools/fetch_deps.sh

# 2. Build DXC + macOS-ported dxilconv once (~4 min)
git -C third_party/dxc-src apply ../../patches/dxc-dxilconv-macos.patch
cmake -S third_party/dxc-src -B build/dxc -G Ninja \
  -C third_party/dxc-src/cmake/caches/PredefinedParams.cmake -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DENABLE_SPIRV_CODEGEN=OFF -DHLSL_INCLUDE_TESTS=OFF \
  -DLLVM_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_TESTS=OFF -DHLSL_BUILD_DXILCONV=ON
ninja -C build/dxc dxc dxcompiler dxilconv

# 3. Build & verify native Metal 4 libraries (53 validation runs: D3D12 + d3d11-d3d10 Metal 4 & Metal 3)
make -j8 && make test

# 4. Build & install hybrid x86-64/ARM64X DLLs, NGX/NVAPI/AGS shims, d3d12.so & d3d11-d3d10 winemetal.so,
#    stage Apple CrossArchitecture (if GPTK 4.0 DMG is present), and run x86-64 tests (EMU=auto|crossarch|fex)
make -f x64.mk -j8 install && make -f x64.mk test

# 5. (Optional) Stage CrossArchitecture from a custom GPTK 4.0 DMG path & rebuild the 48 Wine/DualSense patches
tools/install_crossarch.sh --dmg "/path/to/Evaluation environment for Windows games 4.0.dmg"
tools/build_wine_patches.sh

# 6. Install into Steam or package the runtime for other Macs
tools/install_steam_tool.sh    # developer fast install (or tools/install.sh for full standalone setup)
tools/package.sh
```

> [!TIP]
> Run `tools/update_upstream.sh --check` to check new upstream pins (Protium launcher, DirectX-Headers, DXC). Without `--check`, it bumps pins, rebuilds, runs both test suites, and commits only if everything passes.

---

## 6. Controls and Launch Flags

### Live In-Game Hotkeys

| Shortcut | Action |
|---|---|
| **`Option + G`** or **`F9`** | Toggles Frame Generation live between **`ANR 2x` ↔ `ANR 3x`** (with top-left Metal OSD badge) whenever Frame Generation is enabled in-game (or `-dxm-fg`). Persists per game across launches. |

### Steam Launch Options (`%command% -dxm-…`)

Steam on macOS blocks `VAR=val %command%` ("OS Error 260"). Place `-dxm-…` flags **after** `%command%` (or save defaults in `~/Library/Application Support/Steam/compatibilitytools.d/tessera-macos/d3d12-metal.conf`).

#### Graphics API, D3D11/D3D10 & Engine

| Flag | Effect |
|---|---|
| *(empty)* | **Defaults:** auto API routing, **Apple `CrossArchitecture` (`rosetta_xtajit`)** + **in-JIT `x86-64` D3D12 frontend (`d3d12x64.dll`)** on macOS 26/27+ (auto-fallback to `FEX`), `d3d11-d3d10` Metal 4, **`DXM-SR V4.2 TNR`** (`NEXT=3` + Auto Bayer De-Dither), **Apple Low Latency (`DXM-LL`)** (tracks in-game NVIDIA Reflex `Off`/`On`/`On+Boost`, auto-`On` otherwise), `DXM-FG` `2x` (when in-game FG is on), emulated Nanite, VSM, game's own GI, P-core QoS, Direct Display Capture, HDR10 EDR, auto proxy-DLL mods, DualSense BT wired emulation. |
| `-dxm-emu=crossarch\|fex\|auto` (`-dxm-crossarch` / `-dxm-fex`) | Selects the ARM64EC `x86-64` translator: Apple **`CrossArchitecture`** (`libcrossarchitecture.dll`, default when staged) or **`FEX`** (`libarm64ecfex.dll`; 32-bit WoW64 always stays on `libwow64fex.dll`). `-dxm-crossarch-safe` enables `CROSSARCH_XTAJIT_SAFE_MODE=1`. |
| `-dxm-x64-frontend` / `-dxm-no-x64-frontend` | Enables (default) or disables the in-JIT `x86-64` D3D12 recording frontend (`d3d12x64.dll`, `D3D12MTL_X64_FRONTEND=1\|0`). |
| `-dxm-api=dx12\|dx11\|vulkan\|dx9\|dx8\|auto` | Forces a specific graphics path (`auto` clears any remembered 30 s crash fallback). |
| `-dxm-dx11` | Runs on our **`d3d11-d3d10`** (`Direct3D 11 / 10 → Metal 4`) path instead of D3D12. |
| `-dxm-d3d11-metal3` / `-dxm-d3d11-metal4` | For D3D11/D3D10 games: falls back to Metal 3 (`TESSERA_D3D11_METAL4=0`) / forces Metal 4 (`TESSERA_D3D11_METAL4=1`, default). |
| `-dxm-mtld3d` / `-dxm-no-mtld3d` | Routes 64/32-bit D3D9 & 32-bit D3D8 directly to Metal 4 via `mtld3d.so` (default on) / falls back to WineD3D-Vulkan or OpenGL. |
| `-dxm-mtld3d-metal3` / `-dxm-mtld3d-metal4` | For D3D9/D3D8 `mtld3d`: falls back to Metal 3 (`TESSERA_MTLD3D_METAL4=0`) / forces Metal 4 (`TESSERA_MTLD3D_METAL4=1`, default). |
| `-dxm-rt` / `-dxm-no-rt` | Opt-in DXR 1.1 inline RayQuery (`D3D12MTL_RAYTRACING=1`; default off). |
| `-dxm-linux` / `-dxm-no-linux` | Runs on the experimental Linux engine (for games with Linux Easy Anti-Cheat) / usual Wine path (default). |
| `-dxm-malloc-compact` / `-dxm-no-malloc-compact` | Sets `MallocSpaceEfficient=1` so macOS ARM64 XZone Malloc does not collide with large fixed-base / Denuvo x64 executables such as *Stellar Blade* (default `auto`). |
| `-dxm-control-launcher` | Keeps *Control*'s `.NET` DX11/DX12 chooser instead of auto-bypassing directly to `Control_DX12.exe` / `Control_DX11.exe`. |

#### Upscaling (`DXM-SR Next`) & Frame Generation (`ANR`)

| Flag | Effect |
|---|---|
| `-dxm-dlss` / `-dxm-no-dlss` | Enables (default for games shipping `nvngx_dlss.dll`) / disables our `nvngx.dll` DLSS → MetalFX + `DXM-SR Next` + ANR FG hook. Native FSR and XeSS DLLs are never hooked. |
| `-dxm-no-nvapi` | Leaves out `nvapi64.dll` (Streamline DLSS FG / Reflex) while keeping DLSS SR. |
| `-dxm-sr-next=3\|2\|1\|0` | Selects `DXM-SR` model: `3` = `MetalFX + V4.2 TNR + Auto Bayer De-Dither` (default), `2` = V4.2 Exact, `1` = `MS2L-C8`, `0` = legacy `v5` (same as `-dxm-sr-v5`). |
| `-dxm-sr-temporal=<0..0.85>` | Sets V2 temporal accumulation blend weight (default `0.65`). |
| `-dxm-no-sr` / `-dxm-sr-crisp=N` / `-dxm-no-nn` | Disables `DXM-SR` (raw MetalFX) / sets detail gain (`0.5`) / `v4` analytical only (no CNN). |
| `-dxm-anr-fg=2x\|3x` / `-dxm-no-anr-fg` | Starts ANR FG in `2x` or `3x` / bypasses ANR (`1x` native). |
| `-dxm-anr-scale=<0.25..1>` | ANR network resolution fraction (default `0.8`; `1` = full resolution, sharpest). |
| `-dxm-fg` | Enables ANR `2x/3x` FG for games without DLSS FG (e.g., *ELDEN RING*) using frame-to-frame optical flow + static-HUD preservation. |
| `-dxm-upscale` / `-dxm-aa[=0..1]` | Spatial MetalFX + `DXM-SR` upscale for games without an upscaler (set lower in-game res) / optional FXAA 3.11 pre-pass. |

#### Display, Presentation & HUD

| Flag | Effect |
|---|---|
| `-dxm-hud` / `-dxm-no-hud` | Minimal Metal HUD: API (`D3D12`/`D3D11`/`Vulkan`/`D3D9`/`D3D8`), `CPU % + W`, `GPU % + W`, plus conditional `DXM-SR` (input res), `DXM-FG` (`2x`/`3x`), `DXM-LL` (`On`/`Boost` + ms), and `HDR` (only when active). |
| `-dxm-hud-opt` / `-dxm-hud-full` | Full optimization Metal HUD (`D3D12MTL_HUD_DETAIL=1`): adds shader tasks, FEX, CPU/GPU `MHz`, passes/render/barriers, draws/dispatches, `Submit CPU ms/f`, `1% Low`, `VRAM/Lib` memory, upscale `in -> out`, FG `Base -> Output fps`, `DXM-LL` (`Off`/`On`/`Boost` + total/GPU ms), EDR headroom, and `Thermal / Power`. |
| `-dxm-no-hdr` | Forces SDR sRGB output even on XDR displays (also restores stock AMD AGS DLL). |
| `-dxm-retina` | Exposes native 2× Retina resolutions (e.g., `3456×2234`) to the game. |
| `-dxm-low-latency[=on\|boost\|off]` / `-dxm-no-low-latency` | Forces **Apple Low Latency (`DXM-LL`)** mode (`D3D12MTL_LOW_LATENCY=1\|2\|0`). By default follows in-game **NVIDIA Reflex (`Off` / `On` / `On + Boost`)** live (auto-`On` for games without Reflex). |
| `-dxm-allow-tearing` | Follows the game's VSync off (display-synced by default). |
| `-dxm-no-capture` | Keeps fullscreen windows composited by WindowServer instead of Direct-to-Display capture. |

#### Unreal Engine 5 Tuning

| Flag | Effect |
|---|---|
| `-dxm-no-nanite` / `-dxm-nanite` | Disables / enables UE5 Nanite (default on; emulated 64-bit atomics on M1/M2). |
| `-dxm-nanite-edge=N` | Sets `r.Nanite.MaxPixelsPerEdge` (default `2` on M1; `1` = UE default). |
| `-dxm-fast-shadows` / `-dxm-no-fast-shadows` | Cascaded Shadow Maps (`CSM`) / Virtual Shadow Maps (`VSM`, default). |
| `-dxm-gi=game` / `-dxm-lumen` / `-dxm-no-lumen` | Game's own GI (default) / lightweight Lumen / SSGI + SSR. |
| `-dxm-foliage=<0..1>` | Overrides UE5 grass/foliage density scale (default `0.75` on M1). |
| `-dxm-no-sharpen` / `-dxm-sharpen=N` | Overrides `r.Tonemapper.Sharpen` (`0` with `DXM-SR`, `0.5` without). |
| `-dxm-skincache` / `-dxm-transient` | Re-enables UE5 GPU skin cache / UE transient `MTLHeap` aliasing. |
| `-dxm-cvar:NAME=value` | Injects any Unreal console variable into `Engine.ini` on every launch. |

#### Controllers (DualSense), Input, Mods & Hardware Identity

| Flag | Effect |
|---|---|
| `-dxm-pad-raw` / `-dxm-pad-xinput` | Raw Sony HID (PS prompts + haptics; auto for games mentioning DualSense) / XInput Xbox mapping. |
| `-dxm-pad-bt-wired` / `-dxm-pad-no-bt-wired` | Exposes Bluetooth DualSense/Edge as wired USB with 3 kHz haptics (default on). |
| `-dxm-pad-ds4` / `-dxm-pad-edge-as-ds` | Spoofs DualSense as USB DualShock 4 (older `libScePad` games) / Edge as standard DualSense. |
| `-dxm-pad-haptics-gain=<1..4>` / `-dxm-rumble-haptics` | Haptics gain multiplier / plays motor rumble on Bluetooth haptic actuators (65/160 Hz). |
| `-dxm-trigger-l2=<fx>` / `-dxm-trigger-r2=<fx>` | Adaptive trigger presets: `resist`, `weapon`, `slope`, `vibrate`, `rumble`, `recoil`. |
| `-dxm-rumble=N` | Rumble curve `out = in^N` (default `0.6`; `1` = linear). |
| `-dxm-no-mouselook` | Disables Recall raw `GCMouse` mouselook (reverts to Wine pointer warping). |
| `-dxm-dll=<name>=n,b` / `-dxm-no-mods` | Adds a repeatable Wine DLL override / disables automatic proxy-DLL mod detection. |
| `-dxm-gpu-name=…` / `-dxm-cpu-name=…` / `-dxm-no-hw-id` | Overrides reported GPU/CPU names (and `-dxm-device-id`, `-dxm-cpu-mhz`) / disables Apple Silicon HW ID. |
| `-dxm-vendor-amd` / `-dxm-tcp-noopt` | Reports AMD vendor (`0x1002`) / enables macOS `TCP_NOOPT` (Red Dead Online). |

#### Profiling & Debugging

| Flag | Effect |
|---|---|
| `-dxm-profile` / `-dxm-profile-ms=<ms>` | Logs GPU utilization every `2 s` and submits slower than `<ms>` with shader names. |
| `-dxm-no-shader-cache` / `-dxm-skip=<names>` | Recompiles all shaders / skips passes matching shader entry names. |
| `-dxm-no-fsync` / `-dxm-fsync-stats[=s]` | Disables Wine `fsync`/`dxmsync` / logs thread wake statistics every `s` seconds. |
| `-dxm-fps=<N>` / `-dxm-bg-fps=<N>` / `-dxm-chill` | Unified tearing-safe FPS limiter (`mach_wait_until`) / background FPS cap (default 15) / 40 fps eco preset. |
| `-dxm-power=<eco\|balanced\|perf\|auto>` / `-dxm-battery-hdr=<cap\|sdr\|off>` | Battery/thermal power profile / mini-LED EDR cap on battery (default `cap` ~1.85×). |
| `-dxm-af=<1..16>` / `-dxm-lod-bias=<N>` / `-dxm-lossy-rt` | Driver-level anisotropic filtering override (D3D12 & D3D11) / LOD clamp bias / opt-in lossy RT compression (M2+/Apple8+ only). |
| `-dxm-gamma`/`-contrast`/`-vibrance=<N>`, `-dxm-colorblind=<mode>`, `-dxm-lut=<file.cube>` | Zero-pass fused color grading, LMS Daltonization (`protan`/`deutan`/`tritan`), and 33³ 3D `.cube` LUT (`-dxm-no-dither` disables TPDF dither). |
| `-dxm-scale-mode=<fit\|fill\|integer\|stretch>` / `-dxm-stream-safe` | Aspect-preserving / pixel-perfect integer scaling / disables display capture for OBS/Moonlight/Sunshine (also auto-detected). |
| `-dxm-ime-abc` / `-dxm-no-ime-abc` / `-dxm-dx9` | Auto-switches Vietnamese/CJK IME to ABC in-game (default on) / routes DX9 via WineD3D-Vulkan Metal 4. |
| `-dxm-audio-quality`, `-dxm-no-bt-hfp`, `-dxm-audio-downmix`, `-dxm-net-qos` | Controls CoreAudio Mastering SRC + limiter, BT HFP mic guard, BS.775 stereo downmix, and `SO_NET_SERVICE_TYPE` socket QoS (all default on; `-dxm-no-*` disables). |
| `-dxm-cache-max-gb=<N>` | Automatically trims shader/PSO caches LRU after exit via `tools/cache_gc.py` (default `4` GB; `0` disables). |
| `-dxm-env:KEY=VALUE` | Passes any `D3D12MTL_*`, `D3D12METAL_*`, `TESSERA_*`, `FSR4_*`, `MTL_*`, `WINE_*`, `WINEBUS_*`, `FEX_*`, `CROSSARCH_*`, or `XTAJIT_*` variable. |
| `-dxm-print` | Dry-run: writes resolved launch environment to `logs/steam-tool.log` without starting the game. |

<details>
<summary><b>🔧 Developer & Profiling Environment Variables (click to expand)</b></summary>

| Variable | Purpose |
|---|---|
| `D3D12MTL_PASS_PROFILE=1` | Per-encoder Metal 4 GPU timestamp profiler (logs top 25 passes every `5 s`). |
| `D3D12MTL_LIVE_FILE=<path>` | Hot-reloads `NAME=value` pairs twice per second for single-session A/B benchmarking. |
| `D3D12MTL_TRACE_FILE=<path>` / `D3D12MTL_TRACE=<s>` | Records submit/commit/GPU/fence timelines for GPU idle-gap analysis. |
| `D3D12MTL_MFX_NEXT=3\|2\|1\|0` / `D3D12MTL_MFX_SR=0` | Live switch between `DXM-SR` modes (`3` = `V4.2 TNR` default, `2` = V4.2 Exact, `1` = `MS2L-C8`, `0` = `v5`) or raw MetalFX. |
| `D3D12MTL_SR_DEDITH=1\|0` / `D3D12MTL_SR_V2_DR=0\|1` | Live toggle for `DXM-SR V4.2` render-res `2×2` Auto Bayer De-Dither pre-pass (default `1`) / opt-in `DeepReuse 1:2` context reuse (default `0`). |
| `D3D12MTL_LOW_LATENCY=-1\|0\|1\|2` | Live override for **Apple Low Latency (`DXM-LL`)**: `-1` = follow in-game NVIDIA Reflex (auto-`On` without Reflex), `0` = Off, `1` = On, `2` = On + Boost. |
| `D3D12MTL_LL_BOOST_NOSYNC=1\|0` / `D3D12MTL_LL_EARLY_KICK=1\|0` | Live toggles for **Boost** VSync-OFF immediate scanout (default `1`) and **Early-Kick OpenBatch** mid-frame GPU kickoff (`1.0 ms` / `4` submits / `20` encoders, default `1`). |
| `TESSERA_D3D11_METAL4=1\|0` / `TESSERA_D3D11_PROFILE=1` / `TESSERA_D3D11_SHOT_DIR=<dir>` / `TESSERA_D3D11_AIRCONV_PATH=<path>` | Toggle Metal 4 vs Metal 3 inside `d3d11-d3d10` (`winemetal.so`) / log 5 s Metal 4 CB & residency telemetry / touch `<dir>/shot` for GPU-readback PPM screenshots / custom `SM50*` library path. |
| `D3D12MTL_QOS=0` / `D3D12MTL_PCORE_QOS=0` | Disables Tier-1/Tier-2 P-core QoS thread steering. |
| `D3D12MTL_SCREENSHOT_DIR=<dir>` | Touch `<dir>/shot` to dump full-resolution `PPM` frames (real + ANR generated phases). |
| `D3D12MTL_PEEK_DIR=<dir>` | Dumps per-render-pass intermediate thumbnails to bisect rendering bugs. |
| `D3D12MTL_SKIP=<substr\|=exact>` | Skips draws/dispatches matching shader entry names to isolate visual/perf issues. |
| `D3D12MTL_NO_SHADER_CACHE=1` | Forces fresh DXIL → MSC shader conversion instead of reading `~/Library/Caches/d3d12mtl/msc`. |
| `D3D12MTL_TBDR_DONTCARE=1\|0` / `D3D12MTL_FINE_BARRIERS=1\|0` / `D3D12MTL_DXIL_OPT=1\|0` | Global Metal 4 DX12 core upgrades (all default `1`): cross-list TBDR `DontCare` + `BeginRenderPass`/`EndRenderPass` `DISCARD`, fine-grained stage-scoped queue barriers, and single-pass DXIL IR strength-reduction before MSC. |
| `D3D12MTL_X64_FRONTEND=1\|0` / `CROSSARCH_XTAJIT_SAFE_MODE=1` | Toggles in-JIT `x86-64` D3D12 frontend (`d3d12x64.dll`, default `1`; `0` falls back to `ARM64X` `d3d12.dll`) / disables `CrossArchitecture` fastpath & owned-function hooks for compatibility debugging. |

</details>

---

## 7. Repository Layout and Tests

```text
tessera-macos/
├── include/                    # d3d12mtl_abi.h (PE <-> Unix stream ABI) & d3d12mtl_metalfx.h (private GUIDs)
├── src/
│   ├── frontend/               # D3D12 frontend (in-JIT x86-64 d3d12x64.dll + ARM64X d3d12.dll bridge): COM devices, heaps, PSOs, 64 KB bump stream, swapchain hotkey
│   ├── dxgi/                   # ARM64X dxgi.dll: factory, adapter, BT.2020/SDR modes, NGX trust, crash info
│   ├── backend/                # Native macOS arm64 d3d12.so (Metal 4, modular):
│   │   ├── backend.mm          #   Stream replay, Enhanced Barriers, batched ExecuteIndirect, P-core QoS
│   │   ├── resources.mm        #   Heaps, buffers, textures, Tiled Resources Tier 4 (sparse), views, graveyard
│   │   ├── metalfx.mm          #   MTL4FXTemporalScaler, DXM-SR Next/v5/v4, MTL4FXTemporalDenoisedScaler, FXAA
│   │   ├── metalfx_cnn.inc     #   DXM-SR Next V2 DeepReuse / MS2L-C8 + v5/v4 Metal kernels (+ *_weights.inc)
│   │   ├── raytracing.mm       #   DXR 1.1 Inline RayQuery BLAS/TLAS descriptors & acceleration-structure graveyard
│   │   ├── shader.mm           #   Apple MSC root signatures, GS/Tess->Mesh pipelines, async PSOs, disk cache
│   │   ├── dxil_patch.cpp      #   DXC-based DXIL rewrites (Apple7 64-bit UMax emulation & typed-buffer offsets)
│   │   ├── present.mm          #   CAMetalLayer, HDR10 PQ->EDR shader, FG OSD, capture/Cmd+Tab guards, watchdog
│   │   ├── pacing.mm           #   Window/Space visibility, display sync, frame-latency pacing
│   │   ├── framegen.mm         #   ANR FG-V.B20 2x/3x orchestrator & async drawable presenter (+ anr_runtime.mm)
│   │   ├── hud.mm              #   MTLHUDService overlay + unprivileged pmgr/IOReport/AppleSMC MHz & W telemetry
│   │   └── nanite.mm, peek.mm  #   UE5 Nanite page-request filter & per-pass intermediate render-target debugger
│   ├── d3d11-d3d10/            # Native macOS arm64 winemetal.so (Direct3D 11 / 10 -> Metal 4)
│   │   ├── unix/               #   winemetal_metal4.{h,m} (MRC Metal 4 backend), winemetal_unix.c (Metal 3), cache.c
│   │   └── airconv_dlopen.c    #   Dynamic SM50* shader-converter forwarder -> winemetal.so.protium
│   ├── ngx_metalfx/            # Drop-in nvngx.dll -> MetalFX / DXM-SR Next / Ray Reconstruction / ANR FG
│   ├── nvapi/                  # Drop-in nvapi64.dll for NVIDIA Streamline / Reflex / DLSS 2x & 3x MFG
│   ├── ags_metal/              # Drop-in amd_ags_x64.dll (AGS 5.0.x HDR detection for ELDEN RING)
│   ├── wine/                   # Wine PE entry points & __wine_unix_call dispatch tables
│   └── linux_engine/           # Optional Linux engine bridge (guest d3d12.so + host FEX thunk plugin)
├── patches/                    # 16 DualSense patches, 24 Wine engine patches, Recall mouselook, DXC dxilconv port
├── tests/                      # 45+ native/Wine Metal 4 validation tests (m1..m4_*, m4_hairworks, m4_constdiv, m4_p2_checks, m4_d3d11.c)
├── tools/
│   ├── steam-tool/             # Modular Steam Play tool (run, ue_config.sh, pad_config.sh, mods_hw.sh, detect_api.py, apple_hw.py)
│   ├── linux-engine/           # Build & run scripts for the optional Linux EAC engine
│   ├── doctor.py, cache_gc.py  # Zero-sudo environment health checker & LRU/OS-build shader/PSO cache GC
│   └── *.sh                    # install.sh, uninstall.sh, package.sh, build_wine_patches.sh, update_upstream.sh
├── Makefile, d3d11.mk, wine.mk, x64.mk
└── docs/                       # HUONG-DAN.md (Vietnamese guide), NOTES.md (lab notebook), comparison captures
```

### Verification Suites

| Test Suite | Command | Coverage |
|---|---|---|
| **Native Metal 4 (All)** | `make -j8 && make test` | **54+** `MTL_DEBUG_LAYER=1` validation runs across **43+** programs: D3D12 runs (clears, bindless, `ExecuteIndirect`, GS/Tess/Mesh shaders, `m4_hairworks` combined `VS+HS+DS+GS+PS` + RGB32 typed buffers + `VS`/`GS` Stream Output, Apple7 64-bit atomics, Enhanced Barriers, Tiled Resources Tier 4, DXR 1.1 RayQuery, `MTL4FX` Denoiser, unaligned typed views, wave ops, heap aliasing, async PSOs, FP16, late-vertex fences) + `d3d11-d3d10` (`TESSERA_D3D11_METAL4=1` and `TESSERA_D3D11_METAL4=0`) + Vulkan `m4_vk_test`. |
| **D3D11/D3D10 Standalone** | `make -f d3d11.mk test` | `tests/m4_d3d11.c` exercising lifecycle, blit, compute, all 4 draw kinds, events, fences, `MTL4FX` spatial scaling, specialized pipelines, binary archives, tracked/untracked barriers, and 2000-draw micro-benchmark in both Metal 4 and Metal 3 modes. |
| **Wine x86-64 + FEX** | `make -f x64.mk test` | **15** production-path runs across **13** `x86-64` PE tests under FEX → `ARM64X` DLLs → `d3d12.so` (`MTL_DEBUG_LAYER=1`), including windowed swapchain, present watchdog stall recovery, spatial upscale, `m4_meshshader`, `m4_dualsrc`, `m4_nvapi`, and `m4_ngx`. |
| **Wine ARM64** | `make -f wine.mk test` | Native `aarch64` Windows PE suite under Wine. |
| **Linux Engine** *(optional)* | `tools/linux-engine/run.sh -t 120 -- <exe>` | Runs the x64 tests and EAC titles inside Linux Wine on `voile-lkd`/FEX presenting via `wsd`. |

---

## 8. Credits and License

Tessera-macos stands on the shoulders of extraordinary open-source and platform engineering across the Wine, Proton, macOS graphics, controller, and upscaling communities. Deepest gratitude to the authors and maintainers of:

- **Runtime, Wine & Emulation:** [Protium](https://github.com/0xLeathery/protium) (*Ethan Hurst*), [Valve Proton](https://github.com/ValveSoftware/Proton), [Wine](https://gitlab.winehq.org/wine/wine) & CrossOver `winemac.drv`, [FEX-Emu](https://github.com/FEX-Emu/FEX) (*Ryan Houdek* & team), [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (*Martin Storsjö*), [NotProton](https://github.com/NotProtonNot/NotProton) (GPL-3 Steam Play hook).
- **Graphics Translation & Inspiration:** [Mullion](https://github.com/dttdrv/mullion) (*`dttdrv`*), [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) (*Hans-Kristian Arntzen* & contributors), [DXVK](https://github.com/doitsujin/dxvk) (*Philip Rebohle*, *Joshua Ashton* & contributors), [MoltenVK](https://github.com/KhronosGroup/MoltenVK) (*Bill Hollings*), [apple-silicon-port-factory](https://github.com/mweinbach/apple-silicon-port-factory) (*`mweinbach`*), [wine-msync](https://github.com/marzent/wine-msync) (*`marzent`*).
- **Wine, Controller & Input Patches:** [MacGameFix](https://github.com/MathiasKowoll/MacGameFix) (*Mathias Kowoll*, LGPL-2.1+ — DualSense USB/BT haptics & adaptive triggers stack and ARM64 Wine engine fixes), [MetalSharp-Wine](https://github.com/metalsharp/MetalSharp-Wine) (LGPL-2.1+ — macOS Wine engine fixes), [Recall](https://github.com/AsherJN/recall) (*`AsherJN`*, Apache-2.0 — raw `GCMouse` mouselook).
- **Compilers, SDKs, Upscaling & Frame Generation:** [Apple Metal 4, MetalFX & Metal Shader Converter](https://developer.apple.com/metal/shader-converter/), [DirectXShaderCompiler (DXC)](https://github.com/microsoft/DirectXShaderCompiler) & [DirectX-Headers](https://github.com/microsoft/DirectX-Headers), [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), [fsr4-native-macos](https://github.com/UzenUPoZiTiV4ik/fsr4-native-macos) (*`UzenUPoZiTiV4ik`*), [OptiScaler](https://github.com/optiscaler/OptiScaler) (*`cdozdil`* & community), HelixSR & Epic Games UE macOS engineering.

### License

Tessera-macos is free software licensed under the **GNU Lesser General Public License v2.1 or later** ([LICENSE](LICENSE)).
Upstream components in the runtime and build tree (Protium, Wine, FEX-Emu, MacGameFix, MetalSharp-Wine, Recall, Microsoft DirectX-Headers / DXC, AMD FidelityFX headers, and Apple Metal Shader Converter) retain their respective licenses and copyrights. Game titles and diagnostic screenshots in `docs/` belong to their respective owners and are used strictly to document interoperability.
