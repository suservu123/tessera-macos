# d3d12mtl for x86-64 Windows programs (M3): the way real games run.
#
# x86-64 code runs through FEX inside Wine; the process is ARM64EC, so our DLLs are ARM64X
# (native ARM64 + ARM64EC halves, llvm-mingw `-marm64x`): an x86-64 game calls into the EC half,
# which runs natively. The unix side is the same arm64 d3d12.so as for wine.mk.
#
# FEX needs the Wine loader signed with Apple's restricted cross-architecture entitlement (paid
# developer account). Instead of building and signing our own, we use Protium's released,
# notarized runtime: its loader has that entitlement and disable-library-validation, so it
# loads our ad hoc-signed d3d12.so. macOS security stays fully on.
#
#   make -f x64.mk                   ARM64X DLLs + x86-64 tests
#   make -f x64.mk install           copy Protium's runtime once, put our d3d12/dxgi into the copy
#   make -f x64.mk install-crossarch stage Apple's CrossArchitecture (rosetta_xtajit) alongside FEX
#   make -f x64.mk test              run the x86-64 tests (EMU=auto|crossarch|fex)
#
# Inputs: Protium.app (release) unpacked at PROTIUM_APP, a Wine build with ARM64EC
# (refs/protium/macos/build-wine.sh with PE_MODE=msvc WINE_ARCHS=arm64ec,aarch64) for winecrt0.

PROTIUM_APP ?= $(HOME)/projects/protium-release/Protium.app
RUNTIME ?= $(HOME)/projects/protium-release/runtime-d3d12mtl
WINE_BUILD ?= $(HOME)/projects/proton-macos-build/wine-arm64ec
TOOLCHAIN ?= $(HOME)/projects/proton-macos-toolchain/llvm-mingw-20261020-ucrt-macos-universal
DXH := third_party/DirectX-Headers
B := build/x64

EC_CXX := $(TOOLCHAIN)/bin/arm64ec-w64-mingw32-clang++ -marm64x
X64_CXX := $(TOOLCHAIN)/bin/x86_64-w64-mingw32-clang++ -fms-hotpatch
PE_CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
               -Iinclude -Isrc/frontend -I$(DXH)/include -I$(DXH)/include/directx -DWIN32_LEAN_AND_MEAN
WINEBUILD := $(WINE_BUILD)/tools/winebuild/winebuild
# winecrt0 (unix-call setup, __wine_unix_call_arm64ec) and ntdll, both halves of ARM64X
WINELIBS := -L$(WINE_BUILD)/dlls/winecrt0/arm64ec-windows -L$(WINE_BUILD)/dlls/ntdll/arm64ec-windows \
            -L$(WINE_BUILD)/dlls/winecrt0/aarch64-windows -L$(WINE_BUILD)/dlls/ntdll/aarch64-windows -lwinecrt0 -lntdll

FRONTEND_COMMON_SRC := src/frontend/device.cpp src/frontend/objects.cpp src/frontend/cmdlist.cpp src/frontend/pipeline.cpp \
                       src/frontend/descriptors.cpp src/frontend/device_ext.cpp src/frontend/features.cpp src/frontend/indirect.cpp \
                       src/frontend/swapchain.cpp src/dxgi/dxgi_fullscreen.cpp src/frontend/present_gdi.cpp src/frontend/dxbc_validate.cpp src/frontend/pipeline_library.cpp \
                       src/frontend/fence.cpp src/frontend/tiled.cpp src/frontend/render_pass.cpp \
                       src/frontend/format_caps.cpp src/frontend/view_validate.cpp \
                       src/frontend/bundle.cpp src/frontend/rootsig_deserialize.cpp src/frontend/heap_import.cpp src/frontend/device_v11_v15.cpp src/frontend/query_stats.cpp src/frontend/rootsig_cover.cpp src/frontend/castable_validate.cpp src/frontend/desc_sidecar.cpp src/frontend/feedback.cpp src/frontend/shared_handle.cpp src/frontend/d3d11on12_export.cpp src/frontend/dxil_rdat.cpp src/frontend/state_object.cpp
FRONTEND_SRC := $(FRONTEND_COMMON_SRC) src/wine/pe_main.cpp
FRONTEND_X64_SRC := $(FRONTEND_COMMON_SRC) src/wine/pe_x64_frontend.cpp
HEADERS := $(wildcard include/*.h src/common/*.hpp src/frontend/*.hpp src/dxgi/*.hpp src/wine/*.hpp tests/*.hpp)

DLL := $(B)/d3d12.dll
X64_FRONTEND_DLL := $(B)/d3d12x64.dll
CORE_DLL := $(B)/d3d12core.dll
# HDR for games that ask AMD's AGS 5.0.x (Elden Ring) instead of DXGI
AGS_MTL := $(B)/ags_metal/amd_ags_x64.dll
# MetalFX behind the DLSS settings: an NGX core (nvngx.dll) for games built with the DLSS SDK (Super Resolution only)
NGX_MFX := $(B)/ngx_metalfx/nvngx.dll
# MetalFX + DXM-FG behind AMD FidelityFX / FSR 3.1 (amd_fidelityfx_dx12.dll)
FSR_MFX := $(B)/fsr_metalfx/amd_fidelityfx_dx12.dll
# NVAPI for NVIDIA Streamline (DLSS frame generation, Reflex) on the GPU reported as NVIDIA
NVAPI := $(B)/nvapi/nvapi64.dll
DXGI := $(B)/dxgi.dll
D3D11_PE_DLLS := build/d3d11_pe/winemetal.dll build/d3d11_pe/dxgm.dll build/d3d11_pe/d3d11.dll build/d3d11_pe/d3d10core.dll
SO := build/wine/aarch64-unix/d3d12.so
D3D11_SO := build/d3d11-d3d10/winemetal.so
VK_SO := build/vulkan/libtessera_vk.dylib
TESTS := $(B)/tests/m1a_clear_readback.exe $(B)/tests/m1_triangle.exe $(B)/tests/m1c_window.exe \
         $(B)/tests/m2_compute.exe $(B)/tests/m2_texture.exe $(B)/tests/m2_mesh.exe $(B)/tests/m3_compat.exe $(B)/tests/m3_indirect.exe $(B)/tests/m3_formats.exe \
         $(B)/tests/m4_meshshader.exe $(B)/tests/m4_nvapi.exe $(B)/tests/m4_dualsrc.exe \
         $(B)/tests/m4_enhanced_barriers.exe $(B)/tests/m4_tiled_resources.exe $(B)/tests/m4_denoiser.exe $(B)/tests/m4_stagebarrier.exe $(B)/tests/m4_vrs_pred.exe $(B)/tests/m4_uma_texture.exe $(B)/tests/m4_phase2_core.exe
RT_TEST := $(B)/tests/m4_raytracing.exe
SHADER_HEADERS := build/shaders/triangle_vs.h build/shaders/triangle_ps.h build/shaders/compute_cs.h \
                  build/shaders/texture_vs.h build/shaders/texture_ps.h build/shaders/mesh_vs.h build/shaders/mesh_ps.h \
                  build/shaders/compat_vs.h build/shaders/compat_ps.h build/shaders/compat_rs.h \
                  build/shaders/formats_cs.h build/shaders/layered_vs.h build/shaders/layered_ps.h build/shaders/uavtex_cs.h build/shaders/wave_cs66.h build/shaders/uavread_cs.h build/shaders/uav3d_cs.h build/shaders/stencilread_cs.h build/shaders/tilecount_cs.h \
                  build/shaders/meshshader_as.h build/shaders/meshshader_ms.h build/shaders/meshshader_ms1.h build/shaders/meshshader_ps.h \
                  build/shaders/meshshader_as68.h build/shaders/meshshader_ms68.h build/shaders/meshshader_ms1_68.h build/shaders/meshshader_ps68.h \
                  build/shaders/dualsrc_vs.h build/shaders/dualsrc_ps.h build/shaders/dualsrc_ps1.h \
                  build/shaders/fullscreen_vs.h build/shaders/fullscreen_ps.h build/shaders/listinc_cs.h build/shaders/rayquery_cs65.h build/shaders/phase2_opt_cs.h

all: $(DLL) $(X64_FRONTEND_DLL) $(CORE_DLL) $(DXGI) $(D3D11_PE_DLLS) $(TESTS) $(RT_TEST) $(AGS_MTL) $(NGX_MFX) $(FSR_MFX) $(NVAPI) $(D3D11_SO) $(VK_SO) $(B)/tests/m4_ngx.exe $(B)/tests/m4_fsr.exe

$(DLL): $(FRONTEND_SRC) $(HEADERS) src/wine/d3d12.def
	@mkdir -p $(dir $@)
	$(EC_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(FRONTEND_SRC) src/wine/d3d12.def $(WINELIBS) -lgdi32
	$(WINEBUILD) --builtin $@

$(CORE_DLL): $(FRONTEND_X64_SRC) $(HEADERS) src/wine/d3d12core.def
	@mkdir -p $(dir $@)
	$(X64_CXX) $(PE_CXXFLAGS) -O3 -msse4.2 -shared -static -o $@ $(FRONTEND_X64_SRC) src/wine/d3d12core.def -lgdi32

$(X64_FRONTEND_DLL): $(CORE_DLL)
	@mkdir -p $(dir $@)
	cp $< $@

DXGI_SRC := src/dxgi/dxgi.cpp src/dxgi/dxgi_output.cpp src/dxgi/dxgi_dxmt_bridge.cpp src/dxgi/dxgi_dxmt_swapchain.cpp src/dxgi/dxgi_config.cpp src/dxgi/dxgi_fullscreen.cpp src/dxgi/dxgi_buffers.cpp
$(DXGI): $(DXGI_SRC) src/dxgi/dxgi.def $(HEADERS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(DXGI_SRC) src/dxgi/dxgi.def -lgdi32 -Wl,--out-implib,$(B)/libdxgi.a
	$(WINEBUILD) --builtin $@

$(B)/.d3d11_pe.stamp: $(DXGI) FORCE
	@mkdir -p $(dir $@)
	$(MAKE) -f d3d11_pe.mk all
	@touch $@

$(D3D11_PE_DLLS): $(B)/.d3d11_pe.stamp ;

# The unix libraries come from wine.mk and d3d11.mk; always ask them (they rebuild only what changed).
$(SO): FORCE
	$(MAKE) -f wine.mk $@
$(D3D11_SO): FORCE
	$(MAKE) -f d3d11.mk $@
$(VK_SO): FORCE
	$(MAKE) -f vulkan.mk $@
FORCE:

# x86-64 test programs: they link mingw's own d3d12/dxgi import libraries, like a game would.
$(B)/tests/internal/%.exe: tests/internal/%.cpp tests/internal/int_common.hpp $(HEADERS)
	@mkdir -p $(dir $@)
	$(X64_CXX) $(PE_CXXFLAGS) -static -o $@ $< -ld3d12 -ldxgi -lpsapi -luuid -lgdi32 -luser32

$(B)/tests/%.exe: tests/%.cpp $(SHADER_HEADERS) $(HEADERS)
	@mkdir -p $(dir $@)
	$(X64_CXX) $(PE_CXXFLAGS) -Ibuild/shaders -static -o $@ $< -ld3d12 -ldxgi

build/shaders/%.h:
	$(MAKE) $@

install: $(DLL) $(X64_FRONTEND_DLL) $(CORE_DLL) $(DXGI) $(D3D11_PE_DLLS) $(SO) $(D3D11_SO) $(VK_SO) $(AGS_MTL) $(NGX_MFX) $(FSR_MFX) $(NVAPI)
	@test -d $(RUNTIME) || { cp -R $(PROTIUM_APP)/Contents/SharedSupport/runtime $(RUNTIME) && echo "copied Protium's runtime to $(RUNTIME)"; }
	@lib=$(RUNTIME)/lib/wine; \
	  for f in d3d12 d3d12core dxgi winemetal d3d11 d3d10core; do [ ! -f $$lib/aarch64-windows/$$f.dll ] || test -f $$lib/aarch64-windows/$$f.dll.protium || cp $$lib/aarch64-windows/$$f.dll $$lib/aarch64-windows/$$f.dll.protium; done; \
	  rm -f $$lib/aarch64-windows/dxgi_dxmt.dll $$lib/aarch64-windows/wmorig.dll; \
	  cp $(DLL) $(X64_FRONTEND_DLL) $(CORE_DLL) $(DXGI) $(D3D11_PE_DLLS) $$lib/aarch64-windows/ && rm -f $$lib/aarch64-unix/d3d12.so && cp $(SO) $$lib/aarch64-unix/d3d12.so && echo "installed unified ARM64X d3d12 + d3d11 + d3d10core + dxgi + dxgm + winemetal into $$lib"; \
	  [ -z "$(PREFIX)" ] || [ ! -d "$(PREFIX)/drive_c/windows/system32" ] || cp -f build/d3d11_pe/dxgm.dll "$(PREFIX)/drive_c/windows/system32/"; \
	  [ -z "$(PREFIX)" ] || rm -f "$(PREFIX)/drive_c/windows/system32/wmorig.dll"; \
	  if [ -f build/dxc/lib/libdxilconv.dylib ]; then rm -f $$lib/aarch64-unix/libdxilconv.dylib && cp build/dxc/lib/libdxilconv.dylib $$lib/aarch64-unix/ && echo "installed libdxilconv.dylib (DXBC -> DXIL)"; fi; \
	  if [ -f build/dxc/lib/libdxcompiler.dylib ]; then rm -f $$lib/aarch64-unix/libdxcompiler.dylib && cp build/dxc/lib/libdxcompiler.dylib $$lib/aarch64-unix/ && echo "installed libdxcompiler.dylib (64-bit atomic emulation)"; fi; \
	  rm -rf $$lib/ffx_metalfx $$lib/xess_metalfx; \
	  mkdir -p $$lib/ags_metal && cp $(AGS_MTL) $$lib/ags_metal/ && echo "installed the AGS (HDR) DLL"; \
	  mkdir -p $$lib/ngx_metalfx && cp $(NGX_MFX) $$lib/ngx_metalfx/ && echo "installed the MetalFX NGX core (DLSS -> MetalFX)"; \
	  mkdir -p $$lib/fsr_metalfx && cp $(FSR_MFX) $$lib/fsr_metalfx/ && echo "installed the MetalFX FSR hook (FSR 3.1 -> MetalFX/DXM-FG)"; \
	  mkdir -p $$lib/nvapi && cp $(NVAPI) $$lib/nvapi/ && echo "installed nvapi64.dll (Streamline on the NVIDIA-reported GPU)"
	@for rt in "$(RUNTIME)" "$(dir $(patsubst %/,%,$(RUNTIME)))runtime-stock"; do \
	  unixdir="$$rt/lib/wine/aarch64-unix"; \
	  if [ -f "$$unixdir/winemetal.so" ]; then \
	    if [ ! -f "$$unixdir/winemetal.so.protium" ]; then \
	      if LC_ALL=C grep -q -a -E "d3d11-d3d10:" "$$unixdir/winemetal.so"; then \
	        echo "ERROR: $$unixdir/winemetal.so is already a forwarder and winemetal.so.protium is missing!" >&2; exit 1; \
	      fi; \
	      cp "$$unixdir/winemetal.so" "$$unixdir/winemetal.so.protium"; \
	    fi; \
	    rm -f "$$unixdir/winemetal.so" && cp $(D3D11_SO) "$$unixdir/winemetal.so" && ln -sf winemetal.so "$$unixdir/wmorig.so" && echo "installed d3d11-d3d10 (Metal 4 winemetal.so) into $$unixdir"; \
	  fi; \
	done
	$(MAKE) -f vulkan.mk install RUNTIME="$(RUNTIME)"
	@if [ -d "$(RUNTIME)/lib/external/CrossArchitecture.framework" ] || ls "$(HOME)/Desktop/GPTK"/Evaluation*4.0*.dmg "$(HOME)/Downloads"/Evaluation*4.0*.dmg >/dev/null 2>&1; then \
	  ./tools/install_crossarch.sh --runtime "$(RUNTIME)" || true; \
	fi

install-crossarch:
	./tools/install_crossarch.sh --runtime "$(RUNTIME)" $(if $(DMG),--dmg "$(DMG)",)

PREFIX := $(HOME)/projects/protium-release/prefix-d3d12mtl
EMU ?= auto
test: install $(TESTS) $(RT_TEST) $(B)/tests/m4_ngx.exe $(B)/tests/m4_fsr.exe
	@if [ "$(EMU)" = crossarch ] || { [ "$(EMU)" = auto ] && [ -f "$(RUNTIME)/lib/wine/aarch64-unix/libcrossarchitecture.so" ]; }; then \
	  ./tools/install_crossarch.sh --runtime "$(RUNTIME)" --prefix "$(PREFIX)" --emu crossarch; \
	elif [ "$(EMU)" = fex ]; then \
	  ./tools/install_crossarch.sh --runtime "$(RUNTIME)" --prefix "$(PREFIX)" --emu fex; \
	fi
	@for t in $(TESTS); do \
	  echo "== $$t (x86-64)"; \
	  WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINEDLLOVERRIDES="mscoree=;mshtml=" D3D12MTL_PRESENT_PROBE=1 \
	    MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $$t || exit 1; \
	  WINEPREFIX=$(PREFIX) $(RUNTIME)/bin/wineserver -w; \
	done
	@echo "== $(RT_TEST) (x86-64, D3D12MTL_RAYTRACING=1)"
	@WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINEDLLOVERRIDES="mscoree=;mshtml=" D3D12MTL_RAYTRACING=1 \
	  MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $(RT_TEST) || exit 1
	@WINEPREFIX=$(PREFIX) $(RUNTIME)/bin/wineserver -w
	@echo "== m1c_window with a stuck present queue (D3D12MTL_TEST_PQ_STALL=100: the present watchdog)"
	@WINEPREFIX=$(PREFIX) WINEDEBUG=-all D3D12MTL_TEST_PQ_STALL=100 MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $(B)/tests/m1c_window.exe || exit 1
	@echo "== m1c_window in a window twice the back buffer (D3D12MTL_UPSCALE=1: MetalFX spatial upscale)"
	@WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINE_MAC_RETINA=0 M1C_WINDOW_SCALE=2 D3D12MTL_ANR_FG=-1 D3D12MTL_UPSCALE=1 D3D12MTL_LOG=1 D3D12MTL_PRESENT_PROBE=1 MTL_DEBUG_LAYER=1 \
	  $(RUNTIME)/bin/wine $(B)/tests/m1c_window.exe > $(B)/m1c_up.log 2>&1; r=$$?; grep -E "passed|FAIL|upscale:|probe" $(B)/m1c_up.log; \
	  [ $$r = 0 ] && grep -q "upscale: MetalFX spatial + DXM-SR 640x480 -> 1280x960 .*: ok" $(B)/m1c_up.log || exit 1
	@echo "== m4_ngx (DLSS -> MetalFX through our NGX core; kept last: run before the window tests, the upscale window test lost its log line, cause not found)"
	@cp -f $(NGX_MFX) $(B)/tests/nvngx.dll
	@WINEPREFIX=$(PREFIX) WINEDEBUG=-all MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $(B)/tests/m4_ngx.exe || exit 1
	@echo "== m4_fsr (FSR 3.1 -> MetalFX/DXM-FG through our FidelityFX hook)"
	@cp -f $(FSR_MFX) $(B)/tests/amd_fidelityfx_dx12.dll
	@WINEPREFIX=$(PREFIX) WINEDEBUG=-all MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $(B)/tests/m4_fsr.exe || exit 1

INTERNAL_TESTS := $(B)/tests/internal/int_shaders.exe $(B)/tests/internal/int_atomic64_geom.exe \
                  $(B)/tests/internal/int_metal4_passes.exe $(B)/tests/internal/int_cache_archive.exe \
                  $(B)/tests/internal/int_diagnostics.exe

test-internal: install $(INTERNAL_TESTS)
	@for t in $(INTERNAL_TESTS); do \
	  for m in dxil dxbc; do \
	    echo "== $$t [$$m]"; \
	    if [ "$$t" = "$(B)/tests/internal/int_cache_archive.exe" ]; then \
	      rm -rf "$(CURDIR)/$(B)/tmp_int_sc_cache"; mkdir -p "$(CURDIR)/$(B)/tmp_int_sc_cache"; \
	      WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINEDLLOVERRIDES="d3dcompiler_47=n,b;dxcompiler=n;dxil=n;mscoree=;mshtml=" \
	        D3D12MTL_CACHE_DIR="$(CURDIR)/$(B)/tmp_int_sc_cache" MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $$t $$m || exit 1; \
	      rm -rf "$(CURDIR)/$(B)/tmp_int_sc_cache"; \
	    elif [ "$$t" = "$(B)/tests/internal/int_diagnostics.exe" ]; then \
	      WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINEDLLOVERRIDES="d3dcompiler_47=n,b;dxcompiler=n;dxil=n;mscoree=;mshtml=" \
	        MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $$t $$m > $(B)/int_diag.log 2>&1; r=$$?; \
	      cat $(B)/int_diag.log; \
	      [ $$r = 0 ] && grep -q "d3d12mtl error:" $(B)/int_diag.log || exit 1; \
	    else \
	      WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINEDLLOVERRIDES="d3dcompiler_47=n,b;dxcompiler=n;dxil=n;mscoree=;mshtml=" \
	        MTL_DEBUG_LAYER=1 $(RUNTIME)/bin/wine $$t $$m || exit 1; \
	    fi; \
	    WINEPREFIX=$(PREFIX) $(RUNTIME)/bin/wineserver -w; \
	  done; \
	done

clean:
	rm -rf $(B)

.PHONY: all install install-crossarch test test-internal clean

$(NGX_MFX): src/ngx_metalfx/nvngx.cpp include/d3d12mtl_metalfx.h include/d3d12mtl_abi.h
	@mkdir -p $(dir $@) $(B)/tests
	$(X64_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $<
	cp $@ $(B)/tests/nvngx.dll   # m4_ngx loads it from its own folder

$(FSR_MFX): src/fsr_metalfx/fsr_hook.cpp src/fsr_metalfx/ffx_abi.h src/fsr_metalfx/amd_fidelityfx_dx12.def include/d3d12mtl_metalfx.h include/d3d12mtl_abi.h
	@mkdir -p $(dir $@) $(B)/tests
	$(X64_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $< src/fsr_metalfx/amd_fidelityfx_dx12.def -ldxgi
	cp $@ $(B)/tests/amd_fidelityfx_dx12.dll

$(NVAPI): src/nvapi/nvapi.cpp src/common/reflex_pacer.hpp
	@mkdir -p $(dir $@) $(B)/tests
	$(X64_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $<
	cp $@ $(B)/tests/nvapi64.dll   # m4_nvapi loads it from its own folder

$(AGS_MTL): src/ags_metal/ags.cpp
	@mkdir -p $(dir $@)
	$(X64_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $< -ldxgi
