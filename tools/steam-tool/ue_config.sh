#!/bin/bash
# Unreal Engine 4/5 detection, Engine.ini tuning, and GameUserSettings.ini vendor profile sync.
# Sourced by tools/steam-tool/run.

configure_ue_engine_ini() {
    # Unreal Engine (its executables live in <Project>/Binaries/Win64): RDG's transient
    # allocator needs placed resources that alias heap memory. d3d12mtl does that with
    # MTLHeaps only with D3D12MTL_HEAP_ALIAS=1 (D3D12METAL_TRANSIENT=1, -dxm-transient,
    # experimental); otherwise the allocator is turned off.
    # Steam often starts the small launcher in the install folder (Game_Steam.exe), which
    # passes its arguments on to <Project>/Binaries/Win64/<Project>-Win64-Shipping.exe.
    exe_dir=$(dirname "${1:-.}")
    ue_project=""
    ue_exe=""
    case ${1:-} in
        */Binaries/Win64/*) extra=("-rdgtransientallocator=0")
            [ "${D3D12METAL_TRANSIENT:-0}" = 1 ] && extra=()
            ue_exe=$1
            ue_project=$(basename "$(dirname "$(dirname "$exe_dir")")") ;;
        *) if [ -d "$exe_dir/Engine/Binaries" ]; then
               extra=("-rdgtransientallocator=0")
               [ "${D3D12METAL_TRANSIENT:-0}" = 1 ] && extra=()
               local ue_path_sig="v1:$(stat -f '%m:%z' "${1:-}" 2>/dev/null || echo "")"
               local ue_path_cache="$data/.ue_exe_cache"
               if [ "$ue_path_sig" != "v1:" ] && [ -f "$ue_path_cache" ] && [ "$(sed -n '1p' "$ue_path_cache")" = "$ue_path_sig" ]; then
                   local cached_ship
                   cached_ship=$(sed -n '2p' "$ue_path_cache")
                   [ -f "$cached_ship" ] && ue_exe="$cached_ship"
               fi
               if [ -z "$ue_exe" ]; then
                   ue_exe=$(find "$exe_dir" -maxdepth 4 -path "*/Binaries/Win64/*-Shipping.exe" 2>/dev/null | head -1)
                   [ -n "$ue_exe" ] && [ "$ue_path_sig" != "v1:" ] && printf '%s\n%s\n' "$ue_path_sig" "$ue_exe" > "$ue_path_cache"
               fi
               [ -n "$ue_exe" ] && ue_project=$(basename "$(dirname "$(dirname "$(dirname "$ue_exe")")")")
           fi ;;
    esac
    [ -n "$ue_project" ] || return 0

    # UE5's executable names its UE5 archive versions; UE4 (Lies of P) has none of the
    # UE5-only settings below (Nanite, Lumen/SSGI choice, virtual shadow maps).
    # Cache the probe per (v2, mtime, size) so we don't scan a ~200 MB .exe on every Play click.
    # Denuvo-encrypted UE5 executables (e.g. Black Myth: Wukong) hide "ArchiveVersionUE5" in the
    # encrypted binary, so also detect UE5 via its Win64 D3D12 Agility SDK directory or Saved/Config/Windows.
    local ue5=0 ue_sig ue_cache ini local_cfg kvs def_sharp nanite gi skin refl kv key
    ue_sig="v2:$(stat -f '%m:%z' "$ue_exe" 2>/dev/null || echo "")"
    ue_cache="$data/.ue5_probe"
    if [ "$ue_sig" != "v2:" ] && [ -f "$ue_cache" ] && [ "$(sed -n '1p' "$ue_cache")" = "$ue_sig" ]; then
        ue5=$(sed -n '2p' "$ue_cache")
    else
        if LC_ALL=C grep -F -q -a "ArchiveVersionUE5" "$ue_exe" 2>/dev/null || \
           [ -f "$(dirname "$ue_exe")/D3D12/D3D12Core.dll" ] || \
           [ -f "$data/pfx/drive_c/users/steamuser/AppData/Local/$ue_project/Saved/Config/Windows/GameUserSettings.ini" ]; then
            ue5=1
        fi
        [ "$ue_sig" != "v2:" ] && printf '%s\n%s\n' "$ue_sig" "$ue5" > "$ue_cache"
    fi
    # Emulated 64-bit pixel atomics through ROV: on by default since 2026-12-22 (the default path lost writes in
    # m4_atomic64ps). -dxm-no-nanite-rov or -dxm-env:D3D12MTL_A64_ROV=0 turns it off.
    if [ "$ue5" = 1 ] && [ "${mode:-}" = dx12 ] && [ "${D3D12METAL_NANITE:-1}" = 1 ]; then
        case "${D3D12METAL_NANITE_ROV:-${D3D12MTL_A64_ROV:-1}}" in
            0) export D3D12MTL_A64_ROV=0 ;;
            *) export D3D12MTL_A64_ROV=1 D3D12MTL_A64_FBF=0 ;;
        esac
    fi
    # UE4 games start in D3D11 unless asked (Lies of P): D3D12 needs -dx12 on their command line.
    if [ "$ue5" = 0 ]; then
        case " $* " in *" -dx12 "*|*" -dx11 "*|*" -d3d12 "*) ;; *) extra+=(-dx12) ;; esac
    fi
    # UE5 reads <AppData>/Local/<Project>/Saved/Config/Windows; UE4 reads .../WindowsNoEditor,
    # and some UE4 games (Lies of P) keep Saved/ in the install folder instead.
    if [ "$ue5" = 1 ]; then
        ini="$data/pfx/drive_c/users/steamuser/AppData/Local/$ue_project/Saved/Config/Windows/Engine.ini"
    else
        ini="$data/pfx/drive_c/users/steamuser/AppData/Local/$ue_project/Saved/Config/WindowsNoEditor/Engine.ini"
        local_cfg="$(dirname "$(dirname "$(dirname "$ue_exe")")")/Saved/Config/WindowsNoEditor"
        [ -d "$local_cfg" ] && ini="$local_cfg/Engine.ini"
    fi
    mkdir -p "$(dirname "$ini")"
    [ -f "$ini" ] || : > "$ini"
    kvs="r.LUT.UpdateEveryFrame=1 r.Bloom.CacheKernel=0 r.Bloom.AsyncCompute=0"
    # Restrict PreferCompute=1 to UE5 only (UE4.27 SubsurfaceProfile skin scattering uses PS SSS).
    [ "$ue5" = 1 ] && kvs="r.PostProcessing.PreferCompute=1 $kvs r.MipMapLODBias=-0.5"
    # Also enforce r.RDG.TransientAllocator=0 in Engine.ini when D3D12METAL_TRANSIENT!=1 so Steam
    # wrapper launchers (e.g. b1.exe) that drop CLI flags still disable RDG transient aliasing.
    [ "$ue5" = 1 ] && [ "${D3D12METAL_TRANSIENT:-0}" != 1 ] && kvs="$kvs r.RDG.TransientAllocator=0"
    # Sharpening after the upscale: DXM-SR already restores gated detail, so none on top; 0.5 when off.
    def_sharp=0
    [ "${D3D12METAL_DLSS:-1}" != 1 ] || [ "${D3D12MTL_MFX_SR:-1}" = 0 ] && def_sharp=0.5
    kvs="$kvs r.Tonemapper.Sharpen=${D3D12METAL_SHARPEN:-$def_sharp}"
    # Cache sysctl brand + memsize once inside $R/logs/.ue_host_hw (~80 B) to avoid 2 forks per launch.
    local ue_hw_cache="${R:-$HOME/projects/protium-release}/logs/.ue_host_hw"
    local ue_brand="" ue_mem=0
    if [ -s "$ue_hw_cache" ]; then
        . "$ue_hw_cache" 2>/dev/null || true
    else
        ue_brand=$(sysctl -n machdep.cpu.brand_string 2>/dev/null || echo "")
        ue_mem=$(sysctl -n hw.memsize 2>/dev/null || echo 0)
        mkdir -p "$(dirname "$ue_hw_cache")" 2>/dev/null || true
        printf 'ue_brand=%q\nue_mem=%q\n' "$ue_brand" "$ue_mem" > "$ue_hw_cache" 2>/dev/null || true
    fi
    # GAP-D-11: match both Apple M1 and Apple M2 (both lack native 64-bit texture atomics),
    # and restrict r.RDG.AsyncCompute=0 to M1/M2 so M3/M4/M5 can use native Async Compute.
    local need_lumen_clean=0
    case "$ue_brand" in *"Apple M1"*|*"Apple M2"*)
        kvs="$kvs r.RDG.AsyncCompute=0 r.MorphTarget.Mode=0"
        nanite=0; [ "${D3D12METAL_NANITE:-1}" = 1 ] && nanite=1
        gi="r.DynamicGlobalIlluminationMethod=2 r.SSGI.Quality=3"
        [ "${D3D12METAL_LUMEN:-0}" = 1 ] && gi="r.DynamicGlobalIlluminationMethod=1 r.Lumen.TraceMeshSDFs=0 r.Lumen.ScreenProbeGather.DownsampleFactor=32 r.Lumen.ScreenProbeGather.TracingOctahedronResolution=4 r.Lumen.Reflections.Allow=0 r.Lumen.ScreenProbeGather.ShortRangeAO=0"
        skin=0; [ "${D3D12METAL_SKINCACHE:-0}" = 1 ] && skin=1
        refl="r.ReflectionMethod=2"
        if [ "${D3D12METAL_LUMEN:-0}" = game ]; then
            gi=""; refl=""
            need_lumen_clean=1
        fi
        [ "$ue5" = 1 ] && kvs="$kvs r.Nanite=$nanite $gi r.SkinCache.Mode=$skin $refl grass.DensityScale=${D3D12METAL_FOLIAGE:-0.75} foliage.DensityScale=${D3D12METAL_FOLIAGE:-0.75}" ;;
    esac
    if [ "$ue5" = 1 ]; then
        if [ "${D3D12METAL_FAST_SHADOWS:-0}" = 1 ]; then
            kvs="$kvs r.Shadow.Virtual.Enable=0 r.ShadowQuality=5"
        else
            kvs="$kvs r.Shadow.Virtual.Enable=1 r.Shadow.Virtual.SMRT.RayCountDirectional=2 r.Shadow.Virtual.SMRT.SamplesPerRayDirectional=4 r.Shadow.Virtual.SMRT.TexelDitherScaleDirectional=0.5 r.Shadow.Virtual.Cache.StaticSeparate=1 r.Shadow.Virtual.Clipmap.WPODisableDistance=1 r.Shadow.Virtual.Clipmap.WPODisableDistance.LodBias=${D3D12METAL_WPO_LOD_BIAS:-1}"
        fi
    fi
    if [ "${ue_mem:-0}" -le 17179869184 ]; then
        kvs="$kvs r.Streaming.PoolSize=1800"
        [ "$ue5" = 1 ] && kvs="$kvs r.Shadow.Virtual.MaxPhysicalPages=1024 r.VT.PoolSizeScale=0.5 r.Nanite.Streaming.StreamingPoolSize=256"
    fi
    if [ "$ue5" = 1 ]; then
        if [ "${D3D12METAL_NANITE:-1}" = 1 ]; then
            kvs="$kvs r.Nanite.MaxPixelsPerEdge=${D3D12METAL_NANITE_EDGE:-2} r.Nanite.Culling.WPODisableDistance=1 r.Nanite.AllowProgrammableDistances=1"
        else
            kvs="$kvs r.Nanite.Streaming.StreamingPoolSize=64"
        fi
    fi
    local ini_sig_file="$data/.ue_ini_sig"
    local ini_cur_stat ini_want_sig
    ini_cur_stat=$(stat -f '%m:%z' "$ini" 2>/dev/null || echo "")
    ini_want_sig="v1:$ini_cur_stat|ue5=$ue5|lumen=${D3D12METAL_LUMEN:-0}|fast=${D3D12METAL_FAST_SHADOWS:-0}|wpo=${D3D12METAL_WPO_LOD_BIAS:-1}|cvar=${D3D12METAL_UE_CVARS:-}|$kvs"
    if [ -n "$ini_cur_stat" ] && [ -f "$ini_sig_file" ] && [ "$(cat "$ini_sig_file" 2>/dev/null)" = "$ini_want_sig" ]; then
        [ "$ue5" = 1 ] && chmod 444 "$ini" 2>/dev/null || true
        return 0
    fi
    chmod u+w "$ini" 2>/dev/null || true
    [ "$need_lumen_clean" = 1 ] && sed -i "" -E -e '/^[rR]\.(DynamicGlobalIlluminationMethod|SSGI\.Quality|ReflectionMethod|Lumen\.[A-Za-z.]+)=/d' "$ini"
    for kv in ${D3D12METAL_UE_CVARS:-}; do # -dxm-cvar: values win over the ones in the file and ours
        key=$(printf '%s' "${kv%%=*}" | sed 's/\./\\./g'); sed -i "" -e "/^$key=/d" "$ini"
        kvs=$(printf '%s\n' $kvs | grep -v "^$key=" | tr '\n' ' ')
    done
    kvs="$kvs ${D3D12METAL_UE_CVARS:-}"
    if [ "$ue5" = 0 ] && grep -qi '^r\.PostProcessing\.PreferCompute=1$' "$ini"; then
        sed -i "" -e "/^[rR]\.PostProcessing\.PreferCompute=1$/d" "$ini"
    fi
    if [ "${D3D12METAL_FAST_SHADOWS:-0}" != 1 ] && grep -qi '^r\.ShadowQuality=5$' "$ini"; then
        sed -i "" -e "/^[rR]\.ShadowQuality=5$/d" "$ini"
    fi
    sed -i "" -E -e '/^r\.(Streaming\.PoolSize=1500|Nanite\.MinPixelsPerEdgeHW=100000)$/d' "$ini"
    for kv in $kvs; do
        grep -Fxq "$kv" "$ini" && continue
        case "${kv%%=*}" in r.Nanite|r.Nanite.MaxPixelsPerEdge|r.Nanite.Culling.WPODisableDistance|r.Nanite.AllowProgrammableDistances|r.Shadow.Virtual.Enable|r.Shadow.Virtual.SMRT.*|r.Shadow.Virtual.Cache.StaticSeparate|r.Shadow.Virtual.Clipmap.WPODisableDistance|r.Shadow.Virtual.Clipmap.WPODisableDistance.LodBias|r.Shadow.Virtual.MaxPhysicalPages|r.ShadowQuality|r.MipMapLODBias|r.Nanite.Streaming.StreamingPoolSize|r.Streaming.PoolSize|r.VT.PoolSizeScale|r.DynamicGlobalIlluminationMethod|r.Lumen.*|r.SkinCache.Mode|r.Tonemapper.Sharpen|grass.DensityScale|foliage.DensityScale)
            if grep -qi "^${kv%%=*}=" "$ini"; then
                key=$(printf '%s' "${kv%%=*}" | sed 's/\./\\./g')
                sed -i "" -e "s/^$key=.*/$kv/" "$ini"; continue
            fi ;;
        esac
        grep -qi "^${kv%%=*}=" "$ini" && continue
        if grep -q '^\[SystemSettings\]' "$ini"; then
            awk -v line="$kv" '{print} /^\[SystemSettings\]/{print line}' "$ini" > "$ini.tmp" && mv "$ini.tmp" "$ini"
        else
            printf '\n[SystemSettings]\n%s\n' "$kv" >> "$ini"
        fi
    done
    [ "$ue5" = 1 ] && chmod 444 "$ini" 2>/dev/null || true
    ini_cur_stat=$(stat -f '%m:%z' "$ini" 2>/dev/null || echo "")
    [ -n "$ini_cur_stat" ] && printf '%s' "v1:$ini_cur_stat|ue5=$ue5|lumen=${D3D12METAL_LUMEN:-0}|fast=${D3D12METAL_FAST_SHADOWS:-0}|wpo=${D3D12METAL_WPO_LOD_BIAS:-1}|cvar=${D3D12METAL_UE_CVARS:-}|$kvs" > "$ini_sig_file"
}

configure_ue_hardware_profile() {
    # A reported GPU vendor is part of Unreal's hardware profile name. Rename the saved profile
    # to match the reported vendor so the game does not rerun its benchmark and wipe settings.
    [ -n "${ue_project:-}" ] || return 0
    local gus="$data/pfx/drive_c/users/steamuser/AppData/Local/$ue_project/Saved/Config/Windows/GameUserSettings.ini"
    local vend=$((${D3D12MTL_VENDOR_ID:-0x106B}))
    if [ -f "$gus" ]; then
        if grep -qE "^UserConfigHardwareProfile=.*(4203|4318|4098|32902)\r?$" "$gus" && ! grep -qE "^UserConfigHardwareProfile=.*${vend}\r?$" "$gus"; then
            perl -pi -e 's/^(UserConfigHardwareProfile=[^\r\n]*?)(4203|4318|4098|32902)(\r?)$/${1}'"$vend"'${3}/' "$gus"
        fi
    fi
}
