# Status

Last truth-pass 2026-12-31; v0.7.2 and v0.8.0 published 2027-01-01, v0.8.1 ready. Running: [`TOOLING.md`](TOOLING.md). Roadmap: [`PLAN.md`](PLAN.md). Design: [`docs/`](docs/).

**Whose numbers.** DosAT was born on 2026-10-14 from [slash-proc/tinyemu](https://github.com/slash-proc/tinyemu), by Doug Danat: what is dated before that day is his, and is not measured again unless it says so.

**This file is state, not history.** Under 100 lines — a status doc nobody reads is where numbers go stale. How each number was taken lives in `docs/`; what was tried and rejected, in the project's rules.

## What there is

- **One core, for folders**: `/roms/dos/<T>.dos` is a title's configuration, `/dos/<T>/` its `C:` ([`README.md`](README.md)). The last core for `.dsk` images is v0.2.2. Rare DOS and BIOS functions are modules (`/cores/dosat/`) that fit one build only.
- **What it emulates**: a 386 in real mode and in protected mode at one privilege level (DOS/4GW and pMAX run entirely at CPL 0; V86 for one title's set-up program), an x87 in 64-bit doubles; CGA, EGA, VGA with Mode Y and 12h; PC speaker, AdLib, Sound Blaster with ADPCM; XMS, EMS, a mouse, CD images. No paging and no per-access segment limit: refused, not approximated ([`docs/14`](docs/14_protected_mode.md)).
- **What plays**: title by title in [`docs/13`](docs/13_title_status.md). On the console: Doom, Doom II, Dark Forces, Heretic, Hexen, Wolfenstein 3D, Monkey Island, Loom, Lemmings, the pinballs.
- **New in v0.4.0**:
  - a translator of 32-bit flat code to Thumb-2, `[cpu] jit`, off by default: for Doom and Doom II ([`docs/16`](docs/16_translator.md));
  - a pager that weighs a page's age against what it costs to bring back, and 12 more guest frames out of a block nobody used any more ([`docs/12`](docs/12_memory_tiers.md) §9j, §9k);
  - RETRO-GO's bars and menu leave a 256-colour picture alone ([`docs/08`](docs/08_vga_mode13h.md) §1);
  - a run that meets the card ends at its next instruction, so that the sound is refilled in time ([`docs/09`](docs/09_frame_pacing_and_clocks.md) §12).
- **New in v0.6.0**: Doom's engine draws its loops written out and no longer sleeps a refresh away with one buffer; DOS answers more like DOSBox-X (`tests/compare/`, `scripts/dosbox_trace.py`); a title that needs all of video memory is found out, told and started again by itself (`vga_pages`, [`docs/cfg.en.md`](docs/cfg.en.md)).
- **New in v0.6.1**: the 386's instructions, the x87 and protected mode answer as DOSBox-X does in 2,544 cases of `dosbox_compare.py`, or the difference is written down ([`docs/auditoria-dosbox.md`](docs/auditoria-dosbox.md)); a fault in protected mode goes to the program's handler; a title that stops because it needs SVGA, VCPI or paging says so on the screen; a one-shot timer interrupt is never lost, which is what START did to Pinball Fantasies while it loaded ([`docs/13`](docs/13_title_status.md)). Dark Forces against v0.6.0 on the console, 2026-12-29: walking the start corridor 4.28 frames/s against 4.08 (8 stretches each), turning 6.20 against 6.09, load 27 s in both.
- **New in v0.7**: keyboard, clocks, sound card, picture and DOS memory compared with DOSBox-X; the Sound Blaster of Creative's own driver (Supaplex); `mouse = both`, the D-pad as arrows and pointer at once ([`docs/controles.en.md`](docs/controles.en.md)). **v0.7.2**: long BIOS waits, port 61h and the AdLib's timers run in real time; the retrace bit is up for a VGA's 64 us and 480-line modes are 60 pictures a second; the key `break` for a button (Goody's way back to its menu). Kyrandia 2 no longer closes at the start of a game: an EMS page shown in two windows lost its pin when one closed ([`docs/12`](docs/12_memory_tiers.md) 9i; console, 2027-01-01: into the game 3 of 3, v0.7.1 closed 2 of 2). Same speed as v0.7.1 on the console, 2026-12-31: Epic Pinball 66 pictures/s, Pinball Dreams 2 and Pinball Fantasies 70, Supaplex 60, F1 59.
- **New in v0.8** (2027-01-01): `[gamepad] joystick = on`, the D-pad as a stick in port 201h, its axes counted in reads and not in time ([`docs/cfg.en.md`](docs/cfg.en.md)); the Sound Blaster mixer's volumes are heard, 100 % at the card's own default ([`docs/03`](docs/03_devices_and_hle.md)); a screen the guest turns off is black, and port 3C0h says whether it is on. Console against v0.7.2, one run each: Wolfenstein 3D 680 and 681 pictures in 10 s (679 with the stick), Epic Pinball 658 and 662, Doom 139.6 and 137.3 M instructions. **v0.8.1**: a title that looks for the same files again and again loads sooner (Duke Nukem 2 by 26 s); a device opens with a low handle, as in DOS ([`docs/13`](docs/13_title_status.md)).

## Verification state

| Tier | State |
|---|---|
| 1 and 2: gwemu, alone and with RETRO-GO | `python3 scripts/run_tests.py`: **45 of 45** on 2027-01-01, in about 20 minutes. "The core never ran", or a menu that does not open, can be a PC that gives gwemu too little time: [`docs/04`](docs/04_retro_go_and_gwemu.md) §2 |
| 3: the console | the numbers below, stock clock. The official RETRO-GO 2.0.0 is on it since 2026-12-25; what is dated before was taken with the firmware of 2026-12-22 |

gwemu does not model timing: a speed without the console is not a measurement. It has to read TIME on PC5 (`GwemuTarget` refuses one that holds it low; never change either project's pin mapping).

## Speed, on the console (2026-12-24 and 25)

Playing, first level, v0.5.0 -> v0.6.0, frames/s (2026-12-29; still, walking, turning; a first run is slower: compare at `x86_ft_captures` 0). Doom 17.5 -> 22, 26.3 -> 31, 22.5 -> 26; Heretic 6.6 -> 9.8, 4.5 -> 6.8, 4.1 -> 5.4; Hexen 3.2 -> 4.5, 2.9 -> 4.3, 2.9 -> 3.2. Jazz (its cfg; still, running): 51 -> 63, 29 -> 35. The published core, 00de474b2444.

| | before | v0.4.0 |
|---|---|---|
| Doom, `demo3`, pictures 60-460, frames/s | 6.67, translator off | 13.7 to 15.6, `jit_kb = 96` |
| Doom, nearly the whole demo | 5.93, off | 8.8 to 9.1 |
| Doom II, `demo1`, 60-400 | 4.21, off | 5.89 |
| Dark Forces, mission 1: first load, walking (translator off) | 111 s, 2.37 frames/s in v0.3.10 | 84 s, 2.77 |
| Wolfenstein 3D | 19.43 frames/s in v0.3.10 | 19.40, 2.72 M insns/s |
| Pinball Fantasies, at its own set speed | 1.99 M insns/s in v0.3.10 | 1.99 |
| Next version against v0.5.0, same scene, 2026-12-28: Doom / Heretic / Hexen / Dark Forces | 11.0 / 5.5 / 11.0 / 3.8 frames/s | 16.9 to 22 / 10.4 to 11.6 / 13.5 to 14.7 / 5.0 |
| ...and what must not move: Wolfenstein 3D / Pinball Fantasies | 22.8 frames/s / 1.97 M insns/s | 23.0 / 1.99 |
| Audio halves played twice, Doom with `jit`, copies made | 21 in 79 s, without the cut of `docs/09` §12 | 0 in 72 s |

`jit` is for Doom's engine with room for its code: Heretic loses with it, Hexen's sound gets worse, Dark Forces gains nothing, because it draws with loops written out in full ([`docs/16`](docs/16_translator.md) §7).

## WHERE THE CYCLES GO — read this before optimising anything

**Doom with the translator** ([`docs/16`](docs/16_translator.md) §7): the guest's own code a quarter of the time, bringing pages back out of the flash as much (`memcpy` 19 %, `file_hash` 3.8 %, the fault 3.5 %), the FM synthesis an eighth. The next limit is the external flash's bus.

**Wolfenstein 3D, Mode Y**, gated gameplay window, % of WALL ([`docs/09`](docs/09_frame_pacing_and_clocks.md) §8). **Measured on 2026-08-15 by the port DosAT was born from, with its core: TO BE MEASURED AGAIN.** What changed since is said in the row:

| block | % wall |
|---|---|
| idle waiting for the panel — mostly reclaimed 2026-11-21 (§3a there) | 27.0 |
| planar store hook — cheaper since the store leaf (2026-11-20) and `vga_fast` ([`docs/08`](docs/08_vga_mode13h.md) §9); not measured again whole | 25.0 |
| ordinary opcodes, the guest's own work, ~57 cyc/insn | 29.4 |
| `88` aperture byte store 10.3, `AB` REP STOSW 3.3, `89` word store 2.3, all outside the hook | 15.9 |
| VGA `OUT`/`IN` | 1.5 |
| Mode Y blit and paint | 0.84 |

## Budgets — `python3 scripts/budget_gate.py` IS the measurement

It forces a real re-link, refuses a stale ELF, and exits non-zero when ITCM, `__CORE_BSS_END__`, the implied frame count or `docs/07` regressed. Thresholds and their dates: `tests/budgets.json`.

| | 2026-12-29 |
|---|---|
| ITCM | 65,264 of 65,536 B, 5 KB of it the x87 (2026-12-29; it fills what the second copy of the `OP_AGNOSTIC` handlers took, and can go back to RAM_EMU for a frame) |
| RAM_EMU | the pool starts at `0x24066FA0`: at most 152 frames of 4,104 B, and 12 more out of the AHB heap (the translator's cache takes those). It moves at every merge: measure it, never quote it |
| DTCM | **a cliff: 8 B left** (`core_dtcm_next` = `0x20019FF8` of `0x2001A000`, console, 2026-12-14). The 64 KB VGA aperture is its last tenant: if it does not fit it goes to the arena and the EGA card is refused. Read `core_dtcm_next` and `x86_vga_ega_refused` after any change there; the gate does not |
| arena | 143,360 B: read `x86_arena_largest`, not `_free`; claims fragment |

## What is open

| | where |
|---|---|
| **A copy to the flash stops the game** (how it works, not a fault; shorter would be better): 24 s with a box up in the first 100 s of Doom's first launch (four stops: 2, 10, 9 and 2 s; console, v0.7.2, 2026-12-31), 1 to 3 s now and then after; no sound, and the buttons are not read | `ft_capture()`, `src/main.c` |
| Gabriel Knight stopped at its start, one launch in 20, with SCI's "Not an object": not seen since the pager keeps the page being run (2026-12-23), in too few launches to call it fixed (4 of 4 good on the console, v0.7.2) | [`docs/13`](docs/13_title_status.md) |
| Interpreter: every one-byte opcode has a handler; 190 of the 256 `0F` slots leave it, nearly all of later processors | [`docs/07`](docs/07_opcode_coverage.md), [`docs/16`](docs/16_translator.md) §4 |

## Retractions worth keeping

- **"WOLF3D does not detect the Sound Blaster" was the CLOCK**, not the card: its probe reads the FM status port ~135 times, an ISA cycle is ~1 us whatever the CPU is, and we charged instructions. Hence `X86_ISA_IO_TICKS` ([`docs/03`](docs/03_devices_and_hle.md) §4e).
- **`references/tiny386` has no protected-mode permission checks.** Right shape, wrong rules; DOSBox-X's `CPU_SetSegGeneral` is the authority.
- **An inherited number from another project is not a property of this hardware**: Keen 4's levels were "impossible" by the earlier port's budget.
- **Do not derive the frame period from `guest_fps_achieved`**: it is a runaway.
- **`boot_magic=0xbad00005` is `BOOT_MAGIC_BSOD | BSOD_WATCHDOG`: the device is already dead**, every PC after it is RETRO-GO's button wait, and `probe.py`'s stacked-frame decode is invalid.
- **`cpu_state.pit_counter` is stored once per guest instruction and can be read live**: `probe.py --deref cpu_state_ptr+2184=PITCNT` answers "is the guest running right now?" with no build and no flag.
- **Monkey Island's crash at its start with 4 KB card writes was our first timer tick, come too late** ([`docs/13`](docs/13_title_status.md)): what only shows with a change is not always the change's fault.
- **"The picture under RETRO-GO's bars is fine" was said from captures of the game alone.** The owner saw the dots on Doom's face; `scripts/menu_tour.py` now raises the bars and the menu and counts the pixels left in RETRO-GO's nine colours.

## Where the design lives

[`docs/01`](docs/01_memory_architecture.md) fold table; [`docs/02`](docs/02_cpu_pipeline_optimization.md) interpreter; [`docs/03`](docs/03_devices_and_hle.md) devices, DOS HLE; [`docs/04`](docs/04_retro_go_and_gwemu.md) firmware ABI, gwemu's limits; [`docs/06`](docs/06_gwemu_determinism.md) determinism; [`docs/07`](docs/07_opcode_coverage.md) opcode coverage (GENERATED); [`docs/08`](docs/08_vga_mode13h.md) video modes; [`docs/09`](docs/09_frame_pacing_and_clocks.md) pacing and the three clocks; [`docs/10`](docs/10_granule_seam.md) the granule seam; [`docs/11`](docs/11_pit_and_interrupt_controller.md) PIT and 8259; [`docs/12`](docs/12_memory_tiers.md) pager tiers, arena, donation; [`docs/13`](docs/13_title_status.md) per-title state, [`docs/13a`](docs/13a_title_history.md) its history; [`docs/14`](docs/14_protected_mode.md) protected mode; [`docs/16`](docs/16_translator.md) the translator.
