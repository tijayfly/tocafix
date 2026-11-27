#!/bin/sh
# Cross-compile tocafix (32-bit) with MinGW-w64. Output: build/tocafix.exe + build/tocafix.dll
set -e
cd "$(dirname "$0")"
mkdir -p build
CXX=${CXX:-i686-w64-mingw32-g++}
F="-std=c++17 -O2 -Wall -Wno-multichar -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -static -s"
$CXX $F -shared -o build/tocafix.dll runtime/*.cpp runtime/emu/*.cpp runtime/tocafix-mingw.def -lwinmm -lgdi32 -lwindowscodecs -lole32 -ld3d11 -ldxgi -luuid -ldxguid
${WINDRES:-i686-w64-mingw32-windres} -i launcher/tocafix.rc -o build/tocafix_res.o
[ -f third_party/ffmpeg/lib/libavcodec.a ] || sh scripts/build-ffmpeg.sh
FF="-Ithird_party/ffmpeg/include -DTF_HAVE_FFMPEG"
FFL="-Lthird_party/ffmpeg/lib -lavformat -lavcodec -lswscale -lavutil -lbcrypt -lws2_32 -lsecur32 -lole32 -luser32"
$CXX $F $FF -municode -mwindows -o build/tocafix.exe launcher/*.cpp build/tocafix_res.o -lcomdlg32 -lcomctl32 -lbcrypt $FFL
rm -f build/tocafix_res.o
echo "Done: build/tocafix.exe and build/tocafix.dll"
