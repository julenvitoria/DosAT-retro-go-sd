# Controls

*[Leer en español](controles.md) · Back to the [README](../README.md)*

## Buttons

Without `[gamepad]` in the `.cfg`:

| Button | PC key |
|---|---|
| D-pad | Arrows |
| A | Space |
| B | Enter |
| TIME | Esc |
| START | Y |
| SELECT | N |

START and SELECT only exist on the consoles that have them. Any button except
GAME can be changed in the `.cfg` (see [cfg.en.md](cfg.en.md)).

Always:

| Button | What it does |
|---|---|
| **GAME** | On-screen keyboard → mouse → close (each press moves to the next) |
| **PAUSE/SET** | retro-go menu: CPU speed (CPU Speed), quit… |
| **PAUSE/SET + left/right** | Volume |
| **PAUSE/SET + up/down** | Brightness |

## On-screen keyboard

It takes two rows at the top and two at the bottom; the game does not move.

- D-pad to move (held, it keeps going), **A** presses the key, **B** is
  Backspace, **TIME** is Shift.
- **Shift, Ctrl and Alt** stay pressed for the next key (green). Shift pressed
  twice locks (red, like Caps Lock); a third press releases it.
- The **`:`** key sends a colon in one go, without Shift.
- The green **`X`** closes the keyboard.

## Swapping disks

The green **`A:`** key of the on-screen keyboard opens the list of disks:
up/down picks, **A** puts it in place of the current one, **B** goes back. It
is for games and installers on several floppies.

The floppies are folders (`DISKS\DISK1`, `DISKS\DISK2`…) and the list is the
folders beside the one `mount a` names (see [discos.en.md](discos.en.md)).

## Mouse

From the on-screen keyboard, another press of GAME switches to the mouse: the
D-pad moves the pointer, **B** and **A** are the left and right buttons and
**TIME** goes back to the keyboard. The buttons are shown at the top for three
seconds and then go away, so the game has the whole screen: the mouse stays on
until GAME is pressed again, and `MOUSE OFF` says it is closed (`GAMEPAD` when
the `.cfg` has `mouse = on` and the D-pad keeps moving the pointer).

To play with the mouse all the time it is easier to set it in the `.cfg`
(`mouse = on` in `[gamepad]`): the D-pad moves the pointer without opening
anything.
The on-screen keyboard's mouse mode only works if the `.cfg` says
`mouse = on` (without it the game sees no mouse at all). For a game played on
the D-pad that uses the mouse only in its menus, set `mouse = on` and bind the
D-pad too (`up = up`, `down = down`, `left = left`, `right = right`): the D-pad
stays the arrows and the mouse is used from the on-screen keyboard.

With `mouse = both` the D-pad does both at once: it sends the arrows and moves
the pointer. It is for games that read the mouse in the menu and the arrows while
playing, never both together (Supaplex): add `a = click` and there is nothing to
open.

More detail: [input/03-onscreen-keyboard.md](input/03-onscreen-keyboard.md).
