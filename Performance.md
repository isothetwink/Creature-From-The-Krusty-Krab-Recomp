# Performance notes

Measured on a 12-core Ryzen 9 processor with Windows 11, one instance unless a line says otherwise.

## What full speed is

The PS2 shows 60 pictures a second (guest vertical blanks, `guest_vps` in the log). The game decides separately how often it draws a new one (`game_fps`). Its own limiter is set to 60 in menus and cutscenes and changes to 30 when a race starts, so 30 drawn frames at 60 vertical blanks is the original speed of a race.

| One game, from the title into the race (125 s) | Result |
| --- | ---: |
| Guest vertical blanks per second, lowest and highest 5 seconds | 59.9 and 60.2 |
| Drawn pictures per second in menus and cutscenes | 58–60, 51 while the race loads |
| Drawn pictures per second in the race | 30 |
| Audio underruns | 0 |

With the high-resolution picture, in a hidden 2560×1440 window at 5 times the PS2's resolution on a mid-range Radeon, the same way through the game (100 s) gave 59.9 to 60.1 vertical blanks per second, 30 drawn pictures per second in the race and no audio underrun.

## 60 pictures per second

A setting draws the levels as often as the game draws its menus. The first try was held up by the game thread, so that became faster (see the last row under What was slow). Drawn pictures per second, one game alone:

| | As on the PS2 | 60, first try | 60, now |
| --- | ---: | ---: | ---: |
| Start of the race SB 1_2 | 30 | 30 | 56–59 |
| Walking in SB 2_0 | 30 | 37–47 | 57–59 |

Since then a picture that is a little late no longer waits a whole blank. Walking in SB 2_0 now gives 59.8 to 60.0, and 2 of 1,795 pictures stayed on a 240 Hz monitor for too long; before that change it was 6 in 100.

The whole way from the title into the race with the wide picture and 60 pictures per second, in the same hidden 2560×1440 window (100 s): 59.9 to 60.1 vertical blanks per second and no audio underrun. The race drew 55 to 60 pictures per second, and 48 to 50 in its heaviest ten seconds.

The game's speed stays the same. The same key presses in the race SB 1_2 led to the same places, with the race clock at 25.43, 22.96, 20.46, 18.00 and 12.50 seconds with 30 pictures and at 25.44, 22.89, 20.41, 17.92 and 12.44 with 60. A jump takes 34 vertical blanks with 30 and 33 to 34 with 60, and is equally high.

## Even pictures

| In the race | Without this change | With it |
| --- | ---: | ---: |
| Pictures that stay on screen too long or too short | up to 1 in 10 | none in 45 seconds |
| From the blank at which the game shows a picture to the window | 38 ms | 20 ms |

A race picture should stay for two vertical blanks. The game times its pictures by the processor's clock and shows them at the next blank. When its work ended right at a blank, pictures alternately made it and missed it, and stayed for one blank and three. That depended on chance at the start of a race and then lasted. Now the start of the pictures is moved until the work ends shortly after a blank.

## What was slow

| Cause | Fix |
| --- | --- |
| The VU1 interpreter took almost half of the game thread | VU1 programs are compiled to x64 code |
| The renderer drew pixel by pixel through general memory access code on one thread | New AVX2 rasterizer on up to ten threads |
| Emulated time fell behind while the game waited, so vertical blanks came late and the race ran at half speed | Emulated time follows the clock of the PC |
| The game thread waited for the renderer at every FINISH | Only reads of graphics memory wait |
| With 60 pictures the game thread was still too slow: it cleared the pipelines before each of the 1,400 VU1 programs of a picture, read through all 16 KB of VU1 code after each upload and unpacked vertices one by one | Clearing only after the interpreter ran, a faster check of new code, vertices unpacked with SSE4.1 |

Rendering recorded scenes without the game code, in milliseconds for each vertical blank (16.7 is the budget), all four at the same time:

| Scene | Before | Now |
| --- | ---: | ---: |
| Title | 60.67 | 4.77 |
| Introduction | 67.31 | 7.16 |
| Start line | 85.02 | 9.29 |
| Driving | 71.67 | 8.00 |

While driving in SB 1_2 the game thread is busy for about 15 ms of the 33.3 ms that a drawn picture has. With 60 pictures per second it is 12 to 14 ms of 16.7 ms for each, which is why heavy places can fall short of 60. The rest is the game's own waiting.

## How it was checked

- Nine recorded scenes, 39 pictures each: every picture is the same with one drawing thread and with ten, five runs each.
- The VU1 compiler against the interpreter, register by register: no differences in 920,480 program runs from eleven scenes.
- Three games at once for almost five minutes each: no crash, no stall, no audio underrun, never below 59.8 vertical blanks per second. They raced twice, about a minute in total, and then stayed on the instruction screen because the test input does not dismiss it a third time.
- Three test drives with an automatic driver, side by side, 215 seconds each: 59.8 to 60.2 vertical blanks per second, no audio underrun, no crash. All three passed the first checkpoint. The best one completed a lap and passed another checkpoint after it.
- The change for even pictures came last. The recorded scenes, the test drives and the run from the title into the race were repeated with it. The test of almost five minutes was not.
- The PS2's float rules: 170 of the 174 results from a real PS2 in PS2Recomp's test table are the same, and 39.8 million random pairs of numbers gave no difference to an exact calculation.
- With the new float arithmetic, 30 levels were started and filmed for about a minute each, two or three at a time: 59.8 to 60.2 vertical blanks per second, no audio underrun, no crash. Ten of them ran again with the wide picture and 60 pictures per second, with the same result. They drew 57 to 60 pictures per second at the end, SB 9_2 only 40 with three games side by side.
- Two games at once for almost four minutes with the current program, SB 7_7 with the wide picture and 60 pictures per second and the race as on the PS2: no crash, no audio underrun, 59.9 to 60.1 vertical blanks per second apart from the moments the settings were open. Memory stayed level, at 0.9 GB in the one and just under 2 GB in the other.
- The renderer has no comparison with a real PS2 or another emulator. The pictures were judged by eye.

## Known limits

- A few single dark pixels can appear on walls near the car. They are gaps in the shadow shapes the game itself sends. Computing those shapes exactly gives the same pixels.
- The glow of the laser in Plankton's levels flickers. The game itself switches between a bright and a dim texture, 30 times a second.
- At one cut in the scene before the race, SpongeBob has his race face for a single drawn picture before the normal one. The game sends it that way. Whether a PS2 shows it too is not known.
- The sound buffer drops about 0.1 seconds at two loading points before the race.
