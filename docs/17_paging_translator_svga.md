# 386 paging, the translator under it, and SVGA: one design (paper, 2026-12-29)

**Nothing here is built.** The three go together because they compete for the same three
things: the fold table, the pager's frames and ITCM. Sizes marked *est.* are estimates
from code of the same shape in this tree; none is a measurement.

What there is to spend today (v0.6.0): ITCM **352 B** under its 64 KB, the module slot
practically full (8,208 B), and **132 whole 4 KB frames** (528 KB) for guest memory.
One more frame of code or tables is one frame less for Doom. Rule for all three blocks:
*a title that does not ask for the feature pays no cycle and no frame.*

## 1. Paging

**The fold table already is a TLB.** Every access does `fold[lin >> 12] + lin`, and a miss
comes out negative. Without paging, linear = physical. With it, only the MISS changes: C walks
the guest's directory and table, gets the physical page, asks the pager for its frame and
writes `host - lin` in the LINEAR page's entry. The hit path is not touched: 0 cycles.

| piece | how | cost |
|---|---|---|
| the walk | in the miss path, behind `CR0.PG` | ~700 B RAM_EMU *est.* |
| `MOV CR3`, `INVLPG`, `CR0.PG` | empty the table (16 KB of DTCM), nothing if the directory is the same one | ~300 B *est.*; the time is to be measured |
| the pager takes a frame back | today it clears ONE entry; two linear pages may share a frame, so with paging on it looks through the 4,096 | no memory |
| video | an entry whose PHYSICAL page is A0000h-AFFFFh gets the aperture's sentinel | ~100 B *est.* |
| C code with guest pointers | `x86_guest_ptr()` takes linear addresses: it walks too. DMA is physical and must not | review of its ~80 uses |
| accessed / dirty bits | both set when the entry is filled: a page may read as written when it was only read, which costs a guest swapper one write and breaks nothing | none |
| write protection | ring 0 ignores it on a 386. Ring 3 needs a trap on the first store: later | -- |
| `#PF` | see below | ~400 B *est.* |

**Two problems that decide the order.**

1. **The table has no tag.** It holds 16 MB: linear 1400000h falls on the entry of 400000h.
   An extender that maps above 16 MB would read the wrong page IN SILENCE. First step, before any code:
   log in DOSBox-X which linear ranges each extender we have uses. If all stay below
   16 MB, anything above is refused out loud. If not, the miss path can keep the upper byte per entry
   (4 KB), but a HIT cannot see it, so that needs another answer.
2. **`#PF` has to restart the instruction.** Today a miss is served in place and never
   unwinds. A page that is really absent needs the registers as they were before the
   instruction. Mapping only (VCPI, EMM386 style) does not need this;
   virtual memory (CWSDPMI, DOS/4GW's VMM) does. So: first maps, with an absent page
   ending in the notice «NEEDS 386 PAGING»; then `#PF`.

**VCPI, then DPMI.** VCPI (INT 67h `DEh`) is a handful of calls: version, the page
table of the first 4 MB, allocate/free a page, and the mode switch. It needs paging and
the V86 that already exists. A DPMI host is much larger (~40 calls of INT 31h, selectors, real-mode
callbacks) and most titles carry their own extender: only if a title asks. Both as a
module, never in the core. The slot is full, so the module slot must learn to be larger
for the title that asks: +1 or +2 frames, only there.

## 2. The translator

- **Data needs nothing:** its code uses the same fold table.
- **Code does.** Blocks are kept by linear address and watched by page. With paging on, a
  store through ANOTHER linear alias of the same page would not be seen. Rule: only
  pages mapped to themselves (linear = physical) are translated, and a change of `CR3` to
  another directory or an `INVLPG` of a watched page drops their blocks. DOS/4GW under
  VCPI maps so *(to be checked in the same log)*.
- **Bases other than 0** (DPMI clients: DJGPP): the block carries the base it was made
  with, checked on entry. One more `ADD` per access in those titles only.
- Its cache (64-96 KB = 16-24 frames) stays off by default. Under SVGA the two do not
  fit together: see §4.

## 3. SVGA (VESA 1.2 banks, 2.0 linear)

640x480 at 256 colours is 300 KB: **75 of the 132 frames**. The panel shows 320x240.

| option | frames | what it breaks |
|---|---|---|
| video memory in fixed RAM | -75 | leaves 57: no 32-bit title lives there |
| **video memory as guest pages, in the pager** | only those in use | a picture drawn whole each frame wants all 75; a still one goes to the card |
| keep one pixel of four | -19 | games that read the screen back (cursor, blends) get wrong pixels |

Choice: **as guest pages.** The bank window moves the 16 entries of A0000h; the
linear buffer is a range under 16 MB, so both reach it at full speed with no trap. The
painter halves the picture while it copies, and must not bring pages from the card in the
middle of a frame: a page that is out keeps its old line. Needed: `4F00h`-`4F07h`, `4F09h`
(module, ~2 KB *est.*), a painter (~500 B *est.*).

Text drawn for 640x480 is not readable at half size: a zoom that follows the mouse
would be needed for strategy games. **Expect them to start, not to be comfortable.**

## 4. What each kind of title would have left (4 KB frames, of 132)

| | code, tables | picture | left for the game |
|---|---|---|---|
| today, or anything not asking | 0 | 0 | **132** |
| paging + VCPI | 2-3 | 0 | ~129 |
| the same + translator at 64 KB | 18-19 | 0 | ~113 |
| paging + SVGA, screen redrawn whole | 3-4 | 75 | **~53** |
| SVGA + translator | 19-20 | 75 | ~37: refuse it, translator off |

«Not asking» costs 0 only if the new code lives in modules. What must be in the core (the walk, the
notice, the hooks) is ~1.5 KB *est.*: it may take **one frame from everybody**,
and that is the figure to watch at the budget gate.

## 5. Order, and what stops each step

1. The log in DOSBox-X: extender, linear ranges, `#PF` count, VESA modes, per title.
2. The walk and the maps, with synthetic tests against DOSBox-X (`dosbox_compare.py`).
   Stop if an extender needs linear memory above 16 MB.
3. VCPI as a module. Title to prove it: Pirates! Gold.
4. `#PF` with restart; then the translator's two rules.
5. SVGA as guest pages. Stop if a 640x480 title turns to the card on every frame.

### Step 1, done 2026-12-29 (tier: DOSBox-X on the PC)

`scripts/dosbox_paging.py` reads DOSBox-X's memory from outside and walks the guest's own page
tables. Control: `tests/guest/pageon.asm`, which maps 20 MB onto 2 MB, is seen whole.
Each title 30 s, START three times, once with EMS + VCPI offered and once with XMS alone:

**No title we have turns paging on.** Doom, Heretic, Hexen, Dark Forces (folder copy), Pinball Illusions,
Pinball Fantasies, Jazz Jackrabbit, Simon the Sorcerer 2, Gabriel Knight, DOS Rally, Grand Prix 2, X-Wing,
Aces of the Pacific, Aces over Europe. So:

- the black screen of the two Aces is **not** paging;
- VCPI offered to a machine in real mode is not taken: these extenders look for it only
  when they find themselves in V86, which our DOS never is;
- the block opens titles nobody here has: DJGPP programs (CWSDPMI) and extenders with virtual memory.
  Which linear range CWSDPMI uses decides §1's first problem and is **still open**: it is not on
  this PC and DOSBox-X's package does not carry it.

Limits: 30 s is the start of each title, not its whole; X-Wing (both ways) and the two Aces with XMS
alone had ended by themselves before that, so for X-Wing this says little.

After every step, the sweep of the titles that start today: none may stop or go slower.
