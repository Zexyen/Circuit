#!/bin/sh
# Packs Circuit into build/appimage/Circuit-<version>-x86_64.AppImage. Needs Docker, appimagetool and a finished
# "build_circuit.py pipeline", as it uses the game code that made.
set -eu
cd "$(dirname "$0")/.."
version=$(python3 -c 'import json; print(json.load(open("games/acff/game.json"))["version"])')
out=build/appimage
app=$out/AppDir
mkdir -p "$out"

# A build only runs on systems with the same glibc or newer, so this uses an older Ubuntu. 22.04 is too old, its C++ library has no clock_cast.
# FFmpeg gets just the decoders the game uses, a distro's own build drags in 80 more libraries.
docker build -t circuit-appimage - <<'DOCKER'
FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates git python3 clang cmake ninja-build glslc nasm make pkg-config \
    libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev libdbus-1-dev libwayland-dev libxkbcommon-dev wayland-protocols libdecor-0-dev \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev libegl-dev libgl-dev libdrm-dev libgbm-dev
RUN git clone -q --depth 1 --branch release-3.4.22 https://github.com/libsdl-org/SDL /src/SDL \
 && cmake -S /src/SDL -B /src/SDL/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_INSTALL_PREFIX=/usr/local -DCMAKE_INSTALL_LIBDIR=lib -DSDL_TESTS=OFF \
 && cmake --build /src/SDL/build && cmake --install /src/SDL/build --strip
RUN git clone -q --depth 1 --branch n9.1 https://github.com/FFmpeg/FFmpeg /src/FFmpeg && cd /src/FFmpeg \
 && ./configure --cc=clang --prefix=/usr/local --enable-shared --disable-static --disable-programs --disable-doc --disable-autodetect \
    --disable-everything --disable-avformat --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample \
    --enable-decoder=h264,atrac3,atrac3p --enable-parser=h264 \
 && make -j"$(nproc)" && make install && ldconfig
DOCKER

rm -rf "$app"
mkdir -p "$app/usr/bin" "$app/usr/lib" "$app/usr/share/licenses"
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD:/circuit" -w /circuit circuit-appimage sh -euc '
    cmake -S . -B build/appimage/cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ -DPSPRECOMP_BUILD_TESTS=OFF \
        -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON "-DCMAKE_INSTALL_RPATH=\$ORIGIN/../lib"
    cmake --build build/appimage/cmake
    app=build/appimage/AppDir
    strip -o $app/usr/bin/circuit build/appimage/circuit
    cp -L /usr/local/lib/libSDL3.so.0 /usr/local/lib/libavcodec.so.63 /usr/local/lib/libavutil.so.61 $app/usr/lib/
    cp /src/SDL/LICENSE.txt $app/usr/share/licenses/SDL.txt
    cp /src/FFmpeg/COPYING.LGPLv2.1 $app/usr/share/licenses/FFmpeg.txt'
cp LICENSE "$app/usr/share/licenses/Circuit.txt"
cp engine/LICENSE "$app/usr/share/licenses/PSPRecomp.txt"
cp games/acff/port/fonts/OFL-*.txt "$app/usr/share/licenses/"
cp assets/icon.png "$app/circuit.png"
cat > "$app/circuit.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Circuit
Comment=Armored Core: Formula Front International
Exec=circuit
Icon=circuit
Categories=Game;
DESKTOP
cat > "$app/AppRun" <<'APPRUN'
#!/bin/sh
here=$(dirname "$(readlink -f "$0")")
# The launcher looks for a disc in the folder it's started from, and a double click could start it from anywhere.
if [ $# -eq 0 ] && [ -n "${APPIMAGE:-}" ]; then cd "$(dirname "$APPIMAGE")"; fi
exec "$here/usr/bin/circuit" "$@"
APPRUN
chmod +x "$app/AppRun"
ARCH=x86_64 appimagetool --no-appstream "$app" "$out/Circuit-$version-x86_64.AppImage"
