# Preparing the games

*[Leer en español](discos.md) · Back to the [README](../README.en.md)*

Each game goes on the card as **a folder holding its files**, as they are, in
`/dos/`, and **a `.dos`** with its name in `/roms/dos/`, which is what shows in
retro-go's list. The folder is the game's `C:` drive: whatever it saves
(saved games, settings) is written there, as ordinary files.

## Step by step

1. Copy the game's folder, already installed (see below), to the card as
   `/dos/MONKEY/`. Whatever is inside becomes the root of `C:`.
2. Find out the name of the program that starts the game (`MONKEY.EXE`,
   `DUNE2.EXE`, `GAME.BAT`…).
3. Create `/roms/dos/MONKEY.dos`, a text file with at least:

   ```ini
   [autoexec]
   MONKEY
   ```

   The other options (buttons, speed, sound) are in
   [Configuring a game](../README.en.md#configuring-a-game-cfg) and in
   [cfg.md](cfg.md). If the folder already has an `AUTOEXEC.BAT` that starts
   the game, the `.dos` can be empty.

The `.dos`'s name decides: it is what shows in retro-go's list and the name of
the folder the game sees as `C:`. `MONKEY.dos` starts `/dos/MONKEY/`, and
`MONKEY ISLAND 2.dos` starts `/dos/MONKEY ISLAND 2/` (spaces are fine). If the
folder does not exist, the core creates it empty.

**Each game sees only its own folder.** To it, `C:\` is `/dos/MONKEY/` and
there is nothing above it: it cannot read or write another game's folder, nor
the rest of the card. The same goes for what an installer installs, which
always ends up inside that folder.

## File names

Inside the folder, files and subfolders need **DOS (8.3) names**: up to 8
letters, a dot and up to 3 more (`MONKEY.EXE`, `000.LFL`, `SAVEGAME`). Games of
the time already come like that. On an exFAT card long names have no short
version, and the game would not see them.

## Which program starts

In this order:

1. The one the `.dos` names in `[autoexec]` (see [cfg.md](cfg.md)). If the
   game is in a subfolder, put `cd \FOLDER` first.
2. The one the game folder's `AUTOEXEC.BAT` names. `cd`, `md` and a line with
   the program are understood; `CAT` looks for `CAT.COM`, then `CAT.EXE`.

## Special cases

**Games with an installer.** Many games came compressed and had to be
installed. You can install them on the PC with [DOSBox](https://www.dosbox.com/)
and copy the installed folder, or **install them on the console**:

1. Copy each floppy into a folder inside the game's:
   `/dos/GAME/DISKS/DISK1/`, `/dos/GAME/DISKS/DISK2/`…
2. In the `.dos`:

   ```ini
   [autoexec]
   mount a DISKS\DISK1
   a:
   INSTALL
   ```

   The installer sees the first floppy on `A:` and installs to `C:`, the
   game's folder.
3. When it asks for another floppy, press the green **`A:`** key of the
   on-screen keyboard and pick `DISK2`.
4. When it is done, change the `[autoexec]` to start the game (for example
   `cd \GAME` and `GAME`). The `DISKS` folder can then be deleted.

From a CD it is the same, with the image mounted (see below), `d:` instead of
`a:` and no `mount a`.

**Games on several floppies.** Install them, as above. Those with no installer
that ask for another floppy during play: either copy every floppy into the same
folder (nearly all of them look in the same place), or put them in folders
`DISKS\DISK1`… with `mount a` and swap them with the **`A:`** key.

**CD games.** Two ways:

- Copy into the game's folder everything it uses from the CD. Games that can
  read it all from the hard disk work (for example the "talkie" versions of
  Monkey Island 2 or of Indiana Jones and the Fate of Atlantis).
- Or put the CD image (`.iso`, or `.cue` + `.bin`) in the game's folder and
  mount it from the `.dos` with DOSBox's own line:

  ```ini
  [autoexec]
  imgmount d C:\CD\GAME.iso -t iso
  GAME
  ```

  or with `[cd]` and `image = CD/GAME.iso`. The game sees a `D:` drive, and
  everything the game needs stays in its folder. There is no CD music.

**LucasArts games on floppies.** `scripts/lucasarts_unpack.py` takes the files
out of the install floppies without installing (see
[TOOLING.md](../TOOLING.md)).

## Games you already have as `.dsk`

Up to version 0.2.2 each game was a `.dsk` disk image. To turn one into a
folder, on the PC (it needs **Python 3** and **mtools**: `sudo apt install
mtools` on Debian/Ubuntu, `brew install mtools` on macOS, WSL on Windows):

```
python3 scripts/dsk2dir.py SD MONKEY.dsk --cfg-dir FOLDER_WITH_THE_CFGS
```

It leaves `SD/dos/MONKEY/` and `SD/roms/dos/MONKEY.dos` (with `MONKEY.cfg`
inside, if it is in `FOLDER_WITH_THE_CFGS`): copy `SD` to the root of the card.
Several `.dsk` at once: put them all after `SD`.

Without mtools, any program that opens floppy or hard-disk images (7-Zip, for
example) can take the files out by hand. The `.cfg`, renamed to `.dos`, goes
to `/roms/dos/`.
