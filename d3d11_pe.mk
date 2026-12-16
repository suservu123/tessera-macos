WINE_BUILD ?= $(HOME)/projects/proton-macos-build/wine-arm64ec
TOOLCHAIN ?= $(HOME)/projects/proton-macos-toolchain/llvm-mingw-20261020-ucrt-macos-universal
R := refs/dxmt
B := build/d3d11_pe
P := src/d3d11-d3d10/pe

EC_CC := $(TOOLCHAIN)/bin/arm64ec-w64-mingw32-clang -marm64x
EC_CXX := $(TOOLCHAIN)/bin/arm64ec-w64-mingw32-clang++ -marm64x
EC_AR := $(TOOLCHAIN)/bin/llvm-ar
WINEBUILD := $(WINE_BUILD)/tools/winebuild/winebuild

WINELIBS := -L$(WINE_BUILD)/dlls/winecrt0/arm64ec-windows -L$(WINE_BUILD)/dlls/ntdll/arm64ec-windows \
            -L$(WINE_BUILD)/dlls/winecrt0/aarch64-windows -L$(WINE_BUILD)/dlls/ntdll/aarch64-windows \
            -L$(WINE_BUILD)/dlls/dbghelp/aarch64-windows -lwinecrt0 -lntdll

INC := -I$(P) -I$(B)/gen -I$(R)/include -I$(R)/libs -I$(R)/src -I$(R)/src/util -I$(R)/src/winemetal \
       -I$(R)/src/airconv -I$(R)/src/dxmt -I$(R)/src/dxgi -I$(R)/src/d3d11 -I$(R)/src/d3d10

COMMON_FLAGS := -O2 -g -DNOMINMAX -D_WIN32_WINNT=0xa00 -DDXMT_PAGE_SIZE=4096 -DNDEBUG \
                -Wno-missing-field-initializers -Wno-unused-parameter -Wno-cast-function-type \
                -Wno-unused-private-field -Wno-microsoft-exception-spec -Wno-extern-c-compat \
                -Wno-unused-const-variable -Wno-missing-braces -fblocks $(INC)
CFLAGS := -std=gnu17 $(COMMON_FLAGS)
CXXFLAGS := -std=c++20 $(COMMON_FLAGS)
LDFLAGS := -shared -static -Wl,--file-alignment=4096

GEN_HDRS := $(B)/gen/version.h $(B)/gen/dxmt_command.h $(P)/dxmt_tasks.hpp

UTIL_CPP := util_env.cpp util_string.cpp util_bloom.cpp util_md5.cpp thread.cpp \
            com/com_guid.cpp com/com_private_data.cpp config/config.cpp log/log.cpp sha1/sha1_util.cpp \
            wsi_monitor_win32.cpp wsi_window_win32.cpp wsi_platform_win32.cpp
UTIL_C := sha1/sha1.c
UTIL_OBJS := $(addprefix $(B)/obj/util/,$(UTIL_CPP:.cpp=.o) $(UTIL_C:.c=.o))

DXBC_CPP := BlobContainer.cpp ShaderBinary.cpp DXBCUtils.cpp
DXBC_OBJS := $(addprefix $(B)/obj/dxbc/,$(DXBC_CPP:.cpp=.o))

DXMT_CPP := dxmt_names.cpp dxmt_command_queue.cpp dxmt_command.cpp dxmt_capture.cpp \
            dxmt_info.cpp dxmt_device.cpp dxmt_context.cpp \
            dxmt_dynamic.cpp dxmt_staging.cpp dxmt_hud_state.cpp dxmt_allocation.cpp \
            dxmt_sampler.cpp dxmt_resource_initializer.cpp dxmt_shader_cache.cpp dxmt_scaler.cpp \
            dxmt_subresource.cpp dxmt_deptrack.cpp dxmt_counter.cpp dxmt_fence.cpp dxmt_keyed_mutex.cpp
DXMT_OBJS := $(addprefix $(B)/obj/dxmt/,$(DXMT_CPP:.cpp=.o)) $(B)/obj/pe/dxmt_format_nv12.o $(B)/obj/pe/dxmt_texture_ext.o $(B)/obj/pe/dxmt_buffer_ext.o $(B)/obj/pe/dxmt_presenter_ext.o

WINEMETAL_C := main.c airconv_thunks.c winemetal_thunks.c
WINEMETAL_OBJS := $(addprefix $(B)/obj/winemetal/,$(WINEMETAL_C:.c=.o)) $(B)/obj/pe/winemetal_ext.o

DXGM_CPP := dxgi_adapter.cpp dxgi_factory.cpp dxgi_options.cpp dxgi.cpp
DXGM_OBJS := $(addprefix $(B)/obj/dxgi/,$(DXGM_CPP:.cpp=.o)) $(B)/obj/pe/dxgi_output_ext.o

D3D11_CPP := d3d11_class_linkage.cpp d3d11_input_layout.cpp d3d11_inspection.cpp \
             d3d11_query.cpp d3d11_shader.cpp d3d11_state_object.cpp \
             d3d11_texture.cpp d3d11_resource_helper.cpp \
             d3d11_resource_view_helper.cpp d3d11_texture_linear.cpp \
             d3d11_texture_dynamic.cpp d3d11_resource_staging.cpp d3d11_pipeline.cpp \
             d3d11_pipeline_gs.cpp d3d11_pipeline_ts.cpp d3d11_enumerable.cpp \
             d3d11_context_def.cpp d3d11_multithread.cpp
D3D10_IN_11_CPP := d3d10_buffer.cpp d3d10_device.cpp d3d10_state_object.cpp d3d10_texture.cpp d3d10_util.cpp d3d10_view.cpp
D3D11_PE_CPP := d3d11_fence.cpp d3d11_texture_on12.cpp d3d11_buffer_on12.cpp d3d11_device_on12.cpp d3d11_entry.cpp d3d11_on12.cpp d3d11_swapchain_ext.cpp d3d11_surface_ext.cpp d3d11_pipeline_cache_ext.cpp d3d11_context_imm_ext.cpp
D3D11_OBJS := $(addprefix $(B)/obj/d3d11/,$(D3D11_CPP:.cpp=.o)) $(addprefix $(B)/obj/d3d10/,$(D3D10_IN_11_CPP:.cpp=.o)) $(addprefix $(B)/obj/pe/,$(D3D11_PE_CPP:.cpp=.o))

D3D10CORE_OBJS := $(B)/obj/d3d10/d3d10core.o

WINEMETAL_DLL := $(B)/winemetal.dll
DXGM_DLL := $(B)/dxgm.dll
D3D11_DLL := $(B)/d3d11.dll
D3D10CORE_DLL := $(B)/d3d10core.dll

all: $(WINEMETAL_DLL) $(DXGM_DLL) $(D3D11_DLL) $(D3D10CORE_DLL)

$(B)/gen/version.h: $(R)/version.h.in
	@mkdir -p $(dir $@)
	printf '#pragma once\n#define DXMT_VERSION "dx12-metal-2b"\n' > $@

$(B)/gen/dxmt_command.h: $(R)/src/dxmt/dxmt_command.metal $(R)/src/dxmt/dxmt_command_constants.hpp
	@mkdir -p $(dir $@)
	python3 -c 'import pathlib; c=pathlib.Path("$(R)/src/dxmt/dxmt_command_constants.hpp").read_text(); m=pathlib.Path("$(R)/src/dxmt/dxmt_command.metal").read_text().replace("#include \"dxmt_command_constants.hpp\"", "#define __METAL__ 1\n"+c.replace("#pragma once","")); data=b"MSLS"+m.encode("utf-8"); body=",".join(f"0x{b:02x}" for b in data); pathlib.Path("$@").write_text(f"unsigned char dxmt_command[] = {{{body}}};\nunsigned int dxmt_command_len = {len(data)};\n")'

$(B)/obj/util/%.o: $(R)/src/util/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/util/%.o: $(R)/src/util/%.c $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CC) $(CFLAGS) -c $< -o $@

$(B)/obj/dxbc/%.o: $(R)/libs/DXBCParser/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxmt/%.o: $(R)/src/dxmt/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/winemetal/%.o: $(R)/src/winemetal/%.c $(P)/wineunixlib.h $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CC) $(CFLAGS) -c $< -o $@

$(B)/obj/pe/%.o: $(P)/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/dxgi/%.o: $(R)/src/dxgi/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/d3d11/%.o: $(R)/src/d3d11/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/obj/d3d10/%.o: $(R)/src/d3d10/%.cpp $(GEN_HDRS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(CXXFLAGS) -c $< -o $@

$(B)/libutil.a: $(UTIL_OBJS)
	rm -f $@ && $(EC_AR) rcs $@ $^

$(B)/libdxbc.a: $(DXBC_OBJS)
	rm -f $@ && $(EC_AR) rcs $@ $^

$(B)/libdxmt.a: $(DXMT_OBJS)
	rm -f $@ && $(EC_AR) rcs $@ $^

$(WINEMETAL_DLL): $(WINEMETAL_OBJS)
	$(EC_CXX) $(LDFLAGS) -o $@ $(WINEMETAL_OBJS) $(WINELIBS) -Wl,--out-implib,$(B)/libwinemetal.a
	$(WINEBUILD) --builtin $@

$(DXGM_DLL): $(DXGM_OBJS) $(B)/libdxmt.a $(B)/libutil.a $(WINEMETAL_DLL) $(P)/dxgm.def
	$(EC_CXX) $(LDFLAGS) -o $@ $(DXGM_OBJS) $(P)/dxgm.def $(B)/libdxmt.a $(B)/libutil.a $(B)/libwinemetal.a -lgdi32 -luser32 -ladvapi32 -Wl,--out-implib,$(B)/libdxgm.a
	$(WINEBUILD) --builtin $@

DXGI_IMP := build/x64/libdxgi.a

$(D3D11_DLL): $(D3D11_OBJS) $(B)/libdxmt.a $(B)/libdxbc.a $(B)/libutil.a $(WINEMETAL_DLL) $(R)/src/d3d11/d3d11.def
	$(EC_CXX) $(LDFLAGS) -o $@ $(D3D11_OBJS) $(R)/src/d3d11/d3d11.def $(B)/libdxmt.a $(B)/libdxbc.a $(B)/libutil.a $(B)/libwinemetal.a -lgdi32 -luser32 -ladvapi32 $(DXGI_IMP) -ldxguid -luuid -Wl,--out-implib,$(B)/libd3d11.a
	$(WINEBUILD) --builtin $@

$(D3D10CORE_DLL): $(D3D10CORE_OBJS) $(D3D11_DLL) $(B)/libutil.a $(R)/src/d3d10/d3d10core.def
	$(EC_CXX) $(LDFLAGS) -o $@ $(D3D10CORE_OBJS) $(R)/src/d3d10/d3d10core.def $(B)/libd3d11.a $(B)/libutil.a -lgdi32 -luser32 -ladvapi32 $(DXGI_IMP) -ldxguid -luuid
	$(WINEBUILD) --builtin $@

clean:
	rm -rf $(B)

.PHONY: all clean
