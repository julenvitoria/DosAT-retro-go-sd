# DosAT: MS-DOS for the Game & Watch (retro-go SD)

*[Leer en español](README.md)*

An MS-DOS PC as an external core for the **retro-go SD** firmware. It is
[Fabrice Bellard's TinyEMU](docs/tinyemu-original.md) with the x86 CPU
rewritten in assembly for the console.

- **No need to install MS-DOS**: the core carries its own DOS and every game
  boots straight away.
- A 386 CPU, CGA, EGA and VGA graphics, AdLib and Sound Blaster sound, mouse,
  and EMS and XMS memory.
- For PC XT games (8088, CGA) there is the other core,
  [DosXT-retro-go-sd](https://github.com/julenvitoria/DosXT-retro-go-sd)
  (`dosxt.bin`). Both live on the same card.

## On the SD card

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

## Games as `.dsk`

Up to version 0.2.2 DosAT used `.dsk` disk images (the ones
[DOS G&W Imager](https://julenvitoria.github.io/dos-gnw-imager/) makes). This
core no longer opens them. To turn a `.dsk` into a folder, on the PC:

```
python3 scripts/dsk2dir.py SD MONKEY.dsk --cfg-dir FOLDER_WITH_THE_CFGS
```

It leaves `SD/dos/MONKEY/` and `SD/roms/dos/MONKEY.dos` (with `MONKEY.cfg`
inside, if it is in `FOLDER_WITH_THE_CFGS`): copy `SD` to the root of the
card. By hand it is the same: the `.dsk`'s files to `/dos/MONKEY/` and its
`.cfg`, renamed to `MONKEY.dos`, to `/roms/dos/`.

The `.dsk` core lives on in the
[`nucleo-dsk`](https://github.com/julenvitoria/DosAT-retro-go-sd/tree/nucleo-dsk)
branch and in [version 0.2.2](https://github.com/julenvitoria/DosAT-retro-go-sd/releases/tag/v0.2.2).

## Configuring a game (`.cfg`)

> **A `.cfg` from elsewhere (DOS G&W Imager, another player) is a starting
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
- **Heavy DOS/4GW games** (Doom, Dark Forces): add `vsync_lock = 2` under
  `[video]`, which lends them the panel's second buffer as memory (18 more
  pages). For **Doom** add `vga_stride = 16384` as well: without it the status
  bar shows stripes or no background at the start of every level (it costs
  about 10% of speed).

  ```ini
  [video]
  vga_pages  = 2
  vsync_lock = 2
  vga_stride = 16384    ; Doom only
  ```
- **Every option**, CPU profiles, sound and the games' own options:
  [**docs/cfg.en.md**](docs/cfg.en.md).
- **Key names**, and how to find out which keys a game uses:
  [docs/input/06-gamepad-keys.en.md](docs/input/06-gamepad-keys.en.md).

## Controls

| Button | What it does |
|---|---|
| **GAME** | Opens the on-screen keyboard; again, the mouse; again, closes it |
| **PAUSE/SET** | retro-go menu: CPU speed, quit… |
| **PAUSE/SET + D-pad** | Volume (left/right) and brightness (up/down) |

On-screen keyboard, mouse and disk swapping:
[docs/controles.en.md](docs/controles.en.md).

## Save states

From the retro-go menu (**PAUSE/SET**) you can save the game into any of its
slots and come back to it whenever you like. When you launch a game that has
saves, retro-go lets you choose between **Resume** and starting over.

- **What is saved:** the whole emulated PC: CPU, memory (including the part
  the core keeps on the SD card), video, sound and the DOS state. A save is a
  little over 1 MB; DOS/4GW games (Doom, Dark Forces) take a lot more, because
  they use a lot of extended memory.
- **It takes a few seconds** to save and to load: all of that goes to and
  from the SD card.
- **A save only works with the same `dosat.bin` and the same `.dos`.** After
  updating the core, or changing something that reserves memory
  (`vga_pages`, the sound cards…), older saves are refused: nothing is loaded
  and the game carries on as it was.
- **The game's disk is not rolled back.** Whatever the game wrote to its
  folder (its own saved games, high scores, settings) stays as it is. The
  safest thing is to use either retro-go's saves or the game's own, not both.
- **It does not work with "Cold RAM->NOR"** turned on in the menu (it is off
  by default).

## More

- [docs/desarrollo.en.md](docs/desarrollo.en.md): building the core, the
  repository's branches and the technical documentation.
- GPL v2 licence ([COPYING](COPYING)), the same as retro-go, so that DOSBox code can be used. The parts inherited from the original TinyEMU keep their MIT licence ([MIT-LICENSE.txt](MIT-LICENSE.txt)), which is GPL-compatible.
