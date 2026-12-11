# 21. Life beyond Conway: a rule is a parameter

LIFE had one honest flaw. From a random soup it always decayed to the same
thing: a scatter of static dots, a few blinkers, nothing that moved or
planned or built. No gliders, no spaceships. The complaint was fair, but
the cause was not the engine — it was the rule. Conway's B3/S23 sits right
at the critical point, so a random field burns down to "ash" within a few
hundred generations. The famous machines of Life — guns, puffers,
glider-based logic — are *placed*, not grown; they essentially never fall
out of noise and survive. If you want persistence from random soup, you
have to change the rule.

## The engine was already general

The SWAR engine never cared what Conway's rule was. Each generation it
builds, for all 32 cells of a word at once, the full 3×3 sum `S` (0..9,
centre included) as four bit-planes `S3..S0`, using XOR/AND full-adders so
no carry leaks between neighbouring cells. Only the very last step encoded
B3/S23:

```c
next = (S == 3) | (S == 4 & self);
```

So generalising cost almost nothing. A rule is now a pair of
neighbour-count masks — `born` and `surv`, bit *n* meaning "*n* live
neighbours" — and the final step decodes `S` into ten one-hot masks and ORs
in the ones the rule selects. The one subtlety is that `S` includes the
cell itself: a dead cell has `S == n`, a live cell `S == n + 1`, so birth
tests `eq[n]` and survival tests `eq[n+1]`. No per-cell branching, still 32
cells per word. Conway is just one row of a table now.

## The menu

Six rules, each with a density tuned to show it off:

- **Conway** B3/S23 — the old behaviour, ash. Kept as the default and as a
  baseline.
- **Life without Death** B3/S012345678 — cells never die; soup grows into
  coral that crawls and fills the panel. The clearest proof the ash was the
  rule, not the engine.
- **Maze** B3/S12345 — grows persistent corridors.
- **Seeds** B2/S — every live cell dies every step, yet the thing never
  stops exploding.
- **Replicator** B1357/S1357 — every cell copies itself, fractally.
- **Day & Night** B3678/S34678 — symmetric, lively, has gliders that
  survive.

The in-app `×`/`÷` keys still reseed denser or sparser, so each rule can be
pushed around its tuned default live.

## The navigator's question

Picking a rule meant teaching the launcher to ask. `MACJR_PARAMS` is the
mechanism: a program declares, at file scope, the parameters the navigator
should offer when it is started with В↑. The format turns out to be exactly
two shapes in one:

- **many lines** → a pick list, one choice per line, `args⇥Label`;
- **one line** → run with those args, after prompting for any `<name>`
  word, which opens a text input.

LIFE became a six-line list. My first attempt was a *single* line listing
the flags as `[a|b|c]` text — which the launcher dutifully passed as
literal argv, matched no rule, and ran Conway immediately. One line is for
*values*, not for *choices*; a choice wants one line each.

That second shape then fixed a smaller annoyance. AUDIOPLAYER, IMAGEVIEWER
and TEXTVIEWER all take a path. Opened *on* a file in the navigator they
get it as an argument, but launched bare they had nothing and simply
errored. A single declared line —

```c
MACJR_PARAMS("<text file=/sdcard/>");
```

— gives each of them an input prompt, pre-filled with the card root, when
launched directly; opening a file still passes the path straight through
and skips the prompt. The same mechanism, worn two ways: a list when the
program needs you to *choose*, an input when it needs you to *type*.

## A build-system footnote

Flashing the apps turned out to be destructive in a way worth recording.
`make flash-apps` rebuilds the *entire* `/bin` FAT image from the ELF list
and writes the whole partition, erasing anything else that was there. The
ELF list comes from master's source directories, which do not include the
esp-sdr branch's programs — so each flash was quietly wiping
`espsdr_noisetx`, `espsdr_spectrogram` and `espsdr_tx_cw` from the board. A
`KEEP_ELFS` variable now names those three prebuilt ELFs and carries them
along as-is; master can't rebuild them, but it no longer throws them away.
