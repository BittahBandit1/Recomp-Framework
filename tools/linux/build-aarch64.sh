#!/bin/sh
# Cross-builds a win32-target game for Linux aarch64 on an x86-64 Ubuntu 24.04 host, against the Flatpak
# freedesktop 25.08 aarch64 SDK as the sysroot. Usage: build-aarch64.sh <game project dir> [work dir]
#   needs: clang lld llvm meson ninja glslang-tools flatpak (apt), python3
# Produces <work>/dxvk-build/src/d3d9/libdxvk_d3d9.so.0.* , <work>/ffmpeg/lib/*.a and <project>/build-linux/<APP_NAME>.
set -e
PROJ=$(cd "$1" && pwd); W=${2:-$PWD/linux-work}; FW=$(cd "$(dirname "$0")/../.." && pwd)
mkdir -p "$W"
flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak install --user -y --noninteractive --arch=aarch64 flathub org.freedesktop.Sdk//25.08 org.freedesktop.Platform//25.08 org.freedesktop.Platform.GL.default//25.08
SDK=$HOME/.local/share/flatpak/runtime/org.freedesktop.Sdk/aarch64/25.08/active/files
mkdir -p "$W/sysroot"; ln -sfn "$SDK" "$W/sysroot/usr"; ln -sfn usr/lib "$W/sysroot/lib"
for t in cc:clang cxx:clang++; do
    printf '#!/bin/sh\nexec %s --target=aarch64-unknown-linux-gnu --sysroot=%s -fuse-ld=lld --gcc-toolchain=%s/usr "$@"\n' "${t#*:}" "$W/sysroot" "$W/sysroot" > "$W/${t%%:*}.sh"
    chmod +x "$W/${t%%:*}.sh"
done
cat > "$W/cross.ini" <<INI
[binaries]
c = ['$W/cc.sh']
cpp = ['$W/cxx.sh']
ar = 'llvm-ar'
strip = 'llvm-strip'
pkg-config = 'pkg-config'
[properties]
sys_root = '$W/sysroot'
pkg_config_libdir = '$W/sysroot/usr/lib/aarch64-linux-gnu/pkgconfig:$W/sysroot/usr/share/pkgconfig'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
INI
# DXVK (patched copy: the macOS host-WSI patch plus the Linux host surfaces)
if [ ! -d "$W/dxvk" ]; then
    cp -r "$FW/third_party/dxvk" "$W/dxvk"
    for p in "$FW"/patches/dxvk/*.patch; do (cd "$W/dxvk" && (patch -p1 -R --dry-run -s < "$p" >/dev/null 2>&1 || patch -p1 -s < "$p")); done
fi
[ -d "$W/dxvk-build" ] || meson setup "$W/dxvk-build" "$W/dxvk" --cross-file "$W/cross.ini" --buildtype=release -Denable_d3d9=true \
    -Denable_d3d8=false -Denable_d3d10=false -Denable_d3d11=false -Denable_dxgi=false -Dnative_sdl3=disabled -Dnative_sdl2=disabled -Dnative_glfw=disabled -Dnative_host=true
ninja -C "$W/dxvk-build" src/d3d9/libdxvk_d3d9.so.0.30101
# FFmpeg (the WMV/ASF subset wmvcore.c needs), static
if [ ! -f "$W/ffmpeg/lib/libavcodec.a" ]; then
    [ -d "$W/ffmpeg-src" ] || git clone -q --depth 1 -b n7.1 https://github.com/FFmpeg/FFmpeg.git "$W/ffmpeg-src"
    mkdir -p "$W/ffmpeg-build" && cd "$W/ffmpeg-build"
    "$W/ffmpeg-src/configure" --prefix="$W/ffmpeg" --enable-cross-compile --target-os=linux --arch=aarch64 --cc="$W/cc.sh" --ar=llvm-ar --ranlib=llvm-ranlib --nm=llvm-nm \
        --enable-static --disable-shared --enable-pic --disable-programs --disable-doc --disable-network --disable-autodetect --disable-everything \
        --disable-avdevice --disable-avfilter --enable-demuxer=asf --enable-decoder=wmv1,wmv2,wmv3,wmv3image,vc1,vc1image,msmpeg4v3,wmav1,wmav2,wmapro,wmavoice,wmalossless,pcm_s16le \
        --enable-parser=vc1 --enable-swscale --enable-swresample
    make -j"$(nproc)" install
fi
cd "$PROJ" && make -f Makefile.linux FW="$FW" CC="$W/cc.sh" CXX="$W/cxx.sh" AR=llvm-ar FFMPEG_OUT="$W/ffmpeg" DXVK_SRC="$W/dxvk" -j"$(nproc)" linux
