# d3d12mtl native macOS build (M1a). Needs only the Command Line Tools.
#
#   make            build build/libd3d12mtl.dylib and the tests
#   make test       build and run the tests
#   make stubs      regenerate src/frontend/d3d12_stubs.hpp from DirectX-Headers
#
# Under Wine (M1b) the same sources build as d3d12.dll (PE, llvm-mingw) + d3d12mtl.so.

B        := build
DXH      := third_party/DirectX-Headers
CXX      := clang++
CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
            -Iinclude -I$(DXH)/include -I$(DXH)/include/wsl/stubs -fvisibility=hidden
OBJCXXFLAGS := -std=c++20 -O2 -g -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Iinclude -fvisibility=hidden -I/usr/local/include
LDFLAGS  := -framework Metal -framework MetalFX -framework Foundation -framework QuartzCore -framework CoreGraphics -framework CoreVideo -framework IOKit -framework ImageIO -framework UniformTypeIdentifiers

STUB_IFACES := ID3D12Device10 ID3D12CommandQueue ID3D12CommandAllocator ID3D12GraphicsCommandList7 \
               ID3D12Resource2 ID3D12Fence1 ID3D12DescriptorHeap ID3D12RootSignature ID3D12PipelineState ID3D12Heap1 ID3D12CommandSignature ID3D12QueryHeap

FRONTEND := $(B)/obj/device.o $(B)/obj/objects.o $(B)/obj/cmdlist.o $(B)/obj/pipeline.o $(B)/obj/descriptors.o \
            $(B)/obj/device_ext.o $(B)/obj/features.o $(B)/obj/indirect.o $(B)/obj/dxbc_validate.o \
            $(B)/obj/pipeline_library.o $(B)/obj/fence.o $(B)/obj/tiled.o $(B)/obj/render_pass.o \
            $(B)/obj/format_caps.o $(B)/obj/view_validate.o $(B)/obj/bundle.o $(B)/obj/rootsig_deserialize.o $(B)/obj/heap_import.o $(B)/obj/device_v11_v15.o $(B)/obj/query_stats.o $(B)/obj/rootsig_cover.o $(B)/obj/castable_validate.o $(B)/obj/desc_sidecar.o $(B)/obj/feedback.o $(B)/obj/shared_handle.o $(B)/obj/dxil_rdat.o $(B)/obj/state_object.o $(B)/obj/dxguids.o
BACKEND  := $(B)/obj/backend.o $(B)/obj/depth_copy.o $(B)/obj/depth_bounds.o $(B)/obj/rgb32_copy.o $(B)/obj/resolve_compute.o $(B)/obj/pred_ops.o $(B)/obj/min_lod_shadow.o $(B)/obj/bc_cast_shadow.o $(B)/obj/bc_snorm_shadow.o $(B)/obj/vb_bounds.o $(B)/obj/metalfx.o $(B)/obj/metalfx_async.o $(B)/obj/ps_rootconst_spec.o $(B)/obj/memory_keeper.o $(B)/obj/pso_batch_promote.o $(B)/obj/dead_draw_elide.o $(B)/obj/rt_pool.o $(B)/obj/vblank_sync.o $(B)/obj/fps_anomaly.o $(B)/obj/mv_convert.o $(B)/obj/dxmfsr.o $(B)/obj/raytracing.o $(B)/obj/dxr_pipeline.o $(B)/obj/resources.o $(B)/obj/shader.o $(B)/obj/present.o $(B)/obj/framegen.o $(B)/obj/anr_runtime.o $(B)/obj/dxm_fg_next.o $(B)/obj/dxm_warp.o $(B)/obj/nanite.o $(B)/obj/peek.o $(B)/obj/diag_capture.o $(B)/obj/hud.o $(B)/obj/pacing.o $(B)/obj/dxil_patch.o $(B)/obj/dxil_lower_msc.o $(B)/obj/dxil_conformance_passes.o $(B)/obj/dxil_atomic64_buf.o $(B)/obj/dxil_atomic64_full.o $(B)/obj/atomic64_locks.o $(B)/obj/sampler_feedback.o $(B)/obj/dxil_wave64.o $(B)/obj/dxil_viewport_idx.o $(B)/obj/dxil_patch_id.o $(B)/obj/dxil_inline_calls.o $(B)/obj/dxil_msaa_emu.o $(B)/obj/dxil_float_blend.o $(B)/obj/dxil_vtx_norm.o $(B)/obj/dxil_cmp_sample.o $(B)/obj/dxil_null_uav_guard.o $(B)/obj/dxil_dxr_reporthit.o $(B)/obj/dxil_view_id.o $(B)/obj/dxil_ps_msaa_uav.o $(B)/obj/dxil_early_depth.o $(B)/obj/desc_sidecar_bk.o $(B)/obj/dxil_desc_sidecar.o $(B)/obj/dxil_sampler_sidecar.o $(B)/obj/dxil_feedback.o $(B)/obj/dxil_vrs.o $(B)/obj/vrs_tier2.o $(B)/obj/shared_sync.o $(B)/obj/metal_interop_d3d12.o $(B)/obj/depth_bias_emu.o $(B)/obj/viewport_reach.o $(B)/obj/msaa_sample_pos.o $(B)/obj/tir_forced_samples.o $(B)/obj/tess_ref.o $(B)/obj/dxil_tess_ref.o $(B)/obj/dxil_point_gs_vs.o $(B)/obj/dxil_coherent_loop.o $(B)/obj/dxil_psout_cast.o $(B)/obj/dxil_d24_quant.o $(B)/obj/dxil_gs_limit.o $(B)/obj/dxil_gs_point_emit.o $(B)/obj/dxil_mesh_grid.o $(B)/obj/dxil_raw_load_split.o $(B)/obj/dxil_cull_prim.o $(B)/obj/dxil_raster_line.o $(B)/obj/dxil_conservative.o $(B)/obj/dxil_so_gs.o $(B)/obj/dxil_wave_helpers.o $(B)/obj/dxil_sm67.o $(B)/obj/dxil_denorm_preserve.o $(B)/obj/ia_strip_expand.o $(B)/obj/so_runtime.o $(B)/obj/pstat_runtime.o $(B)/obj/compiler_guard.o
DXIL_PATCH_RS_A := rust/dxil-patch-ffi/target/release/libdxil_patch_ffi.a
DXIL_PATCH_RS_SRC := $(wildcard rust/dxil-patch-rs/Cargo.toml rust/dxil-patch-rs/src/*.rs rust/dxil-ir-passes/Cargo.toml rust/dxil-ir-passes/src/*.rs rust/dxil-patch-ffi/Cargo.toml rust/dxil-patch-ffi/src/*.rs rust/dxil-patch-ffi/include/*.h)
HEADERS  := $(wildcard include/*.h src/common/*.h src/common/*.hpp src/frontend/*.hpp src/backend/*.hpp src/backend/*.inc)

all: $(B)/libd3d12mtl.dylib $(B)/m1a_clear_readback $(B)/m1_triangle $(B)/m2_compute $(B)/m2_texture $(B)/m2_mesh $(B)/m3_compat $(B)/m3_indirect $(B)/m3_formats $(B)/m3_null $(B)/m4_gs $(B)/m4_clears $(B)/m4_atomic64 $(B)/m4_waveappend $(B)/m4_listmerge $(B)/m4_heapalias $(B)/m4_asyncpso $(B)/m4_uavcounter $(B)/m4_bindless $(B)/m4_listmerge_render $(B)/m4_missinginput $(B)/m4_culldist $(B)/m4_resolve $(B)/m4_queuewait $(B)/m4_nanite_batch $(B)/m4_queries $(B)/m4_atomic64ps $(B)/m4_atomic64hsr $(B)/m4_native16 $(B)/m4_latevertex $(B)/m4_latetex $(B)/m4_logicop $(B)/m4_dualsrc $(B)/m4_tess $(B)/m4_passbarrier $(B)/m4_rt_remap $(B)/m4_wavebin $(B)/m4_recordindex $(B)/m4_vsmraster $(B)/m4_meshshader $(B)/m4_enhanced_barriers $(B)/m4_stagebarrier $(B)/m4_tiled_resources $(B)/m4_raytracing $(B)/m4_denoiser $(B)/m4_dxm_fg $(B)/m4_dxm_warp $(B)/m4_vrs_pred $(B)/m4_constdiv $(B)/m4_p2_checks $(B)/m4_hairworks $(B)/m4_port_upgrades $(B)/m4_sr_tier $(B)/m4_rootsig_remap $(B)/m4_dmc5_opts $(B)/m4_uma_texture $(B)/m4_phase2_core d3d11

$(B)/obj/%.o: src/frontend/%.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxguids.o: $(DXH)/src/dxguids.cpp | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_patch.o: src/backend/dxil_patch.cpp rust/dxil-patch-ffi/include/dxil_patch_ffi.h | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_lower_msc.o: src/backend/dxil_lower_msc.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_conformance_passes.o: src/backend/dxil_conformance_passes.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_atomic64_buf.o: src/backend/dxil_atomic64_buf.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_atomic64_full.o: src/backend/dxil_atomic64_full.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_wave64.o: src/backend/dxil_wave64.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_viewport_idx.o: src/backend/dxil_viewport_idx.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_patch_id.o: src/backend/dxil_patch_id.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_inline_calls.o: src/backend/dxil_inline_calls.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_msaa_emu.o: src/backend/dxil_msaa_emu.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_float_blend.o: src/backend/dxil_float_blend.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_vtx_norm.o: src/backend/dxil_vtx_norm.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_cmp_sample.o: src/backend/dxil_cmp_sample.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_null_uav_guard.o: src/backend/dxil_null_uav_guard.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_dxr_reporthit.o: src/backend/dxil_dxr_reporthit.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_view_id.o: src/backend/dxil_view_id.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_ps_msaa_uav.o: src/backend/dxil_ps_msaa_uav.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_early_depth.o: src/backend/dxil_early_depth.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_desc_sidecar.o: src/backend/dxil_desc_sidecar.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_sampler_sidecar.o: src/backend/dxil_sampler_sidecar.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_feedback.o: src/backend/dxil_feedback.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_vrs.o: src/backend/dxil_vrs.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_coherent_loop.o: src/backend/dxil_coherent_loop.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_tess_ref.o: src/backend/dxil_tess_ref.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_point_gs_vs.o: src/backend/dxil_point_gs_vs.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/shared_sync.o: src/backend/shared_sync.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/metal_interop_d3d12.o: src/backend/metal_interop_d3d12.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/msaa_sample_pos.o: src/backend/msaa_sample_pos.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/tir_forced_samples.o: src/backend/tir_forced_samples.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/dxil_psout_cast.o: src/backend/dxil_psout_cast.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_d24_quant.o: src/backend/dxil_d24_quant.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_gs_limit.o: src/backend/dxil_gs_limit.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_gs_point_emit.o: src/backend/dxil_gs_point_emit.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_mesh_grid.o: src/backend/dxil_mesh_grid.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxil_raw_load_split.o: src/backend/dxil_raw_load_split.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_cull_prim.o: src/backend/dxil_cull_prim.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_raster_line.o: src/backend/dxil_raster_line.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_conservative.o: src/backend/dxil_conservative.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_so_gs.o: src/backend/dxil_so_gs.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_wave_helpers.o: src/backend/dxil_wave_helpers.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_sm67.o: src/backend/dxil_sm67.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/dxil_denorm_preserve.o: src/backend/dxil_denorm_preserve.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@
$(B)/obj/ia_strip_expand.o: src/backend/ia_strip_expand.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/so_runtime.o: src/backend/so_runtime.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/pstat_runtime.o: src/backend/pstat_runtime.mm $(HEADERS) | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

$(B)/obj/desc_sidecar_bk.o: src/backend/desc_sidecar_bk.mm $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -fobjc-arc -c $< -o $@

$(B)/obj/compiler_guard.o: src/backend/compiler_guard.cpp $(HEADERS) | $(B)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(DXIL_PATCH_RS_A): $(DXIL_PATCH_RS_SRC)
	PATH="/opt/homebrew/opt/rustup/bin:/opt/homebrew/bin:$$HOME/.cargo/bin:$$PATH" MACOSX_DEPLOYMENT_TARGET=27.0 cargo build --release --manifest-path rust/dxil-patch-ffi/Cargo.toml

$(B)/obj/%.o: src/backend/%.mm $(HEADERS) src/backend/backend.hpp | $(B)/obj
	$(CXX) $(OBJCXXFLAGS) -c $< -o $@

# Test shaders: HLSL -> DXIL with our DXC build, embedded as C arrays (tests need no compiler).
DXC := $(B)/dxc/bin/dxc
$(B)/shaders/%_vs.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T vs_6_0 -E vs_main $< -Fo $(B)/shaders/$*_vs.dxil
	cd $(B)/shaders && xxd -i -n $*_vs $*_vs.dxil > $*_vs.h
$(B)/shaders/%_ps.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ps_6_0 -E ps_main $< -Fo $(B)/shaders/$*_ps.dxil
	cd $(B)/shaders && xxd -i -n $*_ps $*_ps.dxil > $*_ps.h
$(B)/shaders/%_ps1.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ps_6_0 -E ps1_main $< -Fo $(B)/shaders/$*_ps1.dxil
	cd $(B)/shaders && xxd -i -n $*_ps1 $*_ps1.dxil > $*_ps1.h
$(B)/shaders/%_gs.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T gs_6_0 -E gs_main $< -Fo $(B)/shaders/$*_gs.dxil
	cd $(B)/shaders && xxd -i -n $*_gs $*_gs.dxil > $*_gs.h
$(B)/shaders/%_hs.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T hs_6_0 -E hs_main $< -Fo $(B)/shaders/$*_hs.dxil
	cd $(B)/shaders && xxd -i -n $*_hs $*_hs.dxil > $*_hs.h
$(B)/shaders/%_ds.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ds_6_0 -E ds_main $< -Fo $(B)/shaders/$*_ds.dxil
	cd $(B)/shaders && xxd -i -n $*_ds $*_ds.dxil > $*_ds.h
$(B)/shaders/%_hs1.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T hs_6_0 -E hs1_main $< -Fo $(B)/shaders/$*_hs1.dxil
	cd $(B)/shaders && xxd -i -n $*_hs1 $*_hs1.dxil > $*_hs1.h
$(B)/shaders/%_ds1.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ds_6_0 -E ds1_main $< -Fo $(B)/shaders/$*_ds1.dxil
	cd $(B)/shaders && xxd -i -n $*_ds1 $*_ds1.dxil > $*_ds1.h
$(B)/shaders/%_ms.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ms_6_5 -E ms_main $< -Fo $(B)/shaders/$*_ms.dxil
	cd $(B)/shaders && xxd -i -n $*_ms $*_ms.dxil > $*_ms.h
$(B)/shaders/%_ms1.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ms_6_5 -E ms1_main $< -Fo $(B)/shaders/$*_ms1.dxil
	cd $(B)/shaders && xxd -i -n $*_ms1 $*_ms1.dxil > $*_ms1.h
$(B)/shaders/%_as.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T as_6_5 -E as_main $< -Fo $(B)/shaders/$*_as.dxil
	cd $(B)/shaders && xxd -i -n $*_as $*_as.dxil > $*_as.h
$(B)/shaders/%_ms68.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ms_6_8 -E ms_main $< -Fo $(B)/shaders/$*_ms68.dxil
	cd $(B)/shaders && xxd -i -n $*_ms68 $*_ms68.dxil > $*_ms68.h
$(B)/shaders/%_ms1_68.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ms_6_8 -E ms1_main $< -Fo $(B)/shaders/$*_ms1_68.dxil
	cd $(B)/shaders && xxd -i -n $*_ms1_68 $*_ms1_68.dxil > $*_ms1_68.h
$(B)/shaders/%_as68.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T as_6_8 -E as_main $< -Fo $(B)/shaders/$*_as68.dxil
	cd $(B)/shaders && xxd -i -n $*_as68 $*_as68.dxil > $*_as68.h
$(B)/shaders/%_ps68.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ps_6_8 -E ps_main $< -Fo $(B)/shaders/$*_ps68.dxil
	cd $(B)/shaders && xxd -i -n $*_ps68 $*_ps68.dxil > $*_ps68.h
$(B)/shaders/phase2_opt_cs.h: tests/shaders/phase2_opt.hlsl | $(B)/shaders
	$(DXC) -Od -T cs_6_0 -E cs_main $< -Fo $(B)/shaders/phase2_opt_cs.dxil
	cd $(B)/shaders && xxd -i -n phase2_opt_cs phase2_opt_cs.dxil > phase2_opt_cs.h
$(B)/shaders/%_cs.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T cs_6_0 -E cs_main $< -Fo $(B)/shaders/$*_cs.dxil
	cd $(B)/shaders && xxd -i -n $*_cs $*_cs.dxil > $*_cs.h
$(B)/shaders/%_cs16.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T cs_6_2 -enable-16bit-types -E cs_main $< -Fo $(B)/shaders/$*_cs16.dxil
	cd $(B)/shaders && xxd -i -n $*_cs16 $*_cs16.dxil > $*_cs16.h
$(B)/shaders/%_ps66.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T ps_6_6 -E ps_main $< -Fo $(B)/shaders/$*_ps66.dxil
	cd $(B)/shaders && xxd -i -n $*_ps66 $*_ps66.dxil > $*_ps66.h
$(B)/shaders/%_cs65.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T cs_6_5 -E cs_main $< -Fo $(B)/shaders/$*_cs65.dxil
	cd $(B)/shaders && xxd -i -n $*_cs65 $*_cs65.dxil > $*_cs65.h
$(B)/shaders/%_cs66.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T cs_6_6 -E cs_main $< -Fo $(B)/shaders/$*_cs66.dxil
	cd $(B)/shaders && xxd -i -n $*_cs66 $*_cs66.dxil > $*_cs66.h
$(B)/shaders/%_rs.h: tests/shaders/%.hlsl | $(B)/shaders
	$(DXC) -T rootsig_1_1 -E RS $< -Fo $(B)/shaders/$*_rs.dxbc
	cd $(B)/shaders && xxd -i -n $*_rs $*_rs.dxbc > $*_rs.h
$(B)/shaders:
	mkdir -p $@

SHADER_HEADERS := $(B)/shaders/triangle_vs.h $(B)/shaders/triangle_ps.h $(B)/shaders/compute_cs.h \
                  $(B)/shaders/texture_vs.h $(B)/shaders/texture_ps.h \
                  $(B)/shaders/mesh_vs.h $(B)/shaders/mesh_ps.h \
                  $(B)/shaders/compat_vs.h $(B)/shaders/compat_ps.h $(B)/shaders/compat_rs.h \
                  $(B)/shaders/formats_cs.h $(B)/shaders/layered_vs.h $(B)/shaders/layered_ps.h $(B)/shaders/uavtex_cs.h $(B)/shaders/wave_cs66.h $(B)/shaders/uavread_cs.h $(B)/shaders/uav3d_cs.h $(B)/shaders/stencilread_cs.h $(B)/shaders/vsread_vs.h $(B)/shaders/vsread_ps.h $(B)/shaders/nullread_cs.h $(B)/shaders/oob_cs.h \
                  $(B)/shaders/gs_vs.h $(B)/shaders/gs_gs.h $(B)/shaders/gs_ps.h $(B)/shaders/gs_rtidx_vs.h $(B)/shaders/gs_rtidx_gs.h $(B)/shaders/gs_rtidx_ps.h $(B)/shaders/gs_cube_vs.h $(B)/shaders/gs_cube_gs.h $(B)/shaders/gs_cube_ps.h $(B)/shaders/gspt_vs.h $(B)/shaders/gspt_gs.h $(B)/shaders/gspt_ps.h $(B)/shaders/atomic64_cs66.h $(B)/shaders/waveappend_cs66.h $(B)/shaders/wavebin_cs66.h $(B)/shaders/recordindex_cs66.h $(B)/shaders/listinc_cs.h $(B)/shaders/append_cs.h $(B)/shaders/bindless_cs66.h \
                  $(B)/shaders/missinginput_vs.h $(B)/shaders/missinginput_ps.h $(B)/shaders/culldist_vs.h $(B)/shaders/culldist_ps.h $(B)/shaders/atomic64ps_vs.h $(B)/shaders/atomic64ps_ps66.h $(B)/shaders/atomic64hsr_vs.h $(B)/shaders/atomic64hsr_ps66.h $(B)/shaders/atomic64hsr_cs66.h $(B)/shaders/vsmraster_vs.h $(B)/shaders/vsmraster_ps66.h $(B)/shaders/meshshader_as.h $(B)/shaders/meshshader_ms.h $(B)/shaders/meshshader_ms1.h $(B)/shaders/meshshader_ps.h $(B)/shaders/meshshader_as68.h $(B)/shaders/meshshader_ms68.h $(B)/shaders/meshshader_ms1_68.h $(B)/shaders/meshshader_ps68.h $(B)/shaders/native16_cs16.h \
                  $(B)/shaders/latevertex_cs.h $(B)/shaders/latevertex_vs.h $(B)/shaders/latevertex_ps.h $(B)/shaders/latetex_vs.h $(B)/shaders/latetex_ps.h $(B)/shaders/tilecount_cs.h $(B)/shaders/logicop_vs.h $(B)/shaders/logicop_ps.h $(B)/shaders/dualsrc_vs.h $(B)/shaders/dualsrc_ps.h $(B)/shaders/dualsrc_ps1.h \
                  $(B)/shaders/tess_vs.h $(B)/shaders/tess_hs.h $(B)/shaders/tess_ds.h $(B)/shaders/tess_hs1.h $(B)/shaders/tess_ds1.h $(B)/shaders/tess_ps.h $(B)/shaders/occlusion_vs.h $(B)/shaders/occlusion_ps.h \
                  $(B)/shaders/fullscreen_vs.h $(B)/shaders/fullscreen_ps.h $(B)/shaders/mrt2_vs.h $(B)/shaders/mrt2_ps.h $(B)/shaders/rayquery_cs65.h $(B)/shaders/constdiv_cs.h $(B)/shaders/phase2_opt_cs.h \
                  $(B)/shaders/hairworks_rgb32_cs.h $(B)/shaders/hairworks_tessgs_vs.h $(B)/shaders/hairworks_tessgs_hs.h $(B)/shaders/hairworks_tessgs_ds.h $(B)/shaders/hairworks_tessgs_gs.h $(B)/shaders/hairworks_tessgs_ps.h $(B)/shaders/hairworks_tessgs0_vs.h $(B)/shaders/hairworks_tessgs0_hs.h $(B)/shaders/hairworks_tessgs0_ds.h $(B)/shaders/hairworks_tessgs0_gs.h $(B)/shaders/hairworks_tessgs0_ps.h $(B)/shaders/hairworks_so_vs.h $(B)/shaders/hairworks_so_gs.h $(B)/shaders/hairworks_so_gs_gs.h
# Generated headers are intermediate files to make; keep them (tests share them).
.SECONDARY: $(SHADER_HEADERS)
$(B)/m%: tests/m%.cpp $(SHADER_HEADERS) $(B)/libd3d12mtl.dylib $(B)/obj/dxguids.o
	$(CXX) $(CXXFLAGS) -I$(B)/shaders $< $(B)/obj/dxguids.o -L$(B) -ld3d12mtl -Wl,-rpath,@executable_path -o $@

$(B)/m1_triangle: tests/m1_triangle.cpp $(B)/shaders/triangle_vs.h $(B)/shaders/triangle_ps.h $(B)/libd3d12mtl.dylib $(B)/obj/dxguids.o
	$(CXX) $(CXXFLAGS) -I$(B)/shaders $< $(B)/obj/dxguids.o -L$(B) -ld3d12mtl -Wl,-rpath,@executable_path -o $@

# The front end marks its exports with default visibility through this list.
EXPORTS := _D3D12CreateDevice _D3D12GetDebugInterface _D3D12GetInterface _D3D12EnableExperimentalFeatures _D3D12CreateRootSignatureDeserializer _D3D12CreateVersionedRootSignatureDeserializer _D3D12SerializeRootSignature _D3D12SerializeVersionedRootSignature _D3D12SDKVersion _d3d12mtl_debug_backend_calls

$(B)/libd3d12mtl.dylib: $(FRONTEND) $(BACKEND) $(DXIL_PATCH_RS_A)
	$(CXX) -dynamiclib -install_name @rpath/libd3d12mtl.dylib $(addprefix -Wl$(comma)-exported_symbol$(comma),$(EXPORTS)) \
	  $^ $(LDFLAGS) -o $@

comma := ,

$(B)/m1a_clear_readback: tests/m1a_clear_readback.cpp $(B)/libd3d12mtl.dylib $(B)/obj/dxguids.o
	$(CXX) $(CXXFLAGS) $< $(B)/obj/dxguids.o -L$(B) -ld3d12mtl -Wl,-rpath,@executable_path -o $@

$(B)/m4_dxm_fg: tests/m4_dxm_fg.mm $(B)/obj/dxm_fg_next.o src/backend/dxm_fg_next.hpp
	$(CXX) $(OBJCXXFLAGS) -Isrc/backend tests/m4_dxm_fg.mm $(B)/obj/dxm_fg_next.o $(LDFLAGS) -o $@

$(B)/m4_dxm_warp: tests/m4_dxm_warp.mm $(B)/obj/dxm_warp.o src/backend/dxm_warp.hpp
	$(CXX) $(OBJCXXFLAGS) -Isrc/backend tests/m4_dxm_warp.mm $(B)/obj/dxm_warp.o $(LDFLAGS) -framework AppKit -o $@

$(B)/m4_fg_pacer: tests/m4_fg_pacer.cpp src/backend/fg_pacer.hpp src/common/reflex_pacer.hpp
	$(CXX) $(CXXFLAGS) -Isrc/backend -Isrc/common tests/m4_fg_pacer.cpp -o $@

$(B)/obj:
	mkdir -p $@

d3d11:
	$(MAKE) -f d3d11.mk

vulkan:
	$(MAKE) -f vulkan.mk

test: all
	MTL_DEBUG_LAYER=1 $(B)/m1a_clear_readback
	MTL_DEBUG_LAYER=1 $(B)/m1_triangle
	MTL_DEBUG_LAYER=1 $(B)/m2_compute
	MTL_DEBUG_LAYER=1 $(B)/m2_texture
	MTL_DEBUG_LAYER=1 $(B)/m2_mesh
	MTL_DEBUG_LAYER=1 $(B)/m3_compat
	MTL_DEBUG_LAYER=1 $(B)/m3_indirect
	MTL_DEBUG_LAYER=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m3_indirect
	MTL_DEBUG_LAYER=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m3_formats $(B)/m4_queuewait $(B)/m4_queries
	FORMATS_FIRST=3 MTL_DEBUG_LAYER=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m3_formats $(B)/m4_queuewait $(B)/m4_queries
	MTL_DEBUG_LAYER=1 $(B)/m3_null
	MTL_DEBUG_LAYER=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_gs
	MTL_DEBUG_LAYER=1 D3D12MTL_GS_COLLAPSE=0 $(B)/m4_gs
	MTL_DEBUG_LAYER=1 $(B)/m4_clears
	MTL_DEBUG_LAYER=1 D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_atomic64
	MTL_DEBUG_LAYER=1 D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1 D3D12MTL_A64_SW_XCHG=0 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_atomic64
	MTL_DEBUG_LAYER=1 $(B)/m4_waveappend
	MTL_DEBUG_LAYER=1 $(B)/m4_wavebin
	MTL_DEBUG_LAYER=1 $(B)/m4_recordindex
	MTL_DEBUG_LAYER=1 $(B)/m4_listmerge
	MTL_DEBUG_LAYER=1 D3D12MTL_HEAP_ALIAS=1 $(B)/m4_heapalias
	MTL_DEBUG_LAYER=1 D3D12MTL_PSO_GRACE_MS=0 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_LOG=1 $(B)/m4_asyncpso
	MTL_DEBUG_LAYER=1 $(B)/m4_uavcounter
	MTL_DEBUG_LAYER=1 $(B)/m4_bindless
	MTL_DEBUG_LAYER=1 D3D12MTL_LOG=1 D3D12MTL_PROFILE=1 $(B)/m4_listmerge_render
	MTL_DEBUG_LAYER=1 D3D12MTL_LOG=1 D3D12MTL_NO_SHADER_CACHE=1 $(B)/m4_missinginput
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_culldist
	MTL_DEBUG_LAYER=1 D3D12MTL_LOG=1 $(B)/m4_resolve
	MTL_DEBUG_LAYER=1 $(B)/m4_queuewait
	MTL_DEBUG_LAYER=1 $(B)/m4_queries
	MTL_DEBUG_LAYER=1 D3D12MTL_FILL_CPU=0 $(B)/m4_queries
	MTL_DEBUG_LAYER=1 D3D12MTL_OCCLUSION_FAKE=1 $(B)/m4_queries
	MTL_DEBUG_LAYER=1 D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_atomic64ps
	MTL_DEBUG_LAYER=1 D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1 D3D12MTL_A64_ROV=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_atomic64ps
	MTL_DEBUG_LAYER=1 D3D12MTL_ATOMIC64=1 D3D12MTL_ATOMIC64_EMU=1 D3D12MTL_A64_ROV=1 D3D12MTL_A64_HSR=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_atomic64hsr
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_vsmraster
	MTL_DEBUG_LAYER=1 D3D12MTL_VSM_EARLYZ=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_vsmraster
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 $(B)/m4_native16
	MTL_DEBUG_LAYER=1 D3D12MTL_LATE_VERTEX=0 $(B)/m4_latevertex
	MTL_DEBUG_LAYER=1 D3D12MTL_LATE_VERTEX=1 D3D12MTL_PROFILE=1 D3D12MTL_LOG=1 $(B)/m4_latevertex
	MTL_DEBUG_LAYER=1 D3D12MTL_PROFILE=1 D3D12MTL_LOG=1 $(B)/m4_latetex
	MTL_DEBUG_LAYER=1 D3D12MTL_LATE_FORCE=0 $(B)/m4_latetex
	MTL_DEBUG_LAYER=1 LATETEX_MID=1 $(B)/m4_latetex
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_logicop
	MTL_DEBUG_LAYER=1 $(B)/m4_dualsrc
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 $(B)/m4_meshshader
	MTL_DEBUG_LAYER=1 $(B)/m4_tess
	MTL_DEBUG_LAYER=1 D3D12MTL_PASS_BARRIER_KEEP=0 $(B)/m4_passbarrier
	MTL_DEBUG_LAYER=1 D3D12MTL_PROFILE=1 D3D12MTL_LOG=1 $(B)/m4_passbarrier
	MTL_DEBUG_LAYER=1 D3D12MTL_RT_REMAP=1 D3D12MTL_TBDR_DONTCARE=1 D3D12MTL_PROFILE=1 D3D12MTL_LOG=1 $(B)/m4_rt_remap
	MTL_DEBUG_LAYER=1 D3D12MTL_RT_REMAP=0 $(B)/m4_rt_remap
	MTL_DEBUG_LAYER=1 $(B)/m4_enhanced_barriers
	MTL_DEBUG_LAYER=1 D3D12MTL_CMP_BARRIER_SCOPE=1 D3D12MTL_STAGE_BARRIERS=1 D3D12MTL_CLEAR_UAV_CS=2 D3D12MTL_FRAG_ONLY_FIX=1 D3D12MTL_FUSE_EI_PREPASS=1 D3D12MTL_TBDR_DONTCARE=1 D3D12MTL_PROFILE=1 D3D12MTL_LOG=1 $(B)/m4_stagebarrier
	MTL_DEBUG_LAYER=1 D3D12MTL_CMP_BARRIER_SCOPE=1 D3D12MTL_STAGE_BARRIERS=1 D3D12MTL_FRAG_ONLY_FIX=1 D3D12MTL_LATE_VERTEX=1 $(B)/m4_latevertex
	MTL_DEBUG_LAYER=1 D3D12MTL_CMP_BARRIER_SCOPE=1 D3D12MTL_STAGE_BARRIERS=1 D3D12MTL_FRAG_ONLY_FIX=1 $(B)/m4_latetex
	MTL_DEBUG_LAYER=1 D3D12MTL_SKIP_MET_WAITS=1 D3D12MTL_CB_BATCH=4 $(B)/m4_queuewait
	MTL_DEBUG_LAYER=1 D3D12MTL_OPEN_CB_MERGE=1 D3D12MTL_CB_BATCH=16 D3D12MTL_PROFILE=1 D3D12MTL_LOG=1 $(B)/m4_nanite_batch
	MTL_DEBUG_LAYER=1 D3D12MTL_OPEN_CB_MERGE=0 D3D12MTL_CB_BATCH=4 $(B)/m4_nanite_batch
	MTL_DEBUG_LAYER=1 $(B)/m4_tiled_resources
	MTL_DEBUG_LAYER=1 D3D12MTL_RAYTRACING=1 $(B)/m4_raytracing
	MTL_DEBUG_LAYER=1 $(B)/m4_denoiser
	MTL_DEBUG_LAYER=1 $(B)/m4_dxm_fg
	MTL_DEBUG_LAYER=1 $(B)/m4_dxm_warp
	$(B)/m4_fg_pacer
	MTL_DEBUG_LAYER=1 $(B)/m4_vrs_pred
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_constdiv
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_hairworks
	MTL_DEBUG_LAYER=1 $(B)/m4_p2_checks
	MTL_DEBUG_LAYER=1 $(B)/m4_port_upgrades
	MTL_DEBUG_LAYER=1 D3D12MTL_VIEW_POOL=0 $(B)/m4_port_upgrades
	MTL_DEBUG_LAYER=1 D3D12MTL_MFX_M3_BRIDGE=1 $(B)/m4_port_upgrades
	MTL_DEBUG_LAYER=1 $(B)/m4_sr_tier
	MTL_DEBUG_LAYER=1 $(B)/m4_rootsig_remap
	MTL_DEBUG_LAYER=1 $(B)/m4_dmc5_opts
	MTL_DEBUG_LAYER=1 D3D12MTL_HEAP_ALIAS=1 $(B)/m4_uma_texture
	MTL_DEBUG_LAYER=1 D3D12MTL_NO_SHADER_CACHE=1 D3D12MTL_DXCOMPILER_PATH=$(B)/dxc/lib/libdxcompiler.dylib $(B)/m4_phase2_core
	$(MAKE) -f d3d11.mk test
	@if [ -f "$(HOME)/projects/protium-release/runtime-d3d12mtl/lib/external/libvulkan.1.dylib" ]; then $(MAKE) -f vulkan.mk test; fi

stubs:
	python3 -I tools/gen_stubs.py $(DXH)/include/directx/d3d12.h $(STUB_IFACES) > src/frontend/d3d12_stubs.hpp

clean:
	rm -rf $(B)/obj $(B)/shaders $(B)/d3d11-d3d10 $(B)/libd3d12mtl.dylib $(B)/m1a_clear_readback $(B)/m1_triangle $(B)/m2_compute $(B)/m2_texture $(B)/m2_mesh $(B)/m3_compat $(B)/m3_indirect $(B)/m3_formats $(B)/m4_queuewait $(B)/m4_queries

.PHONY: all d3d11 vulkan test stubs clean
