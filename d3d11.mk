# d3d11-d3d10: Direct3D 11 / 10 -> Metal 4 unix library (LGPL-2.1+).
#   make -f d3d11.mk          native libd3d11_m4.dylib + tests/m4_d3d11.c
#   make -f d3d11.mk test     run tests with Metal 4 (TESSERA_D3D11_METAL4=1) and Metal 3 (TESSERA_D3D11_METAL4=0)
#   make -f d3d11.mk wine     drop-in winemetal.so for Protium's runtime (forwards SM50* to winemetal.so.protium)
S := src/d3d11-d3d10
B := build/d3d11-d3d10
CFLAGS := -O2 -g -fno-objc-arc -Wall -Wno-unused-function -Wno-deprecated-declarations -mmacosx-version-min=26.0 -ObjC -Isrc/post
POST_CXXFLAGS := -std=c++20 -O2 -g -fobjc-arc -Wall -Wextra -Wno-unused-parameter -mmacosx-version-min=26.0 -Isrc/post -Isrc/backend
FW := -framework Metal -framework MetalFX -framework Foundation -framework QuartzCore -framework CoreGraphics \
      -framework CoreFoundation -framework ColorSync -framework Cocoa -framework IOKit -framework ImageIO -framework UniformTypeIdentifiers -lsqlite3

HDRS := $(S)/winemetal.h $(S)/winemetal_thunks.h $(S)/airconv_thunks.h $(S)/airconv_public.h \
        $(S)/unix/winemetal_metal4.h $(S)/unix/m4_func_meta.h $(S)/unix/m4_queue_guard.h \
        $(S)/unix/m4_event_listener.h $(S)/unix/m4_timestamp.h $(S)/unix/m4_idle_residency.h \
        $(S)/unix/m4_residency_batch.h $(S)/unix/m4_diag.h $(S)/unix/m4_rgb32_unpack.h $(S)/unix/m4_physx_fog.h $(S)/unix/m4_taa_intercept.h $(S)/native/wineunixlib.h src/post/tessera_post.h
POST_HDRS := src/post/tessera_post.h src/common/hud_common.hpp src/backend/metalfx_cnn.inc src/backend/metalfx_v5_weights.inc \
             src/backend/metalfx_next_weights.inc src/backend/anr_runtime.hpp \
             src/backend/dxm_fg_next.hpp src/backend/dxm_fg_next_weights.inc
POST_OBJS := $(B)/post/qos.o $(B)/post/post_metal4.o $(B)/post/dxm_fg_next.o $(B)/post/anr_runtime.o
M4_MOD_SRC := $(S)/unix/m4_func_meta.m $(S)/unix/m4_queue_guard.m $(S)/unix/m4_event_listener.m \
              $(S)/unix/m4_timestamp.m $(S)/unix/m4_idle_residency.m $(S)/unix/m4_residency_batch.m \
              $(S)/unix/m4_diag.m $(S)/unix/m4_rgb32_unpack.m $(S)/unix/m4_physx_fog.m $(S)/unix/m4_taa_intercept.m $(S)/unix/metal_interop_d3d11.m
NATIVE_SRC := $(S)/winemetal_thunks.c $(S)/unix/winemetal_unix.c $(S)/unix/cache.c $(S)/unix/winemetal_metal4.m $(M4_MOD_SRC) $(S)/sm50_stubs.c
WINE_SRC := $(S)/unix/winemetal_unix.c $(S)/unix/cache.c $(S)/unix/winemetal_metal4.m $(M4_MOD_SRC) $(S)/airconv_dlopen.c

all: $(B)/m4_d3d11

$(B)/post/%.o: src/post/%.mm $(POST_HDRS)
	@mkdir -p $(B)/post
	clang++ $(POST_CXXFLAGS) -c $< -o $@

$(B)/post/dxm_fg_next.o: src/backend/dxm_fg_next.mm src/backend/dxm_fg_next.hpp src/backend/dxm_fg_next_weights.inc src/backend/anr_runtime.hpp
	@mkdir -p $(B)/post
	clang++ $(POST_CXXFLAGS) -c $< -o $@

$(B)/post/anr_runtime.o: src/backend/anr_runtime.mm src/backend/anr_runtime.hpp
	@mkdir -p $(B)/post
	clang++ $(POST_CXXFLAGS) -c $< -o $@

$(B)/libd3d11_m4.dylib: $(NATIVE_SRC) $(POST_OBJS) $(HDRS)
	@mkdir -p $(B)
	clang -std=gnu17 $(CFLAGS) -I$(S)/native -I$(S) -I$(S)/unix -DD3D11_M4_NATIVE=1 -dynamiclib \
	  -install_name @rpath/libd3d11_m4.dylib $(NATIVE_SRC) $(POST_OBJS) $(FW) -lc++ -o $@

$(B)/m4_d3d11: tests/m4_d3d11.c $(B)/libd3d11_m4.dylib $(HDRS)
	@mkdir -p $(B)
	clang -std=gnu17 $(CFLAGS) -I$(S)/native -I$(S) -I$(S)/unix -DD3D11_M4_NATIVE=1 tests/m4_d3d11.c \
	  -L$(B) -ld3d11_m4 -Wl,-rpath,@executable_path $(FW) -o $@

test: $(B)/m4_d3d11
	@echo "=== d3d11-d3d10 Metal 4 (TESSERA_D3D11_METAL4=1) ==="; MTL_DEBUG_LAYER=1 TESSERA_D3D11_METAL4=1 $(B)/m4_d3d11
	@echo "=== d3d11-d3d10 Metal 3 (TESSERA_D3D11_METAL4=0) ==="; MTL_DEBUG_LAYER=1 TESSERA_D3D11_METAL4=0 $(B)/m4_d3d11
	@echo "=== d3d11-d3d10 Metal 4 + Shared Post-Chain (TESSERA_D3D11_POST=1) ==="
	MTL_DEBUG_LAYER=1 TESSERA_D3D11_METAL4=1 TESSERA_D3D11_POST=1 TESSERA_POST_UPSCALE=1 TESSERA_POST_PROBE=1 $(B)/m4_d3d11

# Wine's own ntdll/winemac symbols are resolved at load time by Wine's loader.
$(B)/winemetal.so: $(WINE_SRC) $(POST_OBJS) $(HDRS)
	@mkdir -p $(B)
	clang -std=gnu17 $(CFLAGS) -I$(S) -I$(S)/unix -DWINE_UNIX_LIB -dynamiclib \
	  -Wl,-install_name,@rpath/winemetal.so -Wl,-undefined,dynamic_lookup $(WINE_SRC) $(POST_OBJS) $(FW) -lc++ -o $@
	codesign -f -s - $@

wine: $(B)/winemetal.so

RUNTIME ?= $(HOME)/projects/protium-release/runtime-d3d12mtl

install: $(B)/winemetal.so
	@for rt in "$(RUNTIME)" "$(dir $(patsubst %/,%,$(RUNTIME)))runtime-stock"; do \
	  unixdir="$$rt/lib/wine/aarch64-unix"; \
	  if [ -f "$$unixdir/winemetal.so" ]; then \
	    if [ ! -f "$$unixdir/winemetal.so.protium" ]; then \
	      if LC_ALL=C grep -q -a -E "d3d11-d3d10:" "$$unixdir/winemetal.so"; then \
	        echo "ERROR: $$unixdir/winemetal.so is already a forwarder and winemetal.so.protium is missing!" >&2; exit 1; \
	      fi; \
	      cp "$$unixdir/winemetal.so" "$$unixdir/winemetal.so.protium"; \
	    fi; \
	    rm -f "$$unixdir/winemetal.so" && cp $(B)/winemetal.so "$$unixdir/winemetal.so" && ln -sf winemetal.so "$$unixdir/wmorig.so" && echo "installed d3d11-d3d10 (Metal 4 winemetal.so) into $$unixdir"; \
	  fi; \
	done
	@python3 tools/patch_dxmt_rgb32.py "$(RUNTIME)" "$(dir $(patsubst %/,%,$(RUNTIME)))runtime-stock"

clean:
	rm -rf $(B)

.PHONY: all test wine install clean
