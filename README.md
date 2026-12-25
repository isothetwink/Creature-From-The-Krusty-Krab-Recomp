# Creature from the Krusty Krab Recomp

A native Windows port of the PS2 game *SpongeBob SquarePants: Creature from the Krusty Krab*, made by static recompilation with a modified [PS2Recomp](https://github.com/ran-j/PS2Recomp).

**No game files are included, and none of the game's code.** You need your own copy of the US disc, version 1.01 (SLUS_213.91). The code is translated from your copy when you build.

![The settings, open over a level in the wide picture](Settings.png)

- Full speed, from the title through the levels tested so far
- Drawn at up to 8 times the PS2's resolution
- Wide picture from 16:9 to 21:9, with writing and displays in their right shape
- 30 pictures per second as on the PS2, or 60
- Saving and loading, films and sound
- A settings menu in the game, keyboard and gamepad

It is still experimental. 33 story levels and the bonus games were started and looked at, but few missions were played to their end. The buttons and vibration of a real gamepad are untested.

## What you need

- 64-bit Windows and a processor with AVX2 (Intel Haswell, AMD Zen or newer)
- For the sharp picture, a graphics card with OpenGL 4.5 and GL_ARB_fragment_shader_interlock. Without it the game runs at the PS2's resolution.
- About 2 GB of free memory
- To build: Git, CMake 3.21 or newer and Visual Studio with the C++ desktop workload (tested with Visual Studio 2026 and CMake 4.4.4), and about 3 GB of disk space besides the game

## Build

1. Clone this repository into a folder with a short path.
2. Copy everything from your disc into a new folder named `Game` beside `Build.ps1`, so that `Game\SLUS_213.91` and `Game\ALLPAKS.PS2` exist.
3. In 64-bit PowerShell run:

```powershell
.\Build.ps1
```

The first run builds the translator, which downloads its libraries from GitHub, then translates the game's code into `Generated` and compiles it. That takes a while. The result is `Creature.exe`. If PowerShell does not allow scripts, use `powershell -ExecutionPolicy Bypass -File .\Build.ps1`.

`Translate.ps1` repeats only the translation. `Build.ps1 -Quick` builds faster, for development; that program runs slower. **Do not share `Generated` or `Creature.exe`: they contain the game's code.**

## Play

Double-click `Creature.exe`. It needs the folder `Game` beside it. If it cannot start, it says why; `Creature.log` holds the details.

| PS2 | Keyboard |
| --- | --- |
| Start | Enter |
| D-pad | Arrow keys |
| Left stick | W A S D |
| Cross, Circle, Square, Triangle | X, C, Z, V |
| L1, R1, L2, R2 | Q, E, 1, 3 |

F1, or holding Start for about half a second, opens the settings. F11 or Alt+Enter switches full screen, F10 changes the resolution, F12 saves a picture into `Game`, and Esc leaves full screen or closes the game. X skips each opening film.

The memory card is `Game\mc0.ps2` (8 MB, PCSX2 format). It is blank at first, so the first save asks to format it: tap Up for Yes, then X.

## Settings

The game stands still while the settings are open, and each change shows at once. `Creature.ini` keeps them.

| Page | What can be changed |
| --- | --- |
| Picture | Resolution, full screen, wide picture, 30 or 60 pictures per second, sharpness, brightness, contrast, colour, television lines, waiting for the monitor |
| Sound | Volume, silence while another window is in front |
| Controls | Vibration, dead zone of the sticks, keys and a gamepad button for each of the PS2's buttons |
| Game | Opening films, pause while another window is in front, speed display, screenshot, all settings back, quit |

- A short press of Start still pauses the game. Which of the two it is shows only when Start is let go, so the game's own pause comes a moment later than before.
- **Wide picture** shows more of the level to the left and right, from 16:9 to 21:9. Writing, menus and displays keep their shape: what stands at the side of the picture moves out to its edge, the rest stays in the middle. Films, loading pictures and the pages for the memory card stay 4:3. The game's scenes were made for 4:3, so now and then a figure stands at the edge that was meant to be out of sight. In two bonus games, Scrap Scramble and Pouncin' Poundin' Patty, the scenery ends before the edge of the picture, and the rest is black.
- **60 pictures per second** draws the levels twice as often as the PS2. The game keeps its speed. It needs about twice the computing power. Where the processor cannot do it, the game shows fewer.
- **Vibration** works with controllers that Windows knows as Xbox controllers. The game asks for it only in a few places.

## More

- [Technical.md](Technical.md): what was changed, how it was tested, switches for diagnostics
- [Performance.md](Performance.md): measurements and known limits

## Licence and sources

GPL-3.0, see [LICENSE](LICENSE).

- [PS2Recomp](https://github.com/ran-j/PS2Recomp/tree/d21b8ac6cdb50e76e9f5417619cc07d5b4b4dac9) by ran-j and contributors (GPL-3.0) supplies the translator, the IOP and the runtime. `Runtime` holds its commit d21b8ac with changes to the runtime and the IOP. Its parts for the PS Vita and Android and its analyzer, studio and test projects are left out.
- [raylib 5.5](https://github.com/raysan5/raylib/tree/5.5) (zlib licence) is under `Runtime/raylib`.

This is an unofficial fan project. It is not connected with the makers or the owners of the game.
