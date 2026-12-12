#!/bin/bash
# Builds the AirFeed receiver for macOS (Apple Silicon) as one self-contained program:
# FFmpeg (H.264 and HEVC decoders only), SRT and SDL3 are compiled from source and linked
# in statically, so the Mac it runs on needs nothing installed. Output:
#   mac/dist/AirFeed/      airfeed, "Start AirFeed.command", "Read me.txt"
#   mac/dist/AirFeed-mac.zip
# Needs Xcode's command line tools, git, cmake, ninja and pkg-config (pkgconf).
# Run by .github/workflows/receiver-mac.yml; also works on any Apple Silicon Mac.
set -euo pipefail
cd "$(dirname "$0")"
FFMPEG=n8.1.4 SRT=v1.5.7 SDL=release-3.4.22
export MACOSX_DEPLOYMENT_TARGET=12.0
w=$PWD/build p=$PWD/build/prefix out=$PWD/dist/AirFeed
for t in git cmake ninja pkg-config cc; do command -v $t > /dev/null || { echo "missing: $t"; exit 1; }; done
mkdir -p "$w"
fetch() { [ -d "$w/$1" ] || git -c advice.detachedHead=false clone -q --depth 1 --branch "$2" "$3" "$w/$1"; }
fetch ffmpeg $FFMPEG https://github.com/FFmpeg/FFmpeg
fetch srt $SRT https://github.com/Haivision/srt
fetch sdl $SDL https://github.com/libsdl-org/SDL
cmake_() { cmake -S "$w/$1" -B "$w/$1/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$p" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOSX_DEPLOYMENT_TARGET "${@:2}" > /dev/null
    ninja -C "$w/$1/build" install > /dev/null; }

if [ ! -f "$p/lib/libavcodec.a" ]; then
    echo "building FFmpeg $FFMPEG"
    (cd "$w/ffmpeg" && ./configure --prefix="$p" --enable-static --disable-shared --disable-autodetect \
        --disable-everything --enable-decoder=h264,hevc --disable-programs --disable-doc --disable-network \
        --disable-avformat --disable-avdevice --disable-avfilter --disable-swscale --disable-swresample > /dev/null &&
     make -s -j"$(sysctl -n hw.ncpu)" install > /dev/null)
fi
if [ ! -f "$p/lib/libsrt.a" ]; then
    echo "building SRT $SRT"
    # No encryption: the receiver sets no passphrase, so it would refuse encrypted streams anyway.
    cmake_ srt -DENABLE_ENCRYPTION=OFF -DENABLE_APPS=OFF -DENABLE_SHARED=OFF -DENABLE_STATIC=ON
fi
if [ ! -f "$p/lib/libSDL3.a" ]; then
    echo "building SDL $SDL"
    cmake_ sdl -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_AUDIO=OFF \
        -DSDL_CAMERA=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF -DSDL_HIDAPI=OFF -DSDL_SENSOR=OFF
fi

echo "building the receiver"
rm -rf "$out" dist/AirFeed-mac.zip
mkdir -p "$out"
pc() { PKG_CONFIG_PATH="$p/lib/pkgconfig" PKG_CONFIG_LIBDIR="$p/lib/pkgconfig" pkg-config --static "$@" sdl3 libavcodec libavutil srt; }
cc -O2 -Wall $(pc --cflags) -o "$out/airfeed" ../receiver/airfeed.c $(pc --libs)
codesign --force -s - "$out/airfeed"
cp "Start AirFeed.command" "Read me.txt" "$out/"
chmod +x "$out/airfeed" "$out/Start AirFeed.command"
ditto -c -k --keepParent "$out" dist/AirFeed-mac.zip
echo "done: mac/dist/AirFeed-mac.zip"
