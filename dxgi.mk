PROTIUM_APP ?= $(HOME)/projects/protium-release/Protium.app
RUNTIME ?= $(HOME)/projects/protium-release/runtime-d3d12mtl
WINE_BUILD ?= $(HOME)/projects/proton-macos-build/wine-arm64ec
TOOLCHAIN ?= $(HOME)/projects/proton-macos-toolchain/llvm-mingw-20261020-ucrt-macos-universal
DXH := third_party/DirectX-Headers
B := build/x64

EC_CXX := $(TOOLCHAIN)/bin/arm64ec-w64-mingw32-clang++ -marm64x
PE_CXXFLAGS := -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
               -Iinclude -Isrc/frontend -I$(DXH)/include -I$(DXH)/include/directx -DWIN32_LEAN_AND_MEAN
WINEBUILD := $(WINE_BUILD)/tools/winebuild/winebuild

HEADERS := $(wildcard include/*.h src/common/*.hpp src/frontend/*.hpp src/dxgi/*.hpp)
DXGI := $(B)/dxgi.dll
DXGI_SRC := src/dxgi/dxgi.cpp src/dxgi/dxgi_output.cpp src/dxgi/dxgi_dxmt_bridge.cpp \
            src/dxgi/dxgi_dxmt_swapchain.cpp src/dxgi/dxgi_config.cpp src/dxgi/dxgi_fullscreen.cpp \
            src/dxgi/dxgi_buffers.cpp

all: $(DXGI)

$(DXGI): $(DXGI_SRC) src/dxgi/dxgi.def $(HEADERS)
	@mkdir -p $(dir $@)
	$(EC_CXX) $(PE_CXXFLAGS) -shared -static -o $@ $(DXGI_SRC) src/dxgi/dxgi.def -lgdi32
	$(WINEBUILD) --builtin $@

install: $(DXGI)
	@test -d "$(RUNTIME)" || { cp -R "$(PROTIUM_APP)/Contents/SharedSupport/runtime" "$(RUNTIME)" && echo "copied Protium's runtime to $(RUNTIME)"; }
	@lib="$(RUNTIME)/lib/wine"; \
	  [ -d "$$lib/aarch64-windows" ] || { echo "ERROR: $$lib/aarch64-windows does not exist" >&2; exit 1; }; \
	  [ ! -f "$$lib/aarch64-windows/dxgi.dll" ] || test -f "$$lib/aarch64-windows/dxgi.dll.protium" || cp "$$lib/aarch64-windows/dxgi.dll" "$$lib/aarch64-windows/dxgi.dll.protium"; \
	  [ -f "$$lib/aarch64-windows/dxgm.dll" ] || [ ! -f "$$lib/aarch64-windows/dxgi.dll.protium" ] || python3 -c 'import sys; d=bytearray(open(sys.argv[1],"rb").read()); d=d.replace(b"dxgi.dll\x00",b"dxgm.dll\x00"); open(sys.argv[2],"wb").write(d)' "$$lib/aarch64-windows/dxgi.dll.protium" "$$lib/aarch64-windows/dxgm.dll"; \
	  cp "$(DXGI)" "$$lib/aarch64-windows/dxgi.dll" && echo "installed dxgi.dll into $$lib/aarch64-windows/dxgi.dll"

clean:
	rm -f $(DXGI)

.PHONY: all install clean
