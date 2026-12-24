# tocafix

A modern-Windows layer for **TOCA Touring Car Championship** (PC, 1997). A launcher starts the original game with a runtime DLL, loaded as `ddraw.dll` from the installed game folder, that replaces its rendering, input, audio and video playback and patches it in memory. Your disc or image is never modified.

You need your own copy of the game (original PC release, v1.0) as a bin/cue image or physical disc. This project contains no game code or data.

## Enhancements

**Graphics**
- Direct3D 11 renderer in place of DirectDraw/Direct3D 5
- Native resolution (fullscreen borderless) with widescreen support in races
- MSAA, anisotropic filtering, texture filtering on the dashboard
- Draw distance 2.5× the original, with the game's distance fog kept
- Every car always uses its most detailed model
- Removed legacy resolution and detail toggles
- Texture filtering ON/OFF in the graphics menu - on by default, OFF shows sharp, pixelated textures

**Frame rate**
- Races run at your display's refresh rate. Physics stay at the original 30 Hz, and the 3D scene is redrawn in between with cars, wheels and camera blended between simulation steps. The HUD stays exactly as the game draws it.

**Controls**
- XInput gamepads: analogue triggers for throttle and brake
- A connected pad is correctly identified as a Joystick on first run, with pad-appropriate sensitivity settings applied
- Additional gamepad buttons can be mapped through the game's existing Joystick options
- Start skips videos and the title screen, and pauses in races

**Rumble**
- Kerbs, grass and gravel, contact and wheelspin/slides scaled by severity

**Audio & video**
- CD music from tracks ripped at install
- Intro and cutscene videos work again: Indeo 4 is converted to MJPEG on first run and played by the runtime

**Extras menu**
- Unlock everything option and individual cheat toggles, saved between sessions
- Quality of life options:
  - Storm flashes ON/OFF - off by default, removes the sudden fullscreen white flashes during storms
  - Canned spins ON/OFF - off by default, removes the faked sudden imbalance when the car slides, leaving it to the actual physics

**Setup**
- First run installs from the disc or a `.cue` image: the data track is copied and the audio tracks ripped
- Any problems, file a GitHub issue and attach `tocafix.log`

## Usage

Run `tocafix.exe`. First run installs the game into `%LOCALAPPDATA%\tocafix\`.

## Building

`build-mingw.sh` cross-compiles with MinGW-w64 (i686) and builds the cut-down FFmpeg used for video conversion on first use (`scripts/build-ffmpeg.sh`). `build.bat` builds with MSVC, without the video converter.

## Notes

Reverse-engineering notes are in `docs/re-notes.md`.

## Licence

tocafix is MIT licensed (`LICENSE`). The launcher includes FFmpeg under the LGPL 2.1+; see `THIRD_PARTY_NOTICES.md`. TOCA Touring Car Championship is © Codemasters; this project is not affiliated with Codemasters or Electronic Arts.
