#!/bin/sh
# Cross-compiles Circuit from Linux into build/windows/Circuit-<version>-windows-x86_64.zip. Needs mingw-w64's GCC 13 or
# newer, nasm and a finished "build_circuit.py pipeline", as it uses the game code that made.
set -eu
cd "$(dirname "$0")/.."
version=$(python3 -c 'import json; print(json.load(open("games/acff/game.json"))["version"])')
out=$PWD/build/windows
deps=$out/deps
name=Circuit-$version-windows-x86_64
mkdir -p "$deps"

sdl=$deps/SDL3-3.4.22
if [ ! -d "$sdl" ]; then
    curl -fsSL https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-devel-3.4.22-mingw.tar.gz | tar xz -C "$deps"
fi

# Just the decoders the game uses, the same as in the AppImage. The DLLs keep the prefix as text, so it can't be a real folder.
if [ ! -d "$deps/ffmpeg" ]; then
    rm -rf "$deps/FFmpeg-src"
    git -c advice.detachedHead=false clone -q --depth 1 --branch n9.1 https://github.com/FFmpeg/FFmpeg "$deps/FFmpeg-src"
    (cd "$deps/FFmpeg-src"
     ./configure --prefix=/ffmpeg --arch=x86_64 --target-os=mingw32 --cross-prefix=x86_64-w64-mingw32- --enable-cross-compile \
        --enable-shared --disable-static --disable-programs --disable-doc --disable-autodetect --extra-ldflags=-static \
        --disable-everything --disable-avformat --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
        --enable-decoder=h264,atrac3,atrac3p --enable-parser=h264
     make -j"$(nproc)"
     make install DESTDIR="$deps")
fi

PKG_CONFIG_LIBDIR=$deps/ffmpeg/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=$deps cmake -S . -B "$out/cmake" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPSPRECOMP_BUILD_TESTS=OFF \
    -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ \
    -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres -DSDL3_DIR="$sdl/x86_64-w64-mingw32/lib/cmake/SDL3"
cmake --build "$out/cmake"

rm -rf "${out:?}/$name" "$out/$name.zip"
mkdir -p "$out/$name/licenses"
x86_64-w64-mingw32-strip -o "$out/$name/circuit.exe" "$out/circuit.exe"
cp "$sdl/x86_64-w64-mingw32/bin/SDL3.dll" "$deps"/ffmpeg/bin/avcodec-*.dll "$deps"/ffmpeg/bin/avutil-*.dll "$out/$name/"
cp LICENSE "$out/$name/licenses/Circuit.txt"
cp engine/LICENSE "$out/$name/licenses/PSPRecomp.txt"
cp "$sdl/LICENSE.txt" "$out/$name/licenses/SDL.txt"
cp "$deps/FFmpeg-src/COPYING.LGPLv2.1" "$out/$name/licenses/FFmpeg.txt"
cp games/acff/port/fonts/OFL-*.txt "$out/$name/licenses/"
(cd "$out" && python3 -m zipfile -c "$name.zip" "$name")
