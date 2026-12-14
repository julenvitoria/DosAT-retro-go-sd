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

The names of the `.dos` and of the folder must match: `MONKEY.dos` starts
`/dos/MONKEY/`. If the folder does not exist, the core creates it empty.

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
installed. The simplest way is to install them on the PC with
[DOSBox](https://www.dosbox.com/) and copy the installed folder to the card.

**Games on several floppies.** Install them, as above, or copy the contents of
every floppy into the same folder: nearly every game that asks for another
floppy looks for it in the same place. Changing floppies during play (the green
**`A:`** key of the on-screen keyboard) only exists in the `.dsk` core.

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
