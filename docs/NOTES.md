# Progress notes and decisions

Newest first. Each entry says what was verified (and how) versus what is still assumed.

---

## 2026-11-28 — Memory trimmed for 16 GB Macs; the Nanite quit is a crash in Nanite streaming

**Memory.**
- `D3D12MTL_MEMDUMP=1` and `footprint` in gameplay show no growth over time (no leak).
- The process uses ~9.3-10 GB: ~3.5 GB is the game's own memory under Wine ("Untagged"), and
  Metal is 2.7-4.1 GB.
- The largest Metal items:
  - Nanite's streaming pool, 576 MB, which exists even with `r.Nanite=0`;
  - virtual texture pools (BC textures 8-16K wide), ~490 MB;
  - ~20 32 MB buffers of Unreal's own;
  - our upload ring 36 MB.
- Steam tool, 16 GB Macs, UE5:
  - `r.Nanite.Streaming.StreamingPoolSize=256` with `D3D12METAL_NANITE=1`, else 64;
  - `r.VT.PoolSizeScale=0.5`.
- Expedition 33 with Nanite: Metal 3.7-4.1 → 3.2 GB, same fps (~23 with fast shadows), no visible
  texture blur. Without Nanite: 2.8 GB, picture and fps unchanged, no quit.

**The quit with Nanite is a game crash.** It was caught with `WINEDEBUG=+seh` in 3 runs.
- An access violation in `SandFall-Win64-Shipping.exe` at +0x3B80821 / +0x3B8078E.
- The function takes a page index, then reads and writes `table[index]` (8-byte entries).
- Its caller (+0x3B7F2D0) walks a page's dependency list (`0x68`: 20-byte page entries with a
  16-bit count at +0x10; `0x78`: dependency indices). This is Nanite streaming, handling the page
  requests the GPU wrote and the CPU read back.
- The faulting addresses are garbage (`0xFFFFFFFD…`, from a negative index), so a request names a
  page that does not exist.
- The address is not in any buffer the layer maps (`D3D12MTL_LOG_MAPS=1` logs them all).
- `r.Nanite.Streaming.Async=0` still quit once in 4.
- `D3D12MTL_SYNC_SUBMIT` (CPU waits for every submit) killed the game at start-up. Some submits
  wait on events the blocked thread signals later. Removed.
- Leading guess: the GPU produces a bad request now and then. Candidates are a race in how
  installed pages reach the GPU (Nanite's `ScatterCopyCS` page uploads), or in the emulated
  visibility buffer feeding feedback. Not resolved; Nanite stays opt-in.

---

## 2026-11-28 — Fast shadows (CSM + PCF) option; the checkerboard was shadow acne

**Symptom.** `r.Shadow.Virtual.Enable=0` (cascaded shadow maps instead of virtual shadow maps)
showed square tiles of light and shade on the ivy wall, the ground and the character's jacket.
It happens without Nanite too, and also with deferred clears off.

**Cause.**
- At the game's Low shadow quality the projection shader (`ShadowProjectionNoTransformVS` / `Main`,
  dumped with `D3D12MTL_DUMP_DIR` + `D3D12MTL_DUMP_MATCH`, which now matches "vs/ps") takes **one
  point sample** of `ShadowDepthTexture` (`sampleLevel`) and compares it by hand. That is
  classic shadow acne: a world-aligned checkerboard the size of a shadow-map texel.
- `r.Shadow.CSMDepthBias=100 r.Shadow.CSMSlopeScaleDepthBias=30` removes it, and so does PCF
  (`r.ShadowQuality=5`). Shadows stay correct in both (`docs`: ground crops of VSM, CSM, CSM+bias,
  CSM+PCF were compared).
- Why D3D needs no extra bias here is not known: same D16 path, same comparison.

**Option.** `D3D12METAL_FAST_SHADOWS=1` in `d3d12-metal.conf` makes the Steam tool write
`r.Shadow.Virtual.Enable=0 r.ShadowQuality=5`. Without the option it writes
`r.Shadow.Virtual.Enable=1` and removes `r.ShadowQuality=5`. `r.Nanite`, `r.Shadow.Virtual.Enable`
and `r.ShadowQuality` are now rewritten on every launch, so options can be turned off again. The
merge was dry-run with bash: an earlier zsh test failed only because zsh does not split words.

**Results**, Expedition 33, emulated Nanite plus fast shadows:

| view | VSM (default) | fast shadows |
|---|---|---|
| greenhouse | 17.9 fps | 23 fps |
| other views | 12.4 fps | 16 fps |

- No acne, soft shadows.
- 0 GPU errors.

**Open: the game sometimes quits with Nanite on.**
- 3 of 5 Nanite runs without `WINEDEBUG=+seh` quit 10-60 s into gameplay. All 3 runs with
  `+seh` played through.
- A quit shows as `RtlQueryProcessDebugInformation` from the game's crash handler (Sentry) at
  the end of the log. Neither Sentry nor Unreal writes a report or minidump under Wine.
- `+seh` logs no access violation in good runs; it only slows exception dispatch, which points
  to a timing race.
- Candidates:
  - a Nanite streaming readback read too early;
  - a race in the game's own threads under FEX;
  - memory pressure (game footprint ~9.7 GB, swap 4.5 of 6 GB used).
- Never seen with Nanite off.

---

## 2026-11-28 — Speeding up the Nanite emulation: what the time is, what helped, what cannot

All runs: Expedition 33, same save and greenhouse view, FSR Quality, `D3D12MTL_ATOMIC64_EMU=1`
`r.Nanite=1`, watchdog on, 0 GPU errors.

| variant | fps |
|---|---|
| no Nanite (reference) | ~33 |
| emulation, straight-line (three atomics, now the default) | 17.9 |
| `r.Nanite.MaxPixelsPerEdge=2` / `=4` | 12.6 / 11.6 (slower) |
| `r.Nanite.MinPixelsPerEdgeHW=1000` (more compute raster) | 17.3 |
| `r.Shadow.Virtual.ResolutionLodBias{Directional,Local}=1.5` | 17.3 |
| `r.Shadow.Virtual.Enable=0` | 23.3, but shadows break into square blocks (CSM path bug) |

- The emulated atomics cost ~8.5 ms per frame (55.7 → 47.1 ms with them removed). Hardware
  atomics would cost part of that too.
- Most of the drop from 33 fps is Nanite's own work on this GPU, per frame
  (`D3D12MTL_PROFILE_MS=1`):
  - culling and raster ~10 ms;
  - compute material passes with ~590 indirect dispatches ~8 ms, replacing the 11.5 ms base pass;
  - streaming / shadow work ~6 ms;
  - more lighting-channel copies.
- **Ceiling for this view with Nanite on M1: ~21 fps** even with free atomics.
- Branching inside the rasterizers costs more than the atomics it saves (SIMD divergence), so
  the straight-line form is the default (cache key `a64emu 3 br 0`).
- The CSM shadow artifact (square tiles of light and shade) is a separate bug that is worth
  fixing: it would make `r.Shadow.Virtual.Enable=0` a +30 % option.

**CPU or Neural Engine instead of the GPU: not workable.**
- The atomics are executed tens of millions of times per frame inside the GPU's rasterizers.
  Their inputs (triangles after GPU culling) are produced by the GPU in the same frame, and their
  output (the visibility buffer) is read by the next GPU passes.
- Moving them to the CPU means a GPU → CPU → GPU round trip in the middle of every frame. The
  memory is shared, but the GPU would wait for the CPU (and the CPU for the GPU) every frame, which
  is several ms of stall before any work. 8 CPU cores also cannot do a per-pixel scatter at GPU
  rates.
- The Neural Engine runs only Core ML tensor graphs (matrix maths). It has no atomics and no
  random memory writes, and is reachable only through Core ML with ms-scale dispatch latency.
- Faster atomics only come from using fewer of them (done where measurable) or from hardware
  that has them (M2/Apple8 adds 64-bit min/max on buffers and textures).

---

## 2026-11-28 — Nanite on M1 through emulated 64-bit atomics (option, off by default)

**Why.** Expedition 33's ground cover, ivy and floating islands are Nanite meshes. Without Nanite
(M1/Apple7 has no 64-bit atomics) the game draws fallback meshes: single-triangle leaves, flat
triangle islands, no ground cover. A MacBook Air M3 with D3DMetal shows them in full.

**What the refused shaders do.**
- The pipelines Metal refuses ("Unsupported i64 atomic operation") are written out with
  `D3D12MTL_DUMP_I64_DIR`; 199 were caught, in 131 of which DXC's disassembler shows the 64-bit
  atomics:
  - the rasterizers `HWRasterizeVS/PS` and `MicropolyRasterize`;
  - all 266 64-bit atomics are `InterlockedMax` (UMax) on one `RWTexture2D<uint64>` (u0, the
    visibility buffer: depth in the high word, ids in the low word);
  - no atomic result is used;
  - the only other access to that resource is `textureLoad` (77).
- MSC itself converts them; Metal's back end refuses them for Apple7.

**The emulation** (`src/backend/dxil_patch.cpp`, `D3D12MTL_ATOMIC64_EMU=1`):
- Shaders whose SFI0 flags ask for 64-bit atomics go container → DXC disassembler → edited IR text
  → DXC assembler (`libdxcompiler.dylib`, now installed next to `d3d12.so`) → MSC.
- In those shaders the 64-bit UAV becomes a **raw buffer**: the `!dx.resources` kind is set to
  RawBuffer and the `annotateHandle` properties to those of a RWByteAddressBuffer.
  - MSC picks the access kind from the declaration. With only the handle re-annotated it still
    emitted texture atomics, and the test read zeros.
- `textureLoad` → `rawBufferLoad` at byte offset `y*32768 + x*8`.
- Each UMax becomes three 32-bit atomics, with no loops, so it cannot hang:
  `old = max(hi, vh)`; `and(lo, vh > old ? 0 : ~0)`; `max(lo, vh >= old ? vl : 0)`.
- The texture side: an RG32Uint single-level 2D UAV texture up to 4096 wide is created **in a
  buffer** (linear, bytesPerRow 32768). Its UAV descriptors carry the buffer's address and size
  next to the texture view. Shaders that were not rewritten see the texture, rewritten ones the
  buffer, through the same descriptor.
- Cache key `a64emu 2`.
- Offline checker `tools/i64emu_check.mm` (rewrite → MSC → Metal pipeline, nothing runs): 63/63
  dumped compute pipelines build on the M1 Pro. Rewrite time ~0.15 s per shader (cached after).
- Steam tool: `D3D12METAL_NANITE=1` in `d3d12-metal.conf` sets the emulation and `r.Nanite=1`.

**Limits.**
- The two words are not updated together. A slower loser can leave its ids next to the
  winner's depth.
- Test `m4_atomic64` (4096 threads, 32 writers per pixel at once): depth always exact; 11 % of
  pixels end with another writer's ids. Rasterizers contend far less; in the game this would show
  as rare wrong-triangle pixels, and none were noticed in the screenshots.

**Results** (Expedition 33, same save and views, FSR Quality, watchdog on, 0 GPU errors).
`docs/img/e33_nanite_emulated.png`: left without Nanite, right emulated; it now matches the
reference shot (ground cover, ivy wall with flowers, shaped islands).

| | without Nanite | Nanite emulated |
|---|---|---|
| greenhouse / sea views | ~33 fps | 17.4-17.5 fps |
| city-facing views | 11.6-12.3 fps | 12.4-12.7 fps |
| Metal memory | ~3.0 GB | ~4.1 GB |

- In 2 of 4 runs the game quit shortly after loading, with Sentry's handler starting and no Unreal
  crash report. One of them got extra Enter presses from the test script; the other did not.
- The clean run, with `+seh` logging, played through all views with no exception. Still open, not
  understood.
- Not on by default: the frame rate halves where the scene is light. Where the scene is heavy, it
  costs nothing and looks right.

---

## 2026-11-28 — Expedition 33 "missing details": ground cover restored; floating islands and the city view explained

The user compared a PC screenshot (terrace above the harbour) with ours and saw details missing.
New tools for this:
- `keysend.exe mouse:DX:DY[:STEPS]` turns the camera;
- touching `<D3D12MTL_SCREENSHOT_DIR>/shot` writes one **full-size** screenshot (`frameN_full.ppm`);
  the periodic ones are quarter size.

**Findings, same save, several camera angles:**
1. **Ground cover (ivy, flowers, ferns) was thin.**
   - The game ignores the `sg.*` levels in `GameUserSettings.ini`: Low (0) and High (2) gave
     identical frames.
   - Engine.ini `[SystemSettings]` cvars do apply: `grass.DensityScale=1 foliage.DensityScale=1`
     brings the plants back (`docs/img/e33_foliage_ab.png`: top before, bottom after) at no
     measurable cost (34 fps at the same spot).
   - The Steam tool now sets both for UE5 games on M1.
1b. **The dense leafy ground cover of the reference shot is still missing.**
   - `grass.CullDistanceScale=4 foliage.LODDistanceScale=4` changed nothing.
   - A wider set made the whole frame unlit (silhouettes only) at 8 fps: `r.ViewDistanceScale=3`,
     `r.StaticMeshLODDistanceScale=0.25`, `r.SkeletalMeshLODBias=-2`, `foliage.MinimumScreenSize`.
     Do not use it.
   - Only Nanite-specific placeholders exist (i64 atomics).
   - The greenhouse ivy leaves are single triangles, the same as the islands below. So the ground
     cover is most likely Nanite foliage whose fallback mesh has (almost) no triangles. Same cause
     as item 2.
   - Cross-check: MacPlanet's video (youtu.be/9i8j2u0049E, Jan 2026):
     - MacBook Air **M3** 24 GB, CrossOver 26 Preview + D3DMetal + MSync;
     - Low preset, DLSS Performance (50 %), frame generation Auto, borderless.
     - The same terrace (intro cutscene, 1:55-2:15) shows lush hanging plants and a full
       greenhouse.
     - The M3 (Apple9) has the 64-bit atomics Nanite needs.
     - Numbers: 26 fps in that cutscene, 24.7 fps in Lumière gameplay; Metal memory 7.9-9.1 GB.
2. **Floating islands drawn as big flat triangles.** These are the Nanite **fallback meshes**:
   `r.Nanite=0`, because M1 (Apple7) has no 64-bit atomics. The fallback's detail is baked into
   the game's data, so this is not a layer bug, and it cannot be fixed without Nanite.
3. **Looking toward the city behind the greenhouse: 34 → 12 fps.**
   - Draws per frame go from ~950 to ~14,800, plus ~17,000 indirect.
   - Base-pass submits take ~50 ms of GPU per frame, the depth pre-pass ~5 ms; GPU 99 % busy.
   - Without Nanite, every city mesh is a separate fallback draw.
   - `r.ViewDistanceScale=0.5` changed nothing (same draw count).
   - The CPU replay (~21 ms per frame) is below the GPU time, so the GPU is the limit.
   - Same cause as item 2. Possible mitigations, not tried yet: HLOD or World Partition
     settings, shadow-map draw settings.

---

## 2026-11-28 — Expedition 33: where the GPU time goes now; deferred clears; what did not help

All runs use the same save and spot, FSR Quality + SSGI, a watchdog, and had 0 GPU errors.
Baseline: 33.1-33.3 fps. The GPU is 98 % busy, so the game is GPU-bound. CPU in submits is
6.5 ms per frame.

**Per frame** (`D3D12MTL_PROFILE=1`, 2 s windows):
- ~145 encoders (45 render passes), ~290 barriers;
- ~950 draws, ~190 dispatches;
- ~5400 ExecuteIndirect draws. Each is one real draw: UE5's GPU-culled mesh draws, 1 command
  per ExecuteIndirect.

**Slowest submits** (`D3D12MTL_PROFILE_MS=1.5`), per frame:
- base pass ~11.5 ms (8 render passes, ~1700 indirect draws);
- depth pre-pass ~3.5 ms;
- translucency / scene-colour copies ~3.8 ms;
- translucency lighting volume (now with its GS) ~3 ms;
- lighting channels / stencil copies ~2.5 ms;
- the rest is small submits.
- The time is shading work, not translation overhead.

**Changes and experiments:**

| | fps |
|---|---|
| Baseline | 33.1-33.3 |
| Deferred clears (new, on by default) | 33.2 |
| `D3D12MTL_COMPAT=d` | 33.7-33.9 |
| `r.EarlyZPass=0` | 33.3 |

- **Deferred clears** (new, on): ~6 clears per frame became the load action of the next pass, and
  encoders went 9566 → 9168 per 2 s. The fps change is within noise. Off with
  `D3D12MTL_NO_DEFER_CLEAR=1`. New test `m4_clears`: clear then partial draw, clear then copy,
  depth clear then depth test, double clear.
- **`D3D12MTL_COMPAT=d`** keeps only bounds checks, min-LOD clamp and LOD bias, and drops
  position invariance, NaN-to-zero sampling and Inf-to-NaN positions. That is +1.5 %, not
  enabled: position invariance keeps UE's depth pre-pass and base pass identical (EQUAL depth
  test), and the NaN rule matters for TSR/FSR history.
- **`r.EarlyZPass=0`**: no effect; the game seems to keep its own value.
- Next real step, not started:
  - finer barriers, so encoders can overlap. That needs per-resource hazard tracking: the earlier
    loose-barrier attempt hung the GPU.
  - Or game settings (FSR Balanced, lower shadow or effects quality).

---

## 2026-11-28 — UAV clears without CPU fills: frame generation's CPU cost gone (16.1 → 1.7 ms per present)

**Symptom.** Lies of P with FSR 3 frame generation showed 45.1 fps, but only ~22.5 of those
frames were rendered (29.0 with FG off). The replay thread spent 3.5 s of every 5 s encoding.

**Cause** (`sample` of the game process): 208 of 300 samples in the submit thread were in
`clear_uav_impl` → `pattern_block`. The function filled the clear pattern into upload memory
4-16 bytes at a time, one `memcpy` each, per depth plane. FSR 3's frame interpolation clears
full-screen RGBA32 textures every frame: 1920x1200x16 bytes is 2.3 M `memcpy` calls and a 36 MB
upload per clear.

**Fix** (`backend.mm`):
- **Zero clears of textures** (most clears) copy from a device-wide all-zero buffer
  (`Device::zeros`). It only grows, and old copies stay alive. There is no upload and no CPU fill.
- **Other patterns** are written once and then doubled (log2 n `memcpy` calls).
- Buffers keep `fillBuffer` (one-byte patterns) or the copy loop.
- Tried and dropped: clearing RT-capable textures with a render pass (`MTLLoadActionClear`). It
  passed the new unit test, but with frame generation on, every displayed frame lost its
  textures (flat, blurry walls, a green cast). The cause was not found. The code is kept behind
  `D3D12MTL_PASS_CLEAR=1`.

**Measured** (Lies of P, same save and spot, 1920x1200, FSR 3 Quality, watchdog on, 0 GPU errors):

| | presented fps | CPU in submits per present | replay CPU per 5 s |
|---|---|---|---|
| FG on, before | 45.1 | 16.1 ms | 3546 ms |
| FG on, after | 45.3 | 1.7 ms | 347 ms |
| FG off, after | 28.9 | 3.4 ms (was 9.3) | — |

- Frame generation is now limited by the GPU. Its interpolation and optical flow cost about 8 ms
  per rendered frame on the M1 Pro (rendered rate 28.9 → ~22.6), so 45 fps are shown.
- The CPU saving also helps without FG: 9.3 → 3.4 ms of submit CPU per frame, which leaves room
  for the game thread.
- New test: `m3_formats` part 3b, a zero UAV clear of a 2-slice RGBA32F texture after a
  non-zero clear.
- Also: the per-call "typed buffer view" log line is now limited to the first 50 (UE creates
  ~110 per second).
- Expedition 33 (FSR Quality + SSGI, same save): 32.4-32.7 fps, GPU-bound as before. CPU in
  submits went from 10.1 to 6.4 ms per frame. One of the two runs fell into the known slow mode
  (4.3 fps, GPU 233 ms per frame), which was already seen before this change.
- Lies of P's own settings now say borderless (`FullscreenMode=1`) at 1728x1117: the size the user
  wanted, which the game's list does not offer. A copy of the original file is in the session
  scratchpad. Same spot:
  - FG off: **30.8 fps**, with GS shadows and fog.
  - FG on: **50.3 fps** presented.
  - 0 GPU errors.
  - D3DMetal: see the next item.
- The D3DMetal video (Ghostkwebb, youtu.be/Zsv36cVxXo4, July 2023, CrossOver + GPTK 1.0 on
  macOS Ventura, M1 Pro 16 GB):
  - Settings, from its menu at 0:08-0:12:
    - borderless, VSync on, no frame limit;
    - FSR 2 Quality (sharpness 0.5), CACAO on, preset "Best".
    - It is the **demo**: the night city streets, not our snowy save.
  - Metal HUD at 0:45:
    - 1728x1117, 120 Hz, composited;
    - **31.9 fps** (range 24-40), GPU 31.2 ms (21.7-41.2);
    - 5.02 GB memory;
    - 87 render and 30 compute encoders, 38 command buffers per frame.
  - Ours at 1728x1117 with FSR 3 Quality: 30.8 fps, in a different scene. We are now about level.
    A same-scene comparison would need the demo's area.

---

## 2026-11-28 — Geometry shaders run (MSC emulation on mesh pipelines): Lies of P's lights cast shadows

**Why some objects looked too bright in Lies of P.** It was not shader precision. About 380 of its
pipelines use a geometry shader: UE4 renders one-pass point-light (cube) shadows, the
translucency lighting volume and volumetric fog through one. All of them were placeholders, so
no lantern or lamp cast a shadow. The pillar and floor next to a lantern were lit as if nothing
blocked the light.

**What we do now** (`compile_gs` in `shader.mm`, `draw_gs` in `backend.mm`):
- The VS and GS are compiled with `IRCompilerEnableGeometryAndTessellationEmulation` and
  `IRStageInCodeGenerationModeUseSeparateStageInFunction`.
- The VS's `<entry>.dxil_irconverter_object_shader` becomes the **object** function, specialized
  with `tessellationEnabled = false`. It is statically linked with a stage-in function made by
  `IRMetalLibSynthesizeStageInFunction` from the input layout (DXGI formats now cross the ABI).
- The GS becomes the **mesh** function, specialized with `vertex_shader_output_size_fc` = the
  VS output size from the reflection. The PS is unchanged.
- Everything goes into an `MTL4MeshRenderPipelineDescriptor`. This is the Metal 4 port of
  `IRRuntimeNewGeometryEmulationPipeline`.
- Draws are `drawMeshThreadgroups`, with the threadgroup math of
  `IRRuntimeDrawPrimitivesGeometryEmulation` and its indexed variant. The draw bindings are:
  - `IRRuntimeDrawParams` at index 4;
  - `IRRuntimeDrawInfo` (24 bytes, index buffer by GPU address) at index 5;
  - an `IRRuntimeVertexBuffers` table ({addr, length, stride} × 31) at index 6 (verified by the
    test: index 6, not 0 as the runtime header's comment suggests).
- The argument table is bound to the object and mesh stages too, and the queue barrier at the
  start of each encoder now includes `MTLStageObject | MTLStageMesh`.
- These pipelines skip the disk cache: the stage-in synthesis needs the live reflection, and there
  are only a few hundred of them.
- Not done yet:
  - ExecuteIndirect draws with a GS pipeline are skipped (logged).
  - Hull/domain shaders are still placeholders.
  - `D3D12MTL_NO_GS=1` turns the emulation off.

**Verified:**
- New test `tests/m4_gs.cpp`. A vertex buffer (with an offset) feeds a VS. A GS copies each
  triangle into slices 0 and 1 of a 2-slice target, with colours from root constants. Both
  `DrawInstanced` and `DrawIndexedInstanced` (base vertex 4, start index 2) pass under
  `MTL_DEBUG_LAYER=1`. All other tests still pass.
- Lies of P, same save and spot (see `docs/img/lies_of_p_gs_shadows.png`; left before, right
  after):
  - 0 placeholders (was at least 20 logged) and 0 GPU errors.
  - The lantern now shadows the character and the pillar.
  - Light shafts and haze appear around the lantern.
  - 31.7 → 29.0 fps at 1920x1200 (the game's full-screen setting), for the shadows and fog D3DMetal also renders.
- Run under a watchdog: the game is killed at the first GPU error, or after 45 s with no present.
- Expedition 33 (FSR Quality + SSGI, same save): 9 GS pipelines, 0 GPU errors, 33.0-33.2 fps
  (33.2 before).

**Also in this change:**
- dxilconv runs DXBC min-precision (`min16float`/`min16int`) at 32 bits. Desktop NVIDIA drivers
  do the same, while real half precision on Apple GPUs can overflow HDR values.
  `D3D12MTL_DXBC_MINPREC=1` keeps the 16-bit types.
  - The change is in `ShaderBinary.cpp` (operand decode), the signatures in
    `DxbcConverter.cpp`, and the LowPrecisionPresent flag (patch updated).
  - The cache key of SM 5.x shaders now names the converter generation.
  - No visible difference at the test spot: this was not the brightness cause, but it is kept as
    the safer default.
- The Steam tool applies its UE5-only settings only to UE5 games:
  - UE5-only settings: `r.Nanite`, `r.DynamicGlobalIlluminationMethod`, `r.SSGI.Quality`,
    `r.ReflectionMethod` and the virtual shadow map pages.
  - A UE5 game is one whose shipping executable contains "ArchiveVersionUE5"; Lies of P (UE4)
    does not.
  - Those lines were removed from Lies of P's `Engine.ini`.
- UE4 reads `Saved/Config/WindowsNoEditor`, not `.../Windows`. Lies of P also keeps `Saved/` in
  its install folder (`LiesofP/Saved/Config/WindowsNoEditor/GameUserSettings.ini`). So the Steam
  tool's Engine.ini settings never reached it. The tool now writes there for UE4 games.
- Lies of P's own settings (that file):
  - `FSR3Mode=Quality`, `FSR3FrameInterpolation=False`;
  - full screen (`FullscreenMode=0`) at `ResolutionSizeX/Y=1920x1200`. The measurements above are
    at that size, not 1728x1117.

---

## 2026-11-28 — Retina: games now see the screen in points; Lies of P vs D3DMetal

**Display size.** Protium's launcher sets `WINE_MAC_RETINA=1` on HiDPI screens, so Wine reports the
pixels: 3456x2234 on this 16" MacBook Pro.
- Borderless full screen therefore rendered 4× the pixels of the 1728x1117 the user expects.
- The Steam tool (and `tools/run_game.sh`) now export `WINE_MAC_RETINA=0` unless
  `D3D12METAL_RETINA=1` is in `d3d12-metal.conf`. Wine then reports a 1728x1117 desktop and
  macOS scales the picture.
- Wine's mode list with that setting (checked with a small `modes.exe` from llvm-mingw) runs from
  640x480 up to 1728x1080 and **1728x1117**, at 60/120 Hz.
- Lies of P never calls `IDXGIOutput::GetDisplayModeList`; its resolution menu is its own list,
  where it picked 1920x1200. Its borderless mode follows the desktop.
- DXGI logs the mode list the first time a game asks.
- `IDXGISwapChain::ResizeTarget` is still a stub, and Lies of P calls it.

**Performance, Lies of P gameplay** (from the user's save, a snowy indoor area):
- Ours: 26.7 fps at 1920x1200. The GPU is 99-100 % busy (tiler and renderer). Replay costs
  8.6 ms of CPU per frame.
- D3DMetal on an M1 Pro (Ghostkwebb video, 2023 demo, settings unknown): 32-40 fps at 1728x1117,
  GPU 23-31 ms. Per frame that is ~80 render encoders, 29 compute, 43 command buffers, about 2600
  draws and 190 dispatches.
- Scaled to the same pixel count, ours is about 32 fps, which is within the range. Most of the gap
  the user saw came from rendering at 3456x2234 (Retina on) or at 1920x1200.
- Same-scene, same-settings numbers are still to be taken.

**Still open:** some objects look brighter than they should (a reference picture is needed), and
frame generation costs too much.

## 2026-11-28 — Lies of P: shader model 5 (DXBC) through a macOS port of DXC's dxilconv

**Lies of P (Steam 1627720, UE 4.27, `-dx12`):**
- First run: MSC failed with error 14 (`IRErrorCodeUnrecognizedDXILHeader`).
  - The bytecode is DXBC from FXC (parts `ISGN OSGN SHEX`). D3D12 accepts it; MSC reads only
    DXIL.
  - **Nearly all of the game's ~21,700 shaders are SM 5.x.**
- The engine treated the failed PSO as fatal. It then deadlocked while exiting: a msvcrt
  lock-table critical section against one of the game's own.

**Converter:**
- DXC ships a DXBC → DXIL converter (`projects/dxilconv`, NCSA licence), but builds it on Windows
  only, and the DXC release zip does not include it.
- **Ported to macOS** in `third_party/dxc-src` (the changes are in
  `patches/dxc-dxilconv-macos.patch`):
  - the CMake `WIN32` guards are lifted;
  - the DirectX-Headers copy stands in for the SDK, with `dxc/Support/D3DReflection.h` for
    `d3dcommon`;
  - `Support/NonWinCompat.h` supplies `INT64`, `CONST`, `min`/`max`, a few D3D10/11 limits,
    `QueryPerformanceCounter`, `StringCchCopyA` and empty SAL macros;
  - a no-op ETW header;
  - `CROSS_PLATFORM_UUIDOF(IDxbcConverter)`;
  - constructor/destructor hooks instead of `DllMain`;
  - an exported `DxcCreateInstance`.
- Build: `ninja -C build/dxc dxilconv` gives `build/dxc/lib/libdxilconv.dylib` (2 MB).
  `make -f x64.mk install` copies it next to `d3d12.so`.

**Layer (`shader.mm`):**
- `is_dxbc_sm5()` spots SHEX/SHDR containers without a DXIL part.
- `dxbc_to_dxil()` runs `IDxbcConverter::Convert` (one converter object, under a mutex) before
  MSC.
- The shader-cache key stays the original bytes.
- Without the dylib, such pipelines become placeholders (logged) instead of failing.
- MSC failures now log the container parts and, with `D3D12MTL_DUMP_DIR`, save the bytecode.

**Result:**
- 0 MSC failures. The title screen renders correctly: "Press any button", aurora, the heart
  locket, AMD FidelityFX and UE logos.
- The first launch converted 15,024 shaders (232 s of MSC CPU time). Metal compiled 23,185
  pipelines (834 s CPU across threads). Later launches use the caches.

**Open:**
- 20 pipelines are placeholders because Metal reports "Fragment input(s) `user(texcoordN)`
  mismatching vertex shader output type(s) or not written by vertex shader".
  - D3D allows a pixel shader to read inputs the vertex shader does not write, and links SM 5
    registers by component. Metal needs an exact match.
  - The fix would patch the vertex shader's DXIL output signature, or turn the unmatched pixel
    shader inputs into zeros.
- No unit test for DXBC yet: there is no FXC on macOS to make a fixture, and game bytecode must
  not be committed.

## 2026-11-27 — GI without Lumen, morph targets, FEX, and the slow modes

**Measurement bug (fixed):** the measure script wrote
`r.DynamicGlobalIlluminationMethod=${DGI:-0}` literally (single quotes), so earlier "Lumen on/off"
runs all used the game's own default. That default is Lumen *off* at Low with this Engine.ini
set; the 33-34 fps runs had no Lumen.

**Corrected GI comparison** (FSR Quality, Low, 1080p output). GPU ms/frame = GPU busy time over
2 s divided by the frames in it, which is independent of CPU-side slowness:

| GI | fps | GPU ms/frame |
|---|---|---|
| none (`r.DynamicGlobalIlluminationMethod=0`) | 34.2 | 28.7 |
| SSGI (`=2`, `r.SSGI.Quality=3`) | 22.6 (a slow-mode run) | 31.5 |
| Lumen (`=1`) | 17.9 / 18.4 | 55.7 / 35.2 |

SSGI costs about 2.5 ms; Lumen 6-27 ms, and 18 fps either way. Screenshots are in `docs/img/`:
with Lumen the scene is darker and has more depth; with none it is flatter. The user wants
something nicer than no GI, so the **Steam tool now sets SSGI on M1** (`=2`, quality 3, SSR
reflections). A player's own Engine.ini value still wins.

**`r.MorphTarget.Mode=0`** (morph targets blended on the CPU), 4 runs each:
- default: 30-31 fps;
- CPU morph: 34.4 fps in 3 of 4 runs; CPU time in submits 7.4 ms vs 7.9.

Now set on M1 by the Steam tool.

**FEX:**
- The runtime runs x86-64 code through `libarm64ecfex.dll` (ARM64EC FEX). Its unix side
  (`libarm64ecfex.so`) enables **hardware TSO** through the private
  `thread_set_x86_64_compat()`, after checking that the function is a syscall stub. That function
  exists on this macOS 27.3. `FEX_HARDWARE_TSO=0` and `FEX_HARDWARE_TSO_OFF` control it.
- The FEX code cache on disk is active (`AppData/Local/fex-emu/DiskCache`).
- There is no `Config.json`, so FEX runs with its defaults.
- The FEX wiki lists Expedition 33 as Playable with no special settings.
- The game is GPU-bound in normal runs (GPU 93-98 % busy). FEX tuning only matters in CPU-bound
  moments.
- Building our own FEX means porting this macOS glue onto upstream (latest FEX-2611.1). The JIT's
  output, not FEX's own compile flags, dominates run time. Not done.

**The slow modes, still open:**
- *25 fps, CPU-bound:* CPU time in submits doubles (17 vs 7.5 ms/frame) and the GPU is 60 % busy.
  It is not CPU throttling: a single-core benchmark stayed at 610-630 ms throughout. It is not
  vsync: the new `sync` field in the fps line is 0. It is not thread priority: the submit thread
  now gets max sched priority, because Wine threads refuse a QoS change (EPERM).
  - Replay (D3D12 commands to Metal) is ~7 ms/frame of the RHI thread in normal runs. The new
    `cpu: replay … end+commit …` split will show which part doubles next time.
- *30.0 fps exactly* in some runs, with sync 0: unexplained.
- *3.9 fps, skin cache:* none in the last 10 runs (some with CPU morph). It may be GPU morph
  related, which is now off on M1.
- Third-party load: `xrdd` (X-Rite colour-calibration daemon, root) uses a full core all the
  time. Disabling it needs sudo.

**Other changes:**
- `SetEventOnCompletion` uses one waiter thread per fence (was one thread per call).
- The submit thread's QoS and priority are logged.

## 2026-11-27 — Survey: Cemu Metal, Nanite on macOS, FP64 emulation, NX2Apple, UE forum

**Cemu** (Wii U emulator; its Metal backend by SamoZ256 is merged into `cemu-project/cemu`,
`src/Cafe/HW/Latte/Renderer/Metal`):
- **Render passes stay open across render-target changes.** A pipeline is built for the
  attachments of the *last used* pass (`lastUsedAttachmentsInfo`) and gets write mask None on
  the attachments the active framebuffer does not use. A draw to a subset of the open pass's
  targets therefore needs no new encoder.
  - GPTK's Metal 4 guide suggests the same thing with logical-to-physical colour attachment
    mapping.
  - Ours, per frame at 34 fps: about 45 render passes. About 18 are ended by a draw whose
    targets differ (`draw_idx`), about 13 by barriers, about 4 by clears.
  - **The best candidate for a GPU-side gain** (fewer tile stores and loads). It needs pipeline
    variants per attachment superset.
- Shaders compile on 2 background threads with an AIR cache. A binary archive for pipelines
  exists but is commented out.
- Buffer cache modes: private, device shared, host. Shared or host helps particle-heavy games on
  unified memory.
- Frame captures through `MTL_CAPTURE_ENABLED=1` and an in-app trigger. We now have the same
  (`D3D12MTL_CAPTURE_DIR`).

**Nanite on macOS** (philipturner/ue5-nanite-macos, gladhu/UE5NanitePort, UE forum thread
508411):
- Nanite needs 64-bit image atomics (`InterlockedMax` on the 64-bit visibility buffer).
- Apple7 GPUs (M1 family) do not have them. Metal 2.4's 64-bit min/max exists from A15/M2.
- A 32-bit lock-based workaround costs 2.5-5× on atomic-heavy passes, unbounded in the worst
  case. While testing it, the author froze the iGPU and had to reboot.
- The older UE5NanitePort used non-atomic writes: about 15 fps and depth glitches.
- Epic since requires 64-bit atomics.
- **Decision: Nanite stays off on M1** (`r.Nanite=0`, which the Steam tool already sets). Do not
  try emulated 64-bit atomics in the game; that is the same GPU-hang risk as the barrier
  experiment.

**FP64** (philipturner/metal-float64, zapccu/Metal64): software doubles at 1/32-1/64 of FP32
speed. Unreal's shaders do not need FP64 (Large World Coordinates use float pairs), so there is
nothing to take.

**Nano** (Vulkan Nanite-like virtual geometry): a teaching project. Not applicable.

**NX2Apple** (Switch → iOS/macOS): static recompilation plus *offline* shader translation
(Maxwell → SPIR-V → MSL through SPIRV-Cross), with build seeds reused across updates. It confirms
the direction of our on-disk MSC cache.
- Possible follow-up: convert every DXIL of a game once, ahead of play, from the cache of a
  previous run.

**UE forum on Lumen and Nanite on Mac** (users, 2022-2023):
- Lumen runs with software ray tracing on M1. No fps numbers are given.
- Reported: dark shadows and black spots in reflections (5.1).
- One M1 Max user switched GI to Screen Space.
- No Nanite on any M1.

## 2026-11-27 — What D3DMetal does by default; GPTK docs; WWDC26 session 357

**D3DMetal** (`.../apple_gptk/external/D3DMetal.framework`, x86_64, symbols not stripped;
`otool -tV`):
- `D3DMDetectApplication()` matches the exe name against `ApplicationOverrides`, a per-game table:
  Cyberpunk2077, HorizonZeroDawn, the TLOU games, Starfield, MonsterHunterWorld and others.
  It also checks `re_chunk_000.pak`, `UnityPlayer.dll` and `ShaderDataDX12.bin`.
- Every `*Win64-Shipping.exe`, i.e. every Unreal game, gets vendor 0x106B "Apple" plus a few
  flags. We already report 0x106B.
- Its option parser defaults are `D3DM_BOUNDS_CHECK=1`, `D3DM_FLUSH_POS_INF_TO_NAN=1`,
  `D3DM_MIN_LOD_CLAMP=1`, `D3DM_LOD_BIAS=1`, `D3DM_POSITION_INVARIANCE=1` and
  `D3DM_SAMPLE_NAN_TO_ZERO=1`. These are the MSC compatibility flags of the same names.

**We now set the same MSC flags** (BoundsCheck, VertexPositionInfToNan, TextureMinLODClamp,
SamplerLODBias, PositionInvariance, SampleNanToZero) plus ForceTextureArray:
- Shader cache version 3. `D3D12MTL_COMPAT=<hex>` overrides the set.
- The descriptors already carried min LOD and LOD bias in their metadata. The SRV min-LOD clamp
  is now taken relative to the view's first mip.

Results, FSR Quality, 4 runs:
- 0 GPU errors.
- No skin-cache "3.9 fps" state (it had shown in 2 of 5 runs before).
- Slowest submit 11-18 ms.
- 33-34 fps, or 21-22 fps when the game had rewritten `sg.ResolutionQuality=85`.
- Correct picture.

Warm launch: all 7650 shaders come from the cache.

**apple/game-porting-toolkit** (docs and agent skills):
- MSC `performance.md`: use the minimum compatibility flags a shader needs. Root signature
  validation can be switched off after bring-up (compile time). Newer minimum GPU family and OS
  give better code.
- `managing-metal4-synchronization`:
  - It carries a D3D12 state to producer/consumer stage table and the deferred-barrier pattern.
  - "Metal 4 has no hazard tracking; encoders in one command buffer need barriers." We had
    missed the first encoder of each list, now fixed.
  - Performance ideas: pipeline reflection, to skip barriers for resources a PSO does not
    touch, and **logical-to-physical colour attachment mapping**, to merge render passes that
    write different subsets of the same attachments. Those are the base-pass splits we
    measured; a candidate for later.
- `residency.md`: a resource that is not in the residency set reads wrong with no error.

**WWDC26 session 357, "Speedrun your game port with agentic coding":**
- It covers the GPTK 4 Claude Code plugin
  (`/plugin marketplace add apple/game-porting-toolkit`,
  `/plugin install game-porting-skills@game-porting-toolkit`).
- Metal Shader Converter: take argument-buffer offsets from
  `IRRootSignatureGetResourceLocations`, which we do.
- MetalFX: jitter in pixels, motion vector scale and sign, a starting mip bias.
- macOS 27 has command-line GPU tools: `/usr/bin/gpucapture` (start/stop a capture of a
  process) and `/usr/bin/gpudebug` (inspect a .gputrace: bindings, constants, resources,
  dispatch sizes). Both are present on this Mac. They are the next tool for frame-level bugs.

## 2026-11-27 — Robust buffer access (MSC bounds checks) and wider zero-init

Deferred destruction did not end the FSR-only trouble. Later runs still showed:
- GPU timeouts in the VSM/water submit and the 635-draw shadow submit;
- the dark, noisy sky in 1 of 3 runs, with no GPU error at all;
- a "3.9 fps" state, where the GPU skin cache (SkinCacheUpdateBatchCS + 2 MainCS) takes 230 ms
  every frame.

Each run is either good or bad from the start.

Fixes:
1. **`IRCompatibilityFlagBoundsCheck` is now on.**
   - D3D12 buffer views are robust: reads past the view return 0 and writes are dropped. Games
     rely on that.
   - Without the flag, `tests/m3_null` part 2 (new) reads 0x10a and 0x10c past raw and
     structured views: neighbouring memory.
   - With the flag, everything reads 0, and writes past a view are dropped.
   - Shader cache version 2. `D3D12MTL_NO_BOUNDS_CHECK=1` turns the flag off, for experiments.
   - D3DMetal has the same switch (`D3DM_BOUNDS_CHECK`).
2. **UAV textures of every uncompressed format** (Metal format below 130) get render-target usage
   and the zeroing clear, as D3D12 committed resources start zeroed.
   - Before, only a list of ~25 common formats was cleared.
   - If Metal refuses render-target usage for a format, the texture is created without it and is
     not cleared.

**Result with FSR Quality, 5 runs:**
- 0 GPU errors in every run; before the fix, nearly every FSR run had them.
- 3 runs at 33-35 fps with a correct picture (one at 20 fps after the game rewrote
  `sg.ResolutionQuality=85`).
- 2 runs still in the 3.9 fps skin-cache state: correct picture, no errors. **Open:** FSR-only,
  intermittent, cause not found yet. Six TSR runs never showed it.

## 2026-11-27 — Memory on unified RAM: where the 8.7 GB goes

`footprint` of the game process in gameplay (FSR, Low):

| category | size |
|---|---|
| Untagged (the game's and Wine's own CPU heap, 268k regions) | 3.9 GB |
| Graphics, owned and unmapped (private textures and buffers) | 2.85 GB |
| IOAccelerator, mapped (shared buffers: UE upload rings, our upload chunks, descriptor heaps) | 1.1 GB |
| Page tables | 0.24 GB |

On Apple silicon, "VRAM" is the same RAM. Private versus shared storage changes access and
compression, not the footprint.

There is no second copy to remove. An upload buffer feeds a private texture once and is then
reused, and D3D12 default-heap memory is used directly.

What remains under our control is small: upload chunk trimming and descriptor heaps. The big
items are the game's own heap and its texture/render-target set: the streaming pool (1500 MB on
16 GB Macs) and the VSM page pool (2048 pages).

New Metal buffers are zero-filled. `bufzero` check: 0 of 200 reused allocations kept old data.

## 2026-11-27 — GPU timeouts fixed: deferred resource destruction (FSR now works)

**Symptoms:**
- With FSR selected, every run failed submit 22 at startup with `MTL4CommandQueueErrorTimeout`.
  That submit held the first FSR upscale, and its GPU start time was 0, so it never ran.
- Later frames then hit cascading timeouts: the Virtual Shadow Map / water submit took 1-7 s and
  the skin cache took 229 ms per frame.
- The picture was garbage: dark sky, noise, green dots.
- Some TSR runs showed the same stalls while loading.
- All of it went away under Metal shader validation, which slows the GPU and keeps things alive.

**What it was not:**
- Not indirect arguments. A new per-command workload record, printed on GPU errors and stalls,
  showed the largest at 35k vertices.
- Not null descriptors. The new test `tests/m3_null` checks that they read 0 without a fault.
- Not long GPU waits on fences. A new log of unsatisfied waits showed none.

**Cause:** `resource_destroy` removed the allocation from the residency set and released it at
once. Windows (WDDM) keeps an allocation alive until the GPU has finished the work submitted
before the release. Games and middleware rely on that: here, FidelityFX released resources right
after ExecuteCommandLists. The GPU then touched memory that was gone.

**Fix:** a destroyed resource goes to `Device::graves`, along with each queue's submit count at
that moment (+1 for a submit being encoded on another thread). It is freed once every queue's
timeline passes that point. The check runs on every destroy and every submit.

**Result:**
- FSR startup errors: 0 of 3 runs (they had been in every run).
- FSR gameplay: 0 GPU errors, 33 fps, correct picture.

**Also changed:**
- The first encoder of every command list now waits for earlier queue work as well. Metal 4 does
  not order command buffers, while D3D12 finishes one ExecuteCommandLists before the next.
- `D3D12MTL_SKIP=<names>` skips pipelines by name, for bisecting.
- GPU error reports list the queue's recent signals and waits.

**Upscalers in Expedition 33** (Low, output 1920x1080, same save):

| upscaler | mode | fps |
|---|---|---|
| TSR | native 100% | 21.1 |
| TSR | Quality (the game uses 85%) | 23.7 |
| FSR 3.1 | Quality (`CurrentSelectedUpscaler=FFXFSR4TemporalUpscaling`, mode 2, renders 1130x636) | 33-35 |

XeSS was not tested, as the user asked. DLSS needs NVIDIA.

## 2026-11-27 — On-disk cache of Metal Shader Converter output

Other ports point to the same fix:
- shadPS4 (Bloodborne) stutters while it compiles shaders at runtime.
- UE's own [PSO cache article](https://www.unrealengine.com/en-US/tech-blog/game-engines-and-shader-stuttering-unreal-engines-solution-to-the-problem)
  makes the same point.
- The usual fix is to cache translated shaders and keep compiles off the frame.

We converted every DXIL with MSC on every launch.

`shader.mm` now stores MSC output under `~/Library/Caches/d3d12mtl/msc/<sha256>.bin`:
- Each entry holds the metallib, the entry point name, the compute threadgroup size and the vertex
  inputs.
- The key covers the cache version, the MSC dylib (path, size and mtime), the GPU family, the TG
  coherency flag, the stage, the root signature (parameters and static sampler registers) and the
  DXIL bytes.
- Writes go to a temp file and are then renamed, so a reader sees a whole file or none.
- Metal's own shader cache then skips the back-end compile for the same metallib.
- `D3D12MTL_NO_SHADER_CACHE=1` turns it off; `D3D12MTL_CACHE_DIR` moves it.
- The fps log gains a `shaders:` line with the converted count, the MSC CPU time and the cache hits.

Expedition 33, title screen to gameplay:

| run | converted by MSC | from cache |
|---|---|---|
| cold | 4243 (32.6 s of MSC CPU time) | 3337, repeats within the run |
| warm | 0 | 7598 |

The cache takes 64 MB on disk. Gameplay fps is unchanged (21.1) and the picture is correct.

The cold run hit a GPU stall during loading: a submit with water tile classification and 404
indirect commands never finished, and the game quit. The warm run did not. A stall during heavy
loading was seen before this change, so it is noted as an intermittent issue still to find.

## 2026-11-27 — Reference run: Apple D3DMetal (GPTK) through NotProton/CrossOver 26.3

Same save, same settings (Low, 100% resolution, Nanite 0, Lumen off, ReflectionMethod 2, VSM 2048,
PoolSize 1500), forced to 1920x1080 windowed with `r.setres=1920x1080w`. Without that line the game
picked the desktop size, 1920x1200.

**How to launch it** (scratchpad `np_load.sh`):
- Call the NotProton tool's `run waitforexitandrun` with `CX_GRAPHICS_BACKEND=d3dmetal`.
- Set `STEAM_COMPAT_CLIENT_INSTALL_PATH` to `.../Steam.AppBundle/Steam/Contents/MacOS`. lsteamclient
  looks for `steamclient.dylib` there; pointing it at the Steam root makes it assert and the game exits.
- The prefix lives in `~/projects/np-test`. The user's own NotProton prefix was not touched.
- `vmmap` confirms D3DMetal.framework and libmetalirconverter are loaded.

**How it was measured:**
- `MTL_HUD_LOG_ENABLED=1` writes one `metal-HUD:` line per second to the launcher's
  `notproton-wine.log`. The line holds frame#, two memory figures, then a (frame interval ms,
  GPU ms) pair for each frame.
- `D3DM_SHOW_HUD_STATS=1` adds per-frame counters to the on-screen HUD only, not to the log. The
  user read them off the screen.

Results, at the spot where the save loads:

| | ours (Metal 4 + MSC) | D3DMetal |
|---|---|---|
| fps | 21–24 | ~22 (stats run), 25–28 (other run); ~38 for the first minute while streaming |
| GPU ms / frame | 42–48 | 41–43 (stats run), 33–41 (other run) |

D3DMetal per-frame counters in gameplay:

| counter | per frame |
|---|---|
| Draw | 2260–2300 |
| Draw (GS) | 24 |
| Dispatch | 250 |
| ExecuteIndirect | 490–530 |
| Clear resource | 43 |
| Copy resource | 93 |

Conclusions:
- Apple's own layer is at most about 10–20% faster than ours here. It is not 2× faster. The M1 Pro
  GPU really is the limit at Low 1080p native. The 30–40 fps target needs less GPU work (lower
  resolution or upscaling), not translation tricks.
- D3DMetal uses the same converter (libmetalirconverter).
- D3DMetal is a Metal 3 design: encoders with `memoryBarrierWithScope`, MTLFence, `useResource`/`useHeap`.
  It only touches `MTL4CommandQueue`.
- It counts global barriers and *skipped* global barriers. So it drops some redundant UAV/global
  barriers, which is the same lever we tried, but it can tell which ones are safe.
- It reports `ID3D12GraphicsCommandList7::Barrier` (enhanced barriers) as unsupported.
- It runs geometry shaders (24 GS draws per frame). We still do not, so a few effects may be missing.
- Env knobs found in the binary, for future reference: D3DM_ENABLE_ASYNC_COMMIT,
  D3DM_IGNORE_D3D11_RENDER_BARRIERS, D3DM_FLUSH_POS_INF_TO_NAN, D3DM_SAMPLE_NAN_TO_ZERO,
  D3DM_FORCE_RTZ_TEXWRITE, D3DM_POSITION_INVARIANCE, D3DM_SUPPORT_DXR, D3DM_ENABLE_METALFX.

Takeaway for us:
- Next is a safe barrier skip that proves an image or buffer barrier is redundant, for example no
  write since the last barrier. It must be validated in unit tests first.
- GS emulation, for correctness.
- MetalFX upscaling, since D3DMetal ships it as an option, for fps.

## 2026-11-27 — Low preset, 1080p native: 13.9 -> ~24 fps with Lumen off

- The game ignores scalability values written to GameUserSettings.ini; set through its own menu
  (driven with tools/keysend: Settings, tab E/Q, rows up/down, values left/right, Esc, confirm)
  they stick: all sg.* = 0, ResolutionQuality 100, upscaler mode 3 (= 100%).
- Low, 1080p native: 13.9 fps, GPU 76%; Lumen still runs at Low (screen probes ~14.5 ms).
  + r.DynamicGlobalIlluminationMethod=0, r.ReflectionMethod=2: 23.7 fps, GPU 99% (~42 ms):
  base pass ~14 ms, translucency/post ~10, shadows ~7, depth ~3. Now set on M1 by the Steam tool.
- **r.AntiAliasingMethod (FXAA or off) hangs the GPU while loading** (5 of 5 runs; the stuck
  submit holds the SSS chain, eye-adaptation histogram and FXAA). Never set it.
- DOF/motion blur/volumetric fog/SSR off on top: no measurable gain (20.8 fps in that run).
- Submit throttle waits at most 100 ms (a 20 s wait could deadlock a queue waiting for a fence
  the same CPU thread signals later). A CPU fence wait over 10 s now logs every queue's submitted
  and completed counts, recent signals/waits and the stuck submits' pipelines.

## 2026-11-27 — 1.5 -> 10.6 fps: ExecuteIndirect pre-passes hoisted out of render passes

New `fps:` log line (every 5 s). Gameplay was 1.5 fps (660 ms frames); one submit took 520 ms:
1327 encoders, 660 render passes, 666 indirect draws (UE's instance-culled shadow draws). Every
indirect draw ended its render pass to run the argument pre-pass in a compute encoder, then
reopened the pass, each step behind a full queue barrier. Now, when a render pass begins, the
replayer scans ahead to the first command that would end the pass and runs the pre-passes of all
indirect draws in it in one compute encoder before the pass (root arguments set in between are
uploaded during the scan). Same image; 10.6 fps (95 ms frames), GPU 78% busy.

Where the rest goes (`D3D12MTL_PROFILE_MS=3` logs every submit slower than 3 ms): Lumen screen
probes ~22 ms, DOF/translucency/post ~16 ms, base pass ~14 ms, shadows ~7 ms per frame. In busier
views (~9,400 indirect + 4,000 direct draws a frame, from Nanite's fallback meshes) the game is
CPU-bound at ~3.6 fps with the GPU 41% busy; `sample` shows the time in the game's own x86 code
under FEX, not in d3d12mtl. `sg.*` in Engine.ini has no effect (the game applies its own settings);
`r.ViewDistanceScale=0.6` did not reduce draws; cheaper Lumen probes saved ~4 ms GPU but no fps.
With UE's async compute on, 2 of 4 runs showed a tiled pattern and colour cast (Lumen); with
`r.RDG.AsyncCompute=0` (now set by the Steam tool) none did, same fps.

## 2026-11-27 — Speckled characters: stencil SRVs read depth

Characters were black/white noise. Pass-by-pass peeks showed scene colour, TSR and the tonemapper
right; the noise came from a post-process material after tonemapping that reads
`SceneTexturesStruct_CustomStencilTexture` (Texture2D<uint>). `view_format` returned the depth
texture's own format for every view of it, so the stencil SRV (`X24_TYPELESS_G8_UINT` /
`X32_TYPELESS_G8X24_UINT`) read depth bits. Now it is an `X32_Stencil8` view swizzled (0, R, 0, 1)
because D3D returns stencil in G; depth-stencil textures that shaders may read get
pixel-format-view usage. Test: m3_formats part 12. Verified in game (Gustave renders normally).

Bloom: the FFT kernel constants are computed once and cached; one run had a washed-out frame and
another (0,0,NaN) apply factors. The Steam tool now also sets `r.Bloom.CacheKernel=0` and
`r.Bloom.AsyncCompute=0` (constants then identical to good runs, GPU load unchanged).
Note: the game rewrites its Engine.ini on exit and drops our lines; the tool re-adds them on
every launch.

## 2026-11-27 — Expedition 33 gameplay: black frame fixed (five separate causes)

The title screen was right but gameplay was black (before the zero-init fix: pink). Found with
new tools that look at what the GPU really sees (below); each cause was confirmed in the game.

1. **Texture view type vs. shader declaration.** UE's TSR history is a 3840x2160x4 R11G11B10
   array; it reads one slice through a one-slice `Texture2DArray` SRV bound to a `Texture2D`
   declaration (D3D12's only way to pick a slice; real GPUs accept it) and writes it through a
   `RWTexture2DArray`. Metal returns garbage when the view type does not match the shader (a GPU
   probe kernel read a flat colour through the descriptor while a blit of the same texture showed
   the right image). Fix, as the MSC manual recommends for this case:
   `IRCompatibilityFlagForceTextureArray` on every shader and every 1D/2D view created as a 2D
   array (cubes as cube arrays, MS as MS arrays); 1D textures are allocated 2D (MSC reads HLSL 1D
   as 2D). Tests: m3_formats parts 9–10.
2. **No colour-grading LUT.** UE builds its 32^3 LUT with `WriteToSliceMainVS` + a **geometry
   shader** (it does not take the vertex-shader layer path here). d3d12mtl rejects GS pipelines,
   so the LUT pass never ran and the LUT stayed zero: tonemapper output 0 everywhere. Workaround
   until GS emulation exists: `r.PostProcessing.PreferCompute=1` (LUT built by a compute shader,
   which works: m3_formats part 11) and `r.LUT.UpdateEveryFrame=1` (the cached LUT was sometimes
   built wrong once and stayed black; rebuilding every frame is cheap). The Steam tool writes both
   into the game's Engine.ini in our prefix (values the player set win).
3. **Encoder barriers did not order later encoders.** A D3D12 barrier inside a compute encoder
   became an in-encoder barrier only; the next encoder (a render pass sampling the result)
   started without a queue barrier and ran concurrently. Now it also leaves a pending queue barrier.
4. **Zero-initialisation raced with other queues.** New render-target textures were cleared in
   the next submit on any queue; when that was the async-compute queue the clear could land after
   the graphics queue had drawn into the texture. Now cleared on a private queue, CPU waits.

5. **Lossless compression of shader-writable textures.** With everything above in place,
   `allowGPUOptimizedContents = NO` on textures with shader-write usage is still needed: two runs
   with compression were black, five without it were right. Not yet
   understood (likely compression state vs. UAV writes under untracked hazards in Metal 4).

Memory (gameplay, measured with `D3D12MTL_MEMDUMP=1`, a dump of the largest Metal allocations):
6.5 GB Metal (2.3 GB buffers: one 576 MB Nanite streaming pool; 4 GB textures: 512 MB virtual
shadow map pages, ~500 MB virtual texture pools, ~600 MB Lumen atlases) of a 12.8 GB footprint;
the rest is the game's own CPU memory under Wine/FEX. The Steam tool now sets for Unreal games on
M1 `r.Nanite=0` (Nanite cannot rasterise without 64-bit atomics; with it on, Nanite meshes were
simply missing) and, with 16 GB or less, `r.Shadow.Virtual.MaxPhysicalPages=2048` and
`r.Streaming.PoolSize=1500`: Metal 5.2 GB. `r.VT.PoolSizeScale=0.5` caused a tiled pattern over
the frame: not used. The game ignored lowered scalability values written to GameUserSettings.ini.

Still wrong: characters are speckled black/white (not SSS checkerboard); FFT bloom's kernel
constants are sometimes broken (its FindKernelCenter uses a threadgroup spin lock; the bloom
"SceneColorApply" factor became (0,0,NaN)); GS pipelines are rejected (LUT, volumetric fog
injection, translucency volume filter use them).

### Debugging tools added (all off unless the variable is set)

- `D3D12MTL_PEEK_DIR=<dir>`: `echo '<filter>' > <dir>/trigger` while the game runs; the next frame
  logs, per render pass / dispatch / draw input, the texture's format, size, NaN/Inf count, mean and
  max (`peekN.txt`) plus thumbnails. Filter: `|`-separated substrings of `#<pso id> <names>`,
  `@full` = full-size passes. `D3D12MTL_PEEK_DRAWS=1` also peeks draw inputs,
  `D3D12MTL_PEEK_VIEWS=1` copies through the view objects, `D3D12MTL_PEEK_ONLY` filters at start.
- `D3D12MTL_TRACE_PS=h:<FNV-1a of the DXIL>` selects one pipeline (names like MainCS repeat);
  traces now cover dispatches, print descriptor bytes, buffer contents (with
  `D3D12MTL_SHARED_BUFFERS=1`), extra cbuffer rows (`D3D12MTL_TRACE_ROWS=135,238`), any count
  (`D3D12MTL_TRACE_MAX`), and the root signature layout of a hashed compute shader.
- `D3D12MTL_PROBE_PSO=h:<hash>`: a kernel reads descriptor 0 of root tables 0/1 after each dispatch
  of that pipeline, exactly as a shader would, and reports size and texels.
- `D3D12MTL_DUMP_DIR` now dumps compute shaders too; `D3D12MTL_SYNC_ALL=1` serialises everything
  (rules synchronisation in or out); `tests/m4_tsr` replays a dumped compute shader on synthetic
  input; `tools/keysend` presses keys in a game under the same Wine prefix (menus without hands).
- The log now prints Metal-allocated memory and process footprint every 300 presents.

## 2026-11-26 — Expedition 33 (UE 5.4) on d3d12mtl; Steam Play tool

- **UE 5.4 picks Direct3D 12 only with**: export ordinal 102 (`D3D12GetDebugInterface` etc. by
  ordinal, 101–108), shader model 6.6, resource binding tier 3, feature level 12_0, and
  **64-bit atomics** (OPTIONS9/11). Otherwise it falls back to D3D11. Apple7 (M1) has no 64-bit
  atomics at all, so `D3D12MTL_ATOMIC64=1` (experiment) claims them anyway.
- **Placeholder pipelines**: a shader MSC or Metal rejects for a missing hardware feature
  ("Unsupported i64 atomic operation for given target": Nanite, virtual shadow maps) now gets a
  PSO object whose draws/dispatches are skipped, instead of `E_INVALIDARG`. UE dereferenced the
  failed PSO and crashed its render thread (null+8 read at `SandFall-Win64-Shipping.exe+2B56EE6`),
  then hung in its crash handler (`RtlpWaitForCriticalSection` timeouts in the log were that
  hang, not our bug). `D3D12MTL_STRICT_PSO=1` restores failing.
- **GPU error reporting**: every commit carries `MTL4CommitOptions` with a feedback handler that
  logs GPU errors (an aborted command buffer otherwise just leaves fences unsignaled).
  `D3D12MTL_TRACE_SYNC=1` logs submits, queue Signal/Wait and CPU fence signals; a CPU fence
  wait taking ≥10 s is always logged.
- **ClearUnorderedAccessViewUint/Float** implemented (buffer + texture UAVs; a side table maps
  each UAV's CPU descriptor address to its view). It was a stub: UE's virtual texture feedback
  hash table (`BuildFeedbackHashTableCS`) was never cleared, its insert loop spun, and the GPU
  timed out (MTL4CommandQueueError 1) every few frames. Fixed; test in `m3_formats`.
- **Crash found: UE's RDG transient allocator.** A crash inspector (`D3D12MTL_CRASHDUMP=1`,
  vectored handler in `src/wine/pe_main.cpp`: registers, memory, and the UTF-16 name RDG keeps
  at `[rbx+8]`) showed the null comes from the transient allocator's CreateBuffer for
  `Nanite.MainAndPostCandididateClustersBuffer` (4 B × 33,554,432 = 128 MB raw UAV); none of our
  D3D12 calls was made or failed. With `-rdgtransientallocator=0` (UE command-line switch) the
  game runs on our D3D12 at 3456×2234: 1200+ presents in 150 s, no GPU errors, no crash.
  **`-dpcvars=` does not exist in this build** (an earlier "fixed" run with it was luck; the
  crash is intermittent). The DX12 Steam tool passes `-rdgtransientallocator=0` to Unreal games
  (executable under `Binaries/Win64`). Our placed resources do not alias heap memory anyway, so
  the transient allocator buys nothing on d3d12mtl yet. Why UE's allocator refuses a 128 MB
  buffer (exactly the 128 MB default minimum heap size) is not known; real fix together with
  MTLHeap-backed placed resources.
- (Earlier analysis of the crash, kept for reference:) the render thread reads null+8 at
  `SandFall-Win64-Shipping.exe+2B56EE6`, a few frames in. Disassembly: a virtual call (slot 3) on
  an allocator at `this+0x598` of a stack object (most likely FRDGBuilder allocating a pooled
  buffer, desc fields 0x50/0x54/0x58 = bytes per element, count, usage) returns null. None of
  our D3D12 calls fail before it (allocation failures and missing QI interfaces are logged now).
  Not affected by `r.VT.EnableFeedback=0`, resolution, or GPU timeouts. Suspect: a buffer sized
  from GPU results that placeholder pipelines (64-bit atomics) never produce. Next step: get
  the buffer desc at the crash (debugger under FEX), or test with Nanite off.
- **DX11 path works**: Protium's own runtime (DXMT d3d11 + its dxgi) with `-dx11` runs the game
  without crashing: 1236 frames in 120 s (~9–10 fps, 1728×1117, Low), with ~115k query flushes
  per frame in DXMT's stats (occlusion queries; likely the bottleneck). Our dxgi.dll cannot
  serve DXMT's d3d11 (it wants DXMT's private adapter interface), so DX11 mode uses Protium's
  runtime instead of runtime-d3d12mtl.
- **Steam Play tool** `d3d12-metal` (`tools/steam-tool`, installed by
  `tools/install_steam_tool.sh` into `~/Library/Application Support/Steam/compatibilitytools.d`,
  no admin rights): `to_oslist "macos"` like NotProton (whose Steam hook lists such tools);
  runs Protium's `steamplay-launch` with `WINE_INSTALL=runtime-d3d12mtl`, its own prefix under
  `~/projects/protium-release/compatdata/<appid>`, `D3D12MTL_ATOMIC64=1` by default. Log:
  `~/projects/protium-release/logs/<appid>.log`. Steam reads the folder at start-up: restart
  Steam, then Properties → Compatibility. Two tools are installed: "D3D12 -> Metal 4
  (dx12-metal, experimental)" (`D3D12METAL_MODE=dx12`) and "Metal via Direct3D 11 (DXMT,
  stable)" (`dx11`: Protium's runtime, `-dx11` appended to the game's arguments).
- **New Game quit** (user report): after the menu, UE built tessellation PSOs (hull/domain
  shaders, not implemented: ignored) whose vertex shader then returns void, and Metal refused
  them ("RasterizationEnabled is true but the vertex shader's return type is void") →
  `E_INVALIDARG` → UE quits. Now retried with `rasterizationEnabled = NO` (their draws produce
  nothing until tessellation exists). Also UAV-only draws (no RTV, no DSV) were dropped ("draw
  without render targets or depth", 142 times right before the exit): now an attachment-less
  render pass sized by the viewports (`renderTargetWidth/Height`, `defaultRasterSampleCount`).
  Not yet verified in game (needs someone to press New Game).
- **Gameplay (user screenshots)**: GPU timeouts gone after clamping ExecuteIndirect arguments;
  RAM was 19 GB on a 16 GB Mac (swapping). DXGI now reports a third of Metal's working set as
  VRAM/budget (`D3D12MTL_VRAM_MB` overrides) and real CurrentUsage; upload chunks are trimmed.
  Metal memory fell 8.9 → 7.3 GB, app total still ~16.8 GB. Speed ~4–6 fps at 1080p–1440p.
  **Cutscene videos are magenta**: Protium's FFmpeg (libavcodec 58) has no H.264 decoder and
  Proton's winedmo substitutes a placeholder without `STEAM_COMPAT_TRANSCODED_MEDIA_PATH`;
  not a D3D12 issue (same in DX11 mode). Fix = FFmpeg with H.264 + winedmo change (separate).
- **Pink image, real cause**: D3D12 committed resources start **zeroed**, Metal textures start
  with leftover memory. UE displays render targets it has not written yet (the video output on
  the title screen, likely more in game); on d3d12mtl that showed old GPU memory, which
  flickered between black and magenta from frame to frame (measured on back-buffer dumps).
  New render-target/depth textures are now cleared to zero at the start of the next submit
  (`zero_new_textures`). The layered-RT change below is kept (correct, tested) but did not
  fix the colour by itself; the "fixed" screenshot then was a lucky dark frame.
- **Pink image (first, partial) investigation**: the "video" theory was wrong (Proton's placeholder sends black YUY2
  frames, `10 80 10 80`, verified by tracing the uploads). UE built its colour-grading LUT (a
  volume texture) through a geometry shader, which we skip; the whole frame went through a
  garbage LUT. Fix: report `VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation`
  and support layered RTV/DSVs (renderTargetArrayLength; clears per slice). Verified with
  back-buffer screenshots (`D3D12MTL_SCREENSHOT_DIR`): the title screen is correct now.
  Debug aids added: `D3D12MTL_TRACE_PS=<PS name part>` (root CBVs, sampler/texture tables of
  matching draws, video uploads), `D3D12MTL_DUMP_DIR` (DXIL of matching PSOs, disassemble
  with build/dxc/bin/dxc -dumpbin), `D3D12MTL_PROFILE` (per-submit GPU time, encoders, barriers).
- **Performance**: a D3D12 barrier no longer ends a compute encoder (in-encoder barrier);
  ExecuteIndirect dispatch pre-pass runs in the same encoder. Menu throughput ~1.5–2×.
  msync not needed: Protium's Wine runs fsync on os_sync_wait_on_address ("fsync: up and
  running"); the game is GPU-bound anyway.
- **RAM**: DXGI budget = min(working set / 3, 80% of RAM − the process's non-GPU memory),
  recomputed per QueryVideoMemoryInfo (`D3D12MTL_RAM_PERCENT`, `D3D12MTL_VRAM_MB`). Menu ≈ 6.6 GB.
- **"OS Error 260" from Steam**: the game's Launch Options were `MTL_HUD_ENABLED=1 WINEMSYNC=1
  %command%`; Mac Steam then spawns argv[0] = "MTL_HUD_ENABLED=1" ("Failed to spawn process",
  console_log.txt). NotProton's hook rewrites such commands through `/bin/sh -c` only for its own
  tool. Launch Options must be empty (or `%command% args`) for our tools; the HUD is
  `D3D12METAL_HUD=1` in the tool's conf. Steam starts `Expedition33_Steam.exe` (UE bootstrap,
  forwards its arguments), so Unreal is detected by `Engine/Binaries` next to the executable too.
- Game settings in our prefix lowered to Low, windowed 1728×1117 (backup:
  `GameUserSettings.ini.bak`): Epic at 3456×2234 is far beyond an M1 Pro.

## 2026-11-26 — M3 compatibility pass: what engines call on start-up and every frame

- **Interfaces**: Device up to `ID3D12Device9`, `ID3D12GraphicsCommandList6`, `ID3D12Resource2`,
  `ID3D12Fence1`, `ID3D12Heap1` (the newest without the Agility SDK); stubs regenerated, QI
  answers every level. Implemented: `CreatePipelineState` (pipeline state streams, d3dx12
  layout incl. DEPTH_STENCIL1/2, RASTERIZER1/2), `CreateCommandList1`, `CreateCommittedResource1/2`,
  `CreatePlacedResource(1)`, `CreateHeap(1)`, `GetResourceAllocationInfo(1)` (footprint estimate,
  64 KB aligned), `GetCopyableFootprints1`, residency calls (no-ops: one residency set),
  `SetEventOnMultipleFenceCompletion`, `BeginRenderPass`/`EndRenderPass` (clears + bind; no
  resolves yet), `GetDesc1`.
- **Placed resources get their own memory** (no aliasing yet; TODO MTLHeap placement).
- **`SetEventOnCompletion` with a Win32 event** (what every game does): a waiter thread blocks
  in the backend on the MTLSharedEvent, then `SetEvent`. One thread per call for now (TODO: one
  waiter per fence).
- **CheckFeatureSupport** (`src/frontend/features.cpp`): root signature 1.1, wave ops (32 lanes),
  architecture/architecture1 (UMA, tile-based), format support/info, MSAA 1/2/4, GPU VA bits,
  queue priorities; OPTIONS2–21 and other unsupported blocks answered "zeroed = not supported".
  Shader model still capped at 6.0.
- **RTS0 root signatures**: parser for versions 1.0/1.1/1.2 from a DXBC/DXIL container (DXC
  `-T rootsig_1_1` output, or `[RootSignature]` compiled into a shader); PSOs without
  `pRootSignature` take the one embedded in their shaders.
- **IDXGIOutput6** in our dxgi.dll from Wine's user32 (`EnumDisplayMonitors`,
  `EnumDisplaySettingsExW`): real monitor name/rect and display modes, closest-mode search.

Test `m3_compat` (native, ARM64 Wine, x86-64 FEX — all pass): Device9/CommandList6/Resource2/
Fence1, feature queries, RTS0 blob in a pipeline state stream, embedded root signature PSO,
placed RT + readback, render pass clear, Win32 event wait, DXGI output
(`\\.\DISPLAY1`, 3456×2234, 80 modes on this MacBook Pro). **All suites: native 6/6, ARM64
Wine 7/7, x86-64 FEX 7/7.**

Still missing for many games: **DXBC (SM 5.x) shaders** (MSC takes only DXIL — needs DXMT's
airconv or a DXBC→DXIL step), typed buffer views, UAV counters, ClearUnorderedAccessView*,
queries/timestamps, ExecuteIndirect, resolves, Agility SDK (`D3D12SDKVersion`/`D3D12GetInterface`),
mesh/geometry/tessellation, a real Steam game end to end.

## 2026-11-26 — x86-64 programs run through FEX on our D3D12 (no paid signing)

User asked to get past the signing requirement. **Not done by weakening macOS security** (no
SIP/AMFI changes). Instead: Protium's *released* runtime is notarized and its Wine loader is
signed by Protium's developer (team 922Z3D8FB9) with — verified with `codesign -d
--entitlements` — `com.apple.developer.cross-architecture-support`, `allow-jit`,
`disable-executable-page-protection`, **`disable-library-validation`**, `custom-x18-abi-toggle`.
The last-but-one lets it load our ad hoc-signed `d3d12.so`.

- Downloaded `Protium-0.4.1.dmg` (213 MB, sha256 `25e0d57c…07ac` = GitHub digest) into
  `~/projects/protium-release/`, copied `Protium.app` out (not installed in /Applications,
  user's system untouched). An x86-64 hello program ran in it at once (4K pages, FEX).
- `x64.mk`: `d3d12.dll` and `dxgi.dll` built **ARM64X** (`arm64ec-w64-mingw32-clang++ -marm64x`,
  machine 0xA64E with an ARM64EC hybrid half), linked against winecrt0/ntdll of a second Wine
  build with ARM64EC (`PE_MODE=msvc WINE_ARCHS=arm64ec,aarch64`, `wine-arm64ec`). Under
  ARM64EC, unix calls go through winecrt0's `__wine_unix_call_arm64ec` (`src/wine/pe_main.cpp`).
- Installed into a **copy** of the runtime (`runtime-d3d12mtl`), Protium's d3d12/dxgi kept as
  `*.dll.protium`; same arm64 `d3d12.so` as the Wine build.
- x86-64 tests are built with `x86_64-w64-mingw32-clang++` against mingw's own d3d12/dxgi
  import libraries (like a game); our private counter is found with GetProcAddress.

**Result: all 6 tests pass as x86-64 programs through FEX** (clear/copy, triangle, window at
~90–110 fps with vsync and the present probe exact, compute, textures, 3D mesh), same backend
call counts as native. Test loops now wait for `wineserver -w` between programs (back-to-back
starts were killed while the previous process tree shut down).

Test status: native 5/5, ARM64 Wine 6/6, x86-64 via FEX 6/6.

## 2026-11-26 — M2 done: vertex/index buffers, depth/stencil, blending

- **Vertex input** = MSC's default "Metal vertex fetch" (manual §"Metal vertex fetch"): shader
  input *i* from MSC's vertex reflection (`IRShaderReflectionCopyVertexInfo`; names are the
  lower-cased semantic + index, e.g. `position0`, `texcoord3`) is Metal attribute 11 + *i*;
  D3D12 input slot *s* is Metal buffer 6 + *s* with `MTLBufferLayoutStrideDynamic`, bound per
  draw with `-[MTL4ArgumentTable setAddress:attributeStride:atIndex:]` (table created with
  `supportAttributeStrides = YES`). APPEND_ALIGNED offsets resolved in the front end.
- **Index buffers**: Metal 4's `drawIndexedPrimitives:…indexBuffer:(MTLGPUAddress)` takes the
  address D3D12 gives (`D3D12_INDEX_BUFFER_VIEW.BufferLocation`) — no lookup. MSC draw params:
  `IRRuntimeDrawIndexedArgument` at index 4, `MTLIndexType + 1` at index 5.
- **Depth/stencil**: DSVs reuse the RTV descriptor struct; render passes get depth (+ stencil
  for D32S8) attachments; `ClearDepthStencilView` = own pass with clear load actions; PSO's
  `D3D12_DEPTH_STENCIL_DESC` → `MTLDepthStencilState` built at PSO creation; depth bias, blend
  factor and stencil reference set on the encoder. Typeless depth resources (R32_TYPELESS with
  ALLOW_DEPTH_STENCIL) become `Depth32Float`; their SRVs read the depth texture as is.
  Metal 4 render pipelines carry no depth format — nothing to match there.
- **Blending**: per-RT `blendingState` + factors/ops (D3D12_BLEND → MTLBlendFactor incl. dual
  source and blend factor), alpha-to-coverage. Logic ops are unsupported on Metal (logged).
- Makefile: generated shader headers marked `.SECONDARY` (make deleted them as intermediates,
  which broke parallel builds).

Test `m2_mesh` (native + Wine, validation on): two vertex buffers (per-vertex + per-instance),
16-bit index buffer with `BaseVertexLocation`, root CBV transform, D32 depth clear/test/write,
an occluded quad, and a 50% alpha-blended quad — left half (0,128,128,255), right half
(0,255,0,255), every pixel exact.

**Status: all 5 native tests and 6 Wine tests pass.** Not yet: typed buffer views, UAV
counters, `ClearUnorderedAccessView*`, clears with rects, RTS0 root-signature blobs, resolve,
queries, ExecuteIndirect, geometry/tessellation (MSC has Metal 4 emulation helpers), placed
resources/heaps, IDXGIOutput, x86-64 programs through FEX.

## 2026-11-26 — M2 core done: bindless descriptors, textures + samplers, compute

**User preference:** fully autonomous from here ("auto làm tất cả"); no confirmations. Git set up
locally (`main`, no remote); `tools/fetch_deps.sh` re-fetches the pinned third-party sources
that `.gitignore` leaves out.

Descriptors = Metal Shader Converter's `IRDescriptorTableEntry` (24 bytes, layout read from
`metal_irconverter_runtime.h` 4.0.3: buffer `{va, 0, size}`, texture `{0, MTLResourceID, minLOD
bits}`, sampler `{MTLResourceID, 0, LOD bias bits}`), so
`GetDescriptorHandleIncrementSize(CBV_SRV_UAV|SAMPLER) = 24`:
- Shader-visible CBV/SRV/UAV and sampler heaps are one shared `MTLBuffer` each (in the device
  residency set); GPU descriptor handle = its `gpuAddress` + index·24, which is exactly what a
  root descriptor table entry holds. CPU-only heaps are malloc'd; `CopyDescriptors*` = memcpy.
- CBVs, buffer SRV/UAVs (structured, raw) and whole-texture SRV/UAVs are written by the PE side
  with **no backend call** (test checks it). Texture views that differ (format, type, mip/array
  range, cube) are created once per distinct view (`newTextureViewWithPixelFormat:…`) and kept
  with the resource. Textures that are typeless or have an sRGB twin get
  `MTLTextureUsagePixelFormatView` (may cost lossless compression; only for those formats).
- Samplers: backend `MTLSamplerState` with `supportArgumentBuffers`, cached by description;
  D3D12 filter bits decoded (min/mag/mip, anisotropic, comparison); Metal has only 3 border
  colours (nearest chosen); min/max reduction filters unsupported.
- `SetDescriptorHeaps` binds the heaps at MSC bind points 0/1 (SM 6.6 direct heap indexing).
- **Static samplers** (MSC manual + a probe program): MSC adds **one** extra descriptor
  table after the root parameters for all static samplers (1 or 3 samplers → 1 entry, at an
  offset MSC chooses, e.g. 24 after 12 bytes of constants). The backend builds that table at
  `CreateRootSignature`; its address is pre-filled into every top-level argument buffer
  (`RootSignature::root_template`). Assumed order: declaration order.
- Root signature offsets: MSC aligns entries (12 bytes of constants → next entry at 16), so we
  always use MSC's reported offsets, never our own sums.

Compute: `CreateComputePipelineState` → MSC (numthreads from `IRShaderReflectionCopyComputeInfo`)
→ `MTL4ComputePipelineDescriptor` with `requiredThreadsPerThreadgroup`; compute root
signature/arguments kept separately from graphics; `Dispatch` = `dispatchThreadgroups` on the
compute encoder that copies also use.

Tests (native and Wine, all pass, Metal validation on): `m2_compute` (root constants + table
{StructuredBuffer SRV, RWStructuredBuffer UAV} in a shader-visible heap + root UAV; 4096/4096
values exact), `m2_texture` (4×4 texture uploaded with CopyTextureRegion, SRV created in a CPU
heap and copied into the shader-visible heap, point sampling; left half via sampler heap,
right half via static sampler — every pixel exact). Earlier M1 tests unchanged and passing.

Not yet (M2 rest / M3): vertex + index buffers (`IASetVertexBuffers`, `DrawIndexedInstanced`),
depth/stencil, blending, typed buffer views, UAV counters, `ClearUnorderedAccessView*`,
RTS0 root-signature blobs from shipped shaders, IDXGIOutput.

## 2026-11-26 — M1c done: D3D12 renders into a real window (DXGI swap chain → CAMetalLayer)

**User preference from now on:** pick technical options myself, keep going; still ask for
sudo, paid items, Apple-ID steps.

**Decision (mine): own minimal `dxgi.dll`, not DXMT's.** DXMT's dxgi needs Xcode's `metal`
compiler (its meson runs `xcrun metal` on `.metal` files) plus a LLVM 15 build, and its
`IMTLSwapChainFactory` is DXMT-internal. Ours: `src/dxgi/dxgi.cpp`, PE only (no unixlib) —
factory (IDXGIFactory6 chain) and one adapter (IDXGIAdapter4: "Apple M1 Pro", vendor 0x106B,
working set as dedicated memory, budget event signalled at registration); swap chains are
delegated to `d3d12.dll`'s export `d3d12mtl_create_swapchain`, adapter facts to
`d3d12mtl_adapter_info`. It replaces Wine's dxgi in our test install (Wine's d3d11 won't work
there). Interop with DXMT's dxgi (`IMTLSwapChainFactory`) can be added when bundling with
Protium (M3).

Swap chain (`src/frontend/swapchain.cpp`, IDXGISwapChain4): back buffers are committed RT
textures; `Present` = **1 backend call**; ResizeBuffers, GetCurrentBackBufferIndex, latency
waitable event, colour space (sRGB only), fullscreen = borderless no-op.

Backend (`src/backend/present.mm`), verified against Protium's winemac.drv source:
- `dlsym(RTLD_DEFAULT, "macdrv_functions")` → `get_win_data(hwnd)` → 4th pointer = client view →
  `macdrv_view_create_metal_view(view, MTLDevice)` → `macdrv_view_get_metal_layer` → CAMetalLayer.
- Present: `nextDrawable` → render pass copying the back buffer texel-exact (MSL compiled at
  runtime by MTL4Compiler; RGBA→BGRA) → `waitForDrawable:` → commit → `signalDrawable:` →
  `[drawable present]` on the app's MTL4 queue, after a queue barrier on its earlier work.
- **Metal 4 needs `CAMetalLayer.residencySet`** (macOS 26+) used on any command buffer that
  renders into a drawable (`useResidencySet:`).
- `displaySyncEnabled` follows the sync interval. Layer formats: BGRA8 (for RGBA8/BGRA8),
  RGBA16F, RGB10A2.

**Result** (`tests/m1c_window.cpp`, Win32 window 640×480, FLIP_DISCARD ×2, 300 frames of a
moving rectangle over a cycling background): 0 Present failures, back-buffer index alternates,
all frames complete, **~120 fps with Present(1)** (the M1 Pro's 120 Hz ProMotion display),
Metal validation silent. **Window contents verified**: with `D3D12MTL_PRESENT_PROBE=1` the
backend copies drawable pixel (4,4) out of the real drawable each present; last frame =
B58 G31 R1 A255, exactly the expected background. (`screencapture` and computer-use need
Screen Recording / Accessibility permissions, not granted — the probe avoids them.)

**Wine gotcha:** without `WINEDLLOVERRIDES="mscoree=;mshtml="`, wineboot waits ~5 min on the
Mono/Gecko install prompt and later runs get killed (exit 137) while it is still updating the
prefix. `wine.mk test` now sets it (as Protium does).

Run everything: `make test` (native) and `make -f wine.mk test` (Wine: M1a, M1, M1c).

## 2026-11-26 — M1b done: Windows ARM64 programs draw through our d3d12.dll under Wine

**Result:** `build/wine/tests/m1a_clear_readback.exe` and `m1_triangle.exe` (aarch64 Windows
PE, built with llvm-mingw) pass under Protium's Wine, also with `MTL_DEBUG_LAYER=1
MTL_SHADER_VALIDATION=1`. Same numbers as native: 0 unix calls while recording, 1 per
ExecuteCommandLists, 1 per PSO. They import `d3d12mtl_debug_backend_calls`, which only our DLL
exports, so Wine's own d3d12 cannot have stood in. Run: `make -f wine.mk test`.

Toolchain and installs (user-approved):
- Homebrew: `bison autoconf gnutls libgcrypt`, then `pkgconf freetype` (configure needs them).
- llvm-mingw **20261020** ucrt-macos-universal (124 MB), sha256 `e9c13e4e…c17e` = GitHub's
  digest, in `~/projects/proton-macos-toolchain/` (clang 23.1.4).
- Wine = Protium's submodule `0xLeathery/protium-wine` @ `989127a2` (branch macos-arm64,
  shallow, 342 MB) in `refs/protium/wine`; built by `refs/protium/macos/build-wine.sh`
  (aarch64 PE side, mingw mode, ad hoc signed with the x18 entitlement) into
  `~/projects/proton-macos-build/wine-aarch64`, installed to `…/install-aarch64`.
- **Needs the macOS 27 SDK**: Wine calls `posix_spawnattr_set_4k_page_size_np` (loader/main.c,
  dlls/ntdll/unix/loader.c), absent from CLT 26.2. The user installed **Command Line Tools 27.2**
  (SDK `MacOSX27.2.sdk`, Apple clang 21.0.0). Our native build and tests pass on it too.

How our d3d12 plugs into Wine (verified in `dlls/ntdll/unix/loader.c`):
- A builtin is searched in Wine's own `dlls/` / `lib/wine` **before** `WINEDLLPATH`, so ours must
  replace Wine's `lib/wine/aarch64-windows/d3d12.dll` (Wine's kept as `d3d12.dll.wine`); its
  unixlib is the same name with `.so` in `aarch64-unix/` → `d3d12.so`.
- PE side (`src/wine/pe_main.cpp`): `DllMain` → `__wine_init_unix_call()` (winecrt0); calls go
  through `__wine_unix_call_dispatcher(__wine_unixlib_handle, code, args)`. Linked with
  `-static` (libc++ inside the DLL), `-lwinecrt0 -lntdll`, exports from `src/wine/d3d12.def`,
  marked builtin with `winebuild --builtin`.
- Unix side (`src/wine/unixlib.cpp`): `__wine_unix_call_funcs[]`, one entry per ABI call code,
  each forwarding to `d3d12mtl_backend_call`. Links only Metal/Foundation (not ntdll.so).
- **ABI note:** with mingw, `d3d12.h` declares struct-returning methods (`GetDesc`,
  `GetCPUDescriptorHandleForHeapStart`, …) in their hidden-`RetVal` form, which is how MSVC-built
  games call them. Our DLL implements that form under `_WIN32` (generated stubs keep both
  `#if` branches), so it is ABI-compatible with real games. Tests use a helper for it.
- `__uuidof` under mingw needs `dxguids.h` too; `ID3D10Blob`'s IID is declared by us.

Known: Wine prints a FreeType warning at run time (Homebrew's freetype is not on Wine's library
path; Protium bundles it in `lib/external`). Harmless for these tests.

Next: M1c (windowed present through DXMT's dxgi), and/or x86-64 test programs through FEX —
those need the loader signed with the cross-architecture entitlement (paid Apple Developer
Program) or a Protium release's signed loader.

## 2026-11-26 — M1a done: a D3D12 program draws on Metal 4 (native macOS)

`tests/m1_triangle.cpp` — plain D3D12 code: `D3D12SerializeRootSignature` (4 root constants
at b0) → `CreateRootSignature` → `CreateGraphicsPipelineState` from DXIL (built by our DXC at
`make` time, embedded) → one command list: clear, **two draws in one render pass** with
different scissors and different `SetGraphicsRoot32BitConstants`, barrier, copy to readback.
**Passed under `MTL_DEBUG_LAYER=1` and `MTL_SHADER_VALIDATION=1`**: both halves exact,
0 backend calls while recording, PSO creation = 1 backend call. M1a test still passes.

What was added:
- ABI: `ROOTSIG_CREATE/DESTROY`, `PSO_CREATE_GRAPHICS/DESTROY`; commands `SET_PSO` (+ raster
  state Metal sets on the encoder), `SET_RENDER_TARGETS` (RTV contents copied at record time,
  as D3D12 reads CPU descriptors at the call), `SET_VIEWPORTS`, `SET_SCISSORS`,
  `SET_ROOT_ARGS` (variable-length copy of the top-level argument buffer), `DRAW`.
- `src/backend/shader.mm`: **MSC loaded with `dlopen`** (`$D3D12MTL_MSC_PATH` or
  `/usr/local/lib/libmetalirconverter.dylib`), so a missing MSC fails PSO creation with an
  install hint instead of failing the DLL load. Root signature → `IRRootSignature`; per-parameter
  top-level offsets taken from MSC (refuses if its entry count ≠ parameter count). DXIL →
  metallib → `newLibraryWithData:` → `MTL4Compiler` render PSO; entry name from MSC reflection.
- `src/backend/backend.mm`: per-queue **upload ring** (1 MB shared chunks, recycled on the queue
  timeline) for root arguments and MSC draw params; one `MTL4ArgumentTable` per queue bound at
  each render encoder; indices 2 (top-level AB), 4 (draw args), 5 (non-indexed flag) set per draw.
  Render passes open on the first draw after a target change (load/store), close on
  barrier/copy/clear. Scissors clamped to the target (Metal requires it).
- `src/frontend/pipeline.cpp`: serialized root signature = private flat "D3MR" blob (1.0 and
  1.1 descs); `RootSignature`, `PipelineState`, `Blob`. Command list keeps a CPU copy of the
  top-level AB and emits it once per draw only when changed.
- Enum values crossing the ABI are `static_assert`ed on both sides (D3D12 side in the front
  end, MSC/Metal side in the backend).

Not yet (next steps in M1/M2): DXBC/RTS0 root-signature blobs from shipped games, root
signatures embedded in shaders, input layouts / vertex buffers (MSC stage-in), index buffers
(`DrawIndexedInstanced`), blending, depth/stencil, static samplers, shader-visible descriptor
heaps, compute PSOs. Then M1b (Wine build) and M1c (present through DXMT's dxgi).

## 2026-11-26 — DXC built; DXIL → MSC → Metal 4 draw verified

- With user approval: `brew install cmake ninja` (cmake 4.5.1, ninja 1.13.2).
- DXC **v1.9.2609** (commit `01b62ad4`, matches the release) cloned to `third_party/dxc-src`,
  built to `build/dxc/bin/dxc` in **3 min 20 s** (target `dxc` only; SPIR-V, tests, docs off;
  `-DCMAKE_POLICY_VERSION_MINIMUM=3.5` needed with CMake 4). Configure/build logs in `build/`.
  Produces signed-looking DXIL containers with a shader hash on macOS.
- `tests/shaders/triangle.hlsl` → `vs_6_0`/`ps_6_0` DXIL → `metal-shaderconverter
  --minimum-gpu-family=Apple7 --deployment-os=macOS --minimum-os-build-version=26.0.0` → metallibs.
- MSC reflection without a root signature: `b0` = one 24-byte `IRDescriptorTableEntry` at
  top-level AB offset 0 (`{gpuVA, textureViewID, metadata=size}`).
- **`tools/m0/msc_metal4_draw.m` — passed under `MTL_DEBUG_LAYER=1`:** metallibs loaded,
  `MTL4Compiler` builds the render PSO, full-screen triangle drawn with every pixel exactly the
  tint (64,128,255,255). Binding model proven for the backend:
  - top-level argument buffer → `MTL4ArgumentTable setAddress:atIndex:2`;
  - MSC draw params (`IRRuntimeDrawArgument`) → index 4 and the non-indexed flag (`uint16 0`)
    → index 5, written into a GPU buffer, since Metal 4 has no `setVertexBytes`. The backend will
    keep a per-submit upload ring for these and for root-parameter blocks.
  - `setArgumentTable:atStages:` with `MTLRenderStageVertex | MTLRenderStageFragment`.

**Next:** put this into d3d12mtl — `D3D12SerializeRootSignature`/`CreateRootSignature` →
`IRRootSignature`, `CreateGraphicsPipelineState` → DXIL conversion through `libmetalirconverter`
in the backend + `MTL4Compiler` PSO, and `SetGraphicsRoot*`/`DrawInstanced` in the command stream.

## 2026-11-26 — Metal Shader Converter installed and checked

Installed by the user (pkg `com.apple.metal` 1.0.1): **metal-irconverter 4.0.3**
(`ir_version.h` 4.0.3, default triple `air64-apple-macosx15.0.0`).

| Item | Where |
|---|---|
| CLI | `/usr/local/bin/metal-shaderconverter` |
| Library | `/usr/local/lib/libmetalirconverter.dylib` (universal x86_64 + arm64, `@rpath` install name) |
| Headers | `/usr/local/include/metal_irconverter{,_runtime,_ext}/` |
| Manual | `/opt/metal-shaderconverter/docs/UserManual.md` |

**License (read on disk):** `LICENSE.txt` next to both header folders is **Apache-2.0**
(© 2023-2025 Apple). That covers the headers / runtime header. **No file on disk states the terms
for the binary `libmetalirconverter.dylib`**; those were in the installer's license screen, which
is not kept. Until we have that text, plan **not to bundle the dylib**: the runtime loads it
from `/usr/local/lib` and the user installs MSC themselves (like Protium's mtld3d download).

**Facts from the manual / headers (verified):**
- Requires Argument Buffers Tier 2 (M1 Pro: yes). Supports SM 6.0–6.4 and 6.6 partially
  (64-bit atomics limited); SV_ViewID (6.1) and Sampler Feedback (6.5) unsupported; pre-6.0 limited.
- Fixed bind points: descriptor heap 0, sampler heap 1, **top-level argument buffer 2**,
  hull/domain 3, draw arguments 4, uniforms 5.
- `IRDescriptorTableEntry` = `{gpuVA, textureViewID, metadata}`, 24 bytes → our CBV/SRV/UAV heap
  entry format for M1/M2.
- Root signature structs (`IRRootParameter1`, `IRDescriptorRange1`, …) mirror D3D12's 1:1.
- **Metal 4 support:** runtime header has `mtl4argumenttable_t` / `mtl4renderencoder_t` and
  `IRRuntime4Draw*GeometryEmulation`, `IRRuntime4Draw*TessellationEmulation`,
  `IRRuntime4BindScratchBuffer` — Metal 4 paths for GS/tessellation emulation exist.
- `IRGPUFamily` includes Apple7 (M1) → `IRCompilerSetMinimumGPUFamily(…, IRGPUFamilyApple7)`.

**Smoke test** `tools/m0/msc_smoke.c` (links `-lmetalirconverter`, CLT only) — passed:
root signature {4 root constants b0, root CBV b1, SRV table t0–t3} →
top-level AB offsets 0 (16 B inline constants), 16 (8 B CBV address), 24 (8 B table pointer).

**Blocker for draws: no DXC on macOS.** Latest DXC release v1.9.2609 (2026-09-29) ships only a
Windows zip and a Linux x86-64 tarball; not in Homebrew. Options: build DXC from source
(needs `brew install cmake ninja`, user approval) — recommended; or wait for Wine and run the
Windows dxc.exe.

## 2026-11-26 — Packaging as a Steam Play tool; NotProton (researched, nothing built)

- **Mac Steam already contains Steam Play** (Linux's), switched off. Protium switches it on with one
  line in `steam_dev.cfg` (`@sSteamCmdForcePlatformType linux`) and installs tools into
  `/usr/local/share/steam/compatibilitytools.d/<tool>/` — `compatibilitytool.vdf`
  (`from_oslist windows`, `to_oslist linux`), `toolmanifest.vdf` (`commandline "/run %verb%"`-style),
  and a `run` script that gets `waitforexitandrun <game.exe>` from Steam. Each game picks its
  tool in Steam → Properties → Compatibility. (Read in `refs/protium/compatibilitytool.vdf.template`,
  `macos/steamplay-tools/`, `macos/steamplay`.)
- Protium puts D3D12 in by copying `d3d12.dll`/`d3d12core.dll` over Wine's in its bundle
  (`bundle-wine.sh`, `VKD3D_DIST`). Our `d3d12.dll` + `d3d12mtl.so` would go in the same way.
- **NotProton** (github.com/NotProtonNot/NotProton, public README read 2026-11-26; the repo could not be
  cloned non-interactively): installed with `brew install --cask notprotonnot/notproton/notproton`;
  requires paid **CrossOver** (26.3 or Preview 20260821/20261006/20261015); turns Steam Play on by
  injecting its own dylib; copies CrossOver into `~/Library/Application Support/notproton/runners/`
  and patches its ntdll. README: support for alternatives to CrossOver is "not planned"; custom
  DXMT/D3DMetal builds are only "a future update". GPL-3.0 plus other licenses.
- ⇒ "Sharing" with NotProton realistically means **side by side in Steam's tool list, chosen per
  game**, not our DLL inside NotProton's CrossOver runner (different Wine build/ABI, unsupported,
  and possibly blocked by code-signing library validation — unverified).
- Unverified: whether Protium's `steam_dev.cfg` switch and NotProton's injected dylib conflict
  when both are installed.

## 2026-11-26 — M1a part 1: no-shader D3D12 path runs on Metal 4 (native macOS)

**Decisions approved by user:** own D3D12 front end on Metal 4 (DXMT's d3d12 is reference
only), project license **LGPL-2.1-or-later** (`LICENSE`).

**Built** (`make`, CLT only): `build/libd3d12mtl.dylib` exporting `D3D12CreateDevice`.

| Piece | File |
|---|---|
| PE↔unix ABI: call codes, param structs, command stream records | `include/d3d12mtl_abi.h` |
| Metal 4 backend: device + residency set, MTL4 queue with allocator pool, stream replayer, shared events | `src/backend/backend.mm` |
| D3D12 front end: Device, CommandQueue, CommandAllocator, GraphicsCommandList, Resource, DescriptorHeap (RTV), Fence | `src/frontend/*.cpp` |
| Stub bases for every unimplemented method, generated from `d3d12.h` | `tools/gen_stubs.py` → `src/frontend/d3d12_stubs.hpp` |
| MTLPixelFormat / MTLStages numbers for the PE side, `static_assert`ed against the SDK in the backend | `src/common/*.hpp` |
| D3D12 headers for native builds | `third_party/DirectX-Headers` (Microsoft, MIT, commit `61c77189`) |

**Test** `tests/m1a_clear_readback.cpp` (`make test`, runs with `MTL_DEBUG_LAYER=1`), all passed,
validation layer silent, 0 compiler warnings:
- clear RTV → barrier → CopyTextureRegion to a GetCopyableFootprints layout → map readback: exact colour, all 64×64 pixels, two frames with allocator/list reuse;
- UPLOAD → DEFAULT → READBACK buffer copies: 4096/4096 bytes;
- **0 backend calls while recording a command list; exactly 1 per ExecuteCommandLists** (the transition-budget rule, now enforced by a test).

**Implementation notes / known simplifications (to revisit):**
- Barriers: every barrier ends the current encoder and the next encoder begins with
  `barrierAfterQueueStages:beforeStages:visibilityOptions:`; each command list starts with a full
  barrier (D3D12 state decay at ECL boundaries). Correct but coarse — refine in M5.
- Copies use `MTL4ComputeCommandEncoder` (Metal 4 has no separate blit encoder).
- One `MTL4CommandBuffer` per ExecuteCommandLists; `MTL4CommandAllocator`s recycled from a
  per-queue pool keyed on an internal `MTLSharedEvent` timeline.
- All resources use `MTLHazardTrackingModeUntracked` and live in one device residency set,
  committed lazily once per submit.
- `ID3D12Fence::GetCompletedValue` still crosses (1 call per poll) — TODO before games.
- `SetEventOnCompletion` with a Win32 event handle is not implemented (M1b needs it).
- Textures in CPU-visible heaps stay private (no texture Map); D24S8 → Depth32Float_Stencil8.
- Feature level capped at 11_1 / SM 6.0 until M2 proves bindless.

**Next (M1a part 2):** root signatures, PSOs and draws — needs Metal Shader Converter installed,
plus precompiled DXIL test shaders (DXC).

## 2026-11-26 — Decision: Metal Shader Converter for M1

- **Chosen by user:** Apple Metal Shader Converter (MSC, `libmetalirconverter`) is the DXIL → metallib
  backend for M1–M3, behind a `ShaderBackend` interface. DXMT airconv stays the fallback.
- State: **not installed yet** (checked: no `metal-shaderconverter` on PATH, no
  `/opt/metal-shaderconverter`, no pkg receipt, nothing in `~/Downloads`).
- Waiting on the user to download it (Apple ID). After install, verify before coding against it:
  1. License text in the package: may the dylib be redistributed in our bundle?
  2. Version, supported shader models / stages, minimum macOS.
  3. Header names for the root-signature API and the top-level argument buffer bind point,
     and whether its runtime header (`metal_irconverter_runtime.h`) has Metal 4 helpers or
     only Metal 3 (`useResource`) ones.
  4. Whether it links from CLT-only builds (it should: plain C API + dylib).

- Still open from ARCHITECTURE.md §8: project license, own front end vs. DXMT fork, toolchain
  installs (Xcode, `brew install meson ninja`, llvm-mingw).

---

## 2026-11-26 — M0 done, reference repos studied

### M0: environment (verified)

| Item | State |
|---|---|
| Machine | Apple M1 Pro, macOS 27.3 (build 26C5047e) |
| Developer tools | **Command Line Tools only**, `xcode-select -p` = `/Library/Developer/CommandLineTools` (CLT 26.2) |
| SDKs | `MacOSX26.2.sdk` (default), 26, 15.4, 15. **No macOS 27 SDK** — the OS is newer than the SDK; fine for Metal 4 (API_AVAILABLE macos 26.0) |
| Swift / clang | Swift 6.2.3, Apple clang 17 (clang-1700.6.3.2) |
| `metal` / `metallib` offline shader compiler | **missing** (`xcrun: unable to find utility "metal"`) — comes with Xcode + its Metal toolchain component |
| Metal Shader Converter | **not installed** (no `metal-shaderconverter`, no `/opt/metal-shaderconverter`) |
| Homebrew | present (`/opt/homebrew/bin/brew`); no meson/ninja/llvm-mingw/wine yet |
| Wine | none |
| Metal 4 headers | present in CLT SDK 26.2: `MTL4CommandQueue.h`, `MTL4CommandBuffer.h`, `MTL4ArgumentTable.h`, `MTL4Compiler.h`, `MTL4RenderPass.h`, `MTL4MeshRenderPipeline.h`, `MTL4Counters.h`, ... |

`probe_metal4.swift` (build output in `build/probe_metal4.out`):

```
name: Apple M1 Pro, unified memory yes, recommended working set 12124 MiB,
max buffer 9093 MiB, max threadgroup memory 32768 B
apple7 yes | apple8 no | apple9 no | mac2 yes | metal3 yes | metal4 yes
argument buffers tier 1 (= Tier 2) | raytracing yes | function pointers yes | dynamic libraries yes
newMTL4CommandQueue / newCommandAllocator / newArgumentTableWithDescriptor:error: /
newResidencySetWithDescriptor:error: / newCompilerWithDescriptor:error:   all yes
```

Note: `supportsRaytracing = yes` on M1 — the Metal RT API exists on Apple7 but is not
hardware accelerated. DXR stays out of scope as decided; it would be possible but slow.

**Extra M0 check, `tools/m0/mtl4_smoke.m`** (ObjC, CLT only) — exercises the exact Metal 4
path the D3D12 backend will use. All passed:

```
MSL runtime compile via MTL4Compiler: ok (42.4 ms)
MTL4 queue submit + shared-event wait: ok (1.63 ms)
compute via argument table: ok (65536/65536 correct)
render triangle: ok (center rgba=124,62,70,255 corner=0,0,0)
```

Conclusion: **Metal 4 runtime is fully usable without Xcode.** Xcode is only needed for
(a) the offline `metal` compiler (we can avoid it: runtime compile or Metal Shader Converter
emit metallibs directly), (b) building DXMT/Protium as their scripts expect, (c) Instruments /
GPU frame capture, which we will want for M4 benchmarking.

Metal 4 API names used in the smoke test, checked against the SDK headers (not memory):
`-[MTLDevice newMTL4CommandQueue]`, `newCommandAllocator`, `newCommandBuffer`,
`newArgumentTableWithDescriptor:error:`, `newCompilerWithDescriptor:error:`,
`newResidencySetWithDescriptor:error:`; `-[MTL4Compiler newLibraryWithDescriptor:error:]`,
`newComputePipelineStateWithDescriptor:compilerTaskOptions:error:`,
`newRenderPipelineStateWithDescriptor:compilerTaskOptions:error:`;
`-[MTL4CommandBuffer beginCommandBufferWithAllocator:]`, `computeCommandEncoder`,
`renderCommandEncoderWithDescriptor:`, `endCommandBuffer`, `useResidencySet:`;
`-[MTL4CommandQueue commit:count:]`, `signalEvent:value:`, `addResidencySet:`;
`-[MTL4ArgumentTable setAddress:atIndex:]`, `setTexture:atIndex:` (takes `MTLResourceID`);
encoder barriers `barrierAfterQueueStages:beforeStages:visibilityOptions:`,
`barrierAfterStages:...`, `barrierAfterEncoderStages:...` with `MTLStages` and
`MTL4VisibilityOptions {None, Device, ResourceAlias}`.

### Reference repos (in `refs/`, shallow clones)

| Repo | Commit | Date |
|---|---|---|
| 0xLeathery/protium | `84dd384a` | 2026-11-25 (Protium 0.4.2) |
| 3Shain/dxmt | `faa73e4a` | 2026-11-24 |

#### Protium — the baseline (verified by reading README, `.github/README.md`, `macos/`)

- Proton 11 Wine built as **native arm64 Mach-O**; game x86 code runs through **FEX as Wine's
  ARM64EC emulator** (x86-64) and WoW64 (32-bit). No Rosetta.
- D3D9 → mtld3d (Metal), D3D10/11 → **DXMT** (Metal), **D3D12 → vkd3d-proton → winevulkan →
  KosmicKrisp (Mesa Vulkan on Metal 4)**. That last chain is what we replace.
- All translation DLLs are built **ARM64X** with llvm-mingw: an x86-64 game is an ARM64EC
  process, so the DLL's ARM64EC half runs natively; only game code is emulated. Our d3d12.dll
  must be built the same way.
- D3D12 status in Protium: **partial** — one game (IRON NEST) runs; heavy titles untested/slow
  to load (`macos/PARITY.md`). This is a realistic benchmark target for M4 (it runs on both).
- `macos/tests/d3d12_test.c` (offscreen triangle + readback) and `d3d12_window_test.c` are
  ready-made M1 acceptance tests we can reuse (GPL-3.0, Protium's own files).
- `macos/tests/cpu_tax.c` measured transition costs (2026-11-24): FEX toggles hardware TSO
  around every syscall — `QueryPerformanceCounter` 220 ns from x86-64 vs 16 ns native. Protium's
  FEX patch 0002 lets the host exempt calls. ⇒ Every PE→unix transition is costly from an x86
  thread; our design must make **no unix call per D3D12 API call**, only per submit/present.
- **Signing constraint:** x86-64 and 32-bit programs need the loader signed with
  `com.apple.developer.cross-architecture-support` (4K pages, memory below 4 GB, HW TSO). That
  needs a **paid Apple Developer Program** membership + provisioning profile. Ad-hoc signing
  works only for native **aarch64 Windows** programs ("without it ... x86-64 ones crash",
  `bundle-wine.sh`). ⇒ M1/M2 test programs will be built as **aarch64 Windows PE** so they run
  under an ad-hoc Wine with no FEX.
- Build stack: Xcode + Metal toolchain, Homebrew, llvm-mingw 20261020 (ucrt-macos-universal),
  meson, ninja, LLVM 15 (for DXMT). Builds go to `~/projects/proton-macos-build`.

#### DXMT — studied for bridge and shaders (details in `ARCHITECTURE.md`)

- **DXMT already has an experimental D3D12 front end** (`src/d3d12`, ~11k lines, built only with
  `-Denable_d3d12=true`; Protium builds it with `false`). It reports FL 11_1, SM 6.0, binding
  tier 2, heap tier 2. It is on **Metal 3** (no `MTL4` symbol anywhere in the tree).
- **DXMT forbids AI-generated contributions** (`AGENTS.md`, `CONTRIBUTING.md`). So this project
  cannot be developed as patches to send upstream to DXMT; we may study it and report findings.
- License LGPL-2.1+. Reusing DXMT code makes that code LGPL in our tree (fine if we choose a
  compatible license — see open decisions).
- Shader path: own converter **airconv** (DXBC and DXIL → AIR/LLVM bitcode via LLVM 15 →
  metallib written by `metallib_writer.cpp`), no Apple Metal Shader Converter.

### Metal Shader Converter (MSC) — status: **unverified**

- Not installed. Download needs an Apple ID at developer.apple.com/metal/shader-converter.
- Its redistribution license is **not published on the web**; the terms ship in the package.
  A developer-forum thread asking exactly this is unanswered. Must read the license in the
  download before deciding to bundle `libmetalirconverter.dylib`.
- Version / SM coverage / Metal 4 argument-table support also to be checked from its headers
  after download, not assumed.

### Decisions so far

1. **Write our own D3D12 front end with a Metal 4 backend, not a fork of DXMT's d3d12.**
   Reasons: DXMT's d3d12 targets Metal 3, cannot accept our changes upstream, and would diverge.
   We reuse DXMT's **dxgi.dll** (swap chain / present, already shipped by Protium) and treat its
   d3d12 as a design reference. (Pending your confirmation — see ARCHITECTURE.md §7.)
2. M1 test programs are **aarch64 Windows** binaries, to avoid the FEX signing requirement until M3.
3. Command recording in PE (ARM64EC/ARM64) user mode into a flat command stream; **one unix call
   per `ExecuteCommandLists` / `Present`**, where the unix side encodes Metal 4.

### Open questions / to verify

- [ ] MSC license, version, supported shader models, how its root-signature layout maps to a
      Metal 4 argument table (needs download).
- [ ] Whether a hardened-runtime, team-signed loader (Protium's notarized release) will load
      our ad-hoc-signed `*.so` (library validation). Determines whether we can test x86 games
      by dropping DLLs into a Protium release instead of building our own signed Wine.
- [ ] DXC (to compile HLSL test shaders to DXIL) on macOS: official release binaries or build.
- [ ] How DXMT's dxgi expects a D3D12 device/queue for swap chain creation (interface it
      queries) — needed for M1 windowed present.

## 2026-11-28 — Fixed: the "slow mode" (3.5-4 fps) was typed buffer views not 16-byte aligned

**Symptom** (since 2026-11-27, about 1 run in 4): Expedition 33 slides to 3.5-4 fps. The slowest
submit is always the GPU skin cache, ~206-217 ms: SkinCacheUpdateBatchCS plus 2 MainCS
(recompute tangents).

**Cause:**
- Recompute tangents loops `for (j < count)`, with the count read from the typed buffer
  `DuplicatedIndicesIndices`.
- Metal texture-buffer views must start 16-byte aligned (`minimumTextureBufferAlignmentForPixelFormat`
  is 16 for every format on the M1 Pro). The backend created unaligned views at the aligned start
  and stored the element offset in the descriptor metadata (`IRDescriptorTableGetBufferMetadata`),
  but MSC never applies it.
- So the shader read shifted data. UE sub-allocates these buffers, so the pair (count, start)
  shifted and the count became a start index: thousands of iterations per thread.
- `tests/m3_formats` with `FORMATS_FIRST=1, 2, 3 or 5` reproduced it: 256 of 256 values wrong.

**Fix** (on by default; `D3D12MTL_TYPED_OFFSET=0` turns it off; needs libdxcompiler.dylib):
- `buffer_view_create`: the view starts aligned, and its width is `16 k + offset` (the smallest
  k that covers the view and stays inside the buffer). The offset is thus stored in the width's
  low 4 bits.
- `dxil_patch.cpp rewrite_typed`: every bufferLoad, bufferStore, atomicBinOp and
  atomicCompareExchange on a TypedBuffer handle adds `getDimensions().width & 15` to its index.
  - Handles come from annotateHandle (SM 6.6) or from createHandle plus `!dx.resources`.
  - Only containers whose PSV0 lists a typed buffer are rewritten (SM 5.x: after conversion).
  - Shader cache key "tbo 4".
- Side effects:
  - Reads up to 15 elements past the view's end return neighbouring data instead of 0.
  - GetDimensions on a typed buffer returns the encoded width.
- Tests: `make test` now runs m3_formats with FIRST=4 and FIRST=3 (unaligned); all pass.
- Game: the config that hit slow mode before (`r.ViewDistanceScale=0.5`, run vdB: 3.5 fps)
  now runs at 31.8 / 12.1 / 35.1 / 12.2 fps, with no submit over 40 ms in the skin cache,
  0 GPU errors and a correct picture.

**Also found:**
- `r.SkinCache.Mode=0` / `RecomputeTangents=0` were workarounds, no longer needed.
- `sg.ResolutionQuality` has no effect (Expedition 33 ignores `sg.*`). The render scale comes
  from `CurrentSelectedUpscaler` / `CurrentSelectedUpscalerQualityMode` in
  GameUserSettings.ini (FFXFSR4TemporalUpscaling, mode 2).
- `CurrentSelectedFrameGenerationMode=1` loads amd_fidelityfx_framegeneration_dx12.dll, but fps
  is unchanged (FG not active). With `r.FidelityFX.FI.Enabled=1` forced, that run hit the slow
  mode (before this fix). Still open.
- The heavy view (looking into the greenhouse, 12 fps) is GPU-bound on the number of draws:
  ~16,600 ExecuteIndirect plus direct draws per frame, against ~5,400 in the light view. The
  base-pass submits take 17.5 + 10.9 + 8.3 + 9.7 ms.

**fsr4-native-macos** (github.com/UzenUPoZiTiV4ik/fsr4-native-macos):
- It runs FSR 4.1.2 INT8 Lite in Metal and replaces the MetalFX temporal scaler that D3DMetal
  (CrossOver/GPTK) uses for DLSS. It also has an "ANR" frame-generation runtime.
- The model weights must be imported from AMD's `amdvkffx64.dll`.
- On M1-M4 it runs a SIMD half path. Measured only on an M5 forced to SIMD: Lite ~5 ms at
  1080p. An M1 Pro is several times slower, so expect well over 10 ms per frame: more than it
  saves.
- It hooks D3DMetal's MetalFX, not D3D12, so it does not apply to d3d12-metal as is.
- Not pursued.

## 2026-11-28 — MetalFX upscaling, ExecuteIndirect CPU cost, per-thread DXC, where the busy view's time goes

**MetalFX in place of FSR 3.1** (`D3D12METAL_METALFX=1`, now on in this Mac's Steam tool config):
- Expedition 33 loads `amd_fidelityfx_upscaler_dx12.dll` from its Binaries folder. The DLL has
  five exports (`ffxCreateContext`, `ffxDestroyContext`, `ffxConfigure`, `ffxQuery`,
  `ffxDispatch`).
- `src/ffx_metalfx/upscaler.cpp` is an x86-64 drop-in built by `x64.mk`. It answers the
  render-size and jitter queries as FSR does (Halton 2/3, phase count 8·ratio²). It records the
  upscale with `SetPrivateData(D3DMTL_METALFX_GUID)` on the game's command list
  (`include/d3d12mtl_metalfx.h`).
- The backend (`metalfx_upscale`):
  - keeps one `MTL4FXTemporalScaler` per format and size, with input-content scaling on;
  - an empty compute encoder waits for all earlier work and updates an `MTLFence`; the scaler's
    `fence` property makes MetalFX's own encoders wait for it;
  - our next encoder's queue barrier orders what follows.
- The Steam tool copies the DLL into the game folder (the original becomes `.orig`, and is put
  back when the option is off).
- Expedition 33, same save: 35.4 / 12.7 / 39.6 / 12.9 fps against FSR's 32 / 12.3 / 35.3 / 12.4.
  Colour format 92, depth 260, motion 65 (RG16Float), output 115. The picture is sharp, with no
  smearing.

**ExecuteIndirect CPU cost** (`build/m5_drawbench`, 20,000 one-pixel draws):

| | before | after |
|---|---|---|
| direct draws | 0.44 µs | 0.44 µs |
| ExecuteIndirect draws | 4.09 µs | 0.47 µs |
| native Metal 4 (direct or indirect) | 0.14 µs | |

- The GPU cost per ExecuteIndirect draw was always ~0.25 µs. The rest was CPU:
  `execute_indirect` searched `hoisted_` linearly for every command, so a pass with n
  ExecuteIndirect calls cost O(n²). It is now a cursor.
- All hoisted pre-passes of a pass also run as one 2D dispatch (`ei_prepare_batch`: row = one
  ExecuteIndirect) instead of one dispatch each.
- Expedition 33: CPU in submits 21.4 → 15.1 ms per frame. The fps is unchanged, because the
  game is GPU-bound.

**DXC per thread:**
- The typed-offset rewrite made every shader with a typed buffer go through DXC, behind one
  mutex. Lies of P's first launch after the cache key changed spent 971 s of CPU on 5,233
  shaders and did not reach the menu within the test.
- `dxc()` now gives each thread its own library, compiler and assembler (`DxcCreateInstance`
  found once). Next run: 9,646 shaders in 614 s of CPU (64 ms each instead of 186 ms), spread
  over all cores.
- The third run took everything from the cache: 26.8 fps at the test spot, 0 GPU errors.

**Where the busy view's time goes** (Expedition 33 looking into the greenhouse, ~77 ms per frame,
GPU-bound):
- Render scale 59 % → 33 % (Ultra Performance): +6 %.
- Cascaded shadows instead of virtual shadow maps: +2 % (+6 % in the light views), but the
  glass-house shadows on the floor are lost. Not enabled.
- Per-draw GPU overhead is small (benchmark above), so the time is real geometry: Nanite fallback
  meshes.
- Nanite (emulated) plus cascaded shadows: 17.5 fps here and 24 in the light views.
- Nanite A/B with and without the typed-offset fix, 2 runs each:
  - with the fix: one run fine, one froze after the first view;
  - without it: one run fine apart from a slow-mode view, one froze.
  - So Nanite freezes or quits about half the time either way. The typed fix is not the cause.
    Some Nanite frames also show garbage triangles in the sky. Still open.

**Also:**
- `D3D12MTL_SKIP==NAME` matches an entry name exactly ("CS" would otherwise skip every "MainCS").
- `tests/m5_drawbench.cpp` is the draw-cost benchmark. It is not part of `make test`.
- README.md is rewritten for publishing, and docs/HUONG-DAN.md is brought up to date.
- Retested after all of this:
  - `make test`, `make -f wine.mk test` and `make -f x64.mk test` all pass;
  - Expedition 33 runs with MetalFX;
  - Lies of P runs (after its shader recompile).

## 2026-11-28 — MoltenVK's techniques against this layer (Vulkan → Metal lessons for D3D12 → Metal 4)

| MoltenVK | Here | Verdict |
|---|---|---|
| `MVK_CONFIG_SHOULD_MAXIMIZE_CONCURRENT_COMPILATION` (`MTLDevice.shouldMaximizeConcurrentCompilation`) | now set at device creation (`D3D12MTL_MAX_COMPILE=0` turns it off) | On this M1 Pro, `maximumConcurrentCompilationTaskCount` is 10 with or without it. Harmless; may help on other Macs. |
| Descriptor sets → Metal argument buffers (`MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS`) | MSC's descriptor tables in shared `MTLBuffer`s, Metal 4 argument tables, residency sets | Already the same model (tier-2 argument buffers, bindless). |
| Render-pass load/store ops → Metal load/store actions (TBDR bandwidth) | Clears become load actions (deferred clears). `DiscardResource` was a no-op. `BeginRenderPass` honours CLEAR but not DISCARD. Every pass stores. | D3D12 games give fewer hints than Vulkan render passes. Counters added (`hint: DiscardResource / BeginRenderPass / … called N times`) to see whether Expedition 33 gives any before implementing DontCare loads and stores. UE5's D3D12 RHI is expected to use neither (no render-pass API, and the transient allocator, which would discard, is off). |
| `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS`: encode Metal commands while the app records, on the app's threads | The command stream is replayed into Metal at `ExecuteCommandLists`, on the submit thread (13-15 ms per frame in Expedition 33) | **Biggest CPU lever left.** Metal 4 command buffers can be encoded on any thread and committed later. Needed: replay at `Close()` into a per-list `MTL4CommandBuffer`, with a per-list argument table and upload allocator, and with queue barriers as now. The game is GPU-bound in the measured scenes, so no fps now; it matters in CPU-bound scenes and with frame generation. Not started. |
| `MVK_CONFIG_USE_MTLHEAP`: Vulkan memory aliasing on `MTLHeap` (placement heaps) | Placed resources get memory of their own, so UE needs `-rdgtransientallocator=0` | **Memory lever.** Placement heaps (`MTLHeapTypePlacement`) would let placed resources alias. Then UE's transient allocator could stay on: less Metal memory, and fewer textures created and zeroed per frame. Not started. |
| Fast math (`MVK_CONFIG_FAST_MATH_ENABLED`) | Metal libraries come from MSC as metallib. Fast math is a front-end flag (`MTLCompileOptions.mathMode`) for MSL source, and MSC has no such option. | Not applicable. |
| Indirect draws: compute pre-pass into Metal indirect layouts | Same design. Now one batched dispatch per render pass, with a cursor instead of a search (0.47 µs per ExecuteIndirect, CPU). | Done. |
| Swapchain: `maximumDrawableCount`, `displaySyncEnabled` | present.mm | Unchanged. |

## 2026-11-28 — Lies of P skin cache off by default; MetalFX frame generation works

- These runs used our MetalFX DLL in place of Lies of P's FSR 3 and gave 22-29 fps, against 27-31
  in earlier runs. To check with an A/B (`-dxm-no-metalfx`); the Mac had been under test load for
  hours.
- **Skin cache slow mode:**
  - `SkinCacheUpdateBatchCS` loops `InputWeightLookupStream[v] & 255` times (normally 4-8 bone
    influences). Garbage there gives up to 255 iterations per vertex, which is the 210 ms frames.
  - Metal 4 buffer copies with odd offsets and sizes are exact (standalone test), so the copy path
    is not it.
  - The Steam tool now sets `r.SkinCache.Mode=0` for UE5 (`-dxm-skincache` keeps the skin cache).
    An earlier run with Mode=0: 32.0 / 12.3 / 35.2 / 12.0 fps, normal picture.
- **MetalFX frame generation:**
  - Lies of P: 45-49 fps shown, 23-25 rendered; 0 GPU errors; the generated frames look right.
  - Expedition 33 creates no frame-generation context, with AMD's DLL or ours. It did not with
    `CurrentSelectedFrameGenerationMode=1`, borderless mode, or `r.FidelityFX.FI.Enabled=1` either.
- **Hint counters:** Expedition 33 never calls `DiscardResource`, and has no render passes with
  discard ending accesses.
- **FEX multiblock + `FEX_SMCCHECKS=0`:** 35.2 / 12.9 / 39.6 / 13.0 fps, unchanged (GPU-bound).
- **Live sample in gameplay:** GPU 100 % busy; the game uses about 3.4 of 10 CPU cores.

**Lies of P, MetalFX against its own FSR 3** (Quality, no frame generation, alternating runs on a
warm Mac):
- MetalFX: 22.6 and 22.9 fps. FSR 3: 21.1 and 21.0 fps. So MetalFX is about 8 % faster.
- The lower level than earlier (27-31) affects both, so it comes from the Mac's state.
- MetalFX stays the default for every game (the user's decision).

## 2026-11-28 (evening): user bug list: black scene, Cyberpunk, Wine leftovers, HDR

- **Lies of P black scene under the UI** after switching apps or modes:
  - the MetalFX scaler was sized from the upscale command's output size (1728x1120) rather than
    the output texture (1728x1117). After a window change the scaler wrote nothing.
  - Sizes now come from the textures; at most 4 scalers are kept.
  - Expedition 33 showed the same 1120 size.
- **Exit crash** `mutex lock failed: Invalid argument`: static mutexes were destroyed at exit while
  game threads still presented. Every shared mutex and container in the back end is now allocated
  once and never destroyed.
- **Cyberpunk 2077** (REDengine, not UE) hit a 120 s engine watchdog in `AsyncMaterialCompiler`
  with no PSO created. Fixes, all generic:
  - `WriteBufferImmediate`: a one-thread kernel writes the values to GPU addresses in order.
  - `ID3D12PipelineLibrary1`: pipelines stored by name for the run. The serialized form is an
    8-byte header (Metal caches pipelines itself); foreign blobs return
    `D3D12_ERROR_DRIVER_VERSION_MISMATCH`.
  - MSAA 8x (Apple7 has 1/2/4) becomes 4x for textures and pipelines alike.
  - Dual-source blending with several render targets made Metal abort the process. Source1
    factors become Source0 when more than one attachment is bound, and on attachments > 0 always.
  - `ClearRenderTargetView` with rects (6,770 per run): a draw per rect with a scissor (float,
    uint and sint pipelines). A pending deferred clear is flushed first; before this fix it could
    land after the rect clear.
  - Result: it reaches the CD PROJEKT RED user agreement (~117 fps in menus), 5 minutes without
    errors. The agreement is the user's to accept.
- **Wine leftovers:** the Steam tool no longer `exec`s the launcher. It waits for it, then runs
  `wineserver -k` for the game's prefix, on exit and on Steam's Stop (TERM/INT/HUP trap).
- **GPU tools services** are macOS's, started by the Metal HUD and Xcode, not by the layer.
- **CoreAudio:** Protium's Wine already uses `winecoreaudio.drv` (CoreAudio); nothing to add.
- **HDR:**
  - `IDXGIOutput6::GetDesc1` reports HDR10 (P3 primaries, 1600 nits peak, 1000 full frame) when
    the main screen has EDR headroom. It is read through `NSScreen` via the runtime, because
    AppKit is only loaded inside Wine.
  - Swap chains take HDR10 (10-bit or FP16) and scRGB (FP16). `SetColorSpace1` sets the
    CAMetalLayer colour space (ITU-R 2100 PQ or extended linear sRGB) and turns EDR on.
  - `D3D12MTL_HDR=0` / `-dxm-no-hdr` turns it off. Tested in `m1c_window` under Wine.
- **Expedition 33 frame generation greyed out:**
  - The game never queries frame generation (our DLL now logs to `<game log>.ffx`).
  - Its settings name FG per vendor (`Setting_FrameGeneration_AMD/NVIDIA/INTEL`). With
    `D3D12MTL_VENDOR_ID=0x1002` (`-dxm-vendor-amd`) it creates the FG swap chain through our DLL.
  - FFX swap-chain contexts now hold a reference to the swap chain, as AMD's do. Without it,
    `ResizeBuffers` reached a dying swap chain.
  - After that the main thread hangs after loading (the UE hang detector fires). Still open; the
    flag stays experimental.
- **Testing note:** `tools/run_game.sh` must get `D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1`
  for UE5, as the Steam tool sets them. Without them Expedition 33 rejects D3D12, falls back to
  DXMT's D3D11 and stops at a dialog.


## 2026-11-29: the "stuck Load game?" was the test script; FG swap-chain command list

- **Expedition 33 under a spoofed vendor loads saves.** The "Load game?" dialog needs one Enter more
  than the old key script sent (it opens on the second press, Confirm is preselected). With Low
  settings re-keyed to the vendor's hardware profile (`UserConfigHardwareProfile=UnknownARMCPU6569930`
  + vendor ID in decimal: 4203 Apple, 4318 NVIDIA, 4098 AMD), the game loads into gameplay with:
  - vendor NVIDIA + FSR setting: greenhouse 12.4 fps, no GPU error;
  - vendor NVIDIA + **DLSS → MetalFX** (`nvngx.dll`): 988×616 → 1280×800, greenhouse 11.0 fps,
    correct picture, no GPU error;
  - vendor AMD + frame generation on: gameplay reached, no hang (11.7 fps rendered).
- One DLSS start (of two) hit a GPU timeout on submit 40-41, right after the first MetalFX scaler
  was made (a 4.2 s submit of eye adaptation and velocity passes). The rerun was clean; it looks
  like the intermittent start-up stall seen before, not DLSS. Watch for it.
- Test script: scratchpad `e33nv.sh` (`VENDOR`, `DLSS`, `UPSCALER`, `FG`, `PLAY`), with a watchdog
  that also stops Wine; `keysend.exe list` prints every top-level window (to look for hidden
  dialogs: there were none).
- **Why E33 frame generation never generated:** with FG on, Unreal's FFX plugin asks the FG swap
  chain for its interpolation command list (`QueryDescFrameGenerationSwapChainInterpolationCommandListDX12`)
  every frame and does nothing more when that fails: no prepare, no FG dispatch. Our DLL now hands
  out a real command list on the game queue (3 allocators, a fence) and runs it at the FG
  dispatch that names it, or at the next query.

## 2026-11-29: Nanite quits: a Steam-tool cvar, not the layer (bisecting)

Runs: same save, Apple vendor, Nanite emulated, load + 2 min of camera turns (`keysend mouse`).
- With the Steam tool's Engine.ini (Nanite pool 256 MB): 1 of 3 quit.
- Same ini, game-default Nanite pool: 2 of 2 quit. So the 256 MB pool is not the cause.
- **No Engine.ini at all** (Nanite still on, the game's own defaults): 0 quits in 6 runs (2 of them
  with camera turns, 4 earlier ones without).
- The crash site, disassembled (`SandFall-Win64-Shipping.exe`):
  - `+0x3B81420` walks the pending page requests (12-byte entries at `this+0x4B0`).
  - It looks each resource up by `RuntimeResourceID & 0x1FFFF` and an exact ID check.
  - It passes the resource's page base (`+0xC`) to `+0x3B7F2D0`. That function walks the
    page's dependencies and calls `+0x3B80770` with `index = dependency + base`.
  - That function reads `table[index]` (8-byte entries at `this+0x3F0`). It faults when the
    base is invalid, for example a resource that is registered but whose root pages are not
    installed yet.
- **Counting correctly matters.** Some crashes leave the process alive: the game's crash handler
  (`RtlQueryProcessDebugInformation` in the log) hangs, which looks like a freeze. A run counts as a
  crash when it quits, runs the crash handler, or overflows its stack. Results so far (2 min of
  camera turns each):

  | configuration | crashed |
  |---|---|
  | Steam tool Engine.ini (pool 256 or default), or its GI/shadow/pool half | 7 of 9 |
  | no Engine.ini | 0 of 3 |
  | Steam tool Engine.ini + `D3D12MTL_NANITE_CHECK=1` | 0 of 4 |

- **`D3D12MTL_CRASH_INFO=1`** (new, dxgi.dll) caught the crash:
  - an access violation at `+0x3B8078E`, on the streaming thread;
  - the dependency index read from the page's dependency list was `0x7C369C80`. That is a heap
    pointer: the memory at it begins with a vtable (`0x146E6CF98`). So the list being read was
    already freed and reused;
  - the `FResources` behind it (`rsi`) was mostly zeros.
- **The bad request, caught** (`D3D12MTL_NANITE_CHECK=1 D3D12MTL_NANITE_MGR=1494d3968`: the
  streaming manager's address from the crash registers; the exe has no ASLR). Each request is checked
  against the game's resource table, read with `vm_read_overwrite`. In 2 of 8 runs exactly one
  request in a readback was out of range, and both runs crashed right after:
  - `{id 0x2f, page 120, 6 pages}` for a resource of 16 pages;
  - `{id 0xf0, page 45, 6 pages}` for a resource of 2 pages. Its neighbour is a valid
    `{0xf0, page 1}`, and no other request in the buffer has the same page field, so this is not
    two lanes sharing a slot.
- How Unreal makes IDs (disassembly at `+0x3B7ED21`): `RuntimeResourceID = generation8 << 17 | slot`.
  The 8-bit generation is bumped on every allocation of the slot. Both bad requests have
  generation 0, so the resource is new and its ID is not a recycled one.
- So the GPU computed page ranges for a freshly added resource from hierarchy data that is not
  its own. That points to the range's previous owner, or to an upload that had not landed yet.
- `tests/m4_waveappend`: Unreal's wave-aggregated append (`WaveInterlockedAddScalar_`) in
  divergent loops gives every record its own slot here (8 frames × ~600k records), so the
  translation of the wave ops is not the cause.
- **The fix (on by default for this build of the game):** d3d12.so filters Nanite's request
  readbacks before the game may read them. Requests whose page range is outside their resource
  get the ID `~0`, which Unreal itself skips.
  - It turns on only when the game's code matches: 22 bytes at `0x143B7FE08` (the start of the
    request processing). The manager is then at `0x1494D3968`. Any other build leaves it off.
  - Ordering: each copy into a CPU-visible buffer is noted. While such a copy is unfiltered, the
    queue's fence signals go through a private event: the queue signals it after all earlier work,
    and a listener (QoS user-interactive) filters the finished readbacks, then sets the game's
    fence from the CPU. Later signals follow the same path until it drains, so none overtakes it.
  - Cost: the first version read the game's table with ~4 `vm_read` calls per request
    (~9000 requests a frame), which took the busy view from 13.9 to 10.4 fps. One read of the
    table per scan plus a per-resource cache brought it back (14.0 fps).
  - `D3D12MTL_NANITE_FIX=0` turns it off. `D3D12MTL_NANITE_MGR=<hex>` names a manager by hand for
    another build.

## 2026-11-29: roadmap check (barriers, store actions, encoders), measured before building

Expedition 33, busy greenhouse, DLSS → MetalFX, `D3D12MTL_PROFILE=1` (new counters), per 2 s
(about 24 frames):
- **Encoders:** 4739 (about 197 a frame, 70 of them render passes). GPU busy 87 %.
- **What began each encoder:**

  | reason | count |
  |---|---|
  | first of a command list | 1198 |
  | after an application barrier | 1858 |
  | no application barrier: render → render | 240 |
  | no application barrier: render → compute | 313 |
  | no application barrier: compute → render | 830 (mostly our hoisted ExecuteIndirect pre-passes) |
  | no application barrier: compute → compute | 277 |

- **Store actions:**
  - 2499 attachments stored.
  - 0 of them cleared later in the same list with no work in between.
  - 23 cleared with work in between. That work could have read them through descriptors, which
    the command stream does not show.
  - Unreal sends no `DiscardResource`. **A store → DontCare look-ahead has nothing safe to
    remove: not built.**
- **Microbenchmark** (`tests/bench/encoder_bench.mm`), 200 small compute dispatches:

  | | per dispatch |
  |---|---|
  | separate encoders, no barrier | 27–41 µs |
  | separate encoders, full queue barrier | 33–54 µs |
  | separate encoders, dispatch→dispatch queue barrier | 36–54 µs |
  | **one encoder, in-encoder barriers** | **7–31 µs** |

  - A queue barrier adds only 6–16 µs.
  - The encoder itself is the cost: on M1 each encoder start costs about 20–25 µs more than a
    dispatch inside one encoder.
  - So **narrow barriers (roadmap task 1) can win at most ~70 × 10 µs ≈ 0.7 ms of an 82 ms frame**,
    with the GPU-hang risk seen before. Not built.
  - The lever is fewer compute encoders. For example, continue a compute encoder across command
    lists of one submit (about 50 lists a frame start one), with an in-encoder barrier for the
    list boundary.
- **Bug found while measuring:** the Nanite request filter decided once, at the first queue signal,
  whether the game is known. In one run that check failed and the filter stayed off for the whole
  session (the game crashed in the old way). It now checks again every 0.5 s, for up to 5 minutes,
  until the game matches.
- **Continuing a compute encoder across command lists (on by default, `D3D12MTL_LIST_MERGE=0` turns it off).**
  - One Replayer now serves a whole submit. A compute encoder open at the end of a list stays
    open for the next list. The list boundary becomes an in-encoder barrier
    (Dispatch|Blit → Dispatch|Blit): everything before that encoder was already ordered by the
    queue barrier the encoder began with.
  - `tests/m4_listmerge`: 8 lists in one ExecuteCommandLists, each reading the other buffer in
    reverse. With the in-encoder barrier removed, 10 of 10 runs are wrong (~200k of 1M elements),
    so the test does catch a missing order. With it, 0 of 10.
  - Expedition 33, busy view, 2-minute sessions: about 470 lists per 2 s continue an encoder (~20 a
    frame). GPU time per frame was 66.8 and 69.4 ms with it, 71.0 ms without; 12.74 and 12.38 fps
    with it, 12.12 without. That is a 2–6 % gain, the size the microbenchmark predicts.
- **Placed resources in MTLHeaps (roadmap task 3), `D3D12MTL_HEAP_ALIAS=1`:**
  - An ID3D12Heap becomes an `MTLHeapTypePlacement` heap (untracked, resident as a whole).
  - Buffers and textures go to their D3D12 offsets.
  - `GetResourceAllocationInfo` reports Metal's size and alignment for textures
    (`heapTextureSizeAndAlignWithDescriptor`, through the new `D3DMTL_CALL_TEXTURE_SIZE`).
  - Placed textures are not zeroed, because a zeroing clear would wipe aliases.
  - `tests/m4_heapalias`: buffers and textures at the same offset share memory, and a neighbour
    placed at the reported offset does not overlap.
  - Expedition 33 with aliasing and the transient allocator off: loads and plays (12 fps).
  - **With the transient allocator on** (`-dxm-transient`, no `-rdgtransientallocator=0`):
    - Unreal calls DiscardResource 10,000+ times, so discard hints (task 2) would matter then.
    - The game crashes while loading: Unreal's transient allocation (`+0x29F6C00` → `+0x20A74A0`,
      64 KB alignment) returns null, and `+0x2B56EE6` reads it.
    - Not solved. The Steam tool flag stays experimental and is off by default.
- **The Nanite filter could miss the game:** Wine maps the executable at its preferred
  0x140000000 only when that range is free. In some runs it was elsewhere, the absolute addresses
  missed, and the game crashed in the old way. The device now reports `GetModuleHandle(nullptr)`
  (`d3dmtl_device_create.exe_base`), and the profile holds RVAs.

## 2026-11-29: pipelines compiled in the background (roadmap module 2); review of the other proposals

**Async PSO creation (on by default, mode 1).**
- `Create*PipelineState` copies the shader bytecode and input layout (the game may free them
  when the call returns) and runs MSC + the Metal pipeline compile on a pool of worker threads
  (QoS user-initiated; half the cores, 2–6, `D3D12MTL_PSO_THREADS`).
- The call waits up to 8 ms (`D3D12MTL_PSO_GRACE_MS`). A pipeline ready by then is returned as is,
  which covers a warm shader cache. Otherwise the game gets a proxy.
- In replay, a proxy is resolved at SetPipelineState: the command list waits for it. Results are
  the same as with synchronous creation; only the compile overlaps the game's own work.
- **Mode 2** (`D3D12MTL_ASYNC_PSO=2`) instead skips draws of a still-compiling graphics pipeline
  that writes no UAV. It is not the default: one-off draws (Unreal drew its colour-grading LUT
  once; a skipped draw there stays black) would be lost.
- `D3D12MTL_SYNC_PSO=1` (or `D3D12MTL_ASYNC_PSO=0`) is the old synchronous path. The trace/skip
  debug options force it too.
- A proxy released while it compiles waits for its job in `pso_destroy`. The frontend releases the
  root signature only after that.
- Tests:
  - `tests/m4_asyncpso`: 8 pipelines used right after creation give exact results; pipelines
    released while compiling do not crash.
  - The whole native suite also passes with `D3D12MTL_PSO_GRACE_MS=0`, so every pipeline goes
    through the background path.
- Expedition 33, **cold shader cache** (fresh `D3D12MTL_CACHE_DIR`), launch to title:

  | | synchronous | background |
  |---|---|---|
  | longest frame | 13.6 s | 11.7 s |
  | MSC CPU time | 145 s | 107 s |
  | not ready in 8 ms | — | 3171 of 3736 |
  | command lists that waited | — | 23 (3.3 s) |

  Unreal itself waits for its PSO precache on the loading screens, so the gain is modest.
- **Warm cache**, gameplay: 10 of 4668 not ready in 8 ms, 0 waits, 12.3 fps (as before), correct
  picture.

**Review of the other proposals against the code and measurements:**
- *Memoryless render targets (module 1).*
  - A memoryless texture must be created memoryless, and lives only inside one render pass (load
    and store DontCare/Clear).
  - D3D12 resources are created before their use is known, and Unreal does not use D3D12 render
    passes. The look-ahead found 0 stored attachments that could be dropped safely.
  - Only feasible together with the transient allocator and its DiscardResource calls, which
    still crash (see above). Not built.
- *ExecuteIndirect empty-draw compaction.*
  - Unreal's ExecuteIndirect has one command per call (40,536 calls = 40,536 commands per 2 s).
  - The CPU encodes `max_count` indirect draws anyway. Dropping empty ones would need indirect
    command buffers encoded on the GPU. Nothing to gain here.
- *Residency.* One `MTLResidencySet` per device is attached to every queue already; nothing is made
  resident per encoder.
- *MetalFX output straight into the drawable.*
  - The upscale output is a game texture: the game draws its UI over it and copies it to the back
    buffer itself.
  - Our present copy (back buffer → drawable) is ~15 MB a frame, about 0.1 ms on an M1 Pro.
  - The motion vectors are the game's own RG16Float.
- *UPLOAD → DEFAULT copies as aliases.* This changes D3D12 semantics: the copy reads the upload
  memory when the GPU runs it, and the game may refill its ring after that. The copies are small.
  Not built.
- *FP16 promotion in pixel shaders.* Lies of P with DXBC min16 precision at 16 bits (2026-11-28):
  no gain (22.8 vs 22.6 fps). A forced FP16 rewrite would also change HDR lighting and depth
  reconstruction. Not built.
- *Dropping mip 0 of 4K textures in the layer.* This breaks subresource numbering for copies, views
  and UAVs. Unreal's texture streaming pool (`r.Streaming.PoolSize`, already 1500 MB on 16 GB Macs)
  is the right lever.
- *Buffer sub-allocation.* Unreal's D3D12 RHI already pools its buffers (few creations during play).

## 2026-11-29: UAV counters (append/consume) implemented; large bindless tables verified (roadmap module 3)

- **UAV counters.**
  - Until now `CreateUnorderedAccessView` ignored `pCounterResource` and logged "not implemented".
  - Metal Shader Converter reads a UAV's counter as element `textureViewOffsetInElements` of an
    R32Uint texture buffer bound as the descriptor's texture view
    (`IRRuntimeCreateAppendBufferView` in `metal_irconverter_runtime.h`).
  - D3D12 keeps the counter in another buffer at `CounterOffsetInBytes` (4096-aligned). The UAV
    descriptor now gets a one-element R32Uint view of that buffer (`Resource::typed_view`): its
    resource id as the texture view, its element offset in the metadata, typed bit clear.
  - `tests/m4_uavcounter`: 65,536 threads, AppendStructuredBuffer and IncrementCounter on two
    UAVs whose counters share one buffer (offsets 0 and 4096). Counters 21846 and 13108 as
    expected, every record present once, over 3 runs with the counters reset by a copy.
    Passes under the Metal debug layer.
- **Large and unbounded descriptor tables need no change.**
  - Heaps are shared buffers sized by `NumDescriptors`, and MSC takes unbounded ranges.
  - `tests/m4_bindless`: 300,001 descriptors. 65,536 threads read one-element SRVs spread over the
    whole heap, through an unbounded range with `NonUniformResourceIndex` and through SM 6.6
    `ResourceDescriptorHeap[]`: 0 wrong in both.

## 2026-11-29: the transient allocator crash, narrowed (not fixed)

`D3D12MTL_TRACE_PLACED=1` (new) logs every CreateHeap, CreatePlacedResource and
GetResourceAllocationInfo. Expedition 33 with aliasing and the transient allocator on:
- 13 heaps (2 × 128 MB with flags 0x1000 = all resource types, 2 × 32 MB buffers-only,
  9 × 64 MB non-RT textures), and 561 placed resources. **Every placed resource succeeded**,
  including the 128 MB placed buffer Unreal puts over a whole heap.
- No fallback to separate memory. Metal's texture sizes match D3D12's (1728×1120 RGBA16F UAV:
  15,532,032 bytes, alignment 64 KB).
- The null comes from Unreal's own transient heap allocator:
  - `+0x20A74A0` tries each heap with room (first fit, `+0x20A70D0`).
  - Otherwise it gets a new heap from `+0x20A6B70`, sized max(minimum, next power of two of the
    request), and allocates there.
  - That allocation fails too, so the caller (`+0x29F6C00`, size rounded to 64 KB, alignment
    64 KB) returns null and `+0x2B56EE6` reads it.
- Not the layer's calls, then. Most likely an alignment or heap-type condition inside that
  first-fit. Next step: break on `+0x20A70D0` with the request in the registers (a breakpoint
  through the crash handler's vectored exception, or `int3` patching) to see which request fails.

## 2026-11-29: the transient allocator crash found and fixed: MTLHeaps were not 64 KB-aligned

- **Probe** (`D3D12MTL_PROBE_E33_TRANSIENT=1`, `src/dxgi/probe_transient.hpp`, Expedition 33's build
  only, checked byte for byte):
  - The call at `+0x29F6CF4` is redirected to a 135-byte x86-64 wrapper. dxgi.dll is ARM64X, so
    the wrapper is machine code copied next to the game, and FEX runs it.
  - The wrapper records the arguments, calls Unreal's transient heap allocator, and on null calls
    an ARM64EC logger through its entry thunk.
- **The failing request**: 128 MB with 64 KB alignment, into an *empty* 128 MB heap.
  - Unreal's first fit aligns the absolute address (heap base + offset).
  - The heap's base, the whole-heap placed buffer, was `0x161D918000`, which is 32 KB past a
    64 KB boundary.
  - 32 KB of padding plus 128 MB did not fit, so the allocator returned null.
  - In a fresh test process MTLHeaps happened to start 64 KB-aligned (`0x1500000000`); in the game
    they did not.
- **Fix** (backend `heap_create`): each MTLHeap is 64 KB larger. A probe buffer reads its base,
  and every placed buffer or texture goes `pad = (-base) mod 64 KB` further in, so D3D12 offset 0
  is 64 KB-aligned as on Windows. `tests/m4_heapalias` part 4: whole-heap buffers in 6 heaps,
  created between odd-sized buffers, are all 64 KB-aligned.
- **Expedition 33** with `D3D12MTL_HEAP_ALIAS=1` and the transient allocator on, busy view, 2 min of
  turns:
  - **plays, correct picture, no crash**;
  - 12.08 fps and GPU 84 % busy, the same as without;
  - Metal 4.55 GB against 4.06 GB, footprint 11.3 GB against 9.7 GB (Unreal keeps 128 MB heaps
    cached);
  - 40,620 pages swapped out during the run.
  - A run with the probe installed showed 7.8 fps (the wrapper on every allocation): ignore it.
- So the transient allocator works now but gains nothing here and costs memory on a 16 GB Mac.
  `-dxm-transient` stays opt-in.

## 2026-11-29: render passes continuing across command lists: built, tested, ~no opportunity in our games

- `D3D12MTL_LIST_MERGE=1` (default) now also keeps a render pass open into the next list of the
  same submit when that list only sets state, binds the same targets and draws first: no barrier,
  clear, copy, dispatch or ExecuteIndirect before its first draw. The previous pass must also
  write no UAV. `=2` merges compute encoders only.
- `tests/m4_listmerge_render`: 4 lists draw into one target with different viewports, scissors and
  pipelines (one additive) and no barriers. The middle third is overwritten by a later list, so the
  order across lists shows. Correct under the Metal debug layer, with the merge on and off.
- **Measured opportunity** (`D3D12MTL_PROFILE=1`, new counters):
  - Expedition 33: 325 lists per 2 s end in a render pass. 0 times does the next list draw into
    the same targets first.
  - Lies of P: 364 lists per 2 s end in a render pass. 272 of those passes write UAVs (they must
    end), 24 were kept open but the next list begins with a barrier, and the rest have no targets.
    **0 merges.** The first counter (204–459 "candidates") ignored UAVs and barriers.
  - A/B in Lies of P is within noise (22–31 fps both ways, GPU 99 % busy).
- **Fixed along the way: UAV detection for shader model 5 (DXBC) pipelines.**
  - `dxil_declares_uav` read only DXIL's PSV0 part and said "yes" for every DXBC shader.
  - Shipping DXBC is often stripped to ISGN/OSGN/SHEX, so it now reads RDEF when present, else the
    SHEX token stream's `dcl_uav_typed/raw/structured` (opcodes 156–158).
  - Lies of P: of 2001 shaders, 291 declare UAVs and 1710 do not, 0 unknown.
  - This matters for pass merging and for async-PSO mode 2.

## 2026-11-29: Cyberpunk pipelines: vertex inputs missing from the input layout read 0; ResolveSubresource

- Cyberpunk's vehicle shaders declare `VEHICLE_DMG_NORMAL0`, which their input layout lacks. D3D12
  reads 0 for such an input; we made the pipeline a placeholder (those draws vanished).
  - Now every missing input is a vertex attribute that reads one constant element
    (`MTLVertexStepFunctionConstant`) of a 64-byte zero buffer bound at buffer index 6 + 16, after
    the 16 vertex buffer slots (argument table now 23 buffers).
  - Its format follows the input signature's component type (ISG1 for DXIL, ISGN for DXBC):
    `UInt4`, `Int4` or `Float4`. Metal refuses a float format on an integer attribute.
  - `tests/m4_missinginput`: a float and a uint input missing; the picture is exactly 0.5 grey.
- `ResolveSubresource` and `ResolveSubresourceRegion` (AVERAGE, MIN, MAX) were stubs; Cyberpunk calls
  the first.
  - New command `D3DMTL_CMD_RESOLVE`: a render pass that loads the multisampled source and stores
    it with `MTLStoreActionMultisampleResolve`. Depth uses the resolve filter (Sample0, Min, Max).
  - The pass resolves into the destination when it is a render target of the same format, covering
    the whole pass. Otherwise it resolves into a cached scratch texture and a blit copies the region.
  - `tests/m4_resolve`: 4x MSAA with a diagonal edge, resolved into a render target, into a texture
    without render-target use, and a 16x16 region into (8, 8). Edge pixels are averaged.
- DLSS by default for Cyberpunk: not possible yet. Cyberpunk reaches DLSS through Streamline
  (`sl.interposer.dll`, `sl.dlss.dll`, `sl.common.dll`). Streamline asks NVAPI for the adapter, the
  driver version and the architecture before it loads any NGX feature. Wine has no NVAPI on this
  path, so Streamline never gets to our `nvngx.dll`. The same NVAPI layer is what DLSS-G
  (`nvngx_dlssg.dll` → `MTL4FXFrameInterpolator`) needs. Both are left as one larger job: an NVAPI
  emulation (`nvapi64.dll`) reporting an Ada GPU, HAGS on and Reflex.

## 2026-11-29: Lies of P frame generation crashed since the interpolation list; fixed (interpolation texture)

- Symptom: with FSR 3 frame generation on, Lies of P crashed the moment gameplay began (an access
  violation reading 0x88; UE's crash reporter blamed our `d3d12.dll`). Four A/B runs in a row
  never reached gameplay.
- `D3D12MTL_CRASH_INFO=1` gave the exact place: `CommandList::CopyTextureRegion`, a texture copy
  whose destination resource is null.
- Cause: since the FFX swap chain hands out a real interpolation command list (for Expedition 33,
  2026-11-28), Lies of P's FSR 3 plugin also asks for the **interpolation texture** (query 0x30004)
  and copies into it. We answered "OK" with a null resource.
- Fix (`src/ffx_metalfx/upscaler.cpp`): the query returns a real texture like the back buffer
  (sRGB formats as UNORM, UAV and render-target use, reported in the unordered-access state). It is
  made again when the back buffer's size or format changes. Its content is not used: our frame
  generation happens at present (`MTL4FXFrameInterpolator`).
- `tests/m4_ffx_fg` part 4: the texture has the back buffer's size, a copy into it recorded in the
  interpolation list runs, and the next query returns the same texture.
- Note: `tools/run_game.sh` does not refresh the swapped FFX DLL in the game folder; the Steam
  tool does. After `make -f x64.mk install`, copy it by hand for `run_game.sh` tests.
- Result: Lies of P FG plays again: ~40 fps shown, ~20 rendered (warm Mac after hours of tests),
  correct picture, no crash.

## 2026-11-29: frame generation: a minimum-fps guard

- `D3D12MTL_FG_MIN_FPS=N` (off by default): frame generation pauses while fewer than N real frames
  a second are rendered and resumes above 1.15 N. Generated frames from a slow base look worse
  than none (bigger motion between frames). The log says when it pauses and resumes.

## 2026-11-29: our own lines in the Metal HUD

- DXMT shows its own lines in Apple's Metal performance HUD through a private class. We do the
  same, in our own code (`present.mm`, `hud_tick`):
  - on macOS 27, `MTLHUDService.instance` with
    `insertMetric:after:name:unit:nameColor:valueColor:visualType:options:`, `updateLabel:value:`
    and `remove:`;
  - before that, `_CADeveloperHUDProperties` with `addLabel:after:`.
  - The first line goes after `com.apple.hud-graph.default`. Each selector is checked with
    `respondsToSelector:`; if one is missing, nothing is added.
- Six lines, refreshed twice a second, only with `MTL_HUD_ENABLED=1` (`-dxm-hud`):
  1. dx12-metal and the vendor the game is shown;
  2. fps: real, and MetalFX-generated when frame generation runs;
  3. the MetalFX upscale's input → output size and its percentage;
  4. frame generation: on, off or paused;
  5. shaders and pipelines compiled in the last half second;
  6. Metal's allocated GPU memory.
- `D3D12MTL_HUD_LINES=0` hides them.
- Lies of P: the HUD service accepted all lines ("added: yes" in the log). Not seen on screen by
  us: `screencapture` has no screen-recording permission here.
- Layout reworked after a look at the real screen (2026-11-29). Lines with one string had it split
  across the HUD's two columns. Each line now has a name (left) and a value (right):
  - `D3D12 -> Metal 4`: the fps shown;
  - `MetalFX`: Temporal or Off;
  - `Resolution`: input -> output, or native;
  - `MetalFX Frame Gen`: Active (green), Inactive or Paused (red);
  - `Base -> Output`: real -> shown fps, only while frame generation runs.
- API, from `libMTLHud.dylib`'s method list: names are set with
  `insertMetric:after:name:...`, values with `updateLabelMetric:label:`, colours with
  `updateMetricColor:nameColor:valueColor:`.
- Colours are `0xAABBGGRR`: the HUD's shader unpacks them with `unpack_unorm4x8_to_float`
  (a string in the dylib). `~0` keeps the default colour.
- Second pass at the user's request:
  - The fps value is gone; the HUD's own FPS line has it. `D3D12 -> Metal 4` now shows the
    pipelines queued or compiling in the background (`pso_in_flight()`, orange) or "Ready".
  - The resolution line is named after the upscale mode, from the render scale:
    - Native (no upscale), Native AA (≥ 0.99), Ultra Quality (≥ 0.72), Quality (≥ 0.62);
    - Balanced (≥ 0.54), Performance (≥ 0.42), else Ultra Performance.
    - Its value is the input size only. The name is changed with `updateMetricName:name:`.
- Third pass (user's layout):
  - The lines are now anchored after the HUD's own "Frame Interval" metric
    (`com.apple.hud-stat.present-interval`). DXMT's anchor `com.apple.hud-graph.default` is no
    metric of the HUD, and anchored there the lines got a "Custom Metrics" header.
    `D3D12MTL_HUD_AFTER` picks another anchor. Not yet seen on screen.
  - Lines:
    - `D3D12 -> Metal 4` | shader tasks;
    - `FEX` | ms/s spent translating x86 to ARM;
    - `CPU` | the process's CPU use in % of all cores (`getrusage`);
    - `Per frame` | draws, then a second row with dispatches;
    - `GPU` | passes per frame and % busy;
    - then MetalFX, the upscale mode, frame generation, base -> output.
  - FEX statistics come from FEX's shared-memory stats (`fex-<pid>-stats`, `FEX_PROFILESTATS=1`).
    The Steam tool sets it with `-dxm-hud`. Lies of P, with and without it: the same fps (no
    measurable cost).
  - The GPU % sums commit feedback GPU time (`MTL4CommitFeedback`) per second.
- Fourth pass (from the user's photo):
  - The "Custom Metrics" header stays even with the Frame Interval anchor. It is the HUD's title
    for client metrics (element `client`). No setting renames it; left as it is.
  - Apple's own MetalFX section (input/target resolution, exposure, jitter...) is hidden with
    `MTL_HUD_HIDE_METALFX_METRICS=1`. The Steam tool sets it with `-dxm-hud`; our lines already
    show the MetalFX mode and sizes.
  - Other HUD environment switches found in `libMTLHud.dylib`:
    - `MTL_HUD_ELEMENTS` (e.g. `device,memory,fps,gputime,frameinterval,frameintervalgraph,thermal,client`);
    - `MTL_HUD_HIDE_GPTK_METRICS`, `MTL_HUD_ALIGNMENT`, `MTL_HUD_SCALE`, `MTL_HUD_OPACITY`.
  - "CPU usage" and "GPU usage" are now next to each other; draws/dispatches follow.
- Bug from the user's photo: GPU usage, Per frame, MetalFX and the upscale mode lines were missing.
  - Cause: on the first refresh FEX and CPU had no value yet, so their lines did not exist. When
    they appeared in the middle, the later lines were removed and inserted again under the same
    identifiers, and the HUD refuses an identifier it had before.
  - Fix: FEX and CPU are there from the first refresh ("-"). A re-inserted line gets a fresh
    identifier (`key#n`).
  - The same E33 log shows DLSS frame generation at 23 -> 46 fps.
- TSR + DLSS frame generation (user's photo: character replaced by grass, holes). Without a DLSS
  upscale there are no good motion vectors: Streamline's lack the characters' own motion.
  - Now, after 3 frame generation evaluations in a row without a DLSS evaluate, the prepare
    carries `D3DMTL_MFX_FG_BLOCKED` instead of `FG_ENABLED`. Only real frames are shown
    (Streamline's generated present is still dropped).
  - The HUD shows "MetalFX Frame Gen: Needs DLSS" in orange.
  - `D3D12MTL_DLSSG_MV=sl` generates from Streamline's vectors anyway.

## 2026-11-29: shimmer, sharpening, GPU idle time (Expedition 33, DLSS Native AA 1728×1117)

- **Measuring shimmer.** Standing still, full screenshots in pairs about 0.15 s apart.
  `ppmstat` (scratch tool) reports two numbers over the centre 60 %:
  - sharpness: variance of the Laplacian of luma;
  - shimmer: mean |Δluma| between the two shots.
- **MetalFX jitter sign** (`D3D12MTL_MFX_JITTER_SIGN`):
  - +1 (as is): sharpness 3345–3811 and 2878–3053 (two runs), shimmer 8.6–11.7;
  - −1: sharpness 2620–2874, shimmer 10.1–14.8.
  - The sign is right. The remaining softness of hair is MetalFX's own (dithered hair needs the
    temporal resolve).
- **Sharpening after the upscale** (`r.Tonemapper.Sharpen`):
  - off: sharpness ~3500, shimmer 3.4–5.1;
  - 0.5: ~6150, shimmer 3.6–4.6;
  - 1.0: ~8100–9600, shimmer 5.0–6.7.
  - The Steam tool now sets 0.5 for Unreal games (`D3D12METAL_SHARPEN`, `-dxm-sharpen=N`,
    `-dxm-no-sharpen`). The value is rewritten on each launch.
- **Why the GPU is not at 100 %.** HUD: GPU 70.6 ms in an 84 ms frame. New profile lines
  (`D3D12MTL_PROFILE=1`):
  - `gpu idle`: gaps between the end of the latest submit and the start of the next. ~14.5 ms a
    frame in ~26 gaps; ~70 % of it the next work was committed after the GPU had gone idle.
  - `fence waits` (frontend): the game waits on the CPU for the GPU ~240 times a second (~19 a
    frame), 3.5 ms each.
  - Per thread, the busiest game thread is at 30–49 % of a core, so this is not a CPU limit. It is
    the game's own GPU→CPU→GPU round trips, plus our encoding of the next submit after each.
- **Chunked commits.** `queue_submit` now commits the command buffer at every encoder boundary while
  it encodes the rest (`D3D12MTL_CHUNK_US`, default 0).
  - E33, alternating A/B: 13.32 / 13.28 fps against 13.03 / 12.97 off, GPU idle 13.6 against 14.6 ms.
  - 100 µs: 13.15 / 12.93. 500 µs: 12.98 / 12.95.
  - All unit tests pass with chunks at every boundary, with it off, and at 500 µs.
- The rest of the idle time is the game's waits (UE's fence round trips). Left: faster wake-ups
  (signal the game's event from the GPU notification instead of the waiter thread).
- DLSS-G with TSR stays blocked ("Needs DLSS"). No other source of motion vectors with the
  characters' motion was found; Streamline's lack it.

## 2026-11-30: one-session A/B ("live" settings) and batched indirect dispatch pre-passes (+29 %)
- Testing: `D3D12MTL_LIVE_FILE=<file>` makes settings switchable while the game runs (`live_value()`;
  `tag=<name>` is shown in the fps log). The scratchpad scripts `e33live.sh` / `liveab.sh` load the save
  once and alternate variants every 25 s, standing still, 3 rounds. 6.5 min instead of ~30 min for an
  A/B, and windows agree within ±0.1 fps (separate launches varied ~10 %). Chunked commits measured
  this way: 19.35 vs 17.92 fps (+8 %, the launch A/B had said +2.3 %).
- GPU idle split (D3D12MTL_PROFILE): of ~13 ms/frame, 2.7 ms while we encoded the work, 4.8 ms of the
  game's CPU before it submitted, ~5.6 ms with work already committed (25 GPU event waits a frame,
  almost all already reached; a queued command buffer boundary costs ~40 us on M1).
  m4_queuewait tests cross-queue waits.
- The find: each indirect dispatch had its own pre-pass between two full in-encoder barriers. UE
  issues ~600 in a row (one submit took 7.7 ms). Now the pre-passes of a run of indirect dispatches
  (up to the next barrier or non-dispatch command) are one batched dispatch with one barrier pair
  (`D3D12MTL_EI_COMPUTE_BATCH`, default 1; D3D12 needs a barrier between writing indirect arguments
  and using them, so the run's arguments are final). Expedition 33 (DLSS Performance, no FG):
  **19.31 -> 25.00 fps**, picture unchanged, no GPU errors. m3_indirect covers a run with changing
  root constants.
- With frame generation on (DLSS-G, same live A/B): 17.93 -> 22.04 real fps (+23 %).
- Pass profile (`D3D12MTL_PASS_PROFILE=1`, live; ~3 % cost): a GPU timestamp (cb level, counter heap
  of at most 4096 entries on M1) after every encoder, labelled with its pipeline (#id, entry points)
  and copies, MetalFX upscale separately; the top 25 by GPU time a frame go to the log every 5 s.
  E33 now (DLSS Performance): ~25.5 ms of encoders a frame, flat: base pass 2.7 ms, encoders without a
  pipeline 2.7 ms (17), ReflectionTemporalReprojection 2.3, MetalFX upscale 1.5, buffer copies 1.3 (9),
  Nanite RasterBinBuild 0.9-2.3, Lumen scene lighting 0.9.
- An indirect draw that begins a render pass now begins it first, its pre-pass hoisted with the
  pass's others (`D3D12MTL_EI_HOIST_FIRST`, default 1; it had an encoder of its own, ~100 a frame in
  some views): 24.99 -> 25.24 fps (+1 %, every window higher).
- Pass profile with op tags (E33, after the batching, 24 fps with the profile on): HWRasterize 2.8 ms
  (x2), base pass 2.7, ReflectionTemporalReprojection 2.3, MetalFX upscale 1.7, the batched indirect
  dispatch run 1.7 (was 7.7), Lumen scene lighting 0.8, Nanite RasterBinBuild 0.8, FILL_U64 alone
  0.6 ms in 12 encoders. Flat: no single pass left worth a large fix on our side.

## 2026-11-30: the memory budget made Unreal wait for the GPU at every submit (+44 %)
- Timeline trace (`D3D12MTL_TRACE_FILE` + live `D3D12MTL_TRACE=<s>`: CPU submits/commits, GPU command
  buffer times, CPU fence waits, queue signals; `gaps.py`/`tl.py` in the scratchpad): 68 % of submits came
  within 0.3 ms of a fence wait returning, each wait for the newest submitted value: Unreal submitted,
  waited for that work to finish, then submitted the next (~15-20 times a frame). Idle split before the
  fix (12 ms/frame): commit -> GPU start on an idle GPU 3.5 ms (~190 us each, 18 a frame), game CPU
  3.4, encoding 1.8, queued start 1.6, wake-ups 1.5.
- Who waited (new D3D12MTL_PROFILE line "fence waits asked by thread", Unreal's thread names):
  RHISubmissionThread, ~1900 in 5 s. Cvars tried, one launch each: low latency off, GPUTimeFromTimestamps=0,
  AllowPayloadMerge=1, OneFrameThreadLag/GTSyncType/MaximumFrameLatency: no change;
  InsertOuterOcclusionQuery=0 +0.6 %; RHIThread.Enable=0 did not start. **D3D12.ResidencyManagement=0:
  25.2 -> 36.3 fps.**
- Cause: QueryVideoMemoryInfo's Budget was capped at a third of Metal's recommended working set
  (~4 GB) while E33 uses 5.3 GB, so Unreal's residency manager evicted and waited for the GPU at every
  submit (our Evict does not lower CurrentUsage). Now the budget is the room left of
  D3D12MTL_RAM_PERCENT (80 %) of the Mac's RAM after the process's other memory (D3D12MTL_STATIC_BUDGET=1:
  old cap). DedicatedVideoMemory (texture pool sizing) unchanged. E33: **36.1 fps** (was 25.2),
  memory unchanged (5.3 GB Metal, 9.9 GB footprint); with DLSS-G **30.5 real (~61 shown)**, was 22.0.
- Also measured: the audio mixer thread runs at ~97 % of a core under FEX (not on the GPU path).
- Metal commit -> start latency on an idle GPU (kick.mm bench): 550-850 us cold; parking the queue on
  an event the CPU signals after the commit saves only ~25 %. Not pursued.
- Lies of P with the budget fix: 25.6/25.7 fps vs 25.7/25.6 with the old cap (no change; its RHIThread
  waits ~once a frame).
- E33 at 36 fps: trace says the GPU is busy 95.9 %; idle 1.1 ms a frame (queued command buffer
  starts). Now GPU-bound: pass profile top: Nanite HWRasterize 4.2 ms (VS/PS), base pass 2.6,
  MetalFX 1.4, FILL_U64 1.2 ms in 12 encoders.
- Query resolves (ResolveQueryData = FILL_U64, our values are constants / CPU-clock timestamps): ~53 a
  frame, 1 KB in all, but each got a compute encoder and a full queue barrier between render passes.
  Into a CPU-visible (readback) buffer they are now written by the CPU at replay (`D3D12MTL_FILL_CPU`,
  live, default 1; all 53 in E33): 36.16 -> 36.45 fps (+0.8 %). m4_queries tests both paths.
- The user asked to drop the RAM cap: the budget is now Metal's recommended working set (or the static
  third if larger); `D3D12MTL_RAM_PERCENT=<30-95>` brings the cap back. `D3D12MTL_STATIC_BUDGET` is gone.
  README, HUONG-DAN and CLAUDE.md carry the new numbers (E33 36.5 fps, DLSS-G 30.5 real / ~61 shown).
- Nanite atomics at 36 fps (one launch each): emulation 36.48 fps, atomics removed (measurement only)
  37.97, so they cost ~4 % now. `D3D12MTL_A64_EARLYZ=1` (unit test passes, same error rate): 36.85 in one
  run, 30.8 in another (that whole run was slow: 18 ms of CPU in submits a frame instead of ~7). Not
  turned on: at most ~1 %.

## 2026-11-30: the "slow state", Protium 0.6.1, tile load/store ceilings
- Some sessions ran at ~31 fps instead of 36.5, with the same picture (screenshots identical), the GPU
  at its top performance state P6 in both (new IOReport reader `gpufreq` in the scratchpad: GPU Stats /
  GPU Performance States, no root) and the same replay CPU time. In the slow state the GPU work itself
  took ~10 % longer and idle rose 1.1 -> 5.6 ms a frame (long gaps before already-queued command
  buffers). It came and went within a session.
- Present on its own queue (`D3D12MTL_PRESENT_QUEUE=1`, live; the game queue waits only for the
  present before last): fast state 36.26 vs 36.24, slow state 30.78 vs 30.00. Kept, off by default.
- Runtime rebuilt from **Protium 0.6.1** (was 0.4.1; downloaded with the user's OK, SHA-256 and
  notarization checked; the old app and runtime are kept as Protium-0.4.1.app and
  runtime-d3d12mtl-0.4.1). Its wineserver now runs ahead of a game's threads when all cores are busy.
  E33 on it: 32 windows over ~13 min all 36.0-36.7 fps, no slow state. x64 tests 12/12.
- Codecs: our runtime is Protium's (same GStreamer/FFmpeg 4.3 set: H.264, HEVC, VP8/VP9, WMV...).
  AV1 is missing in Protium too (its PARITY.md: the dav1d wrapper did not build).
- **The slow state is WindowServer compositing the game's window.** Per-process GPU time from
  IORegistry (AGXDeviceUserClient AppUsage accumulatedGPUTime; scratchpad `gpuusers.py`): slow
  windows had WindowServer at ~220 ms of GPU a second and the game at ~770; fast ones WindowServer 0
  and the game ~1000. The user's own HUD screenshot said "Composited". Wine's
  `CaptureDisplaysForFullscreen` (HKCU\Software\Wine\Mac Driver) captures the displays for full-screen
  windows: 24+24 windows over ~14 min, WindowServer never used the GPU; 36.5 fps for the first 2/3,
  then ~33 with nothing else on the GPU (the Mac had been running tests for ~1.5 h; heat suspected,
  not checked). The Steam tool now writes it into the prefix on every launch (`-dxm-no-capture`).

## 2026-11-30: native resolution (DLSS Native / DLAA) with the Steam tool's cvars
- The test scripts now use the Engine.ini the Steam tool writes (dry run with `-dxm-print`, kept as
  `engine_tool.ini` in the scratchpad): SSGI, SSR, full foliage and grass density, Nanite on. The
  earlier runs wrote no Engine.ini, so they had the game's own Lumen reflections.
- E33 at DLSS Native (1728x1117, DLAA) with those: **18.0 fps** (~55 ms). Pass profile: Nanite
  HWRasterize ~18 ms (15.3 + 2.0 + 0.9), base pass and objects ~10, water 2.5, MetalFX DLAA 2.4.
  RasterBinBuild varies between launches (0.7-11 ms).
- Atomics at native: EARLYZ 19.1 (+6 %), atomics removed (measurement) 24.0: the emulation costs
  ~13 ms here. Even free atomics would not reach 30.
- Native trade-offs (one launch each, base 18.05): EARLYZ 19.15 (again; now **default**,
  `D3D12MTL_A64_EARLYZ=0` turns it off; shader cache key " earlyz"), foliage+grass 0.5 19.98,
  Nanite MaxPixelsPerEdge=2 17.88, CSM shadows 19.15. With EARLYZ: native + foliage 0.5 + CSM 22.7;
  DLSS mode 3 (1332x864) 25.6; DLSS Quality, mode 4 (1156x748) 28.3; **Quality + foliage 0.5 + CSM
  33.2**. No GPU errors. New Steam tool flag `-dxm-foliage=<0..1>` (rewritten every launch).
- `D3D12MTL_A64_PITCH=<8192..65536>` (power of two; shader cache key " pitch N" when not 32768) stays:
  65536 lets textures up to 8192 texels wide be emulated. Unit tests pass with 16384.

## 2026-11-30: where the encoders come from (and why there are not many left to merge)
- New D3D12MTL_PROFILE line "encoders a frame by site". E33 at native (19 fps, the tool's cvars):
  render passes 39, compute 35.5, hoisted indirect-draw pre-passes 14, clear RTV 7, clear DSV 2,
  MetalFX 1 (~99 a frame; ~20 us of GPU each, ~2 ms of a 52 ms frame). Starts: first of a list 7/frame,
  after an app barrier 14, render->render 2, render->compute 2.5, compute->render 4.5,
  compute->compute 0.
- Tried: the indirect-draw pre-passes inside the compute encoder still open at the pass's start
  instead of an encoder of their own. In E33 it never applied (every such pass follows another render
  pass or a barrier; 14 pre-pass encoders a frame either way), 19.13 vs 19.10 fps. Removed again.
- What is left is structural: a render pass must end at every D3D12 barrier on a tile GPU, compute
  encoders already continue across lists and barriers (in-encoder barriers), and clears not folded
  into a load action need a pass of their own. Merging encoders cannot give more than ~1 % here.

## 2026-11-30: HelixSR's FSR 4 under our layer; native 16-bit ops now reported
- HelixSR 3.4.1 (closed source, freeware; downloaded with the user's OK, SHA-256 checked) ships "HLX
  FSR 4", AMD's FSR 4 network as plain compute shaders, as a drop-in amd_fidelityfx_upscaler_dx12.dll.
  Used as is (its license forbids modification and reverse engineering; we only looked at what our
  own driver receives: pipeline declarations, our timings, its own log).
- E33 as an AMD GPU (FSR, the game then picks Epic + native; same settings for all three): AMD FSR 3.1
  10.2 fps, MetalFX 10.0, **HLX FSR 4 5.75** (~74 ms of GPU a frame). Picture correct and sharp.
- Why: our OPTIONS4 said "no native 16-bit ops", so HLX picked its "pascal" path (int8 dot products,
  SM 6.4 `dot4add_i8packed`). Our own bench through the layer (scratchpad dotbench): int8 packed dot
  176 G multiply-adds/s, fp32 617, fp16 915; unpacking by hand is no faster (MSC's lowering is already
  that). M1 has no packed int8 dot and slow integer multiplies.
- OPTIONS4 Native16BitShaderOpsSupported is now reported (default; `D3D12MTL_NATIVE16=0` off): HLX picks
  its fp16 path (`fastp68`, tier 8): **9.3 fps, ~13 ms a frame** (MetalFX ~2 ms). E33 itself: 19.15 vs
  19.12 fps (its shaders use no 16-bit types). m4_native16 checks half and uint16_t math (0 wrong).
- New logs: compute PSO lines give shader model, SFI0 flags (native16, wave-ops, int64, ...), PSV0 wave
  size and Metal's SIMD width / threadgroup memory; `D3D12MTL_DISPATCH_PROFILE=1` (with the pass
  profile) times every dispatch by pipeline.
- Caution: running E33 as another GPU vendor makes it rerun its settings benchmark and write Epic into
  SaveGames/<id>/SharedGameUserSettings.sav (OverallScalabilityLevel and ten more IntProperty
  levels), not GameUserSettings.ini. The user's levels (0) were restored by patching those ints; the
  Epic copy is kept in the scratchpad. Back that file up before any vendor test.
- HLX FSR 4 Performance vs MetalFX Quality (E33, the tool's cvars, Low levels kept: the GUS hardware
  profile was renamed to the AMD vendor 4098 so the game did not rerun its benchmark): HLX FSR 4
  Performance 22.9 fps (its upscaler ~12.6 ms), MetalFX Quality through DLSS 28.2 fps (render
  1156x748, MetalFX ~1.7 ms). In stills HLX FSR 4 at Performance looks sharper than MetalFX at Quality
  (ivy, dome bricks, flowers).
- Why HLX FSR 4 costs ~12.6 ms even at Performance: the network runs at the output size (1728x1117,
  ~1.9 MP), whatever the render size. HelixSR's BC-250 figure for 1080p (~2.1 MP) is 1.1 ms (Lite) /
  2.1 ms (Full), so M1 is ~6-11x slower. Checked on our side (one launch each, dispatch profile):
  typed-buffer offset fix off 12.7 ms (no change); bounds checks off for native-16-bit shaders only
  (`D3D12MTL_NO_BOUNDS_NATIVE16=1`, measurement switch; with all bounds checks off E33 hit GPU errors
  while loading) 12.4 ms (no change). The kernels' Metal pipelines get their full threadgroup sizes,
  threadgroup memory <= 8 KB. Left: the hardware (BC-250: GDDR6 ~448 GB/s and double-rate packed FP16;
  M1 Pro: ~200 GB/s and FP16 at about the FP32 rate) and the shader compiler's code, which we cannot
  read without disassembling HelixSR's shaders (its license forbids it). Not a translation-layer cost
  we could find.

## 2026-11-30: late vertex stages (from Mullion), measured: no gain
- Mullion lets a render pass's vertex stage start while the pass before still shades fragments when
  the barriers between them only order pixel work ("late" passes). Ours: `D3D12MTL_LATE_VERTEX=1`
  (live, opt-in). The pass before updates `queue->late_fence` after its vertex/object/mesh stages (it
  waited for all earlier work); the late pass waits for that fence before its vertex stages, and its
  queue barrier only blocks fragment/tile. Only right after a render pass that drew, wrote no UAV and
  was not late itself, with no encoder between, and never at a command list start.
- `tests/m4_latevertex`: 16 x (slow compute writes a triangle's positions -> pass P -> fragment-only
  barrier -> pass N whose vertex shader reads them). Correct with it on; the whole suite also passes
  with it forced on. Without the fence wait (`=2`) it still passes: M1 starts render passes in order,
  so N's vertices cannot start before P began.
- Expedition 33 (DLSS Performance, tool cvars, FG off, 4 alternating 25 s rounds, one session):
  ~6 late passes a frame; on 22.40 fps, off 22.24 (round by round: -1.0, -0.4, +0.8, +1.2: noise).
  0 GPU errors. Left opt-in. What is left of Mullion's ideas we have already (compute encoders
  across lists and barriers, render passes across lists, shader cache, fast math through DXC/MSC) or
  does not apply (serial compute encoders: Metal 4 has no dispatch type; parallel encoding: E33 is
  GPU-bound).
- On by default since 2026-11-30 (the user's choice); `D3D12MTL_LATE_VERTEX=0` turns it off.

## 2026-11-30: composited again after Cmd+Tab (the user's report); capture guard
- The user saw "Composited" in the Metal HUD after Cmd+Tab out of Expedition 33 and back (27.9 fps,
  GPU 96 %). Wine's Mac driver releases the captured displays at Cmd+Tab (handleCommandTab) and
  recaptures in applicationDidBecomeActive -> updateFullscreenWindows, which only counts visible
  full-screen windows at that moment.
- New: `D3D12MTL_CAPTURE_GUARD=1` (the Steam tool sets it with display capture). Twice a second on the
  main thread, from the swap chain's layer: app active, window visible, not minimized, frame equal to
  its screen's, and Wine's `displaysCapturedForFullscreen` false for 1 s -> call Wine's own
  `updateFullscreenWindows` + `adjustWindowLevels`. Each state change is logged ("display capture:
  ..." with active/visible/minimized/frames). (CGDisplayIsCaptured is deprecated and unsupported, so
  Wine's flag is read through KVC.)
- `D3D12MTL_TEST_CMDTAB` (live, tests only): 1 = Wine's Cmd+Tab handler, 3 = the same after
  minimizing the window, 2 = activate the app again. E33, one session each:
  - 1 then 2: 33.9 fps captured -> 27.9 away (composited) -> 34.0 back, recaptured by Wine itself.
  - 3 then 2: back at 34.0, recaptured by Wine itself.
  - A game that starts while another app is active stays uncaptured until it is activated: 24.4 fps,
    34.0 after activation.
  Neither reproduced the user's case, where Wine did not recapture; the guard now covers it and its
  log lines will say which condition failed if it happens again.

## 2026-11-30: MetalFX picture vs TSR and FSR 3 (the user finds MetalFX blurry and blocky)
- Scratchpad was wiped; scripts rebuilt (`e33shot.sh`: per live variant, two full screenshots 0.2 s apart;
  `ppmstat`: Laplacian-variance sharpness and frame-to-frame shimmer over the centre 60 %).
- E33's quality mode 6 is not the same size for each upscaler: DLSS mode 6 renders 864x559 (50 %), FFX
  mode 6 renders 576x373 (33 %). Standing in the greenhouse, tool cvars:
  | upscaler | input | fps |
  |---|---|---|
  | MetalFX via DLSS | 864x559 | 31.5 |
  | TSR | (mode 6) | 23.5 |
  | FSR 3.1 (game's own AMD DLL) | 576x373 | 37.5 |
  | MetalFX via our FFX DLL | 576x373 | 38.3 |
  At the same 576x373 input MetalFX and FSR 3.1 cost the same; pictures are close: FSR 3.1 keeps a little more
  hair and leaf detail, MetalFX is a little softer on foliage. TSR is the cleanest on noisy shading (the
  suit's grain) but costs ~8 fps. No input bug found (jitter, motion scale/sign, depth, exposure all as
  documented); the grain on materials is stochastic shading that MetalFX does not denoise.
- XeSS (E33's `CurrentSelectedUpscaler=XeSS`, mode 6, Intel's `libxess.dll` DP4a path): **2.3–2.5 fps**,
  even at the title (TSR/MetalFX: ~90 there). Dispatch profile: ~460 ms a frame in 14 XeSS kernels (SM 6.4,
  `dot4add_i8packed`), the largest 139 ms. M1 has no packed int8 dot product (3.5x slower than fp32, measured
  before), and XeSS's DP4a network is several times HelixSR's int8 FSR 4 path (74 ms). Not usable on M1.

## 2026-11-30: DLSS -> MetalFX removed; MetalFX through FSR + AMD's own frame generation are the defaults
- The user's decision after the comparisons below. Removed: `src/ngx_metalfx` (NGX core), `src/nvapi`,
  `src/dxgi/ngx_trust.hpp` and its hooks, `m4_ngx`, `m4_nvapi`, the Streamline-only frame generation pieces
  (`D3DMTL_CMD_METALFX_INTERPOLATE` and `m4_mfx_interp`, `D3DMTL_MFX_FG_SKIP_ONE`, `_FG_MOTION_RESAMPLE`,
  `_FG_BLOCKED`, the motion sanitize/resample kernels, the HUD's "Needs DLSS"). Native suite: 32 runs.
- Steam tool: deletes our old `nvngx.dll` (game folder) and `nvapi64.dll` (prefix) when it finds them; a saved
  `CurrentSelectedUpscaler=DLSS` becomes `FFXFSR4TemporalUpscaling`; only the upscaler DLL is swapped for ours,
  AMD's `amd_fidelityfx_framegeneration_dx12.dll` stays (`-dxm-metalfx-fg` swaps it as before); games that ship
  it get vendor 0x1002 by default. The hardware-profile rename regex now allows any characters before the
  vendor digits (the Steam-library prefix had `VirtualApple@2.50GHz13280004203`, which `\w*?` never matched).
- Measurements (E33 greenhouse, standing, the user's prefix with backups, `e33shot.sh`, vendor AMD with the
  profile renamed, `.sav` levels checked unchanged after each run):
  | configuration | fps (shown) |
  |---|---|
  | FSR 3.1 + AMD frame generation (original DLLs), 576x373 | 62.3 |
  | MetalFX upscale (ours) + AMD frame generation | 64.1 |
  | FSR 4.1.2 exact (fsr4-shader-performance-overrides, igpu-rdna3 build 2026-11-22) | game quit |
  | FSR 4.1.2 lossy | GPU error (watchdog) |
  | FSR 4.1.2 Lite exact | 10.8 (pass1 33 ms, postpass 17 ms, pass3 9 ms: `fsr4_model_v07_fp8_no_scale`) |
  | FSR 4.1.2 Lite lossy | 12.7 (pass1 22 ms, postpass 19 ms) |
  The FSR 4 network runs at output size and its fp8/int8 maths has no hardware on M1, so it would cost the same
  behind the DLSS setting (OptiScaler-style) as behind FSR. AMD's FG screenshots standing still are clean; not yet
  checked while turning.

## 2026-12-02: ANR frame generation at a smaller network size (`D3D12MTL_ANR_SCALE`, default 0.8)
- `tests/bench/anr_bench.mm`: the ANR runtime alone on synthetic 1728x1117 SRGB8 frames, one `encode_frame` per
  real frame as framegen.mm does, GPU time from commit feedback. Per real frame: 2x 6.2 ms, 3x 7.8 ms (the pair
  pass ~3.1 ms, each phase ~2.4 ms); at 1296x838 4.2 / 5.8; at 1152x745 3.4 / 4.7; at 864x559 3.5 / 4.6 (fixed
  costs dominate below 2/3). The frame-generation cost comes straight off the real frame rate (same GPU queue).
- Implemented: the network runs at `scale x` the output size; `anr_import` downsamples the colour (bilinear) and
  maps depth/motion from render size to the network grid; `anr_export` upsamples the generated frame with a
  5-tap contrast-adaptive sharpen (`D3D12MTL_ANR_SHARP`) and composites the HUD at full size; the direct
  import/export shortcuts are off while scaled; frame constants use the network size.
- Expedition 33 (FSR Balanced 58.8 %, FG on, greenhouse, live A/B, 0 GPU errors):
  | ANR | shown / real fps | generated-frame sharpness |
  |---|---|---|
  | 2x full | 58.3-60.9 / 29.1-30.4 | |
  | 2x 0.8, sharp 2 | 62.4-63.8 / 31.2-31.9 | |
  | 2x 2/3, sharp 1 | 61.6-61.8 / 30.8-30.9 | |
  | 3x full | 75.6-78.5 / 25.2-26.2 | 1576 |
  | 3x 0.8, sharp 2 | 82.9-83.5 / 27.6-27.8 | 960 |
  | 3x 2/3, sharp 4 | 87.2-88.5 / 29.1-29.5 | 457 (visibly soft; sharpening cannot recover it) |
  Default 0.8 (+7 % real fps in 3x, +5 % in 2x); `-dxm-anr-scale=1` for full size.
- The uncommitted DAG barrier change (byte-range overlap on the packed scratch arena instead of one "arena" id)
  gives byte-identical output to full barriers (`FSR4_ANR_DAG_BARRIER=0`) in the bench, deterministic run to run;
  it saves ~2 % (7.90 vs 8.08 ms). Committed with it: `MTLMathModeFast` for the JIT-compiled ANR kernels.
- The unused fused present shader (`present_anr_gen_fs`, WIP) was dropped: the export pass does the upsample.
- Test kit moved out of the session scratchpad (wiped twice): `~/projects/protium-release/testkit` (`e33shot.sh`,
  `anr_ab.sh`, image tools, settings backups). Runs turn display capture off while testing (killing a captured
  full-screen game can leave the screen locked) and restore it after.

## 2026-12-02: mouselook from Recall (raw mouse, no pointer warps), ported to Protium 0.6.1's Wine
- Recall (github.com/AsherJN/recall, Apache-2.0, Overwatch on Mac) patches winemac.drv: while a listed game
  (`WINEMAC_MOUSELOOK`) hides and confines or re-centres the cursor, the Mac pointer is frozen
  (`CGAssociateMouseAndMouseCursorPosition(false)`), the game's warps only record a position, and motion comes
  from `GCMouse` at the mouse's report rate on its own queue. Their numbers: main-thread work per mouse update
  4.1-4.3 ms -> 0.03 ms, slowest re-centre 2.5 -> 0.2 ms, up to 8,000 updates/s instead of ~120.
- `refs/protium` was at 0.4.2; the runtime is 0.6.1 (Wine 4b27e958). Fetched the tags, made a worktree of that
  Wine (`~/projects/wine-protium-061`, branch mouselook). The patch is for a CrossOver-style winemac with Recall's
  `cocoa_v1` canvas: 18 of 23 cocoa_app.m hunks applied; the other 5 and one macdrv_main.c hunk were ported by
  hand (Protium keeps raw movement after warps already; its CGAssociate goes through the Steam-overlay shim);
  `macdrv_v1_canvas_point/scale` are identity here. `-framework GameController` added to the link.
  Saved as `patches/wine-winemac-mouselook-protium-0.6.1.patch`.
- Built with a copy of Protium 0.6.1's `macos/build-wine.sh` (`MAKE_TARGETS=dlls/winemac.drv/winemac.so`, a new
  BUILD_ROOT, no Vulkan dist). Same exported symbols as Protium's winemac.so. Installed in our runtime with
  Protium's kept as `winemac.so.protium`.
- E33 smoke test with it: 34.7-35.6 fps, no errors, normal picture. The input stats show `"allowed":true` but
  `"app_active":false` all along (a game started from a script never becomes the active app), so mouselook itself
  was not entered: it needs a test with a real mouse by the player. Recall asks for Input Monitoring for GCMouse.
- The Steam tool sets `WINEMAC_MOUSELOOK=<game exe>` by default (`-dxm-no-mouselook` off) and now prints
  `D3D12METAL_*`, `WINEMAC_*` and `FSR4_*` variables in its log line.
- README: comparison pictures added (plain MetalFX vs DXM-CleanSR v3, ANR network size) with the upscaler table.

## 2026-12-02: optimisation pass, where the GPU goes now (E33 greenhouse, FSR Balanced, CleanSR, no FG)
- 35.5 fps (28.1 ms). GPU idle on the game queue only 0.8 ms a frame: GPU-bound.
- `D3D12MTL_DISPATCH_PROFILE` (timestamps around every dispatch) costs ~7 ms a frame itself (34.2 -> 30.2 fps):
  its "(before a dispatch)" 9.6 ms is mostly the measurement's own serialisation. Use the pass profile alone.
- Pass profile (23.2 ms of encoders a frame): HWRasterize (Nanite HW raster, atomic64 emulation) 5.9 ms,
  base pass Main/MainPS 2.8, Main/Main 2.2 + 2.0 + 1.1, water 1.2, MetalFX 1.1, CleanSR 0.6 (+0.25 reuse).
- Engine.ini A/B, one launch each (`testkit/ini_ab.sh`):
  | cvar | fps (launches) |
  |---|---|
  | none | 35.3, 35.5, 34.9 (mean 35.2) |
  | r.Nanite.MaxPixelsPerEdge=2 | 37.5, 35.8, 35.6 (mean 36.3, +3 %; the 37.5 looks like an outlier) |
  | r.Shadow.NaniteLODBias=2 | 35.0 (no gain) |
  MaxPixelsPerEdge=2 moves more clusters from HW raster (our emulated pixel shader) to the compute raster; the
  pictures look the same in the standing view. Not made a default yet: +1-3 % in this view; the busy greenhouse
  view (Nanite-bound, ~13-17 fps) is where it should matter and is still to be measured.
- Made a default on the user's request: the Steam tool writes `r.Nanite.MaxPixelsPerEdge=2` with Nanite on (rewritten
  each launch; `-dxm-nanite-edge=N`, 1 = UE's own).

## 2026-12-02: tearing, Mission Control freeze, frame latency, pacing.mm
- Tearing with the game's VSync off (native and 2x/3x at ~30 fps, user report): the present set
  `displaySyncEnabled = (sync_interval > 0)`, so VSync off tore in direct-to-display. Now always display-synced
  (`D3D12MTL_ALLOW_TEARING=1` / `-dxm-allow-tearing` for the old behaviour).
- 5-6 s freeze after Mission Control (swipe up) and choosing the game again (user report; the session's log was
  overwritten by test runs, so not reproduced). Likely CAMetalLayer waiting for drawables of an invisible window
  (`nextDrawable` times out after 1 s, frame generation asks for 2-3 a frame). Now an
  `NSWindowDidChangeOcclusionStateNotification` observer marks the window hidden, presents skip drawables like an
  inactive app's, and every `nextDrawable` over 200 ms is logged with the app/window state. To confirm by the player.
- Frame latency limit `D3D12MTL_MAX_FRAME_LATENCY` (live): E33 fps 34.8 (off) / 35.6 (1) / 35.8 (2), i.e. no cost.
  Measured queue: ~1.8 presented frames unfinished at each present (the current one included) with or without the
  limit: Unreal's RHI already keeps only ~0.8 frame ahead; limit 1 waits ~2 ms a frame. Opt-in `-dxm-low-latency`.
- Shader warm-up (option 3) not built: a session has ~5,000 pipelines, all from the disk cache, Metal compiles them
  in 7.1 s total in the background and only ~19 are not ready in time; the long frames are loading screens.
- `src/backend/pacing.mm` (new): app/window state, display sync, the latency limit and the capture guard moved out
  of present.mm (889 lines now).

## 2026-12-02: Tessera-macos: one Steam tool for every API; M2-M6; HUD
- Renamed to Tessera-macos (the user's choice). One tool `tessera-macos` (mode `auto`): `detect_api.py` reads the PE
  import table of the game's executables plus the DLL names in their bytes (UE loads its RHI modules at run time);
  E33, Lies of P and Cyberpunk come out `dx12`, their small launchers `unknown` (the tool also scans the four largest
  .exe in the game folder). dx12 -> runtime-d3d12mtl (ours); dx11/vulkan/dx9/unknown -> Protium's runtime (DXMT,
  KosmicKrisp, wined3d) with `-dx11` only for Unreal games. UE4 games on D3D12 get `-dx12` (Lies of P needed it by
  hand). A D3D12 start that exits non-zero within 30 s writes `dx11` to `<prefix>/tessera-api`. Our patched winemac.so
  (mouselook, no Vulkan) stays in our runtime only, so Vulkan games use Protium's own.
- GPU families: detection loop up to Apple12 (M6 and later); 64-bit atomic emulation now below Apple9 (M2 has 64-bit
  atomics on buffers only; Nanite's are on a 64-bit texture). Not testable here (M1 Pro only).
- HUD: CPU/GPU clock and power lines hidden (the user's choice); `D3D12MTL_HUD_POWER=1` brings them back; HUD line ids
  `io.github.tessera-macos.*`.

## 2026-12-02: DXM-CleanSR-v4 (no CNN) is the default

Offline kit: `~/projects/protium-release/testkit/sr` (`mfxpairs` makes 32-frame Halton-jittered, point-sampled
MetalFX outputs plus native ground truth in `runs/pairsN`; `cleansr_eval <dir> <strength> <metal> ` with env
`KERNEL`, `CRISP`, `EDGE` gives PSNR in linear light). MetalFX alone: 31.73 dB.

| variant | ΔPSNR |
|---|---|
| v3 as shipped (CNN 0.8, tanh soft clamp, edge AA, crisp 0.24) | −0.86 |
| v3 at 0.4 / 0.2 | −0.38 / −0.36 |
| no tanh clamp, no edge AA, crisp 0.24, CNN 0.2 | +1.10 |
| same, crisp 1.0, CNN 0 | +2.95 |
| crisp 0.8 / 1.3 | +2.63 / +2.93 |
| crisp 1.0 + hard clamp ±0 / ±0.25 / ±0.5 range | +1.35 / +2.76 / +2.94 |
| crisp 1.0, no stipple denoise | +3.02 (static pairs have no VSM stipple; kept) |
| edge AA 1.0 on top | +2.89 |
| CNN 0.8 with the new landing | −2.73 |

So the tanh clamp towards the range midpoint and the tangent AA flattened detail, and the CNN residual never helped.
New default `dxm_clean_sr_v4`: tile + tent, landing only, `CRISP=1.0`, clamp ±0.5 range, edge AA 0; 0.84 ms vs
1.68 ms offline. Live switches: `D3D12MTL_MFX_SR`, `D3D12MTL_MFX_CRISP` (v3 was removed later). Tool: `-dxm-no-sr`, `-dxm-sr-crisp=N`; UE
`r.Tonemapper.Sharpen` default 0 with DXM-SR (the pass runs before the tonemapper, so the two sharpenings stacked).

E33 greenhouse, one session, live A/B 25 s each, Sharpen 0: off 35.0 / 34.7, v4 34.5 / 34.5, v3 (CNN 0.8, crisp 0.24,
edge AA 1, new clamp) 33.9. 0 GPU errors. v4 looked crisper than off without halos;
the v3 CNN looks crunchy with jagged edges. Caveat: offline pairs are static LDR; watch for shimmer in motion.

## 2026-12-02: DXM-SR v5, our own trained CNN (default)

Data: 121 native-resolution E33 frames from a new capture (`tools/sr/capture.sh`, QM=0, DXM-SR off, turns and walks),
each made into MetalFX pairs at 58.8 % with 32 and 8 accumulated Halton frames (`mkpairs.sh`, point-sampled, jitter
sign −1). v4 outputs dumped as fp16 (`cleansr_eval` `DUMPDIR`) and used as the base. `train5.py`: MLX, residual dv on the
v4 output's mu-law luma, loss MSE in sRGB vs native, 32×64² crops, Adam 2e-3 cosine, 6000 steps (~3 min).
Validation: the earlier capture session (pairsN, 41 frames), never trained on.

| model (MAC/px) | held-out ΔPSNR vs v4 |
|---|---|
| sep8, head zero-init | +0.005 (no gradient into the body: zero head; fixed with 0.05× init) |
| full8 (~1400) | +3.86 (trained on pairsN split, optimistic) |
| sep8 (~430) | +3.92 (same split) |
| sep16 | +4.22 (same split) |
| full16 (~5000) | +4.14 (same split) |
| **sep8 on the new capture → pairsN** | **+3.04** (shader: 37.79 dB vs MetalFX 31.73, v4 34.67) |

A global affine fit in mu-law gains +0.005 dB, so the gain is spatial detail, not a brightness bias. On 4-frame
(unconverged) pairs v5 is still above v4 (+0.99 vs +0.65 over MetalFX). The Metal kernel matches MLX to 0.02 dB.
E33 live A/B (25 s each, heat drift during the run): off 34.8/32.5, v4 34.1/34.5, v5 33.6/32.7, 0 GPU errors.
Crops: v5 clearly resolves the railing pattern, rock texture and far boats with no halos.
Next: cheaper kernel (1.78 ms offline vs 0.81 for v4; threadgroup memory 13 KB), temporal-stability loss, data from
more scenes and Lies of P.

## 2026-12-02 — E33 "does not start": Protium.app had vanished

Steam launches ended at once with status 127 (`steam-tool.log`): `~/projects/protium-release/Protium.app` (0.6.1)
was gone, removed between 19:58 and 20:11 by nothing in our scripts (`Protium-0.4.1.app` too; /Applications still
has the untouched 0.4.1). Restored with `ditto` from `dl/0.6.1/Protium-0.6.1.dmg`; E33 presents again in 10 s.
The Steam tool now logs an ERROR line and shows an alert when Protium.app is missing, instead of a silent 127.

## 2026-12-02 — Frozen after Cmd+Tab (the user's report): present watchdog, presents on their own queue

- The user's log (Steam, ANR 2x FG, display captured): Cmd+Tab away ~9.6 s and back, the game paused itself (8 draws a
  frame, FG "Inactive"), `ANR frame generation: present queue did not finish in 0.5 s`, then
  `GPU error ... MTL4CommandQueueErrorTimeout (1) ... GPU time 3.998 s` on a game command buffer and every later one
  failed (0.000 s each): frozen for good. With FG off the normal present path did `waitForDrawable` on the **game**
  queue; a drawable macOS did not hand back stalled it past Metal's timeout.
- Not reproduced with the test hooks (`D3D12MTL_TEST_CMDTAB` 1/2/3, display captured or not, Finder activated by
  AppleScript, Esc menu): none makes Wine/the game lose focus as a real Cmd+Tab does (FG kept running). System
  Events key presses timed out (no automation permission).
- Fix: presents on their own queue by default (`D3D12MTL_PRESENT_QUEUE`, now default 1; measured equal before:
  36.26 vs 36.24, today with ANR 2x 61.5 vs 60.9 fps). The game queue only waits on the present queue's shared
  event, and a **present watchdog** thread (`d3d12mtl.present_watchdog`, 4 Hz) signals that event from the CPU
  when the present queue makes no progress for 1 s, then the next present starts a new queue (the stuck one is
  kept alive in `pq_graveyard`). A stuck drawable can now cost a second of display, not the game.
- Test: `D3D12MTL_TEST_PQ_STALL=N` makes present N wait for an event nobody signals; `make -f x64.mk test` runs
  `m1c_window` with it (watchdog fires after 1.0 s, 300/300 frames complete, 0 GPU errors). E33 with ANR 2x,
  display captured, simulated Cmd+Tab: 0 GPU errors.

## 2026-12-02 (night): less grain with FSR 4.1.2 as the yardstick; ANR ghosting check
- Yardstick: FSR 4.1.2 Lite exact (`fsr4-cyboman` build) in E33, ~11 fps, same save and views. Metrics on screenshots
  (scratch `imgcmp`): sharpness (Laplacian variance), grain (mean |luma − 3×3 median|), streak ratio.
- Native E33 frames are themselves gritty and offline v5 reproduces native well; FSR 4 is much smoother than native.
  In game at 50 % scale (864×559 → 1728×1117) the frames carry per-pixel render noise (dithered foliage and hair,
  stochastic shadows/GI) that the training pairs never had, and v5 sharpened it. Still foliage crop, grain: FSR 4 3.61,
  MetalFX alone 4.25, v5 (CRISP 1) 9–10; with the CNN alone (CRISP 0) 7.3, so most of it is the CNN.
- Fix: `tools/sr/mfxpairs.mm NOISE=a` multiplies each low-res pixel by (1 + a·u), u uniform in [−1, 1], new per pixel
  and frame. Pairs at a = 0.15/0.2/0.25/0.3, scale 0.588 and 0.5, 8–32 accumulated frames; `train5.py sep8` (12k steps).
  Held-out noisy pairs (a = 0.2, scale 0.5): 33.73 dB vs v4 31.72 (+2.0).
- In game (grid of live variants, same view):

| variant | still crop grain | full-frame grain / sharpness / streak |
|---|---|---|
| FSR 4.1.2 | 3.61 | 2.82 / 761 / 1.39 |
| MetalFX alone | 4.25 | |
| old v5, CRISP 1 | 9.3–10.0 | |
| v5n (noise), CRISP 1 | 7.05 | 5.47 / 3554 / 1.43 |
| **v5n, CRISP 0.5 (new default)** | **6.03** | 4.56 / 2595 / 1.45 |

  Walking (strafe) face crop: v5 5.07, v5n 3.80, FSR 4 3.19. Walking full frame streak: v5n 1.45, FSR 4 1.40.
  New defaults: the noise-trained weights (now the only v5 weights) and `D3D12MTL_MFX_CRISP` 0.5. Still sharper than FSR 4 (which is softer than native), with about half the extra grain of
  old v5. `docs/img/cmp_sr_v5n_fsr4.jpg` compares FSR 4.1.2, MetalFX alone and v5n.
- ANR ghosting (`anr_ab.sh`, ANR 2x, camera turn by `keysend mouse:6000:0:750` and strafing): generated frames match
  the real frames around the character's silhouette and foliage, no trails seen; network scale 0.8 vs 1 looks the same
  (turning: 27.4 vs 23.7 rendered fps). The blotchy jacket highlights while turning are in the real frames too
  (MetalFX in fast motion), not frame generation. 0 GPU errors.

## 2026-12-03: Cyberpunk 2077 in game (black frame fixed, markers batched)
- **Black frame:** every frame of Cyberpunk was black (menus and game). Its post-process tiling: a classifier CS
  (`h:87e161f9ebf460e9`, 8×8 threads over a 108×70 R8 tile mask) counts tiles with `InterlockedAdd` into a 24-byte
  `RWBuffer<uint>` (R32_UINT view, 6 elements), which two ExecuteIndirect tile shaders use as their dispatch
  arguments; they write the final RGBA8 target. A typed view is a Metal texture buffer of width `16k + elem_off`
  and the DXIL patch (`dxil_fix_typed_offsets`, only with libdxcompiler) adds `width & 15` to every index. A buffer
  smaller than 16 elements got k = 0, width = 6: every index moved by 6, the counts went past the end, the indirect
  dispatches were empty. Fix: every buffer gets a 256-byte tail (`kTypedViewTail`, room for the 15 extra elements of
  a 16-byte format), so the view is always `16 + elem_off` wide; views that still do not fit are logged.
  Test: `m3_indirect` "tile counts through a typed UAV of the argument buffer", now also run with
  `D3D12MTL_DXCOMPILER_PATH` (without DXC the patch is off, and the test passed before the fix).
  Ruled out on the way (cpbisect): sync-all, late vertex, sync PSO, no deferred clears, list merge, EI batching.
- Debug switches added (all env-gated): `D3D12MTL_LOG_EI` (ExecuteIndirect args/count buffers, WriteBufferImmediate,
  small CopyBufferRegion, buffer UAV clears), `D3D12MTL_TRACE_TEX=<substring>` (draws/dispatches binding a texture),
  `D3D12MTL_LOG_TEXTURES` (render targets, creation/destruction), `D3D12MTL_PEEK_TEX` (peek only some textures,
  `_` = space), `D3D12MTL_TRACE_ROWS` (constant buffer rows for `D3D12MTL_TRACE_PS`), `D3D12MTL_EI_STATS` dumps the
  last 30 EI records per queue in the profile report.
- **Markers:** Cyberpunk writes ~460 `WriteBufferImmediate` markers a frame (crash breadcrumbs). Each ended the open
  encoder (splitting render passes) and made its own compute encoder. Now they are collected and written by one
  `write_immediate` dispatch inside the open compute encoder, the next compute encoder, or at the end of the submit
  (a render pass that continues into the next list keeps them pending). Bar of the first Streetkid scene, same view:
  **19–20 → 30.5 fps** (FSR 2 Performance, Low, 1728×1117, not through the Steam tool); markers 465 encoders → 122
  flushes a frame. `m3_compat` checks markers around a copy.
- New Game: title → New Game → Regular Start → Normal → Streetkid → body → appearance → attributes → confirm reaches
  the first scene and gameplay (`testkit/cpnew.sh`; with a save the first menu item is Continue). `keysend` now finds
  Cyberpunk's window (`W2ViewportClass`) and has `click:X:Y` (client pixels; it also sends small relative moves, the
  game's menus ignore a bare `SetCursorPos`).
- Open: the bathroom mirror of the first scene shows no reflection (dark glass with streaks). `D3D12MTL_PEEK_DIR`
  hung the game there (render thread stuck on a queue lock while the peeked frame was written; Cyberpunk's own
  watchdog/error reporter is running) — use screenshots / traces instead for it.
- Remaining encoders a frame in the bar: render passes ~140, clear RTV ~60, compute ~80. GPU ~85–89 % busy.
- **Cyberpunk upscalers / frame generation (2026-12-03):** the game offers only Off / FSR 2.1 / XeSS 2.0 upscaling here,
  also as vendor AMD and also with AMD's own FFX DLLs back in place, so MetalFX upscaling through the FFX DLL never
  runs (the game only asks versions, never creates an upscale context). Its "AMD FSR 3.1 Frame Generation" (game
  restart needed) goes through `amd_fidelityfx_loader_dx12.dll` to our framegeneration DLL: ANR 2x in the bar
  55.6–57.5 fps shown (27.8–28.8 rendered, 30.5 without FG); walking + turning 49.6 shown, no visible artefacts
  apart from a slight double image of the quest text. The Steam tool now finds the game exe for non-Unreal games
  (largest .exe next to the FFX DLLs: `bin/x64/Cyberpunk2077.exe`) for mouselook and the DLL swap; the AMD vendor ID
  stays Unreal-only (Cyberpunk ships `amd_ags_x64.dll` and offers FSR FG on any vendor).
- **XeSS → MetalFX (`src/xess_metalfx`, 2026-12-03):** Cyberpunk has no FSR 3.1 *upscaling* (FSR 2.1 is compiled into
  the exe; FSR 3.1 is frame generation only; reports for patch 2.3 say the same), so the FFX DLL never upscales there.
  It imports 9 functions from `libxess.dll` (CreateContext, Init, Execute, GetInputResolution, GetVersion,
  IsOptimalDriver, SetVelocityScale, SetContextParameterF, DestroyContext). Our `libxess.dll` records the same
  d3d12mtl MetalFX command as the FFX DLL (MetalFX + DXM-SR); the Steam tool swaps it in (original kept as `.orig`).
  Cyberpunk inits with flags 0x1e (inverted depth, exposure texture, responsive mask, NDC velocity) and velocity
  scale (2, −2); NDC → pixels is ×(w/2, −h/2). XeSS Balanced = 864×559 → 1728×1117 (same input as FSR 2.1
  Performance). Still frames sharp and clean; while turning fast, characters just uncovered show blocky patches
  for a frame (MetalFX history rejection). With ANR 2x: 56.9 fps shown (28.4 rendered), as with FSR 2.1.
  `xessSetContextParameterF` gets odd parameter ids (values 0.4, 380, 0.88): ignored.
- Debug tools: `D3D12MTL_CAPTURE_DIR` and `D3D12MTL_PEEK_DIR` now run before the frame-generation branch of present
  (they never triggered with FG on). Peek no longer waits for passes of unsubmitted work while holding the queue
  lock (that was the hang), and reads back on its own thread (a long present stall made Cyberpunk break into its
  debugger, `int 3` in its watchdog); `D3D12MTL_PEEK_MINW` sets the thumbnail width threshold (full-size below 640).
  `D3D12MTL_LOG_TEXTURES=N` logs textures at least N wide. A full Metal capture (3 GB) of the mirror scene also
  tripped that watchdog.
- Mirror (open): new textures appear with the bathroom scene: 604×391 R11G11B10 (RT) and a 302×195 set (R8_UINT,
  R16_FLOAT RTs, R32_FLOAT and R16G16_FLOAT UAVs), ≈0.35/0.7 of the render size — likely the mirror's view. Next:
  peek the scene (now safe) to see whether these passes render anything.
- Automated runs stop working when the Mac locks its screen (`loginwindow` frontmost): the game is never active and
  presents are skipped by the Cmd+Tab guard (no fps lines).
- **Peek hang, real cause (2026-12-03):** with `D3D12MTL_PEEK_DIR` the game froze, then its watchdog broke into the
  debugger. `D3D12MTL_FAULT_LOG=1` (new: logs SIGSEGV/SIGBUS/SIGTRAP/SIGILL with d3d12.so on the stack) showed
  `objc_retain` faulting in `peek_uav`: the frontend's peek tables (`dbg_srvs` / `dbg_uavs`, view id → texture
  handle) kept handles of destroyed textures, and reused view ids pointed peek at freed objects. Wine turns a fault
  inside a unix call into an error returned to the PE side, so `queue_submit` returned **holding the queue lock**
  and the next signal waited forever (no crash, no trace). Fixed: `dbg_forget_texture` at resource destruction.
  The queue lock is now a `QueueMutex` that logs its holder (thread, call site) after 3 s of waiting
  ("queue lock ... held for 3.0 s by thread ... from d3d12.so+0x...") — that line is what found it.
  Peek also takes `@w=LO-HI` in the trigger file / `D3D12MTL_PEEK_ONLY` (passes LO..HI wide).
- **Cyberpunk mirror (still open):** the mirror's own view renders correctly: a ~383×273 (393×273 in another run)
  scene view with G-buffer, lighting and post, whose final HDR target shows V (thumbnails in the peek runs). The
  main view never shows it: the mirror area of the main HDR target is dark, and a later full-screen-ish pass draws
  black there. Not the cause: placed-resource aliasing (`D3D12MTL_HEAP_ALIAS=1`: still black), missing barriers
  (`D3D12MTL_SYNC_ALL=1`: still black, 0 GPU errors). Next: find the main-view draw that samples the mirror view
  (PSO ids change between runs; needs a stable shader hash in peek names) and check its shader translation.
- **Cyberpunk mirror fixed (2026-12-03): dual-source blending with no second output.** The reflection was there all
  along; the mirror's glass/dirt layer drawn over it (PS `h:62fdf17aff901ffa`, found by skipping each main-view
  pixel shader in turn with the new live `D3D12MTL_SKIP_FILE` and measuring the mirror area) blends
  `src + dst * SRC1_COLOR` (alpha: `ONE / INV_SRC_ALPHA`) with three render targets (RT1 null) and a pixel shader
  that declares SV_Target1 but never writes it. Metal cannot do dual-source blending with several attachments, nor
  with a function lacking the second output ("required for blending"); our fallback replaced the Source1 factors by
  their Source0 twins, so the reflection was multiplied by the dark glass colour. Missing source 1 now reads as 1
  (Source1 → One, OneMinusSource1 → Zero, `fallback_source1` in `shader.mm`; `D3D12MTL_DUAL_SRC1_MISSING=src0`
  restores the twins). 88 Cyberpunk pipelines take this path. `m4_dualsrc` tests it (0.75 grey; the twins give 0.375).
- **D3D12 logic ops emulated (same hunt, not the mirror's cause):** Cyberpunk XORs a flat uint into an R8_UINT mask
  (`LogicOp XOR`, write mask R) in both the mirror view and the main view; Metal has no logic ops and wrote the value
  as is. The pixel shader's SV_Target stores (i32/u32 elements, SM 6.0–6.5) are now rewritten through DXC
  (`dxil_emulate_logic_ops`, `dxil_patch.cpp`): the target is read with a `Texture2D<uint>` SRV in register space
  `kLogicOpSpace` that MSC turns into framebuffer fetch (`IRCompilerSetFramebufferFetchResourceSpace`), and
  `op(value, target)` is stored (all 16 D3D12 ops). `m4_logicop`: two overlapping rectangles XOR 4 and 6 → 4, 2, 6
  (was 4, 6, 6). `D3D12MTL_LOGIC_OPS=0` turns it off; the shader cache key carries the ops.
- New debug tools from this hunt: graphics PSO names end in ` h:<FNV-1a of the PS>` (stable across runs, unlike
  `#ids`; usable in `D3D12MTL_DUMP_MATCH`, `D3D12MTL_SKIP`, peek filters); `D3D12MTL_SKIP_FILE=<file>` (the skip list
  read live); `D3D12MTL_DUMP_DIR` also logs each dumped PSO's blend state; `D3D12MTL_TRACE_TEX_N` (descriptors scanned
  per table) and `D3D12MTL_TRACE_TEX_ARM=<Windows path>` (scan only while the file exists; deep scans run at 0.2 fps);
  `D3D12MTL_TRACE_TEX` also logs texture copies; peek reads R8_UINT targets. A deep descriptor scan is useless on
  Cyberpunk: its bindless tables hold every texture, so presence in a table says nothing about use.
- **E33 not slowed by the Cyberpunk work (2026-12-03):** greenhouse save, standing, 3 × 30 s windows each, same
  settings: build `a894b7d` (before Cyberpunk) 33.5 / 33.5 / 33.3 fps, current build 33.7 / 33.6 / 33.5 fps (same within
  noise). The queue lock from the peek fix polled every 200 µs when contended; it is now a `std::timed_mutex` (waiters
  wake at once, the holder is still logged after 3 s).

## Linux engine bridge (2026-12-03)
Goal: run games whose Easy Anti-Cheat has a Linux module (Elden Ring) with our backend. The engine is voile-lkd
(GPL-3.0; LKD = Linux system calls in a macOS process, plus FEX's Darwin port `fexdarwin-run` and the window server
`wsd`), MetalSharp's `source/lkd` branch, which adds FEX thunk plugins (`FEXDARWIN_THUNKS`). Checkout and builds live
in `~/projects/linux-engine` (not in this repo).
- `tools/linux-engine/build-wine.sh`: voile's Wine for x86-64 Linux (glibc 2.36) with zig cc + llvm-mingw.
- `tools/linux-engine/build-bridge.sh`: our PE `d3d12.dll`/`dxgi.dll` against that Wine, `d3d12.so` for x86-64 Linux
  (`src/linux_engine/guest.c`) and the host plugin `libtessera_bridge.dylib` (`src/linux_engine/host.mm` + the whole
  backend). Every unix call is one FEX thunk (`0F 3F` + SHA-256 of `tessera_d3d12_call_v1`); the plugin copies the
  call's struct, translates its guest pointers (guest address + `guest_base`) and calls `d3d12mtl_backend_call` on the
  calling thread.
- Shared (upload/readback) buffers must be guest memory: guest.c maps it before each shared `BUFFER_CREATE`, the host
  wraps the 16 KiB-aligned part with `newBufferWithBytesNoCopy` (`d3d12mtl_set_host_hooks`), freed mappings come back
  through `tessera_reclaim_v1`. (Mapping from the host with the plugin API's `guest_syscall(mmap)` returned garbage
  such as `0x9` on the second call.)
- Swap chains: no Cocoa view in the game's process. guest.c keeps 3 memfd frames per chain attached to the window's
  wsd window (`__wine_obelisk_window` property, passed in `d3dmtl_swapchain_create.wsd_window`); a present has the host
  copy the back buffer into a free frame (`d3d12mtl_present_to_memory`, a GPU copy, or a draw when the layout differs:
  RGBA8 → BGRA8, FP16 → BGRA8) and sends `WSD_PRESENT_REGION`. `TESSERA_LE_PROBE=1` logs each frame's first pixel.
- `tools/linux-engine/run.sh -t SECS -- /home/user/X.exe` runs a program (always under a time limit and
  `FEXDARWIN_SUPERVISOR_PID`: runaway guests once panicked the Mac).
- Result: every x64 test passes on the engine (m1a, m1, m1c windowed with 300 presents and pixel check, m2_*, m3_*).
- Present pacing: `Present(sync >= 1)` waits until wsd showed the previous frame (`obelisk_wsd_set_presented_listener`,
  at most two refreshes), so a game runs at most at the display's rate; `TESSERA_LE_NO_PACING=1` turns it off.
- The plugin finds DXC's `libdxilconv.dylib` / `libdxcompiler.dylib` beside itself (build-bridge.sh copies them):
  without them Elden Ring's SM 5 shaders became placeholders.

### Steam on the Linux engine (2026-12-03)
Proton's way (`tools/linux-engine/build-steam.sh`, after Voile's build-linux.sh): Proton 5b89db94's `lsteamclient` and
`steam.exe` built against the engine's Wine; Valve's Linux `steamclient.so` in the guest (`~/.steam/sdk64` ->
`/opt/steam`) talks over TCP (127.0.0.1:57343, Steam3Master) to the **Steam client running on this Mac**; voile-lkd's
`steam-hostpid.so` (preloaded through the root's `/etc/ld.so.preload`, which EAC does not strip) gives it the macOS pid
Steam checks. `run.sh -a APPID` starts the program behind `steam.exe`.
- The IPC method hashes change from build to build: Valve's `bins_sdk_ubuntu12` (build 1792618285) against the Mac's
  publicbeta 1795567705 gave `Unknown IPC call IClientUtils::0x...` in Steam's `console_log.txt`, then a crash in
  `steamclient_init_registry` (GetInstallPath returned nothing). Of 1,118 methods only 24 hashes were the same. The
  64-bit Linux client has its own channels, `steam_client_[publicbeta_]steamrt64`, which follow the Mac's builds
  (stable 1794536281 on both, publicbeta 1796257707 on both): build-steam.sh fetches `bins_sdk_steamrt64` of the
  Mac's channel (`package/beta`), and run.sh warns when the two builds differ.
- `tests/linux_engine/steam_probe.exe` (behind steam.exe): `SteamAPI_Init` 1, logged on, Steam ID present; Steam
  shows "Game process added: AppID 1245620".

### ELDEN RING on the Linux engine (2026-12-03)
`run.sh -g "<steamapps>/common/ELDEN RING" -a 1245620 -- 'Z:\opt\game\Game\start_protected_game.exe'`:
- EAC: `Launcher finished with: 301, 'Easy Anti-Cheat successfully loaded in-game'` (EOS bootstrapper 1.9.4, linux64
  module, "Wine module mapping").
- The game must start in its own folder (`Data0.bhd` is opened relative to it: "CSEblFileManager ... EBL mount failed"
  then `DL_PANIC` otherwise); run.sh now starts programs under `/opt/game` in their folder.
- First start: ~8,000 pipelines compile (all black for minutes); with the shader cache warm, logos, then the title
  screen ("PRESS ANY BUTTON", `docs/img/eldenring_linux_engine_title.jpg`) and, after a click and Return through
  `wsdctl`, the publisher's privacy-policy dialog (left unanswered). 0 GPU errors, no crash.
- Steam tool: games with an `EasyAntiCheat` folder go to the Linux engine when it is built (`-dxm-linux` forces it,
  `-dxm-no-linux` keeps the usual path); log in `logs/<appid>-linux.log`.

## 2026-12-03 evening: smoothness pass (E33, Cyberpunk, Elden Ring on the Linux engine)
- **E33 hitch of ~45 ms every 8.9 s was the test harness:** `D3D12MTL_SCREENSHOT_DIR` saved a quarter-size frame every
  300th present, waiting for the GPU each time. Periodic shots are now opt-in (`D3D12MTL_SCREENSHOT_EVERY=N`; touching
  `<dir>/shot` still takes one). Steam-tool launches never set the directory. E33 greenhouse, 3 × 30 s: 33.6-33.8 fps
  (same as before), worst frame ~36 ms once the shots were gone. Runs disturbed by `sample` on the game show 60-75 ms
  frames; ignore those.
- **Cyberpunk (Streetkid start, Low + XeSS→MetalFX): 26 fps with the GPU ~70 % busy.** Its ~9 `redDispatcher` threads
  submit to one queue; our replay under the queue lock costs ~27 ms of CPU a frame (sampled: dispatch, draw,
  begin_render_pass, AGX encoder creation, ~60 clear-RTV encoders), so the GPU waits for late commits (~12 ms a frame).
  The fix is open-work item 5 (encode at Close() / in parallel), not a setting.
- **Linux engine present is asynchronous:** `d3d12mtl_present_to_memory` returns the queue's timeline value instead of
  waiting, and a guest present thread waits for it (`tessera_present_v1` op 2) and sends `WSD_PRESENT_REGION` in order.
  Elden Ring's title: **60 fps (its cap) vs 39** with the wait on the game's thread; m1c passes. `TESSERA_LE_FPS=1` logs
  fps, worst frame and time in Present every 5 s.
- **Linux engine gamepads:** run.sh starts voile's `obelisk-input` (SDL3, the Mac's controllers) at
  `/run/obelisk/input.sock`, which the engine Wine's `winebus.sys` (bus_obelisk.c) reads; its client connects. Not yet
  tried with a real controller (macOS may ask for Input Monitoring).
- **Metal HUD on the Linux engine:** `-dxm-hud` sets `MTL_HUD_ENABLED=1` for `wsd` only (it owns the CAMetalLayer); our
  custom HUD lines are not there (the backend runs in the game's process). The Mac Steam overlay is not injected
  (run.sh drops `DYLD_INSERT_LIBRARIES`).

## 2026-12-03: E33 flicker in the parry tutorial = MetalFX auto exposure
In the paused "Counter" tutorial, about 1 real frame in 3 was black under the UI (FG on or off). Peek: the scene
colour going into MetalFX was steady (mean ~0.21) while the MetalFX output (RGBA16F 1728x1120) was exactly (0,0,0,1)
in the bad frames. E33's FFX context asks for auto exposure (flags 0x39, no exposure texture), which we passed on as
`autoExposureEnabled`. Live A/B (`D3D12MTL_MFX_AE`, 15 shots each, twice): on 5-6 of 15 frames black, off 0 of 15.
MetalFX auto exposure is now off by default (exposure 1 without a texture); `D3D12MTL_MFX_AE=1` brings it back.

## 2026-12-03: Linux engine, screen in points and gamepads under Steam
- wsd reported the Retina screen in pixels (3456x2234), so ELDEN RING saved 3456x2234 full screen. run.sh now starts
  wsd with `--render-percent 100/backing scale` (the game sees 1728x1117, as WINE_MAC_RETINA=0 on the usual path);
  `-dxm-retina` keeps the pixels. A game that already saved the pixel size keeps it until its own settings change (ER's
  `GraphicsConfig.xml` was set back to 1728x1117 by hand).
- Pads were seen when obelisk-input ran by hand but not from Steam: Steam passes `SDL_GAMECONTROLLER_IGNORE_DEVICES`
  (its own and the physical pads, behind a virtual pad macOS does not have here). run.sh clears Steam's SDL hints for
  obelisk-input; the DualSense Edge (054c:0df2) is then added and the game's winebus connects.

## 2026-12-03: Cyberpunk +27 %: chunked commits off
Cyberpunk (Streetkid save, Low + XeSS→MetalFX) ran 22-24 fps with 33 ms of CPU a frame in submits. The ~10 submitting
threads never waited for the queue lock (0.0 ms per 1000 submits), so parallel submits would not help. Per-op timing in
the replay accounted for ~18 ms; the rest was the chunked commits (`D3D12MTL_CHUNK_US=0`: a commit at every encoder
boundary, ~186 a frame, ~22 500 per 5 s). Live A/B: off **30.7 fps** (6.6 ms CPU in submits, GPU idle 0.5 ms a
frame: GPU-bound now) vs 24.1 / 23.5 with them; 1000 and 3000 us gave the same as off. E33 greenhouse (QM 2, 25 s
windows, twice): off 30.6, 1000 us 30.3, 0 30.2. Chunks are now off by default (`D3D12MTL_CHUNK_US=N` turns them on).
A non-indexed draw costs ~52 us on Cyberpunk's replay thread: almost all are the first draw of a pass (pass begin and
the previous encoder's end). Grouping pending colour clears into multi-attachment passes gave nothing (dropped).

## 2026-12-03: tessellation (hull/domain shaders) through MSC's emulation
Elden Ring draws ~430 k patches a minute (1-, 2- and 3-control-point patch lists, 110 PSOs with HS+DS); all were
placeholders. Now as MSC's `IRRuntimeNewGeometryTessellationEmulationPipeline` / `IRRuntime4Draw(Indexed)PatchesTessellationEmulation`,
in our own code (shader.mm `compile_gs` + the mesh-pipeline branch, backend.mm `draw_tess`):
- object stage: the VS object variant (`tessellationEnabled` = true) with the stage-in function and `irconverter_hull_shader`
  linked (constants `vertex_shader_output_size_fc`, `max_tessellation_factor_fc`); mesh stage: MSC's passthrough geometry
  shader for the tessellator's output primitive, with `irconverter_tessellator` and `irconverter_dxil_domain_shader` linked;
- per draw: draw info from the HS/DS reflection (patches per object threadgroup, control points, threads per patch, DS
  primitives per mesh threadgroup), 15360 bytes of object threadgroup memory, the hull/domain root arguments at buffer 3,
  MSC's tessellator tables (0.7 MB, `ir_tessellator_tables.h`, one buffer per device) at buffer 7 (vertex slot 1, rebound by
  the next ordinary draw); all patch-list topologies are `IRRuntimePrimitiveTypeTriangle`.
Not covered: tessellation + geometry shader (placeholder), ExecuteIndirect through emulated GS/tessellation (skipped).
Test `m4_tess`: tri patches (instanced, indexed, factor 0 culls), 1-control-point patches expanded to quads, 300 patches × 3
instances. In Elden Ring 0 topology errors after; its grey boxes in the fog are another bug (one SAT material, `h:30b30a58…`).
The Linux engine now forwards `D3D12MTL_*` into the guest too (our PE front end reads them there).

## 2026-12-03: ExecuteIndirect through emulated geometry shaders / tessellation
`draw_gs` and `draw_tess` are one `draw_mesh` (`mesh_setup` gives the IRRuntimeDrawInfo and threadgroup sizes). An
ExecuteIndirect with such a pipeline was skipped; now `execute_indirect_mesh` ends the render pass, runs `ei_mesh` (one
thread per packed command: the draw info with the draw's instance count as `gsInstanceCount`, and the object threadgroup
count `(count - overlap + stride - 1) / stride` × instances), then one `drawMeshThreadgroupsWithIndirectBuffer` per command.
`m4_gs` covers indirect draws and indexed draws (2 commands, the first empty).
Elden Ring: its floating golden embers (`VS_Main` + GS + `PS_SingleTexture`, ExecuteIndirect) now show, as on Windows.
Still open there: Stormveil seen from the Chapel of Anticipation. The distant view (`OutputColorPS`, a screen quad) draws the
castle, then a fog/cloud material (`SATPSMain h:b0269962ff009a31`) covers most of it while the camera stands still; turning
the camera shows the castle. Peek: no texture copy between those passes. The grey boxes (`h:30b30a58…`) are real geometry.
Skip lists (`D3D12MTL_SKIP_FILE`) separate names with `|`, not newlines.

### Elden Ring: Stormveil hidden from the Chapel of Anticipation (2026-12-03, open)
- Shader dumps now log each PSO's depth-stencil state (`dump: PSO #N depth … stencil …`).
- `OutputColorPS` (h:61b2653d42bb85d0) only writes a constant colour from `cbColor`: depth test GREATER_EQUAL, no depth write; it does not draw the castle.
- The castle towers are drawn but covered: skipping the `Clouds9` material (h:b0269962ff009a31) or the volumetric fog passes
  (`WriteInjectingDensityCS`, `CS_SolveVolumetricFog`) shows them. So the volumetric fog over far distance is too dense.
  Fog chain: `WriteInjectingDensityCS` (adds into `g_rwInjectingDensity`) → `CS_WriteInScattering` (temporal blend with
  `g_PrevInjectingDensity`, clipped by `g_SceneMaxDepth` from `DownSampleDepth16CS`) → `CS_SolveVolumetricFog`.
- Ruled out (wrongly, see below: occlusion queries were the cause): the depth-stencil state of the clouds and the colour fill.
- 2026-12-04: peek reads any depth plane of a 3D texture (`D3D12MTL_PEEK_Z=<0..1>`, live). The fog volumes look sane
  (directional-light shadow volume has shadows: mean 0.5 at 3/4 depth; result volume transmittance ~0.15 at the far end,
  the same still and while turning). The castle is in the G-buffer (normals show the tall tower and the box-like LOD
  pieces) and survives lighting (`PS_Composite`); `PS_SceneComposite` (g_InScatterTex + g_SceneDepth, analytic height
  fog beyond the volume's range) turns the whole distance into a flat grey. Main depth: R32G8X24 viewed as R32_FLOAT
  (Metal Depth32Float_Stencil8). Next: the castle pixels' depth and that pass's analytic-fog inputs.
- Peek copies depth SRVs too (the depth plane, as R32Float) and writes one-channel float copies raw
  (`f<frame>_<seq>_<w>x<h>_<bytes per row>.f32`). The Chapel's depth buffer has the whole castle (towers, walls,
  crenellations, ~1.2e-4 reversed-Z) plus the floating flat boxes (~2.3e-4, nearer); `PS_SceneComposite`'s output is
  the same still and while turning (faint castle under fog). So the castle is drawn with depth; what remains is fog
  strength at ~1 km and the flat boxes (opaque material h:30b30a5827f7d1a6, no alpha test).


- 2026-12-04 (later), the fog volumes again, numbers from peek at several depth planes: result volume transmittance
  0.99 (plane 6/26), 0.75 (13), 0.26 (18), 0.19 (23-24); in-scatter at the far end ~(0.018, 0.037, 0.043), several times the
  lit scene (~0.008), hence the flat cyan-grey. `g_SceneMaxDepth` (96x56 R16F) is 65504 everywhere (no writer this
  frame; the -inf seen before came from the old -FLT_MAX clear), so no slice is clipped. Checked and fine: the fog's
  shadow map (4096x2048 Depth16, castle visible in it), its sampler (heap s12: comparison GREATER, border, LOD 0),
  cascade constants (splits 32/160/900, 8 samples), the UAV clears of 3D textures, and the floating boxes' input
  layout (R32G32B32 position, RGBA8 UINT normals, RG16 SINT UVs). Still unknown whether the fog density or its light is
  wrong. Debug aids added: peek decodes Depth16/R16Unorm; `D3D12MTL_TRACE_PS=<name>` logs a compute pipeline's static
  samplers and a graphics pipeline's input layout; table traces show 16 entries and sampler comparison functions.

### Elden Ring: GPU timeouts from the embers' geometry shader (2026-12-04, fixed)
- Since `6026dac` (indirect draws through emulated GS/tessellation) every run hit `MTL4CommandQueueErrorTimeout` within a
  minute of gameplay (8 ms of GPU time: a fault, not a long workload). Bisected to that commit, then to the one pipeline it
  enables: the embers (`VS_VFX_StandardParticle` + `GS_VFX_StandardParticle`, ExecuteIndirect of ~2,700 points, VS reads
  `StructuredInstance[SV_VertexID]`). 1 point: no fault; 2,700 (CPU-written args too): fault.
- Cause, reproduced in `m4_gs` (point list, VS 7 × float4 = 112 bytes, GS 12 outputs, `maxvertexcount(8)`): MSC's
  `IRRuntimeCalculateDrawInfoForGSEmulation` gives 146 primitives per object threadgroup (16352 / 112), with 7 per mesh
  threadgroup; the partial last mesh threadgroup loses primitives at the object threadgroup's edges (2 of every 146, at
  random also elsewhere). The primitives per object threadgroup are now a multiple of the mesh threadgroup's (140): all
  4096 test points drawn, and 0 GPU errors in 2 min of Elden Ring.
- Also: GS/tessellation pipelines tell MSC their input topology (`IRCompilerSetInputTopology`, required for points per
  metal_irconverter.h); clear colours of 16-bit float targets are clamped as D3D rounds them (-FLT_MAX clears to -65504, not
  -inf), in RTV clears and UAV clear patterns. Traced pipelines (`D3D12MTL_TRACE_PS`) log their indirect draws too.

### SV_CullDistance as clip distance (2026-12-04)
- Elden Ring logged `[metal-shaderconverter] Warning: Unsupported: culldistance` for 48 shaders: MSC drops cull
  distances, so primitives the game culls that way are drawn anyway. A building near the Stormhill bridge flickered
  frame to frame (its lower body there and gone, the floor with holes), as if two LODs fought.
- `dxil_patch.cpp` (`rewrite_cull`) turns each `SV_CullDistance` output into `SV_ClipDistance` (signature semantic kind
  7 -> 6, names matched in any case) before MSC, in `convert()` and in the GS/tessellation path. Equal for primitives whose
  vertices are all negative (per-object LOD masks); a primitive with mixed signs is clipped where cull would keep it.
  `D3D12MTL_CULL_TO_CLIP=0` turns it off. Test `m4_culldist` (half the screen with -1 everywhere: black, before green).
- In game: 0 warnings, 0 GPU errors. The Chapel view is unchanged (its grey boxes and fog are something else); the
  flickering building not yet checked in game.


### Elden Ring: objects fade out while the camera stands still (2026-12-04, fixed)
- The Stormhill tower by the lift, the distant buildings and Stormveil seen from the Chapel vanished into the fog/cloud
  colour while the camera stood still and came back while it turned (the user's video: the tower half faded in).
- Cause: Elden Ring culls with D3D12 occlusion queries (two `OCCLUSION` heaps, ~300 `BeginQuery` and resolves of single
  queries every few frames). We do not measure them; `ResolveQueryData` wrote a sample count of 1 for each, which the game
  reads as "almost hidden": it fades the object out. Objects turning into view are drawn until their first result.
- Fix: occlusion queries resolve to 2^24 samples (binary ones stay 1): all queried objects visible. `m4_queries` checks it.
- At the lift save: tower, castle, gate and town visible in still and swinging frames and after 20 s standing still;
  ~27 fps; 0 GPU errors. Real visibility results (Metal counting mode) only if occlusion culling turns out to matter for fps.
- Ruled out on the way: no pixel or vertex shader writes UAVs, no culling compute pass; fog density is ~50 % higher still
  than while turning (temporal reprojection; its ping-pong textures are cleared each frame).

## Elden Ring on the usual Wine path: FEX statistics crash (2026-12-04, fixed)
- Steam's `start_protected_game.exe` (Easy Anti-Cheat's launcher) waits forever under macOS Wine. The user's
  workaround: rename it to `start_protected_game1.exe` and put a copy of `eldenring.exe` in its place (the game
  then plays offline).
- The game then crashed within a minute of becoming the active app (not while the screen was locked). The crash is an
  access violation on the main thread inside FEX (`libarm64ecfex.dll` +0x18D50, `ContextImpl::TryCompileBlock`): it
  adds JIT cycles to the thread's statistics slot at 0x7000000040 (the first slot after the 64-byte header of FEX's
  stats region), which was no longer mapped. Wine cannot dispatch it (the fault is on FEX's own stack).
- `FEX_PROFILESTATS=1` was set by the Steam tool whenever the HUD is on (`D3D12METAL_HUD=1`). Turning it off fixed the
  crash: 3 of 3 runs with no crash, against 2 of 2 crashes with it on (mouselook made no difference). The HUD's FEX line
  is now opt-in (`-dxm-env:FEX_PROFILESTATS=1`).

## Mouselook: raw input for its moves (2026-12-04, fixed)
- First real test (Elden Ring, MacBook trackpad): clicks worked, the camera did not turn. `WINEMAC_INPUT_STATS` showed
  mouselook engaged (cursor hidden, the game re-centring with SetCursorPos + ClipCursor every frame, `getpos_calls` 0),
  no GCMouse device (`raw_mice` 0), and the pointer fallback posting ~125 relative moves a second to Wine.
- Protium's winemac sends pointer messages with `SEND_HWMSG_NO_RAW` and raw input only from an event's `raw_x`/`raw_y`;
  mouselook's events (`raw_flush` and `postMouselookMotion`) left them 0, so a game reading WM_INPUT got nothing.
  They now carry the same counts. Elden Ring's camera turns with the trackpad and mouse (the user's test).

## Occlusion queries with Metal visibility results (2026-12-04)
Before, every occlusion query resolved to 2^24 (all visible: a value of 1 had made Elden Ring fade out visible
buildings). Now a query heap of type OCCLUSION owns a READBACK buffer (8 bytes a query). BeginQuery/EndQuery become
`D3DMTL_CMD_QUERY`: the back end attaches the buffer as the render pass's `visibilityResultBuffer` with
`MTLVisibilityResultTypeAccumulate` and sets `setVisibilityResultMode:Counting offset:index*8` / Disabled; a query begun
in an open pass without that buffer ends the pass (the next draw reopens it with the buffer). ResolveQueryData becomes
`D3DMTL_CMD_RESOLVE_QUERIES`: a kernel copies the counts (binary: 0/1) and zeroes them, so the next use starts at 0.
`D3D12MTL_OCCLUSION_FAKE=1` keeps the old constant (live through `D3D12MTL_LIVE_FILE`: the resolve writes 2^24).
Elden Ring: ~28 queries and 28 resolves a frame, 0 pass splits; the user reported a small fps gain (no A/B) and no
fading objects. `m4_queries`: hidden quad 0, visible 512 pixels, binary 1/0, a second submit counts from 0.

## Render passes go on through barriers on other resources (2026-12-04)
Before, every ResourceBarrier inside an open render pass ended the pass (store, then a new pass with load and a full
queue barrier). Now the frontend tracks the list's bound RTs and DSV (`OMSetRenderTargets`) and flags a barrier
`D3DMTL_BARRIER_PASS` when it names one of them, is an aliasing barrier, or comes before the list set any targets. A
render pass with no UAV draws keeps going through an unflagged barrier: its stages become the pending queue barrier of
the next encoder (D3D12 forbids reading a bound target through a view without a transition, and the only writes in such
a pass are to its targets). `D3D12MTL_PASS_BARRIER_KEEP=0` (live) = old behaviour. Test `m4_passbarrier` (both ways, under
the debug layer): a barrier on a bound target still ends the pass, one on an unrelated texture does not, and the sampled
results are right.
- Profile (`D3D12MTL_PROFILE=1`, "barriers in passes"): Elden Ring ~11 barriers a frame go on, ~150 end a pass because they
  name a target (RT → SRV after drawing: needed), 0 for UAV draws. E33: ~9 go on, ~7 end for a target, ~1 for UAV draws.
- Live A/B (alternating 25 s windows, standing): E33 34.63 vs 34.40 fps (+0.7 %, 2 of 3 pairs up), Elden Ring 37.43 vs
  37.32 (+0.3 %). Small, kept.
- Barriers inside passes with UAV draws (encoder barriers instead of ending the pass) were not built: ~1 a frame in E33,
  0 in Elden Ring.
- Narrower queue barriers per encoder (wait only on producers) were not built either. A Metal 4 queue barrier holds only the
  encoder it is encoded in (MTL4CommandEncoder.h), so an encoder that skips it may overlap any earlier work, including
  work an earlier application barrier ordered it after. Doing it right needs each encoder's reads, which bindless
  descriptor heaps hide. Elden Ring starts ~250 encoders a frame: ~50 first of a list, ~147 after an application
  barrier, ~56 with none; at 6-16 µs a barrier (encoder_bench) the ceiling is under 1 ms a frame.

## Proposals checked and not built (2026-12-04, Elden Ring at its save, 37 fps, GPU-bound)
- **Direct-to-Display:** the Metal HUD says "Composited", but WindowServer used 0.0 ms of GPU a second while the game ran
  (`testkit/gpuusers.py`, 2 × 5-10 s; the game's process ~1000 ms/s). The 1x scaled drawable is composited by the
  display hardware, not the GPU; the gap between frame interval and GPU time is GPU idle, not a compositor cost.
- **SIMD-group max before the emulated 64-bit atomics:** Elden Ring has no Nanite (the HUD's vertex time is its own
  vertex work), and lanes of a wave write different visibility-buffer pixels, so a wave-wide max would be wrong without
  a match by address. E33 already skips most of them (EARLYZ).
- **Memoryless attachments:** D3D12 textures outlive a pass, and 0 of 2499 stored attachments were cleared with no work
  in between (see Store actions above).
- **Redundant binding filter / smaller command packets:** CPU-side only (the stream crosses to the Unix side once per
  ExecuteCommandLists; root arguments are emitted only when dirty). The submit thread spends 5.6 ms a frame while the GPU
  is 100 % busy, so no fps to gain here; worth it only in a CPU-bound scene.

## HDR through AMD AGS: Elden Ring (2026-12-04)
Elden Ring's HDR setting was greyed out. It never calls IDXGIOutput6::GetDesc1, CheckColorSpaceSupport or
DisplayConfigGetDeviceInfo: it imports `agsInit`/`agsSetDisplayMode`/`agsDeInit` from AMD's `amd_ags_x64.dll` (AGS 5.0.5,
next to the game) and `nvapi_QueryInterface`, and asks AGS only when the DXGI adapter is AMD (with Apple's ID agsInit is
never called). With no AMD driver, AGS reports no HDR display.
- `src/ags_metal/ags.cpp` (→ `amd_ags_x64.dll`, AGS 5.0.x structures from AMD's MIT header as in Proton's
  `amd_ags.h`): one device (the DXGI adapter's IDs), one display with `AGS_DISPLAYFLAG_HDR10` when our DXGI output
  reports G2084 (EDR screen), primaries and luminance from GetDesc1. `agsSetDisplayMode` PQ / scRGB / SDR calls
  `d3d12mtl_set_output_color_space` (new d3d12.dll export); each swap chain applies it at its next Present once the
  back buffer format can carry it (SetColorSpace1 path: PQ → Extended Linear EDR). Log: `<game log>.ags`.
- Steam tool: replaces an AGS **5.0.x** `amd_ags_x64.dll` in the game folder (FileVersion checked; the game's kept as
  `.orig`, put back with `-dxm-no-hdr`) and then reports vendor AMD (`0x1002`) unless a vendor was chosen.
- Elden Ring: HDR selectable; turning it on resizes the swap chain to R10G10B10A2 and calls agsSetDisplayMode(PQ);
  the layer goes to PQ → EDR. In game 36.9 fps (37 before, AMD ID and HDR), 0 GPU errors. Not yet seen by the user on
  the XDR screen.

## PlayStation pads reach games as themselves (winebus fixes, 2026-12-04)
A DualSense (Edge, 054c:0df2) appeared to every game as an Xbox pad (XInput), with weak rumble. winebus is meant to
prefer the raw HID device for DualSense/DualShock 4 (`is_hidraw_enabled`): SDL brings the pad first (an XInput
gamepad), then the IOHID bus brings the raw device and the SDL one is unlinked. Two winebus bugs undid that
(`+hid` trace in a bare `wine cmd` in the Elden Ring prefix, pad on USB):
- **Concurrent bus relation rebuilds:** ntoskrnl's `handle_bus_relations` runs on the calling thread and replaces
  the child list with the one it queried at its start, unlocked. The SDL thread, still starting its device, finished
  after the IOHID thread and removed the raw DualSense, keeping the SDL one. Now `invalidate_bus_relations()` holds a
  critical section around `IoInvalidateDeviceRelations`.
- **Double unlink:** the replaced SDL device is unlinked from `device_list` when the raw twin arrives and again in
  IRP_MN_REMOVE_DEVICE; the second `list_remove` re-linked its stale neighbours and dropped the raw device (11,300
  "could not find device for IOHID bus device" a run: its reports went nowhere). `list_init` after the remove.
- Result: one raw HID DualSense (no WINEXINPUT child), its reports delivered. Games with PlayStation support read it
  as on Windows (button prompts, their own rumble). Patch: `patches/wine-winebus-pad-relations-protium-0.6.1.patch`
  on `~/projects/wine-protium-061`; built in `~/projects/proton-macos-build-061/wine-aarch64`
  (`make dlls/winebus.sys/aarch64-windows/winebus.sys`, llvm-mingw on PATH), stripped into the runtime's
  `aarch64-windows/winebus.sys` (Protium's kept as `winebus.sys.protium`).
- In games it still was an Xbox pad (the player's Cyberpunk: Xbox prompts): Protium's steamplay-run.sh exports
  `PROTON_DISABLE_HIDRAW=1` by default (every pad through SDL as an Xbox pad; its `controller=playstation` option = 0),
  so winebus ignored the raw device. The Steam tool now exports `PROTON_DISABLE_HIDRAW=0`; `-dxm-pad-xinput` sets 1 for
  games that know only XInput (they lose a raw PlayStation pad, as on Windows without Steam Input). Elden Ring launched
  through Steam: "creating hidraw device 054c:0df2", the SDL twin dropped.
- Not yet checked in a game by the player (prompts, rumble), nor over Bluetooth (winebus has a DualSense BT report fixup).

## Stronger controller rumble (2026-12-04)
- The player found rumble weak in every game (DualSense Edge). XInput motor values reach the pad almost linearly
  (winexinput → winebus HID haptics report → `SDL_JoystickRumble` → SDL's PS5 driver, `>> 8` into the 0–255 motor
  bytes), and the DualSense's emulated rumble is soft at low and mid values, which most game effects use.
- winebus patch (`patches/wine-winebus-rumble-protium-0.6.1.patch`): `rumble_boost()` maps each motor value
  through `in^gamma` (`WINEBUS_RUMBLE_GAMMA`, default 0.6: 20 % → 38 %, 50 % → 66 %, 100 % unchanged; 1 = off), on the
  SDL path (`sdl_device_haptics_start`) and in DualSense raw HID output reports (`bus_iohid.c`: USB 0x02 effects at +1,
  Bluetooth 0x31 at +3 with the CRC-32 over `0xA2` + 74 bytes recomputed), only when a rumble enable bit is set. Those
  reports also get `EnableBits3 |= 0x04` (the firmware's improved rumble emulation, ≥ 2.24, as SDL sets it).
- Checked offline (curve, CRC equal to zlib's, patched bytes); the pad was not connected, so the feel is the player's call.
  Steam tool flag `-dxm-rumble=N`.

## Pad mode per game (2026-12-04)
- Elden Ring saw no pad with the DualSense Edge as raw HID (Steam Input off): it loads XINPUT1_4 and DINPUT8, enumerates
  the HID device (HidD_GetAttributes, value caps) and never reads it. Raw HID only suits games with their own
  PlayStation support, so the Steam tool picks it only when the game's executables contain "DualSense" (ASCII or
  UTF-16): Cyberpunk 2077 and Expedition 33 yes; Elden Ring and Lies of P no (XInput: `PROTON_DISABLE_HIDRAW=1`).
  `-dxm-pad-raw` / `-dxm-pad-xinput` force it; the choice is logged as "pads:" in steam-tool.log.
- Steam runs the tool as x86-64 (Rosetta). There `/usr/bin/python3` (an xcrun shim without an x86-64 slice) fails
  ("unable to load libxcrun"), so every Python step of the tool had silently failed under Steam: this pad check
  (Cyberpunk got XInput), the AGS DLL version check and `detect_api.py` (auto mode got "unknown"). The tool now runs an
  arm64 Python by its own path (`$PY`: the Command Line Tools' `usr/bin/python3`, Xcode's, Homebrew's).

## Command allocator memory: the "RAM never comes back" leak (2026-12-04)
- The player saw RAM climb after new areas or setting changes and never drop (Elden Ring 15-16 GB). `footprint` of ER:
  12-13 GB, of which "IOAccelerator (graphics)" 4.4 → 5.9 GB in a few minutes standing still, in ~48k 96 KB + ~17k 32 KB
  regions, while `MTLDevice.currentAllocatedSize` stayed at 2.1 GB. `heap` showed ~68k `IOGPUMetalPooledResource`
  (= the region count). The new `memory:` log line found them: the queues' 57 pooled `MTL4CommandAllocator`s held
  4.4 GB and grew ~0.5 GB/min at a constant count. `reset` marks an allocator's heaps for reuse but they kept growing
  and are never released (MTL4CommandAllocator.h has no trim).
- Fix: an allocator whose `allocatedSize` is past `D3D12MTL_ALLOC_CAP_MB` (live, default 32) is released instead of
  reset when it is reused (queue pool, present queue, ANR presenter, texture zeroing). ER after the fix: footprint
  8.5-8.6 GB, flat; IOAccelerator 0.9 GB; allocators ~0.8 GB; ~30 dropped a second.
- Live A/B in ER (3 rounds x 30 s each): cap 0 (old) 29.6 fps, 32 MB 30.0, 64 MB 30.1, 16 MB 25.2, 8 MB 24.6 (new
  allocators are expensive when every few submits need one). 0 GPU errors.
- `m4_atomic64` fails now and then on both old and new code (1 in 8-10 runs on an idle GPU, more often while a game runs).

## 2026-12-04 — Expedition 33: the game's own Lumen, Nanite off on M1

The user saw a grey, washed-out picture that flashed bright crossing a boundary in a canyon. DXMT (D3D11)
showed the game's warm sunlit colours. Under D3D11 the tool writes no Engine.ini, so the game ran its own
Lumen; under D3D12 we forced SSGI + SSR. SSGI lost the sun's bounce (rocks grey/green, sky light everywhere)
and, being screen-space, flipped the exposure as the view changed. Live toggles of our own mechanisms
(pass barriers, late vertex, allocator cap, DXM-SR, EI batching, occlusion queries) changed nothing.
- `-dxm-gi=game` (no GI / reflection keys): warm sunlight back, but shadowed areas pitch black.
- `-dxm-gi=game -dxm-no-nanite`: right picture, ~37 fps (DXM-SR, 864x559 -> 1728x1120).
With emulated Nanite, Lumen's surface cache (card capture of Nanite meshes) comes out black: open work.
New defaults: `D3D12METAL_LUMEN=game`, Nanite off on M1/M2 (`-dxm-nanite` brings it back).
Engine.ini in the prefix disappears after E33 runs; the tool writes it again before every launch.
- BC <-> uncompressed texture copies (2026-12-04): UE's runtime virtual textures are compressed on the GPU into an
  R32G32B32A32_UINT (or R32G32_UINT) UAV, then copied into the BC3 (BC1) physical texture, one texel per block. A Metal
  blit needs equal pixel formats; it copied garbage (60 of 64 words wrong in a test; the debug layer asserts). E33's
  landscape samples such a texture in its Nanite compute material (formats 123 -> 134, 130x130 blocks). The copy now
  goes texture -> upload-memory buffer -> texture (`copy_bc_reinterpret`, test `m3_formats` 14). Without Nanite the
  same spot is as dark in the shade, so whether this was the black ground with Nanite is for the user to judge.

## 2026-12-04 — Expedition 33: debugging tools from the dark-meadow hunt

`-dxm-cvar:NAME=value` (any UE cvar into Engine.ini), `D3D12MTL_DUMP_MATCH` takes `|`-separated names, and regression tests of two UE
patterns Nanite's shading binning uses: `m4_wavebin` (wave-op bin counting loop) and `m4_recordindex` (space3 root
constants per ExecuteIndirect record); both pass.

## 2026-12-05 — Expedition 33: dark VSM with Nanite = Nanite's hardware raster path; compute raster only on M1/M2
- Symptom (canyon save, Nanite on): ground, grass and characters in shadow; VSM composite mask mean 0.048 vs 0.27
  with Nanite's compute rasteriser alone (`r.Nanite.MinPixelsPerEdgeHW=100000`).
- Page-table-aware compare of the physical page pool (bad vs good run): the bad pages hold a flat, smooth surface
  at a constant world height above the ground (depth offset halves per clipmap level), drawn by
  `HWRasterizeVS/PS` clusters, almost all of one GPU-scene instance (dropping its HW clusters alone: mask 0.265).
- Ruled out, each with a DXIL probe in game: face culling / winding, WPO (that instance's raster bin has none),
  the reversed-winding corner swap, the `[3 x i32]` dynamic corner index, instance rotation/translation decode
  (GPU values read back equal the CPU's).
- Follow-up, same day: the HW path's math is right. A Python interpreter of the HW raster VS's DXIL, fed the
  buffers bound to one skipped HW draw (instance, primitive, cluster page, view data dumped from the GPU), gives
  bit-exact the keys and positions the GPU wrote. The "surface" is real game geometry: a backdrop mountain
  (2.5 x 3 km, 900 m high, cast-shadow flag set) 0.6-3 km toward the sun, its huge triangles (|x| up to 40 NDC)
  pancaked to each clipmap level's depth limit (hence the constant height that halves per level). The sun ray
  from the camera grazes it at ~1 km. The compute rasteriser drops most of those huge triangles (only ~12k texels
  of the plane); the non-Nanite fallback mesh does not reach the ray. Not involved: clip distance (0), array
  slice (0), depth clip (D3D12 asks for clip, we clip), winding, draw distance, LOD (MaxPixelsPerEdge=1) or the
  streaming pool (1024 MB): mask unchanged at 0.018. The lit picture (compute raster only) stays the default; which
  one a PC shows is not known here.
- Also audited: the 64-bit UMax emulation pairs depth (high word, +4) with ids (low word, +0) correctly; every
  encoder starts with a queue barrier on all earlier work; ExecuteIndirect stride/count handling: none involved.
- Kept:
  - Steam tool: with Nanite on M1/M2, `r.Nanite.MinPixelsPerEdgeHW=100000` (every cluster to the compute
    rasteriser). Mask 0.275, the canyon lit again; 28.4 fps (Nanite, Lumen, VSM, DXM-SR, 1728x1117).
    `-dxm-cvar:r.Nanite.MinPixelsPerEdgeHW=32` brings UE's default back.
  - Pixel shaders of PSOs that write no attachment: early returns become discards (`D3D12MTL_PS_RETURN_DISCARD=0`
    off), so implicit-LOD samples after a divergent return keep their quad's derivatives.
  - `tests/m4_vsmraster`: UE's VSM HW raster in miniature (512x512 window, huge triangles, ExecuteIndirect with a
    StartInstance, clip distance, alpha test, UMax into a page pool slice). Passes; it does not reproduce the bug.
  - Skip lists accept `#ID` (one PSO by its id).

## 2026-12-05: D3D12 mesh shaders (from Mullion's design)
- `MeshShaderTier_1` reported (`D3D12MTL_MESH_SHADERS=0` hides it). Pipeline streams with an MS (and optional AS)
  become `MTL4MeshRenderPipelineDescriptor`s: MSC converts the AS/MS (stages Amplification/Mesh); its mesh and
  amplification reflection gives the thread counts and payload size (kept in the shader cache as `#payload`,
  `#topology`, `#vertices`, `#primitives` pairs, no cache format change). Mesh PSOs carry topology type UNDEFINED.
- `DispatchMesh` → `drawMeshThreadgroups` (object threads 1 when there is no AS); ExecuteIndirect
  `DISPATCH_MESH` (12-byte args) → `drawMeshThreadgroupsWithIndirectBuffer`, one per command with its root args.
- `tests/m4_meshshader` (native and x64 Wine): MS alone, AS + payload, ExecuteIndirect, 3D grid; all pixels exact.
- Not done: splitting grids above Metal's mesh grid limits (Mullion splits them with an origin; D3D12 allows far
  larger AS grids), mesh draws inside our ICB paths. No game here uses mesh shaders yet.

## 2026-12-05: standalone install, no Protium.app at play time
- `tools/install.sh` (`Install Tessera.command`): `<root>/runtime-stock` = an APFS clone of `runtime-d3d12mtl` with
  the kept `d3d12.dll.protium` / `dxgi.dll.protium` put back (identical to Protium's runtime DLLs; DXMT / Vulkan /
  wined3d games), `<root>/steamplay` = Protium 0.6.1's launcher (vendored, unmodified, GPL-3), `<root>/python` =
  Protium's arm64 Python. The Steam tool takes them first (`LAUNCH`, `STOCK`, `PY`) and falls back to Protium.app.
- Checked: E33 through the installed tool (`run waitforexitandrun`, as Steam calls it) with Protium.app renamed:
  our runtime, title screen at ~105 fps, 0 GPU errors.
- Steam Play: this Mac's Steam already runs Mac compatibility tools through NotProton's hook
  (`LSEnvironment DYLD_INSERT_LIBRARIES` in Steam.app's Info.plist); the installer leaves it. Without a hook it writes
  Protium's platform switch (`@sSteamCmdForcePlatformType linux` in both `steam_dev.cfg`), installs the tools with
  `to_oslist linux` plus Protium's `macos-native` tool, and maps installed Windows-only games and app 0 to
  `tessera-macos` (Protium's `steamplay map`/`list`, which read only the game folders). Protium 0.6.1's own `setup`
  fails on the current Steam: its app cache is now split (`appcache/appinfo/appinfo_XX.vdf`, no `appinfo.vdf`).
  The switch path ran on a copy of the Steam folder (`TESSERA_STEAM_ROOT`, `TESSERA_NO_HOOK=1`), not on a live Steam.
- Steam updates: `steam.cfg` gets `BootStrapperInhibitAll=enable`, `BootStrapperForceSelfUpdate=disable`,
  `BootStrapperInhibitUpdateOnLaunch=enable` (an update rewrites `Steam.AppBundle`: the switch and a hook go).
- MetalSharp-Wine 11.12–12.0 (reviewed, not ported yet; Wine-side, would need a rebuild of our Wine modules):
  `posix_spawn` instead of two forks for new programs (Wukong froze ~14 s each time), I/O status blocks across a
  16-byte boundary faulting (Phantom Blade Zero), full-screen below the notch, `HwSchMode=2` in new prefixes (Wukong's
  DLSS-G toggle).

### Upstream update (2026-12-05)
- Protium v0.7.0 launcher (third_party/protium-steamplay; run tools/install.sh to install it)

### Protium 0.7.0 runtime (2026-12-05)
- Protium 0.7.0's Wine (protium-wine `eaa5983`, 8 commits over 0.6.1: an EGL/OpenGL 4.6 path in win32u/winemac, an aligned
  status block for queued sends, a server-call counter) is the base of `runtime-d3d12mtl`; 0.6.1 kept as `Protium-0.6.1.app`
  / `runtime-d3d12mtl-0.6.1`. Our three Wine patches (mouselook, winebus pad relations, rumble) applied unchanged; `winemac.so`,
  `winebus.so`, `winebus.sys` rebuilt on its sources. Launcher vendored at 0.7.0 (`af01c12`).
- Both test suites pass on it. Through Steam: E33 39.6–39.7 fps (2 runs), Elden Ring 60 (2), Cyberpunk 115 at the menus.
- Its macOS fsync is already ulock-based (`__ulock_wait2` / `os_sync_wait_on_address`, shared memory, multi-object waits
  through per-thread wake channels, no wineserver round trip): marzent's msync (Mach semaphores + ulock, for Wine 9 / CX23,
  ~5,000 lines over ntdll and ~45 server files, multi-object waits registered with wineserver) was not ported.

## 2026-12-05: Nanite on again by default on M1/M2
- With every cluster in Nanite's compute rasteriser, E33's canyon is lit (VSM mask 0.39-0.41) and Lumen's shadowed
  areas are not black. Same save, same settings (native 1728x1117): 7.4 fps with Nanite, 7.4 without.
- The Steam tool no longer turns Nanite off on M1/M2; `-dxm-no-nanite` does.

## 2026-12-05: bigger streaming pools on 16 GB Macs
- The user saw far textures blurry in Expedition 33 until walked up to. The Steam tool had cut the pools for
  16 GB Macs: texture pool 1500 MB, virtual texture pools halved, Nanite streaming pool 256 MB. Now: texture pool
  2500 MB, virtual texture pools and Nanite's pool at the game's own sizes (VSM pages stay 2048); the old keys are
  removed from Engine.ini.

## 2026-12-05: Nanite's hardware raster path back (UE's default split)
- With every cluster in the compute rasteriser, far floors in E33 (Lumiere, the prologue) were missing until walked
  up to: the compute rasteriser drops huge triangles (as it dropped the backdrop mountain). With UE's default
  `r.Nanite.MinPixelsPerEdgeHW` the floors are there (user test). The Steam tool no longer sets it; the canyon is
  shadowed by the real mountain again, and shadowed areas come out too dark (Lumen with emulated Nanite).

## 2026-12-05: raw DualSense: dead zone and quiet reports (winebus)
- With a DualSense plugged in (raw HID, the default for E33), E33's menus stayed in pad mode: the mouse never took
  over. A reader of the pad's own reports (IOKit, non-exclusive) showed ~1000 reports/s, every one changing (counter,
  motion sensors, timestamps), and the right stick resting at (136, 114). XInput mode was fine: its dead zone
  (~26 %) hides the drift.
- `patches/wine-winebus-pad-quiet-protium-0.6.1.patch`: sticks within 20/128 of the centre are centred, and a report
  with no real change repeats the last one passed on. User test: the mouse takes over in the menus, the pad works.

## 2026-12-05: mouselook raw-input timing used the stats clock (winemac)
Elden Ring's camera ignored the trackpad unless `WINEMAC_INPUT_STATS` was set. `raw_motion`, `raw_flush` and the
pointer-fallback check took their time from `macdrv_stat_clock()`, which returns 0 when stats are off: "GCMouse moved
0 ns ago" was always true, so trackpad pointer events (GCMouse reports no trackpad) were all dropped as covered by raw
input, and raw events carried time 0. They now use `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)`.

## 2026-12-05: fewer render passes in Cyberpunk 2077 (+4 %)
- New D3D12MTL_PROFILE line "clears flushed or immediate, by cause". Cyberpunk (Low + FSR 2.1, ANR 2x, standing in
  the street) a rendered frame: ~44 clears with rects or several layers (a pass each), ~9 flushed by a copy, ~9 by a
  pass that does not bind them, ~3 by ExecuteIndirect; ~14 render passes a frame could not go on into the next command
  list only because that list starts with a WriteBufferImmediate marker.
- Three changes (one live switch, `D3D12MTL_CLEAR_BATCH`, default 1; 0 = before):
  - a list whose first commands include markers still continues the previous list's render pass (markers stay pending
    until the next compute encoder or the submit's end, as inside a list);
  - pending colour clears flushed together share one pass (same size and sample count, distinct textures, up to 8);
  - a clear whose rect covers the whole level is deferred like a rect-less one.
- A/B in one session (alternating every 25 s, 4 rounds): 31.2 vs 29.9 fps rendered (62.3 vs 60.0 shown with ANR 2x),
  0 GPU errors. Tests: `m4_clears` cases 6-7, markers in `m4_listmerge_render`.
- `make -f x64.mk install` now deletes d3d12.so / the DXC dylibs before copying: overwriting them in place while a game
  mapped them made macOS kill every new Wine process loading them (`Killed: 9` in the x64 tests).
- **Rect clears drawn in the pass that binds them (+6.7 %).** New profile line "clears with rects or layers": all of
  Cyberpunk's remaining ~38 own-pass clears a frame were single-rect clears of small RGBA8 sRGB targets (128x128 with
  rect 0,0-92,16; 32x32 with 0,0-20,y), none layered, each followed by a render pass binding that target. They are now
  pending like whole clears (a later whole clear drops earlier ones of the attachment, rect clears keep their order),
  and drawn at the start of that pass with a pipeline that matches all its attachments and writes only the target
  (`clear_pipeline_in_pass`, output `[[color(i)]]`; occlusion counting is paused around them); flushed otherwise as
  before. Live `D3D12MTL_RECT_CLEAR_DEFER` (default 1). A/B in one session: 33.35 vs 31.24 fps rendered, 0 GPU errors.
  Tests: `m4_clears` 8-9 (with depth bound; target as the second attachment).
- Seen in 3 of 7 Cyberpunk starts today, also before these changes: a `MTL4CommandQueueErrorTimeout` on submit 1 (0
  draws), a GPU wait for an event signalled late from the CPU at startup; the game goes on normally.

## 2026-12-06: WriteBufferImmediate markers carried across submits (Cyberpunk +2.2 %)
- The pass profile (now also printed per real frame with ANR frame generation, `framegen.mm`) showed ~21 compute
  encoders a frame (1.4 ms of GPU) that only wrote Cyberpunk's crash-breadcrumb markers at the end of a submit.
- Markers (`D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN/OUT`, now passed to the back end in `d3dmtl_write_immediate.mode`)
  left pending at a submit's end are kept on the queue (`Queue::wi_carry`) and written by the next submit's first
  compute encoder (or at its end). Default-mode writes still flush as before, and so does everything once one is
  pending. Markers only order themselves; D3D12 guarantees nothing more across submits for them. Live
  `D3D12MTL_MARKER_CARRY` (default 1; 0 = before). A/B in one session: 33.17 vs 32.46 fps rendered, 0 new GPU errors.
  Test: `m3_compat` (markers of a lone submit written with the next one).

## 2026-12-06: occlusion query resolves no longer split render passes (Elden Ring +19.7 %)
- Elden Ring (standing in a field, ~25.5 fps): the profile showed ~80 render passes a frame ended by
  ResolveQueryData (op 32): each ran the `resolve_queries` kernel in a compute encoder of its own between two halves
  of a pass (two more encoders, a tile store and load).
- A resolve in an open render pass now waits (`rq_pending_`) for the next compute encoder, a barrier (it may hand the
  results to a reader in the same pass), a query begun on a slot it reads, or the list's end. The pass's visibility
  results are complete then (written when the pass ends). Live `D3D12MTL_QUERY_DEFER` (default 1).
- A/B in one session (8 × 25 s, alternating): 31.43 vs 26.25 fps, 0 GPU errors, same picture. Test: `m4_queries`
  third submit (resolves in an open pass, the slot begun again after its resolve, draws after).

## 2026-12-06: command allocators picked by submit size (Elden Ring −495 MB, +1.2 %)
An MTL4CommandAllocator keeps every byte it ever encoded into, and the pool handed out any finished one: every
allocator grew towards the biggest submit (Elden Ring: 54-56 allocators, 722-858 MB, and ~70 a second dropped past the
32 MB cap and made anew). Now a submit whose command streams are bigger than the running average takes the largest
finished allocator, the others the smallest (`acquire_allocator(bytes)`, live `D3D12MTL_ALLOC_FIT`, default 1): 59
allocators, 363 MB, none dropped. A/B in one session: 29.12 vs 28.78 fps, 0 GPU errors.

## 2026-12-06: late render passes after barriers that order vertex work too (Elden Ring +3.8 %)
Late passes (D3D12MTL_LATE_VERTEX) needed barriers that order fragment work only; Elden Ring's name
ALL_SHADER_RESOURCE, so ~2 a frame were late. Now such a pass is late too (`D3D12MTL_LATE_FORCE`, live, default 1),
and the first draw whose vertex stage reads an SRV or UAV (`Pipeline::vs_reads`, from PSV0 / RDEF / SHEX like
`writes_uav`; GS, tessellation and mesh pipelines always) gets a queue barrier on all earlier work for the vertex
stages first (Metal 4 allows queue barriers mid-encoder, applied to the commands after them). Vertex and constant
buffers a fragment stage could have written need a UAV, and a pass with UAV draws makes no late pass. Elden Ring: ~75
late passes a frame, ~20 of them wait mid-pass; A/B in one session 32.73 vs 31.54 fps, 0 GPU errors.
Test `m4_latetex`: a slow pixel shader writes a triangle's positions into a render target that the next pass's vertex
shader reads; `D3D12MTL_LATE_FORCE=2` (no mid-pass barrier) gets 16 of 16 passes wrong, 1 and 0 none.
- **Chains of late passes (+1.3 %).** A late pass now also makes the next pass late (`D3D12MTL_LATE_CHAIN`, live,
  default 1): its vertex stage waited for the pass before's, back to a pass that waited for all work. A mid-pass
  barrier a late pass still owed (no draw read resources in its vertex stage) is owed by the next one. Elden Ring:
  ~145 late passes a frame (~40 wait mid-pass); A/B 32.92 vs 32.51 fps, 0 GPU errors. Test `m4_latetex LATETEX_MID=1`
  (a pass between: without carrying the owed barrier 16 of 16 passes come out wrong).

## 2026-12-06: in-memory shader library cache capped (Elden Ring −45 MB)
The in-memory MTLLibrary cache (`mem_lib_cache`, saves re-reading the disk cache for PSOs that share a shader) kept
every library of the run: Elden Ring 77 MB of metallibs after loading a save. It now drops the oldest above
`D3D12MTL_LIB_CACHE_MB` (live, default 32; 0 = no cap): 32 MB, 4821 dropped, the same 16022 cache lookups, the same
fps; the game process 8240 → 8199 MB. The fps log's `memory:` line shows it ("shader libraries").
Elden Ring's whole footprint is now ~8.2 GB (was ~8.7 before the allocator change), ~4.4 GB of it compressed by macOS;
~5 GB is the game's own (x86) memory under Wine/FEX, ~2.65 GB graphics.

## 2026-12-06: ANR mode remembered; -dxm-upscale and -dxm-fg for games without an upscaler or frame generation
- The ANR mode picked with Option+G / F9 (2x or 3x) is written to `D3D12MTL_FG_STATE` (the Steam tool:
  `compatdata/<appid>/anr-fg-mode`) and read at the next launch, unless `D3D12MTL_ANR_FG` is set (`-dxm-anr-fg=…` wins).
  Elden Ring: F9 to 3x, restart: "ANR 3x, as picked last time", 79.6 fps shown.
- `-dxm-upscale` (`D3D12MTL_UPSCALE=1`, live): when the back buffer is smaller than the window (the game set to a lower
  resolution), the present runs MetalFX's spatial scaler (`MTL4FXSpatialScaler`, perceptual; HDR for RGBA16F) into a
  window-size texture and shows that; the drawable takes the window's size (`layer.bounds`, × the display's backing scale
  with `WINE_MAC_RETINA=1`). Fullscreen does not change the display mode then (the swap chain keeps the desktop mode):
  Elden Ring at 1168x755 with a real mode change hit a Wine assertion (`monitor_get_dpi`, sysparams.c) and froze.
  Elden Ring 1168x755 → 1728x1117: 36.8 fps vs ~32 native (it is not very resolution-bound). Frame generation presents
  at the back buffer's size (the two do not combine). Screenshots now save what is shown (the upscale when on).
  Then `DXM-SR` (v5, `dxm_sr_encode` in backend.mm, the same live switches as after the temporal upscale) from the
  spatial output into a second texture; the HUD's DXM-SR line shows it. Live A/B in Elden Ring (1168x755 → 1728x1117):
  32.91 fps with it vs 32.88 without (no measurable cost), visibly crisper grass.
  Test: `m1c_window` with `M1C_WINDOW_SCALE=2 D3D12MTL_UPSCALE=1` (640x480 → 1280x960, probe pixel right).
- `-dxm-fg` (`D3D12MTL_FG_FORCE=1`, live): when the game sends no FSR frame generation frame, `flow_frame`
  (framegen.mm) estimates motion from the presented frames: luma at 1/4, 1/8, 1/16 size, block matching (3x3 SAD,
  small length penalty) radius 4 at 1/16 then 2 and 2, against the previous frame's pyramid, on the game queue before
  ANR; motion in 1/4-size pixels toward the previous frame (FSR's direction, mv scale 1), depth a constant 0.5.
  Elden Ring (no FG of its own): 32 → 56.8 shown / 28.4 rendered (2x), 79.6 / 26.5 (3x), 0 GPU errors. A generated
  frame while strafing sits 24 px from the next real one in the right direction (interpolated, not extrapolated);
  softer than real frames, the compass text smears.
- `keysend` knows `f1`…`f12`.

## ANR 2x cost per stage (2026-12-06)
- `ANR_PROFILE=N build/anr_bench 1 1 "" W H` times every stage (timestamps). 1382x894 (scale 0.8), 2x: ~4.5 ms a real
  frame in 38 dispatches. Top: `trust_half_image_pick_occl_tex_sil_low` 0.54, `final_trust_image_fill_tex_srgb8_low_r32`
  0.51, `phase_gather_sil_pd` 0.45, `reverse_gather` 0.34, five `conv_packed_m1` ~1.1 together. No single hot spot:
  the kernels are spirv-cross output of the addon's Slang (fp32, buffer-heavy). 864x559: ~2.2 ms.
- Elden Ring (`-dxm-fg`, live A/B, clear weather): off 31.9 fps, 2x at 0.8 27.3 real, at 0.25 29.8 (output capped at
  60 Hz). The game thread waits ~0 ms for the presenter or the GPU and spends 0.4-1.1 ms in frame generation (new
  fields in the FG fps line): the cost is the network's GPU time. ~2 fps for 2x would need the network ~3x faster.

## Halo limit and static HUD in generated frames (from MAKO, 2026-12-06)
- DXM-SR: the sharpening limit past the 3x3 mu-law luma range is `min(0.5 * range, 0.02 + 0.25 * range)` (`halo_env`,
  smaller at high contrast, the idea of MAKO's scaler envelope), and v5's learned residual is now held to it too (it was
  added after the landing's clamp). `cleansr_eval` reports halos (sRGB luma past the native frame's 3x3 range): E33
  held-out set 0.054 -> 0.044 levels/px, pixels > 8 levels 0.084 -> 0.066 %; 121-frame set 0.031 -> 0.021, 0.018 ->
  0.016 %; PSNR -0.09 / -0.01 dB. A tighter limit (0.01 + 0.15 range) halved halo pixels but cost 0.5 dB.
- Frame generation with estimated motion (`-dxm-fg`, no HUD-less image): the export keeps the real frame where the 3x3
  neighbourhood did not change between the two real frames (export `uiMode` 3, previous real frame from `real_copy`,
  async presenter only; `D3D12MTL_FG_HUD=0` off, live). Elden Ring walking: the compass line and ticks stay whole over
  moving trees instead of being warped with them; 28.0 vs 27.8 fps (noise).
- MAKO FG's own Metal runtime (V1.30, prebuilt XPC helper) on the M1 Pro, 1728x1117 2x: 7.9 ms a pair (Quality), 6.4
  (Balanced), 4.6 at 720p (0.64 ms on its AMD test GPU); ANR here 5.2 ms full size. Not used.

## Faster ANR network: simdgroup-matrix conv + fsr4-native-macos v4.7 kernels (2026-12-06)
- Single-frame GPU times swing with DVFS (the GPU idles between frames and clocks down): `ANR_REPEAT=N` in
  `anr_bench` encodes each timed frame N times in one command buffer; with 10 the median is stable to ±0.01 ms.
- `tools/anr/k0_conv.metal` replaces `conv_mf.slang:conv_packed_m1` (k0, the 3x3 convs, 5 a pair): Apple simdgroup
  matrices instead of scalar half2 FMA chains. Threadgroup 32x8 (program json patched), each simdgroup one output row of
  32 px x 16 channels as 4x2 `simdgroup_float8x8` accumulators; input tile 10x34x16 and weights 9x16x16 in half, aliased
  with the float staging for the epilogue (same flags: input/output LeakyReLU, residual before/after, GELU, clamp).
- The kernels come from fsr4-native-macos v4.7 `prepare.py` (not `--oracle`: its gather/final-trust/MSL rewrites), with
  spirv-cross from `~/projects/ext/SPIRV-Cross/build`; without `xcrun metal` it writes an empty `kernels.metallib`, so
  `tools/anr/patch_runtime.py SRC DST` switches the runtime to JIT sources, puts in k0 and redoes the manifest hashes.
  Installed as `anr_runtime_v20` (the old one kept as `anr_runtime_v20.orig`).
- `ANR_REPEAT=10`, GPU per real frame: 1382x894 (scale 0.8) 2x 3.44 -> 2.78 ms, 3x 4.97 -> 4.11; 1728x1117 2x 5.06 ->
  4.04, 3x 7.33 -> 5.99 (-19 % / -18 %). Of that, the conv 3.43 -> 2.87, the v4.7 kernels 2.87 -> 2.78 (with no convs
  at all 2.16). Output vs the old runtime: 60 dB, at most 4 levels, no pixel off by more than 8.
- Elden Ring `-dxm-fg` 2x with it: 0 GPU errors, 59.3 shown / 29.7 rendered vs 36.7 off in that view (display-capped);
  the view changed during the A/B, so no in-game percentage.

## ANR optimisation: summary and where the time is left (2026-12-06)
- Kept: simdgroup-matrix 3x3 conv (`tools/anr/k0_conv.metal`), fsr4-native-macos v4.7 kernels, `patch_runtime.py`
  (rebuild the runtime with it after every `prepare.py`), `ANR_REPEAT` stable bench. 2x at 1728x1117: 5.06 -> 4.04 ms.
- Model of the idea from Sony's PS5 Pro seminar (PSSR, a U-Net CNN): fuse the layers of a tile so intermediates stay
  on chip. `DXM-SR` v5 already is one fused kernel (22x22 in, 16x16 out). ANR is 33 dispatches through memory, but
  its cost is not in the convs any more.
- What is left of 2.78 ms (1382x894, 2x; cost of a stage = time with it removed): `phase_gather_sil_pd` ~0.5,
  `final_trust_image_fill_tex_srgb8_low_r32` ~0.4, `reverse_gather` ~0.4, `trust_half_image_pick_occl_tex_sil_low` ~0.4,
  `pair_inputs_logdepth...` ~0.16, `conv_fuse_packed_m1` (a 1x1 conv, bound by its gather loads) ~0.15, the 5 convs
  ~0.45 together, barriers ~0.04 in all. The big four are spirv-cross output of Slang we do not have (600-1500 lines
  each, threadgroup float atomics by CAS loops, 20+ buffers): only a rewrite from the maths would speed them up.
  The other lever is `D3D12MTL_ANR_SCALE` (0.8 kept by the user's choice).

## FXAA before the spatial upscale: `-dxm-aa` (2026-12-06)
- MetalFX's temporal scaler (E33, Lies of P, Cyberpunk, also at "Native AA" 1:1) anti-aliases through its jittered history;
  its spatial scaler (`-dxm-upscale`, Elden Ring) does not, so the game's own AA is all there is.
- `dxm_fxaa` (metalfx_cnn.inc, `dxm_aa_encode` in backend.mm, called from `upscale_encode` in present.mm): FXAA 3.11
  (quality 12 edge search, sub-pixel amount = `D3D12MTL_AA`, 1 = 0.75 x 1.33 default; HDR luma y / (1 + y)) on the game's
  back buffer into a texture of its size and format, then MetalFX spatial, then DXM-SR. `D3D12MTL_AA` live, default 0.
- Elden Ring 1168x755 -> 1728x1117, its Antialiasing OFF: the stair-steps and crawl on the sword, apron lace and sleeve
  edges are gone, lace texture kept, foliage a little smoother (the compass text softens); 37-38 fps with and without,
  0 GPU errors. With the game's AA on HIGH the edges were already smooth: use it with the game's AA off or low.

## E33 greenhouse: dark shade with Lumen + Nanite, what is narrowed down (2026-12-06)
- Same save, same spot (greenhouse, 1728x1117): default (game's Lumen, Nanite on): dense ivy, dappled sun, the character and
  everything in shade near black. `r.DynamicGlobalIlluminationMethod=0` (no GI): bright and lush. Nanite off: the ivy is
  its sparse fallback mesh and the scene is evenly lit. Nanite compute raster only (`MinPixelsPerEdgeHW=100000`): still dark.
  Lumen `ScreenProbeGather.ShortRangeAO=0`, `TraceMeshSDFs=0`, `ScreenTraces=0`, `DownsampleFactor=8`: no change.
- The surface cache is alive: card capture runs, the direct lighting atlas has mean (3.0, 2.2, 1.5) with sunlit pages, the
  radiosity atlas (0.31, 0.64, 1.04) is bluish sky bounce; screen probe diffuse mean 0.036/0.046/0.061 vs 0.05/0.065/0.085
  with Nanite off (different ivy, so not like for like). Not found yet: why diffuse GI is ~0 under the canopy.
- Tool: `D3D12MTL_PEEK_MAX=N` (render-pass and compute peeks) crops up to NxN instead of 1024x1024 / 1440x1024, so a whole
  4096x4096 Lumen atlas shows in the thumbnail (with `D3D12MTL_PEEK_MB` raised).
- Surface cache content checked (2026-12-06, peek of the `LumenCardCopyPS` copies into the 4096x4096 atlases): albedo
  (mean 0.052/0.052/0.050, alpha 0.690), opacity (0.886), normal and emissive atlases are the same with Nanite on and off
  (0.050/0.050/0.048, alpha 0.690, 0.889), and the albedo atlas shows real stone/rock/foliage cards. So card capture of
  emulated Nanite meshes is not empty or hollow: the lost bounce is not in the captured albedo/opacity.

## ANR heavy kernels: A/B harness and what bounds them (2026-12-06)
- Harness (kept): `tools/anr/build_bench.sh` builds `build/anr_bench`; `ANR_DUMP_BUFFERS=1 ANR_AB_DUMP=<dir> FSR4_ANR_RUNTIME=<rt>
  build/anr_bench 2 20` writes every runtime buffer plus the output; `python3 tools/anr/ab.py A B [float16]` lists the buffers
  that differ (bytes, max/mean abs diff). Two runs of the same runtime differ only in one buffer by 6e-43 (denormals): usable
  as a bit-exactness gate for a rewritten kernel (`patch_runtime.py` builds the patched runtime). `ANR_PSO_INFO=1` prints each
  pipeline's threadgroup memory and thread limit.
- What bounds the four (1382x894, 2x, profile timings): `phase_gather_sil_pd` (0.60 ms) and `reverse_gather` (0.43) hold a
  25.6 KB threadgroup float accumulator (5 / 4 channels x 40x32 cells, bilinear splats by CAS-loop float atomics) and use
  29.5 / 27.7 KB of the M1's 32 KB, so one 512-thread group per core (half the threads). Replacing the CAS adds by a plain
  (racy, wrong) add bounds the atomics' share: -0.18 and -0.09 ms, so at most ~0.27 ms of the 2.78. `final_trust_image_fill_tex_srgb8_low_r32`
  (0.60) and `trust_half_image_pick_occl_tex_sil_low` (0.56) use 4.4 / 1.1 KB and no atomics: their cost is ALU / loads, not
  occupancy. The 1.5 ms target needs the algorithms rewritten from the maths (the Slang sources are not available); a
  fixed-point integer accumulator (native `atomic_fetch_add`) is the only cheap lever, and the weight channel (divisor of the
  motion sums) needs more fractional bits than a shared scale gives.

## ANR tracking overlay and STALL watchdog (2026-12-06)
- `D3D12MTL_ANR_DEBUG=1` (live): the generated frames carry a tint where the inputs ANR gets are doubtful, computed in
  `anr_export` from the network-size depth and motion copies (`track`, framegen.mm): red = silhouette halo (neighbour more
  than 20 % away in depth, both as `d` and `1 - d`), magenta = un-vectored motion (own motion ~0 while 5+ of 8 same-surface
  neighbours move), cyan = motion boundary inside one surface (neighbour's motion differs by 2+ px, 10 % depth tolerance).
  E33 greenhouse: cyan outlines the moving character and the thin ironwork, magenta marks sparse foliage points; 54.9 vs
  ~56 shown fps, 0 GPU errors. Only the generated frames carry it (`D3D12MTL_SCREENSHOT_DIR/gen`); the real frames do not.
- `D3D12MTL_STALL_MS` (default 6000, 0 = off): no Present for that long while the app is active -> once per stall the log gets
  the swap chain's present-queue event, the zeroing event, every queue's submit / timeline / commit counters and a frame-pointer
  stack of every thread (`STALL:` lines; tested with `m1c_window` holding the window, `D3D12MTL_STALL_MS=600`).
- Motion guards, on by default since the user's choice (`D3D12MTL_ANR_GUARD=0` off, live): in the import, a pixel next to a
  silhouette takes the motion of its nearer neighbour (foreground dilation), an un-vectored pixel (own motion ~0, 5+ of 8
  same-surface neighbours moving) takes their mean. Forces the import pass when the network runs at render size.
  E33: 55.4 fps shown (same as without), 0 GPU errors; less ghosting is not measured. The TAA-style luma/chroma check needs
  the previous frame's colour in the import and was not done.

## `-dxm-fg` together with `-dxm-upscale` (2026-12-06)
- Before, frame generation reset the drawable to the back buffer's size, so the two flags excluded each other. Now
  `fg_try_present` calls `upscale_prepare` (drawable at the window's size) and the FG presenter (`pq_blit_present`) runs
  `upscale_encode` (MetalFX spatial + `DXM-SR`, and `-dxm-aa`'s FXAA) on every shown frame, real or generated, before the
  drawable pass. The network keeps the back buffer's size (times `D3D12MTL_ANR_SCALE`), so the extra cost is one spatial
  scale per shown frame.
- Elden Ring 1168x755 -> 1728x1117, `-dxm-fg -dxm-upscale`: HUD `DXM-SR Active, 1168x755 -> 1728x1117`, `ANR 2x Active 27 -> 54
  fps`, 0 GPU errors. About the same shown fps as full-size FG (56.8): the lower render size saves what the extra scaling costs.
  The picture on screen was not captured (screenshots show the back buffer).

## DLSS -> MetalFX for DLSS-only games (Phase 4, 2026-12-06)
- Restored from before the 2026-11-30 removal: `src/ngx_metalfx/nvngx.cpp` (NGX core, Super Resolution only: DLSS frame
  generation / Streamline / NVAPI are not offered, `dlssg_explore()` is false), `src/dxgi/ngx_trust.hpp` (WinVerifyTrust
  filter that accepts a file named nvngx.dll carrying our marker; now only active when `D3D12MTL_NGX_SIGNED_FILE` is set),
  test `m4_ngx` (without the frame generation part). Its evaluate records the same MetalFX command as the FFX/XeSS
  shims, so `DXM-SR` follows.
- Steam tool: with `nvngx_dlss.dll` in the game and no `amd_fidelityfx_*dx12*.dll` / `libxess.dll` next to the exe (or
  `-dxm-dlss`), our core is copied in as `nvngx.dll`, the GPU is reported as NVIDIA and the signer is read from the game's
  own DLSS file; otherwise a core we left earlier is removed. A saved `CurrentSelectedUpscaler=DLSS` becomes FSR only when
  DLSS is not active. E33, Lies of P, Cyberpunk, Elden Ring keep their usual path (they ship FSR, XeSS or no DLSS).
- Tested: `m4_ngx` (create, evaluate x4 on real textures, MetalFX output 0.250 0.499 0.749 vs 0.25 0.50 0.75, signature
  check). Not tested in a real DLSS-only game: none installed.

## 2026-12-06: DLSS frame generation (Streamline) -> ANR, multi-frame (x3)
- Back, on top of the Super Resolution core: the NGX core offers feature 11 (`FrameGeneration.Available`, `D3D12MTL_DLSSG=0` off) and
  publishes `DLSSG.MultiFrameCountMax = 2`, so a game's menu can offer 3x. Streamline's `sl.dlss_g` evaluates once per generated
  frame (`DLSSG.MultiFrameIndex`); the first evaluation of a frame copies Streamline's depth/motion/HUD-less textures (it reuses them)
  and records the FG prepare (`d3dmtl_metalfx_fg_params`), the others only copy the back buffer into the unused outputs. The frames
  are made at present by ANR (2x/3x, `Option+G`/`F9` as before); Streamline's own generated presents are dropped in the swap chain
  (`D3DMTL_MFX_FG_SKIP_ONE` / `SKIP_TWO` = 1 or 2 presents, from `DLSSG.MultiFrameCount`).
- NVAPI shim (`src/nvapi`, test `m4_nvapi`) back: Streamline starts its NVIDIA features only after NVAPI names the GPU; the Steam tool
  copies it into the prefix while DLSS is active (`-dxm-no-nvapi`). The D3DKMT hardware-scheduling filter rides on `D3D12MTL_NGX_SIGNED_FILE`.
- Left out of the old version: motion resampling for output-size vectors and the "Needs DLSS" HUD state (Streamline's vectors are
  used as given, depth-size). The ANR mode is the hotkey's, not the game's MFG setting.
- Tested: `m4_ngx` (capability: FG offered, max 2), `m4_nvapi`, x64 suite 0 failures. NOT tested in a real Streamline game yet
  (Cyberpunk ships `sl.dlss_g.dll` with the MFG parameters; run it with `-dxm-dlss` and watch `logs/*.log` for "frame generation (ANR at present)").

## 2026-12-06 (later): DLSS-G in Cyberpunk, measured
- Fixed: motion scale (Cyberpunk's `MvecScaleX` = 1728 is already the pixel factor), FOV in degrees -> radians, the game's x2/x3 setting
  (`DLSSG.MultiFrameCount`) drives ANR's mode (`fg_game_mode`, flag `D3DMTL_MFX_FG_WANT_3X`; the hotkey overrides until the game changes it).
- HUD ghosting: the game's HUD-less colour is linear R11G11B10 next to a PQ (HDR10) back buffer. It is converted in the ANR shaders
  (`encoding` bit 128, `D3D12MTL_ANR_CLEAN_NITS`, default 203, live): generated frame vs real 47 dB, HUD as sharp as the real frame; used raw it
  washed the colours out. `D3D12MTL_DLSSG_HUDLESS=0` leaves it out.
- `D3D12MTL_PACE_LOG=1`: per 120 shown frames, interval mean/sd/max from `presentedTime`. FSR FG vs DLSS FG x2 at the same spot: same
  sd (3.9 ms; the 120 Hz screen shows 78 / 71 fps unevenly), DLSS path ~9 % fewer real fps (35.5 vs 38.5) before dropping a full-frame copy.
- Seen twice in ten testkit starts: a GPU error on the very first submit ("queue waits for event >= 1 (after submit 0)", 0 draws); a retry runs clean. Not investigated.
- `D3D12MTL_PACE_LOG=1` also logs the real frames' cadence at the presenter (`pacing: real frames 60, interval mean/sd/max`): DLSS FG x2 in Cyberpunk
  27 ms, sd 0.3-0.5 ms; FSR at native 35.5 ms, sd 0.8-2.5 ms. `m4_clears` cases 10-11 (draw, whole clear, draw / copy) added.

## 2026-12-06 (night): DLSS-G generated frames were copies of the real frame
- Measured with `D3D12MTL_SCREENSHOT_DIR` dumps (real n-1, n and the generated frame): FSR FG puts the generated frame at t = 0.5 between them; DLSS-G's was identical to the real frame n (52 dB, t = 1.0), so the screen showed 36 fps of motion at 72 fps. The earlier "47 dB vs real = HUD ghost fixed" was this bug.
- Cause 1: Cyberpunk's HUD-less colour is already PQ-coded (RG11B10 holds the same codes as the RGB10A2 back buffer, 0.277 vs 0.279), not linear: the `D3D12MTL_ANR_CLEAN_NITS` conversion made `hud - clean` large everywhere, so the whole picture was treated as UI and the real frame was copied over. Conversion now off (`D3D12MTL_ANR_CLEAN_LIN=1` brings it back).
- Cause 2: motion scale sign. The motion texture holds +0.009 for the same sideways walk as FSR's +0.010, FSR's scale is positive, DLSS-G's was set to -1152. Now positive.
- After both: generated frame 38 dB from the next real frame, 37 dB from the previous (neighbours 34 dB), HUD sharp.

## 2026-12-07: DLSS is Cyberpunk's default path; hand-over notes
- `tools/steam-tool/run`: Cyberpunk 2077 gets the DLSS path by default (it ships FSR 2.1 / XeSS / DLSS; before, the XeSS DLL made it skip DLSS). Launched from Steam with no launch option: `.ngx` log shows DLSS frame generation prepares, ANR 2x, `MultiFrameCountMax = 2`. `-dxm-no-dlss` goes back to the XeSS/FSR path.
- Game menu "DLSS Multi Frame Generation" opens on 3X every start although the saved value (and the running mode) is x2. Measured with the user's menu video: list is 2X, 3X, 4X when `D3D12MTL_DLSSG_MAXFRAMES=3` (2X, 3X by default), the start position is list index 1 in both cases (not "last item"). Cause unknown (guess: the game reads the saved value before Streamline reports the list). Harmless unless Apply is pressed on 3X.
- Method note: perceived stutter was real: generated frames were copies (see CLAUDE.md "DLSS frame generation in Cyberpunk"). Judge FG by dumped frames (`tools/fgcheck/gen_position.py`, PSNR of generated vs neighbours), not by the pacing log: the cadence looked perfect while every second image was a duplicate. Phone videos of the screen (30/60 fps) cannot show it.
- Test notes: GPU is busy 100 % at ~37 base fps (Balanced DLSS, 1152x745 -> 1728x1117); FG costs about 4.5 ms of GPU per real frame; a startup GPU error on the very first submit shows in ~20 % of testkit starts (retry).
- Later on 2026-12-07 (the user's request): DLSS is the default for EVERY game that ships `nvngx_dlss.dll`, not only Cyberpunk (`tools/steam-tool/run`, `dlss_want=${D3D12METAL_DLSS:-1}`). Installed games affected: Cyberpunk 2077 and Expedition 33 (its UE5 DLSS plugin DLL). E33 on this path is NOT tested (NVIDIA GPU report, DLSS instead of FSR; check the picture, fps, and that its settings survive; a copy of `SharedGameUserSettings.sav` is kept once as `.dxm-bak`). Revert for one game with `-dxm-no-dlss`.
- Expedition 33 on the DLSS path (user report, 2026-12-07): the game remembers its settings (no jump back to another frame-generation value like Cyberpunk's menu showing 3X), but with frame generation on there are many artefacts / noise in the generated frames. Not investigated yet. Starting points: E33 has no Streamline (UE5 DLSS plugin, NGX called directly), so check the FG prepare feeding ANR (depth / motion format and scale, jitter, near/far, reversed Z, `D3D12MTL_ANR_DEBUG=1` tint), and compare frame by frame with `tools/fgcheck/gen_position.py` and PSNR as for Cyberpunk (the same two bugs, a wrong motion sign/scale and a mis-converted HUD-less colour, made Cyberpunk's generated frames wrong). `-dxm-no-dlss` goes back to FSR + ANR for E33.

## 2026-12-07 (morning): E33 DLSS-G artefacts, 120 Hz pacing lock, DXM-SR single-pass + reactive masks, startup timeout guard
- Root causes of E33 DLSS-G artefacts & FPS caps found directly in `logs/1903340.log.ngx` + `1903340.log` and `1091500.log`:
  1. `nvngx.cpp` (`evaluate_fg`): Streamline (`sl.dlss_g.dll`) passes `DLSSG.MvecScaleX/Y` already in pixels (`(1152, 745)` in Cyberpunk UV space; `(1.0, 1.0)` in E33 UE5 pixel space, matching E33's DLSS SR `MV.Scale = (1, 1)`). The old `ksx <= 4` fallback multiplied E33's `(1, 1)` by `(-0.5 * mw, +0.5 * mh)` -> `(-501.5, +324.0)`. Now uses `DLSSG.MvecScaleX/Y` directly (plus `DLSSG.JitterOffsetX/Y`).
  2. `nvngx.cpp` (`evaluate_fg`, 3x MFG): on `MultiFrameIndex = 2`, Streamline passes `DLSSG.OutputReal = nullptr` (`no back buffer or outputs (..., 0, ...)` in `1903340.log.ngx`); returning `kInvalidParameter` aborted Streamline's 2nd generated present while `SKIP_TWO` still dropped two presents (dropping real frames and mixing consecutive frames). Also `(n & 1)` was always `0` on `first` in 3x because `evaluations` incremented twice per real frame, overwriting `g_fg_copies[0]` in flight. Fixed (`g_fg_real_seq++ & 1`, `OutputReal` required only on `first`). Tested in `m4_ngx`.
  3. `framegen.mm` (120 Hz pacing feedback trap): `S->fg_period` included `S->fg_wait_backlog` (the `A->sem` wait caused by `presentAfterMinimumDuration:` holding the 3 drawables), locking E33 menu (41 % GPU) at `51.4 fps` (`7` vblanks = `58.33 ms`, `44 ms` self-wait) and Cyberpunk 2x at `80.0 fps` (`3` vblanks = `25.0 ms`, `11.4 ms` self-wait) with `after = 0` on `gen0` vs `step` on `real`. Subtracting `fg_prev_backlog` from `fg_period`, pacing `gen0` equally with `real` (`step - 2.8 ms` vblank margin, `0` above 90 fps), and folding `real_copy` into `anr_runtime`'s `extras.retire` encoder removes both the self-lock and an extra compute encoder + `MTLStageAll` barrier per frame.
- Upscaling (`metalfx_cnn.inc`, `backend.mm`, `present.mm`, `upscaler.cpp`, `nvngx.cpp`):
  - `dxm_clean_sr_v5` fuses `v4 + v5` clamping and `exp2` in registers (removes duplicate `log2`, second `3x3` `y_tile` loop, second `exp2`, and `half4` round-trip); skips unused scratch texture allocation on `dxm_sr_encode`/`dxm_aa_encode`; reuses an open compute encoder to signal `sc.fence` before MetalFX.
  - Spatial `-dxm-upscale` passes colour encoding (`sRGB` / `ST.2084 PQ` / `linear`) into `DXM-SR` so post-tonemap backbuffers are decoded to linear before `mu-law` luma, matching training.
  - Implemented `kDispatchReactiveMask` (`0x10006`, `dxm_gen_reactive` MSL kernel, tested in `m4_ffx_fg`) for FSR and wired `DLSS.Input.Bias.Current.Color.Mask` for DLSS.
- Backend & tooling (`backend.mm`, `frontend.hpp`, `tools/steam-tool/run`):
  - Deferred GPU fence-wait guard (`Queue::deferred` / `pending_waits`): holds submits whose `ID3D12CommandQueue::Wait` target has neither been signaled on CPU nor queued via `signalEvent` on any Metal queue off `MTL4CommandQueue`, preventing Cyberpunk's ~20 % startup `MTL4CommandQueueErrorTimeout` during multi-second PSO compilation (`m4_queuewait` case 3).
  - Lock-free deduplication of unknown `QueryInterface` logs (`D3D12MTL_TRACE_QI=1` for all) stops Streamline's per-command-list `IID_Unwrap` flood; cached `DualSense` `.exe` scan in `.dualsense_probe`.

## 2026-12-07 (afternoon): Hardware dual-source blending (Cyberpunk decals), zeroing wait ordering, HDR sanitization & E33 verification
- **Hardware dual-source blending (`src/backend/shader.mm`, `tests/m4_dualsrc.cpp`, `tests/shaders/dualsrc.hlsl`, `Makefile`, `x64.mk`):**
  - Cyberpunk 2077 benchmark alley rain/concrete decals (user video `IMG_2326.mov`) use single-target dual-source blending (`SRC1_COLOR` / `INV_SRC1_COLOR` / `INV_SRC1_ALPHA`), often with `num_rts > 1` and trailing `DXGI_FORMAT_UNKNOWN` slots. Without telling Metal Shader Converter to keep `[[index(1)]]`, MSC folded `SV_Target1` away and logged 124 `"dual-source blend factors without a second output"` warnings (4 in Expedition 33).
  - Loaded `IRCompilerSetDualSourceBlendingConfiguration` from `libmetalirconverter.dylib`. Added `uses_single_target_dual_source()` and updated `convert()` (`pso_create_graphics_now` and `pso_create_mesh`) to set `IRDualSourceBlendingConfigurationForceEnabled` (with `"dsb 1|"` cache key, falling back cleanly to `ForceDisabled` if MSC rejects a single-output shader) and guarded `b.enable` by `a->rt_format[i] != 0` so `MTL4BlendStateEnabled` is never enabled on `MTLPixelFormatInvalid` slots.
  - Verified in Cyberpunk 2077 (`124 -> 0` dual-source warnings, `0` GPU errors) and Expedition 33 (`4 -> 0` warnings, `0` GPU errors). Expanded `m4_dualsrc` (and added it to `x64.mk` `TESTS`) to test both missing-`SV_Target1` fallback (`191,191,191,191`) and true per-channel/alpha dual-source blending with a trailing `DXGI_FORMAT_UNKNOWN` RT1 (`128,166,191,128`); both native (`MTL_DEBUG_LAYER=1`) and Wine x64 pass.
- **Startup GPU timeout ordering fix (`src/backend/backend.mm`):**
  - `zero_new_textures()` previously called `[q->mtl waitForEvent:d->zero_event value:d->zero_serial]` immediately even while `!q->deferred.empty()`, ordering the wait ahead of deferred submits; fixed to call `note_mtl_signal(d->zero_event, d->zero_serial)` and push `{d->zero_event, d->zero_serial}` onto `q->pending_waits` when deferred submits exist. Eliminated startup `MTL4CommandQueueErrorDomain error 1` across 7 consecutive Cyberpunk/E33 launches (`0` GPU errors).
- **HDR NaN/`+Inf` sanitization (`src/backend/metalfx_cnn.inc`, `src/backend/framegen.mm`, `tests/m4_ngx.cpp`):**
  - Added `sanitize_hdr3` / `sanitize_hdr4` (`+Inf -> 64000.0f`, `NaN/-Inf/<0 -> 0`), integer 3×3 `.read()` tent filtering in `apply_clean_landing_t`, and `outlier_zone` gating so `+Inf` pixels in `RG11B10Float` HDR buffers cannot poison `DXM-SR` or ANR import with black/white flicker dots. Tested in `m4_ngx` case 6 (`+Inf` `RG11B10Float` + reactive mask; `cleansr_eval` 31.744 dB, 2.61 ms/frame).
- **Expedition 33 DLSS + DLSS-G verification:**
  - Verified headless on the greenhouse save (`VENDOR=0x10DE UPS=DLSS QM=6 FG=1`, `864x559 -> 1728x1117`, `0` GPU errors): `ngx-metalfx` reports `frame generation (ANR at present): prepare ok: 1 generated by the game, render 864x559, mv scale 1.0 1.0`. Consecutive frames (`6990..6995`) show symmetric interpolation (`PSNR(prev, real) = 23.48-27.16 dB`, `PSNR(prev, gen) = 25.23-27.93 dB`, `PSNR(gen, real) = 25.47-27.70 dB`, ~`+2 dB` halfway between neighbours) with crisp, artefact-free output.
- **Expedition 33 Lumen + emulated Nanite dark shade (narrowed further, open):**
  - Ruled out every backend optimization and DXIL rewrite at `864x559` (`D3D12MTL_TYPED_OFFSET=0`, `PS_RETURN_DISCARD=0`, `LIST_MERGE=0`, `CLEAR_BATCH=0`, `RECT_CLEAR_DEFER=0`, `LATE_FORCE=0`, `LATE_VERTEX=0`, `PASS_BARRIER=0`, `QUERY_DEFER=0`, `MARKER_CARRY=0`, `EI_COMPUTE_BATCH=0`, `EI_HOIST_FIRST=0` -> still dark: bottom-left shaded flowers `RGB=(3.5, 2.9, 1.4)`, `dark(<16)=94.5%`).
  - Found an exact resolution-dependent split on the identical greenhouse save & `sg.GlobalIlluminationQuality=0`: `1728x1117 -> 1728x1117` (`DLAA`, `QM=2`) is naturally lit (`FlowersBL=(12.6, 13.4, 6.1)`, `DiffuseIndirect=(0.076, 0.111, 0.153)`, `TraceFromProbesCS` `84.1%` lit world probes, `depth=556.2`), whereas `864x559 -> 1728x1117` (`DLSS Perf`, `QM=6`) and `1017x658 -> 1728x1117` (`FSR Quality`) drop to `30.8%` lit world probes (`depth=66.09`, `FlowersBL=(3.5, 2.9, 1.5)`). `GlobalSDF` and `LumenCard` atlases (`Depth`, `Albedo`, `Direct`, `Indirect`, `Final`) are populated in both, and `TranslucencyVolume` `TraceFromProbesCS` stays bright (`894` vs `922` lit probes). Tested UE5 surface-cache cvars (`Feedback.MinPageHits=1`, `CardTexelDensityScale=200`, `CardMinResolution=1`, `ResLevelBias=1`, `DownsampleFactor=32`, `Feedback=0`, `ProbeResolution=16`) at `864x559` — `FlowersBL` stayed `(3.5, 2.9, 1.4-1.5)`. Remains open.


## 2026-12-07 (evening): Nanite 64-bit atomic emulation lab, production integration, pass-profiler fix & Expedition 33 A/B
- **Isolated GPU lab (`experiment/nanite/`, M1 Pro / Apple7, Metal 4, `MTL_DEBUG_LAYER=1` clean):**
  - Benchmarked visibility-buffer write strategies across `512x512`, `1004x648`, and native `1728x1117` (synthetic full-screen overdraw; all variants verified against exact CPU references with `bad_hi == 0`):
    - **HW raster (`1728x1117`, 24x opaque overdraw):** shipped 32 KB pitch + EarlyZ + 3 unconditional atomics `2.98-3.09 ms` -> branch-after-max + exchange `2.32 ms` (`x1.29`) -> `raster_order_group(0)` ROV (0 atomics, bit-exact) `1.02-1.13 ms` (`x2.7-2.9`) -> ROV + memoryless `Depth32Float` HSR `0.32-0.42 ms` (`x7.4-9.4`) -> linear buffer-backed `RG32Uint` framebuffer fetch (`[[color(0)]]`) `0.58 ms` (`x5.3`) / + HSR `0.15 ms` (`x20.3`). Masked foliage (16x, 50% `discard`): shipped `3.18 ms` -> ROV `1.04 ms` (`x3.1`) -> FBF `0.47 ms` (`x6.8`).
    - **Real `HLSL -> DXC -> dxil_patch_exp -> libmetalirconverter.dylib -> GPU` (`1728x1117`, 16x overdraw):** shipped `2.08 ms` -> V2a compact `1.52 ms` (`x1.36`) -> ROV compact `0.71 ms` (`x2.93`, `0` wrong IDs) -> ROV + HSR (`EarlyDepthStencil`) `0.29 ms` (`x7.20`, `0` wrong IDs); masked foliage ROV `3.24 -> 0.91 ms` (`x3.56`, `0` wrong IDs). Confirmed MSC emits `air.raster_order_group` for DXIL `RasterizerOrderedByteAddressBuffer` (`annotateHandle` props `12299`, `!dx.resources` `f[9] = i1 true`, entry-point flag `0x10`).
    - **SW compute raster (2M clustered hits):** compact staggered pitch + branch-after-max `x1.75` (`1728x1117`) to `x2.70` (`1004x648`).
    - **VisBuffer clear & VRAM:** `fillBuffer` on compact layout `x1.7-2.3` over `copyFromBuffer -> toTexture`; VRAM `-58%` to `-87%` (`1728x1117`: `34.9 -> 14.7 MB`, `1004x648`: `20.2 -> 5.2 MB`, `512x512`: `16.0 -> 2.1 MB`).
    - **Also measured in `experiment/nanite/`:** VSM 32-bit pool (`2048x2048` 16x: opaque `3.81 -> 1.25 ms` early-z -> `0.51 ms` HSR+ROV; masked `4.51 -> 1.93 ms` early-z), TBDR `LoadActionDontCare` across 20 full-screen `3xRGBA16F` passes (`1728x1117`: saves `0.96 ms`; `1004x648`: `0.06 ms`), and MSC `IRCompatibilityFlagBoundsCheck` (no gain on Lumen-style compute gather: `38.3 ms` ON vs `39.4 ms` OFF -> kept ON).
- **Shipped default-ON in production (`src/backend/dxil_patch.cpp`, `shader.mm`, `backend.mm`, `backend.hpp`):**
  - **Hoisted compact cache-staggered linear layout (`D3D12MTL_A64_COMPACT`, default `1` unless `D3D12MTL_A64_PITCH` is set):** 256-byte header at buffer offset `0` holding `bytesPerRow` (256-byte aligned, non-multiple of 1024 to avoid L1 set aliasing; initialized in `zero_new_textures()` via disjoint copy `[0..16)` + fill `[16..size)`), linear `RG32Uint` `MTLTexture` at `offset: 256`, removes the 4096-width cap. Critically, `rawBufferLoad(h, 0)` is hoisted once per handle immediately after `annotateHandle` (in SSA entry scope) instead of per-atomic inside Nanite scanline loops (where LLVM cannot hoist loads across writable-UAV atomics). Cache tag bumped to `"a64emu 7"` (keeps `kCacheVersion = 3`, so non-Nanite cache entries stay warm).
  - **Direct `fillBuffer` zero clear (`clear_uav_impl()`):** zero clears of buffer-backed linear textures run `[compute() fillBuffer:tex.buffer range:NSMakeRange(tex.bufferOffset, bytes) value:0]`, avoiding zero-buffer read traffic and preserving the 256-byte pitch header.
  - **`D3D12MTL_PASS_PROFILE=1` bug fix (`src/backend/backend.mm` `queue_wait()`):** removed an accidental `q->ts_failed = true;` left in `queue_wait()`, which had permanently disabled timestamp pass profiling on any queue calling `ID3D12CommandQueue::Wait()` (including E33 before frame 1). Also extended `D3D12MTL_DISPATCH_PROFILE=1` to wrap `dispatchThreadgroupsWithIndirectBuffer` so indirect compute dispatches (`MicropolyRasterize`, `InstanceCull`, `ScreenProbeIntegrateCS`, `MainCS`) appear in the profile.
- **Implemented as opt-in (`default 0`, tested in `Makefile`) after real Expedition 33 A/B showed regressions on low-overdraw UE5 frames:**
  - `D3D12MTL_A64_ROV=1` (pixel-shader `RasterizerOrderedByteAddressBuffer`, 0 atomics, bit-exact) and `D3D12MTL_A64_HSR=1` (static `analyze_hsr_safe()` + DXIL `EarlyDepthStencil` + 0-byte `MTLStorageModeMemoryless` `Depth32Float`, live-toggleable; persisted in `MemLib` and disk `CacheEntry::stage` bit `0x100`): regressed real E33 `QM=2` by **`-1.56 fps` (`+2.10 ms`: `28.43 -> 26.87 fps`; `hsr_off` `26.70 fps`)** because Apple7 TBDR `raster_order_group(0)` tile serialization hurts when UE5's 2-pass HZB culling already keeps real overdraw low (~1.5-2x vs 16-24x synthetic).
  - `D3D12MTL_A64_V2=1` (5-block compute branch-after-max + stale-winner `hi` reload): cut `m4_atomic64` farther-surface ID corruptions from `375/2560` to `0-6/2560`, but added `+0.39 ms` across top-5 `MicropolyRasterize` dispatches (`4.07 -> 4.46 ms`) from 30 extra basic blocks / VGPR pressure in 6-atomic 25 KB shaders on Apple7.
  - `D3D12MTL_VSM_EARLYZ=1` (`dxil_uses_tex_uav` PSV0 filter + `textureLoad` early-exit before unused-result 32-bit `atomicBinOp` `UMax` on 2D/2DArray UAVs, cache tag `"vsmez 1|"`): regressed real E33 `QM=2` by **`-1.43 fps` (`+1.83 ms`: `28.43 -> 27.00 fps`)** due to VGPR pressure from guarding 12 atomics inside 30 KB UE5 VSM shaders.
- **Real Expedition 33 measurements (Greenhouse save, `engine_lumen.ini`, Lumen + Nanite + VSM, `FG=0`, `0 GPU errors`, `Thermal=0`, screenshots visually identical `ImgMean=81.1-83.8`):**
  - **`QM=2` (`1017x658 -> 1728x1120`, strictly back-to-back):**
    - New defaults (`COMPACT=1` hoisted + `fillBuffer`, `EARLYZ=1`, opt-in flags `0`): **`28.40 fps` (`35.23 ms`)**, pass profile `35.16 ms`, Metal VRAM **`5027 MB`** (`4843 MB` resident), process **`9912 MB`** (`graphics 5359 MB`).
    - `D3D12MTL_A64_COMPACT=0` (fixed 32 KB pitch + `fillBuffer`, `EARLYZ=1`): **`28.67 fps` (`34.90 ms`)**, pass profile `34.91 ms`, Metal VRAM **`5370 MB`** (`5215 MB` resident), process **`10315 MB`** (`graphics 5713 MB`) -> compact saves **`-343 MB` Metal VRAM / `-372 MB` resident / `-403 MB` process RAM** on 16 GB Macs (running at memory `pressure 2` with `3.6 GB` compressed) at `<1%` (`+0.33 ms`) FPS parity.
    - `D3D12MTL_A64_EARLYZ=0` (with `COMPACT=1`): **`27.60 fps` (`36.20 ms`, `-0.80 fps / +0.97 ms`)** -> confirms existing `A64_EARLYZ=1` is a real ~`1.0 ms/frame` win.
  - **`QM=6` (`576x373 -> 1728x1120`, strictly back-to-back):**
    - New defaults (`COMPACT=1`, pitch `4608`): **`34.23 fps` (`29.23 ms`)**, Metal VRAM **`4894 MB`** (`4733 MB` resident), process **`9758 MB`** (`graphics 5104 MB`).
    - `D3D12MTL_A64_COMPACT=0` (pitch `32768`): **`34.43 fps` (`29.07 ms`)**, Metal VRAM **`5285 MB`** (`5141 MB` resident), process **`10031 MB`** (`graphics 5438 MB`) -> saves **`-391 MB` Metal VRAM / `-408 MB` resident / `-273 MB` process RAM** at `0.16 ms` (`0.6%`) FPS parity.
  - **Dispatch-level GPU breakdown of E33 `QM=2` (`~35-37 ms` frame, `108` encoders & `~1,175` indirect dispatches/frame):** top consumers are `Main/MainPS` (Lumen/shading/post ~`6.1 ms` across top passes), `MicropolyRasterize` (`4.07 ms` across top-5 SW compute PSOs), `HWRasterizeMS/PS` (`~3.45 ms` across mesh PSOs), `MetalFX + DXM-SR-v5` (`~2.92 ms`), `DI MainCS x236` (`1.42 ms`), `ComputeExplicitCellBounds` (`0.98 ms`), `InstanceCull` (`0.86 ms`), and `ScreenProbeIntegrateCS` (`0.66 ms`).
- **Tests (`make test` under `MTL_DEBUG_LAYER=1`, 100% pass):** added `tests/m4_atomic64hsr.cpp` + `tests/shaders/atomic64hsr.hlsl`, tightened `m4_atomic64ps` (`bad_px == 0` under `D3D12MTL_A64_ROV=1`), and wired both default and opt-in runs (`m4_atomic64ps` default + `ROV=1`, `m4_atomic64hsr` with `ROV=1 HSR=1`, `m4_vsmraster` default + `VSM_EARLYZ=1`) into `Makefile`.


## 2026-12-07 (night): DXM-SR Next (`V2 TNR DeepReuse 1:2` & `MS2L-C8`) shipped default-ON
- **Architecture & offline training (`experiment/`, MLX on M1 Pro / Apple7, 100% MLX↔Metal parity `< 0.0012` max abs diff):**
  - **`MS2L-C8` (`src/backend/metalfx_next_weights.inc`, `496 B` fp16):** 2-layer full-res multi-scale CNN (`4 ch dil=1` 5×5 RF + `4 ch dil=2` 7×7 RF) with column-major `fma(half4, half4, half4)` pointwise mixing (`6.6 KB` SRAM). Runs standalone in **`0.651 ms`** (`~2×` faster than `v5` `1.26 ms`). Used automatically for spatial `-dxm-upscale` (`dxm_sr_encode`) and opt-in temporal (`-dxm-sr-next=1`).
  - **`V2 TNR DeepReuse 1:2` (default `D3D12MTL_MFX_NEXT=3`, `400 B` ctx + `512 B` tnr fp16):** Two-pass temporal neural refiner combining a quarter-res `28×28` RF context pass (`dxm_sr_v2_context`, `0.066 ms`, cached 1:2 across odd frames per HelixSR DeepReuse) with a full-res temporal `MS2L-C8` + dual detail/denoise head + `YCoCg` chroma stabilization + specular highlight protection (`dxm_sr_v2_tnr`). Trained offline against a patch-aware 3×3 NLM teacher calibrated to real FSR 4.1.2 smoothness (`Grain = 2.82`).
- **Production integration (`src/backend/metalfx_next_weights.inc`, `src/backend/metalfx_cnn.inc`, `src/backend/backend.mm`, `tools/steam-tool/run`):**
  - **Zero-copy dual-write + compressed `RG11B10Float` history:** `dxm_sr_v2_tnr` writes directly to `output` (`texture(4)`) and `hist_out` (`texture(5)`), removing the extra `hist_dst -> output` blit pass and barrier when `output` supports `MTLTextureUsageShaderWrite`. Ping-pong history textures use `MTLPixelFormatRG11B10Float` (4 B/px, halving history VRAM `31 -> 15.5 MB` and output+history bandwidth `62 -> 31 MB/frame`).
  - **Safety & live switches:** Handles `D3DMTL_MFX_RESET`, DRS motion vector subrects (`mv_w < motion.width`), `access::read` on motion textures (cleanly validates `RG16F`/`RG32F` under `MTL_DEBUG_LAYER=1`), 5-tap dilated `reactive` mask gating (`texture(6)`, e.g. Cyberpunk 2077 `DLSS.Input.Bias.Current.Color.Mask` for animated vending-machine chevrons/holograms), strict 3×3 variance clipping (`mu ± 1.15σ`), capped luma/chroma disocclusion + HDR emissive edge guards (cuts scrolling-chevron temporal ghosting `70.3/255 -> 0.02 MAE`), Native AA temporal ramp, and live fallback via `D3D12MTL_MFX_NEXT=3|2|1|0` (`-dxm-sr-next=*`, `-dxm-sr-v5`, `-dxm-sr-temporal=*`).
- **Real Expedition 33 A/B (`1017x658 -> 1728x1120`, Quality `QM=2`, `FG=0`, Apple M1 Pro, `0 GPU errors`):**
  - **MetalFX Raw (`-dxm-no-sr`):** `33.50 fps` (`29.8–29.9 ms`), `Sharp = 1028.9–1058.6`, `Grain = 7.54–7.65`.
  - **DXM-SR Next `V2 DeepReuse 1:2` (default, zero-copy + `RG11B10F`):** **`32.4–32.5 fps`** (`30.8–30.9 ms`, `+1.0 ms` vs raw, `+0.3–0.4 fps` faster than legacy `v5` `32.1 fps / 31.15 ms`), **`Sharp = 1800.8–1805.8`** (`+75%` crisper than raw), **`Grain = 6.40–6.47`** (`-15%` cleaner than raw, matching real FSR 4.1.2 `6.34`).
  - **User scaling sweep in Expedition 33 (DXM-SR Next `V2 DeepReuse 1:2` default):** Native `18.7 fps` -> Ultra Quality `24.5 fps` (`+31%`) -> Quality `27.0 fps` (`+44%`) -> Balanced `29.2 fps` (`+56%`) -> Performance `31.3 fps` (`+67%`) -> Ultra Performance `34.8 fps` (`+86%`).
  - **Verification:** `make && make test` (`MTL_DEBUG_LAYER=1`, 0 failures), 5-frame MetalFX smoke test across `NEXT=3,2,1,0` and `NN=0` (`0` validation errors, `0` NaN), installed into `runtime-d3d12mtl` and Steam tools.

![MetalFX Raw vs DXM-SR Next V2 DeepReuse 1:2](img/cmp_sr_next_vs_metalfx.png)

## 2026-12-08: DXM-SR Next `V2.2 Decoupled` (16-ch context, 4-dir edge-AA, decoupled history & real Cyberpunk 2077 training)
- **Architectural upgrades (`src/backend/metalfx_next_weights.inc`, `src/backend/metalfx_cnn.inc`, `src/backend/backend.mm`, `experiment/`):**
  - **16-ch quarter-res context mini-UNet (`dxm_sr_v2_context`):** widened `8 -> 16` channels (`400 -> 704 B` fp16 weights, `0.066-0.073 ms` standalone = `0.035 ms/frame` amortized under DeepReuse 1:2).
  - **Free SRAM 4-direction inverse-gradient edge-aligned AA (`yt_dir`):** smooths 45° diagonal edges (chevrons, wire mesh, cables) inside `dxm_sr_v2_tnr` with 0 extra VRAM reads.
  - **Decoupled pre-sharpened temporal history:** `hist_out` (`RG11B10Float`, `texture(5)`) stores unbiased temporally accumulated RGB (`y_acc, co_acc, cg_acc`), while `dst` (`texture(4)`) receives final edge-AA'd + neurally sharpened RGB (`v_new, co_acc, cg_acc`) — eliminates recursive `1 + w_t + w_t^2` double-sharpening at 0 extra bandwidth.
  - **Anti-ghosting & Cyberpunk `reactive` mask gating:** binds `reactive` (`texture(6)`, `R8Unorm`, 5-tap cross dilation, `kDxmSrV2FlagHasReactive = 1u << 4`), strict 3×3 variance clipping (`mu ± 1.15σ`), capped disocclusion (`min(rng, 0.16)`), `chroma_gate`, HDR `emissive_edge` guard, and Native AA temporal ramp.
  - **Multi-game training & parity:** trained on **64% real Expedition 33 + 36% real Cyberpunk 2077** (`16` native `1728x1117` Cyberpunk captures converted via Apple's real `MTLFXTemporalScaler` across Quality/Balanced/Perf+Noise/UltraPerf -> `48` train + `8` held-out val pairs). MLX↔Metal 2-pass parity passed (Pass 1 mean `0.000161`, Pass 2 mean `0.000210`, max `0.001741`).
- **Offline `v2_bench` (`--sim-noise 0.0`, 1f / 4f, `1728x1117` `MTLStorageModePrivate`):**
  - `pairsN` (E33 clean, 20f): Raw `31.92 dB` -> **V2.2 `35.064 / 34.926 dB`**, Halo `0.08 -> 0.07`, Grain `2.84 -> 2.78`, Flicker `0.016`.
  - `v50n` (E33 noisy, 20f): Raw `30.12 dB` -> **V2.2 `32.981 dB`** (`SSIM 0.9409`, Grain `2.74` vs `v5` `3.09`).
  - `cp_val` (Cyberpunk Balanced, 4f): Raw `41.724 dB` (Sharp `34.0`) -> **V2.2 `42.533 / 42.455 dB`** (`+0.81 dB`, Sharp `60.5`, Halo `0.02/0.01%`, Grain `0.31`, Flicker `0.010`).
  - `cp_val_u` (Cyberpunk Ultra Perf, 4f): Raw `37.699 dB` (Grain `0.24`, Sharp `18.2`) -> **V2.2 `37.816 / 37.771 dB`**, **Grain `0.21`** (cleaner than Raw & `v5` `0.27`), Sharp `26.6`, Halo `0.02/0.00%`, Flicker `0.010`.
  - GPU latency (`1728x1117` Private): DeepReuse 1:2 **`0.945-0.970 ms`** (~`1.31x` faster than `v5` `1.23-1.26 ms`).
- **Live Cyberpunk 2077 180° vending-machine A/B (`cp_v22_ab2`, DLSS Quality `1152x745 -> 1728x1117`, real `reactive 10` (`R8Unorm`) bound, `FG=0`, M1 Pro, `0` GPU errors):**
  - **MetalFX Raw (`raw_mfx` / `raw_mfx_2`):** median **`42.2 fps`** (`23.7 ms`, combined mean `42.38 fps / 23.60 ms`), aligned full-area flat Grain `0.1277`.
  - **DXM-SR Next `V2.2 Decoupled` (`v22_deepreuse`, default `MFX_NEXT=3`):** median **`40.3 fps`** (`24.8 ms`, `+1.1 ms/frame` vs Raw), aligned `MAD = 2.35/255`, zero color shift (`MeanRGB [86.03, 81.90, 67.99]` vs `[86.08, 81.96, 68.07]`), aligned full-area flat Grain **`0.0912` (`-28.6%` cleaner)**.
  - **Aligned 2× high-detail regions:** middle vending keypad/decals/arrows Sobel `+2.5%` / Laplacian **`+7.1%`** / Grain `-13.4%`; ceiling diagonal wire mesh & chassis Sobel `+3.4%` / Laplacian **`+4.5%`** / Grain **`-28.9%`**; left vending yellow chevron arrows & keypad Grain **`-27.2%`** with smooth diagonal edges, zero ghosting, and zero halo/ringing.
  - **Verification:** `make && make test` (`MTL_DEBUG_LAYER=1`, 0 failures), 5-frame MetalFX smoke test (`R8_UNORM` reactive + `RG32_FLOAT` motion across `NEXT=3,2,1,0`, `0` validation errors, `0` NaN), installed into `runtime-d3d12mtl`.

![MetalFX Raw vs DXM-SR Next V2.2 (Cyberpunk 2077)](img/cmp_cp2077_v22_vs_metalfx.png)

## 2026-12-08 (later): DXM-SR Next `V2.3` — 1,200 multi-genre 4K + super-low-res dataset training & gradient-balanced fine-tuning
- **Temporary multi-genre 4K + super-low-res dataset (downloaded to `.tmp_4k_train_dataset/`, trained, and deleted cleanly afterwards, `6.2 GB` reclaimed):**
  - **1,200 HR + 1,200 exact super-low-res LR images across 10 balanced genres:** `900` genuine 4K–6.7K images (`4016x6016`..`6720x3780`) stratified evenly (`100` each) from `zhang0jhon/Aesthetic-4K` (`neon_night_city`, `architecture_indoor`, `nature_foliage`, `wildlife_fur`, `portrait_people`, `water_sky_weather`, `macro_texture_food`, `vehicles_tech`, `art_anime_illust`) with exact `4x` area-downscaled LR counterparts, plus `300` real 3D video-game HR (`1920x1080`) + `4x` super-low-res LR (`480x270`) pairs from `ericphann/video-game-super-resolution`.
  - **Real Apple `MTLFXTemporalScaler` batch pairs:** generated `1,155` `512x512` high-detail training tiles (`uint8` memmap, 50% native 1:1 4K micro-detail + 50% `2x` Lanczos 4K geometry; `bad=0`, mean `28.06 dB`) spanning `4x` super-low-res (`128x128` pre-downsampled -> `3x` MetalFX `172x172->512x512`, respecting Apple's `3.0x` MetalFX scale cap), `3x` Ultra Perf, `2x` Perf, and Balanced (`0.588x`) with stochastic noise on 35%, plus `40` strictly held-out multi-genre validation pairs (`val_4k_multi`, 4 per genre, `28.20 dB`).
- **Gradient-balanced training (`experiment/train/train_v2.py` `--extra-memmap`, `--extra-frac 0.333`, `--extra-weight 0.12`, `--extra-teacher-blend 0.25`):**
  - First unweighted run (`--extra-frac 0.50`) proved strong unseen 4K gains (`val_4k_multi` `+0.30 dB`, SSIM `+0.0102`, Grain `-25%`, Halo `-15%`) and `cp_val_u` gains, but because `28 dB` 4K tiles carry `6x-28x` higher L2 MSE than `35-42.5 dB` game frames, they dominated ~90% of the gradient and over-smoothed real games.
  - Separating `loss_game + 0.12 * loss_4k` (~60% real games / ~40% diverse 4K multi-genre in effective gradient) with the full 7 E33 dirs + `CP10` (`1,327` game frames + `1,155` 4K multi-genre tiles, `4,500` steps from `v22_dec`) achieved a clean Pareto improvement across all 5 held-out sets at identical `0.965 ms` DeepReuse 1:2 latency:
    - `pairsN` (E33 clean, 20f): `v22_dec` `35.064 / 34.926 dB` (Halo `0.08/0.07`, Grain `2.84/2.78`) -> **`v23_4k` `35.045 / 34.904 dB` (Halo `0.06/0.06` `-25%`, Grain `2.79/2.72`)**
    - `v50n` (E33 noisy, 20f): `v22_dec` `32.981 / 32.870 dB` (SSIM `0.9409/0.9391`, Grain `2.74/2.67`) -> **`v23_4k` `32.988 / 32.874 dB` (SSIM `0.9416/0.9397`, Halo `0.30`, Grain `2.68/2.60`)**
    - `cp_val` (Cyberpunk Balanced, 4f): `v22_dec` `42.533 / 42.455 dB` (SSIM `0.9858/0.9854`, Halo `0.02`, Grain `0.32/0.31`) -> **`v23_4k` `42.548 / 42.473 dB` (SSIM `0.9860/0.9856`, Halo `0.01`, Grain `0.31/0.30`)**
    - `cp_val_u` (Cyberpunk Ultra Perf `576x372`, 4f): `v22_dec` `37.816 / 37.771 dB` (SSIM `0.9673/0.9670`, Grain `0.21`) -> **`v23_4k` `37.876 / 37.830 dB` (`+0.06 dB`, SSIM `0.9678/0.9675`, Grain `0.20`)**
    - `val_4k_multi` (40 unseen 4K multi-genre, 20f): Raw `27.646 dB` (`SSIM 0.7773`), `v5` `27.499 dB` (`0.7738`), `v22_dec` `27.583 dB` (`0.7767`, Grain `1.30`) -> **`v23_4k` `27.616 dB` (`SSIM 0.7774 > Raw`, Grain `1.27`, Halo `1.61%`)**
- **Verification & cleanup:** MLX↔Metal 2-pass parity passed (`0.000161` / `0.000210`), `src/backend/metalfx_next_weights.inc` updated, `make && MTL_DEBUG_LAYER=1 make test` passed (`0` failures), 5-frame MetalFX smoke test (`NEXT=3,2,1,0`, `R8_UNORM` reactive) passed (`0` errors, `0` NaN), installed via `make -f x64.mk install` (`d3d12.so IN SYNC`), and `.tmp_4k_train_dataset/` (`6.2 GB`) deleted completely (`53 GB` free).

## 2026-12-08 (morning): DXM-SR Next `V2.4` — 1,000 real multi-genre moving videos across 4 resolution tiers (0 extra GPU latency)
- **Temporary multi-genre video dataset (downloaded to `.tmp_vid_train_dataset/`, trained, and deleted completely afterwards):**
  - **1,000 real HD videos (`finetrainers/OpenVid-1k-split`, `6.56 GB`, 16-stream parallel range download in `83.5s`):** `521` racing/vehicles, `185` people/real-life, `98` general, `92` landscapes/nature, `44` action/sports/3D, `32` animals/wildlife, `28` city/night/lights.
  - **True 3-frame consecutive moving video triplets (`960` train + `40` held-out `val_vid_multi`, mean inter-frame motion `MAD = 13.76/255`):** passed sequentially `(gt0 -> gt1 -> gt2)` through real Apple `MTLFXTemporalScaler` across **4 balanced resolution tiers**: High `0.667x` (`240` train / `10` val), Medium `0.588x` (`240`/`10`), Low `0.500x` (`240`/`10`), and Super-Low `0.336x`/`4x` (`240`/`10`), `bad=0`.
- **Temporal video training (`experiment/train/train_v2.py` 3-frame memmap support + `add_temp=False` on moving video slice):**
  - Warm-started from `v23_4k_tnr.npz`, `4,500` steps (`lr=6e-4`, batch `24` = `16` full E33+CP10 game frames + `8` real 3-frame moving videos, `extra_weight=0.14`, `extra_teacher_blend=0.25`).
- **`v2_bench --sim-noise 0.0` (1f / 4f, `0.965 ms` DeepReuse 1:2 — zero latency increase) — `v23_4k` -> `v24_vid`:**
  - `pairsN` (E33 clean, 20f): `35.045 / 34.904 dB` (Flicker `0.017`) -> **`35.057 / 34.927 dB` (`+0.023 dB`, Flicker `0.016`, Sharp `1526.7`)**
  - `v50n` (E33 noisy, 20f): `32.988 / 32.874 dB` (SSIM `0.9416/0.9397`, Halo `0.30`, Flicker `0.018`) -> **`33.052 / 32.944 dB` (`+0.070 dB`, SSIM `0.9422/0.9404`, Halo `0.28`, Flicker `0.017`)**
  - `cp_val` (Cyberpunk Balanced, 4f): `42.548 / 42.473 dB` (Flicker `0.010`, Sharp `59.3`) -> **`42.598 / 42.528 dB` (`+0.055 dB`, Flicker `0.009`, Grain `0.30`, Sharp `61.8`)**
  - `cp_val_u` (Cyberpunk Ultra Perf `576x372`, 4f): `37.876 / 37.830 dB` (Flicker `0.010`) -> **`37.908 / 37.865 dB` (`+0.035 dB` — 1f now beats legacy `v5` `37.888 dB` at `1.31x` speed & `-22%` lower grain `0.21` vs `0.27`!, Flicker `0.009`)**
  - `val_vid_multi` (40 unseen real moving videos, 4 tiers): `v2_bench` Flicker cut `-12%` (`0.017 -> 0.015`), Sharp `145.4 -> 150.2`, Grain `0.54`; real 3-frame moving per-tier PSNR (`v24_vid` vs Raw): High `30.51 / 30.87 dB`, Med `31.14 / 31.37 dB`, Low `29.86 / 30.43 dB`, Super-Low `25.76 / 26.02 dB` (overall `29.31 dB`, HF-Grain `0.852 < Raw 0.878`).
- **Verification & cleanup:** MLX↔Metal 2-pass parity passed (`0.000161` / `0.000210`), `src/backend/metalfx_next_weights.inc` updated, `make && MTL_DEBUG_LAYER=1 make test` passed (`0` failures), 5-frame MetalFX smoke test (`NEXT=3,2,1,0`) passed (`0` errors, `0` NaN), installed via `make -f x64.mk install` (`d3d12.so IN SYNC`), and `.tmp_vid_train_dataset/` (`4.5 GB` remaining after deleting raw `6.56 GB` tar & mp4s) deleted completely.

## 2026-12-08 (midday): DXM-SR Next `V3` (`MS2L-C8-InvB12`) — Full 7×7 RF + 8→12→8 Inverted-Bottleneck MLP + 4-Tap Pass 1 (beats `v5` on 4/5 sets at `1.15 ms`, `1.08x` faster than `v5`)
- **Architecture & R&D sweep (`experiment/`, Apple M1 Pro / Apple7, Metal 4):**
  - Diagnosed why `V2.4` (`0.965 ms`, `MS2L-C8`, `64` pointwise weights) trailed legacy `v5` (`1.242 ms`, 3 layers) by `0.75–0.97 dB` on E33/Cyberpunk Balanced. Evaluated 4 candidates under Apple7 SRAM/register constraints:
    - `FR8-3L-Res` (3-layer in-place, 4 barriers, `7.2 KB` SRAM): passed parity but clocked `1.555 ms` (too slow from 324-item L2 TG loop + 2 extra barriers).
    - `MS2L-C12-ResMLP` (12-ch + 2 MLPs): passed parity (`max=0.00189`) but dropped to `maxTG=384` (heavy register spill -> `15.73 ms`).
    - `FR2L-C8-InvB` (8 sharp `dil=1` ch + `8->16->8` InvB MLP, `5x5` RF): zero spill (`maxTG=832`), `1.165 ms`, jumped `+0.42 dB` on `cp_val` (`43.02 dB`) and beat `v5` on `cp_val_u` (`38.02 dB`), but lost `-0.42 dB` on `pairsN` because dropping `dil=2` shrank RF from `7x7` to `5x5`.
    - **Shipped winner — `V3 MS2L-C8-InvB12` (`src/backend/metalfx_cnn.inc`, `src/backend/metalfx_next_weights.inc`, `704 B` ctx + `800 B` tnr fp16):** keeps Pass 1's **4-tap `2x2` box summary** (`0.068 ms` standalone = `0.034 ms/frame` amortized, 0 slowdown vs 2-tap) and restores Pass 2's **full `7x7` multi-scale RF** (`4 dil=1 + 4 dil=2`, `6.60 KB` SRAM = 4 TGs/core, ONLY `2` barriers, `maxTG=832` zero spill), upgrading pointwise mixing to a **zero-barrier `8->12->8` Inverted-Bottleneck Register MLP** (`3x` pointwise capacity vs `V2.4`) + **center `f1` residual skip**.
  - **Training (`experiment/train/train_v2.py`):** warm-started `16` matching tensors directly from `V2.4` (`experiment/build/v24_vid_tnr.npz`), trained `8,000` steps (`CP6` + all 7 E33 dirs = `1,135` pairs, calibrated `teacher_blend=0.12`, `w_grain=0.007`, `w_halo=0.018`, `w_temp=0.025`), followed by a `2,500`-step grain-polish fine-tune (`v3p`, `lr=5e-4`, `teacher_blend=0.20`, `w_grain=0.015`, `w_halo=0.024`, `w_temp=0.032`).
- **Offline `v2_bench` (`--sim-noise 0.0`, `1728x1117` `MTLStorageModePrivate`, 1f / 4f):**
  - **GPU latency (`50` iters):** `v5` `1.242 ms` (`Med 1.234`) | `V3 Pass 1` `0.068 ms` | `V3 Pass 2` `1.118 ms` | **`V3 DeepReuse 1:2` `1.152 ms` (`Med 1.150 ms`, `1.08x` faster than `v5`!)**.
  - `pairsN` (E33 clean, 20f): Raw `31.921` | `v5` `36.026` (Gr `3.14`) | `V2.4` `35.057 / 34.927` -> **`V3` `35.741 / 35.609 dB` (`+0.68 dB` vs `V2.4`, SSIM `0.9731`, Halo `0.09`, Sharp `1820.6`, Flk `0.018`)**
  - `v50n` (E33 noisy, 20f): Raw `30.121` | `v5` `33.527` (`0.9466`, Halo `0.33`, Gr `3.09`) | `V2.4` `33.052 / 32.944` -> **`V3` `33.662 / 33.554 dB` (`+0.61 dB` vs `V2.4`, beats `v5` on EVERY metric: `+0.14 dB`, SSIM `0.9504`, Halo `0.31`, Grain `3.06/2.98`, Flk `0.019`!)**
  - `mV` (E33 moving, 20f): Raw `27.914` | `v5` `28.697` (`0.9006`) -> **`V3` `28.903 / 28.869 dB` (`+0.21 dB` & `+0.0017` SSIM over `v5`, Flk `0.018`)**
  - `cp_val` (Cyberpunk Balanced, 4f): Raw `41.724` | `v5` `43.344` (Gr `0.34`, Sharp `63.3`) | `V2.4` `42.598 / 42.528` -> **`V3` `43.483 / 43.401 dB` (`+0.89 dB` vs `V2.4`, beats `v5` by `+0.14 dB` with cleaner 4f Grain `0.33`, Sharp `72.1`, Halo `0.02`, Flk `0.011`!)**
  - `cp_val_u` (Cyberpunk Ultra Perf `576x372`, 4f): Raw `37.699` (Gr `0.24`) | `v5` `37.888` (Gr `0.27`) | `V2.4` `37.908 / 37.865` -> **`V3` `38.210 / 38.162 dB` (`+0.30 dB` vs `V2.4`, `+0.32 dB` over `v5`, Grain `0.23 < Raw & v5`, Halo `0.02/0.00%`, Flk `0.011`!)**
- **Live Cyberpunk 2077 180° vending-machine A/B (`cp_v3_ab`, DLSS Quality `1152x745 -> 1728x1117`, real `reactive 10` (`R8Unorm`), `FG=0`, `V3-TNR ok`, `0` GPU errors, pixel-exact `dy=0, dx=0`):**
  - **Zero color shift:** `Raw MeanRGB = [88.41, 84.31, 72.65]` vs `V3 MeanRGB = [88.32, 84.23, 72.51]` (`dRGB <= 0.14/255`), interior `MAD = 1.07/255`.
  - **Full-interior quality & live FPS:** Flat-surface Grain **`0.3110 -> 0.2705` (`-13.0%` cleaner)** while Laplacian rises **`+3.6%`** (`2.490 -> 2.579`); live A-B-A median FPS `raw_mfx 28.90 / raw_mfx_2 28.10` vs **`v3_deepreuse 30.10 fps`** (parity within run variance).
  - **2× zoomed ROI breakdown:** Burrito XXL keypad & animated yellow chevrons Laplacian **`+10.0%`** / Flat Grain **`-18.0%`**; Nicola purple machine keypad & yellow chevrons Laplacian **`+8.3%`** / Flat Grain **`-8.3%`**; ceiling 45° diagonal wire mesh Sobel **`+6.4%`** / Laplacian **`+16.1%`**; vending micro-text decal Flat Grain **`-14.5%`** / Laplacian `+1.1%` — zero chevron ghosting, zero ringing/halos.
- **Verification:** `make -j8 && MTL_DEBUG_LAYER=1 make test` (`0` failures), `MTL_DEBUG_LAYER=1` 5-frame MetalFX smoke test (`NEXT=3,2,1,0`, `0` errors, `nan=0`), rebuilt `wine.mk` (`d3d12.so` verified containing `dxm_pw8_to_12_lrelu` & `V3-TNR`) and synced via `make -f x64.mk install`.

![MetalFX Raw vs DXM-SR Next V3 (Cyberpunk 2077)](img/cmp_cp2077_v3_vs_metalfx.png)

## 2026-12-08: UE5 Nanite GPU Optimization Lab (`experiment/nanite_lab/`) & Production Integration (`D3D12MTL_EI_DIRECT`, `D3D12MTL_A64_HSR`, `D3D12MTL_A64_FBF`)
- **Isolated Metal 4 GPU lab (`experiment/nanite_lab/`, `make check-debug` 100% PASS under `MTL_DEBUG_LAYER=1`, full report in `experiment/nanite_lab/REPORT.md`):**
  - Built 5 standalone M1 Pro Metal 4 benchmarks mirroring E33's `opt_diag.log` profile (`1,732` `ExecuteIndirect`/frame, `128`-thread / `256v` / `128p` Nanite clusters, `1017x658` & `1728x1117`, opaque & masked, SW pre-seeded VisBuffer):
    - **Direct `ExecuteIndirect` (`indirect_m4_bench`):** bypassing `ei_prepare` compute pre-passes for unpatched, non-count-buffered indirect draws/dispatches saved **`-0.78 ms` repeatable** (`5.814 -> 5.039 ms`, `1.15x`, encoders `105 -> 92`, barriers `705 -> 428`).
    - **Pure Memoryless `Depth32Float` HSR (`hw_mesh_bench`, NO ROV):** **`1.14x–1.27x`** across `1.5x–16x` overdraw at `0` bytes RAM.
    - **Tile-Local Framebuffer Fetch (`hw_mesh_bench` + `fbf_dxil_probe` via real `dxc` -> `libmetalirconverter.dylib` `IRCompilerSetFramebufferFetchResourceSpace`):** **`2.35x–3.81x`** in synthetic `3x–16x` overdraw (`0/65,536` bit mismatches under `MTL_DEBUG_LAYER=1`).
    - **Dropped lab ideas:** SW compute `sw_simd_dedup` (`1.00x`), MSC `IRCompatibilityFlagBoundsCheck` off (`1.162 vs 1.162 ms = 1.00x`), compute barrier dedup (noisy).
- **Production changes (`src/backend/backend.mm`, `backend.hpp`, `resources.mm`, `shader.mm`, `dxil_patch.cpp`, `tests/m4_atomic64{ps,hsr}.cpp`):**
  - **`D3D12MTL_EI_DIRECT=1` (live, default ON):** unpatched, non-count-buffered, non-emulated-mesh 4B-aligned `ExecuteIndirect` draws/dispatches execute directly without `ei_prepare` / `ei_prepare_batch` compute encoders (guarded with `late_vs_synced_` + `prepare_draw(force_vs_barrier)` so late render passes stay ordered, and a 16B zero `root_src` fallback).
  - **`D3D12MTL_A64_HSR=1` (live, default ON; NO ROV / NO FBF):** decoupled pure 0-byte memoryless `Depth32Float` HSR from ROV; sets DXIL `EarlyDepthStencil` (`0x8`) on opaque `SV_Position.z` `HWRasterizePS` PSOs (`40` PSOs logged in E33).
  - **`D3D12MTL_A64_FBF=0` (opt-in, default OFF):** full SM 6.6 `try_rewrite_fbf()` DXIL pass (handles both opaque Group A and `textureLoad(mip=undef)` Group B UAV shaders, pre-FBF `ret_disc` ordering, `kCacheStageA64Fbf = 0x200u` disk cache, `Device::a64_tex_by_va` buffer-VA -> `MTLTexture` lookup, shared memoryless HSR depth, and entry/exit SW/HW VisBuffer barriers). Passes `m4_atomic64ps` & `m4_atomic64hsr` (`0/20,480` bit errors, cold & warm disk cache) under `MTL_DEBUG_LAYER=1`.
- **Real Clair Obscur: Expedition 33 A/B benchmarks (`engine_lumen.ini`, `FG=0`, `0 GPU errors`, `sav unchanged`, `CaptureDisplaysForFullscreen=y`):**
  - **Session A (`nanite_w2_base_q2`, `QM=2`, Baseline vs `EI_DIRECT=1`):**
    - `off1 -> ei1`: `19.60 -> 20.27 fps` (`51.08 -> 49.37 ms`, **`-1.71 ms`**); `off2 -> ei2`: `19.57 -> 19.85 fps` (settled `19.25 -> 20.10 fps`).
    - `PASS_PROFILE`: `prof_off 18.20 fps (53.35 ms GPU, 5.2 ms CPU)` -> **`prof_ei 18.83 fps (50.94 ms GPU = -2.41 ms, 4.75 ms CPU = -0.45 ms)`**; EI pre-pass compute encoders `13.0 -> 6.0`/frame; `off1 vs ei1 MAE = 7.98` (vs `off1 vs off2 = 7.96`).
  - **Session B2 (`nanite_w2_fbf2_q2`, `QM=2`, `A64_FBF=1` + `EI_DIRECT=1`):**
    - `0` GPU errors, `0` FBF fallbacks across all E33 `HWRasterizePS` PSOs, `0` render-pass splits (`render pass 49.1`, `hoisted EI 6.0`), clean visual parity (`A:ei1 vs B2:fbf1 MAE = 8.10`, `PSNR = 22.01 dB`).
    - However, clean `PASS_PROFILE` measured `HWRasterizeMS/PS` at `4.52 ms` (FBF) vs `3.97 ms` (atomic, `+0.55 ms` slower) and flat FPS (`18.8 vs 18.83 fps`, `51.15 vs 50.94 ms`) because binding the linear buffer-backed `1020x660 RG32Uint` VisBuffer (`5.3 MB`) forces full-screen linear->tile load + tile->linear store across 2 passes/frame on low-overdraw E33 frames. Kept **opt-in (`default 0`)** as a zero-race bit-exact 64-bit mode.
  - **Session C1 (`nanite_w2_hsr_q2`, `QM=2`, pure `A64_HSR=1` on top of `EI_DIRECT=1`, `A64_FBF=0`, `A64_ROV=0`):**
    - `PASS_PROFILE`: `prof_0 26.55 fps (34.71 ms GPU, HWRasterize 3.00 ms)` -> **`prof_1 27.67 fps (34.14 ms GPU = -0.57 ms, HWRasterize 2.88 ms)`**, `0` GPU errors, `hsr0_2 vs hsr1_2 MAE = 8.64` (vs `hsr0_1 vs hsr0_2 = 9.13`). Matches Wave 1 (`48.58 -> 48.06 ms = -0.52 ms`). Promoted to **default ON (`1`)**.
  - **Final `QM=6` verification (`nanite_w2_final_q6`, `864x559 -> 1728x1120`, exact shipped defaults `EI_DIRECT=1 + A64_HSR=1` vs both OFF):**
    - `off1/off2` (`34.00 / 34.37 fps`, settled `34.28 fps`) -> **`on1/on2` (`34.90 / 34.70 fps`, settled `35.22 fps`, `+0.94 fps` / `+2.7%`)**; EI pre-pass compute encoders **`13.0 -> 2.0`/frame (`-11.0`/frame)**, render passes `50.1 -> 48.6`/frame.
    - `PASS_PROFILE`: `prof_off 51.36 ms GPU (HWRasterize 10.64 ms, CPU 10.6 ms)` -> **`prof_on 43.62–47.03 ms GPU (HWRasterize 7.76–8.82 ms, CPU 6.0–7.3 ms)`**.
    - Visual parity: `off1 vs on1 MAE = 6.292/255 (PSNR = 24.31 dB)` vs `off1 vs off2 MAE = 6.926/255 (22.93 dB)`, `0` GPU errors.
- **Verification:** `MTL_DEBUG_LAYER=1 make test` 100% PASS, `m4_atomic64ps` & `m4_atomic64hsr` under `D3D12MTL_A64_FBF=1` (`MTL_DEBUG_LAYER=1`, cold & warm cache) 100% PASS (`0/20,480` bit errors), installed via `make -f x64.mk install`.

## 2026-12-08 (afternoon): DXM-SR Next `V4` (`V4-InvB12`) — Scale-Adaptive `ScalarFiLM`, Motion-Warped DeepReuse, Motion-Adaptive `V.hb.zw`, Full-FP16 Tail & Metal 4 `MTL4FXTemporalScaler` 64×64 Pan-Sync Fix
- **Architecture & Apple7 Occupancy Engineering (`experiment/`, `src/backend/metalfx_cnn.inc`, `src/backend/metalfx.mm`, `src/backend/metalfx_next_weights.inc`):**
  - **Pass 1 (`dxm_sr_v2_context`, `90 half4 = 720 B` fp16, `maxTG=1024`, `0.070–0.074 ms`):** keeps the 2-texture signature (`curr`, `ctx_out`, `13.25 KB` SRAM) with 4-tap `2x2` box summary + 16-ch Mini-UNet, adding a **Uniform `ScalarFiLM` Scale-Conditioned Head** (`logits = fma(base_logits, 1 + clamp(scale_norm * W.scale_film, -0.5, 0.5), scale_norm * W.scale_bias)` — 2 FMAs, 0 extra texture bindings, restoring `maxTG=1024` vs `576` when extra depth/motion/reactive textures were bound to Pass 1). Learned `ctx_scale_bias=[+0.195, +0.269, +0.056, 0]`, `ctx_scale_film=[-0.247, +0.242, +0.346, 0]` (automatically increases denoise & temporal blend at 3× Ultra Performance while preserving crisp micro-detail at Quality).
  - **Pass 2 (`dxm_sr_v2_tnr`, `100 half4 = 800 B` fp16, `maxTG=832`, `1.130 ms` Med):** keeps `MS2L-C8-InvB12` (`4 dil=1 + 4 dil=2`, full `7x7` RF, `6.60 KB` SRAM, 2 barriers, `8->12->8` InvB register MLP + center `f1` skip), adding:
    - **Vectorized Full-FP16 Tail:** `half4` 4-direction inverse-gradient edge-AA & 3×3 variance stats, `half2` normalized CoCg, FP16 Sections 4–9, FP32 HDR `exp2` output (`hist_out` `RG11B10Float` + `dst`).
    - **Motion-Warped DeepReuse `ctx_in` (`kDxmSrV2FlagCtxReused = 1u << 5`, `0.00 ms`):** odd DeepReuse frames sample `ctx_in` at `uv_prev` (when in-bounds) instead of static `uv`, eliminating 1-frame stale context lag during camera pans.
    - **Pass 2 Motion-Adaptive `V.hb.zw` (`0.00 ms`):** computes `mv_mag = clamp(|mv_px| / 16, 0, 1)` from Pass 2's already-bound `motion` texture -> modulates temporal blend `mv_mod = clamp(1 + V.hb.z * mv_mag, 0.25, 1.25)` and detail gain `dv_mv_mod = clamp(1 + V.hb.w * mv_mag, 0.50, 1.50)`. Learned `tnr_mv_mod_w=[-0.413, +0.171]` (automatically damps bilinear history blur during motion and boosts edge crispness without 5-tap Catmull-Rom's `maxTG 832 -> 640` register spill!).
  - **Dual-Mode MLX↔Metal Parity (`experiment/train/model_v2.py --verify-parity`):** PASSED both `static` (P1 mean `0.000134`, P2 mean `0.000232`, max `0.002955`) and `subpixel_pan` (`mv=(0.40,-0.35)`, `scale_norm=0.50`, non-zero FiLM/`V.hb.zw`: P1 mean `0.000134`, P2 mean `0.000230`, max `0.002739`).
  - **Training (`experiment/weights/v4_final_tnr.npz`):** lossless 20/20 warm-start from `v3p_tnr.npz`, trained `3,500` steps (`batch 20`, `patch 64`, `lr 5e-4`, `teacher_blend 0.14`, `sim_noise 0.06`, `w_grain 0.015`, `w_halo 0.030`, `w_temp 0.030`, `emissive_frac 0.15`, `dlaa_frac 0.0` avoiding ScalarFiLM zero-gradient crush, `pan_frac 0.25` simulated sub-pixel camera pans) across `1,135` pairs (`mT2..pC8` + `CP6`).
- **Offline GPU Benchmarks (`v2_bench --sim-noise 0.0`, `1728x1117` `MTLStorageModePrivate`, Apple M1 Pro, 1f / 4f):**
  - **GPU latency (`100` iters):** `v5` `1.271 / 1.234 ms` | `V4 Pass 1` `0.074 ms` (`maxTG=1024`) | `V4 Pass 2` `1.157 / 1.130 ms` (`maxTG=832`) | `V4 Exact` `1.247 / 1.208 ms` | **`V4 DeepReuse 1:2` `1.167 ms` Med (`1.06x–1.12x` faster than `v5`)**.
  - `pairsN` (E33 clean, 20f, `sn=0.30`): Raw `31.921` | `v5` `36.026` (Sharp `1818.5`) | `V3` `35.741 / 35.609` (Flk `0.018`) -> **`V4` `35.968 / 35.847 dB` (`+0.23 dB` vs V3, SSIM `0.9752`, Sharp `1892.9 > v5`, Flk `0.015 < V3`)**.
  - `v50n` (E33 noisy, 20f, `sn=0.50`): Raw `30.121` | `v5` `33.527` | `V3` `33.662 / 33.554` (Flk `0.019`) -> **`V4` `33.739 / 33.646 dB` (new record: `+0.21 dB` vs `v5`, `+0.08/+0.09 dB` vs `V3`, SSIM `0.9522`, Flk `0.016 < V3`)**.
  - `mV` (E33 moving, 20f, `sn=0.30`): Raw `27.914` | `v5` `28.697` (`0.9006`) | `V3` `28.903 / 28.869` (`0.9023`) -> **`V4` `28.890 / 28.857 dB` (`+0.19 dB` vs `v5`, SSIM `0.9040 > V3 > v5`, Flk `0.016 < V3`)**.
  - `cp_val` (Cyberpunk Balanced, 4f, `sn=0.36`): Raw `41.724` | `v5` `43.344` (Gr `0.34`) | `V3` `43.483 / 43.401` (Flk `0.011`) -> **`V4` `43.694 / 43.620 dB` (`+0.21 dB` vs `V3`, `+0.35 dB` vs `v5`, 4f Gr `0.34 == v5`, Sharp `76.2`, Flk `0.009 < V3`)**.
  - `cp_val_u` (Cyberpunk Ultra Perf `576x372`, 4f, `sn=1.00`): Raw `37.699` (Gr `0.24`) | `v5` `37.888` (Gr `0.27`) | `V3` `38.210 / 38.162` -> **`V4` `38.265 / 38.221 dB` (`+0.06 dB` vs `V3`, `+0.38 dB` vs `v5`, 4f Gr `0.24 == Raw < v5`, Flk `0.009 < V3`)**.
  - **Sub-pixel camera pan (`--subpixel-pan` 4f, `V3` -> `V4`):** `pairsN` `33.365 -> 33.940 dB` (**`+0.575 dB`**, SSIM `0.9509 -> 0.9574`, Sharp `+7.6%`); `cp_val` `41.041 -> 41.449 dB` (**`+0.408 dB`**, SSIM `0.9813 -> 0.9832`, Halo halved `0.02 -> 0.01`, Sharp `+10.1%`).
- **Metal 4 `MTL4FXTemporalScaler` Live-Motion 64×64 Tile-Tearing Sync Fix (`src/backend/metalfx.mm`, `src/backend/metalfx_cnn.inc`):**
  - Live slow-pan visual inspection (`mouse:40:0:10`, ~`8 px/frame` camera pan) caught a pre-existing Metal 4 GPU hazard: with `3` frames in flight sharing a single untracked `cnn_sc->mfx_out` and single static `id<MTLFence> fence` (and no producer barrier on `after`), `v4_pan` showed 64×64 Apple GPU tile tearing mixing Frame N (`dx=-17`) and Frame N-1 (`dx=-8/-9`) across `y=448..960` (`mult-of-64 row jumps 5.5–10.65` vs `raw_pan 1.0–2.5`).
  - **Fix:** ring-buffered `cnn_sc->mfx_out[3]` (`mfx_slot % 3`), ring-buffered `fences[4]` (`fence_slot++ & 3`), and added `[after barrierAfterStages:MTLStageDispatch | MTLStageBlit beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice]` before `[after endEncoding]`.
  - **Verified in live Cyberpunk slow pan:** 64×64 tile tearing dropped to **`0`** (`dx=-12/-13` uniform across every 64×64 tile on the scene, `mult-of-64` jumps dropped back to `1.19–2.71`), with `0` GPU errors and `0` Metal validation errors.
- **Live Cyberpunk 2077 180° Vending-Machine A/B (Apple M1 Pro, `FG=0`, real `reactive 10` (`R8Unorm`), `V4-TNR ok`, `0` GPU errors, `UserSettings.json` cleanly restored):**
  - **DLSS Quality (`cp_v4_q`, `1152x745 -> 1728x1117`, static A-B-A + live slow pan `mouse:40:0:10`):**
    - Live FPS: Raw `45.00 / 45.40 fps` (`22.2 / 22.0 ms`) vs **`V4 DeepReuse 1:2` `43.80 fps` (`22.8 ms`, `+0.7 ms/frame` real delta)**; Pan `44.50` vs `44.10 fps`.
    - Zero color shift (`Raw [88.85, 83.66, 72.51]` vs `V4 [88.93, 83.73, 72.47]`, `dRGB <= 0.08/255`, `MAD = 1.56`).
    - Full-interior flat-surface Grain **`0.3298 -> 0.2832` (`-14.1%` cleaner)**.
    - 2× ROIs: Burrito keypad/chevrons Lap **`+7.5%`** / FlatGrain **`-11.3%`**; Nicola keypad/chevrons Lap **`+9.5%`** / FlatGrain **`-6.3%`**; Ceiling 45° wire mesh Sobel **`+2.9%`** / Lap **`+11.0%`**; Micro-text decal Lap **`+2.2%`** / FlatGrain **`-9.6%`**; **Live Slow Pan Burrito keypad** Lap **`+2.2%`** / FlatGrain **`-3.7%`** (`0` tile tears, crisp moving edges, zero ghosting/halos).
  - **DLSS Ultra Performance (`cp_v4_up`, `576x372 -> 1728x1117`, `scale_norm=1.0`, static A-B-A):**
    - Live FPS: Raw `57.40 / 57.50 fps` (`17.40 ms`) vs **`V4 DeepReuse 1:2` `56.00 fps` (`17.90 ms`, `+0.50 ms/frame` real delta)**.
    - Zero color shift (`Raw [86.78, 82.94, 72.90]` vs `V4 [86.88, 83.06, 72.86]`, `dRGB <= 0.12/255`, `MAD = 1.92`).
    - Full-interior flat-surface Grain **`0.3843 -> 0.3011` (`-21.7%` cleaner)** — proving `ScalarFiLM` aggressively cleans 3× Ultra Performance noise while sharpening real detail!
    - 2× ROIs: Burrito keypad/chevrons Sobel **`+6.9%`** / Lap **`+19.0%`** / FlatGrain **`-19.6%`**; Nicola keypad/chevrons Lap **`+2.4%`** / FlatGrain **`-18.3%`**; Ceiling 45° wire mesh Lap **`+3.3%`** / FlatGrain **`-19.0%`**; Micro-text decal FlatGrain **`-22.9%`**.
- **Verification:** `make -j8 && make -f wine.mk -j8` (`0` errors, `0` warnings in MetalFX), `MTL_DEBUG_LAYER=1` 3-in-flight `test_mfx_pan_race` (`NEXT=3,2,1,0`, `0` tears, `0` validation errors, `0` NaN), `MTL_DEBUG_LAYER=1 make test` (`0` failures across all Metal 4 + Metal 3 suites), installed via `make -f x64.mk install` (`d3d12.so` verified byte-identical).

![MetalFX Raw vs DXM-SR Next V4 — Quality + Slow Pan (Cyberpunk 2077)](img/cmp_cp2077_v4_vs_metalfx.png)

![MetalFX Raw vs DXM-SR Next V4 — Ultra Performance 576x372 (Cyberpunk 2077)](img/cmp_cp2077_v4_up_vs_metalfx.png)

## 2026-12-08 (evening): DXM-SR Next `V4.1` — High-Scale Motion Anti-Shimmer (`src/backend/metalfx_cnn.inc`)
- **Problem:** User-captured Expedition 33 Ultra Performance (`~576x372 -> 1728x1120`) footage showed distant thin-geometry shimmering (wooden bridge planks, railings, sunlit iron arch, thin foliage) during camera pans that completely disappeared once the camera stopped (`mv -> 0`). Two V4 terms amplified un-converged 3× motion aliasing: `V.hb.w = +0.171` boosted sharpening during motion while `V.hb.z = -0.413` cut temporal blend, and `emissive_edge` (`0.56..0.76`) / `spec_protect` (`0.58..0.78`) triggered on sunlit outdoor wood/sky (`Y = 0.8..1.6`), disabling temporal/edge-AA stabilization.
- **Fix (`dxm_sr_v2_tnr`, `V4.1-TNR`, `0.00 ms` extra GPU cost, 0 ABI/weight changes):** gated cleanly on `hi_scale = smoothstep(0.42, 0.90, scale_norm)` and `mv_move = smoothstep(0.15, 2.5, mv_px)` (`shimmer_motion = hi_scale * mv_move` = **`0.0` on Quality/Balanced and whenever static**!) plus thin-edge detector `thin_hf = smoothstep(0.012, 0.055, |yc - y_dir|)`:
  - Raises `emissive_edge`/`spec_protect` thresholds by `+0.10 * hi_scale` (`Y > 1.85` true HDR) at high scale ratios while keeping `reactive` gating intact.
  - Softens `mv_mod` temporal damping, widens local variance clip (`1.15 -> 1.60σ`, still clamped inside `[mn, mx]`) and disocclusion floor (`+0.025`) on `shimmer_motion * thin_hf`.
  - Attenuates `dv_mv_mod` sharpening (`*(1 - shimmer_motion * (0.35 + 0.50 * thin_hf))`) and halo envelope while boosting 4-direction edge-aligned AA (`yt`) only during high-scale motion.
- **Verification:** `make -j8 && make -f wine.mk -j8` (`0` errors/warnings in MetalFX), `MTL_DEBUG_LAYER=1` 3-in-flight `test_mfx_pan_race` verified Quality `1152x745` bit-identical (`med_row=0.00024`, `0` tears) and Ultra Performance `576x372` sunlit thin-slat pan cut aliasing/shimmer energy **`-31%`** (`med_row 0.087 -> 0.060`, `0` tears, `0` NaN, `V4.1-TNR ok`), `MTL_DEBUG_LAYER=1 make test` 100% PASS (`0` failures), installed via `make -f x64.mk install` (`d3d12.so` verified byte-identical with `V4.1-TNR`).

## 2026-12-08: Phase 3 Metal 4 GPU Optimizations (`experiment/gpu_opt_lab/` & Production: `D3D12MTL_CMP_BARRIER_SCOPE`, `D3D12MTL_STAGE_BARRIERS`, `D3D12MTL_CLEAR_UAV_CS`, Mesh SIMD Alignment)
- **Isolated Metal 4 GPU lab (`experiment/gpu_opt_lab/`, `make check-debug` 100% PASS under `MTL_DEBUG_LAYER=1`, full report in `experiment/gpu_opt_lab/REPORT.md`):**
  - **Lab 1 (`barrier_scope_bench`):** mirroring E33's `opt_diag.log` encoder/barrier profile (`49` compute + `49` render encoders, `33` barrier-free `Compute<->Render` transitions, `16` Fragment-only `Compute->Render` transitions, `~390` intra-compute barriers): baseline `588` barriers (`5.865 ms`) -> Tier 1 `CMP_BARRIER_SCOPE` (`245` barriers, `5.374 ms`, **`1.09x`**) -> Tier 1+2 `STAGE_BARRIERS` (`180` barriers, `4.748 ms`, **`1.24x`**, `-1.117 ms`).
  - **Lab 2 (`clear_uav_bench`):** zero-read compute `tex.write` texture clears vs Blit `copyFromBuffer` won **`1.36x–4.09x`** on non-zero and large texture clears (`1728x1117 RGBA16F` non-zero `0.665 -> 0.163 ms = 4.09x`, zero `0.157 -> 0.115 ms = 1.36x`; `1024x1024 R32Uint` non-zero `0.156 -> 0.055 ms = 2.84x`; `256x256x64` 3D non-zero `0.286 -> 0.200 ms = 1.43x`) while staying in `MTLStageDispatch`.
  - **Lab 3 (`m4_27_hints_bench`):** `meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES` improved 128-thread Nanite mesh pipelines `4.420 -> 4.175 ms` (**`1.00–1.06x`**, zero regression). Lab-rejected `A64_LOSER_SKIP` (`0.45–1.00x`), `maxTotalThreadsPerMeshThreadgroup=128` (`0.85x`), `MTLContentionReliefNone` (`0.46–1.00x`), and `optimizeForPersistentKernel=YES` (`0.94–1.00x`) were not integrated.
- **Production changes (`src/backend/backend.mm`, `backend.hpp`, `shader.mm`, `tests/m4_stagebarrier.cpp`, `Makefile`):**
  - **`D3D12MTL_CMP_BARRIER_SCOPE=1` (live, default ON):** per-consumer (`Dispatch`/`Blit`/RT) dirty-stage tracking inside open compute encoders; skips Fragment-only and no-op intra-compute barriers, folds pending `ClearUAV` barriers into `D3DMTL_CMD_BARRIER`, propagates `cmp_had_blit_clear_` (`Dispatch -> Blit`), and enforces WAW sync (`cmp_uav_needs_blit_sync_`) before Blit-backed clears.
  - **`D3D12MTL_STAGE_BARRIERS=1` (live, default ON):** stage-scoped `kRender->kRender` / `kComp->kComp` queue barriers on barrier-free `Render <-> Compute` transitions and Fragment-only `Compute -> Render` overlap (`MTLStageFragment | MTLStageTile`), paired with command-list-end producer barriers (`prev_list_fenced_` set only when the opposite domain has no unsynced encoder), `list_merge()` `!cmp_synced_queue_` queue sync, `!unsynced_compute_` guard on `pass_barrier_keep()`, and full entry/exit `must_barrier_` on `resolve_now()` (`ResolveQueryData` `visibilityResultBuffer` zeroing) and synthetic encoders.
  - **`D3D12MTL_CLEAR_UAV_CS=1` (live, default ON):** lazy 9-kernel zero-read MSL compute texture clear (`2D`/`2DArray`/`3D` × `float`/`uint`/`sint`) for non-zero or `>= 65536`-texel `level == 0` texture UAV clears (`=2` clears all sizes), eliminating `zero_buf`/`pattern_block` reads and CPU pattern doubling; also added `fillBuffer` fast-path for constant-byte Private `D3DMTL_CMD_FILL_U64`.
  - **Mesh/object SIMD TG alignment (`shader.mm`):** sets `meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES` and `objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = YES` whenever TG size is a non-zero multiple of 32 (in `pso_create_mesh` and GS/tessellation mesh emulation).
  - **Unit tests:** added `tests/m4_stagebarrier.cpp` (T1–T8 covering scoped compute barriers, Render<->Compute overlap, ClearUAV CS/Blit WAW, and `list_merge` continuation), plus `m4_latevertex`/`m4_latetex` and 5/5 `m4_queries` under `MTL_DEBUG_LAYER=1 D3D12MTL_STAGE_BARRIERS=1`.
- **Real Clair Obscur: Expedition 33 uncontended A/B benchmarks (`engine_lumen.ini`, `FG=0`, `pressure 1`, `thermal 0`, `0 GPU errors`, `sav unchanged`, `CaptureDisplaysForFullscreen=y`):**
  - **Component ablation (`p3_clean_q6`, `QM=6`, `864x559 -> 1728x1120`):**
    - `base (0,0,0)` `34.75 fps` (`PASS_PROFILE` `28.23–28.25 ms` GPU, `34.05 fps`) -> `CMP_BARRIER_SCOPE=1` `34.85 fps` (`+0.10`) -> `CMP + STAGE_BARRIERS=1` **`35.30 fps` (`+0.55 fps`)**; `CLEAR_UAV_CS=1` solo **`35.15 fps` (`+0.40 fps`)**; **`ALL (1,1,1)` `35.35 fps` (`+0.60 fps`; `PASS_PROFILE` `27.66–27.67 ms` = `-0.58 ms` GPU, `34.95 fps = +0.90 fps` vs `prof_base`, `HWRasterize` `1.71 -> 1.36 ms`)**. Visual parity: `MAE = 6.12–7.36/255` vs control `base1 vs base2 = 6.09/255`.
  - **High-res check (`p3_s1_q2`, `QM=2`, `D3D12MTL_PROFILE=1`):** `base2 ~27.4 -> cmp2 27.75 (+0.35) -> all2 27.90 fps (+0.50 fps)`, `PASS_PROFILE` `33.47–33.67 -> 33.34–33.39 ms`, CPU `6.15 -> 5.75 ms`; 2 s diagnostic counters: `cmp_bar skipped=378 scoped=20358; stage_bar overlap=687 frag_only=0; clear_uav_cs=108`.
  - **Final cumulative `QM=6` verification (`p3_final_q6`, exact shipped defaults booted through 120 fps menu + gameplay, `0` GPU errors, `0` stalls):**
    - `orig` (Waves 1–3 ALL OFF): med **`34.35 fps`** (`29.11 ms`, CPU `4.20 ms`, `12.9` EI pre-pass encoders, `49.9` render passes).
    - `w12` (Waves 1–2: `EI_DIRECT=1 + A64_HSR=1`): med **`35.15 fps`** (`28.45 ms`, `+0.80 fps`).
    - **`ship` (Waves 1–3 shipped defaults: `+ CMP_BARRIER_SCOPE=1 + STAGE_BARRIERS=1 + CLEAR_UAV_CS=1` + mesh SIMD alignment):** med **`35.45 fps`** (`28.21 ms`, warm `35.50 fps`, **`+1.10 fps` / `-0.90 ms` / `+3.2%` vs `orig`**, CPU `3.90 ms`, `5.0` EI encoders, `48.8` render passes).
    - `PASS_PROFILE`: `prof_orig 33.20 fps (29.12 ms encoders)` -> `prof_w12 34.40 fps (27.54–27.63 ms)` -> **`prof_ship 35.10 fps (27.51–27.53 ms, +1.90 fps vs orig, +0.70 fps / -0.58 ms frame time vs w12 from Render<->Compute overlap)`**.
    - Visual parity: `orig1 vs ship1 MAE = 7.087/255 (23.41 dB)` & `w12_1 vs ship1 MAE = 6.322/255 (24.22 dB)` vs control `orig1 vs orig2 MAE = 8.727/255 (21.60 dB)`.
  - **Non-promoted check:** `D3D12MTL_RO_NOBOUNDS=1` regressed E33 cleanly (`p3_ronb_q6`, `34.75 -> 30.30 fps`, GPU `+3.4–4.0 ms`, `0` GPU errors) and remains default `0`.
- **Verification:** `MTL_DEBUG_LAYER=1 make -j8 test` + 5/5 `D3D12MTL_STAGE_BARRIERS=1 build/m4_queries` 100% PASS, installed via `make -f x64.mk -j8 install`.

### Phase 4 Metal 4 Encoder Fusion, Event-Wait Skipping & Opt-In Lab Tracks (2026-12-08)
- **Isolated Apple7/M1 Pro lab (`experiment/gpu_opt_lab/`, full report in `PHASE4_REPORT.md`, 0 warnings, `MTL_DEBUG_LAYER=1 make check-debug-p4` 100% PASS, 2 clean runs):**
  - **Adopted / tested:** Lab 4C unpolluted `Compute -> Render` `frag_only` overlap (**`1.64–1.69x`**, `2.90 -> 1.74 ms`) & fused `ei_prepare` inside open compute encoders (**`1.28–1.32x`**, `0.81 -> 0.62 ms`); Lab 4D `LoadActionDontCare + StoreActionDontCare` on 15 MRT passes (**`1.46–1.47x`**, `1.84 -> 1.26 ms`; Load-only `1.06–1.08x`); Lab 4B `skip_met_waits` + multi-CB `[q commit:cbs count:N]` batching (**`1.19–1.55x`**, `-0.40..-1.04 ms` on 40 submits); Lab 4E-2 dropping `IRCompatibilityFlagSampleNanToZero` while keeping `BoundsCheck` + `SamplerLODBias` (`1.02–1.03x` on synthetic `cs_lumen_heavy`).
  - **Lab-rejected (not integrated):** Lab 4A `allowGPUOptimizedContents=YES` on UAV textures (`0.98–1.01x`, 6/6 correct, Apple7 disables lossless DCC on `MTLTextureUsageShaderWrite`); Lab 4D-1 Stencil `DontCare` on `Depth32F_Stencil8` (`0.99–1.01x`); Lab 4E-1 MSC deployment target `"27.0.0"` vs `"26.0.0"` (`1.00x`).
- **Production changes (`include/d3d12mtl_abi.h`, `src/frontend/cmdlist.cpp`, `src/backend/backend.{hpp,mm}`, `src/backend/shader.mm`, `tests/m4_stagebarrier.cpp`, `Makefile`):**
  - **Promoted default ON (`1`, live):**
    - `D3D12MTL_FUSE_EI_PREPASS=1`: runs hoisted `ei_prepare_batch` inside an already-open compute encoder and scopes `hoist_ei_dispatches()` barriers to compute stages (`T10` with `pCountBuffer`).
    - `D3D12MTL_SKIP_MET_WAITS=1`: skips already-satisfied `[q waitForEvent:ev value:val]` when monotonic `ev.signaledValue >= val` (`m4_queuewait`).
    - `D3D12MTL_FRAG_ONLY_FIX=1`: frontend sets `D3DMTL_BARRIER_VS_TRANS` on non-UAV barriers targeting `Vertex|Object|Mesh` so intra-compute UAV barriers no longer block `Compute -> Render` `MTLStageFragment | MTLStageTile` overlap; sets `late_vs_barrier_ = !frag_only` so `prepare_draw()` mid-pass-syncs any VS/MS/GS/tess SRV/UAV reader (`T9`).
  - **Kept opt-in (`0`):**
    - `D3D12MTL_TBDR_DONTCARE=0` (live): wires `CommandList::DiscardResource` (`D3DMTL_CMD_DISCARD` -> `MTLLoadActionDontCare`) and conservative same-list look-ahead `MTLStoreActionDontCare` (`T11`). Fired `0/0` on E33 (`-rdgtransientallocator=0` + cross-list RDG).
    - `D3D12MTL_CB_BATCH=0` (live): batches consecutive fence-free CBs into one `[q commit:cbs count:N]` (`flush_batched_cbs_locked()` wired into `flush_queue_deferred_locked(q, true)`, `queue_signal`, non-met `queue_wait`, `queue_submit`; tested in `m4_queuewait` with `CB_BATCH=4`). Coalesced `1.0 CB/batch` on E33 due to per-submit signals/waits.
    - `D3D12MTL_NO_SAMPLE_NAN0=0` (env): clears `IRCompatibilityFlagSampleNanToZero` under a separate `"|nonan0"` shader cache key. Kept opt-in due to small lab gain (`1.02–1.03x`), NaN-propagation risk, and cold-recompiling ~5,462 E33 PSOs stalling `MTLCompilerScheduler` on startup.
- **Real Clair Obscur: Expedition 33 uncontended verification (`QM=6`, `engine_lumen.ini`, `FG=0`, `0 GPU errors`, `0 STALLS`, `thermal 0`, `sav unchanged`, `CP_MTIME_BEFORE==CP_MTIME_AFTER` across all 3 runs):**
  - **Component ablation (`p4_ab_q6`, `WIN=15`):** clean `base1/base2` `35.40 / 35.50 fps` vs `trC1` (`FRAG_ONLY_FIX`) `35.65`, `trC2` (`FUSE_EI_PREPASS`) `35.60`, `trD` (`TBDR_DONTCARE`) `35.40` (`0/0` fires), `trB` (`SKIP_MET_WAITS+CB_BATCH=4`) `35.45` (`waits_skipped=1574/2s`, `cb_batch=1.0 CB/batch`), `all1/all2` `35.50 / 35.60 fps`; `MAE 5.72–8.44/255 < base1 vs base2 9.03/255`.
  - **Interleaved ABAB (`p4_confirm_q6`, `WIN=25`):** `base` clean mean `35.487` (`35.500 / 35.475`) vs `FUSE_EI_PREPASS` solo `35.490` (`+0.003`) vs `win` (`FUSE_EI_PREPASS+SKIP_MET_WAITS+FRAG_ONLY_FIX`) `35.587` (`35.600 / 35.575`, `+0.100 fps` in both pairs; `MAE 7.85–8.87` vs control `8.47`).
  - **Clean-boot shipped check (`p4_final_q6`, `WIN=20`, booted directly with promoted defaults through 120 fps menu + gameplay):** `warm` `35.54 fps` (`med 35.60`), `p3_base1/2` `35.67 / 35.65` vs `ship1/2` `35.67 / 35.40` (`MAE 6.80–7.41` vs control `7.46`). `PASS_PROFILE` across all 3 runs exposed a ~2–3 min E33 standing-scene environmental pass cycle (`R Main/Main h:d874017169e1e158` ~3.15 ms toggling `~27.4 ms` vs `~28.2 ms`).
  - **3-run honest summary:** grand mean `35.53 -> 35.56 fps` (**`+0.03 fps`**, statistically flat because E33 QM=6 is 98% ALU/Lumen-bound after Phase 3's `+1.10 fps` gain), while cleanly eliminating **`~280–360` compute encoders/2s (`-4..5` enc/frame)** via `FUSE_EI_PREPASS`, **`~1,540` redundant Metal `waitForEvent:` calls/2s (`-22` waits/frame)** via `SKIP_MET_WAITS`, and UAV `frag_only` pollution (`2–9/2s`) with `0` GPU errors and 100% `MTL_DEBUG_LAYER=1 make test` pass.

### Fix: Cyberpunk 2077 64×64 Tile Checkerboard Tearing on Fast Camera Spins (`D3D12MTL_EI_DIRECT` Draw-Only, 2026-12-08)
- **Symptom:** Fast horizontal camera spins in Cyberpunk 2077 (`1728×1117` DLAA, FG Off) produced severe `64×64` pixel tile checkerboard tearing mixing two camera frames across the 3D scene while leaving the 2D HUD clean (`0` GPU errors).
- **Controlled live bisection:**
  - `cp_spin_diag`: Reproduced equally with `D3D12MTL_MFX_SR=0` (raw MetalFX) and `D3D12MTL_STAGE_BARRIERS=0`, ruling out DXM-SR (`V4`/`V4.1`) and `STAGE_BARRIERS`.
  - `cp_spin_bisect2` / `cp_spin_bisect3` / `cp_spin_bisect4` (continuous `mouse:9000:0:300` fast spin at identical camera angle, verified by inter-frame MAD `27–39`): Turning off all 6 barrier/sync flags (`STAGE_BARRIERS`, `CMP_BARRIER_SCOPE`, `LATE_VERTEX`, `SKIP_MET_WAITS`, `PASS_BARRIER_KEEP`, `FRAG_ONLY_FIX`) still tore heavily (`r64/non = 8.27`), whereas single-flag `D3D12MTL_EI_DIRECT=0` alone eliminated 100% of tearing (`0/16` tears across `f1_no_ei_direct`, `f8_no_ei_all`, `s2`, `s3`, `s4`, `p2`, `p8` vs `16/21` tears across every other single-flag toggle).
  - `cp_spin_ei_diag` (`D3D12MTL_LOG_EI=1`: 219 unique EIs, all `max_count=1, has_count=0, patches=0`: 130 draws + 89 dispatches): Direct draws only (`0/3` tears, `r64/non = 1.08–1.21`, ~99% of baseline frame count) and direct + in-encoder barriers (`0/3`, `r64/non = 0.98–1.16`) were completely clean, while direct indirect dispatches alone tore heavily (`r64/non = 7.78, 3.21`).
- **Fix (`src/backend/backend.mm`):** Restricted `can_ei_direct()` to indirect draws (`if (c->kind == D3DMTL_EI_DISPATCH) return false;`), keeping `D3D12MTL_EI_DIRECT=1` for all unpatched indirect draws (preserving the full E33 Nanite encoder/GPU win and `late_vertex` chaining) while routing indirect compute dispatches through the in-encoder `hoist_ei_dispatches` / `ei_prepare` path (which snapshots `args_va`, orders with in-encoder compute barriers, and clamps out-of-range grids).
- **Verification:** `MTL_DEBUG_LAYER=1 make test` 100% PASS (0 failures), installed to `runtime-d3d12mtl` (`cmp -s` verified), and live Cyberpunk 2077 `cp_spin_fix_verify` on exact shipped defaults (`1728×1117` DLAA, FG Off): **`0/9` tears** across `v41_right` (`r64/non = 0.91, 1.07, 1.16`, `mad = 30.1/28.4`), `v41_left` (`0.89, 0.94, 1.06`, `mad = 39.0/32.7`), and `raw_right` (`0.95, 0.95, 1.33`, `mad = 30.7/28.9`), `0` GPU errors.

### Fix: Elden Ring Freeze — `DXMsync v3.3` + `wineserver` `SIGUSR1` AB-BA Deadlock (`0021-dxmsync-block-signals-under-locks.patch`, 2026-12-08)
- **Symptom:** Elden Ring (`1245620.log`, `presents 1610/1610`, all Metal queues idle and `0` GPU errors) froze permanently after `STALL: no present for 6.1 s`; `wineserver` stopped answering all RPCs (`calls 0`), blocking the game's main thread (`NtUserShowCursor -> wine_server_call`) and `winedevice.exe` (`sync_cs` 60 s timeout).
- **Root cause (confirmed via live `sample` on hung `wineserver` + `STALL` dump):**
  - Client thread `wine_xinput_hid_update` inside `dxm_wait_objects` acquired a shared-memory `DXMsync` lock (`dxm_lock_obj`/`dxm_lock_set`) without masking `SIGUSR1`.
  - While holding that lock, Wine delivered `SIGUSR1` (`usr1_handler -> wait_suspend -> server_select -> server_call_unlocked -> read`), suspending the thread and waiting for `wineserver`.
  - Concurrently, `wineserver` entered `req_select -> thread_dequeue_apc -> fsync_reset_event -> dxm_lock_obj` (`dxmsync_shm.h:689`) on the same object and waited forever (`__ulock_wait2` + `kill(pid, 0)`) for the suspended thread to release the lock.
- **Fix (`patches/wine-engine/0021-dxmsync-block-signals-under-locks.patch`):** Masked `server_block_set` (`pthread_sigmask(SIG_BLOCK, &server_block_set, &sigset)`) across all 10 client-side `DXMsync` lock sections in `dlls/ntdll/unix/fsync.c` (`dxm_cli_lock_obj`/`dxm_cli_unlock_obj`, `dxm_cli_lock_set`/`dxm_cli_unlock_set`, WaitAll spin `dxm_trylock_obj`, and `dxm_register_fwd`) and restored `sigset` immediately on every unlock/exit path. Lock-free fast paths (optimistic reads, CAS signaling, direct-futex sleeps) remain untouched (0 hot-path overhead).
- **Verification:** `tools/build_wine_patches.sh --check` PASS (`39/39` patches apply cleanly), rebuilt/signed/installed `ntdll.so` into `runtime-d3d12mtl`, added `test_suspend_deadlock_stress` (2,400 `SuspendThread`/`ResumeThread` + `QueueUserAPC` + `WFMO` + `wineserver` cycles) to `tools/test_wine_sync.sh` — all 4 suites (`DXMsync` + `SIGKILL` + `p2` + `fsync` fallback) 100% PASS (`0` failures, 30 s).

### GPTK 4.0 / Mullion v0.5 / 10-Pillar Core Upgrade Sweep (2026-12-09)
Implemented Waves `P0`, `P1.1–P1.3`, `P1.5–P1.7`, `P2.8`, and Wine patches `0022`–`0023` from `docs/PLAN-GPTK4-MULLION.md` (`0 sudo`, `0 Apple Developer ID`, keeping `bin/wine` & `server/protocol.def` untouched):
- **Wave P0 (`da2ec45`):** Per-`FgCapState` mutex/buffer for `fg_cap_write_burst`, 2048-entry FIFO caps on `GsCollapseEntry`/`CmPeek`, and Linux Engine bridge ABI 35 (`guest.c`/`host.mm` + `as`/`ms` Mesh PSO translation).
- **Wave P1.7 Mullion Hardware-Verified Safety & Bandwidth (`7d9b9ce`):**
  - `MUL-01`: Fast `S_FALSE` null-`ppDevice` probe (0 backend calls) + live LUID singleton `Device`.
  - `MUL-02`: NGX `PathListInfo` + `has_feature_library` gating RR (`nvngx_dlssd.dll`) and DLSS-G (`nvngx_dlssg.dll`) when `nvngx_dlss.dll` is present; removed `fopen()` from `nvapi64.dll` `DllMain` and filtered Steam / non-NVIDIA processes in `NvAPI_Initialize`.
  - `MUL-03`: Confirmed macOS 27.3 Metal compiler bug on M1 Pro (`D3D12MTL_FIX_CONST_DIV=0` produced `0xfffffffe / 3 = 0x55555555`); `dxil_fix_const_div` double-`Bfrev` rewrite in `dxil_patch.cpp` brought `m4_constdiv` to `0/4096` errors (`0x55555554`).
  - `MUL-04` & `MUL-06`: 1 shared `MTL4Compiler` per `MTLDevice`, `flock`-guarded startup cleanup of `archiveUsage.db >= 768 KB` & stale `gpuarchiver-*` (`src/common/metal4_safety.h`), `dxmt_m4_new_timestamp_heap` clamped `<= 4096`, decoupled `residency_stage_lock`/`residency_commit_lock` + `1 Hz` `QOS_CLASS_UTILITY` Residency Heartbeat + `DISPATCH_SOURCE_TYPE_MEMORYPRESSURE`.
  - `MUL-05`: Removed `D3DMTL_TEX_USAGE_PIXEL_FORMAT_VIEW` on non-UAV typed Linear↔sRGB textures (`objects.cpp`, escape hatch `D3D12MTL_FORCE_SRGB_FORMAT_VIEW=1`), restoring `2.17×` read / `1.41×` write lossless compression.
- **Wave P1.1–P1.3 (`e7a0774`):** Persistent per-game/GPU/OS `.mtlar` `MTL4Archive` + `MTL4PipelineDataSetSerializer` (`CaptureBinaries`) across all 6 D3D12 PSO creation sites with async background flush; ARM64X `d3d12core.dll` Agility SDK `619` using real executable C thunks + `ID3D12SDKConfiguration1` + `ID3D12DeviceFactory`; MSC 4.0.3 compiler flags (`IgnoreDebugInformation`, `ValidationFlags(None)` outside debug, `IntRTMask`, `SampleMask`, opt-in `FP64Emulation`/`DisableNanInfOptimization`), `Apple10` clamp, `DXBC_MINPREC` cache key, thread-local `dxbc_to_dxil`, and extended NVAPI Display/HDR/DRS stubs.
- **Wave P1.5 + `ECORE-01` + `UMA-01` (`fbcf8e6`):** PE↔Unix Reflex latency bridge + `HIGH_RESOLUTION` waitable timer `D3D_Sleep`; `post_metal4.mm` scRGB PQ round-trip for `DxmFgRuntime`, live `NSScreen` EDR headroom + scRGB EDR, zero-CPU-stall FG & D3D11 3-slot snap ring + GPU `waitForEvent`, EMA FG pacing; 4-fence DLSS RR ring; `unordered_map<tid, pthread_override_t>` dead-TID pruning + background P-core demotion + `D3D12MTL_BG_FPS=15`; `PsoPool` E-core `QOS_CLASS_UTILITY` (`<=4` workers on `<=16 GB`) + blacklist from P-core sweep; reverse MRU chunk/slot reuse + 10s idle & pressure reclamation across D3D12 & D3D11 + `mem_lib_cache` pressure eviction; async Vulkan pipeline cache flush; real monitor refresh/`GetContainingOutput`/`backingScaleFactor`, `DXM`/`ANR` OSD labels, tearing-safe `mach_wait_until` FPS cap, and Apple M1/M2-only `r.RDG.AsyncCompute=0`.
- **Wave P1.6 Power/HDR/Visual/IME/DX9/Tools (`fa6a03d`):** `IOPMAssertion` display sleep guard, thermal/low-battery/USB-C low-wattage charger drain guard (excluding 80% hold), battery EDR headroom cap (`~1.85×`), `1% Low` & `Thermal/Power` HUD lines; real `SetHDRMetaData` → ITU-R BT.2390 Hermite EETF + `ExtendedLinearDisplayP3` (D3D12 & `post_metal4`); zero-pass TPDF dithering + color grading + LMS Daltonization + 33³ `.cube` 3D LUT; forced `16× AF` & LOD bias (D3D12 & D3D11); `fit`/`fill`/`integer`/`stretch` scale modes + OBS/Moonlight/Sunshine `-dxm-stream-safe`; Carbon TIS auto-ABC IME guard + process-local `ApplePressAndHoldEnabled=NO`; DX9 WineD3D-Vulkan → Metal 4 routing; `tools/cache_gc.py` LRU/OS-build cache GC; and zero-sudo `tools/doctor.py`.
- **Wave P2.8 Mullion P2 (`ba8da4f`):** Real D3D12 GPU timestamps via `MTL4CounterHeap` (`<=4096`, zero-split encoder-end `resolveCounterHeap`, ticks→ns preserving `NOT_WRITTEN=0`); `FB23291220` 4-byte index alignment workaround for odd `R16_UINT` `StartIndexLocation` via indirect `indexStart=1`; submit-start Lazy Zero-on-Read + opt-in `-dxm-lossy-rt` (`apple_family >= 8` only); MetalFX depth/motion bounds validation; `95% WorkingSet` `E_OUTOFMEMORY` cap on `macOS < 27`; and lock-free ARM64 `cntvct_el0` TLS Flight Recorder (`src/common/flight_recorder.h`) dumped in `stall_dump()`. Verified live on M1 Pro with `tests/m4_p2_checks.cpp` (`MUL-09` odd indices + `MUL-12` real GPU timestamps `dt=395292 ns`, `NOT_WRITTEN=0`).
- **Wine Patches `0022` & `0023` (`f07fb6d`):** CoreAudio Bluetooth HFP mic guard, `kRenderQuality_Max` + Mastering SRC + `-0.5 dBFS` soft-knee peak limiter, async GCD hot-plug off HAL thread, and ITU-R BS.775 5.1/7.1→Stereo downmix (`0022`), plus macOS BSD `SO_NET_SERVICE_TYPE` (`VO`/`AV`) socket QoS (`0023`). Verified `41/41` patches clean via `tools/build_wine_patches.sh --check` and `4/4` suites PASS in `tools/test_wine_sync.sh`.

## 2026-12-09: Black Myth: Wukong Bring-Up, Native Metal 4 Optimizations & PSO Malloc Zone Reclamation

### 1. Bring-Up, Stability & Leak Fixes (*Black Myth: Wukong* `2358720`, UE 5.0 + Denuvo + USharp)
- **Wine Patch `0024` (`patches/wine-engine/0024-ntdll-arm64-stack-guard-and-slide.patch`):** On macOS ARM64, XNU places thread 0's 8 MB stack at `USRSTACK64 - slide` with a `56 MB` `PROT_NONE` Stack Guard directly underneath, colliding with `>600 MB` `RELOCS_STRIPPED` fixed-base x64 executables (`b1-Win64-Shipping.exe`, `0x140000000..0x16c3d0000 = 707.8 MB`) and failing with `STATUS_CONFLICTING_ADDRESSES (0xc0000018)`. Patch `0024` trims the `56 MB` Stack Guard down to `64 KB`, re-execs with 4K pages via `POSIX_SPAWN_SETEXEC` for a lower ASLR slide (up to 24 retries) when `WINEPRELOADRESERVE` reaches thread 0's stack, and auto-enables `MallocSpaceEfficient=1` for large `>= 16 MB` PEs above 4 GB (opt-out `WINE_ARM64_TRIM_STACK_GUARD=0`). Total unified Wine patch stack: **42 patches** (`patches/README.md`).
- **Auto `mscoree.dll` CLR Detection (`tools/steam-tool/mods_hw.sh`, `tools/steam-tool/run`):** Added a seek-only PE header/import check (`~0.5 ms` even on `700+ MB` binaries) that keeps `mscoree.dll` enabled (leaving `mshtml=` disabled) when the game PE statically imports `mscoree.dll` or has a CLR header, fixing USharp `STATUS_DLL_NOT_FOUND (0xc0000135)`.
- **Denuvo UE5 Detection & Transient Allocator (`tools/steam-tool/ue_config.sh`):** Added fallback UE5 detection (`D3D12/D3D12Core.dll` or `Saved/Config/Windows/GameUserSettings.ini`) for Denuvo-encrypted binaries that hide `"ArchiveVersionUE5"`, and wrote `r.RDG.TransientAllocator=0` into `Engine.ini` when `D3D12METAL_TRANSIENT != 1` so wrapper launchers (`b1.exe`) dropping CLI args still disable RDG transient aliasing.
- **`D3D12_FEATURE_D3D12_OPTIONS3` (`src/frontend/features.cpp`):** Reported `CopyQueueTimestampQueriesSupported=TRUE` and `CastingFullyTypedFormatSupported=TRUE`.
- **Huge PSO Burst Safety (`src/backend/shader.mm`, `src/backend/backend.mm`, `src/common/metal4_safety.h`):**
  - Raised `PsoPool` pthread stack size to **`8 MB`** (demand-paged) so LLVM/MSC codegen on `~50 KB` UE5 SM 6.6 shaders never overflows macOS's `512 KB` default secondary-thread stack.
  - Split `PsoArchiveState` into a plain serializer-free `MTL4Compiler` (`d->compiler`, immune to Apple's `10 MB` `gpuarchiver` LMDB limit) plus a capped `archive_compiler` / `serializer` (`D3D12MTL_PSO_ARCHIVE_MAX`) that falls back cleanly to `d->compiler` and frees `gpuarchiver` state when full or on LMDB commit errors.
  - Extended `tessera_cleanup_metal_archive_usage_db_once()` (`metal4_safety.h`) to clean orphaned `com.apple.gpuarchiver/gpuarchiver-*` temp directories older than `60 s` under `LOCK_EX`.
- **Resource Leak & HUD Fixes (`src/backend/resources.mm`, `src/backend/hud.mm`):**
  - `resource_destroy()` now buries the `15–67 MB` `MTLBuffer` backing buffer (`a64_buf`) alongside destroyed `RG32Uint` `a64` textures (removing both from `MTLResidencySet` in `reap_graves()`) and erases destroyed `MTLHeap`s from `heap_pads`.
  - Compacted HUD shader task label to `"%u tasks"` when `pso_in_flight() >= 10000`.

### 2. Universal Metal 4 Optimizations (Waves 1–5) & Wukong Native Low Verification
- **Deferred & Batched `ResolveQueryData` (`include/d3d12mtl_abi.h`, `src/frontend/cmdlist.cpp`, `src/backend/backend.mm`):** Added `resolve_queries_batch` MSL kernel + `D3DMTL_BARRIER_BUFFER = 16u` barrier flag so texture-only barriers do not prematurely flush `rq_pending_`; coalesced post-batch barrier, fixed missing `cmp_synced_queue_ = true`, and preserved `pclears_` across `WRITE_IMMEDIATE` and deferred `RESOLVE_QUERIES`.
- **Promoted Universal Defaults (`src/backend/dxil_patch.cpp`, `src/backend/shader.mm`, `src/backend/backend.mm`):**
  - Promoted `D3D12MTL_A64_FBF=1`, `D3D12MTL_A64_V2=1`, and `D3D12MTL_VSM_EARLYZ=1` to default ON (`=0` opt-out) and broadened `analyze_hsr_safe()` for UE 5.0 IR (`add i64`, `shl nuw nsw`, `fmin`/`fmax`).
  - Promoted `D3D12MTL_RO_NOBOUNDS=1` default **strictly for read-only Fragment shaders (`IRShaderStageFragment` with zero UAVs)** (`no_bounds_for()`; `=2` all read-only stages, `=0` off) — keeps `m4_vsmraster` UE5 VSM vertex-shader OOB zero-reads exact.
  - Promoted `D3D12MTL_NO_SAMPLE_NAN0=1` (`=0` off) and `D3D12MTL_CLEAR_UAV_CS=2`.
  - Cached hot `live_value()` switches in `Replayer`, deduplicated `SET_COMPUTE_PSO` / `SET_ROOT_ARGS` / `SET_COMPUTE_ROOT_ARGS`, added a `4 ms` `open_t0` flush cap on `OpenBatch`, and compiled `kEiPrepareSource` once per `queue_create`.
- **Live Warm-Cache Verification (*Black Myth: Wukong*, M1 Pro, `1728×1117` Native Low, No FG, Keeper's Shrine, `0` GPU errors, clean visuals, `vmmap`/screenshot strictly post-window):**
  - Steady FPS: `17.50 → 17.70 fps` (`17.7–18.3 fps`); 1% Low: `15 fps (67.3 ms) → 16 fps (64.2 ms)`; 50 s mean frame time: **`129.32 → 84.30 ms` (`-34.8%`)**.
  - Sub-pass GPU (`pass profile`): `HWRasterizePS` **`1.34 → 0.94 ms` (`-30%`)**, `VSMProjection` **`1.25 → 1.03 ms` (`-18%`)**, `ReflectionEnvironmentSkyLighting` **`1.12 → 0.95 ms` (`-15%`)**, `h:ae2a3c2da452dd53` `4.05 → 3.61 ms`.
  - CPU & Memory: `CPU in submits` **`10.92 → 5.07 ms/f` (`-53.6%`)**, `cpu replay` `316.6 → 283.4 ms` (`-10.5%`), `residency commits` `5.1 → 3.4 ms`, `throttle waits` `39.9 → 0.0 ms`, HUD `App Memory` `17.67 → 16.70 GB` (`-970 MB`), `Physical footprint` `16.1 → 15.6 GB`, `allocators` `363 → 276 MB`.

### 3. Dedicated PSO Malloc Zone, In-Flight DXIL Interning & UMA Reclamation (`shader.mm`, `backend.mm`, `backend.hpp`, `present.mm`)
- **Problem (`after_final_clean_vmmap_T50.txt`):** `DefaultMallocZone` held **`2.3 GB`** (`552.8 MB` live allocated + **`1.7 GB` / 77% dead fragmentation**, `1,991,364` allocations, `Malloc Small 2.2 GB`) because `65,237` queued async PSO job bytecode copies interleaved with permanent `Pipeline`/`AsyncPso`/`MTL*PipelineState` objects, pinning slabs against `malloc_zone_pressure_relief(nullptr, 0)`.
- **Fix (zero queue capping / zero compilation throttling):**
  - Created dedicated `malloc_zone_t` **`d3d12mtl.pso_jobs`** (`pso_job_zone()` + `PsoZoneAllocator<T>`) for `Job` wrappers (`std::allocate_shared`), `elems`, `PsoPool::jobs_`, `ShaderInternMap`, and `SharedShaderBlob` buffers, leaving permanent objects cleanly separated in `DefaultMallocZone`.
  - Added lock-light in-flight DXIL bytecode deduplication (`SharedShaderBlob` + `intern_shader_blob()`, 8-byte chunked FNV-1a + exact `memcmp`, `weak_ptr` table auto-erasing expired entries).
  - Added `reclaim_pso_memory(bool drained)`: shrinks empty intern map & `PsoPool::jobs_`, calls `evict_mem_lib_cache_pressure()` after large bursts (`peak >= 512`), and dispatches `QOS_CLASS_UTILITY` `malloc_zone_pressure_relief(pso_job_zone(), 0)` + `malloc_zone_pressure_relief(nullptr, 0)` (0 ms game-thread latency) on burst drain (`peak >= 64`), every `4096` completed PSOs, every `20 s` (`present.mm`), and under macOS memory pressure (`backend.mm`).
  - Lowered default `allocator_pool_cap()` (`D3D12MTL_ALLOC_POOL_MB`) to **`128 MB`** on `<= 16 GB` UMA Macs (`256 MB` on `> 16 GB`) and trimmed live queues' idle chunks/allocators (`stale = 2.0 s` under `pressure >= 1`) in `Device::start_residency_heartbeat()`.
- **Verification:** `MTL_DEBUG_LAYER=1 make test` + `m4_constdiv` + `m4_vk_test` + `m4_asyncpso` **100% PASS (0 failures)**; `make -f x64.mk install` + 4/4 x64 Wine smoke tests (`m1c_window`, `m3_formats`, `m4_nvapi`, `m4_ngx`) **PASS**; `python3 tools/doctor.py` **11/11 OK**. Live Wukong startup burst (`2358720.log`): `PSO burst drained (peak 33117 in-flight; shader intern 41579 hits / 39082 unique)` (`>51.5%` queued bytecode copies eliminated), Main Menu `allocators 14 (131 MB, 9 dropped)`, `process footprint 9058 MB`, `76 fps`, `0` errors (in-game `after_gc_clean` `vmmap` comparison pending unlocked display).

## 2026-12-10: DXM-SR V7.2-Pure (`D3D12MTL_MFX_NEXT=4` Default) — TSR-Conf First + 36×36 RF Neural SharpNet

- **Architecture (`src/backend/metalfx.mm`, `src/backend/metalfx_cnn.inc`, `src/backend/metalfx_v53_weights.inc`):**
  - Replaces `MTL4FXTemporalScaler` + `V4.1` on non-DLAA upscaling (`D3D12MTL_MFX_NEXT=4`, default; live-toggleable back to `3 = MetalFX + V4.1`, `2 = V4 Exact`, `1 = MS2L-C8`, `0 = legacy v5/v4`). At 1:1 native DLAA (`in == out`), MetalFX Temporal AA remains active.
  - **2,048 FP16 parameters (`4.00 KB` total)** across 6 Metal 4 compute dispatches in one encoder (zero `MTL4FXTemporalScaler` dispatch):
    1. `dxm_v5_lr_prepass` (`LR`, `0.091 ms`): 3×3 nearest-depth MV dilation (supports both DRS input-res and Unreal display-res MVs), disocclusion detection via `R32Float` ping-pong depth copy (`curr_depth`), strict 2×2 checkerboard Bayer de-dither, and 5-tap Karis variance bounds.
    2. `dxm_v5_tsr_splat` (`1× HR`, `0.443 ms`): UE5-TSR-style confidence-tracked sub-pixel splatting storing running sample confidence in `v53_hist[0..1]` (`RGBA16Float`, `.a = conf`), soft-clamped point sample (`±0.16`), reactive bokeh attenuation, and pure Catmull-Rom fallback on frame 0 / disocclusions.
    3. `dxm_v5_s2_blk1` + `dxm_v5_s2_blk2` + `dxm_v5_s2_blk3` (`1/2×`, `1.041 ms` total): 12→16ch recurrent context trunk with dilated depthwise blocks `d=1`, `d=2`, and `d=4` (`36×36` full-res receptive field, 0-byte TG mem on `blk3`) + scale-conditioned FiLM → `ps_dy`, `ps_ch`, `curr_h`.
    4. `dxm_v5_fullres` (`1× HR`, `0.856 ms`, single-barrier `6.29 KB` TG mem, `MaxTG=832`, zero tile seams): 4-input `(y_acc, conf, y_diff, dy_ps)` → 8ch dual-scale (`d=1`/`d=2`) residual reconstruction + anti-noise `hp_gain` RCAS on pure `y_acc` + jaggy-only 4-direction AA + depth-edge-aware halo clamp.
- **M1 Pro Metal 4 GPU Benchmark (`experiment/v5_sr/build/v5_gpu_bench --iters 60`):**
  - Ultra Performance `3.0×` (`576×372 → 1728×1117`): **`2.489 ms`** vs `MetalFX + V4.1` `2.909 ms` (**`1.17×` faster**).
  - Performance `2.0×` (`864×559 → 1728×1117`): **`2.738 ms`** vs `MetalFX + V4.1` `3.868 ms` (**`1.41×` faster**).
- **Held-Out Real-GPU `val_3x` Evaluation (`24` strictly held-out `3.0×` sequences, trained `6,000` steps × `accum 2` on `786` zero-leakage sequences):**
  - **All 24 clips:** `SSIM 0.8665` (vs Raw MetalFX `0.7566`, Shipped V4.1 `0.7498`), `PSNR 29.02 dB` (`+2.23 dB` vs V4.1), `ROI 24.15 dB` (`+2.17 dB`), `Sharp 0.815`, `Halo 2.13%` (vs V4.1 `4.34%`), `WShim 3.36` (vs `4.21`).
  - **Realistic motion (`mv95 < 100 px`, 19 clips):** `SSIM 0.8860`, `PSNR 29.33 dB`, `ROI 24.45 dB`, `Sharp 0.861`, `Halo 2.08%`, `WShim 3.04`.
  - **By category:** `distant` `SSIM 0.8905 / Sharp 0.886`, `native_distant` `SSIM 0.8759 / Sharp 0.922 / Halo 1.62%`, `dither` (Bayer 2×2) `SSIM 0.8822 / PSNR 29.36 dB / Halo 2.52%` (`+0.293 SSIM` and `+7.32 dB` vs V4.1; `seq_00017` CP2077 `SSIM 0.9407`, `0.01%` 1-px spikes), `fast` `SSIM 0.8502 / PSNR 29.37 dB / Halo 1.86%`.
  - **Artifact & parity verification:** `seq_00004` 2×2 checkerboard delta `0.000136`; MLX↔Metal 4 trained-weights parity `Hybrid=PASS`, `PureNeural=PASS` (`hist_rgb=0.00088`, `rgb_out=0.00115`).
- **Validation:** `make -j4` (0 warnings in `metalfx.mm`), `MTL_DEBUG_LAYER=1 make test` **100% PASS**, `MTL_DEBUG_LAYER=1` runtime 6-kernel Metal 4 smoke test with `Depth32Float_Stencil8` + `RG11B10Float` + display-res `RG16Float` MVs **100% PASS** (0 validation errors).

## 2026-12-11: Batman: Arkham Knight (208650, D3D11 -> Metal 4) — Idle-System Max + GameWorks Benchmark

- **Test Setup:** Apple M1 Pro (16 GB), macOS 27.3, `d3d11-d3d10` Metal 4 (`TESSERA_D3D11_METAL4=1`, `D3D12METAL_CAPTURE=0`), built-in `BMAK_Benchmark_Start` benchmark at **`1728×1117` Fullscreen**, `V-Sync: Off`, `Max-FPS: 90.0`, **Max Settings** (`Level of Detail: High`, `Shadow Quality: High`, `Texture Resolution: High`, `Texture-Filtering: 16xAnisotropic`, `Anti-Aliasing / Motion-Blur / Chromatic-Aberration / Film-Grain: On`), NVIDIA GameWorks `Interactive Smoke/Fog: Off`, `Interactive Paper Debris: Off`, **`Enhanced Rain: On`**, **`Enhanced Light Shafts: On`**.
- **Verified Results (`benchmark.log` + `208650.log`):**
  - **FPS:** **`Min = 35.71`**, **`Avg = 57.11`**, **`Max = 90.43`** (hitting the 90 FPS cap) — **`+32.2%` Avg / `+58.4%` Min** vs earlier busy-system Metal 4 run (`final_m4`: `Avg 43.20 / Min 22.54 / Max 74.75`) and vs Metal 3 (`final_m3`: `Avg 42.59 / Min 18.69 / Max 69.66`).
  - **Frame Pacing (90 s DXGI window, `5,010` frames):** `median 17.0 ms` (`14.5 ms` first 30 s), `95% 30.0 ms`, `99% 33.5 ms` (down `-45.1%` vs `61.0 ms`), `worst 399.1 ms`, only **`13` frames >50 ms** (down `-84.3%` vs `83`).
  - **GPU / Shader Cache / Memory:** `0` shaders compiled (`2,353` from warm shader cache, `2,743` pipelines, only `110.2 ms` total pipeline wait), `0.00 ms` GPU waits, `2.03–4.03 ms` CPU encoding/frame, peak GPU `19.40 ms/frame` (`93–95%` GPU busy), peak process memory `7,478 MB` (`2,182 MB` graphics), `thermal = 0`, **`0` GPU errors**.
  - Original configs (`UseVsync=True` in `BmSystemSettings.ini`, `GFXSettings.BatmanArkhamKnight.xml`, and `"CaptureDisplaysForFullscreen"="y"` in `user.reg`) were restored cleanly after shutdown (`0` lingering processes).

## 2026-12-11: Preset-Routed Clean-Room FP16 `DLSS 4` & `FSR 4.1.2` Tier Super-Resolution (`D3D12MTL_SR_TIER=1`)

- **Routing Policy (`include/d3d12mtl_abi.h`, `src/ngx_metalfx/nvngx.cpp`, `src/backend/metalfx.mm`, `src/backend/dxm_sr_tier.{hpp,mm}`, `src/backend/hud.mm`):**
  - **`Native / DLAA` (`1.00×`), `Ultra Quality` (`0.77×`), `Quality` (`0.67×`), `Balanced` (`0.58×`)** (`D3DMTL_MFX_PRESET_DLSS4` or `scale >= 0.54`): routed to **`DLSS 4`** (`dxm_tier_dlss4_vit_sram` `8×8` Partitioned-Window Multi-Head Self-Attention ViT on `simdgroup_half8x8` + `dxm_tier_dlss4_lut12_recon` 12-Tap Analytical Elliptical Gaussian `[8][16][16][16][8]` `512 KB` FP16 LUT).
  - **`Performance` (`0.50×`), `Ultra Performance` (`0.33×`)** (`D3DMTL_MFX_PRESET_FSR412` or `scale < 0.54`): routed to **`FSR 4.1.2`** (`dxm_tier_fsr412_bot_sram` `20 KB` Threadgroup-SRAM-Fused Perceptual Recurrent Hourglass + `dxm_tier_fsr412_lanczos2_recon` Zero-Crossing Clamped Lanczos-2 + `YCoCg` Chroma Lock).
  - Metal Performance HUD (`hud_note_upscale`) dynamically reports `"DLSS 4"` (`tier_id = 1`) or `"FSR 4.1.2"` (`tier_id = 2`); `D3D12MTL_SR_TIER=0` falls back to legacy MetalFX / `DXM-SR`, and `D3D12MTL_SR_TIER=2` / `=3` forces `DLSS 4` or `FSR 4.1.2` across all presets.
- **Verification:** `MTL_DEBUG_LAYER=1 ./build/m4_sr_tier` (`Native 67.96 dB`, `Ultra Quality 48.30 dB`, `Quality 46.72 dB`, `Balanced 45.20 dB`, `Performance 44.63 dB`, `Ultra Performance 41.89 dB`, `0` nonfinite), `MTL_DEBUG_LAYER=1 make test` **100% PASS**, and `make -f x64.mk install` + `m4_ngx.exe` **PASS**.

## 2026-12-11 (evening): DXM-SR V4.2 TNR (`D3D12MTL_MFX_NEXT=3` Default) — Pan Anti-Shimmer, Auto Bayer 2×2 De-Dither & Bounded RCAS

- **Default Switch & Routing (`src/backend/metalfx.mm`, `src/backend/metalfx_cnn.inc`):**
  - Switched default `D3D12MTL_MFX_NEXT` back to **`3`** (`MTL4FXTemporalScaler` + `DXM-SR V4.2 TNR`) for rock-solid temporal stability and zero falling-leaf ghosting in real games (keeping `-dxm-sr-next=4` `V7.2-Pure`, `-dxm-sr-next=5` `V10.4b`, and `D3D12MTL_SR_TIER=1..3` as opt-in paths; HUD label remains `DXM-SR`).
  - **Every-Frame Context (30 Hz Flicker Fix):** disabled `DeepReuse 1:2` by default so `dxm_sr_v2_context` (`~0.072 ms`) runs every frame, eliminating odd/even context shimmer and frametime sawtooth during camera pans (`D3D12MTL_SR_V2_DR=1` opt-in).
  - **All-Preset Camera-Pan Anti-Shimmer (`dxm_sr_v2_tnr`):**
    - Broadened `hi_scale` from `smoothstep(0.42, 0.90)` to `smoothstep(0.10, 0.55)` so motion anti-shimmer covers **Quality, Balanced, Performance, and Ultra Performance** (off on 1:1 Native AA).
    - Added dynamic pre-exposure compensation (`float hist_exp_ratio = clamp(cur / prev, 0.125, 8.0)` in the `pad0` slot of 48 B `DxmSrV2Params`, tracked via `v2_last_pre_exposure`) + `!isfinite(mv)` guard so UE5 dynamic `PreExposure` pans no longer trigger false `disocc` resets.
    - Attenuated `dv_raw` / `dv_rcas` sharpening via `pan_damp` during camera pans and on unconverged/newly-revealed pixels (`!in_bounds` or low `w_t`), boosted 4-direction edge-aligned AA (`yt`), and raised `em_lo/em_hi` (`0.68..0.96`) + `spec_protect` (`0.70..0.98`) so sunlit outdoor foliage retains temporal stability.
  - **Ported `V10` Upgrades into `V4.2`:**
    - **Decoupled YCoCg Chroma Lock:** boosted chroma history weight (`1.15×` luma `w_t`, clamped `<= 0.88`) to damp dark-area GI chroma noise without softening luma.
    - **Zero-Bandwidth 5-Tap Bounded RCAS:** reuses `y_tile` already in SRAM (`0` extra texture reads), contrast-attenuated (`1 / (1 + 4 * cross_range)`), automatically gated off during camera pan (`1 - pan_damp`), and hard-clamped to `[mn - e, mx + e]`.
    - **Render-Res Auto Bayer `2×2` De-Dither Pre-Pass (`dxm_sr_v2_pre_dedither`, `D3D12MTL_SR_DEDITH=1` default, upscale `< 1:1` only):** runs before `MTL4FXTemporalScaler` with dedicated `pre_fences` → `cur_fence` ordering; detects strict 2D `±1` extremum + `±2` periodic Bayer lattice patterns (even when `reactive == 0`, fixing Cyberpunk 2077 mirror beard/hair polka dots) and reconstructs exact alpha-blend energy via a `[1 2 1; 2 4 2; 1 2 1]/16` tent while non-dither pixels take a bit-exact passthrough.
- **Verification:** `make -j4` (**0 warnings** in `metalfx.mm` / new `metalfx_cnn.inc` code), `MTL_DEBUG_LAYER=1 ./build/m4_sr_tier` (**PASS**, `Native 47.47 dB`, `Ultra Quality 34.92 dB`, `Quality 33.62 dB`, `Balanced 32.77 dB`, `Performance 32.03 dB`, `Ultra Performance 30.23 dB`, `0` nonfinite), `make -f x64.mk install` + `MTL_DEBUG_LAYER=1` `m4_ngx.exe` (**PASS**, `0` failures, `RG11B10Float +Inf` clean).

## 2026-12-11 (night): Apple Low Latency (`DXM-LL`) — Live NVIDIA Reflex (`Off` / `On` / `On + Boost`), FG Queue Depth 1 & Early-Kick OpenBatch

- **PE ↔ Unix Reflex Mode & Sleep Bridge (`include/d3d12mtl_abi.h`, `src/wine/d3d12.def`, `src/frontend/swapchain.cpp`, `src/nvapi/nvapi.cpp`):**
  - Added `D3DMTL_PRESENT_REFLEX_{SET,ON,BOOST,SLEEP}` flags (free bits 2–5 of `d3dmtl_swapchain_present.flags`) and `d3d12mtl_set_reflex_mode` / `d3d12mtl_note_reflex_sleep` exports so toggling **NVIDIA Reflex (`Off` / `On` / `On + Boost`)** in-game controls `DXM-LL` (`0 / 1 / 2`) live 1:1.
  - Non-Reflex DX12 games default automatically to `DXM-LL On (1)` (`D3D12MTL_LOW_LATENCY=0|1|2` or `-dxm-low-latency=off|on|boost` overrides live). If a game calls `SetSleepMode(On)` without per-frame `NvAPI_D3D_Sleep`, the Unix backend automatically falls back to `mach_wait_until` pre-input pacing (`!reflex_sleep_active`).
  - Populated `gpuRenderEndTime`, `gpuActiveRenderTimeUs`, and `gpuFrameTimeUs` in `D3D_SetLatencyMarker(PRESENT_END)` for `NvAPI_D3D_GetLatency`.
- **16-Frame Outlier-Resistant `ReflexPacer` (`src/common/reflex_pacer.hpp`):**
  - Shrunk window `32 → 16` frames and replaced absolute minimum with order-statistic rank (`2nd`-smallest in `On`, `3rd`-smallest in `Boost`) so isolated 1-frame Wine/FEX CPU/JIT spikes never collapse pre-input sleep to `0`, while sustained workload growth still triggers immediate `low_hold_backoff`.
  - Tightened Present cushions to **`600 µs`** (`On`, backoff `< 200 µs`) and **`300 µs`** (`Boost`, backoff `< 100 µs`) with faster 75% upward ramp.
- **Live-Switchable FG Queue Depth & Boost Real-Frame Release (`src/backend/framegen.mm`, `src/backend/fg_pacer.hpp`):**
  - Replaced fixed-count `dispatch_semaphore_t` with `inflight_mtx` / `inflight_cv` inside `FgPacerShared` so toggling Reflex live switches FG presenter queue depth **`2 ↔ 1`** seamlessly on the next frame (immediately cutting 1 full real frame = `~20–30 ms` of FG queue lag; `D3D12MTL_FG_QUEUE_DEPTH` overrides).
  - Updated `FgPacer::plan_frame_steps(..., low_latency_mode)`: tightened wake margin (`0.45 * vblank`) in `On`/`Boost`, increased backlog drain, and trimmed 1 VBlank on the final **real** frame across `24–60+` real FPS in **Boost** (`raw_step <= 2.5 * vblank`, VRR `0.58×`, cutting `~5–8.3 ms` at 120 Hz).
- **CoreAnimation, Direct Queue & Early-Kick OpenBatch (`src/backend/present.mm`, `src/backend/pacing.mm`, `src/backend/backend.mm`):**
  - Non-FG under `DXM-LL >= 1`: disables speculative `presentAfterMinimumDuration` holds (retaining explicit `D3D12MTL_FPS_LIMIT`) and dynamically trims `CAMetalLayer.maximumDrawableCount` **`3 → 2`** (auto-expanding back to `3` when FG starts).
  - **Boost (`ll_mode >= 2`):** honors game VSync OFF (`displaySyncEnabled = NO`, `D3D12MTL_LL_BOOST_NOSYNC=1`), submits non-FG presents directly on `q->mtl` (bypassing the `S->pq` cross-queue `MTLSharedEvent` hop with safe live transition), pins Present thread to `QOS_CLASS_USER_INTERACTIVE`, and activates **Early-Kick OpenBatch** (`D3D12MTL_LL_EARLY_KICK=1`: `1.0 ms` / `4` submits / `20` encoders / `500` draws vs `4.0 ms` / `16` / `64` / `1400`; `0.5 ms` fence-poll flush in `event_value`).
- **Real Hardware Latency Telemetry & HUD (`src/backend/pacing.mm`, `src/backend/hud.mm`, `tools/steam-tool/run`):**
  - Attaches `MTLDrawable.presentedTime` handlers on real frames (both non-FG and FG) to compute true Input-to-Scanout and Present-to-Scanout latency EMA (`ll_total_ms`, `ll_scanout_ms`) and display **`DXM-LL: On / Boost XX ms`** on the Metal Performance HUD.
- **Verification:** `make -j4` (**0 new warnings**), `./build/m4_fg_pacer` (**13/13** pacing suites + `AppleLowLatency_DXM_LL_v2` PASS: `On 5067 µs`, `FEX 1-frame spike 5067 µs`, `Boost 5367 µs`, `FgBoost35 avg_real_step 2.75 ms` vs `On 7.75 ms`), `MTL_DEBUG_LAYER=1 ./build/m4_sr_tier` (**PASS**), and `make -f x64.mk install` + `MTL_DEBUG_LAYER=1` on `m4_nvapi.exe`, `m4_ngx.exe`, and `m1c_window.exe` (both default and `D3D12MTL_LOW_LATENCY=2` Boost + Early-Kick) **100% PASS (0 failures, 0 Metal Validation errors)**.

## 2026-12-12: Expedition 33 — `O(1)` `Resource::views_` Long-Session FPS Collapse Fix, Lossless `RT_REMAP` / `OpenBatch` & Default Nanite SW Atomic64 (`D3D12MTL_A64_SW_XCHG=1`)

### 1. Critical Long-Session FPS Collapse Fix (`src/frontend/frontend.hpp`, `src/frontend/objects.cpp`)
- **Symptom (`s12_lossless_q6.log`, M1 Pro, `1728×1117`, `r.Nanite=1`, `r.Shadow.Virtual.Enable=1`, FSR4 QM=6, Low):** During a 3-minute continuous gameplay run, FPS degraded monotonically from **`29.1 fps` (`34.3 ms`, `98%` GPU busy, `0.8 ms/f` GPU idle)** down to **`11.0 fps` (`91.0 ms`, `40%` GPU busy, `53.4 ms/f` GPU idle waiting on CPU)** while backend replay remained `< 0.7 ms/f` and GPU work stayed flat at `~34–36 ms/f`.
- **Root Cause:** UE5 allocates `~225` unique typed buffer views per frame at shifting `(FirstElement, NumElements)` offsets inside persistent ring/transient buffers (`views made` grew `137k → 663k` in 3 min, never freed until `Resource::~Resource()`). `Resource::typed_view()`, `Resource::view_id()`, and `Resource::view_handle()` searched `std::vector<View> views_` linearly (`for (auto &v : views_) if (!memcmp(...))`) under `views_lock_`. Past `~180k` views, scanning `~32 MB` per lookup × hundreds of lookups/frame grew linearly (`~0.135 ms / 1k views`) to `~80 ms/frame` of pure CPU stall.
- **Fix:** Added splitmix64-hashed `O(1)` index maps (`views_map_` for any pooled/object/typed view, `views_obj_map_` strictly for `need_object == true` views) alongside `views_` (preserving exact release order in `~Resource()` with zero aliasing/eviction risk).
- **Verified Before vs After (`s12_lossless_q6` → `s12_lossless_q6_v2`, `0` GPU errors, `0` stalls):**
  - Past `658k` views (~3 min): FPS stayed **flat at `27.0 fps`** (vs `11.0 fps` before — **`2.45×` recovery**), `gpu idle` dropped **`53.4 → 0.6 ms/f` (`-98.9%`)**, keeping GPU at **`~98.4%` busy**.
  - Native verification: `MTL_DEBUG_LAYER=1` `m3_formats`, `m4_nanite_batch`, `m4_rt_remap` **100% PASS**.

### 2. Lossless Metal 4 `OpenBatch` (Nanite Unblock) & `setColorAttachmentMap:` (`D3D12MTL_RT_REMAP=1`)
- **Implementation (`backend.hpp`, `shader.mm`, `backend.mm`, `tests/m4_nanite_batch.cpp`, `tests/m4_rt_remap.cpp`):**
  - Unblocked `OpenBatch` & `CB_BATCH` when `nanite_mgr() != 0` by routing deferred `batched_signals` through per-queue `NaniteSignalPriv` / `emit_nanite_signals_locked()` with safe `queue_destroy()` drain (`m4_nanite_batch` T1–T4 PASS under `MTL_DEBUG_LAYER=1`).
  - Enabled Metal 4 `MTL4LogicalToPhysicalColorAttachmentMappingStateInherited` + `pass.supportColorAttachmentMapping = YES` (`D3D12MTL_RT_REMAP=1`, default on) to merge consecutive render passes targeting subsets/permutations of the same physical attachments, plus cross-list `discarded_` & multi-list `will_be_overwritten_before_read()` TBDR `DontCare` safety fixes (`m4_rt_remap` T1–T5 PASS under `MTL_DEBUG_LAYER=1`).
- **Live ABAB Verification (`s12_lossless_q6_v2`, `1728×1117`, `r.Nanite=1`, FSR4 QM=6, Low, `0` GPU errors):**
  - Baseline (`OPEN_CB_MERGE=0, CB_BATCH=1, RT_REMAP=0`): **`26.50 fps`** (`base1` `25.98`, `base2` `27.03`; `CPU in submits` `7.4–9.0 ms/f`).
  - Step 1+2 (`OPEN_CB_MERGE=1, CB_BATCH=16, RT_REMAP=1`): **`27.04 fps`** (`s12_1` `27.10`, `s12_2` `26.98`; **`+0.54 fps / +2.0%`**), `CPU in submits` **`6.7–6.8 ms/f` (`-24.5%`)**, `rt_remapped=40–114`/2 s, `gpu idle 0.6 ms/f`.
  - `+ D3D12MTL_TBDR_DONTCARE=1`: **`26.97 fps`** (`tbdr_dc 0/0` on this scene).
- **UE 5.4 Layer 2 Cvars Check (`l2_balanced_q6`):** On the user's current **Low** preset (`sg.*Quality=0`, `33.3%` internal res `~576×373`), all 16 binary-verified Layer 2 Lumen/VSM/VolumetricFog/WPO cvars produced **`26.67 fps`** (`CPU in submits 6.0 ms/f`, `MAE 9.29 / PSNR 23.00 dB` vs within-run foliage/cloud motion `MAE 10.30`) because Low already clamps those passes at or below balanced settings (WPO distance culling cvars + `-dxm-wpo-bias=<N>` remain wired in `tools/steam-tool/ue_config.sh` / `run` for Medium–Epic presets).

### 3. Single-Branch Compute Nanite Atomic64 (`D3D12MTL_A64_SW_XCHG=1`, Default On)
- **Lab & Implementation (`experiment/nanite_lab/nanite_sw_bench.mm`, `src/backend/backend.hpp`, `src/backend/dxil_patch.cpp`, `src/backend/shader.mm`):**
  - Standalone M1 Pro compute benchmark (`30` interleaved runs) showed single-branch `EARLYZ` + `atomicUMax(hi)` + `if (vh > oh) atomicExchange(lo, vl)` (`sw_branch_xchg`) beat `legacy_3atomic` by **`1.14×–1.47×`** (`-1.40 ms` at 1080p 12× mixed) and beat `A64_V2` (`v2_recheck`) across all 1080p regimes (avoiding `v2`'s extra re-read and tie-break branch SIMD divergence on Apple7) with **`0.0000%` error** on 28-bit Reversed-Z depths.
  - Enabled by default for compute shaders (`D3D12MTL_A64_SW_XCHG=1`, `=0` falls back to `A64_V2`, separate MSC + `MTL4Archive` key `" swx"`). Both `SW_XCHG=1` (default) and `SW_XCHG=0` (`A64_V2`) paths + `m4_atomic64ps` + `m4_atomic64hsr` **100% PASS** under `MTL_DEBUG_LAYER=1` (`bad_hi == 0`, `0` Metal Validation errors).
- **Live Verification (`a64_swx_q6`, `1728×1117`, `r.Nanite=1`, FSR4 QM=6, Low, `0` GPU errors, `0` stalls):**
  - `191` `MicropolyRasterize` compute shaders recompiled cleanly under `" swx"` (`11,335` cache hits).
  - Steady FPS: **`27.18 fps`** (`36.78 ms`, peak `27.5 fps` / `36.3 ms`, `CPU in submits 6.50 ms/f`, `gpu idle 0.60 ms/f`, `98.4%` GPU busy; `swx_base 27.03 fps`, `[load]` tail `27.04` vs `25.85 fps` in `s12_lossless_q6_v2`), with identical visual output (`s12_2` vs `swx_s12`: `full MAE 9.83 / PSNR 22.96 dB`, lower-60% `MAE 13.18` vs within-run motion `MAE 15.51`). Modest gain at QM=6 (`~576×373` internal = `10×` fewer pixels than 1080p) scales up at higher internal resolutions.
- **Clean-State Verification:** `Engine.ini` (`0444`), `GameUserSettings.ini`, `SharedGameUserSettings.sav`, and `CaptureDisplaysForFullscreen=y` restored byte-identical to backup after every run; `1091500.log` untouched; `0` lingering Wine/game processes.

## 2026-12-12 (evening): Red Dead Redemption 2 (DX12 & Vulkan) + Phase 2 Global `d3d12mtl` DX12 Core Upgrades

### 1. Red Dead Redemption 2 (`1174180`) — DX12 & Vulkan Fixes + Performance Optimization (Phase 1)
- **DX12 Story Mode `0xc0000005` Crash & Magenta Slide Fixes (`src/frontend/device.cpp`, `objects.cpp`, `cmdlist.cpp`, `src/backend/resources.mm`, `tests/m4_uma_texture.cpp`):**
  - RAGE Engine uses UMA custom CPU-visible textures, `Resource::Map`/`Unmap`, `WriteToSubresource`/`ReadFromSubresource`, and `CommandList::ClearState` during Story Mode streaming and loading slides. Implemented full `GetCustomHeapProperties`, `D3DMTL_STORAGE_SHARED` for CPU-visible textures, direct/blit `D3DMTL_CALL_TEXTURE_{WRITE,READ}_SUBRESOURCE`, staging texture `Map`/`Unmap`, and `CommandList::ClearState` (verified by `m4_uma_texture` under `MTL_DEBUG_LAYER=1` and Wine x86-64).
- **DX12 `pacing.mm` `pace_ema` VBlank Ratchet-Trap Fix (`src/backend/pacing.mm`, `src/backend/present_internal.hpp`):**
  - RDR2 calls `NvAPI_D3D_SetSleepMode(Off)` (`ll_mode = 0`), which previously fed CoreAnimation's own `presentAfterMinimumDuration` hold back into `pace_ema`, ratcheting even a `1.15 ms` menu to `40.0 fps` (`min_dur 17.85 ms`) and `28.8 ms` 3D gameplay to `17.2–23.2 fps` (`48–62%` GPU). Tracking unheld work time (`pace_work_ema = dt - present_hold_s`) and skipping speculative holds when `sync_interval == 0` jumped Main Menu `40.0 → 61.1 fps` (`hold 0.00 ms`) and live 3D Colter cabin (`SRDR30015`, `1280×720`, Ultra textures, VSync Off) **`17.24–23.24 → 36.41–37.84 fps`** (**`+84%`**, GPU `26.59–27.66 ms` at **`100%` GPU**, `HDR10`, `3.68 GB` Metal 4 / `8.18 GB` App, Visual QA **PASS**).
  - Verified **DLSS Quality → MetalFX (`DXM-SR`, `853×480 → 1280×720`, HDR10):** **`37.02–37.26 fps`** (`26.96–27.05 ms` GPU, `3.56 GB` Metal 4 / `7.98 GB` App, Visual QA **PASS**).
- **Vulkan macOS 27.3 AGX Compiler Crash Fix & Zero-Copy HUD (`src/vulkan/vk_layer.mm`):**
  - KosmicKrisp speculatively compiles graphics PSOs with `supportIndirectCommandBuffers = Enabled`; on macOS 27.3 `AGXG13XFamilyCompiler` calls `exit(1)` (`AGX: second-level indirections not handled in EI uniform ABI`). Added `install_agx_icb_guard_once()` (`TESSERA_VK_NO_ICB=1`, default on) returning `nil + NSError` cleanly so KosmicKrisp takes its native non-ICB fallback with `0` crashes.
  - Removed `TESSERA_VK_HUD` from forcing virtual swapchain readbacks and added `pswapchain_map()` + pass-through `tessera_post_hud_tick_simple()`, cutting Vulkan `present` **`42.3–50.7 → 0.20–0.27 ms` (`-99.5%`)** and lifting live 3D Vulkan **`15.67–16.33 → 22.65–23.04 fps`** (peak `23.38`, **`+43%`**, `100%` GPU, SDR, `3.87–3.97 GB` Metal 4 / `10.13 GB` App, Visual QA **PASS**).
- **Shared Background Launcher Helper Throttle & Fast-Boot Fix (`src/post/tessera_post.h`, `post_metal4.mm`, `winemetal_unix.c`, `vk_layer.mm`, `tools/steam-tool/run`):**
  - Added `tessera_bg_helper_pace()` (`TESSERA_BG_HELPER_FPS=4`, default on; `0` disables) gated on detecting an active Wine game process via `NSWorkspace.runningApplications` (`tessera_is_wine_infra_cmdline` / `tessera_is_launcher_cmdline` filter at `500 ms` cadence) plus default `WINEDEBUG="fixme-all,+msgbox"` when `D3D12METAL_LOG=0` (eliminating `8,696` synchronous `:fixme:` writes).
  - **Verified RDR2 boot speedup:** Protium start → `RDR2.exe` launch dropped **`98 s → 69 s` (`-29 s / -30%`)** with `0` premature 250 ms helper stalls and `0` `:fixme:` lines during boot; `2.8 s` after `RDR2.exe` spawned, `[tessera-post] throttling background launcher helper to 4.0 FPS` engaged automatically — keeping full gameplay savings (`SocialClubHelper.exe` CPU **`22.93 → 2.67 s / 30 s` `-88%`**, wineserver RPCs **`261k → 15.6k` `-94%`**, wineserver CPU **`2.59 → 0.38 s` `-85%`**).
- **Steam Tool Auto-Config (`tools/steam-tool/run`, synced to installed `tessera-macos/run`):**
  - `mode=auto` selects **DX12** for AppID `1174180`, exports `WINE_YIELD_COALESCE=1`, syncs `Settings/system.xml`'s `<API>` tag between DX12 and `-dxm-api=vulkan`, strips `nvngx.dll`/`nvapi64.dll` in Vulkan mode, and never overrides `vulkan-1=b`.

### 2. Phase 2 — 4 Global `d3d12mtl` DX12 Core Upgrades (Default On Across All DX12 Titles)
- **Implementation (`src/frontend/frontend.hpp`, `cmdlist.cpp`, `src/backend/backend.hpp`, `backend.mm`, `dxil_patch.cpp`, `shader.mm`):**
  1. **Bindless-safe cross-list TBDR `LoadActionDontCare` / `StoreActionDontCare` (`D3D12MTL_TBDR_DONTCARE=1` default):** Wired `BeginRenderPass` (`BEGINNING_ACCESS_TYPE_DISCARD` / `ENDING_ACCESS_TYPE_DISCARD` with stencil-preserve guard) and `EndRenderPass()` to emit `D3DMTL_CMD_DISCARD` (clearing `rp_end_discard_count_` in `Reset()`/`ClearState()`), removed the global `!tbdr_dontcare_` block in `hoist_ei_prepass()`, and added `tbdr_dc=load/store` telemetry in `encstats:`.
  2. **Fine-grained stage-scoped queue barriers (`D3D12MTL_FINE_BARRIERS=1` default):** Narrowed `apply_pending_barrier()` `after`/`before` stages to producer/consumer domains (`kRender` / `MTLStageFragment|MTLStageTile` / `kComp`) instead of unconditional `MTLStageAll → MTLStageAll`, logged via `qbar_scoped=%.1f/f`.
  3. **Single-pass DXIL IR optimizer (`D3D12MTL_DXIL_OPT=1` default, cache tag `|dopt1`) + stage-exact MSC flags:** Combined `rewrite_dxil_opt` (bit-exact pow2 float `fdiv → fmul`, `fast`/`arcp` const `fdiv → fmul`, bit-exact pow2 `udiv`/`urem → lshr`/`and`, with `ty_pos > 5` flag-substring guard and clean fallback to `dxil_fix_const_div`) with MUL-03 `rewrite_const_div` in a single DXC disassemble/assemble pass, and stripped vertex-only `IRCompatibilityFlagVertexPositionInfToNan | IRCompatibilityFlagPositionInvariance` for `IRShaderStageFragment` / `IRShaderStageCompute` in `new_compiler()`.
  4. **Safe `ExecuteIndirect` upgrades:** Enabled direct multi-dispatch `ExecuteIndirect` (`max_count >= 1` in `can_ei_direct_at`), cross-list hoisting alongside TBDR `DontCare`, and ObjC `IMP` hoisting (`class_getMethodImplementation`) for `setAddress:atIndex:` and `drawPrimitives:`/`drawIndexedPrimitives:` inside `execute_indirect` draw loops (`max_count >= 4`). Explicitly **no** Metal 4 ICB on MSC bindless PSOs due to the macOS 27.3 `AGXG13XFamilyCompiler` `exit(1)` EI uniform ABI bug.
- **Verification:**
  - **Unit & Regression Suites (`0` failures across all 4 suites):** Added `tests/m4_phase2_core.cpp` + `tests/shaders/phase2_opt.hlsl` (compiled `-Od` so all 4 DXIL IR rewrites + MUL-03 execute: verified `dxil pass: 4 opt + 1 const-div rewrites in a 3876-byte shader` and `M4 phase2 core passed (0 failures)` under `MTL_DEBUG_LAYER=1`). Full `make test` (native Metal 4 DX12 + D3D11 + Vulkan under `MTL_DEBUG_LAYER=1`) and `make -f x64.mk test` (Wine x86-64 incl. `m4_phase2_core.exe`, `m4_uma_texture.exe`, `m4_stagebarrier.exe`, `m4_ngx.exe`) **100% PASS (0 failures)**.
  - **Live 3D RDR2 DX12 A/B (`SRDR30015`, Colter cabin, `1280×720`, Ultra textures, VSync Off, HDR10):**
    - Profile run (`export D3D12MTL_LOG=1 D3D12MTL_PROFILE=1`): **`39.3–40.0 fps`** (`39.61 fps` HUD, GPU **`24.90 ms`**, `gpu idle 0.0–0.2 ms/f`), `qbar_all` cut **`105.3/f → 87.7–88.2/f` (`-17%`)**, `qbar_scoped=14.0–14.3/f`, `tbdr_dc=36–116` load skips / 5 s, `0` MSC/DXIL errors, Visual QA **PASS**.
    - Clean apples-to-apples A/B (`D3D12MTL_LOG=0`, 4-line `d3d12-metal.conf`, `mode=auto`): **`37.60–39.34 fps`** (peak `39.61 fps`, **`+90%`** vs baseline `17.2–23.2 fps` and **`+68%`** vs Vulkan `22.7–23.0 fps`), GPU **`24.34–25.57 ms`** (**`-2.2 ms / -8.0%`** vs Phase 1 `26.59–27.66 ms`), **`3.53–3.56 GB`** Metal 4 / **`7.92–8.04 GB`** App RAM (**`-2.1 GB`** vs Vulkan `10.13 GB`), HDR10, Visual QA **PASS** on both steady-state captures.
    - Outdoor gameplay (`1728×1117`, all Medium settings, DX12, user-verified on M1 Pro): **`30 fps`** outside.

## 2026-12-12 (night): Apple `CrossArchitecture` (`rosetta_xtajit`) Integration + Hybrid In-JIT `x86-64` D3D12 Frontend (`d3d12x64.dll`) & Compact Bump Stream

### 1. Apple `CrossArchitecture` ARM64EC Translator Integration (`patches/wine-engine/0030-*.patch`, `tools/install_crossarch.sh`, `tools/steam-tool/run`, `x64.mk`)
- **Teardown & Root Cause of `0xc000000d` (`STATUS_INVALID_PARAMETER`):**
  - Protium's notarized `wine.app/Contents/MacOS/wine` already carries Apple's restricted entitlements (`com.apple.developer.cross-architecture-support`, `com.apple.security.custom-x18-abi-toggle`, `com.apple.security.cs.allow-jit`, `com.apple.security.cs.disable-library-validation`), allowing `CrossArchitecture.framework` (`com.apple.CrossArchitecture`, `arm64e`) and `libcrossarchitecture.so` (`arm64`) from GPTK 4.0 beta 4 to pass `dlopen()`, `_framework_init()`, and `ProcessInit()` on macOS 27.3 without re-signing `wine.app`.
  - Disassembly of `libcrossarchitecture.dll` `<ThreadInit>` (`0x1800034e8..0x180003574`) exposed an upstream Wine 11 bug in `dlls/ntdll/unix/thread.c`: `virtual_alloc_thread_stack(..., guard_page=FALSE)` sets `stack.StackLimit = stack.DeallocationStack`, while `cpu_area = stack.DeallocationStack + kernel_stack_guard_size` (`0x1000`). Setting `cpu_area->EmulatorStackLimit = stack.StackLimit + page_size` made `EmulatorStackLimit == (ULONG_PTR)cpu_area`, leaving `0` bytes for `CHPE_V2_CPU_AREA_INFO` + `ARM64EC_NT_CONTEXT` + `CrossArchitecture`'s `SuspendDoorbell` & `"xtjitdb1"` cookie (`0x590` bytes) and failing `<ThreadInit>`'s `EmulatorStackLimit >= (ULONG_PTR)cpu_area + 0x590` guard with `0xc000000d`. In addition, `virtual_free_teb()` (`dlls/ntdll/unix/virtual.c`) passed `&teb->ChpeV2CpuAreaInfo` (`view->base + 0x1000`) to `NtFreeVirtualMemory(..., MEM_RELEASE)`, silently failing with `STATUS_FREE_VM_NOT_AT_BASE` and leaking `256 KB` per thread exit.
- **Fix & Runtime Integration:**
  - Added `patches/wine-engine/0030-ntdll-arm64ec-cpu-area-stack-limit.patch` (`EmulatorStackLimit = (ULONG_PTR)cpu_area + page_size` + `chpe_base = (char *)teb->ChpeV2CpuAreaInfo - kernel_stack_guard_size`; all 48 patches verified via `tools/build_wine_patches.sh --check`, `ntdll.so` rebuilt and installed into `runtime-d3d12mtl` and `runtime-stock`).
  - Added `tools/install_crossarch.sh` and `make -f x64.mk install-crossarch` (`EMU=auto|crossarch|fex`) to stage `CrossArchitecture.framework`, `libcrossarchitecture.so`, and `libcrossarchitecture.dll` from GPTK 4.0's `redist/lib/` into both runtimes while preserving Apple code signatures and keeping `libarm64ecfex.dll` + 32-bit `libwow64fex.dll` intact.
  - Wired `-dxm-emu=<crossarch|fex|auto>` (`-dxm-crossarch`, `-dxm-fex`, `-dxm-crossarch-safe`) into `tools/steam-tool/run`: defaults to `crossarch` on Darwin `>= 25` when staged (auto-initializing brand-new prefixes on first launch), with automatic fallback to `FEX` if absent.

### 2. Hybrid In-JIT `x86-64` D3D12 Frontend (`d3d12x64.dll`) & `64 KB` Bump-Pointer Stream (`src/wine/pe_x64_frontend.cpp`, `src/wine/x64_bridge.hpp`, `src/wine/pe_main.cpp`, `src/frontend/frontend.hpp`, `src/frontend/cmdlist.cpp`)
- **Motivation:** Initial head-to-head M1 Pro micro-benchmarks showed `CrossArchitecture` beat `FEX` by **`1.32×`** on SSE SIMD `mat4×vec4` (`94.87` vs `125.28 ms`) and **`24.7×`** on Win32/NTDLL calls (`QueryPerformanceCounter` `2M`: `36.39` vs `898.18 ms`, via Apple's `owned::install_x86_stubs`), but un-reset `2M` `RSSetViewports` took `705.34 ms` on CrossArch vs `540.74 ms` on FEX due to **(a)** `x86-64 ↔ ARM64EC` boundary crossings (`~28.6 ns/call` vs `~2.3 ns/call` in-JIT) on every D3D12 COM call, and **(b)** per-command `std::vector::resize` + geometric `VirtualAlloc` reallocations triggering `CrossArchitecture`'s 8 GB `permission_tracker` (`NotifyMemoryAlloc`).
- **Implementation:**
  1. **Hybrid `d3d12x64.dll` (`-O3 -msse4.2`):** Compiles the entire D3D12 & `IDXGISwapChain4` recording frontend as pure `x86-64` (`src/wine/pe_x64_frontend.cpp`, `src/wine/d3d12x64.def`). On `__arm64ec__`, `ARM64X` `d3d12.dll` (`src/wine/pe_main.cpp`, `src/wine/x64_bridge.hpp`) loads `d3d12x64.dll` via `WINE_INSTALL`/`WINELOADER` (stripping NT `\??\` prefixes in both `pe_main.cpp` and `dxgi.cpp`), binds `&bridge_unix_call` directly, and forwards all 16 exports (`D3D12MTL_X64_FRONTEND=0` / `-dxm-no-x64-frontend` opts out; pure-ARM64 `wine.mk` continues running native ARM64 with zero overhead). High-frequency D3D12 COM & SwapChain calls execute 100% inside `x86-64` JIT (`0` `x86-64 ↔ ARM64EC` boundary crossings during recording), crossing into `ARM64X` `d3d12.dll` → `d3d12.so` only on backend submissions (`~10` calls/frame).
  2. **`64 KB` Bump-Pointer Stream, Compact `IASetVertexBuffers` & State Deduplication:** Replaced `std::vector<uint64_t> words_` with an inline bump-pointer buffer pre-reserved to `64 KB` (`8192` words, trimming back to `64 KB` on `Reset()` after `>4 MB` spikes), shrank `IASetVertexBuffers` stream records to active slots (`528 B → 32 B` for 1 VB, `-94%` stream bandwidth), and deduplicated/coalesced redundant per-CommandList `RSSetViewports` & `RSSetScissorRects` calls.

### 3. Verified M1 Pro Benchmarks & `MTL_DEBUG_LAYER=1` Regression Suite (`2,000,000` calls, macOS 27.3)
- **COM virtual call (`cl->GetType()`):** **`3.85 ms` (`1.9 ns/call`)** on CrossArch+Hybrid vs `57.19 ms` old CrossArch / `55.67 ms` old FEX (**`14.5×` faster than FEX ARM64X**, beating FEX+Hybrid `4.50 ms`).
- **Lightweight state recording (`cl->IASetPrimitiveTopology()`):** **`5.23 ms` (`2.6 ns/call`)** on CrossArch+Hybrid vs `57.52 ms` old CrossArch / `55.11 ms` old FEX (**`10.5×` faster than FEX ARM64X**, `+35%` faster than FEX+Hybrid `7.07 ms`).
- **`2M` `cl->RSSetViewports(1, &vp)`:** **`61.86 ms` (`30.9 ns/call`)** vs `705.34 ms` old CrossArch (**`11.4×` faster**) and `540.74 ms` old FEX (**`8.7×` faster**).
- **`2M` non-deduplicated emitted `cl->IASetVertexBuffers(0, 1, &vbv)` records:** **`64.56 ms` (`32.3 ns/call`)** on CrossArch+Hybrid (beating FEX+Hybrid `69.55 ms`).
- **Warm persistent-`wineserver` process startup (`5× m2_compute.exe`):** `263.9 ms` CrossArch vs `241.9 ms` FEX (`~22 ms` delta, zero multi-GB disk cache).
- **Regression Verification:** `m1a_clear_readback`, `m1_triangle`, `m2_compute`, `m2_mesh`, `m3_compat`, `m3_indirect`, `m4_meshshader`, `m4_nvapi`, `m1c_window` (300 frames + FG + HDR10/scRGB + ResizeBuffers), `m4_ngx` (DLSS 4 + FSR 4.1.2 + Ray Reconstruction + DLSS-G 3x), `m4_raytracing` under **both** `CrossArchitecture` and `FEX` with `MTL_DEBUG_LAYER=1`, plus pure-ARM64 `wine.mk`: **`0 failures`**, `0` Metal Validation errors.



## 2026-12-14: DXM-FSR, an own FP16 temporal upscaler (`-dxm-fsr`)
- What: FSR 2 / TAAU-family scaler replacing `MTL4FXTemporalScaler`, then `DXM-SR` as before. Code: `src/backend/dxmfsr.mm`, `dxmfsr_shader.inc`; prototype and offline harness in `tools/dxmfsr/`. Launch option `-dxm-fsr` (`D3D12MTL_DXMFSR=1`, live); MetalFX stays the fallback (DXM-SR off, native DLAA, M3 bridge).
- Design: narrow Lanczos-2 reconstruction of the jittered samples (`KS` 4) plus a tiny wide prior (`EPS` 0.01), closest-depth motion, depth disocclusion, 5-tap Catmull-Rom history, variance clip, blend by accumulated kernel weight (not 1/n per frame: +4 dB). The 16x16 tile of colour sits in threadgroup memory (4.7 -> 1.9 ms).
- Offline (E33 frame, synthetic jittered pan 2 px/frame, 864x559 -> 1728x1117, `dxmfsr_eval`): 41.3 dB at frame 60 and still 41.3 at 180, MetalFX 38.5; GPU 1.93 ms vs MetalFX 2.4 ms (back-to-back bench). The first defaults (wide prior 0.07) plateaued at 36.5 dB and lost to MetalFX after ~40 frames; the variance clip and the history cap did not matter.
- Not done: reactive mask, pre-exposure (fixed 1), game test. Synthetic scene only.
- Pass 2 of DXM-SR V4 was checked for speed-ups (FP32 vs FP16, literal weights, MLP cost): no gain on M1, left as is.

## 2026-12-17: 007 First Light (`3768760`) Boot + Enhanced Barrier Optimization, Display Capture Safety & E33 BC-Cast `BIF0` Fix

### 1. 007 First Light (`3768760`, Glacier Engine 2) — Boot Fixes & Optimization (`90efcb4`, `079114c`)
- **Tested Hardware & In-Game Settings (`HKCU\Software\IO Interactive\007 First Light`):**
  - **System:** MacBook Pro 16" M1 Pro (16-core GPU, 16 GB RAM, macOS 27.3).
  - **Display:** `1728×1117` Borderless Fullscreen (`Fullscreen=1`, `ExclusiveFullscreen=0`), **HDR10 PQ On** (`HDR=1`, `250 nits`), **VSync On** (`sync 1`, `60 Hz`).
  - **Upscaling / FG:** **Native 100%** (`SuperSampling=1000`, `DLSSQuality=0` Off, `FSRResolution=0` Off, `DLSSFrameGen=0` Off, `FSRFrameGen=0` Off, `AntiAliasing=1`).
  - **Graphics (`QualityProfile=0` / Default Low–Med):** `LevelOfDetail=0`, `TextureResolution=0`, `TextureFilter=2`, `ShadowQuality=1`, `ScreenspaceShadows=1`, `AtmosphericQuality=1`, `GlobalIlluminationQuality=0`, `ReflectionQuality=0`, `SSRQuality=0`, `MirrorQuality=2`, `TerrainQuality=0`, `SimulationQuality=0`, `RTPathTracingMode=0` (Off), `MotionBlur=1` (On).
- **Fixes:**
  - `src/frontend/dxbc_validate.cpp`: Allowed `D3D_REGISTER_COMPONENT_TYPE` `1..9` (SM 6.6 `float16_t` = `6`), eliminating `28,476 → 0` `CreateGraphicsPipelineState` rejections.
  - `src/backend/shader.mm`: Added urgent priority queue `urgent_jobs_` + dedicated `QOS_CLASS_USER_INITIATED` `8 MB`-stack worker (`d3d12mtl.pso.urgent`) in `PsoPool` when `resolve_pso()` waits from `< 4 MB`-stack Wine threads, preventing Frame #1 from starving behind `~38,000` FIFO `PipelineCache.bin` PSOs.
  - `src/frontend/cmdlist.cpp` + `src/backend/backend.mm`: Restricted `kVisibilityResourceAlias` in `CommandList::Barrier` to true aliasing/init barriers (`NO_ACCESS` / `DISCARD` / `LAYOUT_UNDEFINED`), kept Metal 4 compute encoders open across `MTL4VisibilityOptionResourceAlias` via intra-encoder barriers, and added `D3DMTL_CMD_SET_DEPTH_BOUNDS` / `D3DMTL_CMD_SET_VIEW_INSTANCE_MASK` (`op45`) / unchanged `SET_SHADING_RATE_IMAGE` / unbound `DISCARD` to `list_continues_pass()`.
- **Verified Benchmark (M1 Pro, Native `1728×1117` HDR10 PQ, VSync 60 Hz, Upscaling/FG Off):**
  - **Baseline (`90efcb4`):** **`49.9 fps`** (`20.0 ms` avg, `25.4 ms` worst; `182` encoders/f, `590` barriers/f, `23.9 ms/f` GPU, `3.6 ms/f` CPU submits, `cb_batch=0`).
  - **Optimized (`079114c`):** **`56.7 fps`** (**`+13.6%` / `+6.8 fps`**), `17.6 ms` avg, `22.4 ms` worst, **`43.4`** encoders/f (**`-76.2%`**), **`215`** barriers/f (**`-63.5%`**), **`20.2 ms/f`** GPU (**`-15.5%`**), **`3.0 ms/f`** CPU submits (**`-16.7%`**), `cb_batch=1,314` (`1,462` CBs), `2.88 GB` Metal 4 / `6.08 GB` App RAM, `0` GPU errors, `0` STALLs.

### 2. Fullscreen Display-Capture Default & Expedition 33 BC-Cast `BIF0` Page Fault Fix (`a672466`)
- Defaulted `D3D12METAL_CAPTURE=0` in `tools/steam-tool/run` (`CaptureDisplaysForFullscreen=n`) so stalled fullscreen windows stay at `NSStatusWindowLevel + 1` rather than locking macOS behind `CGShieldingWindowLevel + 1` (`-dxm-capture` opts in).
- Probed all 12 `BC1..BC7 → RG32Uint/RGBA32Uint` view pairs on M1 Pro (all 12/12 abort on `newTextureViewWithPixelFormat:` and silently corrupt `MTLTextureViewPool`), enabled `bc_cast_shadow` unconditionally for all matching BC→uncompressed views with per-resource `D3DMTL_BARRIER_BC_UAV` barrier tagging (`0` `BIF0` faults / `0` `gpuEvent-wine` on Expedition 33).


### 2026-12-20 — Apple7 per-game ROV experiment
Compared the texture ROV approach in MRFOX1230/ue5-d3dmetal-apple7 (f8bb689)
with our existing raw-buffer ROV path. No external code imported.
On by default since 2026-12-22 in detected UE5 DX12 games (-dxm-no-nanite-rov turns it off). Process-wide:
ROV orders same-pixel fragments, so check for artifacts with scattered UAV writes.
The shader cache already distinguishes ROV from default.

On M1 Pro, run build/m4_atomic64ps with D3D12MTL_BENCH_A64_PS=1,
D3D12MTL_ATOMIC64=1, D3D12MTL_ATOMIC64_EMU=1, D3D12MTL_NO_SHADER_CACHE=1,
D3D12MTL_DXCOMPILER_PATH=build/dxc/lib/libdxcompiler.dylib and
D3D12MTL_A64_ROV in order 0 1 1 0 0 1. At 512x288 x16, wall time from
command recording through readback copy and fence wait (4 warmups, 16 timed):
default medians 1.0041/1.0474/0.9029 ms, ROV 0.7500/0.7405/0.7738 ms.
Across all 20 iterations per run, default had 353/234/259 low-word mismatches,
ROV had zero. Both had zero depth mismatches.
In Expedition 33 (2026-12-22, loaded save, standing still, 1728x1117, on battery, one 50 s run each):
off 13.2-13.8 fps, on 13.4-13.9 fps, no GPU error, no visible artifact. A correctness change, not a speed one.

### 2026-12-22 — Expedition 33 start hang: objects freed before their list was submitted
The game froze after its first present in about half of the starts (ROV on or off). `D3D12MTL_FAULT_LOG=1` showed
SIGSEGV under `Replayer::dispatch_compute` once and under a buffer-to-texture copy another time. AMD's
`amd_fidelityfx_upscaler_dx12.dll` destroys its context, with pipelines, textures and upload buffers, about 20 ms
before ExecuteCommandLists replays the list that uses them (9 or more dead handles in every start, fatal only when the
memory was reused). Wine turns a fault inside a unix call into a longjmp, so `queue_submit`'s lock_guard never unlocked
and the submission thread then waited for its own lock.
Fix: `CommandList` holds the pipelines it binds until Reset, and the resources that copies, resolves, clears and
MetalFX commands name until the list was submitted (from there the backend's graves wait for the GPU). The app's
reference counts are unchanged. `m4_asyncpso` releases both between recording and submit; the old code crashed 3/3.
In the game: 7 hangs in 13 starts before, 0 in 12 after.
Not held: resources reached only through descriptors or GPU addresses.
The fault log also walks frames on Wine's own syscall stack now. A "STALL: no present for 6 s" line during the first
10 s of a start is normal loading; a hang is no `fps:` line after 45 s.

## 2026-12-22: DXM-Warp (Reflex 2 style late warp), `-dxm-warp`, off by default
- `src/backend/dxm_warp.*`: right before each present on the frame-generation path (generated and real pictures) the picture is
  reprojected with the game's own `DLSSG.ClipToPrevClip` and depth, scaled by how far the mouse moved since that frame's input.
  The scale is learned per game: camera shift per frame is fitted against mouse motion with a lag of 0-2 frames; below 80 % explained
  (gamepad, cutscene) nothing is moved. Pixels where the back buffer differs from the HUD-less picture stay.
- `ClipToPrevClip` is row-major for row vectors (checked in Expedition 33: yaw gives `m[12]` = sin * P00, camera translation sits in
  row 2). Turning right gives a positive centre shift. The game smooths the camera (about x0.38 per frame at 13 fps after the mouse stops).
- Mouse motion comes from hooking `-[NSApp sendEvent:]` (deltas of moved / dragged events); no macOS permission needed.
- `tests/m4_dxm_warp.mm`: direction, size, HUD, edges, scene cut, sRGB; 0.53-0.58 ms of GPU per picture at 1728x1117.
- In Expedition 33 with a forced amount of 0.25: expected 2.8 px, measured 3 px, HUD change 0, no GPU errors. The learned scale with a
  real mouse was not tested in a game (the Mac was locked; `keysend` moves the mouse inside Wine, past the hook).
- Expedition 33 had not loaded our `nvngx.dll` since its reinstall on 12-20: the NGX loader needs
  `HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore` `FullPath`. The Steam tool now writes it when DLSS is on.
