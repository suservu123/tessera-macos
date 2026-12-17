#!/usr/bin/env python3
"""Tessera Doctor (U5): Zero-sudo macOS environment, runtime, cache & compatibility health check."""

from __future__ import annotations

import argparse
import json
import os
import platform
import subprocess
import sys
from pathlib import Path


def run_cmd(cmd: list[str]) -> str:
    try:
        return subprocess.check_output(cmd, stderr=subprocess.DEVNULL, text=True, timeout=5).strip()
    except Exception:
        return ""


def dir_size_bytes(path: Path) -> int:
    total = 0
    if not path.exists():
        return 0
    for root, _, files in os.walk(path):
        for fn in files:
            try:
                total += (Path(root) / fn).stat().st_size
            except OSError:
                pass
    return total


def main() -> int:
    ap = argparse.ArgumentParser(description="Tessera-macos environment health diagnostics (zero sudo)")
    ap.add_argument("--json", action="store_true", help="Print JSON diagnostics")
    args = ap.parse_args()

    home = Path.home()
    protium_root = Path(os.environ.get("D3D12METAL_ROOT", str(home / "projects/protium-release")))
    checks: list[dict] = []

    def add(name: str, status: str, detail: str, fix: str = "") -> None:
        checks.append({"name": name, "status": status, "detail": detail, "fix": fix})

    # 1. Hardware & macOS / Metal 4
    macos_ver = run_cmd(["sw_vers", "-productVersion"]) or platform.mac_ver()[0]
    os_build = run_cmd(["sysctl", "-n", "kern.osversion"])
    cpu_brand = run_cmd(["sysctl", "-n", "machdep.cpu.brand_string"])
    mem_bytes = int(run_cmd(["sysctl", "-n", "hw.memsize"]) or "0")
    mem_gb = mem_bytes / (1024 ** 3)
    major = int(macos_ver.split(".")[0]) if macos_ver and macos_ver.split(".")[0].isdigit() else 0
    if major >= 26:
        add("macOS & Apple Silicon", "OK", f"macOS {macos_ver} ({os_build}), {cpu_brand}, {mem_gb:.0f} GB UMA")
    else:
        add("macOS & Apple Silicon", "FAIL", f"macOS {macos_ver} ({os_build}) — Metal 4 requires macOS 26+",
            "Upgrade to macOS 26+ (Tahoe/27.x) for Metal 4.")

    # 2. Metal Shader Converter (MSC)
    msc_path = Path(os.environ.get("D3D12MTL_MSC_PATH", "/usr/local/lib/libmetalirconverter.dylib"))
    if msc_path.exists():
        add("Metal Shader Converter", "OK", f"Found {msc_path} ({msc_path.stat().st_size // 1024} KB)")
    else:
        add("Metal Shader Converter", "FAIL", f"Missing {msc_path}",
            "Install Apple Metal Shader Converter (libmetalirconverter.dylib) into /usr/local/lib.")

    # 3. Tessera Runtimes & Core Binaries
    rt_dx12 = protium_root / "runtime-d3d12mtl"
    rt_stock = protium_root / "runtime-stock"
    required = [
        ("D3D12 Unix backend", rt_dx12 / "lib/wine/aarch64-unix/d3d12.so"),
        ("D3D12 PE DLL", rt_dx12 / "lib/wine/aarch64-windows/d3d12.dll"),
        ("D3D12Core Agility 619", rt_dx12 / "lib/wine/aarch64-windows/d3d12core.dll"),
        ("DXGI PE DLL", rt_dx12 / "lib/wine/aarch64-windows/dxgi.dll"),
        ("NGX MetalFX", rt_dx12 / "lib/wine/ngx_metalfx/nvngx.dll"),
        ("FSR MetalFX", rt_dx12 / "lib/wine/fsr_metalfx/amd_fidelityfx_dx12.dll"),
        ("NVAPI64", rt_dx12 / "lib/wine/nvapi/nvapi64.dll"),
        ("D3D11 Metal 4 winemetal", rt_stock / "lib/wine/aarch64-unix/winemetal.so"),
        ("Vulkan Metal 4 layer", rt_stock / "lib/external/libtessera_vk.dylib"),
        ("GStreamer VideoToolbox (dx12)", rt_dx12 / "lib/external/gstreamer-1.0/libgstapplemedia.dylib"),
        ("GStreamer VideoToolbox (dx11)", rt_stock / "lib/external/gstreamer-1.0/libgstapplemedia.dylib"),
    ]
    missing = [label for label, p in required if not p.exists()]
    if not missing:
        add("Tessera Runtime Binaries", "OK", f"All {len(required)} core binaries installed in {protium_root}")
    else:
        add("Tessera Runtime Binaries", "WARN", f"Missing: {', '.join(missing)}",
            "Run `make -f x64.mk test` and `make -f d3d11.mk install` / `make -f vulkan.mk install`.")

    # 4. Steam Play Compatibility Tool + NotProton Hook
    steam_base = home / "Library/Application Support/Steam/compatibilitytools.d"
    steam_tool_dirs = [
        steam_base / "tessera-macos/run",
        steam_base / "d3d12-metal/run",
        steam_base / "d3d12-metal-dx11/run",
    ]
    present_tools = [str(p.parent) for p in steam_tool_dirs if p.exists()]
    if len(present_tools) == len(steam_tool_dirs):
        add("Steam Tool Sync", "OK", f"Installed in all {len(present_tools)} Steam tool folders")
    elif present_tools:
        add("Steam Tool Sync", "WARN", f"Found in {len(present_tools)}/{len(steam_tool_dirs)} folders",
            "Run `tools/install_steam_tool.sh` to sync all folders.")
    else:
        add("Steam Tool Sync", "WARN", "Steam tool not installed in compatibilitytools.d",
            "Run `tools/install_steam_tool.sh`.")

    notproton = home / "Library/Application Support/NotProton/notproton.dylib"
    if notproton.exists():
        add("NotProton Steam Hook", "OK", f"Present ({notproton})")
    else:
        add("NotProton Steam Hook", "INFO", "NotProton not found (optional unless launching via Steam macOS UI)")

    # 5. APFS Case-Sensitivity & Path Health on Steam / Protium volumes
    steam_common = home / "Library/Application Support/Steam/steamapps/common"
    probe_dir = steam_common if steam_common.exists() else home
    try:
        # macOS <sys/unistd.h>: _PC_CASE_SENSITIVE = 11
        case_sens = os.pathconf(str(probe_dir), 11)
        path_max = os.pathconf(str(probe_dir), "PC_PATH_MAX")
        if case_sens == 1:
            add("APFS Volume Check", "WARN",
                f"{probe_dir} is CASE-SENSITIVE (PATH_MAX={path_max}) — some Windows games fail asset lookup",
                "Use a case-insensitive APFS volume for Steam libraries when possible.")
        else:
            add("APFS Volume Check", "OK", f"{probe_dir} is case-insensitive APFS (PATH_MAX={path_max})")
    except (OSError, ValueError) as e:
        add("APFS Volume Check", "INFO", f"pathconf unavailable ({e})")

    # 6. Shader/PSO Caches & macOS Metal archiveUsage.db Health (MUL-04)
    d3d12_cache = dir_size_bytes(home / "Library/Caches/d3d12mtl")
    vk_cache = dir_size_bytes(home / "Library/Caches/tessera-vk")
    total_gb = (d3d12_cache + vk_cache) / (1024 ** 3)
    cache_status = "WARN" if total_gb > 6.0 else "OK"
    add("Shader & PSO Caches", cache_status,
        f"D3D12={d3d12_cache / 1048576:.1f} MB, Vulkan={vk_cache / 1048576:.1f} MB (total {total_gb:.2f} GB)",
        "Run `python3 tools/cache_gc.py --max-gb 4` to reclaim old entries." if cache_status == "WARN" else "")

    darwin_cache = run_cmd(["getconf", "DARWIN_USER_CACHE_DIR"])
    if darwin_cache:
        db = Path(darwin_cache) / "com.apple.metal/archiveUsage.db"
        if db.exists():
            db_kb = db.stat().st_size / 1024.0
            if db_kb >= 768.0:
                add("Metal archiveUsage.db", "WARN", f"{db_kb:.0f} KB (>= 768 KB Mullion corruption risk!)",
                    "Tessera auto-cleans this on next launch; or remove it manually.")
            else:
                add("Metal archiveUsage.db", "OK", f"{db_kb:.0f} KB (healthy)")
        else:
            add("Metal archiveUsage.db", "OK", "Clean (not yet created)")

    # 7. Power & Battery Status
    batt_txt = run_cmd(["pmset", "-g", "batt"])
    if batt_txt:
        first = batt_txt.splitlines()[0]
        second = batt_txt.splitlines()[1].strip() if len(batt_txt.splitlines()) > 1 else ""
        add("Power & Battery", "OK", f"{first} | {second}")
    else:
        add("Power & Battery", "INFO", "pmset output unavailable")

    # 8. CoreAudio / Bluetooth Audio Check
    audio_txt = run_cmd(["system_profiler", "SPAudioDataType"])
    bt_warn = "Bluetooth" in audio_txt and "Default Input Device: Yes" in audio_txt
    if bt_warn:
        add("Audio & Bluetooth HFP", "WARN",
            "Bluetooth headset appears as default input device (can drop output to 16 kHz SCO mono in games)",
            "Set Built-in Microphone as macOS default input or launch with `-dxm-no-bt-hfp`.")
    else:
        add("Audio & Bluetooth HFP", "OK", "No Bluetooth HFP mic hijack detected")

    # 9. Wine Core Patches & DXMsync Check
    wineserver = rt_dx12 / "bin/wineserver"
    ntdll_so = rt_dx12 / "lib/wine/aarch64-unix/ntdll.so"
    if wineserver.exists() and ntdll_so.exists():
        raw_nt = ntdll_so.read_bytes().lower()
        has_dxmsync = b"dxmsync" in raw_nt
        add("DXMsync & Wine Runtime", "OK" if has_dxmsync else "WARN",
            f"ntdll.so DXMsync={'enabled' if has_dxmsync else 'not detected'} ({rt_dx12})")
    else:
        add("DXMsync & Wine Runtime", "WARN", f"Incomplete Wine runtime at {rt_dx12}")

    if args.json:
        print(json.dumps({"checks": checks}, indent=2))
        return 0 if all(c["status"] != "FAIL" for c in checks) else 1

    colors = {"OK": "\033[32m", "WARN": "\033[33m", "FAIL": "\033[31m", "INFO": "\033[36m"}
    reset = "\033[0m"
    use_color = sys.stdout.isatty()
    print("=== Tessera Doctor ===")
    fails = 0
    warns = 0
    for c in checks:
        st = c["status"]
        if st == "FAIL":
            fails += 1
        elif st == "WARN":
            warns += 1
        badge = f"{colors.get(st, '')}[{st:4s}]{reset}" if use_color else f"[{st:4s}]"
        print(f"  {badge} {c['name']:24s} : {c['detail']}")
        if c["fix"]:
            print(f"         -> Fix: {c['fix']}")
    print(f"Summary: {len(checks)} checks ({fails} fail, {warns} warn)")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
