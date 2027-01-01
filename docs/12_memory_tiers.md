# The memory tiers: pager, arena, and what is NOT built

Companion to [`01_memory_architecture.md`](01_memory_architecture.md), which
covers the fold table itself. This file is about what sits on top of it, and
about the gap between what `x86_pager.h` documents and what the tree does.

## 1. The pager

`x86_pager.h` / `x86_pager.c`. 4 KB pages, `X86_PG_PAGES` = 2,048 (8 MB of guest
space), per-page state in 8 KB of DTCM supplied by the caller.

A non-resident page is in exactly one of three places:

| tier | meaning | cost |
|---|---|---|
| ZERO | never written | nothing anywhere; most of an 8 MB space |
| NOR | a clean page of the boot image, read in place over XIP | zero AXI, zero SD |
| FILE | modified and then evicted, in the pagefile on SD | an SD read to fault back |

The fast path is free because a non-resident page holds `FOLD_INVALID`
(`0x80000000`) and the interpreter's existing `ADDS`/`BMI` catches it — no extra
test, no permission bits, no second table. `0x80000000`-`0x8FFFFFFF` (a fold
miss) and `0x90000000`+ (NOR-backed) are distinguishable by inspection, and the
faulting address falls out of the trap value as `bad - 0x80000000`.

Backing store is abstracted behind `x86_pg_read_fn`/`x86_pg_write_fn`, set by
`src/main.c`. That separation is deliberate: it is what lets the whole mechanism
be driven at tier 1 against a plain RAM buffer with no card, no FatFs and no
firmware.

### 1a. The pagefile — `src/main.c`, and it is wired

`pgf_read()` / `pgf_write()` in `src/main.c`, handed to `x86_pager_set_backing()`
from `guest_reset()`. The file is `x86page.swp` next to the `.dsk` — the one
directory this core has demonstrated it can write — and it is truncated at every
guest reset. **ONE handle, held open for the life of the title, shared with
XMS**; `xms_opens` is 1 for a run and is the witness. `pgf_ready` /
`pgf_result` / `pgf_writes` / `pgf_reads` / `pgf_errors` are the rest.

**The slot is NOT the guest page number** — it comes from a ring
(`x86_pgfile.c`), and that is the whole of §1b.

### 1b. What a 4 KB writeback costs, and why the slot moved

`x86_pg_wb_us_worst` reached **433,509 µs** on silicon and grew across a
session. Under gwemu the same write reads ~25 ms, which is why this was carried
to tier 3 before anything was designed against it.

**The split says where it goes.** `pgf_us_seek` / `pgf_us_write` and their
worsts, KEEN4 on hardware, 86 writebacks in one run:

| | total | worst |
|---|---|---|
| `f_lseek` | 340 ms over 86 seeks | 14 ms |
| `f_write` | **4.04 s over 86 writes** | **405 ms** |

**So it is not the cluster-chain walk, and `FF_USE_FASTSEEK` is not the fix.**
85 of the 86 writes landed in *already-allocated* clusters (`pgf_inp_writes`
against `pgf_ext_writes`), so no chain was being stretched. `f_expand()` and a
CLMT would have bought the 340 ms. They are also not reachable: the pagefile
goes through the ABI's **stdio**, so the `ffconf.h` that governs it is
retro-go's, which is upstream and not ours; our `lib/FatFs` interprets the
*guest* filesystem inside the `.dsk` and has nothing to do with the SD card.

**`X86_PGF_BENCH=1`** (`pgf_bench()`, one second at title load) then asked the
card directly, every arm 4 KB at a time and every shape run twice in opposite
order so warm-up cannot explain it:

| arm | per 4 KB |
|---|---|
| appended past EOF | **12.2 – 13.8 ms** |
| rewritten in place | **60.1 – 67.3 ms** |
| 32 KB rewritten in ONE call | 60.4 ms |
| 512 B × 64 over the same 32 KB | 62.0 ms |
| read | 3.8 ms |

Three findings, and they close three doors:

- **Call size and call count are irrelevant.** 32 KB in one write costs what 64
  writes of 512 B cost. **A write-behind queue would buy nothing**, so it is not
  here and its ordering hazard is not taken.
- **Rewriting recently-written sectors is 5×.** That is the card's own garbage
  collection; the only thing a core above the ABI chooses is *where* a page
  lands.
- Reads are 16× cheaper than writes per byte. Refills are not the problem.

**The fix is the slot ring** (`x86_pgfile.c`, and its header is the argument).
A page's slot comes from a cursor sweeping `X86_PGF_RING_SLOTS` (512 = 2 MB),
so a writeback lands on space untouched for a whole revolution, and `pgf_map`
remembers where each page's copy went. Two rules keep it honest: the map moves
**only on a write that succeeded** (a failed writeback now leaves the previous
copy readable instead of half-overwriting the only one), and a **live slot is
never handed out** (the ring is bigger than the 416 pages that can ever be
live; `x86_pgf_slot_full` says so if that is ever wrong). Ordering is unchanged
— every writeback is still synchronous and still completes before its frame is
reused.

The ring is **bounded for the seek's sake, not the card's**: the card would
rather the log grew forever, but with `FF_USE_FASTSEEK 0` a refill's backward
seek walks the chain from byte zero, so the file has to stay small.

`tests/test_paging.py` proves the ring at tier 1 — a page written, evicted and
read back byte-identical; a rewrite landing on a *different* slot with the old
one freed; a full wrap in which no live slot is ever handed out — with both
negative controls **seen to fail**: corrupting the writeback, and reading the
copy the page had before its last write (what a read that overtook a pending
write would get).

### 1c. The `.dsk` path had the same defect, and a worse one

`x86_disk.c` was reading through `rg_storage_copy_file_range_to_ram`, which
**opens and closes the image on every call** — `f_open` is a directory walk with
LFN on, and only then does the chain walk and the 512 bytes happen. The `.dsk`
handle is now held open too (`dsk_opens` is the witness, and it is 1 per title),
and one handle serves reads *and* writes, which also removes the duplicate open
`FF_FS_LOCK 0` was not refusing. `dsk_us_open` / `dsk_us_seek` / `dsk_us_read`
split it the way `pgf_us_*` does. `f_expand()` is **not** an option here: `.dsk`
files are copied onto the card from a PC and are fragmented below us.

## 2. Eviction — built, and the header is now a description

*(Historical note: this section used to read "EVICTION IS NOT IMPLEMENTED".
It is implemented; `tests/test_paging.py` drives all of it at tier 1 against a
RAM buffer standing in for the pagefile.)*

The design, for reference: `x86_pager.h` documents eviction-time dirty
detection by comparison against the tier's authoritative copy, and declares `x86_pg_evictions`,
`_drop_clean`, `_wb_zero`, `_wb_file`, `_wb_bytes`, `_wb_opens`, `_wb_us_worst`
and `_donated`.

All of them are live. MEASURED, WOLF3D gameplay under gwemu with 34 frames
donated: `_evictions`=39, `_drop_clean`=0, `_wb_file`=39, `_wb_zero`=0,
`_io_errors`=0, `_exhausted`=0 — and the invariant
`drop_clean + wb_file + io_errors == evictions` holds. `x86_livemap_holds()`
and the pin bitmap are both consulted by the victim picker.

The design, verbatim, because it is the reason the figures look like that:
**decide at EVICTION by comparing against the tier's authoritative copy** — scan a ZERO page
for a non-zero byte, compare a NOR page against its snapshot — so the answer is
EXACT rather than conservative, and a page that matches is DROPPED with no SD
I/O. The alternative (treat every resident page as dirty) is what produced the
previous project's 566 MB of pagefile traffic and 98.6% wasted writes. A 4 KB
compare is ~1 µs against a pagefile write measured in milliseconds.

FILE tier is the one conservative case — no in-memory authority to compare
against — and it is bounded, because FILE only ever holds pages that were
genuinely modified.

## 3. Measured pressure, and the read-mostly premise

gwemu tier 2, whole runs:

| title | resident | `_faults_r` | `_faults_w` | `_fill_zero` / `_nor` / `_file` |
|---|---:|---:|---:|---|
| WOLF3D (210 M insns) | 104/160 | **0** | 104 | 104 / 0 / 0 |
| KEEN4 | 134/160 | **0** | 134 | 134 / 0 / 0 |

`_frames_total=160` (the full 640 KB, no frame lost to alignment),
`_exhausted=0`, `_unmapped=0`, `_io_errors=0`.

**Those two rows are TITLE SCREENS, and they undersell the pressure.** Measured
since, on WOLF3D driven into GAMEPLAY (`timelines/wolf3d-ingame.tl`): resident
reaches **160/160** — the pool is full. The 104 figure is the credits screen and
quoting it as the working set is how "56 idle frames" was arrived at. Donation
still fits, because 126 frames is enough for the gameplay set; but size any
future donation against a title that is PLAYING, not one that is booting.

Two conclusions:

1. **No title has come close to pressure.** The pool never empties, so the
   failure arm is dead code in practice — and the NOR and FILE tiers have never
   been touched by a real guest (`x86_nor_attached=0`).
2. **The read-mostly premise that NOR-XIP rests on is FALSE for every guest we
   can run.** Zero pages in either working set are read-only; 100% became
   resident through a write. That is the same shape the prior project measured
   ("~100% of NOR-backable data granules get written anyway"), now confirmed
   here. Gate any NOR work on re-measuring this, not on the design's promise.

## 4. The arena

`x86_arena.c` / `x86_arena.h`. Display storage carved from the LCD bonus pool,
with fixed claim ids rather than an allocator, so a leaked claim is impossible
and a probe can name what holds it.

| id | use |
|---|---|
| `X86_ARENA_ID_CGA` | 0xB8000, 32 KB |
| `X86_ARENA_ID_VGA13` | 0xA0000, 64 KB linear |
| `X86_ARENA_ID_EGA` | 0xA0000, 4 planes |
| `X86_ARENA_ID_SPARE` | Mode Y's off-screen cache |
| `X86_ARENA_ID_MODEYP` | Mode Y's REAL display pages 1 and 2, 64 KB each |

**Modes are mutually exclusive, so peak demand is the LARGEST mode, not the
sum.** CGA VRAM and the 13h aperture used to be permanent allocations — 96 KB
spent to serve one mode at a time, which is why EGA 0Dh was unreachable. They
are claims now, and a planar mode can lend the CGA claim out.

Measured: `x86_arena_bytes = 143,360`. The layout is computed at **runtime** from
the pool's actual base, because the bonus pool arrives 2048-aligned and not
4096-aligned, and a compile-time map loses a whole page to that.

**Fragmentation is real**: claims sit in init order, so releasing one leaves
*two* holes and the aperture must be re-claimed to compact. Check
`x86_arena_largest`, not just `x86_arena_free`.

Every arena page is **pinned** — it is display storage, the blitter reads it
every frame, and evicting one is visible instantly. The pin bitmap is indexed by
guest page number so the victim picker can reject one in a single test.

`x86_guest_ptr()` hands out raw host pointers that **no caller releases**, so a
reference count cannot work; the livemap ring is a small set of
recently-handed-out pages that eviction must refuse. The prior project measured
**5 such evictions producing 26,329 wrong bytes** with its `cow_lost == 0`
invariant green throughout.

## 5. Donating guest frames to the arena — the route that was overlooked

`PLAN.md` Phase 3 states the intent: *"For EGA 256KB mode, the extra 224KB is
dynamically borrowed from the guest RAM AXI pool."* The mechanism is
`x86_pg_donated` ("frames given to the arena") plus `x86_arena_add_region()`.

This is what makes Keen 4's levels reachable, and the arithmetic is in
[`13_title_status.md`](13_title_status.md).

**Donation without eviction turns a later shortfall into a hard
`X86_EXIT_MEM_FAULT` instead of a page-out**, which is why the two are one piece
of work — and why donation stayed gated on a backing store existing until the
pagefile above landed.

### 5a. What donation is actually spent on: Mode Y's real pages

Wolf3D triple-buffers across display starts `0x0000`, `0x4100`, `0x8200`
(stride 16,640, learned). With one page's storage all three fold onto the same
bytes and the raycaster draws the next page over the one being shown. `vga_cell()`
in `x86_video_planar.c` is the one place that says where a plane byte lives; it
now takes page 1 and 2 from `X86_ARENA_ID_MODEYP` when they exist and falls back
to the alias when they do not, counting every fallback in
`x86_vga_modey_alias_hits`. `x86_vga_modey_pages` is 1 (aliased), 2 or 3.

MEASURED, WOLF3D gameplay under gwemu: `_donated`=34 frames / 139,264 B,
`_donate_refused`=0, `x86_vga_modey_pages`=**3**, `alias_hits`=0. Guest RAM
falls from 160 to 126 frames, which costs 39 one-off page-outs at level load
and nothing after that — the gameplay working set fits in 126.

**A single captured frame cannot see any of this, in either direction.** In
gameplay the panel is painted AT THE GUEST'S FLIP, synchronously, from a page it
has just finished; a before/after gwemu screenshot of the same moment is a clean
Wolf3D frame both ways. The property is asserted structurally instead, at tier 1,
by `tests/test_video.py`'s Mode Y real-page arm — with the alias, a write to
page 1 overwrites page 0, and that negative control is seen to fail in the same
run.

## 5b. The donation POLICY -- the reserve is measured, not compiled in

`X86_PG_DONATE_RESERVE` is evaluated ONCE, at mode adoption, and that single
fact is the whole of the "EGA card OR guest frames" dichotomy. It is not a
property of the memory: KEEN4's intro is idle in RAM and wants every plane
offset it can get, its gameplay wants its frames back, and both are true of the
same title ten seconds apart. So the decision is re-evaluated, once per frame,
against a working set the pager MEASURES:

    reserve = max(FLOOR 64, x86_pg_resident_peak + MARGIN 8, ratchet)

`x86_pg_resident_peak` is a compare on the fill path (after a 4 KB copy, so
free). The ratchet records what pressure has already taught the policy, so a
working set that dips does not invite the card to grow back into it.

**The shrink trigger is FREE FRAMES below MARGIN, not `x86_pg_evictions`.** An
eviction is the cost, not the warning -- by the time the counter moves the guest
has already paid a 4 KB pagefile write, up to 433 ms on silicon (§1a). Two
alternatives were rejected: *shrink at the first eviction* (fires one whole
writeback too late) and *a hysteresis loop on the eviction rate* (it has to
thrash to sample, so it converges by paying exactly the cost it exists to
avoid). The eviction counter is kept as a backstop for a burst inside one tick.

`x86_pager_policy_tick()` returns HOLD / GROW / SHRINK and is called from ONE
place: the top of `video_render_body()`, before anything has read the card and
before `mode_sync_from_bda()` can adopt a new mode. Never mid-frame, never per
access. A SHRINK releases the EGA claim and only then reclaims -- a reclaim with
a claim still inside the donated extent is refused (`x86_pg_reclaim_busy`) and
the frames stay lent for the session. **GROW is permission, not an
instruction**: a re-fit costs the card's contents (`x86_vga_planar_arm()` zeroes
planes and aperture), so the video side only spends that when the headroom
demonstrably funds a card at least one arena page bigger.

**A SHRINK BORROWS NOTHING.** The first draft re-donated inside the same refit
under the new, higher reserve; measured on KEEN4 that cost **9 evictions**
instead of 0, because each smaller donation was recalled again a tick later and
every hop paid its own writebacks. A shrink now goes straight to the arena-only
card.

### Measured, KEEN4, gwemu tier 2 AND hardware (same shape both tiers)

| t | card offsets | donated | frames_total | resident | reserve | evictions |
|---|---:|---:|---:|---:|---:|---:|
| before 0Dh | 0 | 0 | 158 | 68 | 76 | 0 |
| 0Dh adopted | **65,536** | 66 | 92 | 68 | 76 | 0 |
| the set grows | 65,536 | 66 | 92 | 78 | 86 | 0 |
| watermark fires | 35,840 | **0** | **158** | 86 | 94 | **0** |
| steady state | 35,840 | 0 | 158 | 134 | 142 | **0** |

So Keen gets the **65,536 offsets/plane the Galaxy engine wants** for its intro
-- a size no build-time reserve on this part can fund -- and its gameplay runs
on the whole 158-frame pool with `x86_pg_wb_us_worst` = **0**. At the static
reserve of 134 the card was 35,840 for the whole session; at 100 it was bigger
and cost 84 evictions and 82 writes. The dichotomy was the schedule, not the
memory.

**WOLF3D is untouched, on hardware**: `donated`=0, `frames_total`=158,
`evictions`=0, `wb_file`=0, `shrink_signals`=0, `modey_pages`=2. At
`X86_MODEY_EXTRA_PAGES=1` the arena places the extra page with no donation, so
the policy never fires and the golden stays at **0.000%**.

**What the knobs mean now.** `X86_PG_RESERVE_FLOOR` / `_MARGIN` /
`X86_PG_POLICY_QUIET` (x86_pager.h) are the owner's dials; `X86_PG_POLICY=0`
restores the old fixed-reserve behaviour byte for byte, and
`X86_PG_DONATE_RESERVE` is what governs in that build. The intro-rows-versus-
frames trade is not silently picked: it is resolved IN TIME, and both ends of
it are visible in `x86_vga_ega_card_offsets` and `x86_pg_frames_total`.

**Negative controls, seen to fail**: `scripts/run_paging_controls.py` builds
`X86_PG_POLICY_NO_SHRINK=1` (17 evictions appear, pagefile written) and
`X86_PG_POLICY_NO_GROW=1` (nothing is ever borrowed). `tests/test_paging.py`
grades the loop at tier 1, 149 checks.

### 5c. The working set is not the peak (branch `ega-full-card`, 2026-10-17)

The policy reserves `x86_pg_resident_peak + margin`, and the peak counts every
page EVER made resident -- a page touched once while a title unpacked itself
costs the card as much as one touched every frame. `X86_PG_WSS=1` (diagnostic
build, `X86_PG_WSS_FRAMES` = window in frames) measures the other number: each
window it counts the resident pages the guest touched, then unmaps every
resident unpinned page so the next touch takes the cheap reinstall fault and is
seen again -- an access bit made of minor faults. Probe `x86_pg_wss_last`,
`_max`, `_min`, `_resident`.

MEASURED, KEEN4, gwemu tier 2, map screen with movement (pool 150):

| window | touched per window | resident |
|---|---|---:|
| 1 s | 10-77 in play, 98 at level entry | 134-137 |
| 5 s | 57-77 in play, 114 at level entry | 134-137 |

So 20-80 of the 137 resident pages are COLD in play. The full 65,536-offset
card needs ~29 frames more than the 35,840 one.

**BUILT on the branch, two pieces:**

1. **The card is two claims.** `X86_ARENA_ID_EGA` in the arena (35,840 offsets)
   and `X86_ARENA_ID_EGA2` in frames the pager lends, for the rest up to
   65,536. `vga_cell()` and `blit_ega16()` split at `x86_vga_ega_split()`. A
   one-piece full card had to come out of donated frames alone -- 64 of them --
   because a claim cannot span regions; two pieces cost ~31. Grow and shrink
   only ever add or drop the second piece, so the arena's piece is never
   re-fitted under a running guest and nothing in it can be lost.
2. **The policy reserves the working set, not the peak.** `X86_PG_WSS` is on by
   default with 5 s windows (`X86_PG_WSS_FRAMES=300`); the reserve is
   `max(FLOOR, ws_est + MARGIN, ratchet)` with `ws_est` the larger of the last
   two windows, and pressure is the working set not fitting OR more than
   `X86_PG_THRASH_EV` (32) evictions in a window. Evicting cold pages once is
   the point, so an eviction alone is no longer the warning. `X86_PG_WSS=0`
   restores the peak policy.

MEASURED, KEEN4, gwemu tier 2 (pool 151): the card is **65,536 offsets in
play** (35,840 before), the world map renders whole where its lower half used
to be lost, 57 pagefile writes in the first minute (46 of them as the level
loads), one shrink-and-regrow at level entry, `guest_ram_pages` 151.
**Silicon UNMEASURED**: the open question is what those ~50 one-off writebacks
cost on the device (§1b: ~11 ms each), and whether level entry -- 114 pages in
5 s against 120 left to the guest at tier 2, 127 on hardware -- thrashes.

## 6. XMS — a tier with NO fast path at all

`x86_xms.h` / the XMS block at the end of `x86_dos.c`. It is listed here because
it is a place guest bytes live, but it is unlike every other row above it:

**XMS is a BLOCK-COPY interface, not a mapped one.** A real-mode guest cannot
address extended memory. It allocates a handle (`AH=09h`) and moves bytes in
bulk with `AH=0Bh`, which we service. No instruction in the guest ever
dereferences an XMS byte, so XMS memory is **never in the fold table, never
resident in AXI, and never a page the victim picker can see**. There is no
`FOLD_INVALID` check, no seam, no `MEM_TRAP`, no eviction pressure. The cost is
paid inside `AH=0Bh`, at a moment the guest chose, and nowhere else.

That is why XMS comes before EMS in `PLAN.md` Queue C. EMS's page frame *is*
mapped and *is* read by ordinary instructions; XMS must not import that cost,
and implementing it by handing out pager frames would do exactly that for
nothing.

### 6a. Where the bytes are, and why they cannot collide

The same `x86page.swp`, at byte offset `X86_PG_PAGES * X86_PG_SIZE` (8 MB) and
above. The pager's `slot` IS the guest page number and guest page numbers stop
at `X86_PG_PAGES`, so the pager can never write past that offset. Collision-free
by arithmetic, not by convention. The backing ABI is **byte-ranged**, not
slot-ranged: a slot ABI would force a read-modify-write of a 4 KB slot for any
unaligned move.

### 6b. What `AH=08h` advertises, and the number that made it honest

`X86_XMS_DEFAULT_KB` = **4,096 KB**, and **0 when there is no pagefile** — with
no store there is nowhere to put a byte, so `INT 2Fh AX=4300h` answers "absent"
and nothing is promised. The size is not bounded by the 160-frame AXI pool
because no XMS byte is ever in a frame; it is bounded by the card and by
transfer time.

**MEASURED, WOLF3D driven into gameplay under gwemu, same timeline each way:**

| | frames | guest insns |
|---|---:|---:|
| XMS absent (the tree before this) | 1,104 | 194.5 M |
| XMS, `fopen`/`fclose` per move | 766 | 132.7 M |
| XMS, the file handle held open | **1,057** | 171.9 M |

Wolf3D takes the XMS path the moment it is offered — 278 moves, 430,636 bytes,
0 I/O errors — and at ~25 ms per open (§1a) the per-move `fopen` alone cost a
third of the title's frame rate. `src/main.c` therefore holds the handle open
for the life of the title and closes it at guest reset, before `pgf_open_file()`
truncates the file. `xms_opens` is **1** for a whole run and is the witness: if
it ever tracks the move count, that decision has been reverted.

### 6b'. What XMS costs on SILICON, and the regulator bug it exposed (2026-11-20)

`X86_ZONES=1` on the console, WOLF3D's GET PSYCHED load (16 s): guest 10.8%,
**SD 38.5% (6.2 s)**, **idle 41.7%**. The guest moved 1,154 KB UP into XMS in
605 moves, ~21 ms per 4 KB written. The idle was ours: `guest_exec_ms`
included those writes, the slice regulator in `src/main.c` read them as CPU
over budget and cut `max_slice` an eighth per frame until most frames ran a
handful of instructions and waited for the panel. XMS reads and writes are now
timed through `pgf_acc()` (`xms_us_read`/`xms_us_write`), every blocking round
trip is summed in `io_block_us`, and the regulator works on `guest_exec_ms`
minus the slice's share of it (`guest_io_us`); a frame that waited more than
it computed leaves the slice alone (`guest_io_frames`). Load **15.2 -> 9.3 s**
on the console. The 6.2 s of writes themselves are untouched: they rewrite the
same file range every level, which `docs/12` §1b measured at ~60 ms per 4 KB
against ~13 ms appended. A slot ring for XMS, like the pager's, is the next
lever.

### 6c. What is refused, and said out loud

* **HMA** (`AH=01h`/`02h`): `BL=90h`, "HMA does not exist". The sixteen pages at
  0x100000 are the A20 *wrap* window (§`x86_mem.c`); nothing owns them as memory
  when the gate is open.
* **Lock** (`AH=0Ch`): `BL=0ADh`, "lock failed". A lock's purpose is to yield a
  32-bit linear address the caller then dereferences. Our bytes are in a file.
* **A20** (`AH=03h`-`07h`) drives `x86_a20_set()` — the machine's own gate, the
  one the 8042 path in `x86_io.c` moves. There is no second A20 model.

## 6d. EMS — the same allocator problem with the OPPOSITE residency rule

§6 opens by saying XMS has no fast path *because no guest instruction ever
dereferences an XMS byte*. **EMS is the inverse and that one sentence is the
whole difference.** It puts a 64 KB page frame at `E000:0000`, four 16 KB
windows, and the guest maps a logical page in with `INT 67h AH=44h` and then
reads and writes it with `MOV`, `STOSW`, `REP MOVSB`. So:

* **A mapped page MUST be folded and AXI-resident.** Backing it the way XMS is
  backed would fault on every access — a cliff, not a slope.
* **But only 64 KB is live, and `AH=44h` says exactly when that changes.** The
  hot set is bounded at four logical pages and it is *explicitly signalled*,
  which is better information than the pager ever gets from faults: it arrives
  before the access instead of after it.

Hence **pin on map, release on unmap**, using `x86_pin_pages()` — the arena's
own bitmap and already the victim picker's first veto (§4). Not a second
mechanism: a mapped EMS page is the same kind of object as a VRAM page, memory
something outside the interpreter is reading.

Logical pages **are pager pages**, at guest page 1024 (linear 4 MB) in a SECOND
owned window (`x86_pager_own_aux`). Three arithmetic properties make that safe:
no real-mode `seg:off` can name it (`FFFF:FFFF` = 0x10FFEF), it is far above
guest RAM's pages 0..159, and (since §1b) it is mapped through the same slot
ring, whose 2 MB sits below the XMS store at 8 MB. A window is widened rather than shared so that nothing between
640 KB and 4 MB becomes ownable by accident.

An UNMAPPED logical page is cold by definition: an ordinary pager page that may
be evicted to the pagefile and paged back on the next `AH=44h`. That is the
cost curve — a slope for the cold set, zero for the hot one.

**Advertises 1024 KB, and 0 with no pagefile**, for the same honesty reason
§6b gives: with no store the pager cannot evict, so every page handed out would
have to stay resident forever out of 160 frames. With no store, `EMMXXXX0` does
not open and the `INT 67h` vector is left on the bare IRET.

**The page frame is CHECKED, not assumed.** The upper megabyte here is one 4 KB
`0xFF` page aliased everywhere except VRAM, the 13h aperture and the BIOS id
page, so a free window is sixteen fold entries that are mapped and all resolve
to the *same* host address. `x86_ems_set_backing()` tests exactly that and
refuses (`x86_ems_frame_refused`) rather than quietly overlaying the display.

## 7. Where things live

`src/main.c`'s `bonus_layout()`, computed at runtime:

| block | size |
|---|---:|
| 13h palette (absorbs the base's misalignment) | 2 KB |
| open-bus filler, aliased over 0xA0000-0xFFFFF | 4 KB |
| BIOS identification page at 0xFF000 | 4 KB |
| **the arena** — everything else | 143,360 B |

**F0000-FFFFF reads and takes no store** (`x86_rom_protect`, x86_mem.c,
2026-12-17). Both pages used to be mapped like RAM there, so a guest store to
the ROM stuck. Prehistorik 2 looks for that: INT 3's vector points at
F000:00FC, and at the first hit from an enemy it runs `mov al,[bx]` / `xor byte
[bx],55h` / `sub al,[bx]` / `add cs:[62B8h],al`. AL is 0 on a PC; here it was
55h, which turned a `PUSH AX` of its own into a `MOVSW`, and the next `RET`
took a wrong word. The sixteen fold entries now hold a sentinel of their own
(`X86_FOLD_ROM_K`), so each guest access there takes the interpreter's fold
trap and ends in `x86_rom_slow()`: a read gets the page, a store gets the
open-bus page as scratch paper, wiped before the next access. RAM pays nothing;
a read of the ROM costs a C call. C0000-EFFFF stays as it was (the EMS frame
and the UMBs live there), and host code writes the ROM through
`x86_guest_ptr()` as before. `tests/test_rom.py`.

The `.dsk` sector cache is **not** here: it is `GW_MEM_AHB`, because it is a DMA
staging buffer and D2 SRAM is the only SRAM DMA1/DMA2 can reach, and because
`GW_MEM_AHB` is the only ABI pool with a real `free()`. No folder title reads a
sector, so the guest has that block now: §9j.

**RAM_EMU exhaustion is SILENT.** `ram_malloc()` bound-checks and returns NULL,
so nothing is corrupted — but a caller that tolerates NULL loses a feature with
no message, which is what happened to the open-bus filler. Measure
`__CORE_BSS_END__` before and after any core change; the core's TEXT is in this
region too, so code growth counts.

## 8. DTCM is a tier too, and its free space was over-reported by a stack

DTCM is 128 KB at `0x20000000`, handed out by the firmware's `dtc_malloc()`
bump pool. The core takes **43,228 B** of it, all of it on a per-access path
bar one entry:

| block | size | touched |
|---|---:|---|
| `X86CPUState` | 2,268 | every instruction |
| fold table (`R9`) | 16,384 | every memory access |
| mode records (`R2`) | 16,384 | every dispatch (8,192 + 8 KB align) |
| pager page table | 8,192 | **on a FAULT, not on an access** |

**The pool ends at `__dtc_padding_end__` = `0x2001A000`, not at `0x20020000`.**
The 24 KB above it is `_Min_Stack_Size` + `_Stack_Redzone_Size` — the main
stack (`STM32H7B0VBTx_SDCARD.ld`, `._dtcm_free`). `core_dtcm_headroom_max`
computed its bound against the end of the RAM instead and therefore
**over-reported free DTCM by 24,576 bytes on every reading this project has
ever taken** — the "96,068 B free" in `TOOLING.md` and the 87,844 quoted into a
task plan are both that error. Fixed in `src/main.c`; it now reads **63,268**.

### The 13h aperture does not fit here, and that is measured

Moving the 65,536-byte VGA aperture out of the arena and into DTCM was tried,
on the strength of the wrong number. `dtc_malloc()` returns NULL:

```
left   63,268     wanted   65,568     SHORT BY 2,300
```

The attempt is kept, not deleted — it costs one failed call at init, it is what
made the headroom bug visible, and `x86_vga_aperture_dtcm_fail` says on every
boot that it is still failing. The fallback to `x86_arena_claim()` is the old
path unchanged, so a picture is never at risk.

**The only route left is to evict the pager page table**, the one DTCM tenant
that is not on a per-access path. That leaves 71,460 and fits the aperture with
5,892 to spare, and it would free 65,536 B of arena — enough for one extra Mode
Y real page with **no donated frames**. It is not taken here because the memory
it moves to is not free either: RAM_EMU costs two pager frames
(`x86_pg_frames_total` 160 → 158) and the AHB heap's free space is not knowable
from a link map. That is a trade to decide, not a refactor to slip in.

### DMA2D can never reach the aperture if it moves here

DMA1/DMA2 and Chrom-ART **cannot address DTCM** — it is CPU-private, off the
AXI matrix. So an aperture in DTCM forecloses Queue B5's DMA2D A/B of the
chained 13h blit entirely: the engine would have nothing it could read. This is
recorded so it is not rediscovered as a bug in the DMA2D path. `X86_VIDEO_DMA2D`
defaults to 0, so there is no conflict today.

## 9. The pager pass of 2026-11-19..21 — three rules changed, all measured on the console

Every number here is tier 3 (console, overclock 0). The tools are in
[`TOOLING.md`](../TOOLING.md), "Playing a title on the console".

### 9a. Victims by reference AGE, not frame order (`3ac683c`)

`pg_hot` was a fault COUNT: +1 at a real fault, +1 per 5 s working-set window,
halved by every clock sweep. Under a burst of evictions the sweep zeroed it for
everything and victims went in frame order -- some of them pages the guest
wanted straight back. It is now a reference HISTORY, newest window in the top
bit: any fault sets bit 7; `x86_pager_age()`, every `X86_PG_AGE_FRAMES` (30)
frames at the frame boundary after the seam flush, shifts it and unmaps the
resident pages (the working-set sampler's own mechanism) so the next touch is
seen. `evict_one()` makes one sweep from the hand for the smallest history the
vetoes allow.

WOLF3D in play touches 75-112 pages per 5 s window with 123 frames, and was
still evicting two a second. `wolf3d-shoot.tl`, 30 s of play, 2+2: evictions
53/51 -> 36/33, SD time 1,328/1,378 -> 1,077/973 ms, audio halves missed 37/38
-> 27/25. The price is ~3,200 reinstall faults per 30 s.

### 9b. A FILE page that did not change is not written again (`0c519aa`)

A FILE-tier page had no in-memory authority, so every eviction rewrote its
4 KB (~12 ms). Its contents are hashed (32 bits, in the pager's table block:
`X86_PG_TABLE_BYTES` + 1,024) when it is filled from the pagefile and again at
eviction; equal means the slot still holds these bytes and the page is dropped
with no I/O (`x86_pg_drop_same`). Sound because the slot ring never hands out a
live slot and only a writeback writes one.

**Who it is for.** Not WOLF3D: every page it evicts has changed, and it gains
nothing (measured twice, before and after it landed). It is the DOS/4GW titles,
whose 8 MB live in a locked XMS block ON THE CARD and are read far more than
written:

| 180 s on the console | before | after |
|---|---|---|
| Dark Forces from its mouse notice, instructions | 189 M | 316 M |
| Dark Forces, SD time | 82 s | 45 s |
| Dark Forces, evictions dropped unwritten | 0 | 6,508 of 8,247 |
| Doom in its demo, instructions per 10 s | ~1.3 M | ~2.3 M |

**Doom is still ~0.2 fps**: ~80 faults a second on ~122 frames. It is short of
RAM, not of CPU, and no rule in this section changes that. What would is the
project's original design -- read-mostly pages backed by memory-mapped NOR,
which needs no frame at all (`X86_NOR_SNAP` is compiled out today).

### 9b'. XMS in its own file (2026-12-02)

XMS lived in the pagefile from byte 8 MB on, and the firmware builds FatFs with
`FF_USE_FASTSEEK 0`: a seek that is not forward of the handle's current
cluster walks the chain from the START of the file. Doom's demo spent 258 ms of
every second in `fseek` alone (`xms_us_seek`, split out of `xms_us_read`/
`_write` for this), 42% of its XMS time. XMS is now `x86xms.swp` beside
`x86page.swp`, at offset 0, with its own handle (`xms_file()`); savestates
read and write it in the same format.

| Doom demo, 30 s on the console | pagefile + 8 MB | own file |
|---|---|---|
| `xms_us_seek` | 258 ms/s | 138 ms/s |
| XMS read / written | 280 / 84 KB/s | 367 / 100 KB/s |
| card time per KB moved | 1.70 ms | 1.30 ms |

Still ~0.28 M insns/s: the card is ~62% of the time either way. What is left
of the seek is the walk inside XMS itself; more read handles positioned in
different zones would shorten it (the firmware allows 6 open files).

**And the frame's slice was halved by the card.** The interpreter call that
serves a page fault waits for the card inside the call, so in Doom nearly every
call ran past `GUEST_ASM_MS_MAX` and the overrun rule halved `max_slice` to the
floor: a sliver of guest a frame, then the paint and a wait for the panel. The
zones build put 13% of Doom's wall in that wait. The overrun rule now cuts the
CALL (sub-slice, chunk: the watchdog is still fed between calls) every time,
and the frame's budget only when the call's CPU time -- its time minus the
card's -- is over. Doom's demo, 30 s on the console: 264-279 K -> 316 K
insns/s, XMS 467 -> 581 KB/s moved, the card 60% -> 78% of the wall (the
panel drops to ~11 refreshes a second, which a 0.2 fps game does not see).
WOLF3D from the title into play (`wolf3d-hw.tl`, 61 s): 51.3 / 51.2 fps,
2.35 / 2.36 M insns/s, 71 / 72 evictions -- unchanged.

### 9c. No SHRINK that cannot shrink (`a0900b2`)

The video side answers `X86_PG_POLICY_SHRINK` by returning the whole loan and
borrowing again inside the reserve, and what comes back is ZEROED. Pressure is
a state, not an event -- the thrash arm holds for a whole sampler window -- so
while the loan already fitted the reserve that round trip lent the same frames
on every tick and its only effect was to erase the EGA card's second piece.
KEEN4 entering Border Village: 600 shrink signals in one level load and black
bands where the game had drawn in between. Intermittent (it depends on where
the window falls) and present in `5624ae8` too: four runs of nine.

`x86_pager_policy_tick()` now holds unless `frame_count - donated_frames <
reserve_eff`. After: shrink signals 1-2, evictions ~122 -> ~83, the level whole
in two runs of three and one small box in the third.

**Then the shrink itself went (2026-11-21).** One small box was still left in
one run of three: a REAL shrink at the level load, dropping what it could not
evacuate. Growing the piece back in place was built and worked (the patch is
kept as `build/run/patches/keen4-grow-in-place-NOT-NEEDED.patch`), and then
turned out to be unnecessary: with `X86_PG_POLICY_NO_SHRINK=1` the level came
up whole every time, for ~15 more evictions and 0.2 s of card time over the
whole load -- an eviction is cheap now (§9a, §9b). So the rule is:

> **SHRINK only for thrash that lasts** -- more than `X86_PG_THRASH_EV` (32)
> evictions in TWO sampler windows running. The working-set watermark alone
> holds the loan.

The watermark was there to hand frames back BEFORE the first pagefile write,
when one cost up to 433 ms. It costs ~12 ms now and often nothing, and what the
shrink destroys is a picture the game will not redraw. Console, KEEN4 into
Border Village, three runs: level whole in all three, card 65,536 offsets
throughout, 0 shrink signals; six captures walking left with no black block.
`tests/test_paging.py`'s policy arm now asserts exactly this (the loan holds
while the set grows; SHRINK on the second thrash window and not the first).
`x86_pager_reset()` also clears the sampler's history, which used to hand the
next title the last title's working set as its reserve.

### 9d. The arena's idle top, lent to the pager (2026-12-02)

Dark Forces in a level holds only mode 13h's 64 KB of the ~36 arena pages,
and its time goes on the card for want of frames. The arena now lends its
free top -- everything above 64 KB -- to the pager as lend slot 1 (slot 0 is
fb2, `src/main.c` single_fb): `x86_arena_loan_take()` marks the pages
`LOAN_OWNER`, and `claim_inner()` calls the reclaim hook before ANY claim
while a loan is out, so a mode change never fails or shrinks because of it;
the guest's pages in those frames are written out first. The frame loop
re-lends every 64 frames once the top is free again (`arena_loan_tick`).
The 13h aperture is claimed before CGA so that in a 256-colour mode the free
run is the whole top: 20 pages instead of 12.

| Dark Forces level, console | 155 frames | + fb2 (`vsync_lock=2`) | + loan |
|---|---|---|---|
| frames | 155 | 173 | 185 |
| insns/s | 0.79-0.91 M | 0.73-0.86 M | 0.89-0.92 M |
| evictions/s | ~107 | 72-94 | 87-92 |
| card share of the wall | 56-61% | 46-57% | 46-52% |

A modest and noisy gain: the windows move 10% between runs of the same build.
The card itself is not faster at any request size (~1.5 MB/s read, 0.42 MB/s
XMS write: 9.7 ms a page, 3.5x a read). Writes are ~20 of the ~90 evictions
a second and half the card time.

### 9e. Clean first: the victim that costs no write (2026-12-02)

`evict_one()` took the coldest page whatever it cost. When that page would be
written (`frame_dirty()`: the eviction's own tests, hash included) and the
coldest OTHER page still carrying `PG_FILE_SAME` is at most one ageing pass
warmer (`pg_hot` up to twice the victim's) and its hash still matches, that
page goes instead (`clean_redirect()`, `x86_pg_clean_pick`). A page found
changed loses `PG_FILE_SAME` for good (`x86_pg_clean_miss`), so nothing is
hashed twice for nothing. `X86_PG_CLEAN_WIN=0` builds it out.

Two drafts never fired, and both are worth knowing: a fixed bound
(`pg_hot < 0x20`) sits below the victims themselves, and trusting
`PG_FILE_SAME` on the victim is wrong -- a page read from the pagefile keeps
the flag until its hash is checked, so most WRITTEN pages carry it.

| Dark Forces level, console, 185 frames, 3 x 20 s | coldest | clean first |
|---|---|---|
| insns/s | 0.89-0.92 M | 0.99-1.03 M (other runs 0.83-1.13) |
| writebacks/s | 18-22 | 9-14 |
| XMS written | 71-88 KB/s | 35-55 KB/s |
| card share of the wall | 46-52% | ~40% |
| redirected / found changed | -- | 47-69 / 8-13 a second |

Where the 228 bytes went is a frame each way: inline it crossed RAM_EMU's page
step, in RAM_UC it crossed that segment's page boundary (one arena page fewer
for §9d's loan). `frame_dirty()` is in RAM_UC, `clean_redirect()` in ITCM
(16 B left there), and `x86_pager_set_tables()` moved to the ONCE section.

### 9f. Ageing by evictions -- built, measured, REMOVED (2026-12-02/03)

§9a's history moves once every 30 PANEL frames, which is seconds for a
card-bound title, while Doom turns its whole pool over in under one. So an
eviction was made to count too: a quarter of the pool gone since the last pass
ran `x86_pager_age()` between two interpreter calls. With 1 KB card commands
it helped Doom (0.66-0.88 -> 0.82-0.95 M insns/s). After §9g it does not, and
it weakens clean-first (the writebacks come back):

| walking, console, 3 x 46 s, after §9g | Dark Forces | Doom |
|---|---|---|
| clean first, frames only (KEPT) | 1.27-1.43 M, wb 1-7/s | 1.06-1.26 M, wb 0-1/s |
| + ageing every pool/4 evictions | 1.13-1.20 M, wb 18-23/s | 1.07-1.20 M, wb 8-17/s |
| + ageing every pool/2 evictions | 1.18-1.21 M | 1.04-1.13 M |
| clean first with window 0 (equal age only) | 1.09-1.10 M | 0.99-1.06 M |
| no clean first, ageing by evictions | 1.10-1.14 M | 0.91-1.07 M |
| no clean first, frames only | 1.16-1.19 M | 0.81-1.05 M |
| the tree before §9d (1 KB commands) | 0.82-0.86 M | 0.69-0.75 M |

Do not re-propose it without a new reason. `X86_PG_CLEAN_SHIFT` (1) is the
window that won.

**What clean-first costs, and one more thing that did not fix it.** During a
LEVEL LOAD it evicts four times what the coldest-page picker did (Dark Forces
to the HUD: 20,288 evictions against 5,007; pagefile reads 15.5 s against
0.3 s), because the loader's fresh data pages are dirty and its code pages
are clean, and with frame ageing they all look equally old. The load takes
the same 171 s either way -- the card time is 49 s against 58 s, the faster
transfers paying for the extra ones -- so nothing regressed, but ~20 s is
there to be had. Refusing a clean page touched since the last ageing pass
(`pg_hot >= 0x80`) took the load's card time to 28 s and gave play back to
the no-clean-first number in Dark Forces (1.17 M against 1.26-1.36 M):
REJECTED on that. (A Doom figure of 0.52-0.58 M was quoted for it at first;
its capture shows the skill menu over the demo, not play, and it is
withdrawn -- the variant has no valid Doom measurement.) A fix has to tell loading from
playing, which `pg_hot` at frame granularity cannot.

**And clean-first found a real seam bug.** `x86_seam_sync()` noted its two
granules in the livemap AFTER faulting them in, so the low granule's fault
could evict the neighbour (a stale `k1`: garbage pulled, the push refused at
the flush, overflow reason 8) and the neighbour's could evict the low one from
under `slack`. A coldest-page picker almost never chose them; clean-first did,
6 times in five minutes of Doom (`X86_DBG_SEAM`). The notes are now made
before either fault: 0 in the same run, 3,079 vetoes (`x86_livemap_hits`).
The one overflow left is reason 3 at 0xAFFFC, the aperture's edge, as before.

### 9g. One card command per transfer (reads 2026-12-02/03, writes 2026-12-17)

**The card was never bus-limited at 1.5 MB/s; stdio was cutting every
transfer into 1 KB pieces.** `abi->fread`/`fwrite` are the firmware's
newlib-nano stdio and a stream's buffer there is 1 KB (read off the device:
`_bf._size` = 1024 on every stream), so a 4 KB page was four `f_read()`s of two
sectors each -- four card commands. The "same rate at any request size"
measured earlier that day was this.

`sd_fread()` and `sd_fwrite()` (`src/main.c`) make the caller's memory the
stream's buffer for the length of one call: the refill, or the flush, is then
ONE `f_read()`/`f_write()` of the whole transfer, straight to or from where it
belongs, with no copy. The stream's own buffer is put back before returning
(`fclose()` frees it). They lean on newlib's `FILE` layout (`_p`, `_r`, `_w`,
`_flags`, `_bf`); `X86_SD_DIRECT=0` builds both out, `X86_SD_WRITE4K=0` the
writes alone. Reads: the pagefile, XMS, the `.dsk`, the CD image and the folder
mount. Writes: the pagefile and XMS.

**The whole write only where it pays and was proven: the SPI1 mount
(2026-12-18).** retro-go SD drives the card two ways (`gw_sdcard.c`): Tim
Schuerewegen's mod on the SPI1 peripheral, or Yota9's, bit-banged over the
external flash's own OSPI pins, where the flash is off the bus for the whole of
every card call (the firmware refuses to overclock that one). The gain is the
SPI1 driver's: one CMD25 for the page instead of four. Yota9's driver writes
sector by sector (`CMD24`) whatever the count (`user_diskio_softspi.c`), so a
whole page there would gain nothing and only keep the flash off the bus in one
window four times as long. Nobody has tried that, so `sd_fwrite()` sends the
page whole only while `RCC_APB2ENR.SPI1EN` (bit 12) is set, and otherwise takes
stdio's 1 KB path, as before. Its READS already take such windows -- one `CMD18`
burst per call, whole on both mounts since v0.1.0 (2026-12-04) -- with no report
either way; we know of no Yota9 console running DosAT.

`sdcard_init()` tries SPI1 first, and `HAL_SPI_MspDeInit` switches the clock off
again when no card answers there; nothing else touches it until sleep or the
return to the launcher (`sdcard_deinit()`). The firmware ABI does not export
`sdcard_hw_type`. The register is RCC + **0x150** on the H7B0 (0x58024550): the
firmware's compiled `HAL_SPI_MspInit` sets the bit there, and the CMSIS header's
"Address offset: 0xF0" comment is the H743's. The owner's console read
0x00401001 (TIM1, SPI1, SAI1) at 0x150 on 2026-12-16 and at 0xF0 on 12-17: 0xF0
is an undocumented alias, read by the first draft of this check and replaced
before it shipped. `x86_sd_mount` says which way the last write that could go
whole went: 1 = whole; 2 = stdio, not SPI1; 0 = none yet.
A build with `EXTRA_CFLAGS=-DX86_SD_WRITE4K=2` sends the page whole on any mount.

**gwemu never shows the bit.** Its firmware mounts the card on SPI1
(`sdcard_hw_type` = 2, `gnw_h7b0_spi.c` with `ssi-sd`), but its RCC lays the
enable registers out as the H743's (`APB2ENR` at 0xF0) and drops writes to 0x150
(write mask 0), so both addresses read 0 -- TIM1 and SAI1 too. Tier 2 therefore
takes stdio's path for page writes; `EXTRA_CFLAGS=-DX86_SD_WRITE4K=2` puts the
whole write back under gwemu. The numbers below are the console's (tier 3,
SPI1).

| console | 1 KB pieces | one command |
|---|---|---|
| XMS read, Doom E1M1 walking | 0.68 ms/KB (1.5 MB/s) | 0.36-0.46 ms/KB (2.2-2.8 MB/s) |
| 4 KB write, random slots (`X86_SDW_STRESS`) | 11.3 ms, worst 153 | 3.5 ms, worst 40 |
| seek, Doom E1M1 walking | 138 ms/s | 40-70 ms/s |

Launch to the title screen, the flash tier's copy already made (2026-12-17):
Doom 41-45 s -> 20-25, Doom II 63 -> 29-34, Heretic 45 -> 32-34. A title's
FIRST launches, with no copy yet, are bound by the READS: Doom II still took
63-66 s with 4 KB writes (20,000 pages read, against 3,500 once the copy is
made), and with the tier compiled out neither build got there in three minutes.

**The writes were blamed for two weeks and are sound.** The first version did
writes too, and Monkey Island (EGA), launched over and over, died at the same
point of its start in 1-3 of every 12 launches; with stdio's 1 KB writes, never
(0/12, 0/14, 0/8). No alignment, cache or size cap changed it, so it was
written down here as "the same trick for writes CORRUPTS", and the writes went
back to four commands. What it really was, found 2026-12-17:

- `X86_SDW_STRESS` on the console: 5,600 pages written each way to random
  slots, every one read back right, and the control (a page deliberately not
  written) noticed.
- Monkey hung with 15 of its 15 pages read back and verified.
- The screen of a hung launch says it: "run-time error R6003 - integer divide
  by 0". The game had ended ITSELF, in its own timer calibration, because our
  tick plan put the first tick too far away (docs/13, "Monkey Island (EGA)"). Slow writes
  made the frame before it long and the plan right by luck.

The lesson: "it only fails with X" named the trigger, not the cause, and the
picture of the failure was on the panel all along. LOOK at the screen of a hung
title before reading its memory.

**Independent evidence, and the general fix.** `sdbench-gnw` (landsat77), a
card benchmark on the same firmware file functions, measured on THIS console
and card (SanDisk 32 GB exFAT, v1.1.1, 2026-12-03): 1.80 MB/s at 64 KB blocks,
1.82 at 512 B, random 4 KB read 2.33 ms, random 4 KB write 12.9 ms. Block size
makes no difference because the request size never reaches the card. Every other
core reads and writes through `fread`/`fwrite` the same way, so a larger stream
buffer (`setvbuf`), or raw `f_read`/`f_write` in the ABI, would serve them all
from the FIRMWARE.

A 4 KB read is now ~1.6 ms, of which ~1.0 is the bus at 32 MHz: read-ahead
does not pay. What is left is the NUMBER of reads -- more frames, or §10.
`nor_cow_locked()`'s body is built out of the core to pay for `sd_fread` in
RAM_UC (`X86_NOR_SNAP=0` never attaches a snapshot).

**Open (tier 2, gwemu):** `tests/test_timeline.py` now fails about one run in six (a
launcher-phase key attributed to the core). Not seen in 5 runs with
`X86_SD_DIRECT=0`; not investigated.

### 9h. At a mode set the 16-colour card comes first (2026-12-17)

The reserve is what the guest touched in the last two windows, and a ratchet
keeps the highest it has been. A title that sets 0Dh right after unpacking itself
is at its peak just then, and the card it got for it lasted the session.

Prehistorik 2, gwemu tier 2, titles skipped with the button (143 and 144 pages
touched in the window before 0Dh, of 153 frames):

| | reserve | card | stores lost in level 1 |
|---|---:|---:|---:|
| before | 151 -- by the ratchet: the set was down to 95 in the level | 36,864 | 33,412 |
| now | capped at 104 | **65,536** | **0** |

DOSBox-X's level 1 uses all 256 pages of 256 offsets, so any shorter card has
black holes in it. Whole, the picture is the same as DOSBox-X's, 0 pixels of
64,000 apart. A player who waits at the titles never saw it: the owner's video
and the console this day had the full card.

So at a mode set (`ega_card_extend(1)`, `x86_video.c`) the measured reserve may
keep `x86_vga_ega_guest_frames` (104) from the card and no more. 0Dh set again
while it is up gives a short card its second piece back as well: the card is
blank at that moment, so nothing drawn can be lost. In play nothing changed: GROW
and the re-loan after a SHRINK still go by the measured reserve.

**A loan the cap forced is judged by what comes after it.** The policy waits for
two sampler windows of its own before it learns or shrinks, and the ratchet
starts again with the loan. The windows before it are the load that made the set
big, and the loan's own evictions are its price; counted, they took the card away
while the level was being drawn. And with the load's peak still in the ratchet
(152), the first SHRINK of the session, whenever it came, could lend nothing
back: 36,864 offsets again, in the middle of a level.

`tests/test_paging.py` (the last eight of the policy arm; three fail without the
grace) and `egacap_checks()` in `tests/test_video.py` (with the cap at 0, the old
rule, the same pool lends nothing) hold both halves. **Silicon unmeasured**: what
up to ~40 evictions at the mode set cost there, against the ~10 a short card took
(§9c: ~12 ms each at worst, often nothing).

Seen in passing, not changed: the policy's `live` is `frame_count` less the
donation, and that keeps counting the frames of a loan slot (§9d) once they went
back to their owner -- 9 in Prehistorik 2. After one the guest has that many
fewer than the arithmetic says, and a SHRINK comes later than written or not at
all. `x86_pg_frames_total` is the true count.

### 9i. The code frame is not a victim (2026-12-23)

**A trap inside an instruction runs the picker before the handler has read
the rest of the instruction.** `69`/`6B` IMUL, `C0`/`C1`, `F6`/`F7` TEST and
`0F A4`/`AC` read their immediate through R10 after the memory operand's trap.
`evict_one()` vetoed the faulting page, pinned pages and the livemap ring, so
under pressure it could hand R10's frame to the faulting page, and the
immediate then came out of that page at the same offset. Nothing else went
wrong: the eviction clears the fold, so the next dispatch folds again. In
Dark Forces' mission 1 load, `imul eax,[eax+1Ch],0A4h` multiplied by
0x7D2400BF, and the wall walk stopped at a MEM_FAULT at 0148:008D4158. That
happened in 3 of 6 loads with no probe attached, and in 5 of 5 with a probe
session held open through the load. The probe was blamed for it at first.

The third veto is `frame_is_code(f, p)`: the frame is refused when
`cpu->code_k` folds the page it holds, or that page's A20 alias, onto it.
Alignment alone is not the test. The tier-1 harness runs its programs from
`test_ram`, which also holds its pool, and an "any page-aligned address" match
vetoed the very victims `test_paging` names. EMS windows, the only other way
to fold a frame, are pinned while mapped (see the EMS item below). The counters are `x86_pg_code_veto` and
`x86_pg_code_veto_pages` (faulting page << 16 | code page). The proof is case
13 of `tests/test_seam.py`'s code arm, and `--frame-negative` reproduces the
Dark Forces product.

It was a cost as well as a bug. On the console, `x86_pg_code_veto` reached
~17,000 in one mission-1 load, ~400 a second in the stalled phase. The counter
moves whenever the sweep meets the code frame before a colder candidate, so it
bounds the averted evictions from above rather than counting them. The load
reached play ~115 s after the briefing, against ~155 s on v0.3.7. Those
figures are from the first form of the check, the alignment match. That form
also spared the same-index frame of each other page-aligned extent.

The audit that went with it found no other stale host pointer across a fault
in the interpreter. It confirmed three problems of another kind:
- `x86_pager_unlend_slot()` evicts pinned EMS backing pages while the EMS
  window entries still point at the frames. `x86_pg_lend_pinned` counts it.
  Fixed 2026-12-24: it maps the windows again (`x86_ems_remap`, §9j).
- One EMS page mapped in two windows lost its pin when either window
  unmapped: pins are one bit per page, not a count. A window then folded a
  frame the picker could take. If code runs from that window, this is the
  same failure as above. A window sliding one page at a time (0-3, then 1-4)
  passes through that state on every step. FIXED: `ems_unmap_window()` only
  unpins a page no other window shows (`ems_shown_elsewhere()`, keyed on
  the global page). The unwind of a failed map stays unconditional: a page
  another window shows is pinned and resident, so its map cannot fail.
  SEEN IN A TITLE 2027-01-01: The Legend of Kyrandia: Hand of Fate draws its
  shapes through a window that had lost its page this way, and wrote one page
  over another: "Lib error 1", "Lib error 3" or a hang at the start of a game,
  in 9 gwemu runs of 11 with 0.7.1 and the builds after 0.7.0, and in 1 of 6
  with 0.5.1 to 0.7.0. The
  proof is phases F-G of `tests/test_ems.py`: the shared page keeps its pin,
  a second handle's page with the same number does not, and freeing both
  handles leaves no backing page pinned. `--negative`
  (`-DX86_EMS_PIN_SHARED=0`) shows the pin gone and the window reading other
  frames after a squeeze.
- `LGDT`/`LIDT` check 4 bytes of a 6-byte operand at the seam; `SXDT` checks
  8. Not fixed.

### 9j. The sector cache's block, lent to the guest (2026-12-24)

**The core reads no sector any more: every title is a folder.** The AHB block
claimed for the `.dsk` cache at start-up was still claimed, 48 KB. A savestate
used it as its transfer buffer and nothing else did. `ahb_lend()` (`src/main.c`)
now lends it to the pager as slot 3 from `guest_reset()` on: 12 more
frames in every title (the claim asks for 8 bytes more a page, so that the last
4,104-byte frame fits). It is ordinary cached
memory for the CPU (the firmware's MPU leaves only the first and last 8 KB of
the AHB SRAM uncached, for its own DMA).

**48 KB, not all that fits.** v0.3.9 takes 64 KB when that heap has 78,000 bytes
free, which it has with either firmware when a title starts straight from
`/CONFIG` (gwemu), and leaves 14.6 KB for the sound cards' buffers (8 KB),
a 1 KB buffer for each open file, and the 4,132 bytes the firmware's flash index
wants for as long as a lookup or a capture lasts. **Without those it asserts: a
blue screen.** Dark Forces, loading, had 3,632 left when its first capture came
(gwemu, 2026-12-24; not seen on the console, where a title that has copies already
makes few). `ft_index` (`src/main.c`) holds 4,160 bytes from before the claim and
gives them back for each lookup and each capture; with none to give there is no
capture (`x86_ft_result` = 6). It also brings the claim down to 48 KB, which
leaves 26.9 (`x86_ahb_free`). That room is not only safety: newlib-nano reads a
file whose buffer it could not allocate one byte at a time.

- A savestate takes it back first and lends it again at the end. The block's
  address and size may differ after a load from another launch, so slot 3 takes
  both from the call instead of from the first lend.
- A frame of it can be DONATED to the arena like any other, and a donation has
  no way back. `x86_pager_donate_to_arena()` therefore passes over every block that
  is lent, or its owner would find part of it in the video card. Until late on
  2026-12-24 it passed over slot 3 only, and an old fault was left in: a mode set
  that wants video pages, with the second screen lent (`vsync_lock`), could take its
  frames, idle and so free of charge; the menu then painted over them, and the
  screen never got them back (the lend arm of `tests/test_paging.py`, slots 0 and 3).
- With the translator on and its cache in that block (`docs/16`), it is not lent.
- Taking a loan back writes out pinned pages too. An EMS window then went on
  pointing at the frame it had left; `x86_pager_unlend_slot()` now maps the
  windows again through `x86_ems_remap()`. This was already possible with the
  module slot, but far less likely: two frames, taken back once.

`-DX86_NO_AHB_FRAMES` builds the core without it, to compare. The tests are the
lend arms of `tests/test_paging.py` and `tests/test_ems.py`; under gwemu, Doom
saved and loaded a state with the block lent. **By itself its gain is not measured
on the console** (together with the rule of §9k it is, there), and an earlier try of
the same idea bought nothing in Dark Forces (2026-12-05: 8 more frames, evictions
480-520 -> 437 a second, instructions per second unchanged). What it should buy is
the frames that the translator costs.

**The pool no longer starts on a page boundary.** It did because frames were
4,096 bytes once; at 4,104 only the first could be on one, and rounding up threw
away up to a whole frame whenever the core's end was just past a boundary. It
starts on 8 bytes now. A core that grows by a few hundred bytes no longer costs
the guest a frame by bad luck.

### 9k. Which page goes: its age against its price (2026-12-24)

§9e takes any unchanged XMS page before any changed one, however busy, in the order
of a history that moves twice a second. Two things are wrong with it now:

- **It never lets go of a changed page while there is an unchanged one**, dead or
  not. When a title loads, it writes: the changed pages fill the pool, the
  unchanged ones are left a handful of frames, and every page the title only reads
  goes round in those. It is what Dark Forces' first mission load looked like on the
  console (2026-12-22).
- That order was right with a card read (~450 k cycles) as the price of a mistake
  and a card write (~980 k) as the price of the other choice. A page of the flash
  tier comes back for ~45 k.

`evict_by_price()` weighs both. Every frame has the number of the LOOK it was
last seen in; the victim is the page with the largest (looks unused) x (weight),
the weight being 16 for a page the flash has, 4 for one the card has as it is,
1 for a changed one, which has to be written first. So a changed page is kept
sixteen times as long as a flash page, and not for ever. While a title is
evicting (two pages since the last look) there is a look every 60 ms; a title
that fits never takes one. An "unchanged" page is proved by its hash before it
goes, as in §9e, and weighed again as a changed one if it is not.

**What it does, counted in the real core** (tier 2: counts, NOT time; Doom's
`-timedemo demo1`, 144 frames, a test build whose pager clock runs by what the
console would have spent, `X86_GW_STORE` in `src/main.c`):

| pages for every 1,000 instructions | from the flash | from the card | written | cycles an instruction, at the prices above |
|---|---:|---:|---:|---:|
| pictures 60-160, old rule | 0.064 | 0.005 | 0.0002 | 5.4 |
| pictures 60-160, new rule | 0.085 | 0.002 | 0.0007 | 5.5 |
| pictures 160-260, old rule | 0.106 | 0.010 | 0.0007 | 9.8 |
| pictures 160-260, new rule | 0.092 | 0.003 | 0.0013 | 6.9 |
| pictures 9-60, before the flash has all its copies, old / new | 0.066 / 0.104 | 0.004 / 0.029 | 0.0012 / 0.0014 | 6.2 / 18.9 |

| pages read while the title starts | old rule | new rule |
|---|---:|---:|
| Doom, launch to its first picture, two runs each | 64,600 / 45,300 | 4,400 / 11,600 |
| Heretic, its first 70 M instructions | 35,400 | 3,100 |
| Dark Forces, launch to the text of its intro | 17,400 | 960 |

Those are first launches, with no copy in the flash: nearly all of the old rule's are
card reads, 1.6 ms each. On a later launch many come from the flash, at a tenth of
that, and the gain is smaller by as much.

**Console (2026-12-24)**, v0.3.10 against this core, translator off: Dark Forces'
first load of mission 1 went from 111 to 84 s and from 113,046 pages to 4,141, and
its walk from 2.37 to 2.77 frames/s, the card from 24 to 9 % of the wall. Doom from
its title to picture 60 of `demo3`: 71 s (41,000 pages, a first launch) against
35-40 (4,300-7,600, some of the copies made).

So **in Doom's play the two are even, and the gain is in the loads** and in a title
as starved as Dark Forces. `scripts/demo_ab.py` prints how long the title took to get
to the stretch.
The one place it is worse is the first minute of a title whose copies are not made
yet.

**The simulation said more, and it was wrong.** `x86_pager.c` built for the PC and
fed with recordings of Doom under QEMU (`tests/pager/replay.py`,
`tests/record/record.py --pages`) first gave the old rule 45 cycles an instruction in
`demo1` and the new one 12. Two reasons, both in the recording: a store that leaves
the page as it was counted as a change (the recorder keeps a hash now), and the real
DOS under QEMU leaves 72 pages touched below 1 MB, 50 of them dead, which the old
rule never evicts: fifty frames it did not have (left out now). What it says today,
132 frames of extended memory and the copies in the flash: 26 against 15 in
`demo1`, 35 against 27 in `demo3`, 3 against 2 in E1M1; still two to four times the
traffic the core itself moves. Use it to choose between weights, not to promise.
The weights are not delicate there: 16/2, 16/4 and 16/8 are within 2 % of each other,
32/8 is 4 % worse and 8/2 11 %; nor is the time between looks, 20 to 120 ms within
3 %. It also says that the FEWER the frames the more the new rule is worth, which is
the translator's case (`docs/16` §3).

**§9f SAYS NOT TO RE-PROPOSE FASTER AGEING WITHOUT A NEW REASON.** The reasons: §9f
aged without weighing, so changed pages went at once and the writes came back; a
card write cost 9.7-12 ms then and 3.5 now; and there was no flash tier, which is
what makes a mistake cheap. The console has the last word, so the old rule is still
there: **`x86_pg_rule` = 0 with the probe, live**, `-DX86_PG_RULE=0` to build with
it. `x86_pg_w_flash`, `x86_pg_w_card` are words too; `x86_pg_looks` counts the looks.
Watch `x86_pg_wb_file`: writes are what killed §9f. If play turns out worse and loads
better, use it only while unchanged pages are scarce (under a quarter of the
frames). The test is `pager_price_arm()` in `tests/test_paging.py`.

**A trap for the next measurement here**: gwemu spends about ten times as much of its
own time on an instruction, so whatever the pager does by the clock it does ten
times as often for the same work, and there the old rule looks better than on the
console.

### 9l. The same choices for less work (2026-12-24, NOT MEASURED ON THE CONSOLE)

With the translator Doom throws out 1,580 pages a second (console, `jit_kb = 112`, 15.5
frames/s) and 21 % of the wall is the copy of the next one out of the flash, which the
flash bus sets. Around it the profile had another 8 % that did not need to be there:

- **The sweep** (§9k) went through every frame, 118 to 130 of them, for each page.
  Between two looks a price only falls and a page that comes in has the lowest, so the
  best price of one sweep is a ceiling for the next: it stops at the first page that
  has it (`price_top`). A look, a decay or a flush of the slots forgets it. With the
  recordings of Doom (`tests/pager/replay.py`, column `sweep`) 16 to 58 frames of 100
  are gone through, and the page is the same one but in 4 cases of 1,000 at most, all
  of them with `--share` (a page of code that was vetoed a moment before).
- **The hash** that says later whether a page changed was a second walk through the
  4 KB just copied. `x86_pager_copy_page()` makes it on the way: the core waits for
  the flash at every line. It reads the four words of a line in order, because a line
  asked for from its middle is two reads for the flash.
- **`x86_code_reloc()`** (the instruction that begins in the last 15 bytes of a page)
  folded each of its 16 bytes on its own. With the translator that page is watched,
  its entry is INVALID, and every one of them was a call to `x86_pager_frame()`,
  which lives in RAM_UC, **uncached**: some 56,000 calls a second in Doom. Now it is
  one fold a page.
- **`x86_jit_known()`**: a watched page that the translator's own table has is not
  asked of the pager again (`x86_pager_watched`, `watched_hit`, `page_host`).

**The lesson**: what goes in RAM_UC (`X86_UC_TEXT`) was chosen when it was rare. The
translator made four of those functions hot. Count the calls with `jit = on` before
putting one there.

**The same again, 2026-12-27**: x86_nor.c is in RAM_UC by the linker script, whole,
and with the flat card (`vga_pages = 3`) its byte traps are every screen store and
load the title makes. They answer the flat card in ITCM now, beside the store leaf,
and the rest of the traps run from RAM_EMU (`NOR_HOT`). Console, Pinball Fantasies
entering the table-select screen: 114 timer ticks a second in the worst second, for
the 140 it needs -> 133. Wolf3D does not use that path and did not move.

`X86_PG_SWEEP_CHECK=1` (the harness has it) makes a whole sweep beside each one that
stops early and counts the times they differ: `pager_sweep_arm()` in
`tests/test_paging.py`.

### 9m. Code runs out of the flash, and a store that changes nothing takes no frame (2026-12-27)

What brings a flash page (§9h) into a frame, on the console, a second of each `demo1`
with the translator:

| | code fetch | store | the host | reads |
|---|---:|---:|---:|---:|
| Hexen | 732 | 231 | 25 | 0 |
| Heretic | 211 | 271 | 27 | 0 |

- **Code** came into a frame at its FIRST fetch (`x86_pg_code_promote = 1`). With the
  translator most of a page's code is fetched once, to be translated, and what runs
  afterwards is the copy in its cache: the frame was paid for nothing. Now it comes in
  after 64 folds. On 12-23, without the translator, the same switch gave Dark Forces
  4 % and was left out: that verdict was about the interpreter.
- **Stores**: of the stores on a page the flash holds, 99.7 % (Doom, Heretic) write what
  is there already. `mem_wr()` in x86_jit.c compares first, and such a store ends there;
  `x86_jit_flash_w` and `x86_jit_silent_w` count them. The interpreter's trap does not
  have the value at hand and does not do it. **Never on the card's window** (0xA0000 to
  0xFFFFF): the first draft read there too, which loads the latches, and Doom fell to
  4.9 frames/s.
- Tried and left out: 512 slots in `direct_rev` instead of 256. Doom maps far more pages
  than that at a time, the bumps went from 6,800 a second to 6,200, and the speed did
  not move (18.1 and 17.8 frames/s).

Console, frames/s of each `demo1`, volume 0, translator on, 96 KB, warm arms:

| | before | now |
|---|---:|---:|
| Doom | 13.4 | 17.8, 18.1, 19.1, 19.3 (16.9 cold) |
| Hexen | 10.6, 10.7 | 11.5, 12.3, 12.6, 13.1, 13.6 |
| Heretic | 5.8, 6.5, 8.4 | 7.4, 9.9, 10.1; the final core 9.8, 9.4, 9.3 |

Dark Forces, walking in mission 1: 3.76 -> 4.02 M insns/s. Wolf3D and Pinball Fantasies have no page in the flash: equal. **Heretic wants
`jit_kb = 96`**: at 48 its cache is emptied a thousand times in one demo and it stays
at 4.6-5.1 with any core; how often it is emptied at 96 (4 to 9 times) is also why its
figures spread so much.

The number of folds hardly matters once it is not 1: 0 (as a data read, 255), 16, 24 and
64 are within the noise in Doom and Heretic.

**Compare a warm arm with a warm arm.** The first arm of a `demo_ab.py` run finds the
flash as another title left it, and the same core gives 9.0 frames/s in Doom there and
13.4 in the second one.

## 10. NOT BUILT: unchanged pages served from flash (design, 2026-12-02)

After §9g a page read is ~1.6 ms and there are 100-200 of them a second in
Doom and Dark Forces: the card is still 25-45% of the wall and what is left is
the NUMBER of reads. Most of them re-read a page that has not changed since it
was last written out (`x86_pg_drop_same` is 80-95% of evictions). A 4 KB
`memcpy` from memory-mapped NOR is expected to be ~0.1 ms (NOT measured).

**The shape.** A promote-on-clean-drop log in the firmware's flash cache:

- at start, `store_data_begin(key, N MB)` (the ABI has `store_data_begin/
  append/finish/abort`, `lookup_data_in_flash`, `flash_cache_usable_size`:
  `gw_firmware_abi.h`; check the slots for NULL on the console's firmware);
- in `evict_frame()`'s drop-same branch, on a page's SECOND unchanged drop,
  append the frame to the log, remember page -> log slot, set `PG_TIER_NOR`;
- `fill_frame()`'s NOR case and `page_is_clean()`'s memcmp already exist
  (§1); `nor_page_of()` becomes an index lookup;
- a page found changed at eviction goes back to FILE through the ordinary
  writeback and its log slot is abandoned; a full log stops promoting;
- the stream is never finished and is aborted at reset, so nothing stale can
  be found by a later run.

**The API is proven on this console.** The owner's ScummVM core
(`scummvm-retro-go-sd`, `src/platform_core.c`) copies whole games into the
flash with exactly these calls -- `store_data_begin`, `store_data_append` in
16 KB pieces behind a progress bar, `store_data_finish`, `lookup_data_in_flash`
-- and reads them in place afterwards. Its README notes the granularity is the
chip's erase block: 4 KB on most, 256 KB on Spansion parts. What it does NOT
show is an append made while a game is running and playing audio.

**What it needs before a line is written** -- all four on the console:

1. `flash_cache_usable_size()`, and what the log would push out of the cache
   (it is the owner's cached ROMs: THIS NEEDS HIS SAY-SO);
2. the time of one 4 KB append (erase amortised + program), and what audio
   does during it -- XIP is unmapped while the flash programs, so nothing of
   ours may run from or read extflash in an interrupt then;
3. the time of a 4 KB copy out of XIP;
4. how many distinct pages are ever dropped unchanged twice (the log's size).

**Cost.** A `uint16` index per alias page (4 KB: one frame, or the pager's
table block in DTCM), ~200 B of code beside `writeback()`, and the begin/abort
in the ONCE section. Flash wear: N MB erased per launch of such a title.
A savestate must copy NOR-tier pages. gwemu proves nothing about OCTOSPI.

**Not this:** mapping the fold straight at `0x9...` with no frame at all. The
fold check is `ADDS; BMI` and flash has bit 31 set, so every access to such a
page traps (`MEM_TRAP`); there are no permission bits, and a flash page has no
seam slack. Only worth it for pages touched a few hundred times per residency,
and only after the log's counters say such pages exist.

## The flash tier (XMS pages that never change) — 2026-12-03, EXPERIMENTAL

**Measured first (tier 3, Doom E1M1 walking, 138 s):** all 17,967 XMS-file
reads fell on 178 distinct pages; the hottest 100 took 94.5%. Two other launches
held the same bytes in the same place for 151–157 of those 178 (91–95% of the
reads), and 92.6% of all 1,772 swapped pages. Only 22% of the reads were on
pages that are the `.dsk` verbatim, so caching the image alone would not do it.
The title's working set is about 180 pages larger than the pool, read-only in
play, and repeatable.

**What it does** (`src/main.c`, `X86_FLASH_TIER`, `ft_*`). Blobs in the
firmware's flash cache (`store_data_begin/append/finish`,
`lookup_data_in_flash`), key `dosat/<image>/z<a..p>`: a `uint16 map[2048]`
block, then pages. A page is **valid** only after the guest's own bytes, on the
way to the card, compare equal to a blob's copy; a store that differs clears it.
A valid page is read with one `memcpy` from the mapped flash. The file is still
written, so it remains the authority (savestates read it). Nothing in flash is
ever trusted unproven, so a title that lays memory out differently simply gains
nothing.

**When it writes.** `ft_poll()`, once a second: at least `FT_NEW_MIN` (128)
pages read from the card twice with no store between and served by no blob, and
`FT_GAP_MS` (15 s) since the last write. Only the NEW pages go into a new blob
(up to 16 per title). The first trigger tried — "the `.dsk` went quiet after a
load" — fired once at Doom's start-up with 85 pages and never in the level,
because Doom loads a level out of memory it already holds.

**Numbers (tier 3, manual capture of 933 pages, 13 s by hand -- the counter says ~23 ms a page, 137 pages in 3.2 s, 2026-12-24):** same launch 1.23 →
1.71–1.75 M insns/s, card 30% → 3–4% of wall; a NEW launch with the blob
already there matched 875/933 and ran 1.54–1.60 M against ~1.30, card 7–12%,
card bytes read up to the level 110 MB → 31 MB. **The automatic trigger with
the 128-page rule is NOT yet measured.**

**Costs and rules.** Two pager frames (tables). The flash cache is a ring shared
with every other core: a write may evict another emulator's cached ROM, which is
then re-cached on its next launch. Programming unmaps the flash, the source must
be RAM in 256-byte multiples, and the D-cache over the blob is invalidated after
`finish`. The firmware's own progress bar paints with its palette indices —
under a 256-colour guest palette a pale box with no text — so the box is ours
(`x86_osk_progress`). The swap files read as 0 bytes over `sdpull` while the
core holds them open (FAT size is written at close): a study build has to close
them periodically.

**Sixteen blobs fill up, and then a blob is REPLACED (2026-12-04).** Some hot
pages are steady within a launch and different in the next, so every launch
adds a blob or two that no later launch can use. Measured on the console after
a night of launches: 16 blobs, 1,443 pages, three of them serving 869 and the
other thirteen 2 between them -- and with every slot taken nothing more could
be learnt: Doom E1M1 walking back to 1.66 M insns/s, 100 card reads a second,
card 19% of the wall. Now, with no slot free, the blob serving the fewest pages
is replaced if it serves fewer than half of what is waiting; its live pages go
into the new blob. The firmware's cache has no delete and a second store under
one key leaves two entries, so **a key is never used twice**: the first sixteen
are `z<a..p>`, later ones `y<id>`, and which sixteen are current is a 40-byte
list beside the image, `<image>.ftd`. Losing that file loses only the
replacements. Same console, same level after the change: three ~1 s captures
in the first minutes, then 1.82-1.99 M insns/s, card 6-9%.

**A few pages read over and over are written too (2026-12-04).** The trigger
counted pages, and Doom in E1M1 was left with 24 hot ones under `FT_NEW_MIN`:
40 card reads a second between them, ~10% of the wall, never captured. A
capture is now also due with 8 pages (`FT_HEAT_PAGES`) once they have cost 512
card reads since their last store (`FT_HEAT_MIN`). Console, three walks: card
9.5-9.8% -> 3.1-5.6% of the wall, 2.11-2.12 M -> 2.16-2.24 M insns/s; the
captures are 11-25 pages, 0.4-1 s each.

**The firmware needs 4,132 bytes of its own heap for it (2026-12-24)**, and
asserts without them: `ft_index` keeps them, §9j. They are lent, too, to the
firmware's menu and to POWER while the key is down and until the call returns
(the list of saves takes 2.1 KB, each file 1 KB), and to a sound buffer of ours
that finds no room (`io_alloc_ahb()`). After the claim 26.9 KB stay free in
gwemu, 18.1 on the console (its firmware of 22 December 2026): `x86_ahb_free`,
the largest block left then, and again at each capture. `test_core_retrogo`
fails under 16 KB. In play, on the console: Another World 7.0 KB, Dune II,
Indiana Jones 4 and Doom 7.5 (`demo_ab.py --heap`), Dark Forces 5.0 (its largest
block, all through mission 1's load, 8 captures). What 0.3.10 costs at a start:
nothing. Doom's first launch, no copy in the flash, 60 frames into the demo:
80.0 and 81.5 s with 0.3.9, 71.6 and 70.8 with 0.3.10 (`--fresh`, by turns).

**Not done:** skipping the card write when a page matches (the savestate path
would have to read flash); Dark Forces and any title but Doom; audio during a
write; what the progress box looks like in text/EGA modes.
