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

```
/cores/dosat.bin           <- the core
/roms/dos/MONKEY.dsk       <- each game, as a .dsk disk image
/data/dos/dosat/MONKEY.cfg <- its configuration (optional), same name
```

## Games as folders: DosAT carpetas (`dosatc.bin`)

A second core that uses the game as it is, a folder of files, with no `.dsk`
image. It shows up in retro-go as **DosAT carpetas** and lives beside
`dosat.bin` on the same card. In play it is as fast as the `.dsk` core.
The name is provisional: if all goes well, this becomes the main core.

```
/cores/dosatc.bin      <- the folder core
/cores/dosatc/         <- its modules (*.BIN): they always go with that dosatc.bin
/roms/dos/MONKEY.dos   <- what the list shows: it IS the game's configuration
/dos/MONKEY/           <- the game's files: its C: drive
/data/dos/dosat/       <- what the core writes (nothing to touch there)
```

- **The `.dos` is the `.cfg`**: the same text as in
  [Configuring a game](#configuring-a-game-cfg), only with a `.dos`
  extension and in `/roms/dos/`. The folder core reads no `.cfg` from
  `/data/dos/dosat/` (those belong to the `.dsk` core). An empty `.dos` is a
  game with no settings: default buttons and its folder's `AUTOEXEC.BAT`.
- **The folder is named after the `.dos`**: `MONKEY.dos` starts `/dos/MONKEY/`.
  If it does not exist the core creates it empty. Inside, file names must be
  DOS names (8.3: `MONKEY.EXE`, `000.LFL`), as in a `.dsk`.
- **What the game writes** (its saves, its setup) stays in `/dos/MONKEY/`, and
  can be copied to the PC or edited.
- **What the core writes** goes to `/data/dos/dosat/`: `MONKEY.ftd`,
  `MONKEY.dosset` (menu settings), and `x86page.swp` and `x86xms.swp`
  (memory that does not fit in the console). `/roms/dos` holds only `.dos`
  files and `/dos` only the games' folders.
- **The same game as `.dsk` and as a folder** are two separate games, each
  with its own configuration (`/data/dos/dosat/MONKEY.cfg` and
  `/roms/dos/MONKEY.dos`).
- **Turning a `.dsk` into a folder**, on the PC:

  ```
  python3 scripts/dsk2dir.py SD MONKEY.dsk --cfg-dir FOLDER_WITH_THE_CFGS
  ```

  It leaves `SD/dos/MONKEY/` and `SD/roms/dos/MONKEY.dos` (with `MONKEY.cfg`
  inside, if it is in `FOLDER_WITH_THE_CFGS`): copy `SD` to the root of the
  card. By hand it is the same: the game's folder to `/dos/MONKEY/` and its
  `.cfg`, renamed `MONKEY.dos`, to `/roms/dos/`.
- **Loading**: a game that reads its files while filling extended memory
  loads somewhat slower than from a `.dsk` (Kyrandia: ~39.5 s against ~37 s).
- retro-go save states (PAUSE/SET) are not tested with this core yet.

## Making a game's `.dsk`

A `.dsk` is a disk image with the game's files inside.

**The easy way: [DOS G&W Imager](https://julenvitoria.github.io/dos-gnw-imager/)**, a web page that makes the `.dsk` and
its `.cfg` from the game's folder or `.zip`. Nothing to install, and the files
never leave your browser. You get a `.zip` to unzip at the root of the SD card
(every file lands in its folder), and a separate button downloads the latest
`dosat.bin`, which goes in `/cores/` once.

From the command line, with the game's folder on your computer:

```
python3 scripts/make_dsk.py --src MONKEY --out MONKEY.dsk --autoexec MONKEY
```

`--autoexec` is the program that starts the game. A floppy image (`.img`) also
works: just rename it to `.dsk`.

Large games, CD games, multi-floppy games or games with an installer:
[**docs/discos.en.md**](docs/discos.en.md).

## Configuring a game (`.cfg`)

> **The `.cfg` made by DOS G&W Imager is a starting point.** Every game is
> different: try it on the console and make the final adjustments yourself
> (above all `cycles` and the buttons) by editing the `.cfg` with any text editor.

The `.cfg` is optional and uses the DOSBox format. A complete example with the
most used options:

```ini
; /data/dos/dosat/MONKEY.cfg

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

- If the game is in a folder of the `.dsk`, put `cd \FOLDER` first in
  `[autoexec]`. Without `[autoexec]` the `.dsk`'s `AUTOEXEC.BAT` is used.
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
- **A save only works with the same `dosat.bin` and the same `.cfg`.** After
  updating the core, or changing something that reserves memory
  (`vga_pages`, the sound cards…), older saves are refused: nothing is loaded
  and the game carries on as it was.
- **The game's disk is not rolled back.** Whatever the game wrote to its
  `.dsk` (its own saved games, high scores, settings) stays as it is. The
  safest thing is to use either retro-go's saves or the game's own, not both.
- **It does not work with "Cold RAM->NOR"** turned on in the menu (it is off
  by default).

## More

- [docs/desarrollo.en.md](docs/desarrollo.en.md): building the core, the
  repository's branches and the technical documentation.
- GPL v2 licence ([COPYING](COPYING)), the same as retro-go, so that DOSBox code can be used. The parts inherited from the original TinyEMU keep their MIT licence ([MIT-LICENSE.txt](MIT-LICENSE.txt)), which is GPL-compatible.
