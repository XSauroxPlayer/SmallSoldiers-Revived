# Small Soldiers Revived

*[Leggi in italiano](README.it.md)*

[![Support me on Ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/xsauroxplayer)

![A battle at 1280x960](docs/screenshot.png)

**Small Soldiers: Globotech Design Lab** (Hasbro Interactive, 1998) running on Windows 10 and 11. The game no
longer starts on modern Windows, so this project gives it a new `ddraw.dll`: DirectDraw and Direct3D 5,
written from scratch, that draws the game's 3D with Direct3D 11 at the resolution of your monitor.

The game is unchanged. The fix is a single DLL next to it, plus a settings file.

## Play

1. Download `SmallSoldiers-Revived.zip` from the [Releases](../../releases) page and unzip it.
2. Run `Small Soldiers\SmallSoldiers.exe`.

You don't need to install anything or have the CD. The game runs in a borderless full-screen window, scaled to your
monitor with its original 4:3 shape.

| Key | Action |
| --- | --- |
| `W` `A` `S` `D` | move |
| `J` `K` `L` | actions 1, 2, 3 |
| `U` `I` `O` | actions 4, 5, 6 |
| `Space` | held with an action: the second set of actions |

These keys are added on top of the game's own "Keyboard 2" layout (numeric keypad and the
Insert/Home/PageUp/Delete/End/PageDown block), which is the default and keeps working. The menus use the mouse.

## Settings

`smallsoldiers.ini`, next to the game:

| Key | Values |
| --- | --- |
| `mode` | `fullscreen` (borderless, default) or `window` |
| `renderer` | `gpu` Direct3D 11 (default) or `cpu` software, if the graphics card gives trouble |
| `filter` | `sharp` (default) or `smooth` |
| `integer_scale` | `1` scale by whole multiples only (default), `0` fill the screen |
| `render_scale` | 3D drawn at this many times 640x480: `0` as big as the picture on screen (default), `1` original, up to `8`. Larger than the picture on screen gives smoother edges |
| `capture` (`[mouse]`) | `auto` keeps the mouse in the picture in full screen only (default), `on`, `off` |
| `log` (`[debug]`) | `ddraw_log.txt`: `0` none, `1` setup and problems (default), `2` everything |
| `[keys]` | `GameKey=YourKey, ...` remaps keys; the default lines give the WASD layout above |

## What it fixes

- **The game does not start.** Windows 11 offers no 16-bit display modes, its DirectDraw refuses to change them,
  and the old Direct3D 5 path crashes inside the graphics driver. The new `ddraw.dll` implements everything the game
  uses: surfaces, flipping, blits, palettes, color keys, textures and the Direct3D 5 device. Nothing from the
  system's DirectDraw is used for drawing.
- **High resolution.** The game still thinks it runs at 640x480, but its 3D is drawn at the size it has on screen,
  or larger, and its text overlay at the same scale. Video, menus and 2D are scaled up.
- **Graphics card.** Transform and lighting run as the game expects; the pixels (textures, blending, fog, alpha
  test, z-buffer) are drawn with Direct3D 11. A software renderer, spread over all CPU cores, stays as a fallback.
- **The CD check.** The game reads its data from the game folder.
- **Mouse.** The game's exclusive DirectInput mouse freezes the cursor on Windows 11, so it is shared with Windows
  and the cursor is mapped to the scaled picture.
- **Shadows.** The characters' soft shadows need a texture format with more than one bit of alpha; it is offered
  first, as the game takes the first one that fits.

The details are in [NOTES.md](NOTES.md).

## Build

Needs Visual Studio 2022 with the C++ desktop tools. `build.bat` writes `wrapper\build\ddraw\Release\ddraw.dll`.

To build the release zip from an image of the original CD (needs 7-Zip):

```
powershell -ExecutionPolicy Bypass -File tools\make_dist.ps1 -Iso path\to\GLOBOTECH.iso
```

## Repository

| Path | Contents |
| --- | --- |
| `wrapper/src` | the `ddraw.dll`: `ddraw.c` DirectDraw, `surface.c` surfaces, `d3d.c` Direct3D 5 objects, `raster.c` transform, lighting and the software renderer, `gpu.c` the Direct3D 11 renderer, `present.c` window and scaling, `input.c` DirectInput and key remapping, `dd_main.c` setup and the CD check |
| `wrapper/smallsoldiers.ini` | default settings |
| `tools/` | `make_dist.ps1` release zip, `run_test.ps1` test runs, Ghidra export script, Python helpers |
| `NOTES.md` | how the game uses Windows, what was found and how the fix maps to it |

The DLL is under the MIT license. Small Soldiers and its data belong to their rights holders.

## Support

This project is free. If it is useful to you, you can [buy me a coffee on Ko-fi](https://ko-fi.com/xsauroxplayer).
