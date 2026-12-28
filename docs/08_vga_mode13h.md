# VGA mode 13h, the firmware ABI change it needed, and where memory now lives

320x200x256, linear, one byte per pixel at guest `A000:0000`, 64,000 bytes.
Row `y` at `y * 320`. No banks, no interleave, no planes, no CRTC start
address. It is byte-for-byte the format of our LUT8 framebuffer, which is why
it is the 256-colour mode worth building first and why the blit is 200
`memcpy`s.

Companion reading: `references/8086tiny/docs/video/10-mode-13h.md` (the mode),
`15-mode-y.md` (unchained 13h, NOT built here — see the last section),
`12-vga13-direct-scanout.md` (the cache arithmetic this design leans on).

## 1. Why this needed a firmware change

`STATUS.md` used to list mode 13h as **undisplayable, not merely tight**, and
that was correct. `lcd_set_clut(clut, count)` clamps `count` to
`LCD_CLUT_CACHE_MAX = 32` and then writes a 40%-darkened **twin** of entry `i`
at `count + i`, because retro-go's overlay dims the screen by OR-ing
`LCD_DARKEN_BIT = 0x20` — a fixed +32 — into every framebuffer byte. The
staging array is 68 entries (32 cart + 32 twins + 4 overlay theme).

256 entries cannot be expressed in that model at all: the twins would need
**512 hardware slots against the LTDC's 256**. Raising the cap is not a bigger
buffer, it is an impossibility. So a 256-colour mode has to own the whole
table, and the only question is where the copy lives.

The firmware change is therefore a second entry point, not a bigger cache:

```c
void lcd_set_clut_ext(const uint32_t *clut, uint16_t count);   /* count <= 256 */
```

It takes a **caller-owned** array and costs the firmware 4 bytes of state
(`ext_clut`, `ext_clut_count`) instead of the ~1.8 KB of DTCM a 256-entry
`active_clut[]` would need — and DTCM is firmware's and tight. `clut_push()`
re-pushes the external palette instead of the cache, so an overlay theme change
cannot stamp `active_clut[0..67]` over the guest's first 68 colours.
`lcd_pack_color()` searches the external palette too, so menu colours still
resolve to a real nearest match rather than to a stale CGA index.

Exposed to external cores as **one appended ABI op**:

```c
GW_LCD_SET_CLUT_EXT = 11,   /* a=(uintptr_t)clut*, b=count */
```

Appended after `GW_LCD_BACKLIGHT_SET`, so cores built against an earlier v2
header are unaffected. **No version bump**: v2 is unpublished and already
appends freely.

The `gw_lcd.c` / `gw_lcd.h` half is a hand-application of the user's own commit
`ba73090b6` "video: VGA mode 13h -- firmware-side palette and blit"; the
`dos_video.c` and 8086tiny-submodule halves of that commit belong to a
different core and were deliberately left behind.

### The accepted caveat: `LCD_DARKEN_BIT` stops working

`odroid_overlay_darken_all()` ORs `0x20` into every pixel. Under a full-range
256-colour palette that maps a pixel to an **unrelated guest colour** rather
than to a dimmed one, so **retro-go's menu backdrop shifts colour instead of
dimming** while a 256-colour mode is up. The menu box and its text are drawn
*after* the darken pass and are unaffected, so the menu stays readable.

(The firmware of 2026-12-22 darkens through a map of nearest colours instead;
what is left of the problem is in the next section.)

This is agreed and documented rather than solved. `gnw-doom` tried to fix it
with a bit-5-invariant palette; that collapses the palette to 128 entries and
mangles about half the colours. **Do not repeat it.**

The core hands the table back automatically: leaving 13h pushes the 32-entry
`GW_LCD_SET_CLUT` path again, and `tests/test_video.py` asserts exactly that —
`x86_video_clut256()` must return NULL outside a 256-colour mode, or the
firmware would keep a core-owned table that the overlay then draws through.

### RETRO-GO's nine colours (2026-12-25)

While its bars (volume, brightness, the box of a flash copy) or its menu are up,
the firmware stamps its theme over entries **64..72** of the table
(`LCD_OVERLAY_CLUT_BASE`, `_MAX`; 64..70 before 2026-12-22), and under the menu it
draws every pixel through a darken map except those nine. In a 256-colour picture
they are the guest's: Doom keeps skin and browns there, and they turned into
green, yellow, white and black dots while a bar was up (the owner, 2026-12-25).
Since 2026-11-04 the core had redrawn those pixels in their nearest other colour,
but in mode 13h only. Doom is Mode Y, and nothing covered the menu: every core up
to v0.3.10 does this, and `tests/test_hud_retrogo.py` fails on it.

Now the nine colours **move** (`hud_pick()`, `x86_video.c`). The nine entries with
the closest twin in the palette give theirs up: their pixels take the twin, the
table shows the colours of 64..72 in the places left free, and pixels 64..72 are
drawn there. What it loses is the distance to those twins, not to the nine's
neighbours; the worst of them, in RGB of 0-255: Doom and Doom II 4 (it was 33),
Heretic 6 (12), Hexen 6 (22).

| | |
|---|---|
| A ladder | Pixels and table do not change together, and either may be first (below). `OFF, VACANT, TABLE, ON` (`X86_HUD_*`), one rung a paint, up and down: each picture is right through its neighbours' tables. `hud_checks()`, `tests/test_video.py`. |
| The menu | Table first, then the picture (`hud_slots_now()`): `core_repaint()` is called with the bars already stamped. |
| 45 turns more | The state stays after the bars go: `lcd_setup_framebuffers()` stamps the theme too (the way back when the second buffer cannot be lent), and the volume keys must not turn it on and off. |
| One panel buffer | (`vsync_lock = 2`, Doom.) A staged table reaches the panel only behind an `lcd_swap()`, and a core with one buffer has nothing to swap: the theme STAYED after the bar had gone. `hud_unflushed` pushes once more. |
| What it costs | ~0.7 ms a paint while a bar or the menu is up (an estimate, not tier 3), and ~1.6 ms when the palette changes meanwhile. Nothing otherwise. |

**When a staged table lands.** The firmware writes it in the LTDC's reload
interrupt, which it enables in every `lcd_swap()` and disables in the handler. If
a reload ever happens with it disabled, its flag stays set: from then on the
handler runs the moment the NEXT swap enables it, before that swap's vblank, and
never catches up. The table is then a whole refresh ahead of its picture. Under
gwemu it depends on how the boot went (v2.0.0 and the firmware of November do it);
the console has the same code. The first version of the move asked for the table
with the picture and showed one frame of wrong dots there, in 13h with two
buffers. The console's firmware of December hid it from the test: it reads an
empty battery under gwemu, whose warning keeps the nine moved all the time.

**A screenshot of the console did not show this fault.** `console_play`'s capture
painted 64..72 with the core's own palette unless told that the menu was up; the
panel had the theme's. It paints them as the theme's now whenever the core has moved
its own away (`x86_hud_drawn`), so a pixel left behind would show. To judge a core
older than this, use gwemu's screendump, which has the firmware's own table
(`test_hud_retrogo.py`), or a video of the console.

### The bars with one panel buffer (2026-12-25)

The owner, on Doom: hold PAUSE/SET, press the volume more than once, and the bar
and the game stand still until it is let go; then a few black flashes. Old, not
from the move above: v0.3.10 does it too. All three are in `src/main.c`.

| What was seen | Why | Now |
|---|---|---|
| Bar and game frozen | `slow_paint_skipping` is decided with one buffer only. `single_leave()` (PAUSE/SET down) left it as it was, and a Mode Y title caught between two flips owed no paint for ever. | `single_leave()` clears it. |
| Black as the key goes down and after it goes up | `lcd_setup_framebuffers()` blackens both buffers and drops the panel's table. | Neither switch calls it: the picture goes into the buffer about to be shown, then one swap. `mpu_fb_back()` puts the firmware's own MPU regions back. |
| Black when the bar goes | One second after the key the firmware takes the bar down and clears the draw buffer twice, which with one buffer is the panel. | `hud_slots_poll()` takes it down 100 ms before; the next paint is of the whole screen. |

### The picture beside a save

`odroid_system_emu_screenshot()` writes 76,800 indices and **32 colours**
(`LCD_SCREENSHOT_CLUT_ENTRIES`). The launcher draws 0..31 with them, 32..63 as
the same at 60 %, and 64..255 BLACK, so a 256-colour picture came out blue and
black. It is the format, so it happens to any core with more than 32 colours.

`ss_picture()` is the screenshot callback: it draws the picture again in the back
buffer in 32 colours and their 60 % twins, chosen for that picture, and leaves
their table for the firmware to read; the game's table goes back with the next
paint. Over console captures of Doom, Hexen and Heretic the result is 2-3 of 255
away from the original.

**Two lists, two sizes** (the owner, 2026-12-26: black inside the game). In LUT8 the list that Reload opens
takes a file of 76,800 or 153,600 bytes, and the firmware's own has 76,864: it drew nothing, in every version
up to v0.4.0. The launcher takes 76,864 and 153,600. So `ss_thumbs_fix()` makes each picture over as RGB565,
153,600 bytes: a frame after the save, and at a title's start for what is left in the old size ("Save & Quit"
does not come back to the core; saves of before). Written beside it and renamed, so a full card leaves the old
one. `x86_thumbs_made`, `x86_thumbs_ms`.

It works on the STACK, 256 pixels at a time. The first version (2a52529) took `ss_borrow()`'s buffer, which on
the console is the AHB block: a save and a load may, because they take it back from the pager first, and a frame
later it is the guest's frames again. It left 6 KB of picture in them, and Prince of Persia stood still after
every save until that save was loaded. `tests/test_hud_retrogo.py`, `own`, looks for the picture in the block.

- With ONE save Reload loads it and shows no list.
- The list looks for the nearest of 256 colours for each of 76,800 pixels and reads no button meanwhile:
  **0.87 s a slot on the console**, and making a picture over 0.16 s (tier 3, Prince of Persia, 2026-12-26;
  under gwemu 1.5-3.5 s and 1.9 s, where a short press is lost). The first tool said 12 s: it read the
  whole panel in a loop, and every one of those reads halts the CPU.
- Proof: `menu_tour.py WOLF3D --two --gwemu` (RETRO-GO 2.0.0), and `test_hud_retrogo.py` reads the file.

## 2. What the core does

| Piece | Where |
|---|---|
| Mode table entry `{ 0x13, VM_VGA8, 40 }`, refusal when unbacked | `x86_video.c`, `vmodes[]` / `vmode_find()` |
| The blit — one copy of 64,000 bytes into the letterbox; row by row when the CRTC was moved (below) | `x86_video.c`, `vga13_blit()` / `vga13_panned()` |
| DAC (ports `0x3C6`-`0x3C9`), 6-bit storage, 6→8 expansion | `x86_video.c`, `x86_vga_dac_*` |
| Port dispatch | `x86_io.c` |
| `INT 10h AH=10h` AL=`10h`/`12h`/`15h`/`17h` | `x86_bios.c` — **calls the same DAC**, so there is one palette model, not two |
| 256-entry CLUT push / withdraw | `src/main.c`, the frame loop |

Three things are worth stating because each is a failure that hides:

- **The DAC cannot be a port latch.** `0x3C9` is a *stream*: a game writes the
  index once to `0x3C8` and then 768 consecutive bytes, three per entry,
  against a counter that auto-increments after every third. Modelled as "the
  last value written is the state", 767 of those 768 are lost and the entire
  screen comes out one colour — while the pixel *indices* stay perfect, so a
  blit test cannot see it. `tests/test_video.py` streams the palette through
  the real ports for this reason.
- **Values are stored as the guest wrote them**, 6 bits per channel, because
  read-modify-write fade loops read the DAC back. The consumer expands with
  `(v << 2) | (v >> 4)`, so 63 maps to 255 rather than 252 — a plain `<< 2`
  leaves every white 1.2% grey and every fade-to-white short of it.
- **Nothing is added to the store path.** The aperture is linear, so the blit
  reads it once per frame. That is the whole reason this mode is cheap and the
  planar modes are not, and it is why Mode Y is not in this commit (§4).

`x86_vga13_ok` is the witness: mode 13h with no aperture is **refused and
logged** like any other unrenderable mode (event tag 5), rather than adopted so
the guest can draw into the open-bus filler.

### A chained picture that does not start at A000:0 (2026-12-17)

The CRTC's Start Address (0Ch/0Dh), Offset (13h) and Line Compare (18h, with
bits in 07h and 09h) decide what a chained 13h screen shows, exactly as they do
for an unchained one; only the CPU's side of the memory is different. The blit
read them on the unchained path alone and painted 64,000 bytes from offset 0
for every chained title.

The Legend of Kyrandia's intro is drawn for them: the island in memory rows
0-63, the sky in 91-199, start 1950h (row 81 -- the register counts units of
four bytes here) and the split at picture row 112. On the panel it was the
island on top, a black band, and the sky with the Westwood logo under it. The
start and the split then move together for the pan down to the island.

`vga13_panned()` paints row by row whenever one of the three is not what the
mode set leaves; otherwise the path is the same single copy as before. A row
can run off the end of the 64 KB aperture and wraps. `x86_vga13_pans` counts
the paints that took it: 0 = the title never moved its picture. It is cold code
in RAM_UC and costs no guest frame. Kyrandia's logo screen: 57 paints a second
on the console. `tests/test_video.py` has the arm (Kyrandia's own registers, a
start past the wrap, a split alone, 640-byte rows), and it fails on the blit as
it was.

## 3. Memory — what moved, and the belief that was wrong

Three allocations changed homes. Two of them were justified by a claim about
the MPU that **is not true of this firmware**.

`src/main.c` used to say the LCD bonus pool is uncached, and kept VRAM out of
it on that basis. Read out of the firmware source instead:
`mpu_set_lcd_pool_uncached_range()` covers **exactly the framebuffer
footprint** — 154 KB in LUT8 — and its own comment says everything past it
"defaults to Normal cacheable, which is what we want for the LCD bonus area".
The uncached window is the two framebuffers. **The bonus area above them is
cached AXI, the same memory class as RAM_EMU.**

That matters because
`references/8086tiny/docs/video/12-vga13-direct-scanout.md` prices emulated
VRAM behind a strongly-ordered region at ~5.4-6.5 cycles per guest **byte
store** — 4x the blit it would save. Had the old belief been true, putting the
13h aperture there would have been actively wrong rather than a trade.

### The bonus pool, now one map in one place

153,600 bytes, carved by fixed offsets (`BONUS_*_OFF` in `src/main.c`). It is
not an allocator and does not need to be: every consumer is known at build time
and none is ever freed. The offsets used to be open-coded `4096`/`8192` at four
call sites.

| Offset | Bytes | What |
|---|---|---|
| 0 | 4,096 | open-bus filler, aliased over 0xA0000-0xFFFFF |
| 4 K | 4,096 | BIOS identification page at 0xFF000 |
| 8 K | 65,536 | **VGA mode 13h aperture at 0xA0000** |
| 72 K | 2,048 | mode 13h host palette (768 B DAC + 1 KB ARGB CLUT) |
| 74 K | 32,768 | **CGA VRAM at 0xB8000** (moved out of RAM_EMU) |
| | **108,544 used, 45,056 free** | |

Free space is deliberately left **contiguous at the top**: the next thing that
wants it is a VRAM arena that can balloon for an EGA mode and shrink again.

64 KB and not 64,000: `0xA0000-0xAFFFF` is sixteen whole 4 KB fold pages, so the
mapping needs no partial page and no special case against the filler aliases.
The aperture is mapped **always**, not on the mode set, because a guest may
write pixels before it switches.

### The sector cache moved to the AHB heap

The `.dsk` window cache (4 x 16 KB) is now `GW_MEM_AHB`, not the bonus pool.
This is **not** primarily about making room:

- It is a **disk staging buffer**, and AHB is D2 SRAM — the only SRAM DMA1/DMA2
  can reach (they cannot touch DTCM). That is where it has to live the day
  SPI1's polled `HAL_SPI_TransmitReceive` becomes a DMA transfer, which is the
  asynchronous-completion fix `STATUS.md` names as the deeper answer to the
  stutter.
- `GW_MEM_AHB` is the **only ABI pool with a real `free()`**. ITC/RAM/DTC are
  bump allocators that can never hand anything back.

Measured on the target: it lands at `0x30005DF8`, inside AHB SRAM
(`_heap_start = 0x30005DC0`, `_heap_end = 0x3001E000`, so ~98 KB of heap
exists), `x86_disk_cache_ok = 1`, and TOPBENCH's **115 guest reads → 7 backend
calls** is unchanged by the move.

Its free space is the one number that **cannot be read off a link map**,
because the AHB heap is shared with the firmware's own newlib allocations.
`disk_cache_mem` publishes the pointer for that reason.

### RAM_EMU

Mode 13h cost 2,896 bytes of core **text** (its data is all caller-owned), which
took headroom from +872 to **-2,024 bytes** — i.e. `guest_ram` would have
returned NULL, `core_ready` would have stayed 0 and the emulator would simply
never have started, with no message. Moving the 32 KB of CGA VRAM to the bonus
pool took it to **+30,728 bytes**.

Measure it after any change to the core:
`arm-none-eabi-nm build/core/dos_core.elf | grep __CORE_BSS_END__`.

## 4. Mode Y (unchained 13h) and EGA 0Dh — BUILT

Wolfenstein 3-D runs in Mode Y, not chained 13h: Sequencer index 4 bit 3
(Chain-4) cleared, four planes at 80 bytes per scanline, page flips through the
CRTC start address at `0x0C`/`0x0D`. It is now implemented, together with the
0Dh planar path it shares a write pipeline with.

This section previously listed three missing subsystems. All three exist:

| was missing | is now |
|---|---|
| a store-side hook | `VGA_ST` in `cpu_exec.S` driving `x86_vga_planar_store()`, plus the aperture's FOLD TRAP for the read side |
| a Sequencer/CRTC register file with effects | `x86_io.c`'s register file, which was already a faithful store, now feeds `x86_video_planar.c` through `x86_video_planar.h`. Nothing is duplicated |
| page storage that does not exist | it still does not exist. Pages are FOLDED. See "what that costs" below |

The de-interleaving blit is nearly free, as this section always said:
`4*(y*80 + (x>>2)) + (x&3)` is exactly `320*y + x`, so at the standard geometry
the correct de-interleave *is* the linear read. `vga13_blit()` gained only a
per-row source offset; the chained path is byte-identical and
`tests/test_video.py` asserts that.

### Where the code is

| what | where |
|---|---|
| the adapter: cell lookup, latches, four write modes, the page fold | `x86_video_planar.c` |
| the interface, and the rule that no state is held twice | `x86_video_planar.h` |
| register writes with an effect; the word-`OUT` split | `x86_io.c` |
| the blits, the arena claims, the mode table | `x86_video.c` |
| present-on-page-flip | `src/main.c`, `x86_video_page_flip()` |
| the tier-1 evidence | `tests/test_video.py`, `scripts/run_planar_controls.py` |

### Presentation: WHEN the screen is painted — a PORT, after four inventions

This is `references/dos_port_prior/dos_video.c:1529-1656` transcribed, and
`references/8086tiny/docs/video/15-mode-y.md` §4 item 4 is its rationale. The
whole model:

* **The guest's page flip presents the screen.** A CRTC display-start change is
  the guest saying "the page I was displaying is complete", and with every page
  aliased into one page of storage that is the only instant it is known good.
  `x86_vga_planar_start_write()` (`x86_video_planar.c:~700`) calls
  `x86_video_page_flip()`, weak in the core and overridden by the frame loop
  (`src/main.c:1635`) — the same weak-symbol shape `dos_video.c` uses.
* **BOTH LCD buffers are painted there** (`modey_paint_both()`,
  `src/main.c:1610`). Not defensive: the frame loop swaps unconditionally, so a
  one-buffer paint makes the panel alternate between this frame and the last.
  `dos_video.c:1544-1545` paints both for the same reason, and `dos_osk.c`
  documents the same failure for its letterbox bars.
* **The frame after a flip the loop paints nothing**, and the idle count
  restarts.
* **After `X86_MODEY_IDLE_FRAMES` (8) frames with no flip the hold is
  ABANDONED** and the loop paints every frame, exactly as every other mode does.
  ~130 ms at 60 Hz. This is `DOS_MODEY_IDLE_FRAMES` and it is an **anti-freeze
  escape hatch and nothing else**.

**What this deliberately does not do**, and it is the point: it makes no attempt
to infer whether the guest has finished drawing. **Nothing observable separates
"quiet because the frame is finished" from "quiet in the middle of a frame."**
A title slower than 8 loop frames per flip therefore **tears** — the reference's
own stated, accepted trade (`15-mode-y.md` §4: "the visible artefact is
TEARING"). `x86_modey_mid_draw` / `_max` count it rather than pretending it is
gone.

`-DX86_MODEY_PRESENT_ON_FLIP=0` is the reference's `-DDOS_MODEY_PRESENT_ON_FLIP
=0`: no hold, paint every frame, the pure tearing model. It is the FLIP arm of
`scripts/run_planar_controls.py`.

#### What this replaced, and why the record is kept

Four rounds of **local invention** stood here, none of them in the reference:

| round | rule | what it fixed | what it broke |
|---|---|---|---|
| 1 | an 8-frame timer | nothing (it *was* the artefact) | blitted mid-redraw |
| 2 | "a quiet page is a finished page", + a 60-frame staleness bound | the menus | gameplay: a raycaster is never quiet, so only the bound fired, mid-redraw |
| 3 | a doubling back-off on both | gameplay | the intro froze ~0.5 s — "it freezes the image and then jumps to where you tried to get to" |
| 4 | a measured in-frame-gap window, with `modey_flipper` decay | the intro | **visible flickering on hardware**; reverted at `a465f09` |

Each round fixed the previous round's bug and introduced another, because each
was built on the inference the reference explicitly does not make. The ported
policy is **328 bytes of `RAM_EMU` smaller and 612 bytes of text smaller** than
round 4, and `x86_video_planar.c` lost ~420 lines.

Gone with them: `x86_modey_stale_paints`, `x86_modey_inframe_gap`, and the
`TIMER` / `QUIET` / `BACKOFF` negative controls, which were controls for those
inventions.

#### How it is graded

`tests/test_video.py --present-only` drives `x86_video_modey_paint_due()`
directly against modelled guests — no LCD, no CPU, no timing — because "which
frames are painted" is not a pixel question: the suite was at 64000/64000 with
every one of the four defects above shipping. Five arms:

| arm | guest | asserted |
|---|---|---|
| 1 | flips every 20 frames, stores in every one | **0** paints inside the 8-frame hold; exactly 118/200 loop paints (19 before the first flip + 9 x 11); 99 counted as mid-draw — the tearing, measured |
| 4 | flips every 5 frames — faster than the hold | the loop paints **exactly never**; this is what `PRESENT_ON_FLIP=0` fails |
| 6 | a level, then a guest that stops flipping and draws an intro in pieces | first reveal within **9** frames, and 52 of the next 60 painted — an intro is revealed *as it draws* |
| 2 | a menu: 4 frames drawing, then quiet, never flips | painted on all 4 drawing frames and all 30 quiet ones; **no state accumulates** to suppress a later screen |
| 3 | stores forever, never flips | 180/180 — not a frozen screen |

Arm 2's second half is not an efficiency question. It is the assertion that
nothing is learned and carried forward, which is exactly how each invented rule
regressed the one before it.

#### The witnesses

`x86_vga_planar_lost` used to lump three unrelated discards into one number, and
**18,944 measured on hardware could not be attributed to any of them**. It is
split now, because the reference's account of this region is a *per-region*
measurement and one lump sum cannot be compared with it:

| counter | what |
|---|---|
| `x86_vga_modey_lost_cache` | a store at or above `0xE300` — past the 8,192 off-screen offsets that exist. The reference measured this region as **cold and one-off** and a 48 KB cache gave a byte-identical frame, so a number here that keeps **climbing during gameplay** contradicts the reference and is the first thing to look at |
| `x86_vga_modey_lost_tail` | a page's rows 205+ (offsets 16,384..stride-1 of each of three pages): 768 per full pass, never displayed by construction |
| `x86_vga_modey_lost_nocache` | the arena **refused** the cache block, so the whole `0xC300..0xE2FF` region is being thrown away. A configuration failure, silent without this counter |
| `x86_vga_modey_cache_offs` | plane offsets of cache actually claimed — `0x2000` when live, **0** when refused. The one read that settles "is the `0xC300` cache genuinely there" |

### The arena arithmetic that actually held

Modes are mutually exclusive, so the peak demand is the largest mode and not the
sum. Against a 143,360-byte arena with CGA (32,768) and the 13h aperture
(65,536) held, 45,056 bytes are free, and one 32,768-byte block serves either
planar mode — 12,288 to spare, whichever is up:

* **Mode Y**: the 64 KB aperture *is* the plane storage (one aliased page,
  16,384 plane offsets x 4 = 65,536). The arena block is the OFF-SCREEN cache at
  `0xC300`, 8,192 plane offsets, claimed under `X86_ARENA_ID_SPARE`.
* **0Dh**: the aperture's bottom 16 KB is the CPU read shadow, and the arena
  block is the planes — 8,192 offsets, a 32 KB card, under `X86_ARENA_ID_EGA`.

`vmode_find()` gates 0Dh on `x86_arena_would_fit()`, so the mode is REFUSED
before it is adopted rather than accepted and not rendered, and the refusal is
loud: `x86_video_mode_log` tag 5 plus `x86_vga_ega_refused`, with
`x86_arena_deficit` holding the byte count.

### The aperture is a FOLD TRAP, not a range check (Queue B3)

The read side used to be `VGA_LATCH`: `LDR cpu->vga_base` + `SUBS` + `CMP` +
`IT/STRLO`, five instructions at **47 load sites**, executed by every title
whether a planar mode was armed or not. It is gone. While a planar mode is
armed the sixteen fold entries covering `0xA0000`-`0xAFFFF` hold
`X86_FOLD_VGA_K` = `0x80000000 | host - 0xA0000`, so an aperture access comes
out NEGATIVE and trips the `ADDS`/`BMI` that every guest access already runs.
A non-planar title now pays **nothing** for the aperture.

The three trap causes stay separable by ONE unsigned compare with no scratch
register and no table load, because their encodings are ordered: fold miss
`0x80000000+lin` (lin < 16 MB), NOR `0x9xxxxxxx`, aperture `>= 0xA0000000`
(host is `0x2xxxxxxx`, so the tag lands in `0xA0000000`-`0xBFFFFFFF`). Arming
refuses the sentinel rather than installing a colliding one if the aperture is
not in AXI/DTCM (`X86_FOLD_VGA_OK`), and `x86_vga_fold_trap_refused` says so.

**The store side is UNCHANGED and that is not an oversight.** The trap fires at
pointer RESOLUTION, where neither the stored value nor the operand size exists;
`VGA_ST` is per-site and has both at assembly time. The trap stub therefore
hands the site the untagged pointer and `VGA_ST` completes the store exactly as
before. A read-modify-write site asks for `MEM_GET_PTR_RMW`, which is the write
trap *with* the latch record — a pure store must never record the latch, or the
`mov al,[si] / mov [di],al` copy would latch from its own destination.

**Two things this cost, both found by running it:**

1. **Every C-side walk of the fold table must strip the tag.** `x86_fold_ptr()`
   in `x86_cpu.h` is that walk. The pager's slack prime
   (`x86_pager.c`, "prime the slack from the neighbour") dereferences the
   NEIGHBOUR's fold constant, so faulting in guest page `0x9F` dereferenced
   `0xA4xxxxxx` and **hard-faulted Wolfenstein 3-D**, with the tier-1 suite
   entirely green. The seam's neighbour pull and push-back are the same shape.
2. **`x86_map_fixed()` over `0xA0000` silently disarms the trap**, because the
   trap IS a fold entry: a mode set or an arena re-claim maps the aperture
   afresh. It calls `x86_vga_planar_fold_refresh()` now.

Cost: **+608 instructions / +2,184 B of ITCM** (48,016 -> 50,200), all of it in
out-of-line stubs that only an aperture access executes, against five
instructions removed from the inline path of every guest load in the
interpreter. Negative control: `-DX86_VGA_FOLD_TRAP=0` never installs the
sentinel; `tests/test_video.py`'s Mode Y arm then reports `latch=6000/6000`
misses and fails with 16,000 of 64,000 pixels wrong in the latch-copy band.

### What it does NOT yet buy, and what would

Queue B4 wants the 64 KB aperture back: in 0Dh the aperture is only a **read
shadow** (its bottom 16 KB) and the planes live in the arena, so if a read were
SERVED BY THE TRAP -- `ega_read_byte()` into an eight-byte staging buffer,
which is the widest thing one folded pointer is ever read through -- the 65,536
bytes would be free for the EGA card. That is 77,824 + 65,536 = **143,360 B =
35,840 plane offsets**, against the 28,160 (start 15,360 + 200 rows x 64)
Keen 4's intro needs. **Keen's intro would fit, with 7,680 offsets to spare.**
The work is per-site: the trap must own the LOAD (its width is a property of
the site), which is the same fusion the store side needs and the same reason it
has not happened yet -- roughly half the store sites are shared tails where the
effective address is already dead. Mode Y is NOT affected: there the aperture
IS the plane storage.

### Two improvements over the reference, both from the hook's shape

1. **Latches are exact for PLAIN reads**, not only for read-modify-writes. The
   reference is a C interpreter whose read path never surfaced a plain load, so
   it could only latch from a store's destination. The aperture's FOLD TRAP
   records the last guest read in `cpu->vga_latch` at every load in the
   interpreter, so `mov al,[si] / mov [di],al` — the write-mode-1 block copy
   that is most of the reason to unchain at all — latches from SI, which is where
   the hardware latches from. Measured on Wolf3D: 107,721 latch reloads, **zero**
   misses through the setup and title screens.
2. **No save/restore dance.** `15-mode-y.md` §5 describes saving the aperture
   bytes a raw store is about to destroy and putting them back, because in Mode Y
   the shadow address IS plane storage. Our hook REPLACES the store, so the raw
   byte is never written and `dos_ega_wr_save[]` has no analogue here. Do not
   reintroduce it.

### What the fold costs — carried forward verbatim, because these are the record

A Mode Y page is still 64,000 bytes. Unchaining does not shrink a page, it makes
three more of them addressable. Two real pages is 195,072 B; a full card is
262,144 B. So every plane offset is folded into one page's worth of storage, and:

* **A page flip is a no-op; pages alias. The artefact is TEARING** — against the
  four-copy stacked-frame garbage a chained blit produces. Every Mode Y title
  redraws the whole frame each pass, which is why it double-buffers.
* **Data reads return the wrong plane in Mode Y.** There is no room for a read
  shadow, because the planes *are* the aperture, so a guest read of `A000:a`
  returns `aperture[a]`, i.e. plane `a&3` at plane offset `a>>2`. **Latch loads
  stay exact**, and latch copies are the idiom that matters; a title that reads
  pixels back for collision detection would not be served.
* **`0xE300` upward is discarded.** Measured on the reference: 2,688 of 59,616
  cache latch loads, all in one cold one-off region, and rebuilding with a 48 KB
  cache produced a **byte-identical frame**. 8,192 offsets is sufficient, not a
  compromise.
* **Do not fix the aliasing without bringing ~192 KB with you.** The sums above
  are the record that stops that being re-proposed.
* **Commander Keen 4's level backgrounds need a 256 KB card and are NOT fixable
  in this device's memory.** Its write high-water is plane offset 65,536, 97.2%
  of its latch copies source from beyond an 8 KB plane, and nothing between 8 KB
  and 64 KB per plane buys a partial picture — at 16 KB the frame is *worse* than
  at 8 KB. **0Dh gets Keen's banner and its menus, not its levels.**

Two further limits are ours rather than the reference's:

* **The default stride is a guess.** 16,640 (80 x 208) is what the one Mode Y
  title we have uses, and learning is too late for the furniture a title paints
  before its first flip. A title spacing pages 16,384 apart is displaced until it
  flips. The durable fix is a per-title `.dosmeta` hint.
* **The off-screen base assumes THREE pages.** A title that double-buffers and
  caches two pages up has its cache aliased onto page 3's storage. Nothing
  observable states the page count.

## 5. What WOLF3D actually does today — measured

It reaches video, it unchains, and it renders. This section used to say the
guest never got past a DOS-layer seek defect and that the screen was "black
before this change and black after it"; that is no longer the state.

Under gwemu, `scripts/probe.py --retrogo`, with the ROM preselected:

| counter | value | what it settles |
|---|---:|---|
| `x86_vga_modey_armed` | 1 | the guest cleared Chain-4 and we followed it |
| `x86_vga_modey_page` | **16,640** | learned from the guest's OWN flips, not assumed |
| `x86_vga_modey_flips` | 2 | CRTC display-start changes seen |
| `x86_modey_presents` | 2 | frames painted on a page flip rather than at a frame boundary |
| `x86_vga_planar_stores` | 136,168 | stores that took the adapter |
| `x86_vga_latch_loads` / `_miss` | 136,168 / 256 | latch reloads, and how many found no cell |
| `x86_vga_planar_lost` | 17,920 | stores past the fitted card, discarded rather than aliased |
| `x86_modey_fallbacks` | 3 | frames the LOOP painted, i.e. the 8-frame anti-freeze hatch firing |
| `x86_modey_flip_gap_max` | 14 | loop frames between two flips. **Above 8**, so this phase runs the hatch, which is correct: WOLF3D's signon and title screens draw straight into the page they are displaying and never flip, and the hatch is their only presentation path |

> These were captured under the round-2 policy. `fallbacks` and `flip_gap_max`
> carry over; `stale_paints` and `inframe_gap` no longer exist.

**16,640 is the whole design confirming itself against the real title.** It is
the id Galaxy engine's `SCREENSIZE`, it is what the reference measured, and our
core arrives at it from nothing but the distance between two display starts the
guest programmed.

`scripts/screenshot.py` through the menus shows the setup screen (the one whose
off-screen tile cache at `0xC300` produced a band of garbage across the top two
thirds of the reference's screen before that region got its own storage), the
title screen, the Options menu and the difficulty screens, all rendering
correctly. Gameplay itself is past the 60 s timeline cap at gwemu's ~3.0 M
insn/s — the level load does not finish inside it. That is a speed observation,
not a rendering one, and the counters above are the evidence that the pipeline
is live.

**gwemu is still not a witness for what the picture looks like on silicon**
(`15-mode-y.md` says the same, from the other direction — the reference saw a
black Wolf3D under gwemu with unmodified baseline sources). The pixel evidence
is `tests/test_video.py`, which compares all 64,000 pixels for chained 13h, for
Mode Y and for 0Dh against expectations computed host-side from the pattern, and
`scripts/run_planar_controls.py`, which requires four negative controls to fail
and the stride learning to work from a deliberately wrong default.

## 6. 2026-11-19..21: `REP STOS` in one call, and a read shadow that is rebuilt where it is read

### 6a. `REP STOS` into the aperture (`998e7fb`)

A STOS site's store hook is `x86_vga_planar_stos()`, which gets the flag word
as a fourth argument. It stores the trapping element exactly as
`x86_vga_planar_store()` does and then, under a `REP` with DF clear, stores the
elements `.str_exit` would have re-entered the handler for one at a time --
each through the same `x86_vga_planar_store()`, so mode and write class do not
matter -- and moves CX, DI, `rep_batch` and `pit_counter` by what those
elements would have. Its bounds are `.str_exit`'s own (the batch cap, a slice
budget that keeps one tick) plus a run that stays inside the 64 KB window and
DI's low word and a count with nothing above bit 15, so both address sizes
agree. WOLF3D clears ceiling and floor this way: 6.1% of its guest cycles,
5,195 a run. Console, 3+3: 17.0 -> 17.6 fps mean, with a run-to-run spread as
large as the gain.

### 6b. The 0Dh read shadow, lazily (`66ac6f5`)

**What it was.** A change of read state -- Read Map Select, read mode, colour
compare -- rebuilt the whole 64,000-offset shadow on the spot
(`ega_shadow_rebuild()`). Section 4 sized that at 1,242 cycles an `OUT` for
WOLF3D and left it. Another World reads its 0Dh pages back plane by plane,
hundreds to two thousand switches a second: on the console those scenes ran
100 K instructions a second with 70% of the machine inside the guest, the
slice regulator cut `max_slice` to its floor against the cost, and the title's
4,992 Hz IRQ 0 (divisor 239) got 650 ticks. From outside: frozen where the
game starts. A tick-spacing floor was tried first and made it WORSE (7 fps) --
the cost was never the tick plan.

**What it is.** `ega_shadow_changed()` marks the sixteen 4 KB granules of the
window stale (`x86_vga_ega_stale`, bit g) and points their fold entries at
`FOLD_INVALID`. An access to a stale granule then reaches
`x86_vga_slow_access()` by the path the flat card already uses:

- its first `EGA_STALE_PATCH` (24) accesses get the eight bytes they can
  reach made true IN PLACE, and the granule and its entry stay stale;
- one more rebuilds that granule's sixteen pages (`x86_vga_ega_fresh()`) and
  restores its entry, so a reader that keeps going stops trapping.

**The virtual card's table is no longer in the window (2026-11-21).** It sat in
the top 1.5 KB of the aperture (0xFA00..0xFFFF), so the shadow stopped there and
a guest READ up there returned the table's own bytes. Keen 4's display page
wraps through that range whenever it starts above 0xC800, and the masked sprite
draw (`and al,es:[di]`) then read garbage for those rows: a black box with white
fragments round the sprite, 6 to 9 captures of 24 while bouncing on the pogo, on
every core back to the oldest one kept. The table now comes from the AHB heap
(`x86_io_alloc`) and the shadow covers all 64 K; 24 of 24 captures are clean.
Without an allocator (tier 1) it stays in the aperture and the shadow stops at
0xFA00 as before. A savestate carries the table at the top of the aperture
(`x86_vga_ega_ss_save` / `_ss_loaded`), and the pointer to this session's block
lives in ITCM, which no image restores. Three hypotheses were disproved on the
way and are worth not repeating: the lazy shadow's 8-byte patches (a core
without them fails as often), the game drawing on the visible page (a counter
says never), and a stale shadow (a per-frame checker found 0 bad bytes in 39 M).
Eight captures per build was NOISE; twenty-four was a measurement.

Three things that are not optional, each found the hard way or by reading:

1. **Every access is patched, whatever its site declares.** `MEM_GET_PTR` is
   the WRITE trap, and XCHG, the ALU-to-memory forms and the string ops'
   destinations read through it. A draft that skipped store-declared accesses
   passed tier 1 and drew Keen 4's masked tiles black on the console.
2. **Read-modify-write stubs call `x86_nor_slow_rmw`** (same size as the call
   it replaces), so the latch record the inline stub makes is kept. A pure
   store must NOT record it -- that would break the `mov al,[si] / mov [di],al`
   copy.
3. **`x86_seam.c` freshens both granules of a straddle**, because the fold
   trap only sees the low one.

Without the fold trap a read never reaches C, so there the rebuild stays
eager. The mode set and the card re-seat rebuild everything and clear the mask.

**Measured, console, Another World untouched from launch, twice:** the scene
at ~40 s 0.10 M -> 1.8 M instructions/s; the start of the game 0.03 M -> 1.85 M
instructions/s, ticks 650 -> 4,992 of 4,992, host 25 -> 42 fps, and the game
runs on. Keen 4, Monkey Island, Loom and Rick Dangerous checked on the console
afterwards (the last three by the owner).

**Cost.** RAM_EMU crossed the `0x24062000` step: the guest pool is 156 frames,
not 157. ITCM had 24 B and RAM_UC 16 B, so there was nowhere else to put it.

## 7. Four Mode Y pages, not three (Dark Forces) -- 2026-12-03

**Symptom, on the console since the title first reached a level:** the panel
goes black for 0.4-1 s every three seconds or so, and the two status gauges
wink by themselves. Not the palette (no DAC write, no CLUT push in 40 s), not
the pager's policy, not the arena's loan, and present with one framebuffer or
two. `probe.py --panel` caught it: the buffer the LTDC scans is 100% one value
for exactly one guest page flip in four, while the guest runs normally.

**Cause.** Dark Forces is a Mode Y title (`x86_vga_modey_armed` = 1) whose
display start cycles 0x0000, 0x4000, 0x8000, 0xC000: FOUR pages of 16,000
offsets at a stride of 16,384. The model here is three pages plus an
off-screen cache from 0xC300 (§4). So the fourth page's rows were stored in the
cache -- which the blit will not show, painting black so a mis-learned layout
is visible -- and its first 768 offsets, below the cache's base, had no storage
at all (`x86_vga_modey_lost_tail`): the gauges.

**What did not fix it.** `[video] vga_pages = 2`: three real pages are still
three (35 blank samples of 150, and 34 pager frames gone). `vga_pages = 3`, the
flat card, is the right SHAPE -- four 16,384 chunks -- but costs 50 frames and
the title stops while loading its mission (`X86_EXIT_MEM_FAULT` at linear
0x8D415E; the flat card serves every aperture access through the fold trap,
and something in that path this title needs is missing. NOT chased.)

**The fix (`MODEY_PAGE4`, `x86_video_planar.c`).** When the learned stride is
exactly `X86_MODEY_PLANE` and the title has programmed a display start of
0xC000, the fourth chunk is a page that shares page 1's storage, exactly as
page 2 shares page 0's when it was not funded. Two buffers under four page
numbers is sound for a title that never draws into the page it is showing: 0
and 2 are never up together, nor 1 and 3. It costs no memory. The flag is per
arming and is dropped if a smaller stride is learned; a title that only CACHES
at those offsets never programs that display start, so its cache stays one.

| DARKF in a level, console, `--panel` at 6 samples/s | blank samples | pager frames |
|---|---|---|
| before | 35-58 of 150-240 (one flip in four) | 187 |
| `vga_pages = 2` | 35 of 150 | 153 |
| `vga_pages = 3` | title halts loading the mission | 137 |
| `MODEY_PAGE4` | 0 of 190, twice (34 flips each) | 187 |

`tests/test_video.py`'s Mode Y page arm asserts it (8 checks, with the
not-yet-shown and the re-armed cases as its negative controls). WOLF3D in play
is unchanged (2.48 M insns/s, stride 16,640).

## 8. Doom's status bar, and `vga_stride` -- 2026-12-03

**Symptom (owner's photo):** stripes and missing background across Doom's
status bar, present since the title first ran. Numbers and face are right.

**What was measured, in order.** All of Doom's lost plane stores (1,816,
`x86_vga_modey_lost_tail`) happen BEFORE its first page flip, while the stride
is still the assumed 16,640 (Doom's is 16,384). Opening the automap repaints
the whole bar and it comes out PERFECT and stays so (the owner's idea, from
the published source: `st_firsttime` is set again by the automap) -- so the
fault is the full repaint made before the stride is known. Assuming 16,384
from the start (`[video] vga_stride = 16384`) cut the losses to 768, all at
0xC000-0xC2FF, and the bar was still wrong: Doom keeps something at the start
of the FOURTH 16 K chunk, which the three-page model has no storage for (the
cache starts at 0xC300). A logging hook in `planar_byte()` saw no stores there
because they go through the store leaf -- a probe on one store path is not a
probe on all of them.

**What fixed it.** Pages of exactly 16,384 offsets ARE the flat card's chunks
(§ on `vga_pages = 3`), so `vga_stride = 16384` now also selects the flat
layout -- with the off-screen cache as chunk 3 when there is no page 3, which
costs no memory over `vga_pages = 2`. Console, Doom in play: the bar whole
without touching the automap, 153 frames, 1.12-1.29 M insns/s against
1.28-1.42 M without the line (different sessions; the flat card reads through
the slow path, `x86_vga_readfix_reads`). Dark Forces does not need it (its
picture is right with `MODEY_PAGE4`; the line only moved its losses from 3,096
to 1,768) and keeps its four-page layout.

**What it really was, and what it costs now -- 2026-12-04.** The flat card
fixed the bar because of its READ fix-up, not its layout. Doom reads its
screen back plane by plane for the melt between levels (`I_ReadScreen`), and
the bar's background is repainted from that read-back: without the fix-up the
read returns interleaved storage, so the background came back as garbage
(which is also why the automap, a full repaint from Doom's own buffer, cured
it). But the fix-up makes EVERY aperture access a fold miss through C: on the
console a Doom pixel store (`88`) was 398 cycles, 16% of the guest's cycles
(`X86_PROFILE` with the pager's time parked, `build/run/doomab/prof2-doom.txt`).
So `vga_stride = 16384` now selects the flat LAYOUT only
(`x86_video_modey_layout_flat()` returns 2): stores keep the fold trap and the
store leaf (`modey_flat_run`), and the fix-up turns itself on when the title
writes Read Map Select -- nobody reads a plane without choosing it -- and off
after 4,096 stores with no read between (`x86_vga_readfix_enters`).
`vga_pages = 3` keeps the fix-up always on, as before. Console, Doom E1M1
walking, same session: 1.68 -> 1.90 M insns/s, bar whole, 35 enters in a
level's start; WOLF3D 2.34 vs 2.32 M (noise).

**Rejected on the way:** shifting pages 1 and 2 when the stride is learned
(`modey_restride`, 4dfb835, reverted): striped the whole picture on the
console though its tier-1 check passed; a debug build with it out of ITCM
gave a black bar once and stripes the next run.

**Not done:** choosing 16,384 automatically for titles in protected mode
(Doom, Dark Forces) and 16,640 for real-mode ones (WOLF3D, Keen). Plausible,
untested; Heretic and Duke Nukem 3D would be the test titles.

## 9. The Mode Y store, inline (`vga_fast`) -- 2026-12-04

Doom in low detail writes every column twice over: `mov [edi],al` and
`mov [edi],ax` with a map mask of ONE or TWO planes. Each went through the
fold trap and the C hook (171 cyc against 55 for ordinary memory).

`cpu->vga_fast[5]` (end of `X86CPUState`, DTCM) is a table the two hot
handlers read directly: entries 0-3 are one per 16 K chunk of the aperture
and hold "byte of cell 0 on the first enabled plane, minus 4 x chunk base",
so the store is `[entry + 4*offset]`; entry 4 is the distance to the second
enabled plane (0 when one plane is enabled, which makes the second `STRB` a
harmless rewrite). An entry of 0 means "take the hook". The stub is in
`cpu_exec.S` (`VGA_ST_B_FAST`, `VGA_ST_H_FAST`) and is used by `88` and by
the 16-bit pass of `89` only; the word form declines at a chunk edge.

`modey_fast_update()` (`x86_video_planar.c`) is the ONE writer. It fills the
table only when all of these hold, and zeroes it otherwise: Mode Y armed,
the class is `PL_PLANE`, no read fix, flat pages, map mask of 1 or 2 planes.
It is called from every place one of those can change (`planar_reclass`,
`set_pages`, `set_page3`, `set_flat`, `hook_set`, the read-fix assignment).
**A new condition that makes the hook do more than a plain byte store must
be added there, or the inline path silently skips it.**

The inline path does not bump `x86_vga_planar_stores` -- with it on, that
counter standing still is the proof the stores are inline.

Tier 3, owner's console, Doom E1M1 walking (captures in gameplay): 2.16-2.24
-> 2.39 / 2.51 / 2.55 M insns/s. WOLF3D 2.27-2.30 (was 2.33) and Dark Forces
1.73-1.75 (was 1.80): both are mode 13h there and inside run-to-run noise.
Titles with `vga_pages=3` keep the read fix on and so never take the path.

Cost: the dead second copy of `88` (it is width-agnostic) was removed to pay
for the stub; ITCM 65,384 B. RAM_EMU +40 B (the table's writer).

## Mode 12h (640x480, 16 colours) -- 2026-11-21

Pinball Fantasies sets it for its title and its table menu. Refused, the title
stayed in Mode X and drew 16-colour planes into a 256-colour screen: sparse
dots on black, on every core. `x86_video_mode_log` said so in one line (tag 5,
aux 0x12) -- read that ring FIRST when a screen is garbage.

It is not a new adapter, it is the unchained card with another shifter:

- **Accepted only on the flat card** (`vga_pages = 3`): 38,400 plane offsets in
  a row exist in no other layout. `vmode_find()` refuses it otherwise, as
  before.
- **The mode set arms the planar path at once** (`x86_vga_modey_arm(1)`), clears
  the whole card (`x86_vga_modey_clear`) and loads the 16-colour DAC. The
  Sequencer's Chain-4 bit is not consulted in 12h (`vga_in_mode13()`), so
  nothing can chain it back.
- **The blit is `blit_vga12`**: every other pixel (the left of each pair unless
  it is colour 0) of every other row, 320x240 exactly. With the CRTC doubling
  scanlines (Maximum Scan Line bit 7) it is every row instead: Pinball
  Fantasies' menu is 640x240, its title 640x480, same mode.
- **Colours** go through the attribute palette and Colour Select
  (`x86_vga_attr16`) to DAC indices; the panel's CLUT is the DAC, as in 13h.
- The CRTC preset for 12h is the VGA BIOS's (07=3E 09=40 12=DF), because the
  doubling bit above is read back.

- The first version lifted the pixels with shifts alone and the loop painted
  BOTH LCD buffers every frame: ~14 ms of a 16.7 ms frame. Pinball Fantasies'
  title ran at 34 fps with 1.55 M insns/s, loaded for a minute and ignored
  START the whole time -- the owner never reached the table (2026-11-23). Now
  the cell goes through a 256-entry table built on the stack per paint, and the
  loop's own paint of 12h does the active buffer only (it repaints every frame,
  so the swap carries it): 55 fps, 2.55 M insns/s.

Not done: read mode 1 on the flat card, BIOS text/pixel services in 12h.

### 12h without asking for it, and a mode set that is "already up" (2026-11-24)

- A title can reach 640x480x16 with no `INT 10h AX=0012h`: Pinball Fantasies,
  when a key cuts its logos short, programs the registers itself from mode
  13h. The renderer therefore does not key on the BIOS mode number alone:
  `x86_vga_planar16()` is "unchained, Graphics Mode bit 6 clear AND Attribute
  Mode Control bit 6 clear". Both bits, because Mode X code that writes
  `mov ax,0105h` drops the first in passing (`tests/test_video.py`'s Mode Y
  guest does) and nobody running 256 colours clears the second.
- 12h asked for from TEXT mode is accepted when the title's `.cfg` will fund
  the flat card (`x86_video_modey_layout_flat()`), not only when it is
  already flat; `mode_select()` refuses afterwards if the claim failed.
- A BIOS set of a 256-colour mode that is already the current one is carried
  out IN FULL (disarm, CRTC/sequencer/GC preset). It used to adopt nothing,
  and a table program setting 13h after that hand-built menu inherited a
  planar 640 card: a black table.
- `blit_vga12` lives in RAM_UC (`X86_UC_TEXT`); RAM_EMU had no room left.

### Two colour banks in one 640x480 picture (2026-11-25)

Pinball Fantasies' table menu sets Colour Select (attribute 14h) to 1 at the
retrace and to 0 at line 231 of 449, from its raster IRQ 0: each table shown has
its own sixteen colours. `blit_vga12` read the register once, so the menu
flipped between the banks. `cs_split_note()` files the beam line of each write;
the paint changes its table at that row. Eight paints without a mid-frame write
and the register alone rules again.

### A picture taller than the panel (2026-11-23)

Pinball Fantasies' tables are unchained 320x350 (Vertical Display End 0x15D, no
doubling), the top 317 rows a scrolling table and the 33 under the Line Compare
a dot-matrix score board. Shown one row for one, the flippers and the board
were off the bottom of the panel. `x86_vga_guest_rows()` is the picture's real
height; at 240 or more the panel gives it all 240 rows (`x86_vga_modex_rows`)
and `vga13_blit` drops rows to fit. When the split leaves a short strip below
it, the strip keeps every row -- dots with rows missing are not digits -- and
the part above takes the squash alone (317 -> 207).
**Which rows go, while the table scrolls** (2026-12-28, `squash_plan()`): dropped
at fixed places of the PANEL, a scroll takes a different row from each part of the
drawing in every picture and the table shivers; dropped at fixed places of the
TABLE it moves in one piece. Simulated on a DOSBox recording of Pinball Illusions
(change left between two pictures after undoing the best whole-row shift): 8.4 ->
0.1 scrolling slowly, 6.5 -> 0.3 fast; averaging rows instead only reaches 6.6 and
5.1. The price: a scroll of one row a picture shows as 1, 1, 0. Only for pictures
wider than the panel, with the start whole rows down; Pinball Fantasies keeps the
panel's rows.

### A picture wider than the panel, and one of 304 by 224 (2026-12-27)

Pinball Illusions' tables are Mode X at **336** by 350 (Horizontal Display End
0x53, Offset 0x2A): the right 16 columns were never shown -- the owner saw the
table cut. `x86_vga_modex_cols()` answers 320, or up to 400, and
`vga13_wide_row` drops one column in 21, the same in every row so that a straight
edge stays straight. The dot-matrix strip keeps its columns and loses 8 at each
side.

Its menus and credits are 0Dh at **304** by **224**: Horizontal Display End 0x25
with the horizontal sync (04h) one character early, which centres it on a
monitor, 448 scan lines in pairs, and the split at row 222 -- the bottom line of
the frame round the picture, which nobody had seen. `x86_vga_modex_rows()` now
answers any height from 200 to 240, for Mode X and 0Dh, and the letterbox is what
is left. The border beside a narrow row is entry 16, black, and not colour 0,
which the credits make grey: that was the bright strip at the right.

**Its credits and table menu are 0Dh** (304 x 224, pitch 46), and two things broke them
(2026-12-27, the owner's video; both seen beside DOSBox-X's video memory):

- *Rows of cubes missing.* Four sheets of cubes live off screen, offsets 0x7200 to 0xDA00,
  in the card's second piece. The pager's SHRINK dropped it while the music unpacked, and the
  loan came back blank. `vga_pages` in the title's file pins it now, as it did in Mode Y
  (`x86_video_policy_tick`).
- *The text missing, or in two places.* The title moves the display start right after the
  retrace and then draws into the page it has just shown, until .57 to .93 of the frame. With
  `vsync_lock = 3` and `retrace_skip` a 0Dh paint now waits until the title waits for the
  retrace (`x86_vga_ega_unfinished`), three paints at most.
- *The text 32 pixels out, one frame in two* (2026-12-28, the owner again: a still never
  shows it, consecutive frames do). A VGA takes the display start at the retrace; this title
  writes it just AFTER, so it is the next picture's, and the text it has drawn is in the one
  on the glass. The paint read the register. It takes the start before that one now
  (`x86_vga_crtc_start`, `ega_before`), until four paints pass without a new one. And
  the picture counts as open from the moment the wait for the retrace ends, not from
  the write of the start: the title draws before that write (console, 2026-12-28: 4
  captures in 24 wrong before, none after).
- **A lock owes a picture every refresh in Mode Y too (2026-12-28).** With
  `vsync_lock = 1` the paints were left to the page flips, and after the last flip
  `x86_video_modey_paint_due()` owes nothing for eight frames: Pinball Illusions'
  table stops scrolling with the ball still moving, and the ball stood still for
  114 ms. `frame_owes_paint()` and `x86_video_page_flip()` treat every lock alike,
  into the buffer about to be shown only. And the slice ends 14/64 of a frame before
  the end of the retrace, as with `vsync_lock = 3`: at the end itself the table has
  erased its ball and not drawn it yet (one picture in four without a ball, gwemu).
  **Now 32/64 (`LOCK_EARLY_MODEY`), the same afternoon**: the owner still saw the ball
  flicker at rest. Every paint's 14 x 13 pixels round the ball hashed on the console,
  1.8 s a step: wrong (no ball, or vertical stripes: some of the four planes) in 28 %
  at 6/64, 20 % at 10, 9 % at 14, 6 to 7 % at 18 and 22, **0 of 507 at 26 to 38**,
  1 % at 42, 13 % at 46, 10 % at 50. Painting when the title starts to wait for
  the retrace gave 34 % wrong: the ball is erased before that wait.

## Mode 0Dh: the window, and the same mode set twice (2026-12-17)

Prehistorik 2 (the owner's videos: coloured dots under the score bar, figures of
one screen standing beside the next) uses four things of the card that 0Dh did
not have:

- **The display wraps at 8 KB.** CRTC Mode Control (17h) bit 0 clear puts the
  row scan counter on address bit 13, CGA's two banks; with one scan line to a
  row that counter is always 0, so the picture goes round inside 8 KB. The title
  scrolls its "MODE" screen and its map that way and draws at `di and 1FFFh`.
- **The split** (Line Compare), as in 13h: from that row on the card starts again
  at offset 0, and the pel pan stops there when attribute 10h bit 5 says so.
- **Fewer than 320 pixels a row** (CRTC 01h = 26h, 312): the column being drawn
  is in the part that is not shown. The panel paints it in the border colour.
- **0Dh set again while it is up** clears the card and resets the registers, as
  any BIOS mode set does. `mode_select()` took it for nothing to do; only the
  256-colour modes had that right. Done in place: the storage stays where it is,
  and only a card left short asks the pager for the rest (docs/12 §9h).

`ega16_window()` paints row by row whenever one of the first three is not what
the mode set leaves; every other screen pays one test a frame. It is cold code
in RAM_UC.
`ega_window_checks()` in `tests/test_video.py` has seven arms; six fail on the
code as it was. KEEN4, LEMMINGS, ANOTHER, MONKEY, DUKE NUKEM 1 and 2, SUPAPLEX
were walked on the console with it and look as before.

## Text in the program's own characters (2026-12-17)

INT 10h AH=11h loads a character set, and the text renderer drew with ours
whatever was loaded. The screen in front of this copy of Prehistorik 2 is DRAWN
with characters -- a logo cut into 240 of them -- and came out as rows of the
code page (owner's photo).

From the first set like that a program loads in an 80-column mode (AL=00h, 10h)
until the next mode set, `text_card_render()` draws the screen from the card's
registers:

- eight sets of 8 KB in the A000 window, 32 bytes a character, as a text mode
  shows plane 2 to the CPU; two on the screen at a time, picked by attribute
  bit 3 (Sequencer 3, AL=03h);
- display start, Offset, Preset Row Scan, the height of a row, Line Compare, pel
  pan (attribute 10h bit 5 stops it at the split), blink or sixteen backgrounds;
- sixteen colours through the attribute palette and the DAC, which a text mode
  set now reloads, as a BIOS does;
- 640x400 halved both ways: a panel pixel is lit when two of its four are.

**An alphabet is not a drawing.** Frotz (Zork, Hitchhiker's Guide) loads a whole
8x16 one, and halved it was hard to read where our 4x8 letters, made for that
size, were clear. So every load is told apart in six stretches of the code page
(`text_letters()`): the pixels that differ from our letter of that code, against
those that differ from our letter one code aside. For ASCII that ratio is at most
0.86 over 174 text fonts (the Linux console's, 8x8 to 8x16) and 0.95 or more for
the two sets of the logo; the line is at 0.9. Letters are put back as ours, drawn
double, which halves to the same pixels; a load with nothing but letters leaves
the screen to `text_render()`, as does one with rows under 12 lines unless the
letters themselves are drawn with. The BIOS's table fetched with AL=30h and loaded
by hand counts as ours: it is 8x8 whatever the program asked for.

Not covered: 40 columns, and a program that writes its set through the Sequencer
instead of asking the BIOS. `tests/test_owntext.py` compares the picture with one
made from the registers alone. Under gwemu Zork's screens are pixel for pixel the
ones before this, and the intro shows what DOSBox-X shows;
letters of the sliding line in two colours are the program's own (its table of
colours is 63 cells long, the letters are two cells wide, and DOSBox-X's memory
has the same).

## Mode 10h (640x350, 16 colours) and "do not clear" -- 2026-11-24, branch `lemmings`

Lemmings draws its logo and main menu in 10h and its levels in 0Dh, and sets
both with AL bit 7 (`90h`, `8Dh`).

- 10h is a row of `vmodes[]` on the VIRTUAL EGA card (`VM_EGA4`), at 0Eh's
  pitch: 80 bytes a row, 28,000 a plane. `blit_ega16_wide` halves the columns
  as it does for 0Eh and squashes the 350 rows onto the panel's 240, the way
  the tall Mode X picture is squashed. No band: the picture fills the panel.
  CRTC preset as a VGA BIOS leaves it (09=40 12=5D 13=28).
- The default ATTRIBUTE palette is the BIOS's, not the identity: 00-05,14h,07,
  38h-3Fh in 10h, with the 64-colour EGA DAC behind it (`dac_load_ega64()`),
  and 00-07,10h-17h in 0Dh/0Eh. A VGA title leaves that palette alone and
  programs the DAC entries it points at -- Lemmings writes entries 10h-17h, and
  with the identity palette half its colours never reached the screen.
  `ega_sync_palette` compares the sixteen resolved colours; the DAC shadow it
  used covered entries 0-15 only.
- AL bit 7 between two 16-colour planar modes keeps the card: nothing is
  disarmed, released, re-placed or cleared (`x86_video_set_mode_ex(mode, keep)`,
  `mode_select`). Lemmings loads its skill panel into video memory in one mode
  and shows it in the other; cleared, the panel's icons were black. From or to
  any other kind of mode the bit is still ignored and the memory cleared.

Not done: 10h's read mode 1, and the bit for text and 256-colour modes.

### Two palettes in one frame (2026-11-25)

Lemmings' level briefing waits for the retrace to end, loads one palette,
counts 60 horizontal blanks and loads another: the level preview on top in one
set of sixteen colours, the text below in the other. One palette a frame showed
whichever was loaded last -- right or a pink-and-white noise, by chance.
`ega_split_note()` runs at each DAC index write in mode 10h and measures how
many lines of guest time have passed since `0x3DA` last read "in retrace"
(`x86_vga_lines_since_retrace`, the clock the hblank bit runs on, so it counts
what the guest counts). Three frames of a pair arm it, eight painted frames
without one drop it; the panel's rows past the line use CLUT entries 16-31. The
on-screen keyboard's fixed colours live there too and are off while it is armed.
Console: line 59 found for the game's 60, three captures identical.
