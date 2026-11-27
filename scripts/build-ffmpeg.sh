#!/bin/sh
# Builds the cut-down static FFmpeg the launcher uses to convert TOCA's Indeo 4.1 videos (LGPL 2.1+).
# Output: third_party/ffmpeg/{include,lib}. Needs git and the i686-w64-mingw32 toolchain.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=${WORK:-/tmp/tocafix-ffmpeg}
[ -d "$WORK/src" ] || git clone --depth 1 --branch n6.1.1 https://github.com/FFmpeg/FFmpeg.git "$WORK/src"
cd "$WORK/src"
./configure --prefix="$WORK/out" --target-os=mingw32 --arch=x86 --cross-prefix=i686-w64-mingw32- \
  --enable-static --disable-shared --disable-programs --disable-doc --disable-everything --enable-small \
  --enable-decoder=indeo4 --enable-decoder=pcm_u8 --enable-decoder=pcm_s16le \
  --enable-encoder=mjpeg --enable-encoder=pcm_u8 --enable-encoder=pcm_s16le \
  --enable-demuxer=avi --enable-muxer=avi --enable-protocol=file --enable-swscale
make -j"$(nproc)"
make install
mkdir -p "$ROOT/third_party/ffmpeg/lib"
cp -r "$WORK/out/include" "$ROOT/third_party/ffmpeg/"
cp "$WORK/out/lib/"lib{avformat,avcodec,swscale,avutil}.a "$ROOT/third_party/ffmpeg/lib/"
