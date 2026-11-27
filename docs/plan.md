# tocafix: first-pass plan

Goal: the player downloads a launcher, points it at the TOCA disc (BIN/CUE or a physical drive) once, then it just plays. No game code or data in this project.

Target: PC v1.0 (`TOURCARS.EXE`, 1997-11-26), Windows only.

## Components

1. **Launcher** (`launcher/`, small native Win32, C++)
   - First run: read the BIN/CUE or physical disc, copy the game files to `%LOCALAPPDATA%\tocafix\game\` (the "HD" dir) and the CD-only content (`SPEECH`, `VIDEO`, ...) to `...\cd\` (the virtual "CD" dir).
   - Verify `TOURCARS.EXE` by hash. Refuse unknown builds.
   - Rip audio tracks 2–6 to files. Transcode the two Indeo 4.1 AVIs (bundled ffmpeg).
   - Every run: start `TOURCARS.EXE "<game>" "<cd>" 0` suspended, inject `tocafix.dll`, resume. No registry, no SETUP.EXE.
   - Small settings file: resolution, MSAA, fps cap, FOV.

2. **Runtime DLL** (`runtime/`, 32-bit, C++)
   - **ddraw / d3d5 layer** (the bulk): our own IDirectDraw2 + surfaces + IDirect3D2 + IDirect3DDevice2 + viewports on top of D3D11.
     - Reports a 640x480x16 mode, renders at native resolution with MSAA (default 4x).
     - Scales TLVERTEX coordinates; overrides PROJECTION for Hor+ widescreen; keeps the HUD 4:3-centred at first.
     - Emulates Lock/Blt/Flip for CPU-drawn front-end surfaces.
   - **Timing:** remove the 30 fps limiter (`0x4662eb`) in races, add a dt floor so 1/dt can't divide by zero, keep the front end at 30 fps (frame-counted timers).
     Then test sim behaviour at 60/144/240 fps. If it misbehaves: fall back to a fixed 30 Hz sim (`0x44a180`) plus interpolated renders (needs car/camera state layout).
   - **Input:** SDL3 gamepad → the game's `joyGetPosEx`/`joyGetDevCaps` (triggers on separate throttle/brake axes) plus DirectInput keyboard passthrough.
   - **Rumble:** read car surface/contact state per sim step; kerbs/off-road = low-frequency motor, contact = impact pulse.
   - **Audio:** `GetDriveTypeA` → DRIVE_CDROM for the virtual CD; MCI / `AIL_redbook_*` → stream the ripped tracks. Video playback → the transcoded files.

## Milestones

1. Launcher boots the game from extracted files with injection (no rendering changes). Proves the handshake and CD-music gate.
2. DDraw/D3D5 layer reaches parity at 640x480 (front end + race).
3. High res + MSAA + widescreen projection.
4. Uncapped race framerate; evaluate physics; interpolation if needed.
5. SDL3 input + triggers; rumble.
6. Audio/video replacement.

## Build

- MSVC or clang-cl, 32-bit (the game is x86). CMake.
- Local only for now (GitHub later, on request). Game files never live in this folder (`_gamefiles/` sits outside it and is for analysis only).
