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

[Architecture](#1-system-architecture) · [Core Subsystems](#2-core-subsystems) · [Benchmarks](#3-compatibility-and-benchmarks) · [Quick Start](#4-quick-start-and-build) · [Launch Flags](#5-controls-and-launch-flags) · [Layout & Tests](#6-repository-layout-and-tests)

🇻🇳 [Hướng dẫn tiếng Việt](docs/HUONG-DAN.md) · 📓 [Lab Notebook](docs/NOTES.md) · 🏛️ [Initial Architecture](ARCHITECTURE.md) · 🔌 [D3D11/D3D10 Layer](src/d3d11-d3d10/README.md) · 🩹 [Wine Patches](patches/README.md)

</div>

---

> [!IMPORTANT]
> **One standalone Steam Play tool — zero extra apps needed at play time.**
> `Install Tessera.command` installs Wine 11 (`ARM64EC + FEX` with hardware TSO & macOS `fsync`), the bundled Steam Play launcher, and our two native **Metal 4** backends (**`d3d12mtl`** for Direct3D 12 and **`d3d11-d3d10`** for Direct3D 11/10) — replacing `vkd3d-proton → Vulkan → MoltenVK` and legacy Metal 3 translation layers. `Uninstall Tessera.command` cleanly removes it while keeping your saves. Built on [Protium](https://github.com/0xLeathery/protium). Experimental research project; not affiliated with Apple, Microsoft, AMD, NVIDIA, Valve, or Epic Games.

## At a Glance: Unified API Auto-Routing

Select **`Tessera-macos (D3D12 / D3D11 / Vulkan -> Metal)`** once in Steam. At launch, [`detect_api.py`](tools/steam-tool/detect_api.py) inspects the game's PE imports and dynamically loaded DLLs and picks the optimal path automatically:

| API | Backend | Highlights |
|---|---|---|
| **D3D12** | `d3d12mtl` → **Metal 4** | Agility 619, DXR 1.1, MetalFX / DXM-SR & DXM-FG 2x/3x, HDR10 |
| **D3D11 / 10** | `d3d11-d3d10` → **Metal 4** | Native `MTL4CommandQueue` + MetalFX (`-dxm-d3d11-metal3` fallback) |
| **Vulkan** | `KosmicKrisp` + `VK_LAYER_TESSERA` | Metal 4 post-chain (DXM-SR, DXM-FG, HDR10) |
| **D3D9 / 8** | `mtld3d` → **Metal 4** | Direct 32/64-bit Metal 4 (`-dxm-mtld3d-metal3` / WineD3D fallback) |

- **Override or auto-recover:** pass `-dxm-api=dx12|dx11|vulkan|dx9|dx8|auto` (or `-dxm-dx11`) to force a path. If a D3D12 launch crashes within `30 s`, the next launch automatically falls back to D3D11 (`<prefix>/tessera-api`).
- **Apple Silicon scaling:** detects GPU families from **Apple7 (M1)** through **Apple12**; 64-bit texture atomics are automatically emulated below Apple9 (`M1`/`M2`) and native from `M3+`. Developed and measured on **MacBook Pro 16" M1 Pro (16-core GPU, 16 GB RAM, macOS 26/27+)**.

---

## 1. System Architecture

Tessera-macos splits work cleanly across Wine's PE/Unix boundary: `x86-64` Windows games run under Apple's **`CrossArchitecture` (`rosetta_xtajit`)** ARM64EC translator by default on macOS 26/27+ (with one-flag `-dxm-fex` toggle/fallback to **FEX**, while 32-bit WoW64 stays on `libwow64fex.dll`). High-frequency Direct3D 12 & SwapChain COM calls execute directly inside our **in-JIT `x86-64` recording frontend (`d3d12x64.dll`)** at `~1.9–2.6 ns/call` (`0` `x86-64 ↔ ARM64EC` boundary crossings while recording), crossing through the `ARM64X` `d3d12.dll` bridge into macOS `arm64` Metal 4 unix libraries (`d3d12.so` and `winemetal.so`) only at submission boundaries (`~10` calls/frame).

<p align="center">
  <img src="docs/img/architecture.svg" alt="Tessera-macos System Architecture" width="780">
</p>

<p align="center">
  <img src="docs/img/pipelines.svg" alt="Frame Execution, DXM-SR Next, ANR 2x/3x, and Shader Pipelines" width="780">
</p>

---

## 2. Core Subsystems

| Component | Approach |
|---|---|
| **D3D12 → Metal 4** | In-JIT `x86-64` recorder (`d3d12x64.dll`) + `ARM64X` bridge → `MTL4CommandBuffer` (OpenBatch, RT pool, dead-draw elision, deferred PSO promote) |
| **Shaders & Apple7** | `dxilconv` + Rust/DXC DXIL rewriter → Apple MSC (M1/M2 64-bit atomics, GS/Mesh lowering, async PSO + `.mtlar` disk cache) |
| **D3D11 / 10 → Metal 4** | Native `winemetal.so` on `MTL4CommandQueue` + global residency & stage-scoped barriers |
| **D3D9 / 8 → Metal 4** | Patched `mtld3d.so` on `MTL4CommandQueue` + state shadow caches |
| **Upscaling & RR** | Drop-in DLSS (`nvngx.dll`) & FSR (`amd_fidelityfx_dx12.dll`) → `MTL4FX` (`DXM-SR`, `DXM-FSR`, Ray Reconstruction) |
| **Frame Gen (`2x / 3x`)** | `DXM-FG Next` / `ANR` optical flow + HUD-less compositing (`Option+G` toggle when no in-game MFG) |
| **Latency, HDR & RAM** | Reflex → `DXM-LL` + `CVDisplayLink` VBlank, BT.2390 P3 HDR10, P/E-core QoS, 70% UMA cap (`≤20 GB`), backlight guard |
| **Wine 11 & Input** | Apple `CrossArchitecture` (default) / FEX + 59 Wine patches (`DXMsync v3.3`, DualSense BT 3 kHz haptics, Spatial Audio, Discord RPC) |

---

## 3. Compatibility and Benchmarks

> [!NOTE]
> All results below were measured on **MacBook Pro 16" M1 Pro (16-core GPU, 16 GB RAM, macOS 27.3)**.
> **Status criteria (on M1 Pro):** **Playable** = ~30+ FPS at tested settings (native or with DLSS/FSR) · **Playable with lower settings** = <30 FPS at High/Max/Ultra/Default native, playable when lowering settings or enabling DLSS/FSR · **Unplayable (Boots)** = boots cleanly, but FPS is too low even at low settings on M1 Pro.

| Game | API | Settings & FPS | Status |
|---|---|---|---|
| **Clair Obscur: Expedition 33** | `DX12` | `1728×1117` Low — Native AA **`16.8 fps`** · DLSS/DXM-SR **`32–38 fps`** · FG **`57 (2x)` / `77–99 (3x)`** | **Playable** *(with DLSS)* |
| **007 First Light** | `DX12` | `1728×1117` Low, DLSS Ultra Performance — **`10 fps`** | **Unplayable (Boots)** |
| **Lies of P** | `DX12` | `1728×1080` Native Best — **`33.3 fps`** (`30 fps` locked) · FG **`48–58+ fps`** | **Playable** |
| **Cyberpunk 2077** | `DX12` | `1728×1117` Medium, DLSS Quality — **`30–40 fps`** · FG **`56+ (2x)` / `75+ (3x)`** | **Playable** |
| **ELDEN RING** | `DX12` | `1728×1117` Native Best — **`33.8 fps`** · `-dxm-fg` **`56.8 (2x)` / `79.6+ (3x)`** | **Playable** |
| **Stellar Blade** | `DX12` | `1728×1117` Max Native AA — **`23.6 fps`** | **Playable with lower settings** *(or DLSS)* |
| **Black Myth: Wukong** | `DX12` | `1728×1117` Low — Native **`18.3 fps`** · DLSS/SR **`30+ fps`** | **Playable** *(with DLSS)* |
| **PRAGMATA** | `DX12` | `1728×1117` Default HDR10 — Native **`19.5–20.1 fps`** · DLSS Quality (`DXM-SR`) **`29.7–29.9 fps`** | **Playable** *(with DLSS)* |
| **The Witcher 3 Next-Gen** | `DX12` | `1728×1117` Ultra+ Native DLAA — **`16.8 fps`** HairWorks Off (`8.6 fps` On) | **Playable with lower settings** *(or DLSS)* |
| **Red Dead Redemption 2** | `DX12` | `1728×1117` Med **`30 fps`** · `1280×720` Ultra Tex HDR10 **`39.3 fps`** | **Playable** |
| **Red Dead Redemption 2** | `Vulkan` | `1280×720` Ultra Tex SDR — **`22.7–23.0 fps`** | **Playable with lower settings** |
| **Control Ultimate Edition** | `DX12` | `1728×1117` Native AA HDR — **`40.5–46.0 fps`** | **Playable** |
| **Control Ultimate Edition** | `DX11` | `1728×1117` Native SDR — **`50.7 fps`** | **Playable** |
| **Devil May Cry 5** | `DX11` | `1734×1129` `HIGHEST` + `16× AF` — **`88.8–103.1 fps`** | **Playable** |
| **Devil May Cry 5** | `DX12` | `1734×1129` `HIGHEST` + `16× AF` — **`56.3–60.6 fps`** | **Playable** |
| **Batman: Arkham Knight** | `DX11` | `1728×1117` Max + GameWorks Rain/Shafts — **`57.1 fps`** avg (`90.4` max) | **Playable** |
| **Grim Dawn** | `DX11` | High/Ultra — **`118.3 fps`** | **Playable** |
| **Grim Dawn** | `DX9` | High/Ultra — **`120.0 fps`** locked | **Playable** |

---

## 4. Quick Start and Build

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

## 5. Controls and Launch Flags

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
| `-dxm-warp` | **DXM-Warp** (Reflex 2 style, off by default): just before a picture is shown it is shifted to the newest mouse direction; the HUD stays still. Needs DLSS Frame Generation on in the game and a mouse or trackpad (nothing happens with a gamepad). |
| `-dxm-allow-tearing` | Follows the game's VSync off (display-synced by default). |
| `-dxm-no-capture` | Keeps fullscreen windows composited by WindowServer instead of Direct-to-Display capture. |

#### Unreal Engine 5 Tuning

| Flag | Effect |
|---|---|
| `-dxm-no-nanite` / `-dxm-nanite` | Disables / enables UE5 Nanite (default on; emulated 64-bit atomics on M1/M2). |
| `-dxm-no-nanite-rov` | UE5 DX12 with Nanite: emulated 64-bit pixel atomics no longer go through raster order views (on by default; disables FBF and affects all eligible pixel shaders). Use it if geometry flickers or performance drops. |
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

## 6. Repository Layout and Tests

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

## 7. Credits and License

Tessera-macos stands on the shoulders of extraordinary open-source and platform engineering across the Wine, Proton, macOS graphics, controller, and upscaling communities. Deepest gratitude to the authors and maintainers of:

- **Runtime, Wine & Emulation:** [Protium](https://github.com/0xLeathery/protium) (*Ethan Hurst*), [Valve Proton](https://github.com/ValveSoftware/Proton), [Wine](https://gitlab.winehq.org/wine/wine) & CrossOver `winemac.drv`, [FEX-Emu](https://github.com/FEX-Emu/FEX) (*Ryan Houdek* & team), [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (*Martin Storsjö*), [NotProton](https://github.com/NotProtonNot/NotProton) (GPL-3 Steam Play hook).
- **Graphics Translation & Inspiration:** [Mullion](https://github.com/dttdrv/mullion) (*`dttdrv`*), [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) (*Hans-Kristian Arntzen* & contributors), [DXVK](https://github.com/doitsujin/dxvk) (*Philip Rebohle*, *Joshua Ashton* & contributors), [MoltenVK](https://github.com/KhronosGroup/MoltenVK) (*Bill Hollings*), [apple-silicon-port-factory](https://github.com/mweinbach/apple-silicon-port-factory) (*`mweinbach`*), [wine-msync](https://github.com/marzent/wine-msync) (*`marzent`*).
- **Wine, Controller & Input Patches:** [MacGameFix](https://github.com/MathiasKowoll/MacGameFix) (*Mathias Kowoll*, LGPL-2.1+ — DualSense USB/BT haptics & adaptive triggers stack and ARM64 Wine engine fixes), [MetalSharp-Wine](https://github.com/metalsharp/MetalSharp-Wine) (LGPL-2.1+ — macOS Wine engine fixes), [Recall](https://github.com/AsherJN/recall) (*`AsherJN`*, Apache-2.0 — raw `GCMouse` mouselook).
- **Compilers, SDKs, Upscaling & Frame Generation:** [Apple Metal 4, MetalFX & Metal Shader Converter](https://developer.apple.com/metal/shader-converter/), [DirectXShaderCompiler (DXC)](https://github.com/microsoft/DirectXShaderCompiler) & [DirectX-Headers](https://github.com/microsoft/DirectX-Headers), [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), [fsr4-native-macos](https://github.com/UzenUPoZiTiV4ik/fsr4-native-macos) (*`UzenUPoZiTiV4ik`*), [OptiScaler](https://github.com/optiscaler/OptiScaler) (*`cdozdil`* & community), HelixSR & Epic Games UE macOS engineering.

### License

Tessera-macos is free software licensed under the **GNU Lesser General Public License v2.1 or later** ([LICENSE](LICENSE)).
Upstream components in the runtime and build tree (Protium, Wine, FEX-Emu, MacGameFix, MetalSharp-Wine, Recall, Microsoft DirectX-Headers / DXC, AMD FidelityFX headers, and Apple Metal Shader Converter) retain their respective licenses and copyrights. Game titles and diagnostic screenshots in `docs/` belong to their respective owners and are used strictly to document interoperability.
