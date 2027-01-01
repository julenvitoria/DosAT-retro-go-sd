# Per-title state, and the verdicts that should not be re-derived

What each title does today, what stops it, and — where the answer is "never" —
the arithmetic, so nobody spends a day rediscovering it.

Measure with `scripts/probe_report.py --title <name>`, which leads with what we
did **not** answer. Judge pictures with `scripts/screenshot.py`; judge a text
screen's *shading* with `--attr`, never `--text`.

> **Read the date of an entry**: they go from 2026-11-20 on and are not in order. What was
> measured before 2026-10-14, by the port DosAT was born from, and what each title went
> through before it played: [`docs/13a`](13a_title_history.md).

## The heavy titles today (console, 2026-12-27, the version after v0.5.0)

| title | state | numbers |
|---|---|---|
| Doom, Doom II | play; save, reload and quit from RETRO-GO's menu are right; `[cpu] jit = on` with `jit_kb = 96` | Doom's `demo1` 17.8 to 19.3 frames/s, Doom II 5.9 with v0.4.0 ([`docs/12`](12_memory_tiers.md) §9m, [`docs/16`](16_translator.md) §7) |
| Dark Forces | plays, with sound and mouse; `jit = on`, `jit_kb = 96` | walking in mission 1: 4.02 M insns/s with code out of the flash, 3.76 without, 3.23 on 12-26; 4 to 5 frames/s (no two walks end in the same place, so the pictures do not compare) |
| Heretic, Hexen | play; `jit = on`, `jit_kb = 96` | `demo1`: Heretic 9.3 to 10.1 frames/s, Hexen 11.5 to 13.6 ([`docs/12`](12_memory_tiers.md) §9m) |

The way there: [`docs/13a`](13a_title_history.md).

## Titles tried in gwemu only, 2026-12-27 (one short pass each)

What follows says whether a title starts and draws. gwemu gives no speed, and nothing here
was heard or played on the console, Alone in the Dark apart.

| title | state | needs |
|---|---|---|
| Alone in the Dark (with a loader that skips the manual's question) | plays, console too: attic, fights, its own saves | a core with 29e130b: the loader makes the game's process itself (AH=55h) |
| Lode Runner | plays; it was drawn green and red on white until a mode set gave the BIOS's CGA colours back (fa628fe) | |
| Supaplex (SPFIX63) | plays, console too, menu and levels; the owner heard its Sound Blaster effects on 2026-12-31 | `SUPAPLEX.CFG` = `bkmx` for the Sound Blaster (it wants the `E2h` command and an IRQ 5 nobody claims ended, both since v0.7.1); `mouse = both`: its own pointer runs by the retrace and is too fast from the keyboard |
| Batman The Movie | plays | `4` (VGA) and then `1` (keyboard) |
| Ms. Pac PC, IBM Centipede, Carmen Sandiego | play | `1`; `1` and a skill letter; a name on the on-screen keyboard |
| 3D Pool | reaches its table menu; it has sound for the PC speaker only | `1` (EGA), `1` (normal sound) |
| Prince 2: The Duel | its opening runs (credits, story); not taken to a fight | `3`; its notes ask for a 486DX-33 |
| Grand Prix 2 | menus, grid and start are right, and the field drives off; about 25 s of race later the run stopped advancing (the copy's own notes say a check is left at the race). At 1.3 M instructions a picture and more it would give two or three a second at best, and that IS its lowest detail: the copy starts at 320x200 with every texture, the sky and the trackside objects off (its Graphics Detail Level page, 2026-12-28): NOT FOLLOWED UP | `vga_pages = 3`, `jit = on` |
| Turbo Out Run | plays: it read E0 from the keyboard for ever inside its own interrupt (3b7ab11), and a byte divide by zero returned to the wrong place (c6c5f68) | `vga_pages = 3` |
| Digger (1983) | plays, drawn right | `cycles = 300` |
| Car and Driver | plays: title, menus and road; registers a plain VGA has not were read back, and it took us for another card (13971d6) | `vga_pages = 3` |
| Mille Miglia (MIDI3DRV, then MM1) | plays: it waited for a mouse | `[gamepad] mouse = on` with the four directions named, or the pad stays the mouse while driving; `cycles = 1500`: it moves once per picture drawn (~22 a second, console 2026-12-28). `examples/cfg/MILLE MIGLIA.cfg` |
| Silpheed | plays; its AdLib driver has no MZ header and AX=4B03h refused it, so there was no music (2026-12-28, found by `scripts/dosbox_trace.py`; not heard yet) | none |
| Red Baron | the title screen was cut: it draws in all of video memory. Found out and restarted by itself (gwemu, 2026-12-28) | none: learnt |
| Pirates! Gold | NEVER: its DOS extender turns 386 paging on | |
| Aces Over Europe | flies its missions: a block of expanded memory could not grow with another one behind it ("DAMAGE 430"), and it asks for more than 16 at once ("BSTREAM 134") (ca1be05, f2b3091). **Console: 3.2 pictures a second, not playable yet.** 55% of the time is card reads: it uses ~165 pages in flight and gets 135 (the flat card takes the second panel buffer, so `vsync_lock = 2` lends nothing), 530 faults per million instructions, 80% of them conventional memory, most of them reads. The flash tier serves XMS only: serving the pagefile's slots too is the lead | `vga_pages = 3` |

## Console pass — 2026-11-20/21, played on the device, core `66ac6f5`

Each title was launched and played on the console with
`scripts/console_play.py` and judged from captures of the real panel; "owner"
means the owner played it himself.

| title | reached | state |
|---|---|---|
| WOLF3D | gameplay, shooting | ~18 fps; fewer SD stalls (docs/12 §9a); owner: better |
| Commander Keen 4 | Border Village, walking left | plays; the level comes up whole and scrolls with no black blocks since the policy stopped shrinking the card at every load (docs/12 §9c) |
| Another World | intro, start of the game | **now plays** (docs/08 §6b). Its music is Sound Blaster DIRECT DAC (cmd 10h from the IRQ 0 handler, ~4,800 samples a second) and came out with the pitch wandering: the renderer played each audio window at that window's arrival rate. Resampled at a steady rate since 2026-11-21 (`sb_dac_render`, x86_io.c); the owner's verdict on the sound is pending |
| Epic Pinball | Excalibur, three balls, scoring | fine, no lost stores |
| Pinball Dreams 2 | table | **not host-bound**: 59 fps and no instruction deficit when barely probed; the judder is the game's own pacing at `cycles = 1800`, and more cycles feed ADLIB.SDR (2100: 15.1 K IRQ 0/s against 11.0 K) |
| Prince of Persia | first level, moving | fine |
| Formula One Grand Prix | menus, Monza, a race driven (gwemu only, 2026-12-26) | the race reads its keys only through INT 15h `AH=4Fh`, asked by INT 09h since 2026-12-26: before, no key did anything on the track. With the track's texture on it runs at ~60 % of its speed, without it at 100 % (15 frames/s): T in the race, or byte 3FEh of `GP/f1prefs.dat` (80h on, 0 off; the last 4 bytes are its checksums). Keys: `examples/cfg/F1 GRAND PRIX.cfg` |
| Monkey Island (VGA), Dune 2 | intro / menu | fine |
| Monkey Island (EGA), Loom, Rick Dangerous | owner | fine |
| Ironman | "Are you using a joystick (Y/N)" | plays (owner); the launch sequence needs N, then 3 for AdLib |
| Doom | its demo, in < 4 min | ~0.2 fps, ~80 faults a second: RAM-bound (docs/12 §9b) |
| Dark Forces | past "Mouse driver not installed, press any key", into the intro | intro picture striped (its .cfg has no `vga_pages`); loads 67% faster than before |
| Pinball Fantasies | intro, menu, Partyland | **FIXED 2026-11-21**, two causes, neither memory: the logos need the flat card (`vga_pages = 3`, `examples/cfg/PINFANT.cfg`), and the title and the table menu are in mode 12h, which was refused -- now a mode ([`docs/08`](08_vga_mode13h.md), "Mode 12h"). Console: logos, title, menu and the Partyland table drawn right. **PLAYABLE (2026-11-24), with `[cpu] cycles = 2200`: 32 launches in a row reached the table on the console, 8 of them at `vga_hz = 60`, which had failed 8 in 8.** What was fixed, in order: the title ignored START for a minute (12h paint cost, 34 -> 55 fps); the 350-row table showed only its top 220 rows (now squashed, score board readable); the plunger is Down ARROW and the game takes it only as `E0 50` (`X86_PAD_EXT`); and the launches that derailed. WHY `cycles`: at Max the vertical retrace runs on the real-time clock and hsync / mode 0 on the nominal one, so the raster calibration counts 88 lines a frame instead of ~447 and files the event that starts a game past the end marker; paced, the clocks agree. THE DERAILMENT: the driver watches for its raster IRQ 0 and, when the retrace has come and INT 08h has not run, its main loop issues `int 8` itself (driver:02D7; ~600 instructions of margin). Our real IRQ 0 for the same event, armed and a little late, was taken inside that hand-called handler the moment it re-enabled interrupts: the handler ran twice for one event (event pointer sampled at entry: 6F09, 6F09, 6F1B on every dead launch), the pointer left the table and the next interrupt called a null handler. Fix: an EOI that finds no level in service, with channel 0 a one-shot, means the handler was called by hand -- the pending IRQ 0 is withdrawn and none is delivered until the next load (`x86_oneshot_block`). Tried on the way and NOT kept, each measured: a 48-instruction floor on a mode 0 load (1/6 -> 12/16, by accident of timing; 12/12 without it once the cause was fixed), refusing a second IRQ 0 per load, IRQ 0 outranking a pending IRQ 1/5 in the slot (4/8), `cycles = 1200` (derails on the table), `vga_hz = 60` alone (0/8), `retrace_skip`, `vsync_lock`. THREE MORE, found by the owner playing it (2026-11-24, same day): (1) IT RAN AT 43% SPEED -- 1.07 M insns/s for `cycles` 2500 and 60 IRQ 0 a second where the game needs 140: the frame loop charged a whole planned run when a channel 0 load had cut it short (`src/main.c`, 'WHAT RAN, NOT WHAT WAS PLANNED'), and this game loads from its INT 08h on every tick. Logos 15 s each -> 6 s, as on a PC (owner's recording). (2) A key during the logos takes a path that never asks the BIOS for 12h: the game goes 13h -> 03h -> 12h -> 13h at start-up (12h was REFUSED from text mode because the flat card is only claimed in a 256-colour mode) and later builds 640x480x16 by register; the menu came out as dots on black. `x86_vga_planar16()` now reads the mode off Graphics Mode bit 6 AND Attribute Mode bit 6. (3) After that menu the table program's `mode 13h` was 'already up' and adopted nothing: the card stayed planar at 640 and the table was black. A 256-colour mode is now set again in full. Console: 14 launches in 14 by the owner's two routes (intro left to run; UP pressed in the logos). Known: the 640x480 title/hi-score screens drop the panel to ~30 fps for a few seconds now that the game runs at full speed. Not verified: the other three tables, a long game, sound by ear. BALL STUTTER (owner, 2026-11-25): at 2500 kips the console is short of host time with a ball in play (43-53 fps, port reads 75-89 K/s in the dips against 26-39). The exact `cycles = 1600` (`vsync_lock = 2`) holds 58-60 with the same 140 IRQ 0 a second; the real lock (`1`) is far worse (28-45). Known: at 1800 two launches in ~18 hung in the table menu (cs:ip 0003:3EAB, a derailment), none in 11 at 1600 and 8 at 2500. THE MENU COLOURS: it moves Colour Select (attribute 14h) at the retrace and at line 231, every frame; `x86_vga_cs_split()`. The "WARNING: Protected mode..." text on a dead screen is stale text RAM |
| Pinball Illusions | intro, credits, table menu, Law 'n Justice, a game | **Console, 2026-12-28, `cycles = 2000`, flippers in play: 70.2 pictures a second, 2 late of 1,449, but the ball misses a step in 48 of 304 moving pictures (16%; DOSBox-X 0 of 535).** The game skips it, it is not shown late: its work does not fit in the picture. 2600 and 3000 miss 12% and 9% and lose the even pace (66 and 60 a second). The translator takes none of it (16-bit segmented code). **70 pictures a second with the ball in play (console, 2026-12-27, twice)** with `vsync_lock = 1`, credits and menu whole; `3` gave 54. **PLAYABLE 2026-12-13** (folder core, console): intro, credits and table menu as on DOSBox-X; Law 'n Justice played with a ball, a combo and a game over, 44-47 fps and 1.6-1.7 M insns/s with the ball in play (62 fps in the attract mode; 500-600 evictions per 41 s -- the pager is short of frames). Its extender (pMAX) moves the 8259 to INT 80h. THE BLACK SCREEN AFTER THE INTRO: the IRQ 0 handler sends its EOI first; with channel 0 a one-shot an EOI that found nothing in service set `x86_oneshot_block`, and this game never loads channel 0 again until its handler has run -- its main loop waits for the counter that handler advances, and the clock stopped for good. A real one-shot still fires once, so the block is now BOUNDED: 4 frames with no load and the tick goes in (`ONESHOT_BLOCK_FRAMES`, `x86_oneshot_forced`; Pinball Fantasies 69.4-69.9 fps with the bound never taken). The PLUNGER is ENTER (a held E0 50 / Ctrl / Space do nothing; its own arrows move a debug camera). Not verified: the other three tables, sound by ear. **SPEED (2026-12-27, console): the table ran at about two thirds** -- ~105 timer ticks a second for 140 -- with 21% of the samples in the game's own wait for the retrace, which `retrace_skip` only takes with a fixed `cycles`. `cycles = 2000` + `retrace_skip = 1`: 144 ticks a second with a ball in play. |
| Jazz Jackrabbit | menu, the first level | **2026-12-27, console**: 17.6% of the samples in its wait for the retrace. `cycles = 2500` + `retrace_skip = 1`: 28.9 -> 46.7 flips a second walking the first level (15 s and 86 s of play, not the same steps). The version after v0.5.0 (340ad9a, d378c2b, 21ffcb0, b0e2bc5), the same 40 s of keys: 27 -> 31.7 at 2500, **39.7 to 42.5 at `cycles = 4500`**, the worst second 17 -> 26 to 31. |

## Wolfenstein 3-D — plays; its two old drawing defects are gone

**2026-12-31, v0.7.1**: on the console, in the first level, the weapon, the walls and
the status bar are whole, and under gwemu the six episode pictures are drawn right.
The noise in those pictures, the half-drawn frames and the broken weapon were measured
before 2026-10-14: [`docs/13a`](13a_title_history.md).

## Commander Keen 4 — plays, with music

**2026-12-31, v0.7.2 under gwemu**: the title and the menus write 264 OPL registers and
no note; the first note comes with the world map, and 20 s later there are 249
(`x86_opl_keyons`), the tick at 560 Hz. "No music" was measured on the title screen
and never got to the map. **DOSBox-X does the same with the same keys**: 44 s of silence,
and music from the map on. The owner hears it on the console. The opening loses no pixel
(`x86_vga_planar_lost` 0, `x86_vga_ega_refused` 0). The resets and the short card of
before 2026-10-14: [`docs/13a`](13a_title_history.md).

## Four 1983-88 CGA titles, and three things the BIOS did not do (2026-12-04)

Goody, Livingstone Supongo, La Abadia del Crimen (Opera Soft) and Big Top
(1983), from the owner's `.dsk`s; cfgs in `examples/cfg/`. Goody ran as it
was. The other three each stopped on a different piece of the BIOS:

- **INT 08h did not make the `INT 1Ch` call.** Livingstone counts frames in a
  1Ch hook (`cmp byte [7FB2],3 / jb $-5`) and sat on its first screen.
  `hle_user_tick()` (`x86_hle.c`) now pushes the frame and enters the vector
  when it is not our bare IRET; real mode only.
- **The lock bits at 0040:0017 were ignored and overwritten.** Big Top writes
  60h there and accepts only AL='4' with AH=4Bh (keypad with Num Lock): every
  move was "WRONG KEY". `x86_bios_kbd_irq()` now reads Num/Caps Lock from the
  BDA (Shift inverts), keeps them when a modifier changes, and does not give a
  digit to an E0 (grey) key.
- **INT 16h AH=01h left IF as the caller had it.** The Abadia's loader starts
  with CLI and polls AH=01h for F1/F2; the real handler STIs first. Peek now
  sets IF for the stub's IRET, as the wait already did.

Console: all four reach play and take input (captures in build/run/nuevos4).
Big Top needs a fixed `cycles` (400). Alley Cat, Prince, Keen 4, Monkey VGA,
Duke Nukem 1/2 and Lemmings start as before. Tests 30/30.

## Pinball Fantasies Deluxe — the intermittent halt was a one-shot landing in its own reload (2026-12-14)

`PINBALLD` (cd `\21STCENT`, `pfd`) froze now and then after a stall: the
picture stopped, or the next key did nothing. Caught on the console with
`watch_memory.py` (`dos_exec_depth`, the guest stack) and a ring of the last
tick arms, under 300 ms CPU halts every 2 s to stand in for slow SD writes.

- The sound driver (a TSR; INT 08h is its code segment, its data that + 1F0h)
  runs a table of timer events. Its INT 08h reads the event pointer `[6F63]`,
  reloads PIT channel 0 in **mode 0** with a count that subtracts how late it
  is, and only then advances the pointer by 9 and wraps it at the table end.
- Its INT 66h AL=08h poll issues `int 8` **by hand** when the IRQ is late
  (driver 02D7). After a stall the count it reloads is tiny, and our one-shot
  landed a few instructions later -- inside that same handler, between the
  reload and the advance. Both passes moved the pointer, the wrap test never
  saw the end, and the next event was a `call far 0000:0000`: the vector table
  ran as code, ending `PINBALL.EXE` through a PSP's `INT 20h` (pfd then starts
  it again over a stale INT 9) or on an unimplemented opcode.
- A real PIT fires that short count within a microsecond, a few instructions;
  the guest here runs far slower against the PIT, so the gap is wide. Fix:
  `ONESHOT_MIN_INSNS` (64) -- the first tick after a mode 0 load never comes
  sooner (`src/main.c`, the mid-frame re-plan).
- The stack that looked overflowed (chained `pusha` frames, SP odd) was the
  vector table's own bytes run as code, not nesting. A first draft that held
  real-mode ticks while a handler ran was measured, did not fix it, and was
  dropped.
- Menu -> table is NORMAL: the menu `PINBALL.EXE` exits with 4C00h and pfd
  starts it again for the table, reloading the driver.
- Measured (stress harness above, a table plus flippers each run): without
  the floor 1 failure in 14 here (and about 1 in 6 in earlier runs of the same
  kind); with it 0 in 45. Pinball Fantasies, Pinball Dreams 1 and 2 and
  Wolfenstein 3D measure the same in play with and without it. With the floor
  the events arrive as hardware ticks (~9,400 a run, the driver's 140/s)
  instead of half of them through the driver's hand-made `int 8`.

## Pinball Fantasies — START while it loads ended in "Table1.Prg not loaded!" (2026-12-29)

One START a second while the intro loads: about one launch in three ended at the
DOS prompt with that message, or stayed on the first logo, in v0.6.0 too. DOSBox-X
takes 110 ENTERs and goes on. The message is only the last link: the intro had
ended through `INT 20h` in the vector table without unloading its sound driver,
and the table does not fit beside it. A ring of every channel 0 load, EOI, key and
IRQ 0, frozen when the driver's event pointer left its table, gave the chain:

1. A key was in the one-deep interrupt slot when the driver's mode 0 count ran
   out. `arm_tick_irq()` refused the IRQ 0, and the frame plan forgot it.
2. The next count is loaded by the INT 08h that never came, so nothing loaded
   one again. (The driver's hand-made `int 8` needs its main loop polling; the
   intro was reading files.)
3. After 120 frames with no load phase mode lapsed, and the mode 0 count was
   taken for a periodic one: up to six IRQ 0s a frame. The driver's first event
   waits for the retrace with interrupts on, so they nested there, and when the
   retrace came each one advanced the pointer: past the two-entry table, and a
   far call to 0000:0000.

Fix (`src/main.c`, `ONESHOT_RETRY`): a one-shot is never dropped and never
repeated. Refused, it stays owed and is offered again 64 instructions later, then
128, up to 1,024; undelivered at the end of the frame, it goes to the next one;
and phase mode does not lapse in mode 0. A first draft that only offered it again,
every 64 instructions, still failed: 400 offers with the key held in the slot (IF
off) reached the bound on a keyboard interrupt "in service", which cleared the bit
under the waiting key; its EOI then found nothing in service and passed for an
INT 08h called by hand, which withdraws the one-shot. So a key still in the slot
no longer counts towards that bound (`x86_kbd_raise_irq()`).
`tests/test_oneshot_retrogo.py` is the chain with keys typed into it.

## The folder core's title sweep, and the 12-12 batch on it (2026-12-14)

Console, folder core at c752134, every `.dos` on the card launched and
captured after 30-40 s (`console_play.py sweep`): the 33 titles of the card
all boot to their usual screen, none halted, no seam refusal, no I/O error.
The batch converted from `.dsk` with `dsk2dir.py`:

- **Master of Orion** stopped with "requires at least 120,000 bytes of hard
  drive space": INT 21h AH=36h on the folder core's card-sized volume made
  AX*BX*CX pass 2^31. Clamped at 2 GB like real DOS (c752134); reaches the
  intro (`ems_version = 40`).
- **Blake Stone**: the demo plays. **Curse of Enchantia**: title screen.
  **Aces Over Europe**: the intro over clouds (`vga_pages = 3`).
  **California Games**: the EGA option (6) now draws the main menu and the
  name entry, no stripes (`conv_kb = 600`). **4D Boxing**: the boxer select.
- 4D Boxing counts **two seam refusals** (reason 3, a fixed mapping): word
  stores at 0xAFFFC/0xAFFFE in mode 13h whose top bytes belong at 0xB0000.
  They are harmless: the aperture is in DTCM at 0x20009FE0, allocated 32 B
  over for alignment, and the spill lands in that pad (`core_dtcm_next` =
  0x20019FF8), while 0xB0000 is not displayed in mode 13h.
- **Gabriel Knight** stops at boot now and then with SCI's "Fatal: Not an
  object: $6eb / Script 64908/$4b" -- 1 in 20 launches on c15, and seen on
  c10 too, before the one-shot floor: not new. It boots through ~90,000
  pager evictions in its first 50 s; unexplained. Since 2026-12-23 the pager
  does not evict the page being run (d7d733d, `x86_pg_code_veto`), and that
  works here: 32 to 47 refusals in the first 50 s. v0.7.2, 2026-12-31: 4
  launches of 4 reach the menu on the console, 2 of 2 under gwemu. At 1 in 20
  that proves nothing yet: count launches before calling it fixed.
- **Gabriel Knight's other stop is fixed (2026-12-24)**: HLT and a still
  picture, one start in five under gwemu, when the mouse moved while the program
  was inside a DOS/4GW interrupt. The stub that calls a protected-mode INT 33h
  handler read the pointer to it through DS, which is SS by then and has a base
  there: junk, #GP. It is read through CS now (`mouse_pm_enter()`, `x86_hle.c`;
  `tests/test_pmode.py` has the case). Console, the pointer moving from the start
  to the game's menu: v0.3.9 stopped in one start of two, the fix in none of
  seven (v0.3.10: `demo_ab.py "GABRIEL KNIGHT" --wiggle`).
- **Dark Forces' arrival health under a held probe is the probe's**: 35 (v0.3.8)
  and 37 (v0.3.10) with a look every 3 s all through the load, 83 to 100 without
  one. Do not read a regression in it.

## Monkey Island (EGA) — "R6003 integer divide by 0" at the start was our first tick, come too late (2026-12-17)

`MONKEY` ended 1-3 launches in 12 with a frozen title or text screen, only when
pagefile writes went out as one 4 KB command (docs/12 §9g). The panel of a
frozen launch read "run-time error R6003 - integer divide by 0".

- Its AdLib start (0FE7:2E56) loads PIT channel 0 with 09D9h (473 Hz), counts
  passes of a 3-instruction loop for ONE tick and divides the count by 12 with
  `DIV BL`. The quotient has to fit a byte: 3,072 passes, 9,216 instructions in
  2.1 ms, 4.36 M insns/s, and past that the C run-time prints R6003 and exits
  with 255. The game's own margin is thin: at 21 clocks a pass a 386DX-25 counts
  about 2,500 and a DX-33 with no wait states would already be over.
- At Max speed the mid-frame re-plan spaces the new ticks by `slice /
  plan_ms`: THIS frame's budget over the LAST frame's milliseconds. After a
  short frame (9-11 ms) that reads 4.5-5.5 M insns/s. The guest is not that
  fast -- only its first tick after the reload was that far away.
- The count is at linear 0x1945B. Without the fix it ranged 363-3,898 over 14
  launches, two of them past the limit. 1 KB writes had made the frame before
  it long, which is all they did.
- **Fix** (`src/main.c`, `TICK_CAL_*`): for the first three frames after a
  channel 0 load that follows half a second without one, and only at Max, the
  plan's rate is capped at 3,300 kips. `x86_tick_cal_capped` counts the plans it
  changed. A title that reloads the count all the time gets one such window, at
  its first load.
- Console, the fix with 4 KB writes on: 46 launches, 0 failures, no count above
  2,314; the cap acted in 11 of them. Loom and Indiana Jones load the same 09D9h
  at their start and the cap acts there too; neither had been seen to fail.

## The Legend of Kyrandia: Hand of Fate — closed at the start of a game (2027-01-01)

"Lib error 1", "Lib error 3" or a black screen after "Start a new game". The
game's own heap check was right: one 4 KB page of its conventional memory held
another page's shapes. It maps an expanded-memory page in two windows, and
closing one let go of the page's frame while the other still pointed at it
([`12`](12_memory_tiers.md) 9i). Fixed in v0.7.2. Console: into Zanthia's
laboratory 3 launches of 3 with v0.7.2, closed 2 of 2 with v0.7.1. gwemu: 8 of
8, against 9 failures of 11 from v0.7.1 on and 1 of 6 from v0.5.1 to v0.7.0.

## The card of games against DOSBox-X, call by call (2027-01-01)

`scripts/dosbox_trace.py` on the 118 titles of the owner's card, 40 s each with the
same buttons, v0.8.0 under gwemu. 113 gave a comparison (Indy 4 CD, Monkey 2 Talkie
and PINBALLD do not run in the tool, Pinball Illusions and Terminator 2 do not run
under it in DOSBox-X). What was answered differently is almost all the machine: other
pointers, two mouse buttons and not three, an 8-line font, more free memory. Two were ours:

- **A device's handle was 00F3h.** DOS gives the lowest free number, and a C library
  keeps a table of twenty indexed by it. `HOF.EXE` of Kyrandia 2 does
  `mov [bx+4A1Ch], ax` with BX twice the handle: two bytes of its data, 486 past the
  start of that table, were overwritten each time it looked for the EMS driver (eight
  times in 40 s), and its `close()` refused the number. Nobody saw it do harm. Nine titles
  of the card open `EMMXXXX0`. The handle is now the lowest free one, and a program
  that ends gives back the ones it left open. Kyrandia 2's run matches DOSBox-X's for
  1,604 calls; it parted at the 20th.
- **IOCTL 4408h said that D: to Z: exist.** Now error 0Fh, unless the CD is there.
  Wing Commander asks for every letter.

Ugh, Scorched Earth, Red Baron and Xenon 2 stop at once with the logger in front and
run without it: packed programs loaded low, the logger's doing.

## Console pass, the core of v0.8.1 (2027-01-02)

One run each, stock clock, 10 s playing, seen in the captures; v0.8.0 in the same turn
unless it says so.

| Title | v0.8.1 | v0.8.0 |
|---|---:|---:|
| Pinball Fantasies, table 1, ball in play | 701 pictures | 702 |
| Doom, E1M1, standing | 128.2 M instructions | 129.4 M |
| Wolfenstein 3D, standing | 681 pictures | 680 or so (v0.8.0's own turn) |
| Wolfenstein 3D, longest time between refreshes, saving a game | 78 ms | 124 ms (2027-01-01) |
| the same, loading it | 46 ms | 63-64 ms (2027-01-01) |
| Duke Nukem 2 | playing at 60 s, 54 pictures/s | about 26 s later (2027-01-01) |

No audio block missed while playing in any of them.

## Console pass, the core of v0.8.0 (2027-01-01)

One launch each, volume 1; what was seen, not a full play:

- **The Incredible Machine**: a draft of v0.8 left it black for good. It reads port 3C0h, turns the
  screen off to load the 16 colours and writes back what it read, and our answer lacked bit 5.
- **Kyrandia 2**: out of the laboratory and into the second screen, 60 pictures/s.
  **The Legend of Kyrandia**: to the first scene, 60 pictures/s.
- **Duke Nukem 2**: "Get Ready" stayed about 22 s (35 under gwemu), then 55 pictures/s in the first level.
  It asks for the same files over and over -- 1,332 lookups, 1,282 of them repeated -- and each one walked
  the card. With the folder remembering its last lookups (`x86_hostfs.c`; console, 2027-01-01, the same
  keys on both cores) the first level is there about 26 s sooner, and the load loses 1 audio block
  instead of 32. **Dune II**, 2,442 lookups, ends its introduction's load at second 13 instead of 19-20.
  Wolfenstein saves, survives a reset and loads; the longest stretch between two watchdog refreshes while
  it loads a game is 50-52 ms, against 63-64 in v0.8.0.
- **Gabriel Knight**: 2 launches of 2. **Dune II**, **Jazz Jackrabbit**, **Heretic**, **Pinball
  Illusions**: into the game, no sound block missed while playing.
- **DOS Rally**: black for a minute, then its title, drawn very slowly: too much for us, as before.
- **Simon the Sorcerer 2**: stops at the question out of its manual.
- **History Line**: stray horizontal lines on the Blue Byte logo and a main menu without its flags and
  frame. Its pages are 16,384 offsets apart and it draws before its first flip, while the core still
  assumes 16,640; only 256 bytes fall outside the fitted memory, so nothing is learnt. With
  `[video] vga_pages = 3` every screen up to the first map is the one DOSBox-X shows (gwemu,
  2027-01-01) and on the console, where the first map went from 585 to 641 pictures in 10 s.
  Settings: `examples/cfg/HISTORY LINE.cfg`.

## The Legend of Kyrandia — a black band across the intro (2026-12-17)

The owner asked whether the horizontal black band at the start was normal. It
was not: the island was painted above the sky, with the band between them. The
intro sets the CRTC's display start and split screen in chained mode 13h and the
blit ignored both there (docs/08 §2). With the fix, console captures of the
Westwood logo, the title with its copyright line and the island scene are pixel
for pixel the picture DOSBox-X holds for the same files (72-75 % of it before);
a frame of the pan down matches at 98.5 %, with the waves animating. DOSBox-X
shows the same registers: start 1950h and Line Compare E0h on the logo, then
start row and split row moving together (they add up to 193). Only the intro was
looked at.

38 other titles were launched with the fix and looked at once, 38 s in:
`x86_vga13_pans` stayed 0 in all of them, so none of those screens uses the
new path.

## UGH, Prehistorik 2 — seen in the same sweep (2026-12-17)

- **UGH** plays. The title and the menus came out in pieces: it is unchained with a 96-byte row and pages past 5A00h: `[video]
  vga_pages = 3` in its .dos file and everything is whole, 58 fps on the console.
  Buttons: `b = kp0` (player 1's action, and it passes the screens), `a = up`,
  `start = f1`; F2-F5 of its menu are on the on-screen keyboard.
- **Prehistorik 2**, the owner's videos. The "MODE" screen showed its top half
  only, figures of one screen stood beside the next, a row of coloured dots
  stayed under the level's score bar: docs/08, "Mode 0Dh: the window".
- **Prehistorik 2**, level 1 with large black holes when the titles are skipped
  with the button (gwemu; never seen on the console). The level fills the 64 KB
  of every plane and the card was 36,864 offsets: docs/12 §9h.
- **Prehistorik 2**'s first screen, the presentation of the group that cracked
  this copy, was rows of odd characters: docs/08, "Text in the program's own
  characters".
- **Prehistorik 2** halted in level 1 the first time an enemy touched the player
  (`exit_reason` 4 at 0000:0093, SS=0087), with r9 too, so it is an old fault. It
  is a trap of the title's own for a debugger: it writes a byte through INT 3's
  vector, which points into the BIOS ROM, and adds what changed to its code.
  Our ROM took the store (docs/12, "F0000-FFFFF reads and takes no store").
  Found with `X86_TRACE_LOWEIP` and then `X86_TRACE_MEMEQ` on the byte that had
  changed. Console with the fix: two hits, two hearts, and it plays on. The
  player blinks as a black shape for a few seconds after a hit; that is the
  title's own, DOSBox-X's level 1 shows the same.
