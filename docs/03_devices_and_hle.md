# Device Emulation & FatFs High-Level Emulation (HLE)

## 1. Minimal PC Devices
To support Windows Protected Mode and standard DOS applications, we must implement a minimal subset of PC hardware in Thumb v2 assembly:
- **PIT (Programmable Interval Timer)**: Required for OS scheduling.
- **PIC (Programmable Interrupt Controller)**: Required for hardware interrupt routing.
- **Keyboard (PS/2)**: Interfaced via Retro-Go's input ABI.
- **VGA**: Requires specialized memory mapping.

## 2. VGA Memory Management
The STM32H7B0VB has a ~154KB Framebuffer. 
Standard VGA text and CGA graphics require 32KB of VRAM. This 32KB is permanently allocated from the AXI SRAM pool.

### EGA 256KB Mode
When a guest requests EGA high-resolution graphics (which requires 256KB of VRAM), we cannot satisfy it with the base 32KB allocation.
- We will dynamically borrow the additional **224KB** from the AXI guest RAM pool (~840KB).
- This temporarily reduces the available physical RAM for guest pages, causing more aggressive swapping to the SD card.
- However, games utilizing EGA 256KB typically require less raw guest RAM, making this dynamic borrowing acceptable.
- VGA accesses will be trapped and translated linearly to this memory block, which is periodically blitted to the Retro-Go framebuffer via DMA2D or CPU depending on format.

## 3. Storage & FatFs High-Level Emulation (HLE)
Emulating a raw IDE controller (INT 13h) and forcing the guest OS to run its own FAT driver results in double-caching (the guest caches sectors in its RAM, and Retro-Go/FatFs caches them again), destroying performance.

To circumvent this, we will use **High-Level Emulation (HLE) for disk I/O**.

### Implementation Strategy
1. **Intercept DOS Interrupts**: We will hook INT 21h (DOS API) at the emulator level before the x86 CPU executes the interrupt.
2. **Translate API Calls**: When the guest requests a file open/read/write, we translate the INT 21h registers into direct `f_open`, `f_read`, `f_write` calls to the host's **FatFs** library.
3. **Bypass Guest OS Layers**: The guest OS's block layer and FAT driver are entirely bypassed. Data is DMA'd directly from the SD card into the guest's memory buffer in AXI RAM.

### Backend Pagefile Priority
Because guest disk I/O is routed through our HLE layer, we can strictly control SD card bandwidth. 
We will implement an I/O arbiter that prioritizes reads/writes to our **Backend Pagefile** (used for COW memory swapping) over standard guest file I/O. This ensures that memory page faults are resolved with minimum latency, preventing CPU starvation.

### The CD-ROM drive (x86_cd.c, 2026-12-02)
Same HLE idea, one level up: no ATAPI, no MSCDEX driver code, no CDFS
redirector. A title whose `.cfg` names `[cd] image` (or a DOSBox
`imgmount d X -t iso` line) gets drive **D:** answered directly:

- **MSCDEX** is INT 2Fh AH=15h (x86_hle.c routes it; absent unless mounted,
  so `AX=1500h` leaves BX=0 on every other title). 00/01/02-05/08/0B/0C/0D
  and the 10h device requests a game actually sends: IOCTL input 0/1/4/6/7/8/
  9/0Ah/0Bh/0Ch/0Fh, READ LONG (HSG or Red Book), seek/play/stop/resume as
  silent successes. The device header `MSCD001` sits at F000:F800, the BIOS
  page's free stretch, with RETF entries.
- **INT 21h** goes through `x86_cd_int21()` first; anything not on D: (another
  letter, or no letter while C: is current) falls through to the hard-disk
  path unchanged. The CD keeps its own CWD and its own "current drive" flag
  (0Eh/19h); handles share the hard disk's 16 slots (kind 2, the file's
  extent in the slot's FIL storage) so a C runtime's 20-entry handle table is
  never overrun. Everything that writes answers 5, access denied.
- **The image** is read through one callback, a byte range of the file:
  `.iso` (2,048), raw `.bin` MODE1 (2,352 / +16) or MODE2 XA (2,352 / +24),
  whichever has `CD001` at sector 16; a `.cue` names the `.bin`. On the core
  it is the firmware's stdio, one handle held open, and a read at the position
  the last one ended skips the fseek -- which matters, because the firmware's
  fseek walks the cluster chain from the file start (FF_USE_FASTSEEK 0) and a
  disc image is hundreds of MB. `cd_seeks` / `cd_us_seek` / `cd_us_read`
  measure it on the console.
- **Memory**: the module (code + a 2 KB sector buffer) is the LAST optional
  module (x86_modules.h): a title with no `[cd]` gives its ~6.5 KB to the
  guest, so nothing else pays for it. CD AUDIO is not played, and a program
  cannot be EXEC'd from D: (mz_open is FatFs-only): stage 2, if a title needs
  either.
- Tests: `tests/test_cd.py` (tier 1, three layouts + a blank-image control),
  `tests/test_cd_retrogo.py [--cue]` (tier 2, the real core reading the image
  off the card).

### The mouse handler of a protected-mode program (x86_hle.c, 2026-12-02)
INT 33h AX=000Ch registers a handler the driver CALLS on every event. A
DOS/4GW program (Dark Forces) registers it from protected mode, and DOS/4GW
1.95 in raw mode reflects the call to us UNTRANSLATED: ES is a code selector
(0150h) and EDX a 32-bit offset (0089C6B8h), measured on the console. Called
as a real-mode far pointer it ran into DOS/4GW's data and halted the guest on
every click. So when EDX is above 0FFFFh (and the guest has taken a
protected-mode interrupt), the driver calls the handler in protected mode:
the frame loop enters a stub at F000:F820 as an interrupt would (EFLAGS, CS,
EIP pushed on the guest's 32-bit stack, IF cleared), in the handler's own code
segment; the stub saves the registers, takes the event through hypercall F8h,
`call far`s the handler through the pointer at F000:F840, restores, signals
F7h and IRETDs. Nothing is entered while the guest is in real mode, has IF
clear, or is inside a REP batch: the event waits for a later frame.

## 4. Speaker and Sound Blaster

### 4a. What our titles ACTUALLY probe — measured, not assumed

`probe_report.py --title …` with `X86_PROBE=1`, gwemu, one 22–28 s startup
window per title. This re-orders the work, so it comes first:

| title | 0x22x (SB DSP) | 0x388/0x389 (AdLib) |
|---|---|---|
| PRINCE_OF_PERSIA | **the full base scan**: `OUT 0x226` ×3, `IN 0x22E` ×32, `IN 0x22A` ×33, then 0x240, 0x280, 0x2C0 in turn | `OUT 0x220/0x221/0x228/0x229`, `IN 0x228` ×94 |
| WOLF3D | **nothing** | `IN 0x388` ×348, `OUT 0x388/0x389` ×6 each |
| KEEN4 | **nothing** | the same, ×348 / ×6 / ×6 |
| ALLEYCAT, SIMCITY, TOPBENCH | nothing | nothing |
| EPIC_PINBALL, JAZZ, TYRIAN, MORTAL_KOMBAT | nothing — they die first | nothing |

Two conclusions worth keeping. **Only one title in the library reaches an SB
probe at all**, so SB is not the blocker for anything except Prince of Persia;
and **the AdLib timer test is the more common ask by title count**. Epic
Pinball's `SOUNDCRD.INF` (`REAL16 MAS ISBSERIES MDRV004R.MUS`) is an
EXPECTATION, not evidence — the title stops at its EXEC and never gets there.

348 status reads and 32 data-available polls are what a detect loop looks like
when the port floats: it runs to its bound every time.

### 4b. What is modelled (x86_io.c)

**Detection**, unchanged from the first pass:

* **OPL2 timers.** 0x388 status / 0x389 data, aliased at 0x220/0x221 and
  0x228/0x229 as on a real SB. Timers 1 and 2 expire in guest time (`x86_pit_ticks`,
  80 us and 320 us per step), the flags are sticky until a register-4 IRQ reset,
  and the status low bits read `0x06` -- the YM3812 answer. **The FM register file
  is deliberately NOT stored**: it is write-only on the real part.
* **SB DSP reset handshake.** 0x226 write-1-then-0 puts `0xAA` in the read
  buffer; 0x22A reads it, 0x22E reports data-available, 0x22C reports
  write-ready. **ONE card at ONE base** (0x220), so a scanning title finds one.

**And digitised PLAYBACK**, which is what turns that into sound:

* **An 8237A pair.** DMA1 at 0x00-0x0F, DMA2 at 0xC0-0xDF (stride 2), page
  latches at 0x80-0x8F with the NON-SEQUENTIAL channel map (`0x87/0x83/0x81/
  0x82`, `0x8F/0x8B/0x89/0x8A`). Address and count latches behind a PER-CHIP
  lo/hi flip-flop, mask/mode/master-clear, auto-init reload, and a status
  register whose TC bits clear on read. **Channel 5 counts WORDS**: the physical
  address is `(page & 0xFE) << 16 | addr << 1`.
* **IRQ 5 through the 8259.** `x86_sb_raise_irq()` is called from the frame loop
  beside `x86_kbd_raise_irq()` and obeys the same one-deep-slot contract. **The
  IMR is enforced for IRQ 5 and only for IRQ 5** -- the boot mask 0xB8 masks it,
  so a title that never installs a handler is never given the interrupt. The
  in-service bit is cleared by the EOI at 0x20; the DSP's own line is cleared by
  a READ of 0x22E (8-bit) or 0x22F (16-bit). **Both acknowledgements are
  required and a guest that does one gets exactly one interrupt.**
* **DSP 4.05 and the SB16 command set.** `E1h` answers 4.05, and that identity is
  a promise the rest of the file keeps: `0x40`/`0x41` rate, `0x14`/`0x15`
  single-cycle, `0x1C`/`0x90` auto-init, `0x48` block size, `0xD0`/`0xD4`/
  `0xD5`/`0xD6` pause-continue, `0xD9`/`0xDA` exit-auto-init, and the whole
  `0xB0`-`0xCF` block (16-/8-bit, auto-init, signed, stereo, length in SAMPLES
  minus one, left and right counted apart, THREE argument bytes). Claiming 4.05 with a 2.x command
  table is the specific way this device desynchronises a driver.
* **The CT1745 mixer** at 0x224/0x225. Master, voice and FM volumes are gains
  (`x86_mix_gain`), 2 dB a step counted DOWN FROM THE CARD'S OWN DEFAULT (24 of
  31, 0xCC in the old pairs): at it or over it, sound is as it comes. DOSBox-X
  counts from 31, where a driver that writes the default in master and voice
  plays 24 dB down. Line, mic, CD and tone are a register file. Three more:
  0x80 IRQ select, 0x81 DMA select (**honoured** -- a driver may move the
  channel), and 0x82 IRQ status, read-only and derived from the live line.
* **`BLASTER=A220 I5 D1 H5 T6`** in the environment. Every field is checkable
  against `x86_io.c`.

**THE BLOCK BOUNDARY IS WHERE THE INTERRUPT COMES FROM, NOT THE DMA'S TC.**
They are separate on the hardware and the difference is not academic: a
double-buffering driver programs the 8237 for the whole buffer and the DSP for
half of it, and takes an interrupt at each half. Driving the IRQ off terminal
count gives it one interrupt per two blocks and it plays the same stale half
for ever.

**ADPCM IS DECODED.** `0x16`/`0x17`, `0x74`-`0x77`, `0x1F`, `0x7D` and `0x7F`
run Creative's 4-bit, 2.6-bit and 2-bit formats through their own step and
adjust tables. **This is NOT IMA/DVI ADPCM** and reaching for an IMA decoder is
the standard way to get it wrong. The rule: a code is ADDED to a running step
index, the sum is clamped to the table, the step entry is added to a running
unsigned 8-bit reference (clamped 0..255) and IS the sample, and the adjust
entry is added to the step index MODULO 256 -- which is why its "shrink" values
are 240/248/252 and not -16/-8/-4. The ODD command of each pair, and every
auto-init form, is the **"with reference byte"** spelling: the FIRST byte of the
transfer is an absolute sample and resets the step. Consuming it as data, or not
consuming it at all, does not produce silence -- it produces a wrong,
non-constant waveform, which is why `tests/test_sound.py`'s ADPCM arm compares
sample for sample against an independently written reference decoder rather than
measuring energy.

**Two things an ADPCM block does NOT share with a PCM one.** Its length is in
DMA **bytes**, not decoded samples, so `sb_block_tick()` ticks per byte here and
per sample frame for PCM; and one byte yields two, three or four samples, so the
decoder buffers them and the transfer advances only when that buffer is dry.

`x86_sb_adpcm_silenced` survives as a **regression detector**: no ADPCM command
can reach the silent path any more, so a non-zero reading means one did. The one
remaining caller is `0x2C`, which is auto-init 8-bit **A/D (recording)** on real
hardware, not ADPCM; there is no input source here and it keeps the old silent
behaviour deliberately.

### 4b-2. The engine has ONE clock, and it is the frame loop

`x86_sb_render_mix()` is called once per rendered frame from the audio phase in
`src/main.c`, and **pulling the bytes it needs for the samples it emits IS the
transfer**. There is no per-instruction DMA tick anywhere. That is both the
cheap arrangement -- a VGA `OUT` already measures 1,242 cycles on this hardware
and an engine that ran per instruction would dwarf it -- and the physically
honest one, because on real hardware the transfer advances at the sample clock.

The consequence to know: **a transfer only advances while audio is being
rendered.** A harness that never renders sees a transfer that never moves. That
is a property of the design, not a defect, and `tests/main.c`'s playback arm
reproduces the frame loop in miniature for exactly that reason.

**Resampling** is a zero-order hold on a 16.16 accumulator: one add and one
compare per output sample, a source fetch only when it crosses, and the fraction
carried ACROSS frame boundaries so the pitch is the guest's rate and not that
rate rounded to a frame. Linear interpolation is one multiply-add per output
sample (800 of them per frame, in host C) and is a one-line change if the
aliasing is judged audible on silicon.

**The source walk respects the granule seam.** A host pointer is good only for
the 4 KB page it was resolved in, so the walk caches one granule and re-resolves
at each boundary -- measured at **one `x86_guest_ptr()` call per render call**
(`x86_sb_dma_maps`), not one per byte. The window is dropped at the end of every
render, because between two calls the pager may move any page.

### 4c. The counters, and what each one separates

| counter | the question it answers |
|---|---|
| `x86_sb_starts` vs `x86_sb_samples` | "programmed a transfer" vs "played one" |
| `x86_sb_irqs` vs `_delivered` | "the card asked" vs "the guest was given it" |
| `_irqs_masked` / `_irqs_lost` | refused by the IMR / by the one-deep slot |
| `_irqs_acked` / `x86_sb_eois` | the DSP ack / the 8259 ack -- BOTH are needed |
| `x86_sb_dma_bytes` | bytes actually pulled out of guest RAM |
| `x86_sb_underruns` | the source ran dry mid-render |
| `x86_sb_adpcm_silenced` | a block that ran but could not be decoded. **Expected 0** now that ADPCM decodes; only `0x2C` (A/D, no input source) can raise it |
| `x86_sb_dma_refused` | **narrowed**: only what this model CANNOT run (record, direct DAC). It is no longer "asked for audio and got silence" |
| `x86_dos_env_seg` | whether `BLASTER` was reachable at all |
| `x86_io_isa_ticks` | ISA bus time charged to FM-port accesses (0 = the negative control is built) |

All of them are in `probe_report.py`'s health table.

### 4d. Measured at tier 2 (gwemu), and one claim in 4c above was DISPROVED

| title | before | after |
|---|---|---|
| **EPIC_PINBALL** | reached mode 13h and **spun on `IN 0x22A` 64,000 times** | **the spin is GONE: 6 reads.** `sb_resets=2`, `sb_cmds=5`, **`cmds_unknown=0`**, `dma_refused=0`, and it programs the MIXER (10 writes / 5 reads of 0x224/0x225) and a rate of **22,050 Hz**. It now dies EARLIER in instruction count (483,354 vs 620,904) on `guest_exit_reason=4` `exit_info=0x0F` -- **an unimplemented opcode, not a sound defect** |
| **PRINCE_OF_PERSIA** | one base found, no transfer | unchanged and healthy: `sb_resets=2`, `sb_cmds=4`, `cmds_unknown=1`, still running at 233 M instructions. Its digitised effects are in-game and the timeline stops at the title screen |
| **WOLF3D** | golden 0.000% | golden **0.000%**, and see the retraction below |

**RETRACTED: "Wolf3D reads BLASTER to find the card and does not probe 0x22x
without it."** That was a hypothesis and it is now disproved. `BLASTER=A220 I5
D1 H5 T6` is present, well-formed and reachable (`x86_dos_env_seg=113`, block
dumped out of guest memory), and **WOLF3D still touches no 0x22x port at all**.
What it does instead is the AdLib timer probe at 0x388 (348 reads), which
concludes "no card" under gwemu for the clock reason in 4e -- so it never
reaches its Sound Blaster path. The prediction that follows is a **tier-3**
one: on silicon, where the OPL timer does elapse, it should get there.

The safe side of that result is that setting `BLASTER` left WOLF3D bit-identical
-- the golden is 0.000% with it set.

### 4d-2. What it cost

* **RAM_EMU +2,816 B**, `__CORE_BSS_END__` 0x2405FC30 -> 0x24060718, of which
  only ~280 B is data; the rest is CODE. **This costs ONE guest page frame**:
  `guest_ram_pages` 159 -> **158**, `guest_ram_pages_short` 1 -> **2**
  (measured at tier 2 on a clean `X86_PROBE=0` build). That is the honest price
  and it is the RAM_EMU cliff in STATUS.md, paid deliberately rather than
  tripped over.
* **ITCM unchanged** at `__CORE_ITCM_CODE_END__` = **0xD2D8**. Nothing here is
  on the interpreter's hot path.
* **No per-instruction cost at all.** The only new work on the guest's path is
  the port decode, and the 8237 and page latches are decoded in the FALL-THROUGH
  arm of the switch so the hot ports (0x3DA, 0x60, 0x40) pay nothing for them.
  The render early-outs on `sbp.active` when nothing is playing.
* **NOT MEASURED: cycles on silicon.** gwemu must not be trusted for timing
  (CLAUDE.md), so the per-frame cost of the render is a tier-3 question and is
  stated here as unmeasured rather than estimated.

### 4e. SOLVED: the delay loop is calibrated in BUS CYCLES, not instructions

**This was "our CPU is too fast for an 80 us timer" and the arithmetic offered
for it was wrong.** The prediction was that silicon's ~2.8 M insn/s would
elapse ~130 of the 96 ticks the timer needs where gwemu's ~11.9 M elapsed only
30-70. It was finally MEASURED ON THE DEVICE and it read
`x86_opl_timer_expiry=0` there too -- same 348 status reads, same 6 FM writes,
same "no card". gwemu was never the variable.

**What the guest is actually doing.** Wolfenstein 3D's `SDL_DetectAdLib()`
starts timer 1 at preset FFh (80 us, 96 PIT ticks) and then waits by READING
THE FM STATUS PORT: id's `alOut()` spends 6 reads after the address byte and 35
after the data byte, and the detect adds a loop of 100 on top -- ~135 accesses,
which is exactly the 348 status reads and 6 register writes the counters show.
On a real machine an 8-bit ISA I/O cycle is ~1 us **whatever the CPU is**, so
that loop is ~135 us and the flag is up. That is why the code is written as
port reads and not as a counted NOP loop: it is calibrated in BUS cycles.

Our clock converted those 135 accesses at the INSTRUCTION rate, so they bought
24 us. The instrument that said so (`x86_opl_t1_gap`, gone 2026-12-31) was the longest wait ever
observed for timer 1: **56 ticks against the 96 needed**, on hardware.

**The fix is to charge the bus.** `x86_io.c` gives the FM card its own clock --
machine ticks plus one PIT tick per access to an FM port (`X86_ISA_IO_TICKS`,
`x86_io_isa_ticks`). At Max the FM clock also runs at a period machine's
3,000 kips (`OPL_MAX_KIPS`) instead of the nominal 5,500, since 2026-12-10:
LEMMINGS' probe waits with `MOV CX,300 / LOOP $` and no port access, which on
the nominal clock is 78 of the 96 ticks timer 1 needs -- "no AdLib", PC
speaker only, the game's classic failure on fast PCs. Console: menu shows the
music note, keyons rise in play, 2.83 M insns/s. Measured on silicon, WOLF3D:

| | `X86_ISA_IO_TICKS=0` | `=1` (shipping) |
|---|---|---|
| `x86_opl_t1_gap` / needed | 56 / 96 | **200** / 96 |
| `x86_opl_timer_expiry` | 0 | **1** |
| `x86_opl_writes` | 6 | **253** -- the detect's 245-register zero pass |
| `x86_sb_resets` / `_cmds` | 0 / 0 | **1 / 2**, `cmds_unknown=0` |

The last row is the owner's complaint. **WOLF3D's Sound Blaster probe is
DOWNSTREAM of the AdLib conclusion**, so "it never touches 0x22x" was never an
SB defect at all; the card, the `BLASTER` string and the PSP link were all
correct and all irrelevant while the OPL timer said "no card".

**Why the OPL's clock and not the machine's.** Charging every port access into
`pit_now` is the more general model and it was built and measured first: it is
physically right and costs nothing off the I/O path, but it moves the machine's
clock by **+11%** (1.16 M bus ticks against 10.4 M instruction ticks over 48 M
instructions on WOLF3D) because a retrace spin on 0x3DA really does cost bus
time. An 11% faster clock retimes every title's intro -- the WOLF3D golden
landed on the title screen instead of the credits -- so it is a machine-pacing
change to be graded as one, not a rider on a sound fix. It is left as the
obvious next step, not as this change.

**The golden moved anyway, for a different and correct reason.** With sound
detected, WOLF3D takes its sound-present startup path and its intro sequence is
further along at the golden's fixed 250 M-instruction capture point. `WOLF3D.png`
was re-blessed to the title screen with that stated, after `repeat --runs 3`
proved three identical frames. **Do NOT read the re-bless as "the picture
changed": the picture is the same machine one screen later.**

**Two candidates were tested first and both are innocent**, which is worth
keeping because they are the cheap ones anyone would reach for:

* **PSP:002C.** Read out of guest memory ON HARDWARE, not inferred: the root
  PSP is at linear 0x770, `[0x79C]` = 0x0071, and 0x71 is `x86_dos_env_seg`;
  the block at 0x710 holds `PATH=`, `COMSPEC=` and `BLASTER=A220 I5 D1 H5 T6`
  followed by the `01 00` count and `C:\WOLF3D.EXE`. The link is sound, and the
  guest's own Borland startup at 0x870 is visibly `8B 1E 2C 00`, `mov bx,[2Ch]`.
* **The title's stored configuration.** The shipped image is Wolf3D SHAREWARE
  (`WL1`, not `WL6`), and `CONFIG.WL1` is present, 522 B. Its three mode words
  after the seven high-score records read `sd=2` (`sdm_AdLib`), `sm=1`
  (`smm_AdLib`) and **`sds=3` (`sds_SoundBlaster`)** -- the title ASKS for
  Sound Blaster digitised sound. `ReadConfig()` downgrades `sds` to `sds_Off`
  when `SoundBlasterPresent` is false, which is what was happening.

**WOLF3D still does not start a transfer, and the reason is now NAMED rather
than suspected.** `x86_sb_cmd_hist_lo`/`_hi` (gone 2026-12-31) recorded the last eight DSP command
bytes, and across a full gameplay run WOLF3D's ENTIRE conversation with the
card is **`D1 40`** -- speaker on, then a time constant that comes back out as
`x86_sb_rate` = **7042 Hz**, i.e. `256 - 1000000/7000`, which is `SDL_StartSB()`
and its 7,000 Hz `SBSampleRate` exactly. And `x86_dma_writes` is **0**: the
8237 is never touched. So the driver is fully initialised and armed, and
`SDL_SBPlaySeg()` -- which programs channel 1 and issues `14h` -- is never
called. Nothing between the port and the speaker is implicated; the title never
asks. The remaining question is upstream of the card entirely (`DigiMap` /
`NumDigi`, i.e. `SDL_SetupDigi()` and the VSWAP sound pages), and it is a
WOLF3D question, not a Sound Blaster one.

### 4e-bis. `F2h` -- THE IRQ A DRIVER ASKS FOR, AND HOW LATE IT ARRIVED

**PRINCE OF PERSIA now plays digitised sound on silicon**, and the whole fix
was one command and its timing.

Its entire DSP conversation used to be `E0 E0 E1 F2` and then nothing, ever
again. `F2h` is "assert the 8-bit interrupt, with no transfer behind it" --
how a driver FINDS which vector the card is wired to. We answered `unknown`
(`x86_sb_cmds_unknown` = 1), so the line never rose, so PoP concluded the
card's interrupt was dead and fell back to the PC speaker.

Implementing it was not enough, and the second half is the interesting one.
`x86_sb_irqs_delivered` stayed **0** while `x86_sb_irqs_masked` climbed past
68,000: the assert was queued for the frame loop's retry at the next sub-slice
boundary, thousands of guest instructions away, and PoP had unmasked IRQ 5,
sent `F2h`, spun a short delay and RE-MASKED long before that. `x86_pic_imr_ever`
(every value written to 0x21, ANDed) reads **0x10**, which proves the unmask
happened -- without it, "never delivered" and "never unmasked" are the same
number.

So `F2h` is delivered AT THE PORT WRITE. One catch, and it is the reserved-
register contract: `x86_sb_raise_irq()` drops `pit_counter` to arm the next
instruction boundary only `if (cpu->eflags & 0x200)`, and **`cpu->eflags` is
stale inside a slice** -- IF lives in `R11`. The check that matters is
`.handle_pit_or_irq`'s own `TST R11, #(1<<9)`, so the boundary is armed
unconditionally and the interpreter decides; being wrong costs one early timer
exit, once per `F2h`.

MEASURED ON SILICON, PRINCE OF PERSIA, 36 s: `x86_sb_starts` **0 -> 18**,
`x86_sb_cmds` 4 -> 42 (`D1 D1 40 14`, then `40 14` repeating -- set rate,
single-cycle 8-bit playback), `x86_sb_samples` **92,981**, `x86_sb_underruns`
**0**, rates 8,264 and 11,111 Hz, and `x86_audio_peak_max` **991** where it had
been 0 for the card. `tests/test_sound.py` grades both halves and
`--negative-f2` / `--negative-f2-now` are the controls; the second leaves every
counter green and is caught only by the guest's ten-iteration window.

### 4e-ter. THE HOST CHAIN WAS NEVER THE BUG, AND IT WAS 12 dB TOO QUIET

`x86_audio_submits` / `_peak_last` / `_peak_max` / `_volume` (src/main.c) close
the half of this that had never been checked: one buffer submitted per frame,
the loudest sample in it, and the launcher's own volume. Measured at tier 2 on
stock master with WOLF3D: `submits` climbed in step with `frames_rendered`,
the firmware's `dma_counter` climbed with it -- and `peak_max` was **0**. The
chain runs; it was being handed silence. `X86_AUDIO_TONE=1` is the standalone
partition (a 440 Hz square straight into the half-buffer, every emulated source
bypassed).

What that instrument then caught is an amplitude bug worth 12 dB:

* `common_emu_sound_get_volume()` returns `volume_tbl[level]`, which is
  ALREADY a fraction of full scale, and the launcher's default level is 4 of 9
  = **31**. Scaling it again by `>> 11` gave 31/2048 = **1.5% of full scale**.
  tama's `main_tama.c` uses `>> 10` with the comment "adjust max volume to 25%
  as 100% is REALLY, REALLY loud" and is the core that documented the choice.
  Now `>> 10`.
* The Sound Blaster was then halved AGAIN, to keep a beep audible under the
  music. **There is no music** -- FM is not built (4f) -- so that was 6 dB paid
  for a collision that cannot happen. Gone.

Peak on silicon for the same PoP workload: **248 -> 991**.

### 4f. FM SYNTHESIS: BUILT (emu8950), and the sizing in this section was wrong

**OPL2 FM tone generation exists.** The synthesiser is **emu8950**, vendored
byte-identical from the owner's own G&W Doom port into `lib/emu8950/` (its
`README-tinyemu.md` carries the provenance, the exact `-D` set and the
measurements); `x86_opl.c` is the adapter. `x86_io.c` still owns the register
index latch, the TIMERS, the status byte and the ISA bus charge, and now
forwards every accepted (index, value) pair to `x86_opl_write()`.

Nine channels, two operators each, four waveforms, the ADSR envelope, key
scaling of level and rate, vibrato/tremolo, feedback and both connection modes.
**Percussion mode is NOT synthesised** (`EMU8950_NO_PERCUSSION_MODE`, following
the owner's Doom configuration); `x86_opl_rhythm_muted` counts a guest that
asks for it. No OPL3 register exists here -- we report YM3812 and emu8950 IS a
YM3812, which is half the reason it was chosen.

#### IT WAS WRITTEN TWICE, AND THE FIRST ONE IS WHY THE SECOND IS BETTER

The first implementation was Nuked-OPL3 cut down to an OPL2 by hand. It worked
-- WOLF3D played its music at tier 2 with the golden at 0.000% -- and it was
replaced on measurement. Both `-O2`, same nine-voice patch, same 49,716 Hz,
994,320 chip samples:

| | 9 channels | 5 channels (a real tune) | RAM_EMU |
|---|---|---|---|
| **emu8950** | 36.5 ns/sample | 26.6 ns/sample | 22,951 B |
| hand-reduced Nuked | 88.0 ns/sample | 48.8 ns/sample | 4,679 B |
| | **2.41x faster** | **1.84x faster** | **+18,272 B** |

confirmed independently at tier 1 on the target: **18.0 cycles per operator
update against 36.4**, same harness, same programme. A 2.4x on the axis that
made FM "does not fit" in the first place is not a close call, and the RAM was
paid deliberately -- see the cost below, and `x86_pg_evictions` for what it did
NOT cost.

#### THE OLD SIZING WAS IN THE WRONG UNIT

The previous text read "18 operators x 48,000 Hz = 864,000 operator updates per
second against ~2.8 M insn/s... it does not fit at full rate", and concluded a
reduced internal rate was required. **It compared operator updates against
guest INSTRUCTIONS.** A guest instruction costs ~57 cycles, so 2.8 M insn/s is
~160 M cycles/s of a 280 MHz part. In cycles the budget was never tight, and
the core runs at the chip's own 49,716 Hz with no quality loss at all.

#### THE RESAMPLER IS LINEAR, AND THAT IS THE OWNER'S FINDING, NOT A PREFERENCE

49,716 Hz -> 48,000 Hz on a 16.16 accumulator carried across frame boundaries,
with the two bracketing chip samples **LINEARLY INTERPOLATED**. Taken whole
from `opl_gnw.c`, which records what the cheap version sounds like:

> nearest-neighbour resampling produced an audible ~1.7 kHz buzz on held notes

The first version of this core used a zero-order hold -- exactly that scheme --
because `x86_sb_render_mix()` next door uses one. It is not the same problem:
the SB path holds a 6-11 kHz sample stream where the ear is forgiving, and a
sustained FM note is where it is not. One multiply-add per output sample.

#### MIXING

`src/main.c`'s audio phase runs speaker, then Sound Blaster, then FM, all
MIXING into the same buffer, because a title can sound all three at once. The
FM gain is `(sample * amp) >> 14` -- the **"music * 2" balance the owner's own
port settled on**, taken rather than re-derived. One operator at total level 0
lands near 1,012 of full scale and a nine-voice chord near 8,000, against the
~4,080 a full-scale SB sample reaches at maximum volume. Clipping is possible
and the mix CLAMPS; `x86_opl_clips` counts it and read 0 across a WOLF3D run.

#### WHAT IT COST

| | |
|---|---|
| `__CORE_BSS_END__` | `0x24062990` -> **`0x24067F00`**, **+21,872 B** |
| `__CORE_ITCM_CODE_END__` | **`0xD580`, unchanged** -- nothing here is on the interpreter's hot path |
| `guest_ram_pages` | 156 -> **150** |
| `guest_ram_pages_short` | 4 -> **10** |
| **`x86_pg_evictions`** | **0**, at tier 2 AND on silicon |

**Six guest page frames, and the last row is why it was judged payable**: the
pager never evicted once across a full WOLF3D run at 150 frames, on either
tier. The frames were spare. `X86_OPL_FM=0` returns every byte with the
detection answer untouched, which is the lever if a title is ever found that
needs them.

### 4g. THE COST ON SILICON -- MEASURED, in the real core

`X86_OPL_BENCH=1` keys all nine channels on at core start with a sustaining
full-level patch and brackets the render with DWT->CYCCNT into
`x86_opl_frame_cycles`. That is the chip's **worst case, 18 operator updates
every chip sample**, measured in the shipping core with its code in RAM_EMU and
the firmware's caches on. WOLF3D, hardware, oc level 0 (280 MHz):

| | cycles/frame | % of wall |
|---|---|---|
| worst case, menus/intro (~34.5 fps) | **848,000** | **10.4%** |
| worst case, in gameplay | **1,117,000** | **13.8%** |
| **WOLF3D's REAL music** (10.11 operators/sample, measured) | **~475,000** | **~5.9%** |

`x86_opl_slots_run / x86_opl_chip_steps` read exactly **18.0** in the bench, so
the worst case really is the worst case. The gameplay row is 32% dearer for the
same work: the planar-store hook is thrashing the D-cache that emu8950's 8 KB
wave table lives in, which is a real effect and not measurement noise.

**The hand-reduced Nuked core would have been twice these numbers** -- ~21-28%
of wall worst case -- which is what the switch bought.

**THE REAL COST IS LARGER, AND IT IS IN THE GUEST'S BUDGET (2026-11-20).**
The bench above times the render; it does not see where the render RUNS.
`audio_pump()` refills at sub-slice boundaries INSIDE `guest_exec_ms`, so every
cycle of FM is a cycle the guest does not get. Console, WOLF3D gameplay, oc 0,
3 runs per arm: shipping 11.5 fps / 1.29 M ips; `X86_OPL_FM=0` 15.6-16.0 fps /
1.67-1.72 M ips; no sound card at all (`X86_ISA_IO_TICKS=0`) 16.1 fps / 1.68 M
-- the same as ed2ece3's August figure, so the interpreter did not regress;
music did. The FM render took ~2.8 ms of each ~12.8 ms guest budget, about
twice the bench's estimate.

**`[sblaster] oplrate` under 37,287 Hz synthesises at HALF the chip rate**
(`x86_opl_set_rate`; emu8950.c's `_d1` renderers advance phase, envelope and
LFO two chip steps per rendered sample, so pitch and note timing are
unchanged and the waveform loses its top octave). Console, alternating runs:
11.7 -> 12.6 fps, 1.33 -> 1.44 M ips. Unset, the core runs the original
renderers (`_d0`, in RAM_UC as before) and measured equal to the build
without the option. A single copy reading the shift at run time was built
and REJECTED: it spilled the loop state to the stack and cost 4% fps with the
option off. `tests/test_sound.py --opl-rate 22050` grades it.

TWO NUMBERS THAT LOOK LIKE MEASUREMENTS AND ARE NOT, recorded so nobody quotes
them: gwemu reports 18.0 "cycles" per operator (it does not model timing; read
it as an instruction count), and the bare-metal harness on silicon reports far
more, because `TEST.ld` puts its C in INTFLASH and `tests/main.c` never enables
the caches. Only the `X86_OPL_BENCH` number above is the core's.

### 4h. WHAT PLAYS AND WHAT DOES NOT

**WOLF3D: MUSIC PLAYS, on silicon.** Shipping core, hardware, WOLF3D preselected:
`x86_opl_writes` 253 -> **1,261**, `x86_opl_keyons` **48**, `x86_opl_slots_run`
**1,905,408**, and `x86_audio_peak_max` **0 -> 337** -- the FM reaches the DMA
buffer. Music starts at ~124 M guest instructions, i.e. ~33 s in, which is why
earlier hardware runs that stopped at 62 M saw nothing. Golden **0.000%**.

This also closes the 4e follow-up: an earlier hardware run reached 450 M
instructions with `writes=253, keyons=0`, and the cause was the device's own
`CONFIG.WL1` -- Wolf3D rewrites its config into its `.dsk` -- carrying sound
OFF from before the AdLib timer worked. The owner enabled sound in the title's
own setup and it now plays. **A title's stored config is part of the machine.**

**KEEN4 HAS MUSIC (2026-12-31, v0.7.2 under gwemu)**: no note on the title and the menus,
the first with the world map, 249 notes 20 s later, and its tick at 560 Hz
(`guest_tick_divisor` 2,128). The run below stayed on the title: its 264 writes are the
same today, and its conclusion was wrong. Kept as what a run that stops short looks like.

**(Retracted) KEEN4: NO MUSIC, and the cause is NOT the synthesiser.** Tier 2, 338 M guest
instructions: `x86_opl_writes` **264**, `x86_opl_keyons` **0**,
`x86_opl_chip_steps` **0**. 264 is the AdLib detect plus id's 245-register zero
pass and nothing after it -- the music driver never writes a note, so there is
nothing for the synthesiser to render. Three things are ruled out:

* **Its config is not the problem.** `CONFIG.CK4` read out of the shipped `.dsk`
  has `SoundMode=2` (`sdm_AdLib`) and `MusicMode=1` (`smm_AdLib`): the title
  ASKS for AdLib music.
* **Detection is not the problem.** `x86_opl_timer_expiry=1` in the same run.
* **The synthesiser is not the problem.** WOLF3D drives the identical path.

So the failure is upstream, in id's `SDL_t0Service` music path. The one lead
worth following first: `probe_report.py --title keen4` shows `INT 08h AH=00h`
reaching OUR BIOS stub **398 times in 25 s (~16/s)**, which is the 18.2 Hz
chained-BIOS rate -- consistent with Keen having hooked INT 8 and chaining, but
NOT with its 140 Hz music tick ever being programmed. **Keen's music ISR rate,
not FM synthesis, is the next thing to grade.**

**Also unmodelled and larger than everything sound-related combined:** WOLF3D
issues **2.3 M reads of the game port `IN 0x201`** (measured, tier 2), which
floats 0xFF: no stick. With `[gamepad] joystick = on` the d-pad is one (`x86_io.c`,
`x86_pad.h`).

Reference for the SB16 register set: the Linux driver,
https://raw.githubusercontent.com/torvalds/linux/refs/heads/master/sound/isa/sb/sb16.c
