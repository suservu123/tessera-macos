# VK_LAYER_TESSERA_metal4 — Production Vulkan -> Metal 4 Enhancement & Post-Processing Layer
# Built on KosmicKrisp Metal 4 + Tessera shared src/post/ engine (FXAA, MetalFX Spatial + DXM-SR,
# built-in DXM-FG Next v3.2 + legacy ANR FG fallback, HDR10 PQ->EDR, P-core QoS, Disk PipelineCache, Watchdog).
#
#   make -f vulkan.mk          build build/vulkan/libtessera_vk.dylib + manifest + m4_vk_test
#   make -f vulkan.mk test     run live KosmicKrisp Metal 4 GPU test suite under MTL_DEBUG_LAYER=1
#   make -f vulkan.mk install  install layer into runtime-d3d12mtl & runtime-stock
#   make -f vulkan.mk clean    remove build/vulkan
B := build/vulkan
RUNTIME ?= $(HOME)/projects/protium-release/runtime-d3d12mtl
ICD ?= $(RUNTIME)/share/vulkan/icd.d/kosmickrisp_mesa_icd.aarch64.json
LOADER ?= $(RUNTIME)/lib/external/libvulkan.1.dylib

CXX := clang++
CXXFLAGS := -std=c++20 -O2 -g -fobjc-arc -Wall -Wextra -Wno-unused-parameter -mmacosx-version-min=26.0 \
            -Isrc/post -Isrc/vulkan -Isrc/backend
FW := -framework Metal -framework MetalFX -framework Foundation -framework QuartzCore \
      -framework CoreGraphics -framework Cocoa -framework IOKit

POST_HDRS := src/post/tessera_post.h src/common/hud_common.hpp src/backend/anr_runtime.hpp \
             src/backend/dxm_fg_next.hpp src/backend/dxm_fg_next_weights.inc
VK_HDRS := src/vulkan/vk_mini.h src/vulkan/vk_cache.hpp $(POST_HDRS)

OBJS := $(B)/qos.o $(B)/post_metal4.o $(B)/dxm_fg_next.o $(B)/anr_runtime.o $(B)/vk_cache.o $(B)/vk_layer.o

all: $(B)/libtessera_vk.dylib $(B)/tessera_vk_layer.json $(B)/m4_vk_test

$(B)/%.o: src/post/%.mm $(POST_HDRS)
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/%.o: src/vulkan/%.mm $(VK_HDRS)
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/dxm_fg_next.o: src/backend/dxm_fg_next.mm src/backend/dxm_fg_next.hpp src/backend/dxm_fg_next_weights.inc src/backend/anr_runtime.hpp
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/anr_runtime.o: src/backend/anr_runtime.mm src/backend/anr_runtime.hpp
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/libtessera_vk.dylib: $(OBJS)
	@mkdir -p $(B)
	$(CXX) -dynamiclib -Wl,-install_name,@rpath/libtessera_vk.dylib $(OBJS) $(FW) -o $@
	codesign -f -s - $@

$(B)/tessera_vk_layer.json: src/vulkan/tessera_vk_layer.json
	@mkdir -p $(B)
	cp -f $< $@

$(B)/m4_vk_test: tests/m4_vk_test.mm src/vulkan/vk_mini.h src/post/tessera_post.h
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) tests/m4_vk_test.mm $(FW) -o $@

test: all
	@echo "=== VK_LAYER_TESSERA_metal4 End-to-End Metal 4 GPU Suite ==="
	MTL_DEBUG_LAYER=1 TESSERA_VK_LOADER="$(LOADER)" VK_DRIVER_FILES="$(ICD)" \
	  VK_ADD_LAYER_PATH="$(CURDIR)/$(B)" VK_INSTANCE_LAYERS=VK_LAYER_TESSERA_metal4 \
	  $(B)/m4_vk_test

install: $(B)/libtessera_vk.dylib src/vulkan/tessera_vk_layer.json
	@for rt in "$(RUNTIME)" "$(dir $(patsubst %/,%,$(RUNTIME)))runtime-stock"; do \
	  if [ -d "$$rt/lib/external" ]; then \
	    rm -f "$$rt/lib/external/libtessera_vk.dylib"; \
	    cp $(B)/libtessera_vk.dylib "$$rt/lib/external/libtessera_vk.dylib"; \
	    mkdir -p "$$rt/share/vulkan/implicit_layer.d"; \
	    sed 's|"./libtessera_vk.dylib"|"../../../lib/external/libtessera_vk.dylib"|' \
	      src/vulkan/tessera_vk_layer.json > "$$rt/share/vulkan/implicit_layer.d/tessera_vk_layer.json"; \
	    echo "installed VK_LAYER_TESSERA_metal4 into $$rt"; \
	  fi; \
	done

clean:
	rm -rf $(B)

.PHONY: all test install clean
