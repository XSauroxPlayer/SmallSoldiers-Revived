# Small Soldiers: Globotech Design Lab on Windows 11: notes

Goal: run the game properly on Windows 11. Plan A is our own `ddraw.dll`, implementing the DirectDraw and
Direct3D 5 parts the game uses on a modern API. If A fails, plan B is a native port rebuilt with Ghidra.

## Material

| Path | Contents |
| --- | --- |
| `GLOBOTECH.iso` | image of the original CD (data track only, no CD audio). **The only source used.** |
| `game/` | game files extracted from the ISO (exe, Eagle DLLs, MSS32, MSVCP50, `Content/`) + our `ddraw.dll` |
| `Small Soldiers/` | an old installed copy, **not used** (see below) |
| `ghidra_project/` | Ghidra project `SmallSoldiers` (ISO exe) |
| `decomp/SmallSoldiers/` | `all.c`, `functions.tsv`, `strings.tsv` exported by `tools/ghidra/ExportDecomp.java` |
| `wrapper/` | the ddraw.dll (CMake, C, 32-bit) |
| `tools/` | `run_test.ps1` (test run), `dbwin.py` (captures OutputDebugString), `strings.py` |
| `logs/` | output of the test runs |

ISO build: `SmallSoldiers.exe` 1.0.16.57, built 1998-08-18, UI texts in an English string table. The installed copy in
`Small Soldiers/` has the same data (733 files identical), but its videos are 2.5 KB stubs. Its exe is an older
build (1998-07-01) that carries remains of the CIH v1.2 virus (payload fragments, entry point clean).

## How the game uses Windows

- C++ / MFC42 / MSVCP50, engine DLLs `EagleBaseDLL`, `EagleGUIDLL`, `EagleSoundDLL`, `16BitBlitters.dll`.
- DirectDraw (`DirectDrawCreate`, IDirectDraw2, IDirectDrawSurface3) and Direct3D 5 Immediate Mode (IDirect3D2,
  IDirect3DDevice2, Texture2). Devices: RAMP, RGB, MMX, HAL. Options: software8 / software16 / hardware.
- DirectInput (keyboard, mouse, joystick). AVI videos (Cinepak) through AMMultiMediaStream, which is given the game's
  DirectDraw. Music: WAV through Miles (`MSS32.DLL`).
- Config in `HKLM\Software\Hasbro Interactive\SSGDL` (Windows redirects it to HKCU VirtualStore). It keeps a cache of
  display modes per device under `Options\GraphicsDevices`.
- Without the disc: "Could not find SmallSoldiers CD-ROM". With `GLOBOTECH.iso` mounted it starts.
- Command-line options exist (strings): `windowed`, `fullscreen`, `skipintro`, `skipflyby`, `640x480`, `software16`,
  `hardware`, `contentcd`/`contenthd`, ... (parsing not studied yet).

## Why it fails on Windows 11 (verified with the logging ddraw.dll, 2026-12-02)

1. System `EnumDisplayModes` lists **only 32-bit modes**. The game wants 16-bit modes (8-bit for RAMP), so no device has
   a usable mode. `FUN_0040cf70` (picks the closest mode) then reads through a null device pointer: crash at
   `SmallSoldiers.exe+0xcf83`.
2. If 16-bit modes are offered anyway, system `SetDisplayMode(640,480,16)` returns E_NOTIMPL and the game exits.
3. With the Windows `16BITCOLOR` compat layer the game creates a flipping chain in system memory, a Z-buffer and a
   3D device, then crashes inside `nvd3dum.dll+0x44b9be` (NVIDIA user-mode driver). The older build crashes at
   the same address.

So the system DirectDraw / Direct3D 5 path cannot be used: plan A must implement them itself.

## Tools

- Build: `cmake -S wrapper -B wrapper/build -A Win32`, then
  `cmake --build wrapper/build --config Release -- /m /v:minimal` (VS 2022 cmake, from PowerShell). Two targets,
  both named ddraw.dll: `wrapper/build/ddraw/Release/ddraw.dll` (our implementation, goes in `game/`) and
  `wrapper/build/logger/Release/ddraw.dll` (diagnostic proxy of the system ddraw).
- Logging ddraw.dll: hooks the vtables of the real objects and writes `game/ddraw_log.txt`: every call with decoded
  arguments, enumerated devices and modes, call counts, and crash reports with the DirectX call in progress.
  Env: `SSW_LIMIT=n` (log the first n calls of each method, default 30), `SSW_ADD16=1` (offer 16-bit modes),
  `SSW_LOG=path`.
- `powershell -File tools/run_test.ps1 -NoIso -Seconds 25 -GameArgs "-skipintro -skipflyby" -Shots "8 16 24"`: runs
  the game (mounts the ISO unless `-NoIso`), captures its debug output (`logs/debug_output.txt`), takes screenshots
  of the screen at the given seconds (`logs/shot_N.png`), closes it, prints any crash from the event log. Game
  options need a leading `-` (`-skipintro`, `-windowed`, ...). Pass times as one string: `-File` turns `8,16` into 816.
- Ghidra headless: like Crazy Drake (`analyzeHeadless.bat ghidra_project SmallSoldiers -process SmallSoldiers.exe
  -noanalysis -scriptPath tools/ghidra -postScript ExportDecomp.java decomp/SmallSoldiers`).

## Phase 1: our own ddraw.dll (wrapper/src, 2026-12-02)

DirectDraw + Direct3D 5 written from scratch, no system ddraw/d3d used for drawing:
- `ddraw.c` IDirectDraw/2, palettes, clippers; modes 640x480, 800x600, 1024x768 at 16-bit RGB565 (virtual display).
- `surface.c` surfaces in DIB sections (GetDC works), flip chain, Blt/BltFast with color keys and stretch, Lock,
  IDirect3DTexture/2 with handles.
- `d3d.c` IDirect3D2 (announces HAL + RGB devices, 16-bit render and z), Device2, Viewport2, Material2, Light.
  Enumeration GUIDs must be static: the game keeps the pointers.
- `raster.c` software T&L (D3D5 lighting, fog), near/far clipping, perspective-correct textured Gouraud triangles,
  16-bit z, color key, alpha test/blend, texture blend modes, bilinear.
- `present.c` borderless full screen or window, integer scaling, StretchDIBits; user32 hooks map the mouse between
  the window and the game's 640x480 (GetCursorPos, ScreenToClient, ClientToScreen, ClipCursor, PeekMessage).
- `input.c` the game opens the DirectInput mouse exclusive (flags 5). On Windows 11 that freezes the system cursor
  the game reads its position from, so it is always made non-exclusive. With capture on (full screen by default)
  present.c confines the cursor to the picture while the game is in front; in a window the mouse stays free.
- `dd_main.c` exports (others forwarded to the system ddraw), CD check patch (0x49f600 -> content root = game
  folder: the ISO is not needed), watchdog that logs frames/draws/blits every 2 s or where the main thread is stuck.
- Settings: `game/smallsoldiers.ini` ([display] mode=fullscreen|window, filter=sharp|smooth, integer_scale;
  [mouse] capture=auto|on|off).

- Settings: `[display] render_scale` (0 = fit the picture on screen, 1..4), `[keys]` remapping
  ("GameKey=YourKey, ..."), shipped with a WASD/JKL/UIO preset for the game's Keyboard 2 layout.

### Findings (2026-12-02)
- Device choice: the game's log function is 0x441200 (we detour it to ddraw_log.txt, lines "game: ..."). In the
  automatic path (FUN_0040e260) it takes a secondary driver's HAL, else the primary driver's RGB device, never the
  primary HAL; with only HAL enumerated it crashes at +0xcf83. A device counts as hardware (blending, bilinear,
  shadows) when its HAL description is filled, so both devices get the full HAL description.
- Character shadows: Shadow.bwl, a quad with the 32x32 Shadow.png (black, alpha <= 40%), offset diagonally from the
  character by design. The game takes the first alpha texture format offered: with 1555 the alpha rounds to 0 and
  the shadows vanish (characters look detached from the ground), so 4444 is offered before 1555. 32-bit is refused.
- High resolution: 3D targets have a second DIB at k times the size; the game's per-frame GetDC (text overlay,
  FUN_00403ed0) draws on it through a scaled world transform instead of dropping back to 640x480.
- Speed: triangles are queued after setup and drawn on all CPU threads by bands of 4 rows at the next sync point
  (Flip, Lock, Blt, GetDC, Clear, texture re-decode, surface release). Battle on a 16-thread Ryzen: 43 fps at 1x
  and 2x, 38 fps at 3x (single-threaded it was 22 and 9); ~43 fps is the game's own pace.

Status: intro, menus and battle work without the ISO, full screen and windowed, 3D up to 4x. User-tested in full
screen on 2026-12-02: mouse, shadows, speed and keys OK.

## Phase 2: drawing on the GPU (gpu.c, 2026-12-02)

`[display] renderer=gpu` (default) draws the 3D with Direct3D 11; `renderer=cpu` keeps the software rasterizer.
- Transform, lighting, clipping and projection stay in raster.c; each DrawPrimitive call sends its screen-space
  vertices (the same 14-float `V`) in one Draw. One pixel shader reproduces the D3D5 pixel pipeline: texture blend
  modes, specular, fog, alpha test. Blend factors and z/compare functions have the same numbers in D3D5 and D3D11.
- Color key: a second copy of the texture with alpha 0 on keyed texels (their color taken from a neighbor, so
  bilinear does not bleed the key color); a point-sampled alpha of 0 discards the pixel.
- A 3D target has a BGRA render target at k times its size, current while `gpu_live`. Lock, Blt, other GetDC calls
  and the CPU path read it back (`gpu_to_cpu`, to hi or bits); 3D after CPU drawing uploads it again.
- The per-frame text (GetDC from 0x403EE7) goes on a 32-bit GDI layer with alpha 0 where GDI drew, laid over the
  picture in the bounds GDI reports.
- Presentation: flip-model swap chain; shrinking averages n x n pixels, so `render_scale` above the on-screen size
  smooths the edges (up to 8 on the GPU). Measured on an RTX 5070 Ti: the game's own ~43 fps up to 8x (5120x3840).
- `d3dcompiler_47.dll` (part of Windows 10/11) compiles the shaders at start. If the device, the shaders or the swap
  chain fail, the log says so and the game goes on with the CPU renderer.
