# d3d12mtl under Wine (M1b): d3d12.dll (PE, aarch64-windows, llvm-mingw) + d3d12.so (unixlib,
# arm64 Mach-O), installed over Wine's own d3d12 in a Wine install made by Protium's
# macos/build-wine.sh.
#
#   make -f wine.mk            build build/wine/{aarch64-windows/d3d12.dll,aarch64-unix/d3d12.so}
#                              and the aarch64 Windows test programs
#   make -f wine.mk install    make Wine's install tree (once) and put our d3d12 into it
#   make -f wine.mk test       run the tests under that Wine, in a prefix of their own
#
# Wine searches its own lib/wine before WINEDLLPATH, so ours has to replace Wine's d3d12 there
# (as Protium's bundle-wine.sh does for vkd3d-proton). Wine's originals are kept as *.dll.wine.
# Our dxgi.dll replaces Wine's too (D3D12 swap chains); Wine's d3d11 does not work with it.

WINE_BUILD ?= $(HOME)/projects/proton-macos-build/wine-aarch64
WINE_INSTALL ?= $(HOME)/projects/proton-macos-build/install-aarch64
TOOLCHAIN ?= $(HOME)/projects/proton-macos-toolchain/llvm-mingw-20261020-ucrt-macos-universal
DXH := third_party/DirectX-Headers
B := build/wine

PE_CXX := $(TOOLCHAIN)/bin/aarch64-w64-mingw32-clang++
PE_CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
               -Iinclude -Isrc/frontend -I$(DXH)/include -I$(DXH)/include/directx -DWIN32_LEAN_AND_MEAN
WINEBUILD := $(WINE_BUILD)/tools/winebuild/winebuild
WINELIBS := -L$(WINE_BUILD)/dlls/winecrt0/aarch64-windows -L$(WINE_BUILD)/dlls/ntdll/aarch64-windows -lwinecrt0 -lntdll

UNIX_CXX := clang++
UNIX_FLAGS := -std=c++20 -O2 -g -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Iinclude -I/usr/local/include \
              -fvisibility=hidden -mmacosx-version-min=27.0

FRONTEND_SRC := src/frontend/device.cpp src/frontend/objects.cpp src/frontend/cmdlist.cpp src/frontend/pipeline.cpp \
                src/frontend/descriptors.cpp src/frontend/device_ext.cpp src/frontend/features.cpp src/frontend/indirect.cpp \
                src/frontend/swapchain.cpp src/frontend/dxbc_validate.cpp src/frontend/pipeline_library.cpp \
                src/frontend/fence.cpp src/frontend/tiled.cpp src/frontend/render_pass.cpp \
                src/frontend/format_caps.cpp src/frontend/view_validate.cpp src/wine/pe_main.cpp
BACKEND_SRC := src/backend/backend.mm src/backend/metalfx.mm src/backend/dxmfsr.mm src/backend/raytracing.mm src/backend/resources.mm src/backend/shader.mm src/backend/present.mm src/backend/framegen.mm src/backend/anr_runtime.mm src/backend/dxm_fg_next.mm src/backend/nanite.mm src/backend/peek.mm src/backend/hud.mm src/backend/pacing.mm src/backend/dxil_patch.cpp src/backend/dxil_lower_msc.cpp src/backend/compiler_guard.cpp src/wine/unixlib.cpp
DXIL_PATCH_RS_A := rust/dxil-patch-ffi/target/release/libdxil_patch_ffi.a
DXIL_PATCH_RS_SRC := $(wildcard rust/dxil-patch-rs/Cargo.toml rust/dxil-patch-rs/src/*.rs rust/dxil-ir-passes/Cargo.toml rust/dxil-ir-passes/src/*.rs rust/dxil-patch-ffi/Cargo.toml rust/dxil-patch-ffi/src/*.rs rust/dxil-patch-ffi/include/*.h)
HEADERS := $(wildcard include/*.h src/common/*.hpp src/frontend/*.hpp src/backend/*.hpp src/backend/*.inc src/dxgi/*.hpp)

DLL := $(B)/aarch64-windows/d3d12.dll
CORE_DLL := $(B)/aarch64-windows/d3d12core.dll
SO := $(B)/aarch64-unix/d3d12.so
DXGI := $(B)/aarch64-windows/dxgi.dll
TESTS := $(B)/tests/m1a_clear_readback.exe $(B)/tests/m1_triangle.exe $(B)/tests/m1c_window.exe \
         $(B)/tests/m2_compute.exe $(B)/tests/m2_texture.exe $(B)/tests/m2_mesh.exe $(B)/tests/m3_compat.exe $(B)/tests/m3_indirect.exe $(B)/tests/m3_formats.exe

all: $(DLL) $(CORE_DLL) $(SO) $(DXGI) $(TESTS)

$(DLL): $(FRONTEND_SRC) $(HEADERS) src/wine/d3d12.def
	@mkdir -p $(dir $@)
	$(PE_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(FRONTEND_SRC) src/wine/d3d12.def $(WINELIBS) \
	  -Wl,--out-implib,$(B)/libd3d12.a
	$(WINEBUILD) --builtin $@

$(CORE_DLL): src/wine/d3d12core.cpp src/wine/d3d12core.def
	@mkdir -p $(dir $@)
	$(PE_CXX) $(PE_CXXFLAGS) -shared -static -o $@ src/wine/d3d12core.cpp src/wine/d3d12core.def
	$(WINEBUILD) --builtin $@

DXGI_SRC := src/dxgi/dxgi.cpp src/dxgi/dxgi_output.cpp src/dxgi/dxgi_dxmt_bridge.cpp
$(DXGI): $(DXGI_SRC) src/dxgi/dxgi.def $(HEADERS)
	@mkdir -p $(dir $@)
	$(PE_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(DXGI_SRC) src/dxgi/dxgi.def
	$(WINEBUILD) --builtin $@

$(DXIL_PATCH_RS_A): $(DXIL_PATCH_RS_SRC)
	PATH="/opt/homebrew/opt/rustup/bin:/opt/homebrew/bin:$$HOME/.cargo/bin:$$PATH" MACOSX_DEPLOYMENT_TARGET=27.0 cargo build --release --manifest-path rust/dxil-patch-ffi/Cargo.toml

$(SO): $(BACKEND_SRC) $(HEADERS) $(DXIL_PATCH_RS_A)
	@mkdir -p $(dir $@)
	$(UNIX_CXX) $(UNIX_FLAGS) -dynamiclib -install_name @rpath/d3d12.so -o $@ $(BACKEND_SRC) $(DXIL_PATCH_RS_A) \
	  -framework Metal -framework MetalFX -framework Foundation -framework QuartzCore -framework CoreGraphics -framework IOKit

SHADER_HEADERS := build/shaders/triangle_vs.h build/shaders/triangle_ps.h build/shaders/compute_cs.h \
                  build/shaders/texture_vs.h build/shaders/texture_ps.h \
                  build/shaders/mesh_vs.h build/shaders/mesh_ps.h \
                  build/shaders/compat_vs.h build/shaders/compat_ps.h build/shaders/compat_rs.h \
                  build/shaders/formats_cs.h build/shaders/layered_vs.h build/shaders/layered_ps.h build/shaders/uavtex_cs.h build/shaders/wave_cs66.h build/shaders/uavread_cs.h build/shaders/uav3d_cs.h build/shaders/stencilread_cs.h build/shaders/tilecount_cs.h
$(B)/tests/%.exe: tests/%.cpp $(DLL) $(SHADER_HEADERS)
	@mkdir -p $(dir $@)
	$(PE_CXX) $(PE_CXXFLAGS) -Ibuild/shaders -static -o $@ $< -L$(B) -ld3d12 -ldxgi

build/shaders/%.h:
	$(MAKE) $@

install: $(DLL) $(CORE_DLL) $(SO) $(DXGI)
	@test -f $(WINE_INSTALL)/lib/wine/aarch64-unix/ntdll.so || PATH="$(TOOLCHAIN)/bin:$$PATH" $(MAKE) -C $(WINE_BUILD) install
	@lib=$(WINE_INSTALL)/lib/wine; \
	  test -f $$lib/aarch64-windows/d3d12.dll.wine || cp $$lib/aarch64-windows/d3d12.dll $$lib/aarch64-windows/d3d12.dll.wine; \
	  test -f $$lib/aarch64-windows/dxgi.dll.wine || cp $$lib/aarch64-windows/dxgi.dll $$lib/aarch64-windows/dxgi.dll.wine; \
	  cp $(DLL) $$lib/aarch64-windows/d3d12.dll && cp $(CORE_DLL) $$lib/aarch64-windows/d3d12core.dll && cp $(SO) $$lib/aarch64-unix/d3d12.so && \
	  cp $(DXGI) $$lib/aarch64-windows/dxgi.dll && \
	  echo "installed d3d12mtl + d3d12core into $$lib"

# Mono and Gecko are off: their install prompt cannot show here and stalls wineboot for minutes.
PREFIX := $(abspath $(B)/prefix)
test: install $(TESTS)
	@for t in $(TESTS); do \
	  echo "== $$t"; \
	  WINEPREFIX=$(PREFIX) WINEDEBUG=-all WINEDLLOVERRIDES="mscoree=;mshtml=" D3D12MTL_PRESENT_PROBE=1 \
	    MTL_DEBUG_LAYER=1 $(WINE_INSTALL)/bin/wine $$t || exit 1; \
	  WINEPREFIX=$(PREFIX) $(WINE_INSTALL)/bin/wineserver -w; \
	done

clean:
	rm -rf $(B)

.PHONY: all install test clean
