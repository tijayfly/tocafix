# TOURCARS.EXE reverse-engineering notes

Target: **TOCA Touring Car Championship, PC, v1.0** — `TOURCARS.EXE`, 788,480 bytes, PE timestamp 1997-11-26 15:13:40 UTC.
MSVC 5 (linker 5.0), Release build (`C:\WorkDir\game\Release\tourcars.pdb`, PDB not shipped). No packer/DRM. Image base 0x400000, **no relocations**.

All addresses are VAs in this build. Identify the build by hash before hooking anything.

## Imports (the whole surface our layer must cover)

| DLL | Used for |
|---|---|
| DDRAW | `DirectDrawCreate` → IDirectDraw2; Direct3D via QueryInterface (IID_IDirect3D2), HAL device |
| DINPUT | `DirectInputCreateA` (keyboard) |
| WINMM | `joyGetPosEx` / `joyGetDevCapsA` (joystick), `mciSendCommandA` (CD audio), `waveOutGetNumDevs` |
| mss32 (Miles) | samples + `AIL_redbook_*` (CD audio) |
| DPLAYX | multiplayer (out of scope) |
| KERNEL32 | `QueryPerformanceCounter/Frequency`, `GetTickCount`, `GetDriveTypeA`, `OpenFile`, ... |

## Launch handshake

- `SETUP.EXE` launches: `"<GameDir>\Tourcars.exe" "<GameDir>" "<CDPath>" <CardHintIndex>`
  (registry `HKLM\SOFTWARE\Codemasters\Touring Car`: `GameDirectory`, `CD_Drive`, `CardHintIndex`).
- `0x46325f`: tokenises the command line (`0x49df70`); **must be exactly 3 tokens**, otherwise "You cannot run the TourCars.exe program directly !".
  Token 0 → HD path (`0x49d3d1`, stored at 0x633fe8), token 1 → CD path (`0x49d466`, stored at 0x6340f0).
- `0x468171` "is real CD": true iff CDPath != HDPath **and** `GetDriveTypeA("X:\") == DRIVE_CDROM`. It gates the CD-music options (callers 0x46841a, 0x46b06f, 0x46b29c, 0x46bdca).
  → Our layer: hook `GetDriveTypeA` for the virtual CD folder and serve the MCI/AIL redbook calls from ripped tracks.

## Main loop and timing

- WinMain-ish `0x499cb0`: Peek/Get/Dispatch loop; while the app is active (WM_ACTIVATEAPP → 0x5ab8a4) it calls the per-frame tick **`0x4632fe`**.
- Front end: frame-counted timers (e.g. attract timeouts 0x708/0x1518 frames). Limiter set by `0x466260(2, 60)` → **30 fps**.
- Race frame **`0x44a320`** (called from 0x46332e):
  1. `0x44a180`: **simulation update**
  2. `call [0x4ed710 + cfg->viewMode*4]`: **render** for the current camera mode (runtime-filled table; e.g. 0x41f5a0, 0x45ed50). Each render fn ends with: if `substep` flag (0x4bdefc), call `0x44a180` again; then **`0x48229e` = present** (Flip / Blt).
  3. `0x412b00`: measure frame time
  4. `0x4662eb`: busy-wait limiter (QPC + PeekMessage). Race sets it via `0x466260(2, 30+30)` in 0x44ef02 → **30 fps cap**.
- **dt** `0x4ad080` is 16.16 fixed point in units of **1/25 s** (0x10000 = 40 ms); `0x4ad084` = 1/dt.
  `0x412b00`: dt = QPC delta / (freq/25). If dt > 1.5: halve it and set substep = 1 (two sim steps); if dt > 3.0: clamp to 1.5 and set substep. **No lower clamp.** dt == 0 would divide by zero in the 1/dt calc.
  cfg+0x8c doubles dt (half-rate mode?).
- `0x412c50(fps)` fixed-dt presets: 30 → 0xd555, 20 → 0x14000, 15 → 0x1aaaa, else 0x10000 (no direct callers found; possibly via table).
- Integration example: `0x412ce0` scales velocity components (+0x18/+0x3c/+0x48) by dt into (+0x14/+0x38/+0x44). dt is read in only ~9 functions (0x406d20, 0x40cb40, 0x40e362, 0x412c79, 0x412ce0, 0x4195cd, 0x444a80, ...).
- **Conclusion:** the sim is already variable-timestep (designed for 15–30 fps on 1997 hardware), and sim and render are separate calls. Uncapping is mechanically simple. Behaviour at very small dt (>60 fps) is untested and must be verified in-game.

## Rendering (Direct3D 5 / IDirect3DDevice2)

- Device: IDirect3D2 → HAL (`0x485f34`). Uses DrawPrimitive (vtbl+0x74, ~26 sites) and DrawIndexedPrimitive (+0x78, ~9), SetRenderState (+0x5c, 108 sites).
- Vertex types: **D3DVT_LVERTEX (2)** for transformed 3D (D3D applies WORLD/VIEW/PROJ) and **D3DVT_TLVERTEX (3)** for pre-transformed (2D/HUD and some 3D).
- SetTransform (+0x68): WORLD in 0x488b39/0x486eee, VIEW in 0x49a510, **PROJECTION in 0x48e88d and 0x48eb15** (the latter converts a 16.16 matrix).
- Projection `0x48e88d`: near 1.0, far **5000.0**, m11 = 0.7*2.0 = 1.4, m22 = 0.7*2.5 = 1.75 → fixed aspect, no screen-ratio input. Widescreen = rescale m11 in our SetTransform(PROJECTION).
  Viewport `0x48e7e6` (D3DVIEWPORT, scale = size/2).
- Display modes: the EnumDisplayModes callback `0x49e93d` **only accepts 320x240, 512x384, 640x480** at 8/16 bpp (Low/Medium/High). Mode table at 0x598290 (stride 0x70 per device). SetDisplayMode in 0x481540.
  → Report 640x480x16 to the game; render at native resolution internally (scale TL coords and viewport).
- Heavy DirectDraw surface use: Lock (~37 sites), Blt (~19), Flip (6), BltFast. Front-end images/fonts are likely CPU-written → our layer needs proper DDraw surface emulation, not just D3D.

## Platform layer ("driver" module, ~0x480e00–0x49b000)

- ~205 functions. Not just graphics: also file I/O (0x485b50 open, 0x485d72 read, 0x485e08 seek, 0x485e77 close), input (0x4927b0, 0x4929c0 joyGetPosEx, 0x492b31 joystick setup, 0x492f44 keys), and the window/message loop (0x499cb0).
- Device pointer: `[0x4b98f4]+0xc` (IDirect3DDevice2), 148 call sites. **121 are inside the module, 27 in game code**: mostly SetRenderState / SetLightState in render functions 0x441d50, 0x442570, 0x442fd0, 0x443070, 0x47c790.
- DrawPrimitive outside the module: ~7 sites (0x44217d, 0x442f4a, 0x443040, 0x443246, 0x443294, 0x47cac1, 0x47cb0f).
- Texture/surface objects are touched outside the module too (Lock/Unlock, table at 0x597cb0).
- Main draw wrappers inside the module (many callers): 0x48f9ec (37), 0x4903fd (37), 0x4901fe (34), 0x498ff0 (35), 0x490670 (23).

**Decision: hybrid.** API translation (D3D5/DDraw → D3D11) as the base layer, because textures, surfaces, the CPU-drawn front end and the scattered direct calls all need it. Plus targeted hooks on a handful of game functions where meaning matters: projection (0x48e88d, 0x48eb15), viewport (0x48e7e6), present (0x48229e), the mode filter (0x49e93d), the frame timer/limiter (0x412b00, 0x4662eb).

## Media

- Videos `VIDEO\CODIES.AVI`, `VIDEO\PC1-NKF.AVI`: **Indeo 4.1 (IV41)**. Not on modern Windows. Transcode at install time and replace playback.
- CD audio: tracks 2–6 of the disc. Rip at install time.

## Open questions

- Which per-frame logic isn't dt-scaled (AI, damping, effects)? Needs in-game testing at high fps.
- Car state layout (transforms, surface type, contact flags) for interpolation and rumble.
- Input path for the analogue throttle/brake options (joyGetPosEx axes used?).
- How the front end draws (Lock/Blt vs D3D).

## Software 3D pipeline (widescreen)

- Camera clip matrix copied to 0x4b9640 by 0x47a3d0 (ret 4); combined object*camera matrix at 0x5622a8 built
  there and in many per-object routines (0x488b39, 0x48b969, 0x48cdd7, 0x486eee, 0x47a710) from 0x4b9640.
- 0x47e340: transforms vertices (clip x = column 0 of the combined matrix; clip test |x| <= w, near w <= 0.25)
  and projects to TLVERTEX at 0x5ad058. 0x4879b9 clips polygons and re-projects.
- Projection constants from 0x48f4e3(short vp[4] = x, y, w, h): halfW 0x5ba9b0, halfH 0x5ba9b4, xoff 0x5b655c, yoff 0x5b6560.
- Hor+ (widescreen.cpp): column 0 of 0x4b9640 *= k (k = 4/3 / aspect) via a call inserted at 0x47a3e5;
  halfW /= k with the centre kept, in our replacement for 0x48f4e3. Only for 16-bit full-width viewports.

## Cheats (player-name codes)

- Encrypted with key "COPYRIGHT": plain = enc - key + 0x40 (+26 if < 'A'). Decoder at 0x4286c0.
- 0x427c70 (fun cheats): CMSTARS, CMNOHITS, CMMICRO, CMCOPTER, CMHANDY, CMMAYHEM, CMRAINUP, CMTOON, CMFOLLOW,
  CMCHUN, CMCATDOG, CMUPSIDE, CMIMPOSS; plain TANK / FLEXMOBILE / LAVALAND are bonus-car / horizon names.
- Unlock codes still to locate: JHAMMO (all tracks), CMGARAGE (bonus cars), PATSCREEM (TOCA Showdown, mirrored), CMLOCK.

## Frontend menus
- State table 0x4b7930: {id, handler} pairs, ids 0..0x34; lookup 0x46a890(id) (only caller: main loop 0x463597). Handler is stdcall(cfg) → next state. Current/prev state 0x52bf14 / 0x52bf10.
- Menu: header 0x2c (title[0x20], +0x20 own state, +0x24 back state, +0x28 count, +0x29 sel), items 0x44: text[0x20], +0x20 enabled, +0x24 next state, +0x28 transition id (0x10 = backwards), +0x2c 1, +0x30/+0x34 left/right handlers stdcall(menu,cfg) (select calls +0x34 if +0x30 set), +0x38/+0x3c left/right enable, +0x40 help char*.
- 0x46e7f8(menu) intro transition, 0x46e2f2(menu,cfg) per-frame run; 0x52eb10 = shared "menu up" flag.
- Main menu 0x4b6798 (state 2, handler 0x468a01, strings set by 0x468946); options menu 0x4b7218 (state 0x1c).
- Unlock flags: cfg+0x84 GONGOGO (all cars, read 0x475426), cfg+0x90 JHAMMO (all tracks, 0x46c6b3), cfg+0x38 / 0x4696f9(1) PATSCREEM, cfg+0x3c/+0x40 CMGARAGE. CMLOCK (0x476ce9) clears 0x38/3c/40.
- Save config: 0x466f85(cfg) writes TOURCARS.CFG (0x654 bytes); normally only on QUIT (state 0x34).

## Race timing / draw distance
- Race frame 0x44a320 ends with 0x412b00 (variable dt into 0x4ad080, 16.16 in 1/25 s, >1.5 split into substeps via 0x4bdefc; XBOOSTME = cfg+0x8c doubles dt) then the limiter 0x4662eb (period from 0x466260(2,60) at race setup 0x44fd18 = 30 fps). tocafix replaces the call at 0x44a4c6.
- Detail level cfg+0x328 (0..3), resolution cfg+0x324. 0x4522be sets per-detail fog end / far clip 0x4f2638 (150/200/250 units), fog start 0x4af5bc (30; 10 in rain), LOD distances 0x4f263c / 0x4f265c (squared). Rain overrides 0x4f2638 = 100. Projection setup 0x48f069(?, near, fogStart, fogEnd, ?, ?) ret 0x18.
- TL vertex fog: specular alpha; D3D FOGENABLE/FOGCOLOR render states.

## Sound
- 84 race samples loaded in name-table order (0x4ae0e8) from DATA\SOUND{DRY,WET,DLO,WLO}.BFP by 0x424770; images at 0x562058[id]. 0x47953c(id, loops, vol, ?, pan, &handle) plays one. Collision sound handler 0x424840(pos*, type, &strength, flag). Per-car/wheel surface sound 0x4253e0; wheel surfaces 0x4d3838[car*4+wheel] (0 tarmac, 2 grass, 3 gravel).
- Red Book music: 0x479e17 open, 0x479e68 play(track, vol), 0x479fc4 poll/loop (status 3 = stopped -> replay).

## Frontend extras
- Menus support at most 5 visible items (0x46e00e counts item+0x2c == 1 over 5 slots).
- Menu icons: item+0x28 = icon id; 0x4705d7(id, x, y, highlighted) ret 0x10. Sheets 0x52ec64/68/60/6c, 12 icons each, 88x56 cells on a 89x57 grid, 3 columns, normal + highlighted rows.
- 0x468653 clears all cheat flags (startup, mode select); 0x47759b clears those not allowed in the current mode (cheat screen exit); 0x476da8(idx) = allowed in mode.

## Videos
- MCI "avivideo": OPEN element (flags 0x30200), MCI_WINDOW, MCI_PUT destination, MCI_PLAY notify, CLOSE. Files VIDEO\CODIES.AVI, VIDEO\PC1-NKF.AVI: Indeo 4.1 320x240 15 fps + PCM 8-bit mono 22 kHz.

## Race frame structure (for in-engine interpolation)
- Phase index cfg+0x5f8. Per-phase tables filled by 0x44a320: sim 0x4ed6b8[phase] (called from 0x44a180 at 0x44a2df), render 0x4ed710[phase] (called at 0x44a4ba). Racing phase 4: sim 0x448100, render 0x4480b0 -> 0x45eab0 (3D scene) then tail-jumps to 0x41f5a0 (HUD etc.), which itself calls 0x44a180 and the present 0x48229e.
- Camera: 0x47a3d0(proj) copies the 4x4 float projection to 0x4b9640 and forms clip = view (0x562268) x proj into 0x5622a8 (callers 0x48e88d / 0x48eb15 / 0x48ed5a). Object renderers 0x488b39 / 0x48b969 / 0x48cdd7 / 0x486eee transform with 0x4b9640; scene graph at 0x612a90.
- Screen-space interpolation (emu InterpPresent) was dropped: it can't be made clean (clipping, identical HUD pieces, per-draw matching).
- In-engine interpolation (engine.cpp, on by default): 0x41f5a0 calls 0x41fac0 at 0x41fa65 to draw all 3D views (BeginScene, 0x41eca0 per camera from 0x4c34f0 / 0x4c31d8, 0x486eee, EndScene). Scene nodes from 0x47ee70: +0 next sibling, +4 first child, +8 parent, +0x18 type (0x3e8 root [0x4c3344], 0x3e7 camera), +0x5c local 4x4, +0x9c world 4x4 (= local x parent world, row vectors), +0x138..+0x147 flags (+0x144 dirty). The view matrix 0x562268 is rebuilt from the camera node per object, so blending node matrices moves everything that hangs off the tree. After each 30 Hz frame: snapshot nodes + .data 0x4ad000-0x635b28 + emu device state; per display frame blend nodes, replay recorded segment 0, call 0x41fac0 live, replay segment 2 (HUD), present, then restore. 0x41fac0 doesn't normally allocate (0x482948 is atoi on a CRT string table; 0x485426 loader only runs on loads); the live draw runs inside a memory transaction (runtime/txn.cpp): the game's .data, its GlobalAlloc pool ([0x597e30]..[0x597e20]), its C runtime heap(s) and VirtualAlloc'd blocks are made read-only, the first write to each page is caught by a vectored exception handler and the page copied, and every copied page is put back afterwards. Frees, file I/O and texture uploads during the draw abandon the rollback for that draw. The live draws must start from the state just before the frame's own 0x41fac0 (HUD sprites are queued before it and the queue is emptied while drawing): the frame from 0x41fa65 to the limiter runs in txn record mode, and each live draw temporarily puts back the pre-images of the pages that stretch wrote (txn::ApplyUndo / RevertUndo). QueryPerformanceCounter/Frequency, GetKeyboardState, PeekMessageA and GetMessageA are wrapped so kernel-side writes go to a local buffer first.

## Release fixes (2026-11-27)
- Graphics setup menu 0x4b6600 (state 0x1e, strings set by 0x46646f): items 0 resolution preset (cfg+0x324: 0 low, 1 medium, 2 high; 0x4681f1 hides it for some display devices), 1 detail (cfg+0x328: 0 low .. 3 very high), 2 display device (cfg+0x644 count / +0x648 index, hidden when only one), 3 split screen (cfg+0xd8), 4 back. Items with +0x2c = 0 are not drawn and navigation skips them.
- Speech file paths are built in 0x44cb40 with sprintf("%sspeech\pc\%s\%s\%s.raw") into a stack buffer sized for a "D:\" CD root (the root itself is copied into a 0x18-byte buffer). A long CD path overflows it and overwrites the return address (crash entering a championship, intro speech SI1.raw). The same happens with the install (HD) path for the qualifying intros (q1intro). The launcher passes the install path as "." and the CD path as "..\\disc" (relative to the game folder, the game's working directory; the game only changes directory briefly in 0x45e490 and changes it back). The CD-drive check 0x468171 then asks GetDriveTypeA(".:\\"), which the runtime answers as a CD-ROM.
- Storm lightning flash: a screen-space grid (96 TL vertices covering 640x480), untextured, SRCALPHA/INVSRCALPHA, white with alpha = flash strength, drawn only while a flash lasts. tocafix redraws it with colour 0 (no change). (A faint LVERTEX haze panel, colour 0x14969696, is drawn every frame in storms; it is not the flash.) The white-out seen earlier came from the widescreen fix re-copying the projection from a stale source; it now rescales 0x4b9640 in place.
- Loading: the runtime is installed in the game folder as ddraw.dll (exports DirectDrawCreate/DirectDrawEnumerateA, passed through to the system ddraw.dll) and runs Init() from a patched exe entry point. The launcher no longer injects into the game process (behavioural AV heuristics flag CreateRemoteThread + WriteProcessMemory).
- Widescreen: the camera projection copy (0x47a3d0 -> 0x4b9640) is redone when widescreen switches on, since at race load the projection is set before the viewport and the pre-race camera never sets it again.
- Texture handles: the game keeps some texture handles (e.g. the sky's) across a race reload instead of asking again. With handles = surface pointers the second race drew the sky untextured/invisible (the loading screen stayed visible behind). The emu now hands out small recycled handles (lowest free first), as the drivers of the day did.
- Session phase cfg+0x5f8 (qualifying): 4 pre-session intro (AI driving, driver record +8 = 0), 6 driving, 7 session over (scoreboard, AI drives), 8/9 leaving. Rumble only runs while the driver record says human and the phase is below 7.

### Canned spins

- Tyre model 0x40db60, per wheel (0/1 front, 2/3 rear; car corners at car+0x50 + i*12). At 0x40f3c4 the force
  asked of the tyre ([ebp-0xb0]) is compared with its grip limit (esi); past it the tyre gives its sliding force
  (ecx) instead. Sliding/limit is ~1.34 front vs ~1.02 rear on tarmac (lower on grass/sand), so once both axles
  slide the front out-grips the rear and the car rotates at a near-fixed rate.
- Rigid body: angular velocity car+0xe4/e8/ec (yaw = +0xe8, integrated at 0x40d154 in 0x40cb40 from per-wheel
  forces); orientation rows car+0x150 (forward), +0x15c (up), +0x168 (right); [0x4bde24] = current car record,
  [0x4bdeac] = current car's spec.
- tocafix (canned spins OFF): the player's rear sliding force uses the front's sliding/limit ratio.

### Car parts and ghost brake lights

- Each car has a root node 0x4c36c8[car] (moved by the simulation) with high/mid/low bodies under it
  (0x4c3730/0x4c3258/0x4c33b0[car], made by 0x44d3e0; one is switched on per view at +0x140 by 0x426fd0 /
  0x427050 / 0x4270c0). The scene walk 0x47f050 only rebuilds a node's world matrix (0x47f110: local x parent
  world, or the parent's world if +0x134, or local if the parent's type +0x18 is 0x3e8) when the node or its parent
  is flagged at +0x128, so parts could keep a stale world matrix (e.g. the -32000 parked position from before the
  session placed the car).
- Lights: 0x446d00 -> 0x4367a0(car, phys, view) for every car visible in the view (0x4ed580 bit), drawn from the
  world position (+0xcc) of the node at [car record + 0]; brake +0x508, others +0x504 / +0x500.
- tocafix rebuilds every part under each car root before each 3D draw (FixCarBodies).
- In-race menu (Esc/Start): word 0x4dca9e, set by 0x4416c0, cleared by 0x441a21.
- Race music: the race loop polls 0x479fc4 with loop = 0 (0x44a22a, 0x44a316), so tracks play once; the frontend
  and the in-race menu poll with loop = 1.

### Texture filtering option

- Graphics setup item 1 (detail, 0x4b6670) is reused for TEXTURE FILTERING ON/OFF ([render] texture_filter). The game
  writes the menu's texts in 0x46646f when the frontend starts, so ours is rewritten on every pass of state 0x1e.
- OFF snaps 3D texture lookups to the texel centre in the pixel shader and keeps mipmaps/anisotropy for minification.
