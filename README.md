# DosAT: MS-DOS for the Game & Watch (retro-go SD)

*[Leer en español](README.es.md)*

An MS-DOS PC as an external core for the **retro-go SD** firmware. It was born
from [slash-proc's TinyEMU port](https://github.com/slash-proc/tinyemu), by
Doug Danat, who rewrote the x86 CPU of
[Fabrice Bellard's TinyEMU](docs/tinyemu-original.md) in assembly for this
console.

- **No need to install MS-DOS**: the core carries its own DOS and every game
  boots straight away.
- A 386 CPU, CGA, EGA and VGA graphics, AdLib and Sound Blaster sound, mouse,
  and EMS and XMS memory.
- For PC XT games (8088, CGA) there is the other core,
  [DosXT-retro-go-sd](https://github.com/julenvitoria/DosXT-retro-go-sd)
  (`dosxt.bin`). Both live on the same card.

**Contents:** [On the SD card](#on-the-sd-card) ·
[Configuring a game](#configuring-a-game-cfg) ·
[If a game does not start](#if-a-game-does-not-start) · [Controls](#controls) ·
[Save states](#save-states) · [Guides](#guides) ·
[What is missing](#what-is-missing) · [Credits](#credits) · [License](#license)

## On the SD card

Download `dosat-sd.zip` from the
[latest release](https://github.com/julenvitoria/DosAT-retro-go-sd/releases/latest)
and copy what is inside to the card. No game is included: use your own.

Each game is a folder holding its files as they are, with no disk image.

```
/cores/dosat.bin       <- the core
/cores/dosat/          <- its modules (*.BIN): they always go with that dosat.bin
/roms/dos/MONKEY.dos   <- what shows in the list: it IS the game's configuration
/dos/MONKEY/           <- the game's files: its C: drive
/data/dos/dosat/       <- what the core writes (no need to touch it)
```

- **Adding a game**: copy its folder to `/dos/MONKEY/` and create
  `/roms/dos/MONKEY.dos`. The two names must match: the `.dos`'s is what shows
  in the list and the name of the folder the game sees as `C:`.
- **Or let Game Prep do it**: [this page](https://julenvitoria.github.io/game-prep-retro-go-sd/)
  turns a game's files into its folder and its `.dos`, ready to copy to the
  card.
- **Each game sees only its own folder**: it cannot touch another game's
  folder or the rest of the card.
- **The `.dos` is the `.cfg`**: the text of
  [Configuring a game](#configuring-a-game-cfg), with a `.dos` extension. An
  empty `.dos` is fine too: default buttons and the folder's `AUTOEXEC.BAT`.
  If `/dos/MONKEY/` does not exist, the core creates it empty.
- **DOS names**: inside the folder, files need 8.3 names (`MONKEY.EXE`,
  `000.LFL`), as on a PC of the time.
- **What the game writes** (its saves, its settings) stays in `/dos/MONKEY/`,
  where it can be copied to the PC or edited.
- **What the core writes** goes to `/data/dos/dosat/`: `MONKEY.ftd`,
  `MONKEY.dosset` (menu settings), and `x86page.swp` and `x86xms.swp`
  (memory that does not fit in the console).

Preparing a game step by step, and big games, CD games, several floppies or an
installer: [**docs/discos.en.md**](docs/discos.en.md).

## Configuring a game (`.cfg`)

> **A `.cfg` from elsewhere (Game Prep, another player) is a starting
> point.** Every game is different: try it on the console and make the final
> adjustments yourself (above all `cycles` and the buttons) by editing the
> `.dos` with any text editor.

The `.cfg` is optional and uses the DOSBox format. A complete example with the
most used options:

```ini
; /roms/dos/MONKEY.dos

[cpu]
cycles = max          ; speed: max, or 330 (PC XT) … 4500 (386DX at 25 MHz)

[dos]
xms = true            ; extended memory, for games that ask for it
ems = false           ; expanded memory

[autoexec]
monkey a              ; the program, with its options (a = AdLib music)

[gamepad]
mouse  = on           ; the D-pad moves the mouse pointer
b      = click        ; B: left mouse button
a      = click2       ; A: right mouse button
start  = enter        ; START: Enter key
select = esc          ; SELECT: Esc key
time   = f5           ; TIME: F5 (in Monkey Island, save game)
```

- If the game is in a subfolder, put `cd \FOLDER` first in `[autoexec]`.
  Without `[autoexec]` the game folder's `AUTOEXEC.BAT` is used.
- Without `[gamepad]` the default buttons apply: D-pad = arrows, A = Space,
  B = Enter, TIME = Esc.
- A button can send up to 3 keys at once: `a = ctrl+x`.
- **Heavy DOS/4GW games** (Doom, Doom II, Heretic, Hexen, Dark Forces) need a few more
  lines: [ready to copy](docs/cfg.en.md#heavy-games-ready-to-copy).
- **Every option**, CPU profiles, sound and the games' own options:
  [**docs/cfg.en.md**](docs/cfg.en.md).
- **Key names**, and how to find out which keys a game uses:
  [docs/input/06-gamepad-keys.en.md](docs/input/06-gamepad-keys.en.md).

## If a game does not start

- **It stops and the screen names what is missing**: some later games need
  something the core does not have yet: SVGA (VESA) video, VCPI or 386
  paging. If a game stops soon after asking for one of them, the screen says
  which. No setting fixes that.
- **It says GAME FILES NOT FOUND and goes back to the list**: the program
  named below the message is not there. Copy the game's files into
  `/dos/NAME`, the same name as its `.dos`, and check the last line of
  `[autoexec]`.
- **It starts, then comes back by itself after a message**: the game turned
  out to need all of the video memory. The core remembers it and starts the
  game again with it; there is nothing to do.
- **Anything else** (a black screen, wrong speed, no sound): try another
  `cycles`, and `xms` or `ems`, and look at the game's own set-up program.
  All the options are in [docs/cfg.en.md](docs/cfg.en.md).

## Controls

| Button | What it does |
|---|---|
| **GAME** | Opens the on-screen keyboard; again, the mouse; again, closes it |
| **PAUSE/SET** | retro-go menu: CPU speed, quit… |
| **PAUSE/SET + D-pad** | Volume (left/right) and brightness (up/down) |

On-screen keyboard, mouse and disk swapping:
[docs/controles.en.md](docs/controles.en.md).

## Save states

**PAUSE/SET** opens the retro-go menu, where the whole PC is saved into a slot
and loaded back. Two things to know:

- **A save only works with the same `dosat.bin` and the same `.dos`.** After
  updating the core the older ones are refused, without being damaged.
- **The game's own saves always work**: they are files in its folder.

What is saved, how long it takes and what to avoid:
[docs/guardados.en.md](docs/guardados.en.md).

## Guides

| Page | What is in it |
|---|---|
| [Preparing the games](docs/discos.en.md) | Step by step; big games, CD games, several floppies, installers |
| [Every option](docs/cfg.en.md) | All the keys of the `.dos`, speeds, sound, memory |
| [Controls](docs/controles.en.md) | Buttons, on-screen keyboard, mouse, disk swapping |
| [Key names](docs/input/06-gamepad-keys.en.md) | What to write in `[gamepad]`, and how to find out a game's keys |
| [Save states](docs/guardados.en.md) | What is saved, how long it takes, what to avoid |
| [Development](docs/desarrollo.en.md) | Building the core, the branches, the technical documentation |

## What is missing

- SVGA (VESA) video, VCPI and 386 paging: the games that need them do not run.
- The biggest games are slower than on a PC: Hexen gives 3 to 4 and a half
  frames per second.
- Only a part of the games of the period has been tried.

## Credits

- **[slash-proc/tinyemu](https://github.com/slash-proc/tinyemu), by Doug Danat**:
  DosAT was born from this port of TinyEMU to the Game & Watch and continues it
  since 14 October 2026. The assembly CPU, the DOS, the memory paging, the video
  and the sound started there, and a large part of that code is still in the
  core. His commits are in this repository's history.
- [gwemu](https://github.com/slash-proc/gwemu), also by slash-proc: the console
  emulator DosAT is tested with.
- [Fabrice Bellard's TinyEMU](docs/tinyemu-original.md), which that port starts
  from.

The AdLib
sound is emu8950, by Mitsutaka Okazaki, and the cards are read with FatFs, by
ChaN. [DOSBox-X](https://dosbox-x.com) is the reference its answers are
compared with.

## License

GPL v2 ([COPYING](COPYING)), the same as retro-go, so that DOSBox code can be
used. The parts inherited from TinyEMU and from slash-proc's port keep their MIT licence
([MIT-LICENSE.txt](MIT-LICENSE.txt)), which is GPL-compatible.
