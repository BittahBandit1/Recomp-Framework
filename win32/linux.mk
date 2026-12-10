# Recomp-Framework win32 target, Linux host (aarch64 or x86-64): the same translated game and runtime as win32.mk,
# with SDL3 for windows, input and audio, and DXVK native (host WSI) as the Direct3D 9 backend.
# A game project's Makefile.linux sets FW, GAME_EXE, APP_NAME, GAME_SRC (as for win32.mk) and includes this file.
#   CC / CXX       the (cross) compilers; SYSROOT-style flags go in them (see tools/linux/cc-aarch64.sh)
#   FFMPEG_OUT     where FFmpeg's static libraries were installed (make ffmpeg-linux)
#   DXVK_SO        the built libdxvk_d3d9.so (bundled next to the binary)
CC        ?= cc
CXX       ?= c++
PYTHON    ?= python3
GEN_DIR   ?= gen
BUILD     ?= build-linux
APP_NAME  ?= Game
W32       = $(FW)/win32

WARN       = -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-parentheses-equality \
             -Wno-tautological-constant-out-of-range-compare -Wno-int-conversion -Wno-incompatible-pointer-types \
             -Wno-implicit-function-declaration -Wno-pointer-sign -Wno-format
W32_INC    = -I$(W32)/runtime
DXVK_SRC  ?= $(W32)/../third_party/dxvk
DXVK_INC   = -I$(DXVK_SRC)/include -I$(DXVK_SRC)/include/native/windows -I$(DXVK_SRC)/include/native/directx
CFLAGS    ?= -O1 -g -fno-strict-aliasing $(WARN) $(W32_INC) -D_GNU_SOURCE
GEN_CFLAGS ?= -O2 -g0 -fno-strict-aliasing $(WARN) $(W32_INC)
FFMPEG_INC = -I$(FFMPEG_OUT)/include
FFMPEG_LIBS = $(FFMPEG_OUT)/lib/libavformat.a $(FFMPEG_OUT)/lib/libavcodec.a $(FFMPEG_OUT)/lib/libswscale.a \
              $(FFMPEG_OUT)/lib/libswresample.a $(FFMPEG_OUT)/lib/libavutil.a

GEN_SRC = $(sort $(wildcard $(GEN_DIR)/code_*.c)) $(GEN_DIR)/tables.c
GEN_OBJ = $(patsubst %.c,$(BUILD)/%.o,$(GEN_SRC))
W32_HDR = $(wildcard $(W32)/runtime/*.h)
$(BUILD)/$(GEN_DIR)/%.o: $(GEN_DIR)/%.c $(W32)/runtime/cpu32.h $(W32)/runtime/tables32.h
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -c $< -o $@
$(BUILD)/libgame.a: $(GEN_OBJ)
	rm -f $@; $(AR) rcs $@ $^

W32_RT_C  = rt32.c native32.c imports.c kernel32.c crt.c user32.c misc.c com32.c dinput8.c steam32.c wmvcore.c xaudio2_9.c sdl32.c
W32_RT_CPP = d3d9_bridge.cpp
RT_OBJ   = $(patsubst %.c,$(BUILD)/w32/%.o,$(W32_RT_C)) $(patsubst %.cpp,$(BUILD)/w32/%.o,$(W32_RT_CPP))
GAME_OBJ = $(patsubst %.c,$(BUILD)/game/%.o,$(GAME_SRC))
$(BUILD)/w32/%.o: $(W32)/runtime/%.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(FFMPEG_INC) -c $< -o $@
$(BUILD)/w32/%.o: $(W32)/runtime/%.cpp $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CXX) -std=c++17 -O1 -g -D_GNU_SOURCE -Wno-everything $(W32_INC) $(DXVK_INC) -c $< -o $@
$(BUILD)/game/%.o: %.c $(W32_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

LIBS ?= -lSDL3 -lstdc++ -lm -lpthread -ldl
$(BUILD)/$(APP_NAME): $(BUILD)/libgame.a $(RT_OBJ) $(GAME_OBJ)
	$(CC) -Wl,-rpath,'$$ORIGIN/../lib' $(RT_OBJ) $(GAME_OBJ) $(BUILD)/libgame.a $(FFMPEG_LIBS) $(LIBS) -o $@
linux: $(BUILD)/$(APP_NAME)
linux-runtime: $(RT_OBJ) $(GAME_OBJ)
.PHONY: linux linux-runtime
