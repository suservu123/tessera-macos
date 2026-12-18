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
                src/frontend/swapchain.cpp src/dxgi/dxgi_fullscreen.cpp src/frontend/present_gdi.cpp src/frontend/dxbc_validate.cpp src/frontend/pipeline_library.cpp \
                src/frontend/fence.cpp src/frontend/tiled.cpp src/frontend/render_pass.cpp \
                src/frontend/format_caps.cpp src/frontend/view_validate.cpp \
                src/frontend/bundle.cpp src/frontend/rootsig_deserialize.cpp src/frontend/heap_import.cpp src/frontend/device_v11_v15.cpp src/frontend/query_stats.cpp src/frontend/rootsig_cover.cpp src/frontend/castable_validate.cpp src/frontend/desc_sidecar.cpp src/frontend/feedback.cpp src/frontend/shared_handle.cpp src/frontend/d3d11on12_export.cpp src/frontend/dxil_rdat.cpp src/frontend/state_object.cpp src/wine/pe_main.cpp
BACKEND_SRC := src/backend/backend.mm src/backend/depth_copy.mm src/backend/depth_bounds.mm src/backend/rgb32_copy.mm src/backend/resolve_compute.mm src/backend/pred_ops.mm src/backend/min_lod_shadow.mm src/backend/bc_cast_shadow.mm src/backend/bc_snorm_shadow.mm src/backend/vb_bounds.mm src/backend/metalfx.mm src/backend/metalfx_async.mm src/backend/ps_rootconst_spec.mm src/backend/memory_keeper.mm src/backend/pso_batch_promote.mm src/backend/pso_qos.mm src/backend/gpu_guard.mm src/backend/dead_draw_elide.mm src/backend/rt_pool.mm src/backend/vblank_sync.mm src/backend/fps_anomaly.mm src/backend/mv_convert.mm src/backend/dxmfsr.mm src/backend/fsr4_lite.mm src/backend/raytracing.mm src/backend/dxr_pipeline.mm src/backend/resources.mm src/backend/shader.mm src/backend/present.mm src/backend/framegen.mm src/backend/anr_runtime.mm src/backend/dxm_fg_next.mm src/backend/nanite.mm src/backend/peek.mm src/backend/diag_capture.mm src/backend/hud.mm src/backend/pacing.mm src/backend/dxil_patch.cpp src/backend/dxil_lower_msc.cpp src/backend/dxil_conformance_passes.cpp src/backend/dxil_atomic64_buf.cpp src/backend/dxil_atomic64_full.cpp src/backend/atomic64_locks.mm src/backend/sampler_feedback.mm src/backend/dxil_wave64.cpp src/backend/dxil_viewport_idx.cpp src/backend/dxil_patch_id.cpp src/backend/dxil_inline_calls.cpp src/backend/dxil_msaa_emu.cpp src/backend/dxil_float_blend.cpp src/backend/dxil_vtx_norm.cpp src/backend/dxil_cmp_sample.cpp src/backend/dxil_null_uav_guard.cpp src/backend/dxil_dxr_reporthit.cpp src/backend/dxil_view_id.cpp src/backend/dxil_ps_msaa_uav.cpp src/backend/dxil_early_depth.cpp src/backend/desc_sidecar_bk.mm src/backend/dxil_desc_sidecar.cpp src/backend/dxil_sampler_sidecar.cpp src/backend/dxil_feedback.cpp src/backend/dxil_vrs.cpp src/backend/vrs_tier2.mm src/backend/shared_sync.mm src/backend/metal_interop_d3d12.mm src/backend/depth_bias_emu.mm src/backend/viewport_reach.mm src/backend/msaa_sample_pos.mm src/backend/tir_forced_samples.mm src/backend/tess_ref.mm src/backend/dxil_tess_ref.cpp src/backend/dxil_point_gs_vs.cpp src/backend/dxil_coherent_loop.cpp src/backend/dxil_psout_cast.cpp src/backend/dxil_d24_quant.cpp src/backend/dxil_gs_limit.cpp src/backend/dxil_gs_point_emit.cpp src/backend/dxil_mesh_grid.cpp src/backend/dxil_raw_load_split.cpp src/backend/dxil_cull_prim.cpp src/backend/dxil_raster_line.cpp src/backend/dxil_conservative.cpp src/backend/dxil_so_gs.cpp src/backend/dxil_wave_helpers.cpp src/backend/dxil_sm67.cpp src/backend/dxil_denorm_preserve.cpp src/backend/ia_strip_expand.mm src/backend/so_runtime.mm src/backend/pstat_runtime.mm src/backend/compiler_guard.cpp src/wine/unixlib.cpp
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
	$(PE_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(FRONTEND_SRC) src/wine/d3d12.def $(WINELIBS) -lgdi32 \
	  -Wl,--out-implib,$(B)/libd3d12.a
	$(WINEBUILD) --builtin $@

$(CORE_DLL): src/wine/d3d12core.cpp src/wine/d3d12core.def
	@mkdir -p $(dir $@)
	$(PE_CXX) $(PE_CXXFLAGS) -shared -static -o $@ src/wine/d3d12core.cpp src/wine/d3d12core.def
	$(WINEBUILD) --builtin $@

DXGI_SRC := src/dxgi/dxgi.cpp src/dxgi/dxgi_output.cpp src/dxgi/dxgi_dxmt_bridge.cpp src/dxgi/dxgi_dxmt_swapchain.cpp src/dxgi/dxgi_config.cpp
$(DXGI): $(DXGI_SRC) src/dxgi/dxgi.def $(HEADERS)
	@mkdir -p $(dir $@)
	$(PE_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(DXGI_SRC) src/dxgi/dxgi.def -lgdi32
	$(WINEBUILD) --builtin $@

$(DXIL_PATCH_RS_A): $(DXIL_PATCH_RS_SRC)
	PATH="/opt/homebrew/opt/rustup/bin:/opt/homebrew/bin:$$HOME/.cargo/bin:$$PATH" MACOSX_DEPLOYMENT_TARGET=27.0 cargo build --release --manifest-path rust/dxil-patch-ffi/Cargo.toml

BACKEND_OBJ := $(patsubst %.mm,$(B)/obj/%.o,$(patsubst %.cpp,$(B)/obj/%.o,$(BACKEND_SRC)))

$(B)/obj/%.o: %.mm $(HEADERS)
	@mkdir -p $(dir $@)
	$(UNIX_CXX) $(UNIX_FLAGS) -c $< -o $@

$(B)/obj/%.o: %.cpp $(HEADERS)
	@mkdir -p $(dir $@)
	$(UNIX_CXX) $(UNIX_FLAGS) -c $< -o $@

$(SO): $(BACKEND_OBJ) $(DXIL_PATCH_RS_A)
	@mkdir -p $(dir $@)
	$(UNIX_CXX) $(UNIX_FLAGS) -dynamiclib -install_name @rpath/d3d12.so -o $@ $(BACKEND_OBJ) $(DXIL_PATCH_RS_A) \
	  -framework Metal -framework MetalFX -framework Foundation -framework QuartzCore -framework CoreGraphics -framework CoreVideo -framework IOKit -framework ImageIO -framework UniformTypeIdentifiers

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
