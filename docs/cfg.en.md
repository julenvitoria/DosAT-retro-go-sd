# Each game's `.cfg`

*[Leer en español](cfg.md)*

*Everything that can go in a game's `.cfg` for the TinyEMU core
(`dosat.bin`). Back to the [README](../README.md).*

## Where it goes

The `.cfg` **is the game's `.dos`**: `/roms/dos/MONKEY.dos`, the file that
shows in retro-go's list and starts the folder `/dos/MONKEY/` (see
[discos.en.md](discos.en.md)). All of it is optional: with an empty `.dos` the
game starts with whatever its folder's `AUTOEXEC.BAT` says, and with the
default buttons.

## Format

It is DOSBox's, so a `dosbox.conf` can be copied almost as is: sections in
square brackets with `key = value` inside. Upper or lower case, it does not
matter.

- `;` or `#` at the start of a line, or after a space, start a comment. In
  `[autoexec]` only at the start of the line, because a DOS command may contain
  those characters.
- A line that is not understood counts as an error and that option stays as it
  was; the rest of the file still applies.

## Options

### `[cpu]`

| Key | Values | What it does |
|---|---|---|
| `cycles` | `max`, or a number | CPU speed in thousands of instructions per second, as in DOSBox. Rounded to the nearest profile in the table below, except with `[video] vsync_lock = 1`: then the exact number is used (for example `1800`) until you pick another profile in the menu. |
| `cycles_for` | `PROGRAM number` | A second speed for just one program that the game itself starts, and for whatever that one starts; on leaving it the earlier speed comes back. The name goes without a folder: `PINBALL.EXE` is only that one, `PINBALL` any extension. For launchers with two games that want different speeds: in **Pinball Fantasies Deluxe**, `cycles = 3000` and `cycles_for = PINBALL.EXE 2000` leave Pinball Fantasies (F1, `PINBALL.EXE`) at 2000, as always, and Pinball Mania (F2, `PINBALL.COM`) at 3000. |
| `fpu` | `true` / `false` | The maths coprocessor (x87). With `false` the game does not have one, like a 386 without a 387, and its code goes back to the game as memory (see [Memory you can gain](#memory-you-can-gain)). Only for games that do no sums with decimals: those that just check for one will find none and carry on. `true` if absent. |
| `cpu_profile` | `0` … `5` | The profile by its number, directly. |
| `jit` | `true` / `false` | The **translator**: turns the game's code into the console's instead of interpreting it one instruction at a time. Only for 32-bit games (the DOS/4GW ones): **Doom**, **Doom II**, **Heretic**, **Hexen** and **Dark Forces**, all with `jit = true` and `jit_kb = 96` ([ready to copy](#heavy-games-ready-to-copy)). In 16-bit games (Wolfenstein 3D, the pinballs, the old ones) it does nothing and takes memory: leave it out. `false` if absent. |
| `jit_kb` | `0`, or `24` to `128` | With `jit = true`, KB of the game's memory that hold the translated code. `0` (the default) uses 48 KB that would otherwise be the game's as well; with `96` Doom runs faster. |
| `overclock` | `0`, `1` or `2` | The speed of the console's processor while the game is open, by the levels of RETRO-GO's own "CPU Overclock" setting: `1` is Intermediate (312 MHz instead of 280) and `2`, Maximum (340 MHz). It goes back to that setting's by itself when you leave the game. With `0`, the value if absent, the setting rules; and if it asks for more than the game does, too. It uses more battery and runs hotter: keep it for the games that fall short of their speed. If your console's SD card goes through the flash memory's pins, RETRO-GO does not allow it and it does nothing. |
| `flash_fast` | `0`, `1` or `2` | How fast the console reads its flash memory while the game is open, with the processor left as it is. RETRO-GO reads it at 64 MHz; `1` is 80 and `2` is 93. It only shows in games that do not fit in memory and live off the copy kept in the flash, such as **Doom**. `1` is inside what the makers promise for every chip we could check; `2` is not for all of them (the plain 64 MB Macronix promises 84), although RETRO-GO already runs it at 97 and 104 with its "CPU Overclock". Before the game starts it checks that the flash reads the same, and if not leaves it as it was. It does nothing if the console already runs with "CPU Overclock", or if the SD card goes through the flash's pins. With `0`, the value if absent, it is not touched. |

Profiles (the same as the retro-go menu, PAUSE/SET → CPU Speed):

| No. | Profile | `cycles` |
|---|---|---|
| 0 | Max (whatever the console gives) | `max` |
| 1 | 8088 at 4.77 MHz (PC XT) | 330 |
| 2 | 286 at 8 MHz | 800 |
| 3 | 286 at 12 MHz | 1200 |
| 4 | 386SX at 16 MHz | 2500 |
| 5 | 386DX at 25 MHz | 4500 |

**Max does not hold anything back: the CPU runs as fast as the console can**,
about 5,500 k at best (like a 386DX at about 30 MHz). It is the "boosted"
profile for heavy games; a fixed 5500 one would add nothing, because the
console cannot go faster than Max, and gives less in heavy scenes. That is why
there are no profiles above the 386DX 25: a `cycles` of 5500 or more is Max,
and an old `cpu_profile` of 6 to 8 also becomes Max.

Some games of the period break or run too fast on a fast CPU; use a slow
profile for those.

### `[dos]`

| Key | Values | What it does |
|---|---|---|
| `xms` | `true` / `false` | XMS memory (4 MB with `true`). |
| `ems` | `true` / `false` | EMS memory (1 MB with `true`). |
| `xms_kb` | KB | XMS of a specific size. |
| `ems_kb` | KB, multiple of 16 | EMS of a specific size. |
| `ems_version` | `32` / `40` | The EMS version reported (3.2 unset). **Master of Orion** needs `40`, plus `[video] vga_pages = 2` (with the default the banner choice draws over the race choice and the galaxy map is black; with `3` even the menu comes out in stripes) and `[gamepad] mouse = on` (the game is played with the mouse). |
| `conv_kb` | `64` to `640` | Conventional memory, in KB (640 unset). Our DOS leaves more free memory than a real PC; a few games test that the wrong way round. **California Games**: `conv_kb = 600`, or it says "YOU NEED MORE MEMORY". |
| `hold_clock` | `true` / `false` | Whether the game's clock stops while the console waits for the card (`true` if absent). Stopped, a game that moves things by elapsed time sees no huge jumps across a load: **Dark Forces** needs it, or the player dies entering the mission. But music that keeps playing through a load drags: **Dune II** unpacks its intro while the Westwood logo's melody ends, and with `true` its clock ran at 64% and the last notes stretched; with `hold_clock = false`, 97% (console, 2026-12-21). With `false` the loads are also cut into pieces so the music keeps playing between them: it helps **Wolf3D**'s GET PSYCHED screen too. |
| `mscdex` | `true` / `false` | With `true` the game finds the CD program (MSCDEX) with an empty D: drive, without `[cd]` and without spending memory. For games that only check that it is there and keep their data on C:, such as **Pinball Mania** (F2 in Pinball Fantasies Deluxe). With `[cd]` its tables ran out of memory and did not start. |

### `[sblaster]`

The core has two fixed sound cards, and these two keys only **remove** them:

| Key | Values | What it does |
|---|---|---|
| `oplmode` | `none` removes it; anything else keeps it | The FM chip (OPL): AdLib music and the Sound Blaster's FM half. |
| `sbtype` | `none` removes it; anything else keeps it | The Sound Blaster (digitised speech and effects). Without it the `BLASTER` variable is not set either. |
| `oplrate` | Hz; unset or below 37287 (e.g. `22050`) = **half rate**; `44100`, `48000` or `49716` = full | The rate FM music is synthesised at. **Half rate is the default since 2026-12-06**: nothing to add, and a title that wants the full sound says `oplrate = 49716`. At half rate the game runs faster (Wolf3D: +8–11 % frames on the console) and the music sounds slightly duller: same pitch and tempo, without the top octave. |
| `lowcut` | `true` / `false` | Takes the bass the console's speaker cannot play (below about 140 Hz) out of the digitised sound too; FM music always goes without it. `false` if absent, because speech was better liked whole. For titles with digitised, bass-heavy music that crackle at high volume, such as Pinball Illusions. It can be changed while playing too, to hear the difference: PAUSE/SET, Options, "Speaker bass" (`Off` = without that bass); it is kept for that title. |
| `hiss_filter` | `true` / `false` | Takes the treble above 4 kHz out of the digitised sound, where the hiss of 8-bit music is; FM music and the PC speaker keep theirs. `false` if absent: voices and effects sound a little duller with it. It can be changed while playing too: PAUSE/SET, Options, "Hiss filter"; it is kept for that title. |

The names are DOSBox's so a `.cfg` copied from there works, but no model is
chosen here: `sb16`, `sbpro2`, `opl3`… mean the same as leaving the key out.
Without these keys both cards are there.

The Sound Blaster is a **Sound Blaster 16** (DSP 4.05) at the standard
settings, the ones almost every game offers by default:

| Setting | Value |
|---|---|
| Port | 220 |
| IRQ | 5 |
| DMA (8-bit) | 1 |
| DMA (16-bit) | 5 |

That is `BLASTER=A220 I5 D1 H5 T6`. If the game's installer or `SETUP` asks,
pick Sound Blaster (or Sound Blaster 16) with those values, and AdLib for music
if it is offered separately.

A removed card does not answer, like an empty slot, and the game moves on to
the next one it knows (usually the PC speaker). Useful for games that hang or
sound wrong with one of them.

### `[video]`

| Key | Values | What it does |
|---|---|---|
| `vga_pages` | `0` to `3` | Extra video memory for games that use the "unchained" VGA mode (Mode X/Y). Without the key it is `1`, which suits almost all of them. `2` gives three whole screens (Wolfenstein 3D), at the cost of some of the game's memory. `3` is for games that **scroll the display through all of video memory**, like **Epic Pinball**: without it the table comes out doubled, with black lines, or black at the bottom. Also **Aces Over Europe**, which flips between 16,384-offset pages: without it the intro and the menu background come out red with streaks, and **History Line**, which spaces them alike: without it there are stray lines on a logo and a broken main menu. 640x480 in 16 colours needs no line: it gets the whole memory by itself. Without the key the core finds out by itself that a game needs `3`: it writes it in that game's settings and shows a notice. Early on, the game then starts again by itself with all the memory; later (or after loading a state from RETRO-GO's menu) it is right from the next launch. With the key in the file, the file decides. |
| `vga_stride` | `16000` to `20480` | The page size, in memory offsets, of an unchained VGA mode (Mode X/Y). The core learns it by itself when the game flips pages twice, but until then it assumes Wolfenstein 3D's (`16640`), and whatever the game draws before that lands out of place. With `16384` the flat video memory is used too (like `vga_pages = 3` but without spending another page: it needs `vga_pages = 2`). **Doom**: `vga_stride = 16384` fixes its status bar, which otherwise shows stripes or no background at the start of every level (since 2026-12-04 it no longer costs speed: the slow screen reads are on only while the game is reading the screen). Unset it is `16640`. |
| `vga_hz` | `50` to `75` | The vertical retrace rate the game sees. Unset it is `70`, like a real VGA. The panel runs at 60 Hz: with `60`, a game that draws one frame per retrace (Epic Pinball) moves more evenly, but runs a little slower. |
| `vsync_lock` | `0` to `4` | With `1`, the console's panel moves to the rate in `vga_hz` and every refresh carries exactly one picture of the game: motion is perfectly even, without slowing the game down. `3` is the same with the picture copied a quarter of a frame before the retrace, for games that erase and redraw their objects right after it (with `1` they come out half drawn or vanish, except in the planar 256-colour mode, where `1` is early too); it also paints only at the end of the screen, and the panel's second buffer is lent to the game as memory (18 more pages). `4` is `3` without the loan, for games that change the palette many times a second. Unset it is `0`. `1`, `3` and `4` need a fixed speed in `[cpu] cycles` (not `max`). Example for **Pinball Dreams**: `cycles = 1000`, `vga_hz = 60`, `vsync_lock = 1`. With `2` nothing is synchronised, and the panel's second buffer is lent to the game as memory (18 more pages), with `cycles = max` too: for games that do not fit in memory. **Doom** with `vsync_lock = 2` goes from 135 to 153 pages and from ~1.0 to ~1.3 million instructions a second in a level (console, 2026-12-03). |
| `retrace_skip` | `0` or `1` | With `1`, when the game sits in a loop waiting for the vertical retrace, the core skips the wait instead of running it: the game sees the time pass but spends no CPU. It also skips the simplest wait there is, a loop that only tests a byte of memory until an interrupt changes it. For games that spend much of each frame waiting, such as **Pinball Dreams 2**; it lets you give them a higher `[cpu] cycles`. Also **Jazz Jackrabbit** (with `cycles = 2500`, from 29 to 47 frames a second in the first level) and **Pinball Illusions** (with `cycles = 2000`, the table runs at its own speed instead of two thirds of it); measured on the console on 2026-12-27. Unset it is `0`. Only works with a fixed speed (not `max`). |

When it is set, the core does not take that memory back even if the game is
short of RAM: you chose the picture for that game. If a game loads more
slowly with it, remove it.

### `[autoexec]`

Which programs start. It is not a full `.bat` file: the core carries its own
DOS, so it takes two things from this section:

- `cd <folder>` (or `cd\folder`): the working directory.
- Any other line is a program to run, with its parameters. The last one is the
  game; the earlier ones run first, in order, each starting when the previous
  one exits or stays resident (a missing one is
  skipped). Use it to load a resident driver before the
  game, for example the AdLib `SOUND.COM` that Rick Dangerous II needs:

  ```ini
  [autoexec]
  sound
  rick2
  ```
- `imgmount d GAME.iso -t iso` (or `-t cdrom`) puts the CD in: see [`[cd]`](#cd).
- `mount`, other `imgmount`s, `echo`, `cls`, `pause`, `exit`, `set`, `keyb`, `c:`…
  are ignored without an error, so a DOSBox `[autoexec]` can be pasted in.

Without `[autoexec]`, the game folder's `AUTOEXEC.BAT` decides.

The same can be written with separate keys, in any section: `entry` (the
program), `args` (its parameters), `cwd` (the folder), `pre` (with `entry`:
programs to run first, separated by `;`, e.g. `pre = sound`) and `use_cmdtail`
(`true`/`false`: whether the parameters in the game's `AUTOEXEC.BAT` are passed
when the `.cfg` gives none).

### `[cd]`

CD-ROM drive. The game sees a drive **D:** with the disc in it, and the
MSCDEX that announces it, as on a PC with a CD reader.

| Key | Values | What it does |
|---|---|---|
| `image` | file name | The disc image: an `.iso`, or the `.cue` of a `.cue`/`.bin` pair. Looked for in the game's folder (`C:`, subfolders allowed: `CD/GAME.iso`), then the bare name in that folder, and failing that beside the `.dos` (`/roms/dos/`); with a leading `/`, a full path on the card. |

```ini
[cd]
image = MYGAME.cue
```

DOSBox's own line in `[autoexec]` works as it is too:
`imgmount d C:\CD\MYGAME.cue -t iso`. The path is read inside `C:`, the
game's folder; if it is not there (a PC path, as in DOSBox), only the file
name is looked for, in the game's folder and then in `/roms/dos/`.

- The CD is **read-only**, like a real one.
- The usual way is to install the game in its folder (C:) and leave the big
  data (videos, voices, music) on the CD. A program on the CD can run too: a
  `d:` line before it (see [Drives](#drives-a-and-d-folder-core)).
- **CD audio tracks do not play** (the game believes they do).
- `.bin` images of MODE1 or MODE2 data tracks.
- It costs about 6.5 KB of memory, which **only games with `[cd]` lose**:
  without the key that memory is the game's.

### Drives `A:` and `D:` (folder core)

In `[autoexec]`, in DOSBox's own words:

| Line | What it does |
|---|---|
| `mount a DISKS\DISK1` | Drive `A:` is that folder, inside the game's. It is the `floppy` key. The green **`A:`** key of the on-screen keyboard moves `A:` to another folder beside it (`DISK2`, `DISK3`…): an installer's "insert disk 2". |
| `d:` / `a:` | The program starts on that drive: an installer on the CD or on the floppies. A `cd` after it stays on it. |

```ini
[autoexec]
mount a DISKS\DISK1
a:
INSTALL
```

`A:` has no current directory of its own: it is always at its root. Without
`mount a`, `A:` is the same as `C:`, as before.

### `[gamepad]`

| Key | Values | What it does |
|---|---|---|
| `up` `down` `left` `right` (or `arriba` `abajo` `izquierda` `derecha`), `a`, `b`, `time`, `start` (or `x`), `select` (or `y`) | key name, or up to 3 joined with `+` | Which PC key each button sends. `game` cannot be changed: it opens the on-screen keyboard. List of names: [`input/06-gamepad-keys.en.md`](input/06-gamepad-keys.en.md). |
| `repeat` | `on` / `off` | Repeat while a button is held (default `on`). |
| `mouse` | `on` / `off` | Mouse: the d-pad moves the pointer and A/B are the left and right buttons (unless you change them). If you also bind the d-pad (`up`, `down`, `left`, `right`), it stays those keys and the mouse is driven from the on-screen keyboard (GAME twice): for games played on the keyboard that use the mouse in their menus, such as **Dark Forces**. |
| `joystick` | `on` / `off` | A joystick in the game port: the d-pad is the stick, B its first button and A its second (unless you bind them to something else; `joy1` and `joy2` put a button of it anywhere). Off, a program finds none. If the game asks to calibrate it, hold the d-pad in the corner it names and press the button. |

**Arrows and grey keys.** `up`, `down`, `left`, `right`, `home`, `end`, `pgup`, `pgdn`, `ins` and `del` are sent as the grey keys of a 101-key keyboard, with their `E0` prefix, which some games insist on (Pinball Fantasies only pulls its plunger that way). `kp0`…`kp9` are the same keys on the numeric pad, without the prefix, for an old game that wants them so.

## Heavy games, ready to copy

For the DOS/4GW ones: Doom, Doom II, Heretic, Hexen and Dark Forces.

```ini
[cpu]
cycles = max
jit    = true         ; the translator
jit_kb = 96

[dos]
xms_kb = 8192         ; 8 MB of extended memory
ems    = false

[video]
vga_pages  = 2        ; Doom and Doom II only
vsync_lock = 2
vga_stride = 16384    ; Doom and Doom II only
```

- `vsync_lock = 2` lends the game the panel's second buffer as memory (18 more
  pages).
- **Doom and Doom II** need `vga_stride = 16384`: without it the status bar shows stripes
  or no background at the start of every level. It costs about 10% of speed.
- **The translator** (`jit`) makes Doom, Doom II, Heretic and Hexen much faster.
  Dark Forces gains less: 15 to 20% walking. Keep `jit_kb = 96`; with less it empties over and over.
- The first time they are slower, until they make their copies in the console's
  flash memory. It happens again if another emulator has used it in between.

## Memory you can gain

Parts of the core that a game may not need. If its `.cfg` leaves them out, their
code is given to the game as memory, in 4 KB pages. They sit in a pile and **one
is only freed if every one after it is freed too**:

| Order | Part | Left out with | Size |
|---|---|---|---|
| 6 (always out unless asked for) | Translator | no `[cpu] jit` | 49 KB |
| 5 (always out unless asked for) | CD drive | no `[cd]` | 7 KB |
| 4 | EMS | `[dos] ems = false` | 3.3 KB |
| 3 | Sound Blaster | `[sblaster] sbtype = none` | 3.7 KB |
| 2 | Coprocessor | `[cpu] fpu = false` | 5 KB |
| 1 | XMS | `[dos] xms = false` | 3.1 KB |

So a game with the translator (`jit = true`) keeps all the others, used or not.

Pages the game has (measured in the PC emulator with Alley Cat, 2026-12-24):

| What the `.cfg` says | Pages |
|---|---|
| Nothing | 172 |
| `ems = false` | 173 |
| `ems = false` and `sbtype = none` | 174 |
| `ems`, `sbtype` and `fpu = false` | 175 |
| All four | 176 |
| `jit = true` | 138 |

A PC's 640 KB are 160 pages: an old game fits whole without leaving anything
out. The four lines are only worth it in a game that uses a lot of extra memory
(XMS or EMS) and does not need one of those parts. One that needs the Sound
Blaster (the pinballs) can only leave out EMS. Leaving out something the game
does use takes it away, as on a PC that did not have it.

## The games' own options (sound, video…)

This is not part of the emulator but of each game: many are configured with a
letter or a word after the executable's name, or with a setup program. Here they
go in `[autoexec]` (for example `monkey a`).

- **LucasArts games of the period (Monkey Island 1, Loom, Indiana Jones…)**:
  a letter after the executable picks the sound card: `a` = AdLib,
  `r` = Roland MT-32 (not emulated: no music), `i` = PC speaker. With no letter
  the game looks for the card itself. With a Sound Blaster use `a`: these games'
  music is FM, and the Sound Blaster carries the same chip as the AdLib.
- **Games with a setup program** (`SETUP.EXE`, `INSTALL.EXE`, `SOUND.EXE`…):
  put that program in `[autoexec]`, start it once, pick the card (AdLib, or
  Sound Blaster at 220h / IRQ 5 / DMA 1), then put the game's program back: the
  choice stays saved in its folder.
- **To find out what options a game has**: the manual or the `README`/`LEEME`
  in its folder.

What this core emulates: AdLib, Sound Blaster (220h, IRQ 5, DMA 1, high DMA 5:
`BLASTER=A220 I5 D1 H5 T6`, which the game finds already set) and the PC
speaker. It does not emulate Roland MT-32, Gravis Ultrasound or Tandy/PCjr.
