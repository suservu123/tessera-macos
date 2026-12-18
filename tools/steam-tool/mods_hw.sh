#!/bin/bash
# Proxy-DLL mod/localization loader and Apple Silicon GPU/CPU identity reporting.
# Sourced by tools/steam-tool/run.

configure_auto_mods() {
    local launch_exe=${1:-}
    # Auto-load Vietnamese localization & proxy-DLL mods (UE4SS, BepInEx, RED4ext, CET, etc.).
    # Wine defaults to builtin for Windows system DLLs; any known proxy DLL placed next to the game
    # executable gets native,builtin without touching d3d12/dxgi/vulkan-1.
    [ -n "${exe_dir:-}" ] || exe_dir=$(dirname "${launch_exe:-.}")
    local mod_overrides="" gd mdir f base stem wdo
    local mod_dirs=()
    if [ "${D3D12METAL_AUTO_MODS:-1}" = 1 ]; then
        [ -d "$exe_dir" ] && mod_dirs+=("$exe_dir")
        if [ -n "${game_exe:-}" ]; then
            gd=$(dirname "$game_exe")
            [ -d "$gd" ] && [ "$gd" != "$exe_dir" ] && mod_dirs+=("$gd")
        fi
        [ -d "$exe_dir/bin/x64" ] && mod_dirs+=("$exe_dir/bin/x64")
        for mdir in ${mod_dirs[@]+"${mod_dirs[@]}"}; do
            for f in "$mdir"/*.dll "$mdir"/*.DLL; do
                [ -f "$f" ] || continue
                base=$(basename "$f")
                stem=$(printf '%s' "${base%.*}" | tr '[:upper:]' '[:lower:]')
                case "$stem" in
                    dwmapi|version|winmm|dinput8|dsound|winhttp|xinput1_3|xinput1_4|xinput9_1_0|wtsapi32|uxtheme|msimg32|powrprof|cryptsp|iphlpapi|wininet|dxva2|psapi)
                        case ";$mod_overrides;" in
                            *";${stem}=n,b;"*) ;;
                            *) mod_overrides="${mod_overrides:+${mod_overrides};}${stem}=n,b" ;;
                        esac ;;
                esac
            done
        done
    fi
    # Games whose executable statically imports mscoree.dll (e.g. Black Myth: Wukong USharp
    # CLRCreateInstance) or has a CLR header fail with STATUS_DLL_NOT_FOUND (0xc0000135) if
    # steamplay-run.sh disables mscoree via its default WINEDLLOVERRIDES=mscoree,mshtml=.
    # Seek-only PE header check (~0.5 ms even on 700+ MB binaries) keeps mscoree enabled for them
    # while leaving mshtml= disabled.
    mscoree_hit=""
    local pe_cands=() pe_big base_wdo
    [ -f "$launch_exe" ] && pe_cands+=("$launch_exe")
    [ -n "${game_exe:-}" ] && [ -f "$game_exe" ] && [ "$game_exe" != "$launch_exe" ] && pe_cands+=("$game_exe")
    if { [ -z "${game_exe:-}" ] || [ "${game_exe:-}" = "$launch_exe" ]; } && [ -d "$exe_dir" ]; then
        pe_big=$(find "$exe_dir" -maxdepth 4 -iname "*.exe" -size +1M -print0 2>/dev/null | xargs -0 ls -S 2>/dev/null | head -1)
        [ -n "${pe_big:-}" ] && [ -f "$pe_big" ] && [ "$pe_big" != "$launch_exe" ] && pe_cands+=("$pe_big")
    fi
    if [ "${#pe_cands[@]}" -gt 0 ]; then
        local msc_bin="${TESSERA_TOOLS:-$SCRIPT_DIR/tessera-tools}"
        if [ -x "$msc_bin" ]; then
            mscoree_hit=$("$msc_bin" mscoree-probe "${pe_cands[@]}" 2>/dev/null || true)
        elif [ -n "${PY:-}" ]; then
            mscoree_hit=$("$PY" -I -c '
import os, struct, sys
for p in sys.argv[1:]:
    try:
        with open(p, "rb") as f:
            if f.read(2) != b"MZ": continue
            f.seek(0x3c)
            pe = struct.unpack("<I", f.read(4))[0]
            f.seek(pe)
            if f.read(4) != b"PE\0\0": continue
            hdr = f.read(20)
            if len(hdr) < 20: continue
            _, nsec, _, _, _, optsz, _ = struct.unpack("<HHIIIHH", hdr)
            opt = f.read(optsz)
            if len(opt) < 112: continue
            magic = struct.unpack_from("<H", opt, 0)[0]
            if magic == 0x20b: dd_off, ndd_off = 112, 108
            elif magic == 0x10b: dd_off, ndd_off = 96, 92
            else: continue
            num_dd = struct.unpack_from("<I", opt, ndd_off)[0]
            imp_rva = struct.unpack_from("<I", opt, dd_off + 8)[0] if num_dd > 1 and dd_off + 16 <= len(opt) else 0
            clr_rva = struct.unpack_from("<I", opt, dd_off + 14 * 8)[0] if num_dd > 14 and dd_off + 15 * 8 <= len(opt) else 0
            if clr_rva:
                print(os.path.basename(p)); break
            if not imp_rva: continue
            secs = []
            for _ in range(nsec):
                sh = f.read(40)
                if len(sh) < 40: break
                vsz, va, rsz, raw = struct.unpack_from("<IIII", sh, 8)
                secs.append((va, vsz, raw, rsz))
            def r2o(rva):
                for va, vsz, raw, rsz in secs:
                    if va <= rva < va + max(vsz, rsz): return raw + (rva - va)
                return None
            off = r2o(imp_rva)
            if off is None: continue
            hit = False
            for i in range(512):
                f.seek(off + i * 20)
                desc = f.read(20)
                if len(desc) < 20: break
                name_rva = struct.unpack_from("<I", desc, 12)[0]
                if not name_rva: break
                noff = r2o(name_rva)
                if noff is None: continue
                f.seek(noff)
                name = f.read(64).split(b"\0", 1)[0].decode("latin1", "ignore").lower()
                if name == "mscoree.dll":
                    hit = True; break
            if hit:
                print(os.path.basename(p)); break
    except Exception:
        pass
' "${pe_cands[@]}" 2>/dev/null || true)
        fi
    fi
    dotnet_core_hit=""
    wpf_hit=""
    local ddir df dbase dlow
    local dotnet_dirs=()
    [ -d "$exe_dir" ] && dotnet_dirs+=("$exe_dir")
    if [ -n "${game_exe:-}" ]; then
        gd=$(dirname "$game_exe")
        [ -d "$gd" ] && [ "$gd" != "$exe_dir" ] && dotnet_dirs+=("$gd")
    fi
    for ddir in ${dotnet_dirs[@]+"${dotnet_dirs[@]}"}; do
        for df in "$ddir"/*.dll "$ddir"/*.DLL; do
            [ -f "$df" ] || continue
            dbase=$(basename "$df")
            dlow=$(printf '%s' "$dbase" | tr '[:upper:]' '[:lower:]')
            case "$dlow" in
                coreclr.dll|hostfxr.dll)
                    [ -n "$dotnet_core_hit" ] || dotnet_core_hit="$dbase" ;;
                wpfgfx_cor3.dll|wpfgfx_v0400.dll|presentationframework.dll)
                    [ -n "$wpf_hit" ] || wpf_hit="$dbase" ;;
            esac
        done
    done
    if [ -n "$dotnet_core_hit" ]; then
        [ -n "$mscoree_hit" ] || mscoree_hit="$dotnet_core_hit"
        export DOTNET_SYSTEM_GLOBALIZATION_USENLS="${DOTNET_SYSTEM_GLOBALIZATION_USENLS:-1}"
        export DOTNET_EnableWriteXorExecute="${DOTNET_EnableWriteXorExecute:-0}"
        export COMPlus_EnableWriteXorExecute="${COMPlus_EnableWriteXorExecute:-0}"
    fi
    # WPF apps create one shared IDirect3DDevice9Ex with separate swap chains per Popup/Window.
    # mtld3d D3D9 only has one CAMetalLayer per device (ignoring secondary swap chains and dirty rects),
    # causing WPF Popups (virtual keyboard, dropdowns, tooltips) to flash onto the main window and vanish.
    # Setting HKCU\Software\Microsoft\Avalon.Graphics\DisableHWAcceleration=1 switches WPF cleanly to
    # per-HWND GDI software rendering without affecting D3D9/11/12 games launched by the app.
    if [ -n "$wpf_hit" ] && [ "${D3D12METAL_WPF_SW:-1}" = 1 ]; then
        local ureg="${compat:-${data:-}}/pfx/user.reg"
        if [ -f "$ureg" ] && ! grep -q 'Avalon\.Graphics' "$ureg" 2>/dev/null; then
            printf '\n[Software\\\\Microsoft\\\\Avalon.Graphics] 1700000000\n"DisableHWAcceleration"=dword:00000001\n' >> "$ureg" 2>/dev/null || true
        fi
    fi
    base_wdo="mscoree,mshtml="
    [ -n "$mscoree_hit" ] && base_wdo="mshtml="
    if [ -n "$mod_overrides" ] || [ -n "${DXM_EXTRA_DLLS:-}" ] || [ -n "$mscoree_hit" ]; then
        wdo="${WINEDLLOVERRIDES:-$base_wdo}"
        [ -n "$mod_overrides" ] && wdo="${wdo};${mod_overrides}"
        [ -n "${DXM_EXTRA_DLLS:-}" ] && wdo="${wdo};${DXM_EXTRA_DLLS}"
        export WINEDLLOVERRIDES="$wdo"
    fi
}

configure_apple_hw_env() {
    # Apple Silicon M-series GPU & CPU identity (preserves VendorId for DLSS / AGS hooks).
    # Cached in $R/logs/.apple_hw_cache (~160 B) so subsequent launches avoid spawning ioreg + sysctl.
    hw_cpu_name=""
    hw_cpu_mhz=""
    hw_cpu_threads=""
    if [ "${D3D12METAL_HW_ID:-1}" = 1 ]; then
        local hw_bin="${TESSERA_TOOLS:-$SCRIPT_DIR/tessera-tools}"
        local hw_script="$SCRIPT_DIR/apple_hw.py"
        local hw_cache="${R:-$HOME/projects/protium-release}/logs/.apple_hw_cache"
        if [ -s "$hw_cache" ]; then
            . "$hw_cache" 2>/dev/null || true
        else
            local hw_out=""
            if [ -x "$hw_bin" ]; then
                hw_out=$("$hw_bin" apple-hw 2>/dev/null || true)
            elif [ -f "$hw_script" ]; then
                hw_out=$("$PY" -I "$hw_script" 2>/dev/null || true)
            fi
            if [ -n "$hw_out" ]; then
                eval "$hw_out"
                mkdir -p "$(dirname "$hw_cache")" 2>/dev/null || true
                printf '%s\n' "$hw_out" > "$hw_cache" 2>/dev/null || true
            fi
        fi
        if [ -z "${D3D12MTL_GPU_NAME:-}" ] && [ -n "${APPLE_GPU_NAME:-}" ]; then
            export D3D12MTL_GPU_NAME="$APPLE_GPU_NAME"
        fi
        hw_cpu_name="${D3D12METAL_CPU_NAME:-${APPLE_CPU_NAME:-}}"
        hw_cpu_mhz="${D3D12METAL_CPU_MHZ:-${APPLE_CPU_MHZ:-}}"
        hw_cpu_threads="${D3D12METAL_CPU_THREADS:-${APPLE_CPU_THREADS:-}}"
        [ -n "$hw_cpu_name" ] && export PROCESSOR_IDENTIFIER="$hw_cpu_name"
    fi
}

prepare_apple_cpu_registry() {
    # Write tessera-cpu.reg (Windows Registry + volatile CentralProcessor keys).
    # Actual `wine reg import` runs asynchronously once $LAUNCH boots wineserver, avoiding a 5 s blocking cold-boot.
    cpu_reg_ready=""
    [ "${D3D12METAL_HW_ID:-1}" = 1 ] && [ -n "${hw_cpu_name:-}" ] || return 0
    local cpu_reg="$data/tessera-cpu.reg"
    local cpu_n=${hw_cpu_threads:-8}
    local cpu_mhz_hex cpu_esc i=0
    cpu_mhz_hex=$(printf '%08x' "${hw_cpu_mhz:-3200}" 2>/dev/null || echo 00000c80)
    cpu_esc=$(printf '%s' "$hw_cpu_name" | sed 's/\\/\\\\/g; s/"/\\"/g')
    {
        printf 'Windows Registry Editor Version 5.00\r\n\r\n'
        printf '[HKEY_LOCAL_MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment]\r\n'
        printf '"PROCESSOR_IDENTIFIER"="%s"\r\n' "$cpu_esc"
        printf '"NUMBER_OF_PROCESSORS"="%s"\r\n\r\n' "$cpu_n"
        while [ "$i" -lt "$cpu_n" ]; do
            printf '[HKEY_LOCAL_MACHINE\\HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\%d]\r\n' "$i"
            printf '"ProcessorNameString"="%s"\r\n' "$cpu_esc"
            printf '"VendorIdentifier"="Apple"\r\n'
            printf '"Identifier"="%s"\r\n' "$cpu_esc"
            printf '"~MHz"=dword:%s\r\n\r\n' "$cpu_mhz_hex"
            i=$((i + 1))
        done
        if [ -n "${wpf_hit:-}" ] && [ "${D3D12METAL_WPF_SW:-1}" = 1 ]; then
            printf '[HKEY_CURRENT_USER\\Software\\Microsoft\\Avalon.Graphics]\r\n'
            printf '"DisableHWAcceleration"=dword:00000001\r\n\r\n'
        fi
    } > "$cpu_reg"
    cpu_reg_ready="$cpu_reg"
}

import_apple_cpu_registry_async() {
    local launch_pid=${1:-}
    [ -n "${cpu_reg_ready:-}" ] && [ -f "$cpu_reg_ready" ] && [ -d "${compat:-}/pfx" ] || return 0
    local wine_bin="${WINE_INSTALL:-$STOCK}/bin/wine"
    [ -x "$wine_bin" ] || return 0
    (
        # Let steamplay-run.sh start wineserver with the session's exact fsync/dxmsync env first (~0.5-1.2 s),
        # then attach to the warm wineserver to populate CentralProcessor keys well before the game exe loads.
        sleep 1.2
        [ -n "$launch_pid" ] && ! kill -0 "$launch_pid" 2>/dev/null && exit 0
        WINEPREFIX="$compat/pfx" WINEDEBUG=-all "$wine_bin" reg import "$cpu_reg_ready" >/dev/null 2>&1 || true
    ) </dev/null >/dev/null 2>&1 &
}

apply_apple_cpu_registry() {
    prepare_apple_cpu_registry
    [ -n "${cpu_reg_ready:-}" ] || return 0
    [ -x "$wineserver" ] && WINEPREFIX="$compat/pfx" "$wineserver" -p15 2>/dev/null || true
    WINEPREFIX="$compat/pfx" WINEDEBUG=-all "${WINE_INSTALL:-$STOCK}/bin/wine" \
        reg import "$cpu_reg_ready" >/dev/null 2>&1 || true
}

apply_vietnamese_fonts() {
    # Map Windows UI/game fonts to macOS Vietnamese-capable system fonts (Latin Extended Additional).
    # Runs once per prefix (marker $data/.tessera-vi-fonts); -dxm-no-vi-fonts disables.
    [ "${D3D12METAL_VI_FONTS:-1}" = 1 ] || return 0
    [ -d "$compat/pfx" ] && [ -x "${WINE_INSTALL:-$STOCK}/bin/wine" ] || return 0
    local marker="$data/.tessera-vi-fonts"
    [ ! -f "$marker" ] || return 0
    local vi_reg="$data/tessera-vi-fonts.reg"
    local vi_bin="${TESSERA_TOOLS:-$SCRIPT_DIR/tessera-tools}"
    if [ -x "$vi_bin" ]; then
        "$vi_bin" write-vi-fonts "$vi_reg" 2>/dev/null || return 0
    else
        "$PY" -c '
import sys
out = ["Windows Registry Editor Version 5.00", ""]
subs = {
    "Segoe UI": "Helvetica Neue",
    "Calibri": "Arial",
    "Cambria": "Times New Roman",
    "Consolas": "Menlo",
    "MS Shell Dlg": "Tahoma",
    "MS Shell Dlg 2": "Tahoma",
    "MS Sans Serif": "Tahoma",
}
out.append("[HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows NT\\CurrentVersion\\FontSubstitutes]")
for k, v in subs.items():
    out.append(f"\"{k}\"=\"{v}\"")
out.append("")
links = ["Arial.ttf,Arial", "Tahoma.ttf,Tahoma", "Times New Roman.ttf,Times New Roman"]
blob = ("\0".join(links) + "\0\0").encode("utf-16-le")
hex7 = "hex(7):" + ",".join(f"{b:02x}" for b in blob)
out.append("[HKEY_LOCAL_MACHINE\\Software\\Microsoft\\Windows NT\\CurrentVersion\\FontLink\\SystemLink]")
for fam in ("Segoe UI", "Arial", "Tahoma", "Times New Roman", "Calibri", "Verdana", "Microsoft Sans Serif", "MS Shell Dlg", "MS Shell Dlg 2"):
    out.append(f"\"{fam}\"={hex7}")
out.append("")
open(sys.argv[1], "wb").write("\r\n".join(out).encode("ascii"))
' "$vi_reg" 2>/dev/null || return 0
    fi
    WINEPREFIX="$compat/pfx" WINEDEBUG=-all "${WINE_INSTALL:-$STOCK}/bin/wine" \
        reg import "$vi_reg" >/dev/null 2>&1 && printf '1\n' > "$marker" || true
}
