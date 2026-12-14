# Tessera Wine & Shader Compiler Patches

All Wine patches target **Protium 0.7.0 (Wine 11.0, ARM64EC + FEX)** and are licensed **LGPL-2.1-or-later** unless noted otherwise.

## Quick Build & Install

```bash
# Dry-run verify every patch against your Protium Wine checkout:
tools/build_wine_patches.sh --check

# Apply, build all modules, ad-hoc sign, and install into runtime-d3d12mtl (+ runtime-stock):
tools/build_wine_patches.sh
```

---

## 1. Core Tessera Patches (top-level `patches/`)

| Patch | Source / License | What it fixes |
|---|---|---|
| `wine-winemac-mouselook-protium-0.6.1.patch` | Recall (Apache-2.0) | Freezes macOS cursor during mouselook and delivers raw `GCMouse` deltas (`WM_INPUT` + relative motion) at full polling rate without `CGWarpMouseCursorPosition` stalls. |
| `wine-winebus-pad-relations-protium-0.6.1.patch` | Tessera | Serializes `IoInvalidateDeviceRelations` across SDL/IOHID threads and re-initializes unlinked `list_entry` so raw HID DualSense devices are never dropped. |
| `dxc-dxilconv-macos.patch` | Tessera | Ports Microsoft DirectXShaderCompiler `dxilconv` (SM5 DXBC → DXIL) to macOS arm64. |
| `mtld3d-v0.18.0-metal4.patch` | Tessera (Zlib, targets `athei/mtld3d` `v0.18.0`) | Upgrades `mtld3d-unix` (`mtld3d.so`) for 64-bit/32-bit D3D9 & 32-bit D3D8 to native **Metal 4**: `MTL4CommandQueue`, `MTL4CommandBuffer` + pooled `MTL4CommandAllocator`s + per-CB `MTLResidencySet`, `MTL4RenderCommandEncoder` + `MTL4ArgumentTable` + 4 MB bump buffer + per-resource stage hazard barriers, unified `MTL4ComputeCommandEncoder` (Compute + Blit), `MTL4Compiler` (`MTL4LibraryDescriptor` + `MTL4RenderPipelineDescriptor`), and `MTL4FXSpatialScaler` (default on; `-dxm-mtld3d-metal3` / `TESSERA_MTLD3D_METAL4=0` falls back to Metal 3). |

---

## 2. DualSense USB + Bluetooth Stack (`patches/dualsense/`)

Ported from **[MathiasKowoll/MacGameFix](https://github.com/MathiasKowoll/MacGameFix)** (`engine/patches/wine-11.0/`, LGPL-2.1-or-later), with Tessera integration in `0017`:

| Patch | Module(s) | What it does |
|---|---|---|
| `0001-winebus.patch` | `winebus.sys` | Derives deterministic USB `ContainerId` from macOS USB `LocationID` (`{<loc>-27F2-4948-9654-152804AF6378}`). |
| `0002-winecoreaudio.patch` | `winecoreaudio.so` | Answers `DEVPKEY_Device_ContainerId` for `AppleUSBAudioEngine:` endpoints with the matching container (+ wow64 `VT_CLSID` thunk). Enables wired DualSense 4-channel haptics discovery. |
| `0003-mmdevapi.patch` | `mmdevapi.dll` | Queries the audio driver live for active endpoints' `ContainerId` instead of stale registry keys. |
| `0004-winebus-bluetooth.patch` | `winebus.so`, `mgf_pad.h` | Shows a Bluetooth DualSense / DualSense Edge as a wired USB pad (`bluetooth=wired`): translates input `0x31`→`0x01`, output `0x02`→`0x31` (sequence + CRC32), runs a real-time writer thread (~65 reports/s) and Unix socket for 3 kHz Bluetooth haptics (`0x32`/`0x33`). |
| `0005-winecoreaudio-bluetooth.patch` | `winecoreaudio.so` | `dualsense_bt.h`: exposes a virtual 4-channel USB audio endpoint for each Bluetooth DualSense with matching UID/container, filters channels 3–4 through a 257-tap windowed-sinc filter to 3 kHz, and streams to `winebus.so`. Also applies `haptics_gain_cable` on wired pads. |
| `0006-winebus-xinput-and-triggers.patch` | `winebus.so` | Adds XInput rumble collection (`xinput=rumble`) or full XInput pad keeping Sony VID/PID (`xinput=pad`), adaptive trigger presets (`resist`, `weapon`, `slope`, `vibrate`, `rumble`, `recoil`), firmware 2.24 improved rumble + SDL2 Edge 2× fix, and Bluetooth `rumble=haptics` (65 Hz / 160 Hz actuator synth). |
| `0007-hidclass-xinput.patch` | `hidclass.sys` | Exposes haptics-bearing HID collections to XInput while hiding rumble-only twins from raw HID / `libScePad`. |
| `0008-xinput-sony-order.patch` | `xinput*.dll` | Reads Sony raw HID descriptors in Sony's axis, button, and hat order (with inverted Y axes). |
| `0009-mmdevapi-setupapi-endpoints.patch` | `mmdevapi.dll` | Registers active audio endpoints in SetupAPI (`SWD\MMDEVAPI\<id>`) with `ContainerId` and audio render interface (fixes Nioh 3 & SetupAPI haptics discovery). |
| `0010-setupapi-base-containerid-wchar.patch` | `setupapi.dll` | Makes `SetupDiGetDeviceRegistryPropertyA` return `SPDRP_BASE_CONTAINERID` as WCHAR like Windows. |
| `0011-xaudio2-mastering-voice-device.patch` | `xaudio2_9.dll` | Honors target audio device ID / SetupAPI interface path in `CreateMasteringVoice` so XAudio2 haptics route to the DualSense. |
| `0012-winecoreaudio-edge-output-name.patch` | `winecoreaudio.so` | Matches wired DualSense Edge audio output name/PID to standard DualSense when `edge=dualsense` is set. |
| `0013-winebus-dualshock4.patch` | `winebus.so` | `pad_as=dualshock4`: translates DualSense / Edge (wired or BT) into a USB DualShock 4 (`054C:05C4`) for older `libScePad` games (MK11, Crash 4, Persona 5 Strikers). |
| `0014-winebus-trigger-replace-and-live-settings.patch` | `winebus.so` | Adds `trigger_*_replace=on` and 1 Hz live reload of `pad.conf` / `pad.d/<appid>.conf`. |
| `0016-winebus-rumble-flag-0x02-keeps-the-motors.patch` | `winebus.so` | Over Bluetooth, keeps motors running when a game sends flag `0x02` alone (fixes GTA V Enhanced rumble cutoff). |
| `0017-winebus-tessera-integration.patch` | `winebus.so`, `mgf_pad.h` | Reads `TESSERA_PAD_CONF` (written by `tools/steam-tool/run`) and `~/Library/Application Support/Tessera/pad.conf` before MacGameFix's path; preserves Tessera's `dualsense_quiet` deadzone/dedup and `WINEBUS_RUMBLE_GAMMA` curve on SDL + USB + BT. |

---

## 3. ARM64 Engine Fixes (`patches/wine-engine/`)

Cherry-picked and ported from **[MathiasKowoll/MacGameFix](https://github.com/MathiasKowoll/MacGameFix)** and **[metalsharp/MetalSharp-Wine](https://github.com/metalsharp/MetalSharp-Wine)** (all LGPL-2.1-or-later):

| Patch | Source | Module(s) | What it fixes |
|---|---|---|---|
| `0001-ntdll-timer-relative-overflow.patch` | MacGameFix `0021` | `ntdll.so` | Clamps relative timer expiry near `-MAXLONGLONG` to `2^62`, stopping threadpool timer thread 100% CPU spin (88k `set_timer`/s → 0). |
| `0002-ntdll-aarch64-unaligned-iosb-status.patch` | MacGameFix `0022` + MetalSharp `0281` | `ntdll.so` | Avoids ARM64 `stlr` 16-byte alignment fault when x86 games under FEX place `OVERLAPPED`/`IO_STATUS_BLOCK` unaligned (fixes Phantom Blade Zero hang/crash) + handles syscall alignment fault cleanly. |
| `0003-ntdll-dualstack-ipv4-options.patch` | MacGameFix `0026` | `ntdll.so` | Maps `IP_DONTFRAGMENT`/`IP_TTL`/`IP_MULTICAST_TTL`/`IP_MULTICAST_LOOP` to IPv6 counterparts when macOS refuses them with `EINVAL` on dual-stack `AF_INET6` sockets (fixes online matchmaking, e.g. FH6). |
| `0004-ntdll-dualstack-ipv4-options-switch.patch` | MacGameFix `0027` | `ntdll.so` | Opt-out switch `WINE_DUALSTACK_IPV4_OPTIONS=0`. |
| `0005-ntdll-tcp-noopt-on-request.patch` | MacGameFix `0037` | `ntdll.so` | Opt-in `WINE_TCP_NOOPT=1` (`-dxm-tcp-noopt` in `steam-tool/run`) for Red Dead Online. |
| `0006-kernelbase-device-paths-from-GetMappedFileNameW.patch` | MacGameFix `0034` | `kernelbase.dll` | Returns Windows-style `\Device\HarddiskVolume1\...` paths from `GetMappedFileNameW`. |
| `0007-dwrite-fontset-matching-fonts-by-family.patch` | MacGameFix `0039` | `dwrite.dll` | Implements `IDWriteFontSet::GetMatchingFonts` by family/weight/stretch/style (fixes GPUI launchers). |
| `0008-directmanipulation-viewport-set-up.patch` | MacGameFix `0040` | `directmanipulation.dll` | Allows Direct Manipulation viewport setup to succeed for modern Windows UI frameworks. |
| `0009-kernelbase-FindPackagesByPackageFamily.patch` | MacGameFix `0041` | `kernelbase.dll`, `kernel32.dll` | Implements `FindPackagesByPackageFamily` returning 0 packages / `ERROR_SUCCESS` (fixes EA SPORTS FC 27 & Store checks). |
| `0010-winemac-release-modifiers-after-focus.patch` | MetalSharp `0029` | `winemac.so` | Syncs modifier state via `CGEventSourceFlagsState` on window focus, fixing stuck Alt/Command keys after `Cmd+Tab` or `Cmd+Space`. |
| `0011-winemac-apple-silicon-display-modes.patch` | MetalSharp `0088` | `winemac.so` | Lists valid Apple Silicon display modes without requiring `kDisplayModeSafeFlag` (CrossOver Hack #18576). |
| `0012-winemac-dialogs-over-fullscreen.patch` | MetalSharp `0202` | `winemac.so` | Keeps error/login dialogs opened over a DXGI fullscreen game visible above it. |
| `0013-ntdll-posix-spawn-on-macos.patch` | MetalSharp `0214` | `ntdll.so` | Spawns child Windows processes with `posix_spawn` instead of double `fork()`, eliminating 4–14 s whole-game freezes in large games (e.g. Black Myth: Wukong). |
| `0014-wine-inf-hwschmode-hags.patch` | MetalSharp `0215` | `wine.inf.in` | Sets `HKLM\System\CurrentControlSet\Control\GraphicsDrivers\HwSchMode = 2` (HAGS on; also auto-applied per prefix by `tools/steam-tool/run`). |
| `0015-ntdll-skip-8dot3-dir-listing.patch` | MetalSharp `0236` | `ntdll.so` | Skips unnecessary full directory listing for 8.3 short names on case-insensitive APFS. |
| `0016-ntdll-foreign-thread-signal.patch` | MetalSharp `0275` | `ntdll.so` | Ends the process with the original signal when a non-Wine thread (Metal, CoreAudio, GStreamer) faults/traps instead of crashing recursively on a NULL TEB. |
| `0017-loader-notch-safe-area.patch` | MetalSharp `0280` | `wine_info.plist.in` | Adds `NSPrefersDisplaySafeAreaCompatibilityMode` so fullscreen games on notched MacBooks size cleanly below the camera housing. |
| `0018-winebus-usb-vendor-hid-passthrough.patch` | MetalSharp `0205` | `winebus.so` | Passes non-Apple USB vendor-defined HID devices (`0xff00–0xffff`) without keyboard/mouse collections through `winebus`. |
| `0019-dxmsync-queue-sync-on-macos.patch` | Tessera | `ntdll.so`, `wineserver` | Adds **DXMsync v3.3** (default on via `tools/steam-tool/run`; opt-out `-dxm-no-dxmsync` / `WINEDXMSYNC=0`) alongside Protium `fsync` on macOS: hybrid direct-futex (including alertable single-object `WaitForSingleObjectEx` via thread-private `alert_idx` forwarding) + `KWAIT_BLOCK` queue NT sync with 128 B Apple Silicon cache-line alignment, zero-write optimistic read-only polls, adaptive `DXM_MUTEX_SPIN_ITERS` (disabled when `direct_waiters > 2`), lock-free `WFMO(ANY)` secondary forwarding (`fwd_objs` + `fwd_ext_blk` + TLS cache), deferred wake batching, adaptive single-syscall broadcast / wake-one, atomic `WaitAll`, exact `PulseEvent`, per-process `WINE_FSYNC_STATS`, `Process:` wait accounting, and PID-tagged `lock_word` + `fwd_lock` `SIGKILL` recovery. Clients auto-detect mode from shm header magic (`"DXMS"`). |
| `0020-ntdll-yield-and-rpc-opt-on-macos.patch` | Tessera | `ntdll.so`, `wineserver` | Cuts remaining macOS Wine CPU/RPC overhead: (1) `set_thread_info` TLS + 64-slot real-handle + `ThreadNameInformation` cache with `NtClose`/`NtDuplicateObject`/process-class generation invalidation (`WINE_THREAD_INFO_CACHE=0` opt-out), plus cached `mach_thread_port`, per-policy diffing, and 2 ms non-realtime Mach policy cooldown in `apply_thread_priority()` (`WINE_THREAD_PRIO_COALESCE_US=0` opt-out); (2) zero-ABI-change `fsync_info` precaching packed into `__pad_12[4]` of `create`/`open` event/mutex/semaphore and same-process `dup_handle` replies, eliminating ~100% of follow-up `get_inproc_sync_fd` RPCs (`WINE_FSYNC_PRECACHE=0` opt-out); (3) `NtYieldExecution` 2 µs spin-burst coalescing (`16× isb`, cutting `sched_yield()` Mach traps by ~73%; `WINE_YIELD_COALESCE=0` opt-out). |
| `0021-dxmsync-block-signals-under-locks.patch` | Tessera | `ntdll.so` | Masks `server_block_set` (`SIGUSR1`) across all 10 client-side `DXMsync` shared-memory lock sections in `dlls/ntdll/unix/fsync.c`, eliminating the AB-BA suspend/RPC deadlock with `wineserver` (seen in Elden Ring) with 0 fast-path overhead. |
| `0022-winecoreaudio-quality-bt-downmix-hotplug.patch` | Tessera | `winecoreaudio.so` | Audio quality & reliability stack: (1) hides Bluetooth microphones from WASAPI capture enumeration when another mic exists (`WINE_COREAUDIO_NO_BT_MIC=1` default) so AirPods/BT headsets stay in 48 kHz A2DP Stereo instead of dropping to 16 kHz SCO mono; (2) requests `kRenderQuality_Max` + Mastering SRC complexity and applies a transparent `-0.5 dBFS` soft-knee peak limiter on float32 render streams (`WINE_COREAUDIO_HQ=1` default); (3) dispatches default-output hot-plug device switches onto a dedicated serial GCD queue off CoreAudio's HAL notification thread; (4) downmixes 5.1/7.1 float32 render streams to Stereo using ITU-R BS.775 weights on 2-channel devices (`WINE_COREAUDIO_DOWNMIX=1` default). |
| `0023-ntdll-socket-qos-on-macos.patch` | Tessera | `ntdll.so` | Tags UDP game sockets with macOS `SO_NET_SERVICE_TYPE = NET_SERVICE_TYPE_VO` (WMM AC_VO) and TCP sockets with `NET_SERVICE_TYPE_AV` (WMM AC_VI) on bind/connect (`WINE_SOCKET_QOS=1` default, `=0` disables; optional `WINE_SOCKET_NODELAY=1`). Zero `sudo` required. |
| `0024-ntdll-arm64-stack-guard-and-slide.patch` | Tessera | `ntdll.so` | Trims XNU's 56 MB `PROT_NONE` Stack Guard below thread 0's 8 MB stack down to 64 KB and re-execs with 4K pages for a lower ASLR slide when `WINEPRELOADRESERVE` collides with thread 0's stack (fixes `STATUS_CONFLICTING_ADDRESSES / 0xc0000018` on huge fixed-base Denuvo PEs such as Black Myth: Wukong `b1-Win64-Shipping.exe`, `0x140000000..0x16c3d0000`; opt-out `WINE_ARM64_TRIM_STACK_GUARD=0`). |
| `0025-mmdevapi-coreaudio-spatial-audio.patch` | `switchyard-wine` + Mac Gaming Uncle + `Tianyulife/wine` | `mmdevapi.dll`, `winecoreaudio.so` | Native macOS Spatial Audio (`ISpatialAudioClient` / `ISpatialAudioObjectRenderStream` static speaker beds + dynamic 3D objects) routed to Apple's `AUSpatialMixer`: HRTF + Personalized Spatial Audio on AirPods/headphones (head-tracking disabled for screen-locked gaming), virtual surround on built-in MacBook speakers, native `5.1` / `5.1.2` / `7.1` / `7.1.4` layouts with dry-channel phase delay compensation, static-PCM fallback, `IAudioClock`/`IAudioClock2`/`IAudioStreamVolume` services, and backward-compatible Unixlib ordinals preserving 32-bit WoW64 ABI alongside DualSense haptics & `0022` HQ audio. |
| `0026-winemac-ntdll-gamethread-autofill-glcore.patch` | `gw2-on-mac` (`#7`, `#62`) + `athei/wine` + WineHQ + Tessera | `winemac.so`, `ntdll.so` | Game-thread & OpenGL fixes: (1) replaces 8 µs empty-pipe `poll()` at the end of `macdrv_ProcessEvents` with 0.21 µs `ioctl(FIONREAD)` (~38× faster); (2) wakes `OnMainThread` callers via `kqueue` `EVFILT_USER` instead of a pipe byte (eliminating spurious `QS_DRIVER` wakes + `set_queue_mask` server RPCs); (3) deduplicates unchanged `ClipCursor` rectangles on the game thread and redundant `setHidden:` updates; (4) disables AppKit `NSEnableTextInputContextBasedAutoFill` (stopping `SafariPlatformSupport.Helper` spawns), preserves Retina odd-pixel cursor warps (`aff368e`), changes display modes without `Cmd+Tab` capture lockouts (`db6c3d1`), and sets foreground before activation on unminimize (`ede017e2b24`); (5) allows SDL3 / modern OpenGL 3.2–4.1 Core Profile contexts without `WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB`; (6) restricts `ntdll` Rosetta read-as-write fault workaround to `__x86_64__` (`dedead43f26`). |
| `0027-ntdll-thread-info-cache-per-handle-fix.patch` | Tessera | `ntdll.so` | Fixes `WINE_THREAD_INFO_CACHE` (`0020`) thrashing in 100+ thread UE5 games (*Expedition 33*): enlarges `THREAD_HANDLE_CACHE_SIZE` `64 → 512`, stops bumping global `thread_hcache_{prio,aff}_gen` on single-handle `NtSetInformationThread` writes (updating only that handle's slot), and caches non-current `ThreadNameInformation` via 64-bit FNV-1a hash. |
| `0028-ntdll-client-prio-coalesce.patch` | Tessera | `ntdll.so` | Moves `WINE_THREAD_PRIO_COALESCE_US` (`2 ms` default) non-realtime priority cooldown client-side into `NtSetInformationThread` using `mach_approximate_time()`, cutting thousands of redundant synchronous `wineserver` `set_thread_info` RPCs/s when UE5 worker threads oscillate priority. |
| `0029-winebus-drop-idle-dualsense-reports.patch` | Tessera | `winebus.so` | Drops byte-identical idle DualSense USB/BT reports above `WINEBUS_PAD_IDLE_HZ=30` and caps pure analog micro-changes at `WINEBUS_PAD_ANALOG_HZ=250` before waking `winedevice.exe` (eliminating `~217k` `wineserver` RPCs / `~1.8M` syscalls / `~6.8 s` CPU per 30 s from 1000 Hz resting DualSense Edge polling while preserving `0 ms` latency for button/dpad/touchpad events). |
| `0030-ntdll-arm64ec-cpu-area-stack-limit.patch` | Tessera | `ntdll.so` | Fixes ARM64EC `CHPE_V2_CPU_AREA_INFO` layout in `init_thread_stack()` (`EmulatorStackLimit = (ULONG_PTR)cpu_area + page_size` instead of `== cpu_area`, reserving a dedicated 4 KB metadata page for `ARM64EC_NT_CONTEXT` + `SuspendDoorbell` so Apple's `CrossArchitecture` `libcrossarchitecture.dll` `ThreadInit()` succeeds instead of failing with `0xc000000d`) and subtracts `kernel_stack_guard_size` in `virtual_free_teb()` so `NtFreeVirtualMemory(..., MEM_RELEASE)` frees at `view->base` instead of leaking 256 KB per thread exit. |
