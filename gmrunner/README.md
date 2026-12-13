# gmrunner — a GameMaker Studio 1.x runner (PC prototype)

Plays a GameMaker Studio 1.x game from **its own `data.win`** (bytecode
version 14). The goal is a Retro-Go core for the Game & Watch; this folder is
the PC prototype that proves the engine first. It is separate from the DosAT
core and its build.

**No game data is in this repository.** The user brings their own copy of the
game's `data.win`; nothing here ships or embeds any part of a game.

## Status

Validated against *Maldita Castilla* (Locomalito, 2012; arcade-cabinet
build, 288×216, 435 objects, 71 rooms, 1,779 code entries):

- all 44,373 instructions decode; the 101 engine functions it calls are
  implemented (`src/builtins.c`), none reported missing;
- boots through the arcade self-test, the intro, the title screen, the king's
  cutscene and the chapter map into level 1-1, where the player walks, jumps
  and attacks under a scripted input and the view scrolls with him;
- runs headless at several hundred frames per second on a PC.

Not yet: sound output (sounds are timed, not played), rotated sprites,
`draw_surface_*` (the application surface is the framebuffer), gamepads,
precise fidelity of event ordering and of collision edge cases. No timing
claim applies to the Game & Watch until the port exists.

## Build and run

```bash
make -C gmrunner
gmrunner/build/gmrunner /path/to/data.win --frames 3600 --every 300 \
    --out /tmp/frames --press 3100:z --press 5200:right:900 -v
```

`--press FRAME:KEY[:LEN]` holds a key for LEN frames (default 6); KEY is
`left/right/up/down/enter/esc/space`, a letter, or a vk code. Every
`--every` frames the framebuffer is written as `frameNNNNN.png`.

## Tools (`tools/`, Python)

| script | what it does |
|---|---|
| `gmwin.py` | reader for `data.win` (bytecode 14): chunks, strings, sprites, texture pages, backgrounds, objects and events, rooms, paths, code, variable/function references. The reference the C loader follows |
| `disasm.py` | disassembles a code entry: `disasm.py DATA.WIN gml_Object_obj_player_Step_0`, or `--grep NAME` |
| `render_room.py` | draws a room's INITIAL state (no code runs) to PNG: the check that sprites, tiles and rooms are read right (needs Pillow) |

## Layout facts worth knowing (bytecode 14)

- Pointers are absolute file offsets. Name pointers point at the characters;
  **STRG entries point at the u32 length before them.**
- One 32-bit word per instruction: opcode in bits 31-24, operand types in
  19-16 / 23-20, a 16-bit value in 15-0. Push of int32/string/variable and
  every Pop and Call carry one more word, a double two.
- Variable and function references are patched chains: VARI/FUNC entries are
  12 bytes (name, occurrences, first address) and each referencing
  instruction's operand holds the distance to the next in its low 24 bits.
- Stack order: `x[i] = v` is `push v; push inst; push i; pop [array]`;
  `e.x` is `push e; push.v [stacktop]`; call arguments are pushed last-first;
  `with` is `pushenv` (to the `popenv`) and `popenv` (back to the body).
- `rem` is GML `div` (integer division), `mod` is `mod`.

## Code (`src/`)

| file | |
|---|---|
| `gm.h` | types |
| `data.c` | `data.win` loader |
| `vm.c` | values (refcounted strings, 2-D arrays) and the interpreter |
| `inst.c` | instances, events with inheritance, motion, paths, collisions (per-pixel masks), views, rooms, the frame loop |
| `builtins.c` | built-in variables and functions |
| `draw.c` | software renderer (scale, mirror, alpha, tint; tiled backgrounds; sprite fonts) |
| `main.c` | headless CLI |

`third_party/` holds `stb_image.h` and `stb_image_write.h` (public domain),
version in `STB_VERSION`, used only by the PC build to decode the texture
pages and write PNGs.
