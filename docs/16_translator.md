# The translator: 32-bit flat x86 to Thumb-2

State: branch `traductor`, 2026-12-24. **Off by default** (`[cpu] jit`), never
run on the console yet. Everything below that is not marked *console* comes from
the PC or from gwemu, and says nothing about speed on silicon until it is
measured there (§6).

## 1. Why, and for which titles

The interpreter costs 65-70 host cycles per guest instruction in Doom (*console*:
3.3-3.5 M instructions/s with 75-83 % of the wall in the guest), and most of
them are fetch, dispatch and the ModRM walk, the same every time the same bytes
run. A year of work on the interpreter has taken what there was; the next factor
is not to interpret.

Whether a translated copy fits is a matter of how much code a title really runs.
Recorded under QEMU (three stretches of Doom's demos): 50 / 90 / 99 % of the
instructions come from 0.7 / 7.5 / 25 KB of guest code. A guest byte becomes
~7 host bytes, so ~64 KB hold nine tenths of the work.

It takes **32-bit flat code only** (CS.D = 1, bases 0): DOS/4GW titles -- Doom,
Doom II, Heretic, Hexen, Dark Forces, DOS Rally, Gabriel Knight, Simon the
Sorcerer 2; eight titles of the ~110 on the owner's card. Real-mode and 16-bit
titles (Wolf3D, the pinballs, Another World) gain nothing and lose nothing: their
dispatch table is not touched.

## 2. How it is built

[`x86_jit.h`](../x86_jit.h) has the design and the register map,
[`x86_jit.c`](../x86_jit.c) the translator, [`x86_jit_glue.S`](../x86_jit_glue.S)
the ways in and out. In short:

- **In** from the interpreter through the dispatch table: with the translator on,
  the 32-bit record's short jumps, CALL, RET and JMP point at `x86_jit_wrap`. An
  address reached 16 times (8 from translated code) within 100,000 guest
  instructions is translated. What it cannot take ends the block, and the
  interpreter carries on from there.
- **All eight guest registers live in host registers**; flags stay in the host's
  NZCV, or pending, and are computed only for whoever reads them.
- **Memory** goes through the interpreter's own fold table: page index, load,
  compare, access. Anything that is not plain memory traps into a thunk (the
  Mode Y card, a page read in place from flash, data in a page that also has
  code) or into C.
- **Guest time** is the interpreter's to the instruction: a block pays for
  itself on the way in and a side exit gives back what it did not run.
- **Code that changes itself**: a page with translated code is *watched* (its fold
  entry traps). A store that changes a block's bytes drops the block; an immediate
  the guest keeps patching (Doom's column and span steps) is read from guest memory
  on every run.
- **Back in the interpreter**, its code fetch from a watched page traps every time.
  The trap stub finds the page in the translator's own table and does not go
  through C (`MEM_TRAP_R_CODE`, `x86_jit_wpg`).
- **Memory**: the AHB block of the sector cache (48 KB), which any other title has as guest pages (`docs/12` §9j), or
  `[cpu] jit_kb` KB of the guest's own. The tables are the module's `.bss`: a title
  without the translator pays nothing.
- **Savestates**: it is switched off around both, and starts empty after a load. A
  state remembers whether it was on.

## 3. What it should give (PC estimate, not a measurement)

ARM instructions executed per guest instruction, whole run, with 65 for each one
left to the interpreter (`tests/jit/bench.py sweep`, recordings of real play, mean
of three; 4 M instructions after 2 M of warm-up):

| memory | per guest instruction | interpreter alone |
|---|---|---|
| 48 KB (the AHB block) | 19.7 | 65-70 |
| 64 KB | 19.3 | |
| 72 / 80 / 88 KB | 18.6 / 17.0 / 15.2 | |
| 96 KB (24 pages of the guest's) | 12.1 | |
| 104 / 112 KB | 11.5 / 9.7 | |
| 128 KB (32 pages) | 9.3 | |

**Those are instructions, not cycles.** A second reading of the design, asked to
find what kills it, put 33 cycles on each with the AHB cache and 22 with 96 KB:
instruction cache misses, the ways in and out, data misses the interpreter has
too. With that Doom at the start of E1M1 draws **~1.6 times** the frames (1.2-2.1)
and Dark Forces walking 1.15-1.2 times. Other projects that do this on a
microcontroller publish 1.25-2.4x for whole programs, and one 0.86x in real mode.

**The memory it takes decides the rest.** Doom does not fit in the guest's frames
to begin with, and 96 KB of cache are 24 of them. Cycles per guest instruction with
the pager's work in (`tests/pager/replay.py`, `docs/12` §9k: the method, the
prices, and how far to believe it; the console's frames; 22 or 33 cycles for a
translated instruction as above, 93 % of them translated):

| | E1M1 | demo1 | demo3 |
|---|---:|---:|---:|
| v0.3.9, interpreter | 65 | 88 | 97 |
| this branch, interpreter: 13 more frames, the new victim rule | 63 | 74 | 82 |
| translator in the AHB block, old victim rule | 36 | 55 | 54 |
| translator in the AHB block, new rule | 35 | 45 | 47 |
| translator with 96 KB, old rule | 26 | 56 | 85 |
| translator with 96 KB, new rule | **25** | **38** | **47** |
| translator with 128 KB, new rule | 25 | 41 | 51 |

The page traffic of this table is two to four times what the real core moves in the
one case that was counted (`demo1`, interpreter: 5-10 cycles an instruction for pages,
not 26), so read the differences, not the figures. Two things hold: more than 96 KB
buys nothing, and **with the old rule the pages the cache displaces cost half of what
it saves**; the fewer the frames, the more the new rule is worth. Sound, drawing and
the card (a fifth of the wall in Doom) are not in it.

What a translated instruction is made of (Doom, 4.8 ARM instructions each): the
guest's own work 27 %, the memory test and its table 35-37 %, the budget 13-15 %,
the rest jumps, constants and flags.

## 4. How it is tested

- `tests/jit/bench.py` runs every translated form, then random blocks, against a
  reference x86 with the same registers and memory, and compares registers, flags,
  memory, card and ports after each one; `frame` does it for whole stretches of
  Doom. ~70,000 cases a run, 0 differences, 3,000 of them with code and data in
  one page and that page thrown out in between. It also runs with every data page
  watched (`--cflags=-DX86_JIT_WATCH_ALL=0x200`), where a few of those cases say
  "not taken": the pages of the two parts share a slot, and that is allowed.
- `tests/jit/bench.py blocks` runs every block a title was recorded running
  (`tests/record/record.py`).
- Tier 2, with the picture looked at: Doom, Doom II, Heretic, Hexen's own demo,
  Dark Forces to its intro, Gabriel Knight. Use `video.vsync_lock=0` there: with
  the lent buffer gwemu's picture is black, in v0.3.9 too.
- Gabriel Knight halted once in five starts, and it was not the translator: the
  stub that tells a protected-mode program about the mouse read its pointer
  through DS (`mouse_pm_regs()`, `x86_hle.c`; fixed, `tests/test_pmode.py`).
- The suite passes with the translator built in.

Bugs of the interpreter that turned up on the way. Fixed: a word stored at the last
byte of a 16 KB chunk of the Mode Y card (`VGA_ST_H_FAST`). Not touched: `POP m`
with ESP in the address uses ESP from before the pop (`cpu_exec_handlers.S`,
`8F /0`); `IDIV r/m32` of -2^31 by -1 gives 80000000h, not a divide error; XADD
and BSWAP (486) are missing.

## 5. What was tried and what is left

No gain, do not repeat: translating earlier (8 instead of 16) or later; keeping
the heat across a flush; emptying half of the cache or a quarter; heat counted in
instructions; entering translated code from a jump that is itself cold.

Left, by expected gain:

1. Let the MPU catch what the compare in front of every access catches now: three
   instructions and eight bytes less per access, blocks a quarter smaller.
2. Doom's column and span drawers by hand (11-35 % of its instructions; helps the
   four titles of that engine).
3. Go on through a direct JMP or CALL inside a block.
4. 16-bit code, for Wolf3D and the pinballs: another translator in practice.

## 6. On the console, in this order

`scripts/demo_ab.py` plays the same stretch of the title's recorded demo under
each setting and puts the card back as it was ([`TOOLING.md`](../TOOLING.md)). The
SAME core in every arm: what is compared is a word or a line of the .cfg.

1. **The pager, no translator.** `DOOM -timedemo demo1`, then `demo3`: v0.3.9;
   this core with `x86_pg_rule=0`; with `x86_pg_rule=1`. **What should change is
   the time to the first picture, not the frames per second** (`docs/12` §9k); then
   Dark Forces' first mission load, v0.3.9 against this. Copies in the flash
   survive between launches, so the first arm pays for them: play it once before
   the first number, and the first arm again at the end. More than 3 % between
   the two: take the last one as the reference and repeat. Watch the pages
   written to the card. Read `x86_disk_cache_bytes` in v0.3.9 too: 65,536 says it
   runs there with the short heap of `docs/12` §9j.
2. **The translator, Doom's `demo3`**: off / on in the AHB block / `jit_kb=96` /
   off again. **1.4 times the frames or more: go on. 1.2 to 1.4: the cheap repairs
   of §5 and one more measurement. Less than 1.2: stop**, and draw Doom's columns
   and spans natively instead (~1.3x in the four titles of that engine).
3. Heretic, Hexen, Doom II with the best of them. Dark Forces (read
   `x86_jit_slow_k`, `x86_pg_wb_file`), DOS Rally, Simon 2 and Gabriel Knight by
   hand.
4. Sound by ear; POWER and back in the middle of a level; a savestate from the
   retro-go menu.
5. A light title (Pinball Fantasies, Wolf3D) unchanged, `[cpu] jit` absent.

```bash
# 1. the pager (OLD = v0.3.9's build, NEW = this branch's; each a folder with core/ and dos_core.elf)
python3 scripts/demo_ab.py DOOM --cmd "DOOM -timedemo demo1" --first 60 --last 460 \
    --arm "core=NEW" --arm "core=OLD" --arm "core=NEW x86_pg_rule=0" --arm "x86_pg_rule=1"
# 2. the translator, on the same demo3 stretch, off again at the end
python3 scripts/demo_ab.py DOOM --first 60 --last 460 --arm "core=NEW" \
    --arm "cpu.jit=on" --arm "cpu.jit=on cpu.jit_kb=96" --arm "cpu.jit=off"
```

If it is merged some day: a line in `CLAUDE.md` (*any C code that writes guest
memory must tell the translator*, `x86_jit_wrote()`), and a test that fails when one
of those calls is taken out.
