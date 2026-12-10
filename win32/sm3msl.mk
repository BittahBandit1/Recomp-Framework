# sm3msl (tools/sm3msl): offline D3D9 SM1-3 bytecode -> Metal converter for native Metal renderers. Built from the
# dxbc-spirv (sm3 frontend, SPIR-V backend) and SPIRV-Cross (MSL backend) submodules; nothing of it runs in the game.
# Included by win32.mk.
#   make sm3msl                          build $(SM3MSL)
#   make shaders SHADER_SRC=dir          convert dir/{vs,ps}_*.bin into $(SHADER_OUT): .metal, sm3_shaders.inc and
#                                        shaders.metallib (one function per shader, named like the .bin)
#   make shaders-msl SHADER_SRC=dir      the same without the offline Metal compiler: Metal source batches in
#                                        $(SHADER_OUT)/msl, compiled by the runtime (tools/msl_batches.py)
SM3_DXBC_SRC  = $(W32)/../third_party/dxbc-spirv
SM3_SPVC_SRC  = $(W32)/../third_party/spirv-cross
SM3_DXBC_OUT  = $(BUILD)/dxbc-spirv
SM3_SPVC_OUT  = $(BUILD)/spirv-cross
SM3MSL        = $(BUILD)/sm3msl
SHADER_OUT   ?= $(BUILD)/shaders
SM3_SPVC_LIBS = $(SM3_SPVC_OUT)/libspirv-cross-msl.a $(SM3_SPVC_OUT)/libspirv-cross-glsl.a $(SM3_SPVC_OUT)/libspirv-cross-core.a

ifneq ($(filter ios iossim,$(PLATFORM)),)
# cross builds for the runtime's converter library (iPhoneOS SDK)
SM3_MESON_CROSS = --cross-file $(abspath $(BUILD))/ios-cross.ini
SM3_CMAKE_PLAT  = -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$(IOS_MIN) -DCMAKE_OSX_SYSROOT=$(IOS_SDK)
$(BUILD)/ios-cross.ini:
	@mkdir -p $(BUILD)
	printf "[binaries]\nc = ['xcrun', '-sdk', '$(IOS_SDK_NAME)', 'clang']\ncpp = ['xcrun', '-sdk', '$(IOS_SDK_NAME)', 'clang++']\nar = 'ar'\nstrip = 'strip'\n[built-in options]\nc_args = ['-arch', 'arm64', '$(MINFLAG)']\ncpp_args = ['-arch', 'arm64', '$(MINFLAG)']\nc_link_args = ['-arch', 'arm64', '$(MINFLAG)']\ncpp_link_args = ['-arch', 'arm64', '$(MINFLAG)']\n[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n" > $@
SM3_CROSS_DEP = $(BUILD)/ios-cross.ini
else
SM3_MESON_CROSS =
SM3_CMAKE_PLAT  =
SM3_CROSS_DEP   =
endif
$(SM3_DXBC_OUT)/libdxbc_spv.a: $(SM3_CROSS_DEP)
	@test -f $(SM3_DXBC_SRC)/meson.build || git -C $(W32)/.. submodule update --init --recursive third_party/dxbc-spirv
	@test -d $(SM3_DXBC_OUT) || meson setup $(SM3_DXBC_OUT) $(SM3_DXBC_SRC) --buildtype=release $(SM3_MESON_CROSS)
	ninja -C $(SM3_DXBC_OUT) libdxbc_spv.a
# one stamp for the three libraries: macOS's make (3.81) has no grouped targets, and in a parallel build each library
# would otherwise run its own cmake into the same folder
$(SM3_SPVC_LIBS): $(SM3_SPVC_OUT)/.built
$(SM3_SPVC_OUT)/.built:
	@test -f $(SM3_SPVC_SRC)/CMakeLists.txt || git -C $(W32)/.. submodule update --init third_party/spirv-cross
	cmake -S $(SM3_SPVC_SRC) -B $(SM3_SPVC_OUT) -G Ninja -DCMAKE_BUILD_TYPE=Release -DSPIRV_CROSS_ENABLE_TESTS=OFF -DSPIRV_CROSS_CLI=OFF $(SM3_CMAKE_PLAT) >/dev/null
	ninja -C $(SM3_SPVC_OUT) spirv-cross-msl spirv-cross-glsl spirv-cross-core
	@touch $@
$(SM3MSL): $(W32)/tools/sm3msl/sm3msl.cpp $(W32)/runtime/sm3msl.h $(SM3_DXBC_OUT)/libdxbc_spv.a $(SM3_SPVC_LIBS)
	clang++ -std=c++17 -O2 -I$(SM3_DXBC_SRC) -I$(SM3_DXBC_SRC)/submodules/spirv_headers/include -I$(SM3_SPVC_SRC) \
	    -I$(W32)/runtime $< $(SM3_DXBC_OUT)/libdxbc_spv.a $(SM3_SPVC_LIBS) -o $@
sm3msl: $(SM3MSL)
# the converter as a library for the runtime (shaders first seen while the game runs are converted then, and cached)
SM3MSL_RT = $(BUILD)/sm3msl_lib.o $(SM3_DXBC_OUT)/libdxbc_spv.a $(SM3_SPVC_LIBS)
$(BUILD)/sm3msl_lib.o: $(W32)/tools/sm3msl/sm3msl.cpp $(W32)/runtime/sm3msl.h $(SM3_DXBC_OUT)/libdxbc_spv.a $(SM3_SPVC_LIBS)
	$(PLAT_CXX) -std=c++17 -O2 $(ARCH) $(MINFLAG) -DSM3MSL_LIB -I$(SM3_DXBC_SRC) -I$(SM3_DXBC_SRC)/submodules/spirv_headers/include -I$(SM3_SPVC_SRC) \
	    -I$(W32)/runtime -c $< -o $@

# shaders-src: convert only (.metal per shader + sm3_shaders.inc); shaders: and compile them into shaders.metallib
# (needs Apple's Metal Toolchain, from Xcode); shaders-msl: and pack them as Metal source batches in $(SHADER_OUT)/msl
# instead, which the runtime compiles with macOS's own compiler (Command Line Tools only)
shaders-src: $(SM3MSL)
	@test -n "$(SHADER_SRC)" || { echo "set SHADER_SRC to a directory of dumped shaders (RT_DUMP_SHADERS=1)"; exit 1; }
	@mkdir -p $(SHADER_OUT)/air
	@find $(SHADER_OUT) -maxdepth 2 \( -name '[vp]s_*.metal' -o -name '[vp]s_*.air' \) -delete
	$(SM3MSL) $(SHADER_OUT) "$(SHADER_SRC)"/*.bin
shaders-msl: shaders-src
	python3 $(W32)/tools/msl_batches.py $(SHADER_OUT) $(SHADER_OUT)/msl
shaders: shaders-src
	@ls $(SHADER_OUT)/*.metal | xargs -P $$(sysctl -n hw.ncpu) -I{} sh -c 'xcrun -sdk macosx metal -c "{}" -o $(SHADER_OUT)/air/$$(basename "{}" .metal).air'
	xcrun -sdk macosx metallib $(SHADER_OUT)/air/*.air -o $(SHADER_OUT)/shaders.metallib
	@echo "$$(ls $(SHADER_OUT)/air | wc -l | tr -d ' ') shaders -> $(SHADER_OUT)/shaders.metallib"

.PHONY: sm3msl shaders shaders-src shaders-msl
