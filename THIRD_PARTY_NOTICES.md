# Third-party notices

tocafix's own code is under the MIT License (`LICENSE`). Release builds also contain the components below. Ship this file, `LICENSE` and the `LICENSES/` folder with every binary release.

## FFmpeg

`tocafix.exe` (built with `build-mingw.sh`) statically links a cut-down build of FFmpeg, used once to convert the game's Indeo 4.1 videos to MJPEG.

- Version: FFmpeg n6.1.1. Source: https://github.com/FFmpeg/FFmpeg/tree/n6.1.1 (also https://ffmpeg.org/releases/ffmpeg-6.1.1.tar.xz)
- Libraries: libavformat, libavcodec, libswscale, libavutil
- License: GNU Lesser General Public License v2.1 or later (`LICENSES/LGPL-2.1.txt`). Built without `--enable-gpl` or `--enable-nonfree`, and unmodified.
- Exact configuration: `scripts/build-ffmpeg.sh`

FFmpeg is a trademark of Fabrice Bellard, originator of the FFmpeg project. The full source of tocafix and the script above are provided, so you can rebuild `tocafix.exe` against your own or a modified FFmpeg.

## Compiler runtime

The MinGW-w64 GCC build statically links the GCC runtime libraries (libgcc, libstdc++), which are covered by the GCC Runtime Library Exception, and the mingw-w64 runtime, which is in the public domain or under permissive licenses. Neither places conditions on the distributed binaries.

## TOCA Touring Car Championship

TOCA Touring Car Championship is © Codemasters. tocafix contains no game code or data and requires your own copy of the game. This project is not affiliated with or endorsed by Codemasters or Electronic Arts.
