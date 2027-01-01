# The translator: 32-bit flat x86 to Thumb-2

State: in the core since v0.4.0 (2026-12-24). **Off by default** (`[cpu] jit`). Measured on
the console that day (§7): **Doom's demo goes from 6.7 to 13.7-15.6 frames a second,
Doom II's from 4.2 to 5.9**; Heretic and Dark Forces lose with it, and why is known (§7,
at the end). Everything before §7 that is not marked *console* comes from the PC or from
gwemu, and says nothing about speed on silicon.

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
  on every run. **Known limit**: a dropped block that is running goes on to its end.
  A store at a fixed address into the block's own code further on is seen when the
  block is made; one through a register is not, and the first two runs after a
  change use the old bytes. No title does it (searched in eight of them).
- **Pages 0 and FFFh are always watched**: an address over 2 GB, or over 16 MB, comes
  to their entries, and C cuts it to 24 bits as the interpreter does. With 8 MB of XMS
  the last one is the guest's. Nor are those two read in place in the flash
  (`x86_jit_held()`).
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
  watched (`--cflags=-DX86_JIT_WATCH_ALL=0x200`): 0 differences. Until 2026-12-24 that
  run put its code in slots of those pages, where the translator takes none, and its
  sequences tested nothing.
- `tests/jit/bench.py blocks` runs every block a title was recorded running
  (`tests/record/record.py`).
- Tier 2, with the picture looked at: Doom, Doom II, Heretic, Hexen's own demo,
  Dark Forces to its intro, Gabriel Knight. Use `video.vsync_lock=0` there: with
  the lent buffer gwemu's picture is black, in v0.3.9 too.
- Gabriel Knight halted once in five starts, and it was not the translator: the
  stub that tells a protected-mode program about the mouse read its pointer
  through DS (`mouse_pm_regs()`, `x86_hle.c`; fixed, `tests/test_pmode.py`).
- The suite passes with the translator built in.
- A review (2026-12-24) found four faults that no title had shown, now `forms --parts
  s`: a load that had been to unaligned data and then read the screen (the window's
  fold constant is under 0xA0000000 with it in the DTCM, and the bench had it in AXI);
  nine or more patched operands in one block; the last page above; a store into the
  block's own code.

Bugs of the interpreter that turned up on the way. Fixed: a word stored at the last
byte of a 16 KB chunk of the Mode Y card (`VGA_ST_H_FAST`); `POP m` with ESP in
the address used ESP from before the pop (`8F /0`). Not touched: `IDIV r/m32` of
-2^31 by -1 gives 80000000h, not a divide error (a title that did it would stop
on a real 386); XADD and BSWAP (486) are missing.

## 5. What was tried and what is left

No gain, do not repeat: translating earlier (8 instead of 16) or later; keeping
the heat across a flush; emptying half of the cache or a quarter; heat counted in
instructions; entering translated code from a jump that is itself cold.

Left, by expected gain:

1. Let the MPU catch what the compare in front of every access catches now: three
   instructions and eight bytes less per access, blocks a quarter smaller.
2. Doom's column and span drawers by hand (11-35 % of its instructions; helps the
   four titles of that engine).
3. A loop written out, translated as a loop: BUILT, §5a, and in since v0.5.0 (console: end of §7).
4. Go on through a direct JMP or CALL inside a block.
5. 16-bit code, for Wolf3D and the pinballs: another translator in practice.

### 5a. Loops written out: a ROLL (2026-12-24; the console: end of §7)

What Heretic, Hexen and Dark Forces draw with (§7): the same 5 to 28 instructions 80 to
200 times in a row, the same bytes but for one displacement that goes up or down by a
fixed step, entered at another copy for each height. As blocks, every way in is a
translation of all that follows it: 10 to 20 KB. `roll_make()` compares the guest's
bytes, copy after copy, and translates ONE as a loop: 206 to 290 bytes of ARM code, for
every way in.

- **C lets everybody in** (`roll_in()`): which copy EIP is gives the displacement to start
  at; the slice's budget is paid for as many copies as it covers. Three words of the CPU
  struct say it to the code (`CPU_ROLL`): this copy's displacement, the one to stop at,
  the guest address that is then. The host address is good for that one time, so
  no stub is patched with it and it stays out of the jump table (`once`).
- **The last copy is an ordinary block's**, with what comes after it: no flag is read
  across the end of the loop. Refused: a flag read that the copy itself has not set; one
  that only some copies set (a shift by CL, an instruction jumped over), which at the end
  would have to be another copy's; and copies that set some of the flags and not all of
  them, nothing but INC say: the carry goes through the loop, and it is where the loop
  spills its own.
- A jump inside a copy (Dark Forces' transparent points) goes to a later instruction of
  the same copy; its stub gives back the budget of what it jumps over.
- **A store over any copy** drops the roll (`roll_drop()`); the one that runs ends with
  the copy it is in, and the budget of the rest is given back. Which one runs is kept
  (`roll_on`): two loops may share a copy, the last of one and the first of the other. A
  store AHEAD in the very copy that is running is not seen until the next: no title does
  it.
- Found by the second indirect jump into the same KB (`roll_wanted()`), for the ways in
  are many and each is rare; or when a block is translated at a copy.

`bench.py rolls GAME.EXE`: of Dark Forces' program 17 loops are taken (58 KB of it), of
Heretic's and Hexen's the three they have, walls and floors. `frame df1`, 0 failures:

| `[cpu] jit_kb` | 48 | 64 | 96 |
|---|---:|---:|---:|
| run by translated code | 67 % | 67 % | **91 %** (46 % without) |
| ESTIMATE of §3 | 35.3 | 34.4 | **11.4** (41.5 without; Doom's demos 13-16) |
| cache emptied, a million instructions | 3.5 | 2.5 | 0 |

It says nothing of the pages the cache takes from the guest, which is what ate the gain
there (§7): that is for the console. `forms --parts l` is its test: random loops, entered
at any copy in slices of any length, that jump, store over their own code or have a
copy changed by others; three bugs put in on purpose, all caught. A review of 2026-12-25
found five more that it had missed, and each has a case of its own there now: two
loops with a copy in common, of which one stores into the other (it went on for ever);
the carry of before the loop; a SIB byte that goes up, taken for a displacement; a copy
that starts like its own beginning a second time (right, but not made a loop); and C
emptying the cache for a loop that the slice then has no room for, with the glue reading
the way on from the stub, by then the loop's own code. In the three games' programs,
entered at every copy: 0 loops that are not what they say.

### 5b. A cache that is always too small: the threshold goes up (2026-12-26)

With 96 KB Hexen emptied its cache 6 times in 200 pictures of its demo and Heretic 481
times in 400 (§7): 326,825 translations, each made again 480 times over. It is a cliff,
not a slope. In the bench (`frame`, a snapshot in Heretic's `demo1`) what it runs asks for
~805 blocks, 110 KB; 96 hold 680. At 128 KB it never empties; and at 96 it does not
either, if an address has to come up 32 times (16 from translated code) and not 16 and 8:
610 blocks, translated code runs more of the instructions than before, not fewer.

So the threshold moves by itself (`heat_full()`, `x86_jit.c`). The cache full again
within 4 M guest instructions of the last time: twice the count, then four times. Full
once more even so: back to 16 and 8, because with 48 KB nothing makes Heretic or Doom fit
and translating less is then a loss. After 60 M without filling it, half the count.
`x86_jit_heat` is 1, 2 or 4. The counters start at HOT0 and not at 0, so that the glue
goes on comparing with a constant: nothing is added to any path.

`bench.py sweep`, ARM instructions per guest instruction (ESTIMATE of §3), 3 to 6 M
instructions after 2 of warm-up, 0 failures:

| 96 KB | fixed | moving | translations a million, fixed -> moving |
|---|---:|---:|---|
| Heretic, `demo1` | 21.9 | **18.2** (15.4 once it has settled) | 597 -> 125 |
| Doom, `demo1` / `demo3` | 14.5 / 13.0 | 12.7 / 12.3 | 370 -> 30 / 272 -> 48 |
| Hexen, Dark Forces | 24.5, 11.5 | the same: they never fill it twice | |

With 48 KB: the same to 3 %. It says nothing of the pages: each time the cache is emptied
the guest's code has to come back into memory to be translated again, and on the console
that was the larger part of what Heretic lost.

### 5c. A RET put into a loop written out (2026-12-26)

The floors of Heretic and Hexen are one long loop written out, and a strip of n pixels is
drawn by writing a RET over the first byte of copy n, calling the loop, and putting the
byte back. For the translator that was code that changes: the roll was thrown away twice a
strip, the byte became one that "keeps changing", and from then on the whole loop was the
interpreter's: a fifth of all Hexen runs.

`roll_ret()`: a store of ONE byte, on the first byte of a copy, that is a RET or puts back
what was there, does not change the loop but says where it stops (`Roll.ret`).
`ret_in_copies()` is the same before there is a roll: it only keeps the byte from being
called a habit. Any other store there still drops the roll. A second RET at the same time
does too.

**The flags.** The end of a block looks at the code behind it to see which flags are still
read. If that is the next copy, and a RET is put there later, the caller reads flags nobody
computed. So the copy before the RET is the interpreter's (as the last copy of all is an
ordinary block's), and in the pages where such a RET has been seen (`retpg`) no block takes
the flags it hands on for dead. No compiled code reads them; `forms --parts l` does, and
failed until both were in.

| `sweep`, 96 KB | before | §5b | and this | translated code runs |
|---|---:|---:|---:|---|
| Hexen, `demo1` | 24.5 | 25.4 | **10.9** | 71 -> 93 % |
| Heretic, `demo1` | 21.9 | 18.2 | **16.8** | 78 -> 85 % |
| Dark Forces | 12.0 | 12.0 | 12.0 | 90 % |

**Hexen on the console did not use it** (7.86 frames/s, §7): `ret_in_copies()` asked for the
copy BEHIND only, so a RET in one of the last copies was called a habit and that loop was
lost for good; and a RET written while nobody watched the page was not known when it was
put back. Both are right now (either neighbour, with or without the RET). In gwemu, `demo1`
to frame 200, the loops are entered 46,780 times for 34,618. Random tests: 0 mismatches.
On the console: 7.74 -> 10.84 (§7).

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

Still wanted: a test that fails when one of the calls to `x86_jit_wrote()` is taken
out (it is one of the project's rules).

## 7. What the console said (2026-12-24, its firmware of 22 December)

Doom, `demo3`, pictures 60 to 460, the same core in every arm (`demo_ab.py`):

| | frames/s | M insns/s | cycles/insn outside the card | card, % of wall | evictions/s | guest pages | picture 60 after |
|---|---:|---:|---:|---:|---:|---:|---:|
| off (first: it pays for the copies) | 6.26 | 3.15 | 79.2 | 10.9 | 324 | 158 | 39.6 s |
| on, the AHB block (48 KB) | 12.06 | 5.91 | 40.1 | 15.3 | 907 | 131 | 21.9 s |
| **on, `jit_kb = 96`** | **15.64** | **7.60** | **27.7** | 24.7 | 1,412 | 119 | 21.7 s |
| off again | 6.67 | 3.35 | 78.8 | 5.7 | 255 | 158 | 35.0 s |

1.8 and 2.3 times the last arm: past the 1.4 of §6. The 48 KB are emptied 13 times a
second (4,500 blocks translated a second); the 96 KB, once in three seconds. With
them the guest's own code is a quarter of the time; bringing pages back is as much
(`memcpy` 19 %, `file_hash` 3.8 %, the fault 3.5 %) and the FM synthesis an eighth.

**The whole demo says less**: pictures 60 to 1,800 of its 2,134 go from 5.93 to 9.06
frames/s with 96 KB, 1.5 times, and to 8.22 in the AHB block, 1.4 times. What follows
the first 460 pictures is heavier on memory: with 96 KB, 1,765 evictions a second and
the card at 32 % of the wall, against 328 and 7 % without the translator (48 KB:
1,036, 23 %, and the cache emptied 13 times a second). What the cache takes from the
guest is the next thing to work on, not the code it makes: its module is 50 KB, a
third of it a table for 1,024 blocks of which 350 were in use at most.

**It plays the same game as the real one.** The picture on the panel at the end of each
of the three runs (off, 48 KB, 96 KB) was looked for among the pictures of the same
demo under QEMU: each is one of them, point by point (its neighbours differ in 19,000
points or more), and a Doom demo goes astray at the first wrong sum. "Picture 1,800"
is not the same picture in every arm: the melt that opens the demo is timed by the
clock, so a faster machine spends more pictures on it (35 here). What does differ, in
the three: 16 x 5 points in the bottom right corner of the status bar, black here --
where Doom puts back what its disk icon covered; not the translator. FIXED since (5807f1e,
2026-12-24; console, v0.7.1, 2026-12-31: none of the 80 points is black in six pictures of play).

Save, play on, reload and quit from the RETRO-GO menu are right with it on
(`menu_tour.py DOOM --set cpu.jit=on --set cpu.jit_kb=96`): 9.6 s to save, 7.4 to load.

Dark Forces, first load of mission 1 with no copy in the flash, then a walk
(`turno_jit.py`, a look every 3 s all through the load):

| | v0.3.10 | this core, off | on, AHB block | on, 96 KB |
|---|---:|---:|---:|---:|
| the mission plays, after its briefing | 111 s | 84 s | 78 s | 75 s |
| pages brought in by then | 113,046 | 4,141 | 8,103 | 12,441 |
| walking, game frames/s | 2.37 | 2.77 | 2.81 | 2.84 |
| walking, M insns/s | 2.38 | 2.82 | 2.64 | 2.63 |
| walking, card, % of wall | 24.3 | 8.9 | 16.2 | 23.4 |

So there the gain is the pager's new rule (`docs/12` §9k), and the translator gives
back in pages what it saves: 165 and 153 frames for the guest against 189. Leave it
off in Dark Forces.

**Why it gains nothing there** (PC, `bench.py frame df1`: walking in mission 1). Not for
want of instructions: 5,898 pieces of its code agree with the reference, and 7 of 5,799
blocks ended at one the translator does not take. It is the shape of the code. Its walls
and floors are drawn by loops written out in full, 335 to 1,400 instructions in a row,
entered by an indirect jump at a point for each height. An entry is not translated until
it has been taken 8 times in 100,000 instructions, and from one that is not the
interpreter goes on to the end of the loop: translated code runs 46 % of its instructions
with 96 KB (Doom's demos, 92-95 %). Two changes of policy were tried there: to translate at once
what follows a block cut by its length, and an entry that falls inside a block. 59 %, but
every entry is a second copy of the code after it, the cache empties twice as often, and
the estimate goes from 41.5 to 40.0 only (Doom, the same). Not taken.

A way into the middle of a block, ~24 bytes in place of the copy, does more (branch
`df-tramos`, not in a release; same recording, ESTIMATE of §3, 0 failures):

| `[cpu] jit_kb` | 96 | 112 | 120 | 128 |
|---|---:|---:|---:|---:|
| this translator | 41.5 | 30.1 | | 25.3 |
| with ways in | 35.2 | 26.8 | 20.2 | 17.7 |

So the cache is too small for its code first of all: at 128 KB this translator runs 67 %
of the instructions and never empties. Whether that pays for eight pages less was for
the console to say, and it says no (next paragraph).

**The release's core (a0774b4), that evening**, the same tools, volume at 0:

| | off | on, `jit_kb = 96` | |
|---|---:|---:|---|
| Doom, `demo3`, 60-460, no copies in the flash yet | | 11.1 | frames/s; 10.3 with 112 KB |
| the same, copies made | 6.67 (afternoon) | 13.7 | one capture in the stretch; 15.5 with 112 KB |
| Doom, `demo3`, 60-1,800, no copies yet | 5.93 (afternoon) | 8.80 | card 32 %, 1,790 evictions a second |
| Doom II, `demo1`, 60-400 | 4.21 | 5.89 | the cache emptied 277 times |
| Heretic, `demo1`, 25 s in E1M1 | 2.44 | **2.24** | M insns/s; evictions 229 -> 1,090 a second, emptied 91 times |
| Dark Forces, mission 1, `jit_kb = 128` | 84 s, 2.77 (afternoon) | **90 s, 2.21** | load; walking, frames/s; card 31 % |

Heretic is the Dark Forces case: the code does not stay in the cache and the pages it
takes are missed (110.8 cycles an instruction outside the card, 104.3 with it). `jit` is
for Doom and Doom II. Hexen is not measured: START after its "Press any key" opens its
menu over the demo, and with that menu up 2.79 -> 3.75 M insns/s with the audio halves
played twice going from 0.4 to 1.1 a second.

**And for the same reason** (the owner asked, that night; `tests/jit/unrolled.py` on the
programs, read, not measured): Heretic and Hexen draw a column of wall with 200 copies
of the same 6 instructions and a strip of floor with 320 copies of 7, 3,400 instructions
in all, entered through a table by its height or its length (`CALL [table+EBP*4]`). Dark
Forces has some fifteen such loops. The programs of Doom and Doom II, 42 bytes apart,
have none: their drawers are real loops, and a Doom II that gains 1.40 times is Doom's
whole demo (1.5) on heavier levels, its cache emptied 4.8 times a second for 2.2.

Sound in the long Doom run: 28 audio halves of 11,834 played twice (0.14 a second) and no
long stop (`demo_ab.py`'s `sound` line; a flash capture is one, 0.7 s, in silence now). Wolf3D 19.43 frames/s in v0.3.10, 19.45 here; Pinball
Fantasies 1.99 M insns/s in both, its own set speed; not one half lost in either.

**With the loops written out once and the waits given to the guest** (core bc5c9a1,
2026-12-25, RETRO-GO 2.0.0, volume 0; v0.4.0 = 7f786b2 the same hour, same script).
Frames a second; a demo's frames are the title's own count (`demo_ab.py --tic`):

| | v0.4.0, off | off | on, 96 KB | on, 48 KB |
|---|---:|---:|---:|---:|
| Hexen, `demo1`, frames 100-300 | 3.33 | 3.76 | **8.03** | 6.82 |
| Heretic, `demo1`, frames 100-500 | 2.97, 2.95 | **3.33** | 3.05 | |
| Dark Forces, mission 1, first room, standing | 2.3 | 2.3 | **3.5** | |
| the same, seconds from Enter to the first frames | 75-84 | 75-84 | 69 | |

Hexen's `off` and `on` differ in the audio too: 0.68 halves played twice a second in
v0.4.0, 0.17 and 0.29 here (0.07 with 48 KB). Heretic runs its code faster with the
translator (74 cycles an instruction outside the card for 94) and loses it to the card:
151 guest pages for 191, 2,257 evictions a second for 273, 32 % of the time. 48 KB is
not measured there. **Dark Forces' walk is not a comparison**: `turno_jit.py` holds keys
for a time, a faster core walks further, and the pictures at the end are of two places
(2.95 frames/s in v0.4.0, 2.84 off, 2.53 on). It needs a route by frames. Its line
`load_s` is wrong too with the translator (33: it took an earlier pause for the end).

Doom, `demo3`, 60-460, `on` in both: 15.36 in v0.4.0 and 14.88 here with the copies made
(one flash capture of 0.7 s inside the second): the four shortcuts of the pager are worth
nothing there. Doom II's tour with a save, a reload and the way out: right. Wolf3D and
Pinball Fantasies are not measured with this core.

**With the moving threshold and the RET (§5b, §5c)** (core b398b97, 2026-12-26, volume 0;
"before" = 62e5e45, the same night, same script). Frames a second, `demo1` of each:

| | off | before, 96 KB | 96 KB | 64 KB | 48 KB |
|---|---:|---:|---:|---:|---:|
| Heretic, frames 100-500 | 3.39 | 3.17 | 3.89 | 4.28 | **4.88** |
| cycles an instruction outside the card | 93.0 | 71.8 | 51.0 | 64.5 | 63.5 |
| pages copied from the flash, 1,000 insns | 0.09 | 0.80 | 0.91 | 0.32 | 0.12 |
| guest pages | 190 | 150 | 150 | 158 | 162 |

The 48 and 64 KB arms are of 0c31a41, which has one version of the fix above and not the
last; "off" and the 96 KB arms are of b398b97 and 62e5e45. The end picture of the arms that
were kept is the same, byte by byte. **Heretic wants `jit_kb = 48`**: it is short of guest
pages, not of translations. Hexen at 96 KB: 7.86 (8.03 on the 25th, noise); 48 KB was worse
there (6.82) and is not measured again. Doom: 14.87 with its copies made; "before" read
11.46 and is no comparison, it was the arm that made them. Dark Forces, walking, 34 s:
3.23 M insns/s; on the 25th 2.82 without the translator and 2.87 with it, another hour.
Its frames/s are not compared (above).

**With the RET of the last copies too** (core 1b464f0, commit 0bf55aa, 2026-12-26, 10:40-10:55,
volume 0). Hexen, `demo1`, frames 100-300; the core of the night the same hour:

| | b398b97, 96 KB | 96 KB | 64 KB | 48 KB |
|---|---:|---:|---:|---:|
| frames/s | 7.74 | **10.84**, 11.10 | 10.76 | 10.16 |
| cycles an instruction outside the card | 40.2 | 26.7 | 29.9 | 32.1 |
| guest pages; card, % of the time | 148; 15.6 | 148; 22.4 | 156; 14.1 | 160; 12.6 |

The end pictures are the same pixel by pixel but for our own box ("Guardando en la flash"),
which came up in one of them after the last frame counted. Heretic at 48 KB: 5.04 (4.88).

**The bar of the volume, v0.4.0, Doom II.** The first launch makes one long copy to the
flash: 24 s in which the title stands and no key is read; a test that met it said "no bar".
With the copies made the bar came 18 times of 18, two launches. With none, 13 of 14, and
the one that failed was not in a copy: the title's nine colours were away and no bar was
drawn. One time; its cause is not known.
