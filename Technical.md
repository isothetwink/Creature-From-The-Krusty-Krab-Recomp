# Technical notes

How this port differs from plain PS2Recomp, how it was tested, and the switches for diagnostics. Speed measurements are in [Performance.md](Performance.md).

## Translation

A translation records 17,391 translated functions, zero decode failures, and 2,554 warnings about indirect control transfers. The generated code uses fallback entries for those transfers. Run `node Verify.cjs` to repeat the independent direct-call check of the translation. The check scans every JAL word in .text and compares its destination to the generated table. Registration alone does not establish correct function boundaries, indirect dispatch or gameplay.

The translation uses no skipped functions or configured stubs. The runtime replaces selected SDK calls after loading the ELF. The ELF has no function symbols, so function boundaries are inferred. The translator recognizes .vutext as vector microcode and leaves it out; the runtime compiles VU1 programs itself while the game runs.

## Game-specific changes

- Runtime/ps2xRuntime/src/main.cpp installs address bindings for this executable only. These cover disc operations, file I/O, RPC, IOP modules and the debug console. Several SDK handlers are approximations.
- The ELF sets its stack base to 0x01FC0000. The runtime previously capped the heap at 0x01F00000, which caused Babel allocation to fail. The revised cap is 0x01FB1000, leaving space below the stack. The scheduler maps priority zero to one for worker threads.
- The RPC client saves the return address before dispatching a callback. The IOP bridge handles the game's 400-byte BSTREAM notifications for service 0xBAB01, commands 8 and 9. It queues them for the EE at guest polling points. This is a partial implementation of reverse RPC, tied to this game.
- For diagnostics set CREATURE_TRACE=1 before launch to record startup syscalls and write trace images to Game. PS2X_PERF_LOG=1 logs timing. CREATURE_CALLS=1 adds a much larger call trace. Leave these variables unset for normal use.

## Rendering and performance

- **VU1 compiler** (src/lib/vu/ps2_vu1_jit.cpp). VU1 programs are translated to x64 code the first time they run, with their pipeline timing, flags and rounding. It replaces the hand-picked native blocks and the 12,288-cycle limit, which cut valid programs short. Set CREATURE_INTERPRET_VU=1 to use the interpreter instead, for comparisons.
- **Renderer** (src/lib/gs/gs_raster.cpp). A new multithreaded AVX2 rasterizer with the PS2's own integer coordinates, dithering, blending and destination alpha. Drawing order is the game's order, and glow passes are always drawn. It uses the number of processor threads minus three, at most ten. Set PS2X_GS_THREADS to choose another number.
- **Texture order.** The game sends textures on one path (PATH3) and geometry on another, and holds textures back with a mask until the geometry that needs the previous ones is finished. The runtime now follows that mask, packet by packet, so the earlier guessing of which texture belongs to which draw is gone.
- **Scheduler.** Emulated time follows the clock of the PC. Before, a waiting game counted too few cycles, so vertical blanks came late and the race ran at half speed. A thread interrupted just as it entered a replaced SDK call could also repeat that call forever, which caused the intermittent loading stalls.
- **Even pictures.** The window follows the finished pictures, not a timer of its own, and shows each one in the middle between two refreshes of the monitor (src/lib/creature_pace.cpp). Pictures are ready a little sooner or later each time. Shown at once, they stayed on a 240 Hz monitor for one refresh too many or too few whenever they were due close to one. That happened to up to 43 in 100 pictures, depending on chance. This costs a few milliseconds of delay. With a variable refresh rate the monitor is not followed, and pictures are only spaced evenly.
- **Even pictures from the game** (src/main.cpp, SteadyPictures). In races the game finished its pictures so close to a vertical blank that some just missed it. Their start is now moved by a few milliseconds, without changing the speed. At 60 pictures per second a picture that comes a little after a blank no longer waits for the next one. The console needs that wait to avoid torn pictures; here only whole pictures are ever shown.
- **Float arithmetic.** The PS2's float unit always cuts results off, a PC rounds to the nearest. Tiny as that is, the game's cosine came out wrong for half of all angles. In the flight level SB 7_7 the camera therefore passed on the wrong side of a doorway between two parts of the level, and the part with the ground and the plane was not drawn for about three seconds. Now the game's thread cuts off as well, with the PS2's own rules for adding, multiplying, dividing and square roots. Of the 174 results from a real PS2 in PS2Recomp's own test table, 170 are the same.
- **Wide picture and 60 pictures** (src/main.cpp, Picture). The game sets the angles of its camera in one place. The wide picture widens them there, so what the game leaves out because nobody can see it follows by itself. For the speed the game has two routines, one for 30 and one for 60 pictures, and every level calls one of them. The setting sends all of them to the second.
- **Displays in the wide picture** (also there). The game draws writing, displays and menus flat, page by page and through a single routine. Each page is now drawn as much narrower as the picture is wider, and moved to the side on which its first part stands. What reaches from edge to edge, like a fade, stays as wide as the picture. A picture is shown wide if the game set its camera for it and drew anything with that camera. All others are shown in 4:3.
- **Settings** (src/lib/creature_menu.cpp, creature_settings.cpp, creature_input.cpp, creature_rumble.cpp, creature_display.cpp). While they are open the scheduler stands still, and the game's clocks with it.
- **Float to integer conversion** (CVT.W.S) truncates, as on the PS2. It used to round to nearest, in 1,078 places of the game code. The most visible effect was a race clock reading 14:-07 instead of 13:93.

If the program crashes it prints a line starting with `[crash]` to Creature.log, or to the console or file its output goes to. If Windows has no memory left for it, it closes properly and prints `[main] fatal exception: bad allocation`.

## Audio

The game produces about 800 stereo frames per guest vertical blank. With a 48 kHz device, slow gameplay used to empty the buffer repeatedly. The new callback stretches the existing stereo PCM in 12 ms steps, comparing both channels to align a 6 ms overlap. It starts after approximately 83 ms of guest audio has arrived. Under extreme slowdown it can sound repetitive or smeared, and can lag inputs. A zero underrun count means the device received data continuously after prebuffering. It cannot establish correct mixing or sound quality.

## Tests

**The game runs at full speed from the title to the race.** Measured alone on a 12-core Ryzen 9 with scripted input, from the title through the introduction and the first 45 seconds of Diesel Dreaming:

| | Previous build | Current build |
| --- | ---: | ---: |
| Guest vertical blanks per second in the race, mean | 6.93 | 60.0 |
| Range | 5.4–9.0 | 59.9–60.2 |
| Pictures the game draws per second in the race | not measured | 30 |
| Audio underruns | 0 | 0 |

The target is 60 guest vertical blanks per second. The game limits itself to 30 drawn pictures per second during races and to 60 elsewhere, so this is its original speed. A slower processor may not reach it. The table is from before the high-resolution picture. Measured again with the current program, in a hidden 2560×1440 window at 5 times the PS2's resolution: 59.9 to 60.1 from the title into the race (100 seconds), no underruns. With the wide picture and 60 pictures per second the speed was the same. The race then drew 55 to 60 pictures per second, and 48 to 50 in its heaviest ten seconds. See Performance.md for details.

An automatic driver, which steers by looking at the road in the picture, passed the first checkpoint in all three of its test drives. Its best drive completed the first lap in 69 seconds, passed one more checkpoint and got stuck at a wall in the second lap. The speed stayed between 59.8 and 60.2 with three games running side by side.

The keyboard was tested by sending key presses to the window, from the title into the race: menus, accelerating, steering, braking and pausing.

Saving was tested in hidden test runs:

- A test program drove the last race of the first mission, against Gary, to the finish. It steers by the car's position, and the race clock was topped up for it. The game then asked to save, formatted the blank card and saved. After a restart Continue Game started the second mission.
- Missions SB 7_2 and SB 7_6 were ended early by a test command that calls the game's own mission end. The game asked to save, and both saves continued in the next mission.
- All three slots were saved and loaded, and slot A was overwritten. With a finished mission in slot A and a new game in slot B, each slot continued its own game.
- With a full card, a card with room for one more save, no usable card, and write errors during formatting and saving, the game showed its own message and went on. A second try saved, and so did cards that had been interrupted halfway.

In the other runs, a test command opened the game's own save screen.

The settings and the change of the float arithmetic were tested the same way:

- The menu was opened with F1 and by holding Start, at the title, during the opening films, in levels, in a race and in the game's own pause, and used with keyboard, mouse and a simulated gamepad. Every setting was changed and its effect looked at, except for the vibration and for waiting for the monitor, which a hidden window cannot show. Changed keys worked in the game. A Creature.ini from before kept its values.
- SB 7_7 was filmed from its start and through a crash and the restart at the checkpoint. The ground, the plane and the buildings are there from the first picture on. The final program also loaded a save made after SB 7_6 and flew SB 7_7 from it.
- 30 levels were started and filmed with the new arithmetic, ten of them again with the wide picture and 60 pictures per second.
- The same key presses with 30 and with 60 pictures per second led to the same places in the race at the same time.

The displays in the wide picture were tested in 38 levels, all four kinds of bonus games, the shop, the gallery, the credits and the menus, each filmed at 16:9 or 21:9 and looked at, with instruction pages, pauses, races and subtitles. The setting was also switched while playing. With it off, none of the game's drawings is changed. One bonus game was started through its menu entry, lost, and led back to the menu.

Not tested: playing the other missions to their end, pressing every button on a real gamepad, its vibration, and a comparison with a real PS2.

## Diagnostics

To enable diagnostics, set CREATURE_TRACE=1, PS2X_GS_STATS=1 and PS2X_PERF_LOG=1 and redirect standard error to a log, which `Measure-Run.ps1 -Log <file>` sums up. In the timing lines guest_vps is emulated speed (60 is full speed), host_fps is how many pictures the window shows and game_fps is how many the game draws. CREATURE_TEST_MENU=1 adds timed input for up to 440 seconds. With that option enabled, CREATURE_TEST_STEER can point to a text file containing a horizontal stick position from -100 to 100, polled every 80 ms. The test used this input to steer based on captured frames. Menu timing can vary. CREATURE_TEST_QUIET=1 runs the game without a visible window, sound or gamepad. CREATURE_HIRES=0 switches the high-resolution picture off, CREATURE_SETTINGS names another settings file, CREATURE_INTRO=0 or 1 overrides its intro line, and CREATURE_GL_DEBUG=1 prints the graphics driver's messages. Leave all these variables unset for normal play.
