# 14. Five games, and the accelerator that wasn't

MACJr grew four programs whose only job is play: `LIFE.ELF`, a full-screen
cellular automaton; `TETRIS.ELF`, a falling-block game drawn entirely in the
console; `SNAKE.ELF`, which reuses Tetris's keys and screen layout; and
`PLASMA.ELF`, the screen animation the boot menu runs when it is idle. Three
of them are strict console apps that touch nothing but the tty; the fourth
paints the panel directly. Between them they answered a hardware question,
stress-tested the 40x15 text screen, and gave the idle machine something to
do. A fifth game came later and isn't a C program at all: *Politica*, a
Python text strategy game written for a Mac terminal, which now runs on the
board under `UPYTHON.ELF`.

## Life is a convolution

Conway's Game of Life arrived first, and the interesting part was not the game
but the question it raised: the ESP32-S3 is sold on its vector "AI"
instructions, so what is the right way to make a cellular automaton fast?

Each cell's next state is the sum of its eight neighbours -- a 3x3 all-ones
convolution -- followed by a threshold. Counting the centre cell in, the 3x3
sum `S` runs 0..9 and the whole rule collapses to:

```
next = (S == 3) || (S == 4 && self)
```

That framing makes the chip's advertised hardware look perfect: a 3x3 conv is
exactly what `ESP-DL` / `ESP-NN` accelerate with the vector unit. So we looked
at three options.

- **A matrix multiply** is the wrong shape: it would need an NxN adjacency
  operator, O(N^2) for an O(N) stencil.
- **An `ESP-DL` depthwise conv2d** with an all-ones kernel genuinely works and
  genuinely uses the vector MACs -- but a one-bit automaton as int8 is eight
  times the memory, carries quantize/requantize machinery it doesn't need, and
  still wants a custom threshold pass. It's a lovely "Life as a CNN layer"
  demo, not a fast engine.
- **Bit-parallel SWAR** -- "SIMD within a register" -- wins outright.

## The full-adder trick

Pack the grid one bit per cell, 32 cells per `uint32_t`. You can't add packed
bits with `+`, because a carry would leak from one cell into its neighbour's
bit. So the neighbour count is built from XOR/AND full-adders that keep every
cell's arithmetic inside its own column:

```c
/* self + left + right of one row -> 2-bit count (s1,s0) */
s0 = l ^ c ^ r;
s1 = (l & c) | (l & r) | (c & r);
```

Three such row-counts are summed into the 4-bit `S`, and the rule becomes pure
boolean logic. Horizontal neighbours are `x<<1` / `x>>1` with the boundary bit
carried across words; the grid wraps, so edges are toroidal. The result
advances **32 cells per word** with no branches and no lookup. The whole
76,800-cell board is a fraction of a millisecond per generation -- the panel
blit, not the compute, is the limit. The grid is packed into the console HAL's
1-bpp mask and drawn in one call, the panel mapping bit=1 to green.

So the accelerator the chip is marketed on is the *wrong* tool here; the plain
ALU, used as a 32-wide vector of one-bit lanes, beats it on both speed and
memory. Vector-unit and matrix-multiply versions were written and timed against
it anyway; the plain register won, so it is the one that stayed.

Two old traps surfaced on the way. The first build spent **two to three seconds
on a black screen** at launch, burning CPU: the seed called `esp_random()` once
per cell, 76,800 times, and with the radio off the hardware RNG is throttled for
entropy. Pulling one hardware random and fanning it out with a cheap xorshift
dropped startup under a millisecond. Then loading any *other* program began
failing with `ESP_ERR_NO_MEM` -- Life's ~29 KB of grid buffers, resident in
internal RAM while it was a built-in, had dropped the free SRAM below the
contiguous block the ELF loader needs for a stack. Moving the buffers to PSRAM,
allocated only while Life runs, gave it back. Life then graduated to `LIFE.ELF`
on the SD card, its sparseness riding in as `argv[1]`.

## Tetris, in 40x15 characters

Life draws pixels; Tetris had to live inside the text grid. The screen is
**40 columns by 15 rows** of 8x16 glyphs, and a console app may touch only the
tty -- no panel access -- so the whole game is CP866 box-drawing and block
glyphs with ANSI colour, rebuilt into one buffer and flushed each frame.

The classic 10x20 well does not fit 15 rows, so the board is **10 wide by 13
tall**, two characters per cell (`\xDB\xDB`, two full blocks) so the cells read
as square, bordered with the double-line box glyphs `\xC9\xCD\xBB\xBA\xC8\xBC`.
That leaves a column to the right for the status panel: the next piece, score,
lines and level. The seven tetrominoes are stored as four cells plus a bounding
box, and rotation is computed rather than tabled -- `(x,y) -> (box-1-y, x)` per
quarter turn -- with the usual wall-kick offsets so a piece against a wall
still turns.

The controls map onto the MK-52's digit keys, read non-blocking from
`/dev/kbrd`: **1** and **3** move, **2** soft-drops, **5** rotates, **0**
pauses, В↑ hard-drops and Cx exits. Like every console program it yields the
screen while the system monitor (F+K) is open, and picks up where it left off
when the monitor closes.

## Snake: the same keys, fewer rows to draw

Snake came later and borrowed everything it could from Tetris: the bordered
field of double-width block cells on the left, the status panel on the right,
the non-blocking reads from `/dev/kbrd`, the pause on **0**, the restart on
В↑ and the exit on Cx. The field is **13x13** cells -- 26 characters plus the
frame, as tall as the screen allows -- with score, length, level and the keys
in the last eleven columns.

The keys came over unchanged too. On the MK-52 the digits sit like a phone
keypad, so **5** is above **2**, with **1** and **3** on either side: an
inverted T. In Tetris 5 rotates; in Snake it simply means up, and 1, 3 and 2
are left, right and down.

Two details make the steering feel right. A key doesn't turn the snake at
once: up to two turns are queued and taken one per step, so a quick 3-then-2
makes a tight U-turn instead of losing the second key. A turn straight back
into the body is ignored rather than fatal. The collision rule lets the head
move into the cell the tail is leaving on the same step, as classic Snake
does. Every food adds a segment; every five, the level goes up and the step
shortens by 15 ms, from 220 ms down to an 80 ms floor.

The change from Tetris is in the drawing. Tetris clears and rebuilds the whole
screen on every frame, and since the tty sends only the rows that changed to
the panel, that means all 15 rows over SPI each time. A Snake step changes at
most three cells -- the new head, the old head turned body, the tail that
moved on -- plus the food and the score when it eats. So each step writes only
those cells, a few rows at most; the full redraw is kept for the start, pause
and game over. The game is one 6.8 KB file, `apps/snake/snake.c`, written
straight onto the board's `/bin` with `make flash-apps`.

## Plasma: something to do while idle

`PLASMA.ELF` is the oldest of the three and the simplest: a screen animation
that runs until any key, in two modes. The default is a **matrix rain** --
digits, Latin and CP866 Cyrillic capitals falling down the 40 columns, each
drop with a bright-white head, a green neck and a fading green trail, a few
trail glyphs flickering each frame. The `-r` mode is a **rainbow**: random
glyphs in random bright colours, a fresh field every frame. Both are built from
the same xorshift PRNG (the loader exports no `rand()`), written as cursor-move
plus colour plus glyph into one buffer per frame.

It is also the system's screensaver: the boot menu launches `PLASMA.ELF` with
no arguments when it sits idle, so a resting MACJr shows the rain until a key
brings the navigator back.

## Politica: a Mac game on a Python that couldn't open a file

Politica is a geopolitical strategy game in Russian: ten countries with
population, economy, army, stability, tech and health, and 45 scenarios,
each a Python module with a title, a description and a list of options. A
choice changes the world and queues the next scenarios; random storylines
(an AI breakthrough, a cure for disease, a revolution) wedge in along the
way. On the Mac it prints a numbered menu and reads the choice with
`input()`. The task was to run the same code on MACJr, with the title as the
header, the description at the top and the options as a scrollable list.

The game was the easy half. The MicroPython from story 12 could run a
script, but nothing past the script itself:

- it couldn't **import** from the card -- `mp_import_stat()` said every file
  was missing, so `from engine.game import Game` failed;
- it had no **`open()`**, so the save file couldn't be written, and no
  `json` to write it in, no `random` and no `os.remove`;
- it was built at the BASIC feature level, which has no **`min()`**,
  **`max()`**, **`set`** or **`str %`**, all of which the scenarios use;
- strings were **bytes**: `len("Куба")` was 8, so text couldn't be wrapped
  to 40 columns; and the tty draws CP866, so UTF-8 Cyrillic came out as junk.

So upython grew. The feature level went to CORE, with `json`, `random`
(seeded from the microsecond timer), `io` and Unicode strings on top.
`modfile.c` is `open()`, a small `os` and the import hooks, all on the
firmware's POSIX calls. The board has no working directory, so the
interpreter keeps one -- the script's own directory when it runs one -- and
resolves relative paths against it, as CPython does with the script's
directory. Programs have no `errno` (it is per task in picolibc), so errors
are worked out instead: `stat()` first, and `ENOENT` if the path isn't
there, `EEXIST` if it shouldn't be, `EIO` otherwise. On the way out, stdout
turns UTF-8 into CP866 with the table `TEXTVIEWER` already had, and puts a
character back together if a write splits it. The new `macjr` module gives
a Python program what a full-screen console app needs: `cols()`, `rows()`,
`getkey()` with the key codes, and `header()`. `UPYTHON.ELF` is now
433 KB.

Two traps came up in the build. `json.loads` reads through a `StringIO`,
so with `io` off the link failed on `mp_type_stringio`. `input()` had been
a global of `__main__`, so `engine/game.py` couldn't see it; it is now a
real builtin.

On the game side, `dataclasses`, `typing` and `importlib` went (MicroPython
has none of them): `Agent` and `Choice` became plain classes, and the
loader uses `__import__(name, None, None, ["Scenario"])`, which returns the
module itself in both Pythons. A new `engine/ui.py` holds the screen, in
two versions picked by `sys.platform`: the Mac console as before, and a
MACJr screen drawn with ANSI escapes and laid out from the tty's size. The
loader points each scenario's `print()` at the UI, so the 45 scenarios
didn't change.

```
|============[Конец болезней]============|
|Europe объявляет об универсальной       |
|терапии: рак, деменция и старение       |
|отступают, продолжительность жизни      |
|растёт на 12 лет, смертность от болезней|
|падает на 92%. Но та же платформа умеет |
|конструировать и патогены.              |
|────────────────────────────────────────|
| 1. Открыть лекарство миру — здоровье  ▲|
|    +8%, ВВП +20 всем                  ■|
| 2. Патент и монополия — +150 ВВП      ▒|
|    первооткрывателю, ярость бедных    ▒|
| 3. Военные засекречивают платформу —  ▒|
|    двойное назначение, биооружие      ▼|
| ↑↓ выбор  В↑ ок  Cx выход              |
```

The descriptions were hard-wrapped for 80 columns, so they are joined back
into paragraphs and wrapped again to the screen. Options wrap with a hanging
indent, and the list is drawn like the firmware's list window. The list
gets at least half the rows, and a longer description scrolls with − and +.
What a choice prints shows on a page of its own, under the option chosen.
The game saves after every turn, so Cx can leave at any point and the next
launch picks up from there.

Before the board, the game ran under MicroPython's unix port on the Mac:
first with the console UI, then with the MACJr UI against a fake `macjr`
module and a 40x15 virtual screen that flagged any write past the edge.
Random play turned up a bug that had always been in the game: options are
hidden when a country can't do them, which shifts the ones after, but two
scenarios still branched on the shifted position. When the cyber option
was hidden, "Разрядка" ran the info-war branch and crashed on `max()` of
an empty list -- under CPython too. `Strategy.declared_index()` maps the
position back. After that, 80 console games and 40 screen games ran without
an error, and peak stack use stayed near 2.5 KB of the 12 KB allowed. On
the board, the game runs from `/POLITICA/main.py` on the card.

**Result:** a 320x240 Game of Life in a 3.3 KB program and a concrete answer to
"which accelerator?" -- for a one-bit automaton, the register itself; a Tetris
that fits a 10x13 well into a 40x15 text console with nothing but glyphs; a
Snake on the same keys that redraws only the cells that move; a
falling-rain screensaver for the idle machine; and a Python strategy game
from the Mac running unchanged in logic on the board, which needed upython
to learn files, imports from the card, `json`, Unicode and CP866 output.
