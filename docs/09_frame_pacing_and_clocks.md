# Frame pacing, and the three clocks

How fast the guest runs is not a property of the interpreter. It is a property
of this file's subject. Read it before optimising anything, because the first
question — "are we CPU-bound at all?" — is answered here and the answer has
been "no" more often than "yes".

Code: `src/main.c`, the slice controller and the frame loop.

## 1. Throughput is `max_slice x fps`

One loop iteration is **one frame**. The loop calls `GW_LCD_SWAP`
unconditionally every iteration and the swap paces to the panel, so the
iteration period *is* the display period whenever we are keeping up.

Therefore guest throughput is `max_slice` instructions x ~60 iterations/s, and
anything that caps `max_slice` caps the machine regardless of how fast the core
executes.

| knob | role |
|---|---|
| `GUEST_EXEC_PCT` (85) | **the binding constraint.** Share of a display period the guest may execute in; the rest is blit + audio refill + input poll |
| `MAX_SLICE_CEIL` (200,000) | a backstop for a pathological guest, ~36 ms at 280 MHz. **Not** the throughput limit — the regulator settles far below it (measured 29-78 k) |
| `MAX_SLICE_FLOOR` (1,000) | |
| `panel_ms_min` | the display period the budget is a percentage OF |

The regulator works on **measured time**, not instruction count: it grows
`max_slice` by 1/8 when `guest_exec_ms` is under target and shrinks it when
over. That is what makes a large ceiling safe — a guest whose instructions turn
expensive shrinks its own slice.

`last_slice_halted` suppresses growth after a `HLT`, because idle is not
headroom.

## 2. Two measured traps in the reference period

**`panel_ms_min` is a MINIMUM WITH AN UPWARD LEAK, and must be floored.** It
latches the shortest iteration ever completed — which during boot, in menus, and
on any frame the guest spent halted is genuinely 6-9 ms — then leaks back up
`panel_ms_min++` every 512 frames (~8.5 s).

Measured consequences before it was floored at `PANEL_MS_MIN_SANE` (14 ms):

- The budget was 90% of **11 ms** instead of ~16.7 ms. The controller held
  `guest_exec_ms` exactly on its target and the machine sat **~56% busy with 0
  dropped frames** — working perfectly against a target 40% too small.
- The score crept upward for minutes as the leak raised the budget. 6→11 ms over
  42 s is five increments of 512 frames = 2,560 frames ≈ 43 s. That drift is
  what "it gets faster the longer it runs" was.
- `frame_overruns` counts iterations over **1.5x** this value, so at a latched
  7 ms an ordinary 16.7 ms frame was reported as an overrun: **1,733 "overruns"
  in 20 s while `guest_fps_achieved` sat at a steady 59**. `frame_hist`'s
  buckets are in the same units and were skewed identically.

**Deriving the period from `guest_fps_achieved` instead is a RUNAWAY.** Tried
and measured: budget too big → frames dropped → fps falls → the measured
"period" reads longer → budget grows again. fps went 59 → 43 with the derived
period pinned at its 20 ms clamp and `guest_exec_ms` at 20 ms against a 16.9 ms
frame. The clamp bounded it; it did not stop it. **The reference must not be
something the budget can influence.**

## 3. Overrunning the deadline costs a WHOLE frame

The swap paces to the panel, so a slice that finishes in under ~16.7 ms catches
the next vsync and a slice that takes 20 ms misses it and waits for the one
after — losing the frame *and* idling for the remainder. Work either fits in one
panel period or costs two.

This is why the optimum is just **inside** the deadline and why overshooting by
3 ms costs 16.7. It is also why `GUEST_EXEC_PCT` is a cliff-edge tuning knob
rather than a smooth one: 90% produced 4.2 dropped frames, 85% did not.

### 3a. Not any more: the wait is taken before the DRAW (2026-11-21)

All of the above was true because the loop waited for the vblank right after
`lcd_swap()`, with nothing to do. `X86_SWAP_WAIT_LATE` (default 1,
`swap_wait()` in `src/main.c`) takes that wait just before the next frame is
drawn instead, so the next guest slice RUNS while the flip is pending. The loop
is still paced by the panel, one vblank per iteration, but a slice that overruns
costs its overrun and nothing else. `GUEST_EXEC_PCT` is 90 again for that
reason.

Two things had to move with it:

- **`panel_ms_min` no longer learns from the iteration's length.** Iterations
  used to END on a vblank; now a late frame is followed by a short one, and the
  learner latched 14 ms off a 16.7 ms panel (Wolf3D lost 12% of its slice until
  this was found). The period is measured between the ends of two consecutive
  waits, floored at `PANEL_MS_LATE_FLOOR` (16) against a late wake.
- **Collided ticks are carried by TIME** (`TICK_CARRY_MS`, 16 ms of ticks, never
  fewer than the old 2). A 4,992 Hz clock is 83 ticks a frame and the few that
  found the last one in service were being dropped. 4 ms still lost bursts of
  ~30 at the start of Another World's elevator scene (heard by the owner); 16
  loses none over the whole intro.

Tier 3, console, same day, before -> after (few far-apart samples):

| title | before | after |
|---|---|---|
| Another World intro, host fps | 47 | 53-60 |
| Another World, insns/s | 1.3-2.1 M | 1.8-2.8 M |
| Another World, music ticks/s of 4,992 (worst window) | 4,243 | 4,972, 0 dropped |
| Wolf3D walk, game fps (mean of 5 windows) | 18.6 | 21.6 |
| Wolf3D, insns/s | 2.0 M | 2.34 M |
| Pinball Dreams 2 (paced, `vsync_lock`) | 59.7 fps, 0 dropped | the same |

Keen 4 (Border Village, walking left) was looked at on the panel: clean. Nothing
is drawn into the frame buffer while a flip is pending except Mode Y's own
paint-both, which already painted the visible buffer by design.

## 4. The three clocks, none of them a hardcoded 60

1. **Display** — the panel's own swap signal; the period is *learned*, so an
   overclock needs no constant changed.
2. **Guest wall clock** — the firmware's ms counter. 18.2065 Hz exactly, carry
   in fixed point, catch-up capped at `TICK_CATCHUP_MAX` (4) with the excess
   counted in `guest_ticks_dropped`. **This is DOS's time of day and must not
   accelerate because a game retimed the chip** — BDA `0x46C` keeps its own
   accumulator (`bda_acc`) even when the guest programs PIT channel 0 to 140 Hz.
3. **Guest CPU rate** — `guest_kips`, instructions per millisecond, paced
   against wall time. `0` is unthrottled (`KIPS_MAX`, the default); anything
   else runs at that speed *and no faster*, with the shortfall counted in
   `guest_insn_deficit`. A deficit climbing at ~37.5 M/s is a 40k rung asking
   for 40 M ips against ~2.8 M delivered — loud, not silent.

`guest_kips` is DOSBox's `cycles` unit exactly, which is why the CPU-profile
labels carry the number.

## 5. CPU profiles

A Retro-Go game-options entry (`cpu_profile_*` in `src/main.c`), persisted under
the key **`"Palette"`** — the firmware's `odroid_settings_app_int32_get/set`
match against a fixed whitelist and ignore anything else *silently*, and the
slot is per-app so the name is ours alone.

| rung | cycles | rung | cycles |
|---|---:|---|---:|
| Max | unthrottled | 386SX 16 | 2,500 |
| 8088 4.77 | 330 | 386DX 25 | 4,500 |
| 286 8 MHz | 800 | | |
| 286 12 MHz | 1,200 | | |

**The table stops at 386DX 25** (2026-10-17: 486SX 25 / 486DX2 66 /
486DX4 100 = 9k/24k/40k removed, then 386DX 33 = 6k replaced by 386DX 25).
The silicon delivers ~5,500 kips, so any rung at or above that never
throttled and scored identically to Max. 386DX 25 is the fastest rung that is
really below the ceiling. `cycles` >= 5,500 (`KIPS_CEILING`) resolves to Max;
a stored index 6..8 clamps to Max; index 5 now means 386DX 25.

**A rung below the achievable rate is the only one that throttles.** Before the
pacing fixes the effective rate was ~3,000 cycles, which sits between the 2,500
and 6,000 rungs — that is why 386SX 16, 386DX 33 and Max all scored alike.

## 6. Reading it on a target

`scripts/probe.py --watch` these, and they answer different questions:

| counter | says |
|---|---|
| `guest_ips_achieved` | what we actually got. **The number to read in Max** |
| `guest_max_slice` | where the regulator settled |
| `guest_panel_ms_used` | the period the budget is 90%/85% of |
| `guest_exec_ms` | host ms spent RUNNING the guest (1 ms granularity — coarse) |
| `guest_slice_halted` / `guest_grow_blocked` | the guest is idling, and growth is being suppressed for it |
| `guest_insn_deficit` | a paced rung we cannot satisfy. 0 in Max by definition |
| `frame_overruns` / `frame_hist` / `frame_ms_worst` | the TAIL. A mean cannot show a stutter |
| `x86_hlt_log` | WHERE the guest halted — `(CS<<16)|IP`, 16 deep |

**`guest_slice_halted` alone cannot tell a benchmark's timing loop from a DOS
keyboard wait.** Reading it as the former when it was the latter produced a
"38% of frames idle on the tick" conclusion that does not hold for a running
benchmark, where it is 0. That is what `x86_hlt_log` exists for.

## 7. Measured state

Hardware, TOPBENCH (text mode, so it measures the interpreter and not the blit):

| | |
|---|---|
| stock 280 MHz | ~2.8 M insn/s |
| overclocked | **~3.8 M insn/s**, 59 fps, ~1.3 frame overruns/s |
| interpreter gain | **+12.9%** work across the decode round and opcode threading |

Wolf3D in Mode Y manages **~1.4 M ips** against the same core's ~3.0 M in text,
with PC samples landing in `x86_vga_planar_store`. The planar store path, not
the interpreter, is the limit for graphics titles.

## 8. What the interpreter's 47% of Mode Y wall time actually is

The frame budget in §7 left one unexamined block: with the planar store hook at
25.0% of wall, idle at 27.0% and the Mode Y blit at 0.84%, the remaining ~47%
was "the interpreter", running at ~95 cycles per guest instruction in gameplay
against ~64 in menus. Nobody knew why.

**Measured, hardware, oc level 0 (280 MHz), `timelines/wolf3d-hw.tl`, a 19-20 s
gameplay window gated on `x86_modey_presents` climbing (6 -> 269, i.e. 13.5
presents/s).** The control is `timelines/wolf3d-menu-hw.tl`, the same core and
clock with `x86_modey_presents` gated CONSTANT.

### 8a. It is a changed MIX, not a slower interpreter

`profile_opcodes.py --compare menu.json play.json`:

| | cyc/insn |
|---|---|
| menus | 66.2 |
| gameplay | 125.2 |
| **change** | **+58.95** |
| ...from a CHANGED OPCODE MIX | **+53.04 (90%)** |
| ...from a PER-OPCODE COST increase | +5.91 (10%) |

(Both figures are on the `X86_PROFILE=1` build, which adds ~22 cyc/dispatch;
corrected, gameplay is 103.2 cyc/insn.)

**The mix change is not `IDIV`.** The raycaster's divides are opcode `F7`
GRP3 Ev, 4.24% of gameplay cycles at a corrected mean of 55.2 — cheaper than
average. The entire mix change is two opcodes:

| op | | %A menus | %B play | mean B | mix contribution |
|---|---|---|---|---|---|
| `88` | MOV Eb,Gb | 0.00 | 13.30 | 360.2 | **+47.91 cyc/insn** |
| `AB` | STOSW (rep) | 0.00 | 0.11 | 12,880.7 | **+14.42 cyc/insn** |

Both are stores into the Mode Y aperture. Gameplay is slower because it does
**5.3 million aperture stores per 19 s**, not because the interpreter regressed.

### 8b. Where the 47% goes

Shares of WALL. The interior is the opcode profile's corrected cycles scaled so
the block sums to the 47.1% the frame budget leaves for it.

| | % of wall |
|---|---|
| **interpreter, excluding the store hook** | **47.1** |
| `88` MOV Eb,Gb (aperture byte store), non-hook | 10.30 |
| `AB` REP STOSW loop, non-hook | 3.26 |
| `89` MOV Ev,Gv (ordinary word stores) | 2.28 |
| `EE`/`EC` VGA register OUT/IN (map mask, etc.) | 1.49 |
| `26` ES: segment prefix (4.29 M of them) | 0.38 |
| every other opcode — the guest's own arithmetic and control | 29.36 |

Cross-cutting costs, measured separately and already contained in the rows
above rather than added to them:

| | % of wall | rate | mean |
|---|---|---|---|
| aperture WRITE-trap detour (inside the `88` row) | ~4.63 | 212 k/s | ~45 cyc |
| aperture READ-trap detour (inside "every other opcode") | ~4.5 | — | ~46 cyc |
| `x86_code_reloc` (`x86_vprof_reloc`) | **0.79** | 14.8 k/s | 149.7 cyc |
| `x86_seam_sync` (`x86_vprof_seam`) | **0.04** | 0.9 k/s | 109.7 cyc |

### 8c. The four hypotheses, and what killed each

- **Opcode mix.** TRUE, and it is the answer — but the expensive instructions
  are aperture STORES, not the raycaster's `IDIV`/`IMUL`. 90% of the
  menu-to-gameplay slowdown.
- **`x86_code_reloc`.** DEAD: **0.79% of wall.** The rate was also wrong — 14.8
  k/s in gameplay, not the ~88 k/s quoted, which was a startup figure.
- **Aperture READS through the fold trap.** REAL but small, ~4.5% of wall. It
  shows up as the ONLY per-opcode cost increase in the whole comparison:
  `8A` MOV Gb,Eb goes 49.0 -> 95.0 cyc and `8B` MOV Gv,Ev 45.5 -> 75.5. The
  +46 on the byte load matches the +45 write-trap premium on `88` — two
  independent measurements of the same out-of-line detour.
- **`SEAM_CHECK`.** DEAD: **0.04% of wall.** The predicate is two instructions
  and a not-taken branch and the sync it guards fires 909 times a second.

### 8d. The honest verdict

~37 of the 47 points is the interpreter doing ordinary work on the instruction
stream the guest handed it, at 55-100 cycles per instruction. The `88` slot's
corrected mean of 338 cyc decomposes as ~237 of planar store hook plus ~101 of
interpreter, and the hook figure agrees with `x86_vprof_store`'s independent
286.9 cyc once the ~50 cyc `cell`-bracket inflation is removed. **Two
instruments built on different principles agree on the same number**, which is
the reason to believe either.

**`AB` REP STOSW calls the store hook once per element.** Its 12,858 cyc mean is
~38 elements x (237 hook + ~100 interpreter) = ~12,800 — the arithmetic closes.
The destination advances linearly and the page cannot change mid-`REP`, so the
cell decision is resolvable once per `REP` rather than 38 times; that
amortisation is still on the table and is worth ~3% of wall on these numbers.

## 9. The planar store was reading four bytes to write one, and that was 12% of wall

§8 left `x86_vga_planar_store` at ~237 cyc for a single guest byte and asked what
a `PL_PLANE` store — the class documented as skipping the latch reload and the
`vga_cell()` lookup — could possibly be spending it on. The answer was in the
merge itself:

```c
memcpy(&q, p, 4);                                   /* <-- THE READ */
q = (q & ~m) | ((v & 0xFF) * 0x01010101u & m);
memcpy(p, &q, 4);
```

**The read is pure waste and always was.** Every plane the Map Mask enables
receives the same byte `v`; nothing is computed from the cell's old contents.
The merge existed only to PRESERVE the bytes the mask does not enable — and
writing just the enabled bytes preserves them too, without ever loading the
cell.

The read is not merely an extra instruction. The layout is pixel-major
(`vga_cell()` returns `base + 4*off`), a scaler writes a vertical column, so
successive stores are 80 plane offsets = **320 bytes apart and each one is its
own cache line in AXI SRAM**. The load must complete before the merged value
exists, so the core stalls on a line fill it never needed; the byte stores that
replace it post to the store buffer and the core walks away.

```c
if (m == 0xFFFFFFFFu) {                 /* all four: one aligned STR   */
    q = (v & 0xFF) * 0x01010101u; memcpy(p, &q, 4);
} else {                                /* k planes: k STRBs, no load  */
    if (mm & 1u) p[0] = v8;  if (mm & 2u) p[1] = v8;
    if (mm & 4u) p[2] = v8;  if (mm & 8u) p[3] = v8;
}
```

**Measured on hardware, same gated 19 s gameplay window, oc level 0:**

| | before | after | |
|---|---|---|---|
| `x86_vprof_store` mean | 286.9 cyc | **171.1 cyc** | −40% |
| `x86_vprof_cell` mean (differential use only) | 121.8 cyc | **33.4 cyc** | −73% |
| guest throughput | 1.383 M ips | **1.667 M ips** | **+20.5%** |
| `x86_modey_presents` | 13.47 /s | **16.3 /s** | **+21%** |
| share of wall removed | | **~12.0%** | |

An intermediate arm that took the no-load path only when the Map Mask selected
exactly ONE plane got the store to 233.5 cyc and +5% throughput — **35% of
`PL_PLANE` stores are single-plane**, so restricting the fix to that case
captured barely a third of it. Dropping the read for EVERY mask is what the
argument actually licenses, and it is what the numbers above measure.

**THE STORE LEAF (2026-11-20).** `x86_vga_planar_store()` now starts with
`planar_store_leaf()`: a `PL_PLANE` store of 1, 2 or 4 bytes in Mode Y whose
bytes all resolve into ONE region with storage of its own writes its
consecutive cells inline and calls nothing; anything else returns 0 having
touched nothing and the general body (now `noinline`, so the leaf does not
inherit its nine saved registers) runs as before. Console, WOLF3D gameplay,
alternating runs: `88` 209 -> 152 cyc, **13.0 -> 17.0 fps, 1.445 -> 1.822 M
ips**. Multi-byte stores were where most of it was. The leaf's cell arithmetic
is checked against `vga_cell()` by a diagnostic build
(`EXTRA_CFLAGS=-DX86_PLANAR_LEAF_CHECK=1`, `x86_vga_planar_leaf_bad`):
8.65 M cells in gameplay, 0 bad, and 99.99% of `PL_PLANE` bytes take the leaf.

**The oracle is `tests/test_video.py`'s Mode Y and EGA 0Dh arms**, which drive
all four write modes, set/reset, the ALU and partial bit masks through the same
64,000 pixels: both stay **64000/64000 exact**, and
`scripts/run_planar_controls.py` still catches all 6 negative controls. A fast
path claiming a combination it should not have shows up as wrong pixels.

## 10. One buffer, a slow Mode Y title: paint when it flipped (2026-12-03)

`vsync_lock = 2` (and 3) runs the panel on ONE buffer and makes the frame
loop paint the Mode Y page on every iteration (`frame_owes_paint()` returns 1
under `x86_vga_lock_early`), each paint preceded by a wait for the panel's
vblank when the slice was short (`frame_vsync()`). Doom in play iterates ~35
times a second; its picture changes on its own page flips, about twice a
second. The zones build, Doom in play on the console, 3 x 30 s: guest 35%,
card 34-39%, **SWAP 11-13%**, residual 10%, audio 3-4%, video 1.3% -- an
eighth of the wall waiting for a panel that had nothing new to show.

`slow_paint_skip()` (`src/main.c`): with one buffer, `x86_vga_lock_early` and
a Mode Y title armed, an iteration with no new flip (`x86_vga_modey_flips`
unchanged), no palette staged and the on-screen keyboard closed owes neither
the paint nor the wait -- except every `X86_SLOW_PAINT_EVERY`-th (4), which
keeps a title that draws onto its shown page without flipping from freezing.
`x86_slow_paint_skips` counts them.

| console, in play, 3 x 46 s walking | before | after |
|---|---|---|
| Doom (`vsync_lock = 2`), 153 frames | 1.17-1.20 M insns/s | 1.28-1.42 M |
| Pinball Fantasies (`vsync_lock = 3`), on the table | 70.0 fps, 1.60 M | 70.0 fps, 1.60 M, 0 skips |

Pinball Fantasies flips every frame, so the rule never fires there -- which is
the point: a title that presents every frame keeps its wait. Dark Forces:
0 blank samples of 150 with `probe.py --panel`.
Dark Forces' SPEED is not graded yet: the run after it was DARKF (1.09-1.16 M
insns/s, ~210 evictions/s) and every earlier one DARKCD (~100/s), a different
install that pages half as much.

Room: `ss_init()` moved from RAM_UC to the ONCE section (it runs once, from
`app_init_once()`), which pays for this in RAM_UC exactly.

**The two "card share" numbers agree.** `io_block_us` and the zones' DISK
zone read 34.4/34.4%, 38.4/38.4%, 39.3/39.3% over the same windows. The 27%
against 44-50% quoted the day before came from different runs and routes:
Doom's card share moves between ~26% and ~40% with where the player walks.

## 11. The guest runs until the vblank instead of the core sleeping to it (2026-12-04)

After §10 a flip still cost a wait: the paint is tear-free only from the
vblank, and `frame_vsync()` slept in the firmware's `lcd_wait_for_vblank()`
(a WFI loop) for whatever was left of the panel period. **Console, Doom E1M1
walking, 400 PC samples: 13% of them in that WFI** (found by PC sampling with
`probe.py --samples 400 --reg lr`; the firmware address was identified by its
caller and by disassembling the 256 bytes around it, read off the device).

A flipped Mode Y page is whole and stays whole while the title draws the next
one elsewhere, so its paint can wait a slice. Now, at Max speed with
`vsync_lock = 2` and one buffer: when a paint is owed and the vblank is 4 ms or
more away (LTDC `CPSR.CYPOS` against the line at which the firmware's wait last
returned), the paint is put off, the NEXT slice is cut to end about 1 ms short
of the vblank at the rate the last slice made (`paint_defer_ms`, where the
slice is set), and only that last millisecond is slept. The regulator ignores a
slice cut this way. Also, the every-4th repaint of §10 now starts only after 16
iterations with no flip (`X86_SLOW_PAINT_QUIET`): a title that flips owes
nothing between flips.

**Console, same level, three 46 s walks each:** 1.82-1.99 M -> 2.09-2.21 M
insns/s. Not with a fixed `cycles` (exact slices are owed) and not with a lock
(1, 3: the slice already ends where the lock wants). `x86_paint_defers` counts
them. **NOT yet judged by eye for tearing** -- the captures read the buffer,
not the panel. Costs one pager frame (RAM_EMU +~300 B with the flash tier's
blob replacement of the same day crossed a frame step).

**Mode 13h too, since 2026-12-24 (NOT MEASURED ON THE CONSOLE YET).** The scheme asked
for an unchained page, so Heretic and Hexen (13h, `cycles = max`, `vsync_lock = 2`)
went on sleeping to the vblank in every iteration, and a slice that ran a little past
it slept nearly a whole period. On the console that night 18 % of Heretic's PC samples
and 21 % of Hexen's fell inside the firmware, for 5 % of Doom II's, with the card at
3 to 7 % in the three. Mode 13h has one page, which the title fills in one go from a
buffer of its own: a paint that finds it half filled shows the same half whenever it
comes, so putting it off costs nothing. With new colours owed the paint is not put
off, or the old picture would wear them for a frame.

**Mode Y with TWO buffers (`vsync_lock = 0`), the same day, not measured either.** A
title that flips is painted by its own flips, into both buffers, and between them the
frame loop paints nothing: it waited for the swap of two equal pictures and queued
another, 10.4 % of the wall in Wolf3D (zones, 2026-12-21). At Max `swap_free()` now
drops both, unless the guest is halted (there the wait keeps the loop from spinning),
new colours are owed (the panel takes them with a swap) or the title has gone quiet
and the loop paints for it. Nor while RETRO-GO's nine colours are away or on their way
(docs/08): its menu gives the table back by itself, and the picture wore the theme's
until something else asked for a swap (`test_hud_retrogo.py`, 2026-12-25; the first
draft did). Mode 13h, EGA and text with two buffers wait as before.

`x86_wait_old = 1`, by probe, is both waits as they were: `demo_ab.py HERETIC ... --arm
"core=X" --arm "x86_wait_old=1"`. The tool counts the waits given to the guest
(`x86_paint_defers`, `x86_swap_frees`) and prints where in the firmware the PC was.

**The last slice missed its mark, 2026-12-28.** With the translator, PC samples on the
console still put 14 % of Heretic's wall, 18 % of Hexen's and 8 % of Doom's in the
firmware's wait. The cut was worked out from `max_slice`, not from the slice that had
really been given, so it overshot the vblank and slept nearly a whole period after all.
Now it is worked out from the slice given; a paint that arrives up to 10 lines past the
vblank is on time; and one still 4 ms early is put off again, up to four times. Console,
same scene, volume 0, new / old / new: Heretic 11.6 / 9.1 / 10.4 frames/s, Hexen
13.5 / 13.0 / 14.7, Doom 17.2 / 19.2 / 22.1 (no difference to be read there). The wait
is down to 7 %. Not judged on the panel for tearing.

### The slow-paint skip is NOT for a locked title (2026-12-04)

`slow_paint_skip()` (paint only on a flip, else every 4th iteration) keyed on
"one buffer, Mode Y", and `vsync_lock = 3` lends fb2 too. Pinball Fantasies
scrolls by display start and draws its ball on the shown page: with the view
still, three refreshes in four went unpainted, and a skipped iteration does not
wait for the vblank either -- so the lock ran free. Tier 3, Partyland with the
ball in play, owner's cfg (`cycles = 1600`, 70 Hz, lock 3): 90-92 "fps" and
2.05-2.10 M insns/s against the 70 and 1.6 M the cfg asks for. That was the
unexplained "2.1 M with cycles = 1600" of the morning, and it shipped in v0.0.9.
The quiet run of sixteen (deferred-paint commit) made it visible to the owner.
With `if (x86_vsync_lock) return 0;`: 70 fps, 1.58 M, 0 skips in 2,399 frames.
**Any paint-saving scheme must name the lock states it applies to.**

## 12. A run that meets the card ends at its next instruction (2026-12-25)

The DMA plays 60 halves a second, and `audio_pump()` fills the free one between
two runs of the guest (`AUDIO_CHUNK_DIV`, `AUDIO_CHUNK_DIV_CARD`). A page fault is
served INSIDE the run that takes it: a few of them in a row, or one that reads the
card, and the DMA can cross a whole half before the loop is back. That half plays
twice (`x86_audio_blocks_missed`): the click the owner hears in Doom now and then.

So a fault that ends with the DMA on another half than when the run began
(`x86_run_clock`, set around `x86_cpu_interp_asm()`) calls `x86_run_cut()`
(`x86_io.c`). What was left of the run goes to `x86_pit_cut_left`, the account a
port 0x40 load already uses, and the guest stops at its next instruction -- a
translated block at its end or at its next side exit. The loop fills the half and
the guest goes on.

With the pager's own code and a recording of Doom (`tests/pager/replay.py L1
--frames 140 --rule 1 --flash 1 0 --share 0.6 --runs 30 7.5 -30 -7.5`), halves
played twice a second:

| | runs of 7,500 instructions | runs of 30,000 |
|---|---|---|
| the title copied to the flash | 0.00 -> 0.00 | 0.22 -> 0.00 |
| nothing copied yet | 4.77 -> 0.00 | 16.10 -> 0.00 |

**A simulation.** On the console (tier 3, `demo_ab.py DOOM`, its `sound` line; Doom
with `cpu.jit`, core `a0774b4` against `23c813f`), halves played twice:

| | before | now |
|---|---|---|
| first launch, nothing copied: the 31 s until frame 60, nearly all of it silent | 362 | 14 |
| the same launch, frames 60 to 660 (62 s) | 10 of 3,713 | 5 of 3,700 |
| copied, frames 60 to 860 | 21 of 4,745 (79 s) | 0 of 4,307 (72 s) |

About 48 runs a second end for it (`x86_run_cuts`) and Doom goes no slower (9.64 ->
9.69 frames/s on the first launch). The light titles do not notice: Pinball
Fantasies 1.98, 1.99 M insns/s before, 1.99, 1.99 now, one half in 1,082 twice now
and then with either; Wolf3D 19.40 frames/s (19.45), none.

It cannot help one card access longer than a half (16.7 ms), nor the silence of a
copy to the flash: the last row had one of a second, not counted in it.

What may not keep the budget in a register across a page fault any more: the
translator's REP routine did, and would have written back a count of 2^32
(`x86_jit_rep_c()`: it pays each piece and reads the count again after its
faults). `bench.py --cut N` and its part `r` hold the translated code to it, and
`tests/test_paging.py` the interpreter.

## 13. The console's own clock, by title: `[cpu] overclock` (2026-12-24)

RETRO-GO runs the console at 280 MHz with the flash bus at 64, and its menu
("CPU Overclock") offers 312/104 and 340/97. It also foresees a core that asks
by itself (`porting/common.c`; Genesis and Neo Geo take level 2 unless the menu
already has one), and leaving a core resets the console, so there is nothing to
undo. `[cpu] overclock = 1` or `2` is that, for one title; the higher of the two
levels wins, and 0, the default, is the menu's.

`SystemClock_Config()` writes all three PLLs, so it undoes more than the clock:

| undone | at start-up (`overclock_start`) | after a POWER sleep (`overclock_wake`) |
|---|---|---|
| the panel's rate, back at 60 Hz | `vsync_lock` sets it later | set again |
| the sound's clock | `odroid_audio_init()` comes later | stop, init, start: the firmware's own order |
| DWT cycles per microsecond | `dwt_calibrate()` again | the same clock as before |

- The firmware wakes at ITS menu's level, which is why there is an `overclock_wake()`.
- `x86_disk_cycles_per_us` and the level belong to the session and not to a slot
  (`x86_ss_keep`). A slot saved at another clock made the pager hold the guest's
  time by the wrong microsecond -- possible since that menu exists.
- A clock change can leave the panel's reload flag stuck (`gw_lcd.c`), so
  `single_enter()` takes the firmware's wait, which gives up after 100 ms, and no
  longer a loop of its own that never would.
- The window watchdog counts a bus clock too: at level 2 every stretch without
  `wdog_refresh()` has 18% less room.

**What it is worth is NOT measured with this core.** The nearest number is tier 3,
Doom E1M1, 2026-12-10, no translator, the level set in the firmware's menu: 3.31 M
insns/s and 8.5 frames/s at stock, 3.45 and 7.9 at level 1, 3.85 and 10.6 at
level 2. With the translator more of the wall is the flash bus (21% `memcpy` of
4 KB pages), which gains 1.5x where the processor gains 1.21x. The arms:

    python3 scripts/demo_ab.py DOOM --arm "core=build/core cpu.jit=on cpu.jit_kb=96" \
        --arm "cpu.jit=on cpu.jit_kb=96 cpu.overclock=2"

## 14. The flash's clock alone: `[cpu] flash_fast` (2026-12-24)

With the translator, 21 % of Doom's wall is the copy of 4 KB pages out of the flash,
and the bus is what sets it: ~290 cycles for a 32-byte line, ~37 k for a page. The bus
runs at 64 MHz, the HSI's, unless the console is overclocked. But the PLL that makes
the processor's 280 MHz has a second output that nobody uses at stock, so the flash
can go faster with the processor as it is:

| `flash_fast` | how | the flash at | a page |
|---|---|---:|---:|
| 0 (default) | RETRO-GO's own | 64 MHz | 1 |
| 1 | PLL1's Q by 7: 560 / 7 | 80 MHz | 0.80 |
| 2 | Q by 2 as it was, and the controller's divider by 3 | 93.3 MHz | 0.69 |

**What the makers promise**, for the read RETRO-GO sends (`gw_flash.c`: Quad I/O, 6
dummy cycles in all; 10 in the "54"):

| chip | MHz | from |
|---|---:|---|
| Macronix MX25U51245G (64 MB), MX25U6432F (8 MB) | 84 | Dummy Cycle and Frequency Table, DC = 00 |
| Macronix MX25U12835F (16 MB) | 104 | the same table |
| Macronix MX25U51245G 54 (64 MB) | 133 | the same table, 10 cycles |
| Winbond W25Q512NW (64 MB) | 104 | Read Parameters, P6-P4 = 000 |
| STM32H7B0, its side (DS13196, table 88, 1.8 V) | 90 / 80 | 15 / 20 pF on the pins |

Not read: MX25U8035F and MX25U3232F (what the consoles come with), MX25U25635F,
MX66U*, W25Q128JW, IS25WP128F, S25FS512S. **So 1 is inside every promise read, and 2 is
not**: nor are RETRO-GO's own levels, 97 and 104 MHz, which people use every day. With
the divider by 3 the clock is high for a third of the period: more time for the data to
come (7.1 ns; 6.2 at 80 MHz, 4.8 at 104) and less for it to stay (3.6 ns and the chip's
own hold, where the processor asks for 5).

Those are clocks. Added up, the worst cases close at no speed: 6 ns for the chip to put
the data out (15 pF) and 2 for the processor to take it are 8, and half a period at
RETRO-GO's 64 MHz is 7.8. It works because real parts are quicker than their worst case,
and for the same reason a promise about the clock is not one about a given console.

`flash_fast_start()` (`src/main.c`) runs once, before the title: it reads 64 KB from all
over the flash at RETRO-GO's clock, changes it, reads them three times more and goes
back if one bit differs, or if the flash is too empty to tell. That is one moment, with
the console cool: it finds a chip that cannot, not one that sometimes cannot. It does
nothing with the console overclocked (the flash is fast already), nor when the card
hangs from the flash's pins (the firmware sets the controller up again at every access).
A POWER sleep undoes it, `x86_sleep_wake()` does it again; leaving the title resets the
console.

**NOT MEASURED ON THE CONSOLE**, and only the console can: gwemu has no flash timing.
Tier 2 shows the registers right, in play and after a sleep, with a guest that goes on
reading its files (`tests/test_folder_retrogo.py --flash-fast 1` and `2`). Expected in
Doom with the translator, from the profile of §13's evening: 4 % and 7 % of the wall.

**Rejected: two bits a clock (DTR).** This chip cannot: ES0478 2.6.14, "OCTOSPI DDR mode
not supported with DQS disabled", and 2.6.10, quad mode "not functional with DQS input
enabled". Neither has a workaround.

## A fast timer under `vsync_lock`: ticks in guest time (2026-12-26)

The IRQ 0 ticks a frame owes come from whole milliseconds of wall time. At 11 kHz
that gave 110 to 210 of them a frame where the PIT gives 157.8 (gwemu, `--icount 2`).
Pinball Dreams 2's `ADLIB.SDR` counts its own ticks to keep the music on the vertical
retrace, 5 early; it never settled, and either spun on 0x3DA with the game held or
missed the retrace and lost a frame.

`tick_frame_cold()` (`src/main.c`): with a paced title, `vsync_lock` and a divisor of
1065 or less (1.1 kHz up), a frame gets the ticks its own slice is worth. The wall
clock's account is kept beside it; past 16 ms of difference it is worked off a tick a
frame, past 32 ms at once. Everything else is as it was: a one-shot timer (Pinball
Fantasies) goes by the phase plan and never comes here.

Console, same keys, scroll steps a second at the table (70 is the most):

| | v0.4.0 candidate | with this |
|---|---|---|
| Pinball Dreams 2, 3600 | 50.6 (p10 37) | **68.9** (p10 61) |
| Pinball Dreams, 2600 | 63.0 (median 69) | 61.5 (median 69) |

**The ball.** What broke it before was a paint in the middle of the guest's erase and
redraw. By 64ths of a frame from the paint, on the console: Pinball Dreams 2 draws in
10-20 with and without this, Pinball Fantasies in 10-25 and 40-48. The paint is at 0.

