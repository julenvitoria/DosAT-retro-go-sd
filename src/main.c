/*
 * TinyEMU x86 — Retro-Go SD external core.
 *
 * The emulator loop: guest memory, CGA video, PC speaker and input, driven a
 * frame at a time. What it does NOT have yet is the DOS layer (#3), so the
 * guest it runs is a built-in real-mode program rather than a loaded .EXE --
 * see demo_guest[]. That program drives the same paths a real game does
 * (segment loads, REP STOSW into video memory, port writes), so video, audio
 * and input are exercised end to end rather than asserted to work.
 *
 * It also still proves the pieces the architecture rests on:
 *
 *   1. The hand-written Thumb-2 interpreter runs from a GNW_CORE_REGION_ITCM
 *      segment (see dos_core.ld) -- the entire performance thesis.
 *   2. CPU state and the guest page table can live in DTCM, which for a core
 *      means a runtime mem_ctl(GW_MEM_DTC, ...) allocation rather than a
 *      statically-placed section ("AHB/DTCM are firmware dynamic pools, not
 *      load targets" -- gnw_core_meta.h).
 *   3. The benchmark and the opcode suite produce the same numbers here as in
 *      the bare-metal harness, so tier 2 and tier 3 are comparable.
 *
 * Video, input, sound and the DOS layer are deliberately absent.
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "common.h"
#include "gw_lcd.h"
#include "rom_manager.h"
#include "odroid_system.h"
#include "gw_malloc.h"

#include "gw_core_bridge.h"

#include "cutils.h"   /* BOOL/TRUE, needed by iomem.h via x86_cpu.h */
#include "x86_cpu.h"
#include "x86_profile.h"
#include "x86_zones.h"   /* ZONES: frame-loop phase accounting, X86_ZONES=1 */
#include "x86_vprof.h"   /* VPROF: video-path cycle attribution, X86_VPROF=1 */
#include "x86_osk.h"
#include "x86_mouse.h"
#include "x86_opl.h"   /* OPL2 FM tone generation (x86_io.c owns the ports) */
#ifndef X86_OPL_FM
#define X86_OPL_FM 1      /* the harness builds do not pass the core's flags */
#endif
#ifndef X86_OPL_BENCH
#define X86_OPL_BENCH 0
#endif
#include "x86_arena.h"
#include "x86_video_planar.h"
#include "x86_pager.h"
#include "x86_pgfile.h"
#include "x86_xms.h"
#include "x86_ems.h"
#include "x86_modules.h"
#include "x86_cd.h"       /* drive D: from a CD image (optional module) */
#include "x86_mod.h"      /* rare functions loaded from /cores/dosat/   */
#include "x86_jit.h"      /* the translator (optional module)           */
#ifndef X86_DATA_DIR
#define X86_DATA_DIR "/data/dos/dosat"  /* folder build: side files (Makefile.core) */
#endif
#ifndef X86_MOD_DIR
#define X86_MOD_DIR "/cores/dosat"   /* both builds (Makefile.core) */
#endif
#include "x86_settings.h" /* per-title settings: the format and the policy   */
#include "x86_hostio.h"    /* the folder mount: C: is /dos/<TITLE>/          */
#include "x86_cfg.h"      /* per-title settings: the DOSBox-syntax .cfg      */
#include "x86_pad.h"      /* per-title [gamepad] mapping + typematic repeat  */

/* Chrom-ART offload for the chained 13h blit. DEFAULT OFF and UNVERIFIED --
   the whole rationale, the price and what tier 2 can and cannot prove are on
   dma2d_blit_hook() further down. */
#ifndef X86_VIDEO_DMA2D
#define X86_VIDEO_DMA2D 0
#endif
#if X86_VIDEO_DMA2D
static int dma2d_blit_hook(uint8_t *dst, const uint8_t *src, uint32_t bytes);
static void dma2d_selftest(void);
#endif

#define APP_ID       100

/* Output rate, and the half-buffer that goes with it.
 *
 * 48 kHz because the SAI can be told to run at exactly that
 * (Core/Src/porting/odroid_audio.c reconfigures it from this number), and
 * because a PC-speaker square is all edge: at 16 kHz its period is a couple of
 * dozen samples, every edge is quantised to one of them, and the jitter is
 * audible as roughness on a tone whose pitch is otherwise correct. 16 kHz also
 * puts the Nyquist floor at PIT divisor 149 -- everything above 8 kHz aliases.
 *
 * SPEAKER_FRAMES is the half-buffer the DMA consumes, and it MUST be about one
 * frame's worth of audio: we refill the active half once per rendered frame,
 * and the firmware's default half-buffer is 1077 samples. At 16 kHz that was
 * 67 ms of audio refilled every ~17 ms, so the writer lapped the DMA reader
 * three times over and the tone the guest asked for came out as a stitch of
 * restarts -- present, in tune, and rough. 48000/60 = 800 is one panel period
 * exactly and is inside the firmware's 1077-sample ceiling
 * (audiobuffer_dma is not bounds-checked anywhere; see gw_audio.c). */
#define SAMPLE_RATE    48000
#define SPEAKER_FRAMES (SAMPLE_RATE / 60)

/* Guest RAM for the spike.
 *
 * AXI budget, measured against the built firmware rather than assumed:
 *   RAM_EMU      724 KB  (__RAM_EMU_LENGTH__ = 0xb5000) -- code + data + bss
 *   bonus pool  ~150 KB  reclaimed by running the LCD in LUT8
 *   total       ~874 KB  which is docs/01's "~870 KB AXI pool"
 *
 * The LCD pool is statically sized at 300 KB for the largest mode (2x RGB565).
 * Switching to LUT8 halves the framebuffer requirement and the firmware frees
 * the upper half as a bonus pool -- so the reclaimed AXI is NOT extra RAM_EMU,
 * it is a separate region fetched at runtime via lcd_get_bonus_pool().
 *
 * The spike's benchmark needs only a few KB (code at 0, IDT at 0x1000, ISR at
 * 0x2000, stack at 0x3000), so it runs in 64 KB; the bonus pool is claimed and
 * reported here purely to prove the mechanism and the real budget before the
 * paging architecture is built on top of it. */
/* Conventional memory. A DOS game wants 640 KB; VRAM is a separate dedicated
 * block so the video aperture never moves and never competes with the pool. */
#define GUEST_RAM_SIZE   (640 * 1024)
#define FRAME_W          320
#define FRAME_H          240

extern void x86_cpu_interp_asm(void);
static void emulator_loop(const gw_firmware_abi_t *abi);
static int mount_guest_disk(void);
/* Per-title settings. Defined beside the CPU-profile menu row, because that row
   is the only thing that WRITES them; app_main() only has to load them, and it
   has to do it before emulator_loop() (see the call site). */
static void settings_load(void);
static void cd_mount_image(void);

/* The interpreter dereferences these; it never references the symbols
 * directly, which is what lets one assembly source serve both builds. */
extern X86CPUState *cpu_state_ptr;
extern uint32_t *guest_page_table_ptr;

static uint8_t *guest_ram;
static uint8_t *guest_vram;
/* SAVESTATES (the block above audio_pump): first byte of our DTCM. */
X86_UC_BSS(ss_dtcm_lo) static uint32_t ss_dtcm_lo;
static void ss_init(uint8_t load_state, int8_t save_slot);
static void ss_frame(void);
static char dsk_path[128];   /* /roms/dos/<name>: 256 -> 128 (2026-11-03, RAM_EMU) */
/* Where this title's SIDE files go -- the .ftd, the .dosset, x86page.swp,
   x86xms.swp, the NOR snapshot placeholder -- named as if the image sat
   there. The .dsk core keeps them beside the image (/roms/dos); the folder
   core puts them in X86_DATA_DIR (/data/dos/dosat/DOOM.ftd), so /roms/dos
   holds only the .dos launchers, /dos only the games' folders, and nothing
   collides with the .dsk core's DOOM.ftd. Set at the mount. */
static char side_path[64];
#define SIDE_PATH side_path
volatile uint32_t dsk_mounted = 0;
volatile uint32_t dsk_exec_rc = 0xFFFFFFFF;
volatile uint32_t dsk_startup_ok = 0;
/* 1 = honour AUTOEXEC.BAT's arguments, 0 = launch the program with none. */
volatile uint32_t guest_use_cmdtail = 0;
#define ODROID_PAD_BITS 13
/*
 * The LUT8 CLUT we hand the firmware. 32 entries, and the COUNT WE PUSH IS
 * ALWAYS 32, even though CGA graphics uses four of them and text sixteen.
 *
 * That is a hard requirement of the firmware's darkening contract, not
 * tidiness: lcd_set_clut() programs the darkened twin of entry i at i+count,
 * while odroid_overlay_darken_all() dims a pixel by ORing LCD_DARKEN_BIT
 * (0x20 == 32) into its index. The two only agree at count == 32. Pushing 4
 * put the twins at 4..7 while the overlay asked for 32..35 -- unprogrammed,
 * i.e. black -- so opening the menu blanked the guest picture underneath.
 * Pushing 32 also stops mode 3 from losing colours 4..15.
 */
#define CORE_CLUT_ENTRIES 32
static uint32_t core_clut[CORE_CLUT_ENTRIES];

/*
 * THE LCD BONUS POOL, carved by fixed offsets.
 *
 * 153,600 bytes of cached AXI that the firmware releases when the LCD runs in
 * LUT8 (the framebuffers need only 154 KB of the 300 KB pool). It is not an
 * allocator and does not need to be -- every consumer is known at build time
 * and none of them is ever freed. Keeping the map in ONE place is the point:
 * the offsets used to be open-coded 4096/8192 at four call sites, which is how
 * two of them came to disagree about whether the BIOS page or the sector cache
 * came first.
 *
 *   0    4,096   open-bus filler, aliased over 0xA0000-0xFFFFF
 *   4K   4,096   BIOS identification page at 0xFF000
 *   8K  65,536   VGA mode 13h aperture at 0xA0000
 *  72K   2,048   mode 13h host palette (768 B DAC + 1 KB ARGB CLUT)
 *  74K  32,768   CGA VRAM at 0xB8000
 *              ---------
 *             108,544 used, 45,056 free
 *
 * The .dsk sector cache is NOT here any more -- it is a DMA-reachable staging
 * buffer and lives in the AHB heap. That is what freed the 64 KB this map
 * spends on the aperture.
 *
 * Free space is deliberately left contiguous at the TOP: the next thing that
 * wants it is a VRAM arena that can balloon for an EGA mode and shrink again.
 */
/*
 * ORDERING IS ARITHMETIC HERE, not taste. Everything the pager will hand out
 * is handed out in 4 KB pages, so the free region has to START page-aligned
 * and END at the top of the pool or the odd bytes at each end are simply lost.
 *
 * The 2 KB palette used to sit in the MIDDLE of this map, which pushed the
 * free region to offset 108,544 -- not a multiple of 4,096. Aligning up cost a
 * page and left a 2,048-byte tail nobody could use: 10 usable pages out of a
 * 45,056-byte hole that is exactly 11.
 *
 * So the palette moves to the very TOP, above the free region, and the blocks
 * below it sum to 106,496 = 26 pages exactly. The hole between them is
 * 45,056 bytes = 11 whole pages with nothing wasted at either end. Same total
 * footprint, one more page of resident set.
 */
#define BONUS_POOL_BYTES   153600u      /* what LUT8 releases; checked at runtime */

/*
 * The map is computed at RUNTIME, and that is worth a page.
 *
 * MEASURED on target: the bonus pool comes back at 0x24025800 -- 2048-aligned,
 * NOT 4096-aligned -- while its END, 0x2404B000, is. A compile-time map that
 * starts the arena at a fixed offset therefore hands x86_arena_add_region() a
 * misaligned base, it rounds inward as it must, and a whole page disappears:
 * 139,264 bytes of arena where the pool has room for 143,360.
 *
 * So the 2 KB palette -- the one block whose size is not a page multiple --
 * goes FIRST and absorbs whatever the misalignment is. The two fixed 4 KB
 * pages follow on the first page boundary at or after it, and the arena takes
 * everything from there to the top of the pool. Nothing here assumes the base
 * is aligned any particular way, so a firmware that changes the LUT8 split
 * cannot silently cost a page again.
 *
 * Everything that is NOT one of those three fixed blocks is the ARENA. CGA
 * VRAM and the mode 13h aperture used to be fixed blocks too, 96 KB spent
 * permanently to serve one mode at a time -- which is why EGA 0Dh has never
 * been reachable. They are claims now, and the modes are mutually exclusive,
 * so the peak demand is the LARGEST mode rather than the sum. See x86_arena.h.
 */
#define BONUS_VGAPAL_OFF   0u           /* absorbs the base's misalignment */
#define BONUS_USED         BONUS_POOL_BYTES
/* Offsets of the two fixed pages and of the arena, filled in at startup from
   the pool's ACTUAL base so each lands on a page boundary. */
static uint32_t bonus_filler_off, bonus_biosid_off;
static uint32_t bonus_arena_off,  bonus_arena_bytes;

static void bonus_layout(const uint8_t *base, uint32_t size)
{
    uint32_t b = (uint32_t)(uintptr_t)base;
    /* The first page boundary at or after the palette. */
    uint32_t head = (((b + X86_VGA_PALETTE_BYTES) + 4095u) & ~4095u) - b;
    /* The id page FIRST, the filler right after it: the filler's first eight
       bytes are then the id page's borrowed seam slack
       (x86_seam_fixed_slack(), x86_seam.c) for DOS/4GW's word read at
       0xFFFFE. */
    bonus_biosid_off = head;
    bonus_filler_off = head + 4096u;
    bonus_arena_off  = head + 8192u;
    bonus_arena_bytes = (size > bonus_arena_off) ? size - bonus_arena_off : 0u;
}
/* Which table the firmware currently holds: NULL = the 32-entry cached path,
   non-NULL = the core-owned 256-entry one. Compared by POINTER, so entering
   and leaving a 256-colour mode each push exactly once. */
static const uint32_t *clut256_pushed;
static uint8_t *upper_filler;
static uint8_t *bios_id_page;   /* 0xFF000: real storage, not an alias */
static uint8_t *vga_aperture;   /* 0xA0000: the mode 13h linear framebuffer */
/* The DTCM block dtcm_state_init() took for it, or NULL if the pool refused.
   Aligned; see the block comment there. */
static uint8_t *dtcm_aperture;
#define X86_VGA_APERTURE_ALIGN 32u

/* Host-readable so a failure to place either block is visible rather than a
   black screen. */
volatile uint32_t guest_ram_bytes = 0;
/* THE POOL IS SIZED AT RUNTIME, SO ITS SIZE IS A MEASUREMENT.
 *
 * guest_ram is the last big claim out of RAM_EMU, so it is what any growth in
 * the core -- an instrument's .bss above all -- comes out of. Publishing the
 * three numbers is what turns "the guest silently never ran" into a reading:
 *   guest_ram_pages        frames the pager actually got (160 = full 640 KB)
 *   guest_ram_pages_short  how many it did NOT get. NON-ZERO IS THE ALARM.
 *   guest_ram_free_at_claim RAM_EMU free bytes at the moment of the claim.
 * A short pool still runs -- it pages -- but nothing that reads a counter off
 * this build may treat it as equivalent to the shipping one. */
volatile uint32_t guest_ram_pages = 0;
/* The module slot (x86_mod.h), NULL when the firmware's allocator did not
   hand us the address the modules are linked at. */
extern uint8_t __MOD_SLOT_START__[];
static uint8_t *mod_slot;

volatile uint32_t guest_ram_pages_short = 0;
volatile uint32_t guest_ram_free_at_claim = 0;
volatile uint32_t guest_vram_ok = 0;
volatile uint32_t upper_filler_ok = 0;   /* 0xA0000-0xFFFFF backed at all */
/* Both allocations that can fail QUIETLY and cost a whole feature. The VGA
   aperture is 64 KB out of the bonus pool; the sector cache is 64 KB out of
   the AHB heap, which is shared with the firmware's own newlib allocations
   and so is the one whose free space cannot be read off a link map. */
volatile uint32_t vga_aperture_ok = 0;
/*
 * WHERE the aperture landed, and the witness for a DTCM allocation that failed.
 *
 * The 64 KB aperture is taken from the DTCM bump pool rather than the AXI
 * arena (see dtcm_aperture_init()). A NULL there is not fatal -- the arena
 * claim is still there as a fallback -- but it MUST be visible, because the
 * symptom of a silent failure is a black screen with no message, which is the
 * exact shape STATUS.md records for RAM_EMU exhaustion.
 *
 *   x86_vga_aperture_dtcm       1 = DTCM (the intended path), 0 = arena
 *   x86_vga_aperture_dtcm_fail  1 = DTCM was asked and said no
 */
volatile uint32_t x86_vga_aperture_dtcm = 0;
volatile uint32_t x86_vga_aperture_dtcm_fail = 0;
volatile uint32_t disk_cache_mem = 0;    /* the AHB pointer itself, or 0 */
volatile uint32_t disk_cache_got = 0;    /* bytes claimed there: a little more */
volatile uint32_t x86_ahb_free = 0;      /* the largest block left there: after
                                            the claim, then at each capture */
#ifndef X86_FLASH_TIER
#define X86_FLASH_TIER 1         /* the flash tier, below xms_file() */
#endif
static void ft_index_hold(const gw_firmware_abi_t *abi);
volatile uint32_t frames_rendered = 0;

/* THE HOST AUDIO CHAIN'S OWN INSTRUMENTS. See the audio phase in the frame
   loop for why each exists; between them they say whether a buffer was
   submitted, whether it had anything in it, and at what volume. */
volatile uint32_t x86_audio_submits = 0;   /* buffers handed to the SAI DMA  */
/* DMA halves played without a refill, read off the firmware's own dma_counter
   (one tick per half played): a half the DMA had to play TWICE because no
   sub-slice boundary or audio phase came round within its 16.7 ms -- heard as
   a click. 0 = the refill kept step with the audio clock. See audio_pump(). */
volatile uint32_t x86_audio_blocks_missed  = 0;
volatile uint32_t xms_audio_yields         = 0;  /* audio checks inside XMS moves */
static void xms_audio_yield(void);
static int xms_pause_due(void);
static uint32_t frame_t0_ms;            /* this frame's start, for xms_pause_due */
volatile uint32_t x86_audio_peak_last = 0; /* loudest sample, newest buffer  */
volatile uint32_t x86_audio_peak_max = 0;  /* loudest sample, whole session  */
volatile uint32_t x86_audio_volume = 0;    /* the launcher's own 0..255      */
/*
 * ===========================================================================
 * THREE CLOCKS, and the fact that they are three.
 * ===========================================================================
 *
 * One constant used to do all three jobs (PIT_SLICE_INSNS: guest instructions
 * per iteration), which is why moving it broke unrelated things -- the frame
 * rate, the BIOS tick rate and the emulated machine's speed were the same
 * number wearing three hats. They are now separate, and none of them is a
 * hardcoded 60:
 *
 *   1. DISPLAY RATE -- follows the hardware. The loop renders, asks for a
 *      swap, and waits on lcd_is_swap_pending(). That is the panel's own
 *      signal, so an overclocked device or a different refresh rate paces us
 *      correctly with no constant to update. Nothing here assumes 60 fps.
 *
 *   2. GUEST WALL CLOCK -- the firmware's millisecond counter, see the tick
 *      block below. The 18.2065 Hz PIT/BIOS tick derives from elapsed real
 *      time and from nothing else, which is what makes music, delays and
 *      INT 1Ah correct at any frame rate and any host speed.
 *
 *   3. GUEST CPU RATE -- a configurable target, PACED AGAINST WALL TIME. The
 *      instruction budget is per elapsed millisecond:
 *
 *          budget = guest_kips * elapsed_ms          (kips = insns per ms)
 *
 *      so overclocking the H7 does not make the guest faster; it makes the
 *      budget arrive sooner and the leftover become idle, which the panel
 *      wait spends. That is the point: the emulated CPU's speed is a property
 *      of the emulated machine, not of ours.
 *
 * kips is "thousands of instructions per second", which is also exactly
 * "instructions per millisecond" -- so the budget is an integer multiply with
 * no remainder to carry and no division in the loop.
 *
 * WHEN WE CANNOT KEEP UP, IT IS LOUD. Unmet budget accumulates in insn_debt;
 * past GUEST_DEBT_MAX it is written off into guest_insn_deficit, a
 * host-readable count of instructions the emulated CPU owed and never ran.
 * A guest quietly running at half its configured speed is indistinguishable
 * from a correct one, which is the exact failure this project keeps hitting.
 *
 * TWO PACING MODES, one knob (guest_kips):
 *
 *   guest_kips > 0   PACED. The guest runs at that many thousand instructions
 *                    per second and NO FASTER, however fast the silicon is.
 *                    Leftover time becomes idle in the panel wait. This is
 *                    what makes a speed-sensitive title behave, and what makes
 *                    overclocking the H7 change nothing about game speed. The
 *                    number to watch is guest_insn_deficit: it is the answer
 *                    to "I asked for a 386 -- am I getting one?".
 *
 *   guest_kips == 0  UNTHROTTLED. No budget, no idle: run as much as fits
 *                    between panel frames, which is what the benchmark and
 *                    the optimisation work want to see. The slice sizes itself
 *                    from measured execution time against panel_ms_min -- the
 *                    shortest iteration the hardware has ever let us complete,
 *                    i.e. the display's own period -- so it tracks the panel
 *                    rather than a hardcoded 60. A deficit is meaningless
 *                    here; guest_ips_achieved is the number.
 *
 * The BIOS tick is wall-clock in BOTH modes. Unthrottling the CPU must not
 * unthrottle time -- that is the bug being fixed, not a mode.
 */
#define KIPS_MAX              0u   /* as fast as the silicon delivers */
#define KIPS_8088_477       330u   /* 8088 @ 4.77 MHz, ~0.33 MIPS     */
#define KIPS_286_8          800u   /* 286 @ 8 MHz                     */
#define KIPS_286_12        1200u   /* 286 @ 12 MHz                    */
#define KIPS_386SX_16      2500u   /* 386SX @ 16 MHz                  */
#define KIPS_386DX_25      4500u   /* 386DX @ 25 MHz (33 MHz x 25/33) */
/* Requests at or above this are unservable: the silicon tops out at ~5500
   kips, so a `cycles` this high resolves to Max rather than to a rung that
   would throttle BELOW what was asked. */
#define KIPS_CEILING       5500u
/*
 * THE TABLE STOPS AT 386DX 25, ON PURPOSE. Measured on silicon the core runs
 * ~5.54 MIPS (~5500 kips). Every rung at or above that never throttled and
 * played exactly as Max: the 486 rungs (9k/24k/40k) went first and 386DX 33
 * (6000) followed, both 2026-10-17. 386DX 25 (4500) is the fastest rung that
 * is genuinely BELOW the ceiling, so it is a different machine from Max. An
 * index stored by the old table keeps its slot: 5 was 386DX 33 and is now
 * 386DX 25 (the nearest real machine), 6..8 are out of range and clamp to Max
 * in cpu_profile_apply(), which is how those rungs already ran.
 */
/*
 * DEFAULT: unthrottled. The emulated machine runs as fast as the silicon
 * delivers, and the number that describes it is guest_ips_achieved, not a
 * deficit -- with no target there is nothing to be short OF, so the deficit
 * counter is held at zero in this mode rather than left showing a stale value
 * from a paced one. A period-correct machine is one menu entry away
 * (cpu_profile_*, below), and the choice persists across a restart.
 */
volatile uint32_t guest_kips = KIPS_MAX;      /* 0 = unthrottled */
volatile uint32_t guest_slice_now  = 0;  /* instructions this iteration got   */
volatile uint32_t guest_insn_debt  = 0;  /* owed but not yet run              */
volatile uint32_t guest_insn_deficit = 0;/* owed and WRITTEN OFF -- the loud   */
volatile uint32_t guest_ips_achieved = 0;/* measured instructions per second  */
volatile uint32_t guest_fps_achieved = 0;/* measured iterations per second    */
volatile uint32_t guest_insns_total = 0; /* instructions run since boot       */

/*
 * WHERE THE FRAME LOOP IS RIGHT NOW.
 *
 * The watchdog is refreshed exactly ONCE per iteration, at the very bottom of
 * the body, so the WWDG window is a whole FRAME: any single stage that blocks
 * longer than the window resets the device, and every counter the loop banks
 * (guest_insns_total, frames_rendered, frame_ms_last) is banked at the bottom
 * too -- so a stage that never finishes freezes ALL of them and leaves nothing
 * behind that says which stage it was. Three sessions read that freeze as
 * evidence about the GUEST; it is not, the guest is not even running.
 *
 * x86_frame_phase is one store per stage and it is readable over the probe
 * WHILE the loop is stalled, which is the only moment the answer exists.
 * x86_frame_phase_ms is when the stage was entered, so "stalled" and "slow"
 * are distinguishable from a single sample, and x86_frame_phase_seq
 * increments per stage so a repeating INNER loop is visible as a sequence
 * still climbing while frames_rendered does not.
 */
volatile uint32_t x86_frame_phase = 0;   /* X86_PHASE_* below                 */
volatile uint32_t x86_frame_phase_ms = 0;/* HAL tick at which it was entered  */
volatile uint32_t x86_frame_phase_seq = 0;/* stage transitions since boot     */
volatile uint32_t x86_frame_phase_worst = 0;/* longest stage, host ms         */
volatile uint32_t x86_frame_phase_worst_id = 0;/* ...and which stage it was   */
/* Slices abandoned by the wall-clock escape below. Nonzero = a guest loop ran
   past its instruction budget in TIME, which is the defect the escape turns
   into a slow frame instead of a reset. */
volatile uint32_t guest_slice_overruns = 0;
/* The same defect measured at the only granularity that can actually starve
   the watchdog: ONE x86_cpu_interp_asm() call. The interpreter cannot be
   interrupted, so this is the true worst case the frame loop is exposed to. */
volatile uint32_t guest_asm_ms_worst = 0;
volatile uint32_t guest_asm_overruns = 0;
volatile uint32_t frame_ms_last    = 0;  /* last iteration, host ms           */
volatile uint32_t panel_ms_min     = 0;  /* shortest iteration seen = the panel*/
volatile uint32_t frame_10us_avg = 8u * 1667u; /* mean iteration, 8x, 10us units */
volatile uint32_t guest_exec_ms    = 0;  /* host ms spent RUNNING the guest    */
/*
 * A FRAME SPENT WAITING FOR THE CARD DOES NOT MOVE THE SLICE (2026-11-20).
 * guest_exec_ms includes every blocking SD round trip the guest caused inside
 * its slice -- an XMS move, a pagefile fill or writeback, a .dsk read -- and
 * one of those is 4-60 ms. Measured on the console (X86_ZONES=1, WOLF3D's
 * GET PSYCHED load, 16 s): guest 10.8%, SD 38.5%, IDLE 41.7% -- the
 * regulator read the writes as "CPU over budget", cut max_slice an eighth
 * per frame and most frames then ran a handful of instructions and waited
 * for the panel. guest_io_us is the part of this frame's slice spent blocked
 * (io_block_us, summed by pgf_acc()); a frame where that exceeds the CPU
 * time leaves the slice alone (guest_io_frames).
 *
 * EVERY OTHER FRAME STILL REGULATES ON guest_exec_ms, SD TIME INCLUDED, and
 * that is measured, not assumed. Subtracting the SD time from every frame
 * (b7bbc93) cut the load 15.2 -> 9.3 s but made play WORSE while a sound
 * played: the owner felt it at once, and 0.1 s sampling agreed -- median
 * 12.9 -> 11.3 fps, worst second 8.4 -> 5.9. A sound page is a few ms of SD
 * in many consecutive frames; with the SD time excluded the slice filled the
 * whole CPU budget and the SD wait came on top, so those frames overran the
 * panel. Counting it, as before, keeps them inside it.
 */
volatile uint32_t guest_io_us      = 0;
volatile uint32_t guest_io_frames  = 0;  /* frames left unregulated: SD-bound */
/* CPU part of this frame's slice: guest_exec_ms minus guest_io_us. */
static uint32_t guest_cpu_us(void)
{
    uint32_t us = guest_exec_ms * 1000u;
    return us > guest_io_us ? us - guest_io_us : 0u;
}

/*
 * Frame-time distribution. "Stutter" is a frame-deadline MISS, and neither a
 * mean (frame_10us_avg) nor a minimum (panel_ms_min) can show one: a run that
 * drops six frames to a 90 ms hitch and is otherwise perfect has the same mean
 * as a run that is uniformly 2 ms slow. Only the TAIL separates them, so the
 * tail is what is recorded -- a histogram plus the two worst iterations ever
 * seen and a count of iterations that overran the learned panel period.
 *
 * Buckets are in units of the panel period (frame_ms_last vs panel_ms_min), so
 * this stays meaningful if the panel rate changes or the device is overclocked:
 * 0 = on time (<=1.5x), 1 = <=2x, 2 = <=3x, 3 = <=4x, 4 = <=6x, 5 = <=8x,
 * 6 = <=16x, 7 = worse.
 */
volatile uint32_t frame_hist[8];
volatile uint32_t frame_ms_worst   = 0;  /* worst iteration ever               */
volatile uint32_t frame_ms_worst2  = 0;  /* second worst -- one hitch is noise */
volatile uint32_t frame_overruns   = 0;  /* iterations over 1.5x panel period  */
volatile uint32_t frame_hist_from  = 0;  /* frames_rendered when last reset    */
volatile uint32_t frame_stats_reset = 0; /* host writes 1 to zero the tail     */

/* ======================= ZONES: begin (host witness) =======================
   Is the phase/zone block backed? Read by scripts/profile_all.py, which
   otherwise cannot tell "this core has no zone instrumentation compiled in"
   from "the DTCM allocation failed". Always present so the host does not have
   to know which build it is talking to. ZONES: end ========================= */
volatile uint32_t zones_block_ok = 0;

static void frame_hist_add(uint32_t ms, uint32_t panel)
{
    if (!panel)
        panel = 16u;
    /* x10 so the 1.5x edge is integer arithmetic, not a float. */
    uint32_t r = (ms * 10u) / panel;
    uint32_t b;
    if      (r <= 15u)  b = 0;
    else if (r <= 20u)  b = 1;
    else if (r <= 30u)  b = 2;
    else if (r <= 40u)  b = 3;
    else if (r <= 60u)  b = 4;
    else if (r <= 80u)  b = 5;
    else if (r <= 160u) b = 6;
    else                b = 7;
    frame_hist[b]++;
    if (b)
        frame_overruns++;
    if (ms > frame_ms_worst) {
        frame_ms_worst2 = frame_ms_worst;
        frame_ms_worst = ms;
    } else if (ms > frame_ms_worst2) {
        frame_ms_worst2 = ms;
    }
}

/* Did the last slice end because the GUEST halted? Then guest_exec_ms is short
   because the guest asked to idle, NOT because we had spare capacity. Growing
   the slice on that reading is how the controller inflated to its ceiling and
   then ran a multi-second slice that tripped the watchdog. */
static uint32_t   last_slice_halted = 0;
/* The guest is IN a HLT: it does not run again until an interrupt goes in. It
   used to come out of it with the next frame, and a wait written as "eighteen
   HLTs" lasted a third of a second. hlt_wait_ms bounds it: a line we would
   never raise must not stop a title. */
static uint32_t   hlt_wait = 0, hlt_wait_ms;
#define HLT_WAIT_MAX_MS 300u
/*
 * THE PACING CONTROLLER'S OWN STATE, published because it is otherwise
 * invisible and it is what decides throughput.
 *
 * "Busy 55.8% against a 90% target" has three candidate explanations that look
 * identical from outside: the slice is still ramping, the slice has settled
 * somewhere below the ceiling, or the guest keeps HALTING so the regulator
 * refuses to grow (idle is not headroom). These separate them:
 *
 *   guest_max_slice     where the regulator has actually settled
 *   guest_slice_halted  slices that ended on a guest HLT
 *   guest_grow_blocked  frames the halted arm suppressed a grow
 *
 * A ramp that keeps climbing for seconds is guest_max_slice still moving; a
 * ceiling that is not the ceiling is guest_max_slice parked below
 * MAX_SLICE_CEIL; and a guest that idles is guest_grow_blocked climbing while
 * guest_max_slice sits still.
 */
volatile uint32_t guest_max_slice    = 20000u;
volatile uint32_t guest_panel_ms_used = 0;  /* the period the budget is 90% OF */
volatile uint32_t guest_slice_halted = 0;
/* Runs cut short so a keyboard code waiting behind a timer tick gets the
   interrupt slot (see the retry in the guest loop). */
#define KBD_RETRY_RUN 256u
#define KBD_RETRY_MAX 8u
volatile uint32_t guest_kbd_retries = 0;
/* Where the guest was when it executed HLT: (CS << 16) | IP, 16 deep, plus the
   last linear EIP. See the capture site for why the LOCATION is the question
   and the count is not. */
X86_UC_BSS(x86_hlt_log) volatile uint32_t x86_hlt_log[4];   /* 16 -> 4, 2026-10-22: RAM_EMU; UC on overlays */
volatile uint32_t x86_hlt_log_idx = 0;
volatile uint32_t x86_hlt_last_eip = 0;
volatile uint32_t guest_grow_blocked = 0;
static uint32_t   max_slice = 20000u;    /* unthrottled mode's working slice  */
static uint32_t   rate_window_ms;        /* start of the achieved-rate window */
static uint32_t   rate_window_insns;
static uint32_t   rate_window_frames;
/* One iteration's work is bounded so the render, the input poll and the audio
   refill still happen when a guest stretch is expensive: a frame that owes
   200 ms of instructions must not spend 200 ms before drawing anything. */
#define GUEST_SLICE_MAX_MS  33u
#define GUEST_DEBT_MAX_MS  100u
#define MAX_SLICE_FLOOR   1000u
/* A TIME bound expressed in instructions. 50k at ~2 M ips is ~25 ms, inside
   the watchdog window, and still allows 3 M ips at 60 iterations/s. It was
   4,000,000 -- two SECONDS in a single slice with no return to the frame loop,
   which is exactly what tripped the watchdog once the controller had inflated
   to it. Do NOT derive this from measured throughput: the slice limits
   throughput, so a cap computed from throughput ratchets both down to the
   floor (measured: 59,642 ips, pinned there). */
/*
 * RAISED 50,000 -> 200,000. The old value was not a safety bound, it was the
 * throughput limit: at ~5.5 M insn/s a 50,000-instruction slice finishes in
 * ~9 ms of a 16.7 ms frame, so the machine sat ~54% busy with the regulator
 * asking for more every single frame.
 *
 * The watchdog argument that produced 50,000 was about a slice running
 * 4,000,000 instructions -- TWO SECONDS -- with no return to the frame loop.
 * 200,000 is nowhere near that: at the measured ~50 cycles/insn it is ~10 M
 * cycles, ~36 ms at 280 MHz, and one order of magnitude inside the watchdog
 * window. It is a backstop for a guest that has gone pathological, not the
 * thing that decides throughput -- GUEST_EXEC_PCT decides that, on measured
 * time, and shrinks the slice by itself when instructions turn expensive.
 */
#define MAX_SLICE_CEIL  200000u
/*
 * Share of a display period the guest may execute in, percent. The rest is the
 * render, the audio refill and the input poll. 90 leaves ~1.7 ms of a 16.7 ms
 * frame; the blit is 200 memcpys of 320 B and the audio refill is bounded, so
 * that is breathing room rather than a gamble -- and a frame that does overrun
 * shows up as dropped frames, which is a number we already publish rather than
 * a silent stutter.
 */
/*
 * 85, not 90. Measured on silicon at 90: 59.0 fps but 4.2 dropped and busy
 * 56.5% -- the drops are the cliff, not saturation. A slice that overruns the
 * panel period does not cost the overrun, it costs a WHOLE frame, because the
 * swap then waits for the next vsync and the MCU sits idle for the remainder.
 * So the optimum is just INSIDE the deadline and the penalty for being just
 * outside it is enormous; 85% of 16 ms is ~13.6 ms with ~2.4 ms of margin for
 * the blit, the audio refill and the input poll.
 *
 * THE REMAINING IDLE IS NOT OURS TO RECLAIM. Measured in the same run:
 * guest_exec_ms reads 0 on most frames and guest_slice_halted climbs by ~253
 * over 660 frames -- ~38% of frames end on a guest HLT -- while guest_ticks
 * runs at 18.6/s, the stock 18.2 Hz BIOS tick. The guest halts waiting for a
 * timer interrupt ~55 ms away, i.e. 3.3 frames. A real 386 idles there too.
 * No value of this constant recovers it; the lever is the guest's tick rate,
 * which is the guest's business.
 *
 * 90 AGAIN (2026-11-21), because the cliff is gone: with X86_SWAP_WAIT_LATE
 * the wait for the vblank is taken before the frame is drawn and the guest
 * runs through it, so a slice that overruns costs its overrun and no more.
 * See swap_wait().
 */
#define GUEST_EXEC_PCT       90u
/* Bounds on the display period the budget is a percentage OF. 16 ms is 60 Hz;
   the window is deliberately narrow because anything outside it means the
   measurement is wrong rather than the panel is unusual, and a budget derived
   from a wrong period is exactly the bug this replaced. */
#define PANEL_MS_MIN_SANE    14u
#define PANEL_MS_MAX_SANE    20u
#define PANEL_MS_LATE_FLOOR  16u    /* see the panel_ms_min latch */

/*
 * The guest's clock, and the fact that it is REAL time.
 *
 * 18.2065 Hz is 1193182/65536 -- the PIT input divided by channel 0's boot
 * divisor. A guest counts note durations, delays and animation frames in these
 * ticks, so if the tick rate moves, everything the user hears and sees moves
 * with it. Two earlier drivers both got that wrong, in opposite directions and
 * at the same time (they were merged into one loop):
 *
 *   - one derived the tick from RENDERED FRAMES (182/600 per frame, exact only
 *     at 60 fps). At the measured ~10 fps it fired at ~3 Hz, six times slow.
 *   - one derived it from the instruction SLICE (TICKS_PER_SLICE = 10 per
 *     iteration), which fired at ~100 Hz and moved with our throughput.
 *
 * Both are gone. The tick is now driven from the firmware's millisecond
 * counter, with the remainder carried in `tick_acc` so the long-run rate is
 * exact rather than accumulating a rounding error:
 *
 *      tick_acc += elapsed_ms * 1193182;  while (tick_acc >= 65536000) tick.
 *
 * The rejected alternative was to keep the slice-derived clock because a
 * benchmark divides fixed work by elapsed ticks and a too-slow clock reads as
 * zero elapsed ticks (a #DE). That is a real hazard, but the answer to it is
 * enough guest throughput per real second, not a clock that lies -- a clock
 * slaved to our own speed makes every benchmark measure 1.0 by construction.
 *
 * CATCH-UP IS CAPPED. A debugger halt or a long SD read owes hundreds of ticks
 * at once, and emitting them is worse than not: a guest hooked to INT 08h
 * would run its music routine hundreds of times back to back. Anything past
 * TICK_CATCHUP_MAX is dropped -- and COUNTED, in guest_ticks_dropped, because
 * time silently going missing is precisely the class of bug this whole file
 * exists to make visible.
 */
#define TICK_NUM          1193182u    /* PIT input, Hz                       */
#define TICK_DEN_MS      65536000u    /* 65536 (divisor) * 1000 (ms per s)   */
#define TICK_CATCHUP_MAX        4u    /* ~220 ms of arrears, then drop       */
/* IRQ 0s one frame may deliver. Each costs a sub-slice boundary and a guest
   ISR entry, so a frame that owes hundreds (a debugger halt) must not try to
   run them all back to back -- the arrears cap above is the time bound and
   this is the per-frame one. It was 8, which covered 140 Hz down to 17 fps
   and NOTHING faster: Monkey Island's 473 Hz needs 8 per frame at a full
   60 fps, so every slower frame threw ticks away -- measured as ~351 of 473
   per second, with guest_ticks_dropped climbing ~100/s. 24 covers 473 Hz
   down to 20 fps and 560 Hz down to 24. */
#define TICK_CARRY_MS          16u    /* collided ticks carried to the next frame */
#define TICK_MIN_INSNS 2500u   /* see the phase plan: no closer ticks than this */
#define TICK_IRQ_MAX          512u
#define TICK_STALL_MS        1000u    /* longer than this is a stall, not lag */
static uint32_t tick_acc;             /* ms * TICK_NUM, below one IRQ 0      */
static uint32_t bda_acc;              /* the same, for the 18.2 Hz BDA count */
static uint32_t tick_irqs_owed;       /* IRQ 0s this frame still has to give */
static uint32_t tick_last_ms;
static uint32_t pit_restarts_seen;
extern uint8_t x86_pit_ch_mode[3];
extern uint8_t x86_oneshot_block;
/* The one-shot block (x86_io.c, x86_pic_eoi_nonspecific) waits for the
   guest's next channel 0 load. Pinball Fantasies loads it a few hundred
   instructions later; Pinball Illusions never does -- its main loop waits for
   the counter its IRQ 0 handler advances, and a real one-shot still fires
   once. So the block is BOUNDED like every other hold: this many frames with
   no load is not a handler about to reload, and the tick goes in. */
#define ONESHOT_BLOCK_FRAMES 4u
/* The fewest guest instructions between a mode 0 load and its interrupt: see
   the re-plan in the frame loop. */
#define ONESHOT_MIN_INSNS 64u
/* A ONE-SHOT IS NEVER DROPPED, AND NEVER REPEATED. The next interrupt of a mode 0
   chain is loaded by the handler of this one, so one that finds the one-deep slot
   taken by a key (or the frame cut short before its time) is not a tick lost out of
   many: it is the end of the chain. arm_tick_irq() leaves it OWED, the frame loop
   offers it again ONESHOT_RETRY instructions later (doubling: a key waits in the
   slot for as long as the guest holds interrupts off), and at the frame's end it
   goes to the next one. And phase mode does not lapse in mode 0: after 120 frames
   with no load the count was taken for a periodic one, and a burst of IRQ 0s landed
   in Pinball Fantasies' raster handler while it waited for the retrace. Each moved
   its event pointer, which left the table, and the next far call went to 0000:0000:
   START pressed while it loaded ended in "Table1.Prg not loaded!" (gwemu, every
   load, key and IRQ 0 in a ring, 2026-12-29). */
#define ONESHOT_RETRY     64u
#define ONESHOT_RETRY_MAX 1024u
static uint8_t  oneshot_block_frames;
volatile uint32_t x86_oneshot_forced;  /* blocks released by the bound */
extern uint32_t x86_pit_cut_left;
/* PHASE MODE. After the guest loads PIT channel 0 the ticks follow THAT
   period's phase, in instructions, across frame boundaries, instead of being
   spread over each frame from the real-time count -- see tick_phase_plan(). It
   lapses two seconds after the last load. */
static uint8_t  tick_phase_on;
static uint8_t  tick_phase_quiet;
static uint32_t tick_phase_left;      /* instructions from now to the next tick */

/* Plan `left` instructions on the PIT's own phase: the next tick `first`
   instructions in, then one every `per`. Returns how many fall inside; *tail is
   the length of the last sub-slice, and tick_phase_left what will remain to
   the next tick when this plan has run. */
static uint32_t tick_phase_plan(uint32_t first, uint32_t left, uint32_t per,
                                uint32_t *tail)
{
    uint32_t n = 0;
    *tail = 0;
    if (first < left) {
        n = 1u + (left - first - 1u) / per;
        if (n > TICK_IRQ_MAX)
            n = TICK_IRQ_MAX;
        *tail = left - first - (n - 1u) * per;
        tick_phase_left = *tail < per ? per - *tail : 1u;
    } else {
        tick_phase_left = first - left + 1u;
    }
    return n;
}
/* A CALIBRATION SEES A PERIOD MACHINE. A title that loads channel 0 out of
   the blue and counts a loop over the next tick is measuring the machine, and
   a game of 1990 keeps the answer in a byte: Monkey Island (EGA, 0FE7:2E56)
   loads 09D9h, counts a 3-instruction loop for one tick and divides by 12
   with DIV BL, so 3,072 loops -- 4.36 M insns/s -- is "run-time error R6003
   - integer divide by 0" and exit(255). At Max the plan's rate is this
   frame's budget over the LAST frame's milliseconds, and a short last frame
   (9 ms) reads as 5.5 M: 2 of 14 launches, counts 363..3,898 (console,
   2026-12-17). Slow pagefile writes had hidden it by making that frame long,
   which is why one 4 KB f_write() per page looked like it corrupted memory.
   So for the first frames after a load that follows half a second with none,
   the plan's rate is capped at about a 386DX-25's on that loop (21 clocks a
   pass). A title that loads the count all the time (Ironman, at each retrace)
   gets one such window at its first load and the real rate from then on. */
#define TICK_CAL_KIPS   3300u
#define TICK_CAL_FRAMES 3u
#define TICK_CAL_QUIET  30u
static uint8_t  tick_cal_frames;
volatile uint32_t x86_tick_cal_capped;      /* plans the cap changed         */
static uint32_t tick_plan_rate(uint32_t slice, uint32_t ms)  /* insns per ms */
{
    uint32_t r = slice / ms;
    if (tick_cal_frames && !x86_pit_kips && r > TICK_CAL_KIPS) {
        x86_tick_cal_capped++;
        r = TICK_CAL_KIPS;
    }
    return r;
}
volatile uint32_t guest_ticks = 0;          /* ticks handed to the guest     */
volatile uint32_t x86_clock_held_ms = 0;
/* 1 = EVERY blocked ms is kept off the tick clocks, so they advance by what the
   guest lived and no more; 0 = the older rule (twice the excess of blocked over
   CPU time). Dark Forces entering mission 1, health on arrival, no probe
   contact during the load (console, 2026-12-05): old rule 068 000 100 000 093;
   every ms held, with the flash reads and the whole fault service counted as
   blocked, 100 100 100 070 093 / 075 100 100 089 100 100. A probe can write 0. */
volatile uint32_t x86_clock_hold_all = 1;    /* card time kept off the tick clocks */
/* 2 = none of it: `[dos] hold_clock = false`, set at launch (X86_SET_HOLD_CLOCK). */
volatile uint32_t guest_ticks_dropped = 0;  /* owed but refused (see above)  */
volatile uint32_t guest_tick_irq_lost = 0;  /* tick IRQ the 1-deep slot ate  */
volatile uint32_t guest_tick_divisor = 65536; /* PIT ch0 divisor in force    */
volatile uint32_t guest_tick_replans = 0;   /* mid-frame divisor re-plans   */
volatile uint32_t guest_uptime_ms = 0;      /* host ms since the loop started */

uint32_t *x86_cga_expand;   /* x86_video.c's CGA table, from DTCM */
volatile uint32_t guest_exit_reason = 0;
volatile uint32_t guest_halted = 0;
volatile uint32_t fb_addr = 0;        /* the buffer the blit was handed */
volatile uint32_t fb_sample = 0;      /* first 4 pixels of the picture area */
volatile uint32_t clut_sample = 0;    /* colour 1, to prove the CLUT took */
volatile uint32_t hle_calls_seen = 0;
/* Input chain, made observable end to end. The failure mode this exists for is
   "nothing happens when I press a key", which has five candidate breaks and no
   way to tell them apart from outside: the poll not running, the firmware
   handing us an empty pad, the mapping producing no bits, no scancode reaching
   the controller queue, or the IRQ never being delivered. One counter per
   stage, read with scripts/probe.py --watch. */
volatile uint32_t input_polls = 0;      /* poll_input() calls               */
volatile uint32_t input_pad_raw = 0;    /* last raw pad, bit N = values[N]  */
volatile uint32_t input_pad_seen = 0;   /* sticky OR of the above           */
volatile uint32_t input_keys_now = 0;   /* our 8-bit mapped key mask        */
volatile uint32_t input_scancodes = 0;  /* codes handed to the controller   */

/* One scancode from a gamepad button (x86_pad.c) into the keyboard controller. */
static void pad_emit(uint8_t sc)
{
    /* `click` / `click2` are mouse buttons travelling the key path (x86_pad.h):
       make = down, make|0x80 = up. */
    if ((sc & 0x7F) == X86_PAD_CLICK_L || (sc & 0x7F) == X86_PAD_CLICK_R) {
        x86_mouse_button((sc & 0x7F) == X86_PAD_CLICK_L ? 0u : 1u, !(sc & 0x80));
        return;
    }
    x86_kbd_scancode(sc);
    input_scancodes++;
}
volatile uint32_t input_irqs = 0;       /* IRQ 1 raises                     */
volatile uint32_t input_kbd_ht = 0;     /* controller head | tail<<8        */
volatile uint32_t hle_bad_vector = 0;
volatile uint32_t hle_bad_func = 0;
volatile uint32_t guest_ax = 0;

/*
 * Built-in guest, 16-bit real mode, entered at 0000:0100.
 *
 * Sets the CGA colour-select register, fills the video aperture through
 * ES:DI with REP STOSW, programs PIT channel 2 and opens the speaker gate,
 * then spins. Every one of those goes through a path this core implements
 * from scratch, so if the screen or the tone is wrong the failure is here and
 * not in a missing DOS layer.
 */
static const uint8_t demo_guest[] = {
    /* INT 10h AH=0Eh: teletype a character through the BIOS */
    0xB4, 0x0E,                   /* mov ah, 0x0E        */
    0xB0, 0x41,                   /* mov al, 'A'         */
    0xCD, 0x10,                   /* int 0x10            */
    /* INT 21h AH=30h: ask DOS its version */
    0xB4, 0x30,                   /* mov ah, 0x30        */
    0xCD, 0x21,                   /* int 0x21            */
    /* colour select: palette 1, high intensity */
    0xBA, 0xD9, 0x03,             /* mov dx, 0x03D9      */
    0xB0, 0x30,                   /* mov al, 0x30        */
    0xEE,                         /* out dx, al          */
    /* mode: graphics, video enabled */
    0xBA, 0xD8, 0x03,             /* mov dx, 0x03D8      */
    0xB0, 0x0A,                   /* mov al, 0x0A        */
    0xEE,                         /* out dx, al          */
    /* fill 16 KB of VRAM: ES = 0xB800, DI = 0, CX = 8192, AX = pattern */
    0xB8, 0x00, 0xB8,             /* mov ax, 0xB800      */
    0x8E, 0xC0,                   /* mov es, ax          */
    0x31, 0xFF,                   /* xor di, di          */
    0xB9, 0x00, 0x20,             /* mov cx, 8192        */
    0xB8, 0x1B, 0x6C,             /* mov ax, 0x6C1B      */
    0xF3, 0xAB,                   /* rep stosw           */
    /* speaker: 0xB6 to the PIT control port, divisor 0x0497 (~1 kHz) */
    0xB0, 0xB6,                   /* mov al, 0xB6        */
    0xE6, 0x43,                   /* out 0x43, al        */
    0xB0, 0x97,                   /* mov al, 0x97        */
    0xE6, 0x42,                   /* out 0x42, al        */
    0xB0, 0x04,                   /* mov al, 0x04        */
    0xE6, 0x42,                   /* out 0x42, al        */
    0xE4, 0x61,                   /* in  al, 0x61        */
    0x0C, 0x03,                   /* or  al, 3           */
    0xE6, 0x61,                   /* out 0x61, al        */
    0xEB, 0xFE,                   /* jmp $               */
};

/* Host-visible results, read over the debug backend exactly as in the
 * bare-metal harness so the same Python instruments work against both. */
/* Signature, not a flag. Until the firmware loads us, these addresses hold
 * whatever the firmware left in RAM_EMU, so a "non-zero means ready" test
 * latches onto garbage. The host waits for exactly this value. */
#define CORE_MAGIC 0x54494E59u   /* 'TINY' */
volatile uint32_t core_magic = 0;

/* ITCM integrity checkpoints.
 *
 * One byte of our loaded interpreter (offset 0x120, inside MEM_GET_PTR's BFI)
 * differs from the ELF on the target, and the CPU dies on UNDEFINSTR. These
 * bracket the suspects so the answer is measured rather than argued: if the
 * sum changes across init, our own startup did it; across the benchmark, the
 * interpreter did it to itself. */
#define ITCM_BASE   ((const volatile uint32_t *)0x00000000u)
#define ITCM_WORDS  (21832u / 4u)
volatile uint32_t itcm_sum_entry = 0;
volatile uint32_t itcm_sum_pre_bench = 0;
volatile uint32_t itcm_sum_post_bench = 0;
volatile uint32_t itcm_byte_120_entry = 0;
volatile uint32_t itcm_byte_120_pre = 0;
volatile uint32_t itcm_byte_120_post = 0;

static uint32_t itcm_sum(void)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < ITCM_WORDS; i++) {
        sum += ITCM_BASE[i];
    }
    return sum;
}

static uint32_t itcm_byte_120(void)
{
    return *(const volatile uint8_t *)0x00000120u;
}
volatile uint32_t core_ready = 0;
volatile uint32_t core_dtcm_ok = 0;
volatile uint32_t bonus_pool_base = 0;   /* AXI reclaimed by running LUT8 */
volatile uint32_t bonus_pool_size = 0;
volatile uint32_t benchmark_cycles = 0;
volatile uint32_t benchmark_insns = 0;
volatile uint32_t run_benchmark_flag = 0;

#define DWT_CTRL        (*(volatile uint32_t *)0xE0001000)
#define DWT_CYCCNT      (*(volatile uint32_t *)0xE0001004)
#define CoreDebug_DEMCR (*(volatile uint32_t *)0xE000EDFC)

/*
 * THE TOP OF THE DTCM BUMP POOL -- WHICH IS NOT THE TOP OF DTCM.
 *
 * This read 0x20020000 (0x20000000 + 128 KB) and was WRONG BY 24,608 BYTES,
 * and the error was not academic: it is the number a task was planned against.
 * `core_dtcm_headroom_max` reported 87,844 free, the 65,536-byte VGA aperture
 * was moved here on the strength of it, and dtc_malloc() returned NULL --
 * because the firmware's pool ends at `__dtc_padding_end__`, not at the end of
 * the RAM:
 *
 *   ._dtcm_free : __dtc_padding_end__ = ORIGIN(DTCMRAM) + 128K
 *                                       - _Min_Stack_Size      (24K - 32)
 *                                       - _Stack_Redzone_Size  (32)
 *   references/game-and-watch-retro-go-sd/STM32H7B0VBTx_SDCARD.ld:462-471
 *
 * so the pool tops out at 0x2001A000, confirmed against the firmware ELF
 * (`__dtc_padding_end__` = 2001a000). The 24 KB above it is the MAIN STACK and
 * its redzone; handing it out would corrupt the machine rather than fail.
 *
 * The name still says `_max`, because it still is a bound and not an exact
 * figure -- the ABI has no GW_MEM_OP_FREE_SIZE for DTCM ("RAM only today") --
 * but it is now a bound that a caller can plan against instead of one that
 * over-promises by a stack.
 */
#define DTCM_TOP 0x2001A000u        /* __dtc_padding_end__, NOT 0x20020000 */
/* Where the DTCM bump pool had got to after the core's own allocations, and an
   UPPER BOUND on what is left above it. See dtcm_state_init(). */
volatile uint32_t core_dtcm_next = 0;
volatile uint32_t core_dtcm_headroom_max = 0;
/* Alignment padding the mode records actually paid. Was an unconditional 8,192
   before they were allocated first; a non-zero value here means the firmware
   allocated DTCM ahead of us and the saving is smaller than expected. */
volatile uint32_t core_dtcm_mode_pad = 0;

/* Allocate the 0-wait-state state from the firmware's DTCM bump pool. */
static bool dtcm_state_init(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();

    /*
     * MODE RECORDS FIRST, AND EXACTLY. They are the one tenant with an
     * alignment requirement (8 KB, which the 66/67 EOR toggles depend on), and
     * the old order paid for it twice: allocated LAST of the three at an
     * arbitrary bump position, over-allocated by a whole 8 KB record so the
     * base could be aligned INSIDE the block, and the padding was then dead
     * for the session -- 8,192 bytes of a 106,496-byte pool, unconditionally.
     *
     * The bump pool's base is 8 KB-aligned, so asking FIRST usually needs no
     * padding at all. "Usually" is not an invariant, though -- the firmware
     * may have allocated before us -- so PROBE the pointer with a 1-byte ask
     * and pay only the padding that is really needed. Same trick the guest-RAM
     * pool uses for the same reason: a bump allocator will not tell you where
     * it is, but it will hand you a byte.
     *
     * This is what funds the VGA aperture below. It was 2,300 bytes short.
     */
    /*
     * DO NOT PROBE FOR THE ALIGNMENT. A 1-byte probe CONSUMES the aligned
     * position it was meant to discover: the pool base is 8 KB-aligned, the
     * probe takes byte 0, and the records then need 8,191 bytes of padding to
     * reach the next boundary. Measured exactly that -- core_dtcm_mode_pad
     * came back 8191 and the saving was ONE BYTE.
     *
     * Ask for the exact size and CHECK what came back instead. Being first,
     * the answer is the pool base, which is aligned, so the common path pays
     * nothing. Only if the firmware allocated ahead of us is the aligned
     * ask needed, and only then is a block wasted.
     */
    uint8_t *mr = (uint8_t *)abi->mem_ctl(
        GW_MEM_OP_ALLOC, GW_MEM_DTC, 1, X86_MODE_RECORDS_BYTES);
    if (mr && ((uintptr_t)mr & (X86_MODE_RECORDS_ALIGN - 1u)) != 0u) {
        /* Not aligned: the first block is unusable and stays leaked. Take the
           over-allocated one and align inside it, which is the old behaviour. */
        core_dtcm_mode_pad = X86_MODE_RECORDS_ALIGN;
        mr = (uint8_t *)abi->mem_ctl(
            GW_MEM_OP_ALLOC, GW_MEM_DTC, 1,
            X86_MODE_RECORDS_BYTES + X86_MODE_RECORDS_ALIGN);
    } else {
        core_dtcm_mode_pad = 0;
    }

    X86CPUState *st = (X86CPUState *)abi->mem_ctl(
        GW_MEM_OP_ALLOC, GW_MEM_DTC, 1, sizeof(X86CPUState));
    /* The full index range, not just the mapped pages: the 12-bit lookup can
     * produce any of FOLD_ENTRIES, and a short table is read past its end. */
    uint32_t *pt = (uint32_t *)abi->mem_ctl(
        GW_MEM_OP_ALLOC, GW_MEM_DTC, FOLD_ENTRIES, sizeof(uint32_t));

    if (!st || !pt || !mr) {
        return false;   /* loud, not silent: core_dtcm_ok stays 0 */
    }

    ss_dtcm_lo = (uint32_t)(uintptr_t)mr;
    cpu_state_ptr = st;
    guest_page_table_ptr = pt;
    x86_build_mode_records(mr);

#if X86_PROFILE
    /* Profiling build only. DTCM is a firmware bump pool here, not a load
       target, so the block is allocated like everything else -- and a failure
       must reach core_dtcm_ok, because the dispatch tail dereferences
       x86_profile_ptr on EVERY instruction. */
    if (!x86_profile_init((void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_DTC, 1,
                                               X86_PROFILE_BYTES))) {
        return false;
    }
#endif
#if X86_ZONES
    /* ---- ZONES ---- Same pattern, same reason: DTCM is a firmware bump pool
       in a core, so the block is allocated rather than placed. A failure here
       is NOT fatal -- x86_zones_ptr stays NULL and every macro turns into a
       null test -- but it is reported, because an instrument that silently
       measures nothing is worse than one that is absent. */
    zones_block_ok = x86_zones_init((void *)abi->mem_ctl(
        GW_MEM_OP_ALLOC, GW_MEM_DTC, 1, sizeof(x86_zones_t))) ? 1 : 0;
#endif


    /* The pager's per-page state: 8 KB, read on every fault, so DTCM like the
       fold table it sits beside. A failure here is not fatal -- the pager
       simply owns nothing and every guest page stays unmapped -- but it would
       be a guest that cannot run, so it reaches core_dtcm_ok. */
    if (x86_pager_set_tables((void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_DTC,
                                                  1, X86_PG_TABLE_BYTES),
                             X86_PG_TABLE_BYTES) != 0) {
        return false;
    }

    /*
     * ---- THE VGA APERTURE, IN DTCM --------------------------------------
     *
     * 64 KB of real storage behind guest 0xA0000-0xAFFFF. It used to come out
     * of the 143,360-byte AXI arena, and it was the single largest thing in
     * there; moving it here does two things at once.
     *
     * 1. The planar path is the hottest data path a graphics title has. Every
     *    guest store into a planar mode reads and writes this block, and the
     *    blitter reads all 64,000 displayed bytes every frame. DTCM is
     *    0-wait-state and, unlike AXI, is not shared with the LTDC's scanout
     *    traffic. The CODE half of this landed at 486332a (planar_store and
     *    vga_cell pinned to ITCM); this is the DATA half.
     *
     * 2. It hands 65,536 bytes back to the arena, which is what pays for a
     *    second Mode Y real page WITHOUT donating any pager frames. See
     *    planar_storage_follow() in x86_video.c.
     *
     * The FOLD SENTINEL IS UNAFFECTED, and that is a correctness precondition,
     * not a hope: X86_FOLD_VGA_OK(host) is (host & 0xE0000000) == 0x20000000,
     * which DTCM at 0x20000000 satisfies exactly as AXI at 0x24000000 does.
     * Arming refuses the sentinel outright on any other region, so a mistake
     * here would be loud rather than subtly wrong.
     *
     * IT DOES NOT FIT TODAY, AND THE ARITHMETIC IS WHY -- MEASURED, tier 2,
     * with x86_vga_aperture_dtcm_fail reading 1 on every boot:
     *
     *   pool        0x20000000 .. 0x2001A000   106,496 B  (DTCM_TOP above)
     *   core takes                              43,228 B  (core_dtcm_next)
     *     X86CPUState             2,268
     *     fold table             16,384   R9, every memory access
     *     mode records           16,384   R2, every dispatch (8,192 + align)
     *     pager page table        8,192   read on a FAULT, not on an access
     *   left                                    63,268 B
     *   wanted                                  65,568 B
     *   SHORT BY                                 2,300 B
     *
     * The plan this was written to said 87,844 B were free "with ~22 KB to
     * spare". That figure was core_dtcm_headroom_max measured against a
     * DTCM_TOP of 0x20020000, which is the end of the RAM and not the end of
     * the POOL -- see DTCM_TOP. The 24 KB it over-promised is the main stack.
     *
     * The only tenant here that is not on a per-access path is the 8,192-byte
     * PAGER PAGE TABLE, and evicting it would leave 71,460 and fit this with
     * 5,892 to spare. It is not done here because the memory it would move to
     * is not free either: RAM_EMU costs two pager frames (x86_pg_frames_total
     * 160 -> 158) and the AHB heap's free space is not knowable from a link
     * map. That is a trade for the owner, not a side effect of this comment.
     *
     * THE COST IF IT EVER DOES FIT, STATED PLAINLY: the DTCM pool is a BUMP
     * ALLOCATOR WITH NO FREE, so the 64 KB would be gone for the whole session
     * -- taken even by a text-mode title that will never set a graphics mode.
     * Making it lazy buys nothing: a bump pool cannot take the memory back
     * when the guest leaves the mode either, so laziness only moves the
     * failure somewhere harder to read.
     *
     * Over-allocated by 32 bytes so the block can be aligned up. Alignment is
     * not required for correctness -- x86_map_fixed() builds each granule's k
     * by arithmetic and DTCM has no cache lines to straddle -- but a 4-byte
     * block already cost this project a pager frame once (STATUS.md), and 32
     * bytes is not worth the doubt.
     *
     * THE ASK IS KEPT, not deleted. It costs one failed call at init, it is
     * the thing that made the headroom bug visible at all, and it starts
     * working by itself the day a tenant moves or the firmware's stack reserve
     * shrinks. A NULL IS NOT FATAL: dtcm_aperture stays NULL, the caller falls
     * back to the arena claim, and x86_vga_aperture_dtcm_fail says it
     * happened.
     */
    {
        uint8_t *ap = (uint8_t *)abi->mem_ctl(
            GW_MEM_OP_ALLOC, GW_MEM_DTC, 1,
            X86_VGA_APERTURE_BYTES + X86_VGA_APERTURE_ALIGN);
        if (ap) {
            dtcm_aperture = (uint8_t *)(uintptr_t)
                (((uint32_t)(uintptr_t)ap + X86_VGA_APERTURE_ALIGN - 1u)
                 & ~(uint32_t)(X86_VGA_APERTURE_ALIGN - 1u));
        } else {
            dtcm_aperture = NULL;
            x86_vga_aperture_dtcm_fail = 1;
        }
    }

    /* The CGA 2bpp expansion table (1 KB): DTCM, which is where x86_video.c
       always meant it to be -- the blitter reads it once per source byte --
       and out of RAM_EMU, where its .dtcm_bss section actually landed. After
       the aperture, so it can never be the reason the aperture misses; the
       AHB heap if DTCM is out. */
    x86_cga_expand = (uint32_t *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_DTC, 256, 4);
    if (!x86_cga_expand)
        x86_cga_expand = (uint32_t *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_AHB, 256, 4);

    /*
     * A WITNESS FOR DTCM, because there is not one anywhere else.
     *
     * GW_MEM_OP_FREE_SIZE is documented "RAM only today", so the ABI cannot be
     * asked how much DTCM is left -- and the pager about to land here wants
     * ~8 KB of per-page metadata on top of the 16 KB fold table. Spending it
     * blind is exactly the shape that has cost this project days: a bump
     * allocator returns NULL, a caller tolerates it, and a whole subsystem is
     * quietly absent.
     *
     * So: allocate a 4-byte marker LAST and publish where it landed. DTCM is
     * 128 KB at 0x20000000, the pool bumps upward, and the firmware's own
     * state sits below us, so (top - marker) BOUNDS what remains. It is a
     * bound and not an exact figure -- the firmware reserves a stack up there
     * and this cannot see it -- which is why the name says so.
     */
    {
        uint32_t *marker = (uint32_t *)abi->mem_ctl(GW_MEM_OP_ALLOC,
                                                    GW_MEM_DTC, 1, 4);
        core_dtcm_next = (uint32_t)(uintptr_t)marker;
        core_dtcm_headroom_max =
            (marker && (uint32_t)(uintptr_t)marker < DTCM_TOP)
                ? DTCM_TOP - (uint32_t)(uintptr_t)marker : 0;
    }
    return true;
}

/* Same synthetic benchmark as tests/main.c: 500,000 iterations of
 * DEC EAX / JNZ, then HLT. Exactly 1,000,001 instructions. */
static void run_benchmark(void)
{
    memset(cpu_state_ptr, 0, sizeof(X86CPUState));
    cpu_state_ptr->sp_wrap = X86_SP_WRAP_16;
    for (int i = 0; i < 6; i++) {
        cpu_state_ptr->segs[i].limit = 0xFFFFFFFF;
    }
    /* CS.D: this benchmark's guest code is 32-bit. A zeroed struct means a
       16-bit code segment, which is now genuinely different. */
    cpu_state_ptr->segs[1].flags |= X86_DESC_D_FLAG;

    /* guest_ram_bytes, not GUEST_RAM_SIZE: the pool is sized at runtime. */
    memset(guest_ram, 0, guest_ram_bytes);
    guest_ram[0] = 0x48;   /* DEC EAX      */
    guest_ram[1] = 0x75;   /* JNZ  -3      */
    guest_ram[2] = 0xFD;
    guest_ram[3] = 0xF4;   /* HLT          */

    /* Unmapped everywhere, then the guest RAM window. Entries are offsets:
     * host = guest_linear + k. Anything outside the window now faults with
     * X86_EXIT_MEM_FAULT instead of writing into our own ITCM code. */
    for (uint32_t i = 0; i < FOLD_ENTRIES; i++) {
        guest_page_table_ptr[i] = FOLD_INVALID;
    }
    for (uint32_t i = 0; i < guest_ram_pages; i++) {
        guest_page_table_ptr[i] = FOLD_K((uint32_t)guest_ram + i * 4096, i);
    }

    /* Hold the PIT off so the guest loop runs to its own HLT and the
     * instruction count is real rather than a host-side assumption. */
    cpu_state_ptr->pit_reload = 0xFFFFFFFF;
    cpu_state_ptr->pit_counter = 0xFFFFFFFF;
    cpu_state_ptr->regs[0] = 500000;   /* EAX: iterations */
    cpu_state_ptr->regs[4] = 0x3000;   /* ESP             */

    uint32_t start = DWT_CYCCNT;
    x86_cpu_interp_asm();
    uint32_t end = DWT_CYCCNT;

    benchmark_cycles = end - start;
    benchmark_insns = 2u * (500000u - cpu_state_ptr->regs[0]) + 1u;
}

static void sound_cards_claim(const gw_firmware_abi_t *abi);
static void arena_loan_reclaim(void);
static void arena_loan_tick(void);
static void mods_claim(void);
#if X86_JIT
static void jit_claim(const gw_firmware_abi_t *abi);
#endif

/* Calibrate DWT cycles against the firmware's millisecond counter so the disk
   timers report microseconds without anyone hardcoding a core clock: an
   overclocked device changes that number, and so does `[cpu] overclock`, which
   calls this again. Measured over a whole tick edge so the ms counter's own
   granularity does not dominate. */
X86_ONCE_TEXT static void dwt_calibrate(const gw_firmware_abi_t *abi)
{
    uint32_t t = abi->HAL_GetTick();
    while (abi->HAL_GetTick() == t) { }        /* align to a tick edge */
    uint32_t c0 = DWT_CYCCNT, m0 = abi->HAL_GetTick();
    while ((uint32_t)(abi->HAL_GetTick() - m0) < 4u) { }
    uint32_t per_us = (DWT_CYCCNT - c0) / (4u * 1000u);
    /* A stopped DWT (or a host that does not model it) must not turn every
       later division into a fault or a nonsense number. */
    x86_disk_cycles_per_us = per_us ? per_us : 1u;
}

/*
 * EVERYTHING BEFORE THE POOL IS CLAIMED, in the ONCE section (x86_modules.h):
 * it runs once, returns, and mods_claim() -- its last call -- has already
 * moved ram_start down over it, so the frame pool that is claimed next takes
 * these bytes for the guest. It must RETURN before the first allocation after
 * mods_claim(), which reuses this memory; sound_cards_claim() is that
 * allocation and stays in app_main() for that reason. Everything it leaves for
 * the rest of start-up is in globals (bonus_pool_base/size, guest_vram, ...).
 */
X86_ONCE_TEXT static void app_init_once(uint8_t load_state, int8_t save_slot)
{

    ram_start = (uint32_t)&__CORE_BSS_END__;
    core_magic = CORE_MAGIC;      /* we are alive and this is our RAM_EMU */
    itcm_sum_entry = itcm_sum();
    itcm_byte_120_entry = itcm_byte_120();
    odroid_system_init(APP_ID, SAMPLE_RATE);
    ss_init(load_state, save_slot);

    CoreDebug_DEMCR |= (1 << 24);
    DWT_CYCCNT = 0;
    DWT_CTRL |= 1;

    core_dtcm_ok = dtcm_state_init() ? 1 : 0;

    /* VPROF needs no allocation -- its accumulators are BSS -- but it does
       need its own cost measured on THIS target at THIS clock, and it must be
       measured AFTER DWT_CTRL's counter is enabled above or every bracket
       reads zero and the instrument silently reports a free video path. */
    x86_vprof_calibrate(1000u);

    const gw_firmware_abi_t *abi = gw_firmware_abi();

    dwt_calibrate(abi);

    /* Run the LCD in LUT8 so the upper half of the 300 KB framebuffer pool is
     * released as a bonus pool. This is where the AXI that docs/01 budgets as
     * "~870 KB" actually comes from -- RAM_EMU alone is only 724 KB. */
    abi->lcd_setup_framebuffers(LCD_MODE_LUT8);

    uint8_t *bonus = NULL;
    size_t bonus_sz = 0;
    abi->lcd_get_bonus_pool(&bonus, &bonus_sz);
    bonus_pool_base = (uint32_t)bonus;
    bonus_pool_size = (uint32_t)bonus_sz;

    /*
     * VRAM from the BONUS POOL, not RAM_EMU -- and this reversed a decision
     * that was made on a false premise.
     *
     * It used to say "the bonus region is uncached, and the blitter reads all
     * of VRAM every frame". MEASURED against the firmware source, that is not
     * true: mpu_set_lcd_pool_uncached_range() covers exactly the framebuffer
     * footprint (154 KB in LUT8) and its own comment says everything past it
     * "defaults to Normal cacheable, which is what we want for the LCD bonus
     * area". The uncached window is the two framebuffers; the bonus area above
     * them is cached AXI, the same memory class RAM_EMU is.
     *
     * So this costs nothing and buys 32,768 bytes of RAM_EMU, which is the
     * region that is actually scarce -- headroom past __CORE_BSS_END__ went
     * NEGATIVE (-2,024 B) when mode 13h landed, and the only symptom of that
     * is core_ready staying 0 with no message.
     *
     * Ordering matters: lcd_setup_framebuffers() above zeroes the pool and rewrites the
     * MPU regions, so nothing may be placed in the bonus area before it.
     */
    /* The arena gets the whole bonus pool between the two fixed 4 KB pages and
       the palette at the top: 143,360 bytes, 35 whole pages. Both ends are
       page-aligned because bonus_layout() derived them from the pool's real
       base rather than from a compile-time offset -- which is what recovers
       the page a 2048-aligned base would otherwise cost. */
#if X86_VIDEO_DMA2D
    /* Offered, not imposed: the hook itself refuses anything it cannot encode
       and vga13_blit falls back to the row loop, so an ABI or a peripheral that
       will not start costs one branch a frame rather than a black screen. */
    x86_video_blit_hook = dma2d_blit_hook;
    dma2d_selftest();
#endif

    bonus_layout(bonus, (uint32_t)bonus_sz);
    x86_arena_reset();
    if (bonus && bonus_arena_bytes)
        x86_arena_add_region(bonus + bonus_arena_off, bonus_arena_bytes);
    x86_arena_set_loan_reclaim(arena_loan_reclaim);

    /* MODE 13h's APERTURE FIRST, at the bottom of the arena, then CGA above
       it: in a 256-colour mode CGA is released and the free run is then the
       whole top of the arena, which is what the loan lends to the pager
       (x86_arena.h). The other order left the aperture in the middle and the
       loan with 12 pages instead of 20 (2026-12-02). */
    if (dtcm_aperture) {
        vga_aperture = dtcm_aperture;
        x86_vga_aperture_dtcm = 1;
    } else {
        void *blk = NULL;
        vga_aperture = (x86_arena_claim(X86_ARENA_ID_VGA13, 1,
                                        X86_VGA_APERTURE_BYTES, &blk) == 0)
                       ? (uint8_t *)blk
                       : NULL;          /* mode 13h refuses itself; see below */
    }

    /* CGA VRAM is a CLAIM now, one block of 32 KB. The fallback is unchanged
       in spirit -- a core with no bonus pool still gets VRAM out of RAM_EMU --
       but it goes through the arena so there is one accounting of display
       storage rather than two that can disagree. */
    {
        void *blk = NULL;
        if (x86_arena_claim(X86_ARENA_ID_CGA, 1, X86_VRAM_BYTES, &blk) == 0)
            guest_vram = (uint8_t *)blk;
        else
            guest_vram = (uint8_t *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM,
                                                 1, X86_VRAM_BYTES);
    }
    guest_vram_ok = guest_vram ? 1 : 0;

    /* Guest RAM is a pool of 4 KB frames, so the block must be 4 KB ALIGNED --
       ram_malloc() only aligns to 4, and MEASURED on target an unaligned block
       cost a whole frame (x86_pg_frames_total read 159 instead of 160).

       It used to over-allocate a full spare page and align up inside it. That
       page is no longer affordable: upstream's SPI1 SD DMA (5e19e392e) takes
       SPI_DMA_BLOCK*2+31 = 1,055 bytes of RAM_EMU on the first sector read,
       which happens while the CORE ITSELF is being loaded -- before any of our
       code runs -- and this request is the last big claim in a bump pool with
       ~660 KB in it. That left us 488 bytes short and guest_ram came back NULL:
       core_ready 0, black screen, no error. So PAY ONLY THE REAL PADDING: one
       1-byte probe reveals where the bump pointer is, and the pad after it is
       whatever alignment actually costs (792 bytes as measured, not 4,096).

       AND IT IS NOW SIZED TO WHAT IS THERE, NOT TO WHAT WE WANT.
       ------------------------------------------------------------------
       All-or-nothing was the second half of the same bug. Any instrument that
       adds a few kilobytes of RAM_EMU .bss -- X86_PROBE=1 costs ~2.8 KB --
       pushes this, the LAST claim in the pool, past the free space. The
       full-size request then returned NULL, x86_pg_frames_total was 0, every
       guest access was X86_EXIT_MEM_FAULT and the guest halted before its
       first instruction, while core_dtcm_ok, pgf_result and x86_xms_total_kb
       all still read healthy. probe_report.py duly reported "every service
       this title touched was answered" about a guest that had never run.

       So ASK how much is free and take what fits. A pool one frame short of
       160 is an honest, measurable degradation -- the pager evicts to the
       pagefile, which is what it is for. ZERO frames is a lie. The shortfall
       is published in guest_ram_pages_short, which is the number to read when
       an instrumented build behaves differently from the shipping one.

       GW_MEM_OP_FREE_SIZE is documented "RAM only today" and RAM is exactly
       the pool this claim comes from, so it is answerable here (unlike DTCM).
       A zero answer from an older firmware falls through to asking for the
       full size -- i.e. precisely the old behaviour. */
    /* The display layer's start, here because it is once-only code. */
    if (guest_vram) {
        x86_video_init(guest_vram, core_clut);
        /* The mode 13h aperture and its palette block, both out of the bonus
           pool. NULL is legal and means 13h refuses itself loudly rather than
           the guest drawing into the open-bus filler. */
        if (vga_aperture)
            x86_video_dac_default(bonus + BONUS_VGAPAL_OFF);
        x86_video_set_aperture(vga_aperture,
                               vga_aperture ? bonus + BONUS_VGAPAL_OFF : NULL);
    }
    mods_claim();
}

void app_main(uint8_t load_state, uint8_t start_paused, int8_t save_slot)
{
    (void)start_paused;
    app_init_once(load_state, save_slot);

    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint8_t *bonus = (uint8_t *)(uintptr_t)bonus_pool_base;
    size_t bonus_sz = bonus_pool_size;

    sound_cards_claim(abi);
#if X86_JIT
    jit_claim(abi);
#endif
    {
        uint8_t *probe = (uint8_t *)abi->mem_ctl(GW_MEM_OP_ALLOC,
                                                 GW_MEM_RAM, 1, 1);
        uint8_t *raw = NULL;
        uint32_t pages = GUEST_RAM_SIZE / 4096u;
        if (probe) {
            /* ram_malloc() rounds its bump up to 4, so the next block starts
               here; pad that up to 8. NOT to a page: a frame is 4,104 bytes, so
               only the first could be on a page boundary, and rounding up to
               one cost the guest a whole frame whenever the core's end was just
               past it (2026-12-24). */
            uint32_t next = ((uint32_t)(uintptr_t)probe + 1u + 3u) & ~3u;
            uint32_t pad  = (0u - next) & 7u;
            if (!pad || abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM, 1, pad)) {
                /* Read AFTER the pad, so it is the space this request can
                   really have rather than an over-estimate by up to a frame. */
                uint32_t freeb = (uint32_t)abi->mem_ctl(GW_MEM_OP_FREE_SIZE,
                                                        GW_MEM_RAM, 0, 0);
                guest_ram_free_at_claim = freeb;
                /* The pool stops where the module slot starts (x86_mod.h):
                   the slot's two frames are lent back to the pager, so the
                   guest has exactly the frames it had without it. */
                const uint32_t here = next + pad;
                const uint32_t slot = (uint32_t)(uintptr_t)__MOD_SLOT_START__;
                if (freeb && here < slot && here + freeb >= slot + X86_MOD_SLOT_BYTES)
                    freeb = slot - here;
                if (freeb && freeb < X86_PG_POOL_BYTES(pages))
                    pages = freeb / X86_PG_STRIDE;
#ifdef X86_POOL_CAP
                /* MEASUREMENT ONLY: a smaller pool on purpose, to read what a
                   frame is worth to a title (EXTRA_CFLAGS=-DX86_POOL_CAP=144). */
                if (pages > X86_POOL_CAP)
                    pages = X86_POOL_CAP;
#endif
                if (pages)
                    raw = (uint8_t *)abi->mem_ctl(
                        GW_MEM_OP_ALLOC, GW_MEM_RAM, 1,
                        X86_PG_POOL_BYTES(pages));
            }
        }
        /* The align-up is a no-op when the pad worked and the only recovery
           when it did not, so it stays. */
        guest_ram = raw ? (uint8_t *)(((uint32_t)(uintptr_t)raw + 7u)
                                      & ~7u) : NULL;
        /* Then the slot itself, from the same allocator, so nothing else can
           be handed it: the gap below it (under a frame) first. It is ours
           only if it lands exactly where the modules were linked. */
        if (raw) {
            const uint32_t slot = (uint32_t)(uintptr_t)__MOD_SLOT_START__;
            const uint32_t top  = (uint32_t)(uintptr_t)raw + X86_PG_POOL_BYTES(pages);
            uint8_t *m = NULL;
            if (top <= slot && (top == slot
                                || abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM, 1, slot - top)))
                m = (uint8_t *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM, 1,
                                            X86_MOD_SLOT_BYTES);
            mod_slot = (m == (uint8_t *)(uintptr_t)slot) ? m : NULL;
            /* The module folder. gnwmanager's on-device helper can write a
               file but not create a directory, so a card that never held
               modules could not be given any over the probe: the core
               makes the folder itself (EEXIST is success). */
            if (mod_slot && abi->rg_storage_mkdir)
                abi->rg_storage_mkdir(X86_MOD_DIR);
        }
        guest_ram_pages = guest_ram ? pages : 0;
        guest_ram_pages_short = (GUEST_RAM_SIZE / 4096u) - guest_ram_pages;
    }
    guest_ram_bytes = guest_ram_pages * 4096u;

    /* The open-bus filler comes from the BONUS POOL, not from RAM_EMU.
     *
     * RAM_EMU headroom past our BSS is a few hundred bytes (see TOOLING.md),
     * and this page is the last thing allocated, so it is the first casualty
     * of any growth in the core -- silently, because the region it backs is
     * only ever PROBED by option-ROM scans. The bonus pool is 150 KB of AXI we
     * claim and do not use, and uncached is irrelevant for a page that is
     * written once and read rarely.
     *
     * ram_malloc() returns NULL rather than overrunning, so a failure here is
     * a missing mapping, not corruption -- but it must still be visible. */
    if (bonus && bonus_sz >= bonus_filler_off + 4096u)
        upper_filler = bonus + bonus_filler_off;
    else
        upper_filler = (uint8_t *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM,
                                               1, 4096);
    upper_filler_ok = upper_filler ? 1 : 0;

    /* The BIOS identification page at 0xFF000 needs REAL, PERSISTENT storage:
     * it is written once and read by every program that identifies the
     * machine, so it cannot alias the open-bus filler. It used to come from
     * x86_map_range()'s page pool -- but that pool is never initialised
     * (x86_mem_pool_init() is called from nowhere), so the request always
     * failed and the page was simply absent. From the bonus pool, like the
     * filler, for the same reasons. */
    if (bonus && bonus_sz >= bonus_biosid_off + 4096u)
        bios_id_page = bonus + bonus_biosid_off;
    else
        bios_id_page = (uint8_t *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM,
                                               1, 4096);

    /*
     * The .dsk sector cache, from the AHB HEAP -- not from the bonus pool.
     *
     * MEASURED (tier 2, TOPBENCH): every disk_read is for ONE sector, and each
     * one costs the firmware an fopen + an fseek that walks the .dsk's cluster
     * chain from byte zero (FF_USE_FASTSEEK is 0) before a single byte of the
     * guest's data moves. The cost is per-CALL, so the fix is to make fewer,
     * larger calls -- which is what a window of read-ahead is.
     *
     * AHB (GW_MEM_AHB) is D2 SRAM. This is a disk staging buffer, and D2 is
     * the only SRAM DMA1/DMA2 can reach, so it is where the buffer must live
     * if SPI1's polled transfer ever becomes a DMA one -- which is the
     * asynchronous-completion fix STATUS lists as the deeper answer to the
     * stutter. It is also the ONLY ABI pool with a real free(); ITC/RAM/DTC
     * are bump allocators that can never hand anything back.
     *
     * x86_disk_cache_ok is the witness: a refused allocation here is not a
     * fault, the reads simply go straight to the card again, and the ONLY
     * symptom is the stutter this was built to remove. That is precisely the
     * silent-allocation-failure shape this project keeps getting bitten by --
     * and the AHB heap is SHARED with the firmware's own newlib allocations,
     * so unlike a bump pool its free space is not knowable from the link map.
     */
    {
        /* DEGRADE, do not vanish. The full size failed on the device -- the AHB
           heap is shared with the firmware's newlib, so 64 KB was simply not
           there -- and a NULL here disables the cache entirely, which is SLOWER
           than before it existed: every read goes to the backend and re-walks
           the file. Halve until something fits; a 16 KB cache is worth far more
           than none. x86_disk_cache_bytes says what we actually got. */
        /* AND LEAVE THE SOUND BLASTER ITS 8 KB. The card's output ring and
           its direct-DAC FIFO (x86_io.c, 4 KB each) are taken LATER, at the
           title's first transfer, from this same heap -- after the stdio
           buffers of the pagefile and the second .dsk handle. Taking "what
           fits" here left them a remainder that varied by title: Another
           World lost its FIFO when the ring came first, and Dune II (xms on,
           so one more fopen) lost the ring, which mutes every transfer and
           took its intro voices (device, 2026-11-04). So 12 KB stays free.
           That costs WHOLE WINDOWS, not a halving: 598b92c halved 64 -> 32 KB,
           which x86_disk_cache_init() then refused outright (it took exactly
           four windows), so the device most likely ran with NO cache -- and
           the talkies' voices got their clicks back. A zero answer from an
           older firmware keeps the full size. */
#if X86_FLASH_TIER
        ft_index_hold(abi);             /* the firmware's, before "what fits" */
#endif
        uint32_t ahb_free = (uint32_t)abi->mem_ctl(GW_MEM_OP_FREE_SIZE,
                                                   GW_MEM_AHB, 0, 0);
        const uint32_t win = X86_DISK_WINDOW_SECTORS * 512u;
        void *dc = NULL;
        uint32_t want = X86_DISK_CACHE_BYTES;
        if (ahb_free && ahb_free < want + 12288u)
            want = ahb_free > 12288u ? ((ahb_free - 12288u) / win) * win : 0u;
        while (!dc && want >= 2u * win) {
            /* 8 bytes more for each page of it: lent to the guest it is frames
               of 4,104 (ahb_lend), and without them the last one is lost. */
            const uint32_t slack = want / X86_PG_SIZE * X86_PG_SLACK;
            disk_cache_got = want;
            if (!ahb_free || ahb_free >= want + slack + 12288u)
                disk_cache_got += slack;
            dc = (void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_AHB, 1, disk_cache_got);
            if (!dc)
                want -= win;
        }
        disk_cache_mem = (uint32_t)(uintptr_t)dc;
        x86_disk_cache_bytes = dc ? want : 0;
        x86_ahb_free = (uint32_t)abi->mem_ctl(GW_MEM_OP_FREE_SIZE, GW_MEM_AHB, 0, 0);
    }

    /*
     * The VGA mode 13h aperture: 64 KB of REAL storage behind guest
     * 0xA0000-0xAFFFF, from the bonus pool -- the 64 KB the sector cache just
     * vacated, plus room to spare.
     *
     * It must be AXI and it must be CACHED. The blitter reads all 64,000
     * displayed bytes every frame and the guest writes them a byte at a time,
     * and references/8086tiny/docs/video/12-vga13-direct-scanout.md prices
     * emulated VRAM behind a strongly-ordered region at ~5.4-6.5 cycles per
     * guest byte store -- 4x the blit it would save. The bonus pool qualifies:
     * the firmware's mpu_set_lcd_pool_uncached_range() covers only the 154 KB
     * LUT8 framebuffer footprint and leaves the bonus area Normal cacheable,
     * in those words. (The older comment above about VRAM avoiding the bonus
     * pool because it is "uncached" was mistaken; it is kept in RAM_EMU only
     * because it already fits there.)
     *
     * 64 KB, not 64,000: 0xA0000-0xAFFFF is sixteen whole 4 KB fold pages, so
     * the mapping needs no partial page and no special case against the
     * open-bus filler that aliases the rest of the upper megabyte.
     */
    /* Per-BLOCK guards, not one guard on the whole map: the palette now sits
       at the top of the pool, so testing against BONUS_USED would refuse the
       aperture on any firmware whose bonus pool came back a byte short. Each
       block is placed if its own extent fits and reported if it does not. */
    /* DTCM FIRST, arena as the fallback. dtcm_state_init() took the block; if
       the pool refused it, x86_vga_aperture_dtcm_fail is already 1 and the
       arena claim below is the old behaviour, unchanged -- a slower aperture
       and one fewer Mode Y page, but a picture. */
    /* (claimed above, before CGA: see the arena's loan) */
    vga_aperture_ok = vga_aperture ? 1 : 0;

    if (guest_vram) {
        /* The CLUT the LCD scans out through. LUT8 gives 256 entries; CGA
         * mode 4 uses four and the palette registers pick which. */
        /* ARGB8888; lcd_set_clut() caps the count at 32 and reads 32-bit
         * entries. All THIRTY-TWO are pushed, not four and not sixteen.
         *
         * Mode 4 uses only entries 0-3, but text attributes index the whole
         * CGA palette, and pushing four left 4-15 holding whatever retro-go's
         * menu had -- so every bright or coloured attribute drew in a stale
         * colour or in black.
         *
         * Sixteen is not enough either, for a reason that is invisible until
         * someone opens retro-go's menu: lcd_set_clut() writes a darkened twin
         * of entry i at `count + i`, but the overlay reaches those twins by
         * OR-ing LCD_DARKEN_BIT = 0x20 into each framebuffer byte, a fixed
         * +32. The two only agree at count == 32. At 16 the twins sat at 16-31
         * while the overlay read 32-47, which are zeros, so the menu dimmed
         * the game to solid black. Pushing 32 also gives the anti-aliased text
         * renderer the eight four-entry blocks it allocates per frame. */
        /* (x86_video_init() has filled it: app_init_once()) */
        abi->lcd_set_clut(core_clut, CORE_CLUT_ENTRIES);
        cga_clut_dirty = 0;
    }

    core_ready = (core_dtcm_ok && guest_ram && guest_vram) ? 1 : 0;

    /* SAY IT OUT LOUD. RAM_EMU starvation has been diagnosed as something else
     * three times in one session, every time because its signature is a BLACK
     * SCREEN: guest_ram comes back NULL, core_ready stays 0, the frame loop
     * paints nothing, and every other counter (core_dtcm_ok, pgf_result,
     * x86_xms_total_kb) still reads healthy. A shortfall that does NOT reach
     * zero is just as quiet and not cosmetic either -- guest_ram_pages != 160
     * is what makes the NOR snapshot refuse every attempt with
     * nor_snap_result=2.
     *
     * So the pool reports itself at boot, by name, in the retro-go log,
     * whatever happened. Reading a counter requires knowing to look; a line in
     * the log does not. Cost is a handful of bytes of .rodata and no runtime
     * path -- this runs once, at load. */
    printf("DOS: guest RAM %u/%u frames (%u short), %u B free at claim, "
           "stride %u\n",
           (unsigned)guest_ram_pages, (unsigned)(GUEST_RAM_SIZE / 4096u),
           (unsigned)guest_ram_pages_short,
           (unsigned)guest_ram_free_at_claim, (unsigned)X86_PG_STRIDE);
    if (!guest_ram)
        printf("DOS: *** RAM_EMU STARVED: guest RAM claim = NULL. The black "
               "screen IS this. Shrink RAM_EMU (nm __CORE_BSS_END__).\n");
#if X86_NOR_SNAP
    else if (guest_ram_pages_short)
        printf("DOS: *** RAM_EMU SHORT %u frame(s); NOR snapshot disabled. "
               "Shrink RAM_EMU (nm __CORE_BSS_END__).\n",
               (unsigned)guest_ram_pages_short);
#endif
    /* Without X86_NOR_SNAP a short pool is only fewer frames for the pager,
       and that is the line above. It cost nothing measurable: Pinball
       Illusions in play read 47.8-48.2 fps at 151 frames and 48.4-48.7 with
       the pool held at 144 (X86_POOL_CAP, console 2026-12-13); WOLF3D read
       the same at 156 and 157. The "*** SHORT" alarm sent a session after
       it for nothing. */
    if (!core_dtcm_ok)
        printf("DOS: *** DTCM claim FAILED (core_dtcm_ok=0).\n");
    if (!guest_vram)
        printf("DOS: *** guest VRAM claim FAILED.\n");
#if X86_OPL_BENCH
    /* MEASUREMENT BUILD ONLY: hold the FM chip at its worst case for the whole
       run so x86_opl_frame_cycles is a BOUND and not a sample of whatever the
       title happened to be playing. Never ship at 1 -- it drowns the title. */
    x86_opl_bench_all_on();
#endif

    itcm_sum_pre_bench = itcm_sum();
    itcm_byte_120_pre = itcm_byte_120();

    /* The benchmark is NOT run automatically. It faults, the device reboots,
     * and the reboot wipes the very globals we need to read -- so polling from
     * the host races a reset. Staying alive here makes the checkpoints
     * readable; the host triggers the run deliberately via run_benchmark_flag. */

    mount_guest_disk();
    /* BEFORE emulator_loop(), which calls cpu_profile_init() and then
       guest_reset() -- and guest_reset() is where the XMS and EMS backing is
       chosen and the first slice is sized. A setting applied after the machine
       is up takes effect at some later, unpredictable moment; see the comment
       on settings_load(). It needs dsk_path, so it cannot move above
       mount_guest_disk(), and it must not move below emulator_loop(), which
       never returns. */
    settings_load();
    /* The CD image, once the .cfg has named it: drive D: (x86_cd.h). */
    if (x86_mod_cd)
        cd_mount_image();
    emulator_loop(abi);
}

/*
 * Set the guest up in real mode with conventional RAM mapped flat, VRAM at the
 * video aperture, and the demo program at 0000:0100.
 */
static uint32_t pgf_us(uint32_t cycles);
/*
 * ONE CARD COMMAND PER TRANSFER (reads 2026-12-03, writes 2026-12-17).
 *
 * abi->fread is the firmware's newlib-nano stdio, and a stream there has a
 * 1 KB buffer: a 4 KB page was read as FOUR 1 KB f_read()s, four card commands
 * of two sectors each, and written the same way. The card never did better
 * than ~1.5 MB/s at any request size, and that is why.
 *
 * So for the length of one call the stream's buffer IS the caller's memory:
 * the refill (or the flush) is then a single f_read()/f_write() of the whole
 * transfer, straight to or from where it belongs, with no copy. The stream's
 * own buffer is put back before returning -- fclose() frees it, and must find
 * the pointer it allocated.
 * Every caller seeks first; a read-only stream whose fseek() already read up
 * to the next 1 KB boundary has those bytes taken first.
 *
 * It leans on newlib's FILE layout (_p, _r, _w, _flags, _bf), which has not moved
 * in decades and is the same in nano; X86_SD_DIRECT=0 builds it out.
 *
 * THE WRITES WERE BLAMED FOR TWO WEEKS AND ARE SOUND. From 2026-12-03 they
 * stayed on stdio's own path, because with one f_write() per page MONKEY.dsk
 * died at ~4.8-5.0 M instructions in 1-3 of every 12 launches, and with four
 * it never did: it read as a write that corrupts. It does not. On the console
 * 5,600 pages written each way to random slots all read back right
 * (X86_SDW_STRESS), and Monkey died with every page it had read back verified:
 * the game ends ITSELF, "run-time error R6003 - integer divide by 0", when its
 * speed calibration counts too far in one timer tick. A faster write only made
 * the frame before that calibration short enough for our tick plan to
 * misjudge the rate -- see TICK_CAL_KIPS, which is the fix. 4 KB: 11.3 ms as
 * four commands, 3.5 ms as one; Doom from launch to its title 41-45 s -> 20-25.
 */
#ifndef X86_SD_DIRECT
#define X86_SD_DIRECT 1
#endif
#if X86_SD_DIRECT
X86_UC_TEXT(sd_fread) static size_t sd_fread(void *buf, size_t n, FILE *f)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    unsigned char *base = f->_bf._base, *p = (unsigned char *)buf;
    int size = f->_bf._size;
    size_t done = 0;

    /* Not for a transfer smaller than the stream's buffer -- a run of small
       sequential reads is what that buffer is good at, and each would become
       a card command of its own. And not when the stream already holds as
       much read-ahead as this transfer wants. */
    if (n < (size_t)size || !base || (size_t)f->_r >= n)
        return abi->fread(buf, 1, n, f);
    if (f->_r) {
        done = (size_t)f->_r;
        memcpy(p, f->_p, done);
        f->_r = 0;
    }
    f->_bf._base = f->_p = p + done;
    f->_bf._size = (int)(n - done);
    done += abi->fread(p + done, 1, n - done, f);
    f->_bf._base = f->_p = base;
    f->_bf._size = size;
    f->_r = 0;
    return done;
}
#else
#define sd_fread(dst, n, f)  (gw_firmware_abi()->fread((dst), 1, (n), (f)))
#endif
#ifndef X86_SD_WRITE4K
#define X86_SD_WRITE4K X86_SD_DIRECT    /* 0: stdio's own path, an A/B arm; 1: whole on SPI1; 2: whole on any mount */
#endif
#if X86_SD_WRITE4K
/* The write: the page is handed over as a FULL stream buffer and fflush() does
   the rest, so nothing is copied and nothing is stored through `buf` (nano's
   fwrite() would put each byte back where it read it). stdio's own path stays
   for less than a buffer, for a stream that has no buffer yet or holds bytes,
   and for a page read in place from external flash: where the card shares the
   flash's pins, the flash is off the bus while the card is written. Every
   caller seeks first and checks the count.

   ONLY ON THE SPI1 MOUNT (2026-12-18). retro-go SD runs the card two ways
   (gw_sdcard.c): Tim Schuerewegen's mod on the SPI1 peripheral, or Yota9's,
   bit-banged over the external flash's own OSPI pins. The gain is SPI1's: its
   driver sends the page as one CMD25 instead of four, 3.5 ms against 11.3
   (above). Yota9's driver writes sector by sector (CMD24) whatever the count,
   so a whole page there gains nothing and only keeps the flash off the bus in
   one window four times as long. Nobody has tried it, so there the write keeps
   stdio's 1 KB path, as before 2026-12-17. (Its READS already take such
   windows: one CMD18 burst per call, whole on both mounts since v0.1.0.)
   sdcard_init() tries SPI1 first, and HAL_SPI_MspDeInit switches the clock off
   again when no card answers there; nothing else touches it until sleep or the
   return to the launcher. So RCC_APB2ENR.SPI1EN is set exactly while the card
   is mounted on SPI1; the firmware ABI does not export sdcard_hw_type. Read at
   every write: one load against a 3.5 ms card command.
   The register is RCC + 0x150 on the H7B0: the firmware's HAL_SPI_MspInit sets
   the bit there, and CMSIS's "offset 0xF0" comment is the H743's. The console
   read 0x00401001 at both (2026-12-16 and 17); 0xF0 is an undocumented alias.
   gwemu models APB2ENR at 0xF0 and drops writes to 0x150, so it never shows
   the bit and tier 2 takes stdio's path; X86_SD_WRITE4K=2 sends the page whole
   on any mount, gwemu included. */
#define X86_RCC_APB2ENR (*(volatile const uint32_t *)0x58024550u)   /* RCC 0x58024400 + 0x150 (H7B0) */
#define X86_RCC_SPI1EN  (1u << 12)
/* The last write that could go whole (bigger than the stream's buffer, from
   RAM, the stream empty): 1 = sent whole; 2 = stdio's path, not SPI1; 0 = none
   yet. */
X86_UC_BSS(x86_sd_mount) volatile uint32_t x86_sd_mount;
X86_UC_TEXT(sd_fwrite) static size_t sd_fwrite(const void *buf, size_t n, FILE *f)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    unsigned char *base = f->_bf._base;
    int size = f->_bf._size, rc;

    if (n <= (size_t)size || !base || f->_p != base || (uintptr_t)buf >= 0x90000000u)
        return abi->fwrite(buf, 1, n, f);
#if X86_SD_WRITE4K == 1
    if (!(X86_RCC_APB2ENR & X86_RCC_SPI1EN)) {
        x86_sd_mount = 2;
        return abi->fwrite(buf, 1, n, f);
    }
#endif
    x86_sd_mount = 1;
    f->_flags = (short)((f->_flags & ~(__SRD | __SEOF)) | __SWR);
    f->_bf._base = (unsigned char *)(uintptr_t)buf;
    f->_bf._size = (int)n;
    f->_p = f->_bf._base + n;
    f->_r = f->_w = 0;
    rc = abi->fflush(f);
    f->_bf._base = f->_p = base;
    f->_bf._size = f->_w = size;
    return rc == 0 ? n : 0u;
}
#else
#define sd_fwrite(src, n, f) (gw_firmware_abi()->fwrite((src), 1, (n), (f)))
#endif
/* The folder mount's reads take the same one-command path (x86_hostio.c):
   with plain fread a 5,000-byte game-file read was five 1 KB card commands,
   and Kyrandia's loader is a long run of exactly those. */
size_t x86_sd_fread(void *buf, size_t n, void *f)
{
    return sd_fread(buf, n, (FILE *)f);
}

static void pgf_acc(volatile uint32_t *total, volatile uint32_t *worst,
                    uint32_t cycles);
/* The folder mount's card time (x86_hostio.c), charged like a .dsk read: it
   goes into io_block_us, so a frame spent waiting on a game file does not
   cut the guest's slice. Uncharged, Kyrandia's load (one file read per XMS
   move) ran ~10% longer than from the .dsk -- same card time, fewer guest
   instructions per frame. */
volatile uint32_t hostfs_us = 0;
void x86_hostio_charge(uint32_t cycles)
{
    pgf_acc(&hostfs_us, NULL, cycles);
}

/* ===========================================================================
 * THE CD IMAGE behind drive D: (x86_cd.h). `[cd] image = ` names a .iso, a raw
 * .bin, or the .cue that names the .bin; a relative name is looked for beside
 * the .dsk. One handle, held open; a read at the position the last one ended
 * skips the fseek, which matters because the firmware's fseek walks the
 * cluster chain from the start of the file (FF_USE_FASTSEEK 0) and a CD image
 * is hundreds of MB. All of it is CD-module code (X86_CD_TEXT).
 *
 * cd_us_seek / cd_us_read / cd_seeks split the cost on the console, the way
 * dsk_us_* does for the .dsk.
 */
static FILE *cd_fp;
static uint32_t cd_fpos;
volatile uint32_t cd_us_seek, cd_us_read, cd_seeks, cd_errors;
static volatile uint32_t cd_seek_us_worst, cd_read_us_worst;
volatile int32_t x86_cd_mount_rc = 1;       /* 1 = none asked; 0 mounted; <0 why not */

X86_CD_TEXT(cd_image_read) static int cd_image_read(uint32_t off, void *dst, uint32_t n)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    int rc = -1;
    if (!cd_fp)
        return -1;
    X86_ZONE_ENTER(X86_ZONE_DISK);
    uint32_t t0 = DWT_CYCCNT;
    if (off == cd_fpos || abi->fseek(cd_fp, (long)off, SEEK_SET) == 0) {
        uint32_t t1 = DWT_CYCCNT;
        if (off != cd_fpos) {
            cd_seeks++;
            pgf_acc(&cd_us_seek, &cd_seek_us_worst, t1 - t0);
        }
        if (sd_fread(dst, n, cd_fp) == n)
            rc = 0;
        pgf_acc(&cd_us_read, &cd_read_us_worst, DWT_CYCCNT - t1);
    }
    X86_ZONE_EXIT();
    cd_fpos = rc == 0 ? off + n : 0xFFFFFFFFu;
    if (rc != 0)
        cd_errors++;
    return rc;
}

/* The title's folder, C:: /roms/dos/DOOM.dos -> /dos/DOOM. */
static void title_root(char *root, size_t cap)
{
    const char *b = strrchr(dsk_path, '/');
    b = b ? b + 1 : dsk_path;
    size_t n = 5;
    memcpy(root, "/dos/", 5);
    while (*b && *b != '.' && n < cap - 1)
        root[n++] = *b++;
    root[n] = 0;
}

/* `name` resolved against the folder of `base` (a path with a '/'), unless it
   is rooted. 0 when it fits. */
X86_CD_TEXT(cd_join) static int cd_join(char *out, size_t cap, const char *base, const char *name)
{
    size_t dir = 0, nl = strlen(name);
    if (name[0] != '/') {
        for (size_t i = 0; base[i]; i++)
            if (base[i] == '/')
                dir = i + 1;
    }
    if (dir + nl + 1 > cap)
        return -1;
    memcpy(out, base, dir);
    memcpy(out + dir, name, nl + 1);
    return 0;
}

/* The .bin a .cue's first FILE line names, joined to the .cue's folder. */
X86_CD_TEXT(cd_cue_bin) static int cd_cue_bin(const char *cue, char *out, size_t cap)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char buf[512], name[96];
    FILE *f = abi->fopen(cue, "rb");
    if (!f)
        return -2;
    size_t n = abi->fread(buf, 1, sizeof(buf) - 1, f);
    abi->fclose(f);
    buf[n] = 0;
    for (char *p = buf; *p; p++) {
        if ((p == buf || p[-1] == '\n' || p[-1] == ' ' || p[-1] == '\t')
            && (p[0] | 32) == 'f' && (p[1] | 32) == 'i' && (p[2] | 32) == 'l'
            && (p[3] | 32) == 'e' && p[4] == ' ') {
            p += 5;
            while (*p == ' ')
                p++;
            char end = ' ';
            if (*p == '"') { end = '"'; p++; }
            size_t k = 0;
            while (*p && *p != end && *p != '\r' && *p != '\n' && k < sizeof(name) - 1)
                name[k++] = *p++;
            name[k] = 0;
            /* A .cue written on Windows may name the file with a folder. */
            const char *b = name;
            for (const char *q = name; *q; q++)
                if (*q == '\\' || *q == '/')
                    b = q + 1;
            return cd_join(out, cap, cue, b);
        }
    }
    return -3;
}

#define CD_PATH 160
/* The image to open for the `image =` setting: 0, or the mount's error code.
   Shared by the mount and by the reopen after the console sleeps (below). */
X86_CD_TEXT(cd_image_path) static int cd_image_path(const char *img, char *path)
{
    char bin[CD_PATH];
    size_t l;
    /* The image belongs in the title's folder, beside its files: `image =
       DARK.ISO` or `imgmount d C:\CD\DARK.ISO` is looked for in C: first --
       the path as given, then the bare name -- and only then beside the
       launcher in /roms/dos. A rooted name
       (`/...`) is used as it is. */
    {
        const char *base = img;
        for (const char *q = img; *q; q++)
            if (*q == '/')
                base = q + 1;
        int found = 0;
        if (img[0] != '/') {
            char root[48];
            title_root(root, sizeof(root));
            size_t rl = strlen(root);
            root[rl] = '/';
            root[rl + 1] = 0;
            if (cd_join(path, CD_PATH, root, img) == 0 && hostio_stat(path, NULL) == 1)
                found = 1;
            else if (base != img && cd_join(path, CD_PATH, root, base) == 0
                     && hostio_stat(path, NULL) == 1)
                found = 1;
        }
        if (!found && cd_join(path, CD_PATH, dsk_path,
                              img[0] == '/' ? img : base) != 0)
            return -1;
    }
    l = strlen(path);
    if (l > 4 && path[l - 4] == '.' && (path[l - 3] | 32) == 'c'
        && (path[l - 2] | 32) == 'u' && (path[l - 1] | 32) == 'e') {
        int rc = cd_cue_bin(path, bin, sizeof(bin));
        if (rc != 0)
            return rc;
        strcpy(path, bin);
    }
    return 0;
}

X86_CD_TEXT(cd_mount_image) static void cd_mount_image(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char path[CD_PATH];
    const char *img = x86_settings_str(X86_STR_CD);
    int rc;

    if (!x86_mod_cd || !img[0])
        return;
    if (cd_fp) {
        abi->fclose(cd_fp);
        cd_fp = NULL;
    }
    x86_cd_unmount();
    rc = cd_image_path(img, path);
    if (rc != 0) {
        x86_cd_mount_rc = rc;
        return;
    }
    cd_fp = abi->fopen(path, "rb");
    cd_fpos = 0xFFFFFFFFu;
    if (!cd_fp) {
        x86_cd_mount_rc = -4;
        return;
    }
    x86_cd_mount_rc = x86_cd_mount(cd_image_read, 3) == 0 ? 0 : -5;
}

/* The same image again, mounted as it was: after the console slept, which
   closed every file (x86_sleep_files below). */
X86_CD_TEXT(cd_reopen) static void cd_reopen(void)
{
    char path[CD_PATH];
    if (cd_fp || cd_image_path(x86_settings_str(X86_STR_CD), path) != 0)
        return;
    cd_fp = gw_firmware_abi()->fopen(path, "rb");
    cd_fpos = 0xFFFFFFFFu;
}

/* ===========================================================================
 * THE PAGEFILE -- the pager's FILE tier, and the last missing link.
 *
 * x86_pager.h is explicit that this belongs HERE and not in the pager: the ABI
 * lives in src/main.c so the whole eviction mechanism can be driven at tier 1
 * against a plain RAM buffer (tests/main.c's pgf_read/pgf_write), with no card,
 * no FatFs and no firmware. This is the same two functions over real storage.
 *
 * `slot` IS the guest page number -- the mapping is direct, so there is no
 * allocator and no free list, and a slot is simply `slot * 4096` bytes into the
 * file. 640 KB of guest space is a 640 KB file at most, and it is sparse in
 * practice because only pages that were genuinely modified and then evicted are
 * ever written.
 *
 * ONE HANDLE, HELD OPEN, SHARED WITH XMS -- and that is a correction, not a
 * preference. This used to be OPEN-PER-CALL, on the stated grounds that
 * "holding a FILE* across a guest frame would pin a FatFs handle and its
 * sector buffer for the life of the title". Both halves of that were false on
 * this build:
 *
 *   - The sector buffer is not pinned. The firmware builds FatFs with
 *     FF_FS_TINY 1 (references/.../porting/lib/FatFs/ffconf.h:227), so a FIL
 *     carries NO private window -- it shares FATFS.win. A held handle costs
 *     the FIL struct and nothing else.
 *   - The handle was already held ANYWAY. xms_open() below has held a second
 *     FILE* on THIS EXACT FILE since the XMS work landed, and WOLF3D takes the
 *     XMS path unprompted. So the cost was being paid AND the per-slot fopen
 *     was being paid on top of it.
 *
 * That second point was also a live CORRECTNESS bug, not just a cost. The
 * firmware builds with FF_FS_LOCK 0 (ffconf.h:266), so nothing refuses a
 * duplicated open, and FatFs prohibits opening a file twice when either handle
 * writes. Every WOLF3D level load had the pager writing x86page.swp through
 * one handle while XMS held another open on it.
 *
 * What the open actually cost, and why it dominated a level load: fopen ->
 * f_open is a directory walk with LFN on; fseek -> f_lseek with
 * FF_USE_FASTSEEK 0 (ffconf.h:37) walks the cluster chain from byte zero,
 * reading FAT sectors as it goes; and fclose -> f_sync writes the FAT back and
 * updates the directory entry, which is two SD WRITES before the 4 KB of page
 * data is even counted. The 4 KB was never the expensive part.
 *
 * The same A/B was already run on the XMS side of this file and is recorded
 * below: fopen per operation cost WOLF3D 31% of its frame rate, and holding
 * the handle cut that to 4%. The pager was paying the identical toll 36 times
 * at a level load. x86_pg_wb_opens still counts writebacks and
 * x86_pg_wb_us_worst still says what one costs; `xms_opens` is now the witness
 * for the WHOLE file -- it is 1 for a run, and if it ever climbs with the
 * writeback count, this reverted.
 *
 * Ordering is unchanged and there is no queue: every writeback is still
 * synchronous and still completes before the frame it came from is reused, so
 * a page can never be read back before its write has landed. Reads and writes
 * share one handle, which is what makes that true through the buffering as
 * well -- a page written and immediately refilled is served from the same
 * FatFs window rather than from a stale sector under a second handle.
 *
 * Nothing needs an f_sync. The file is truncated at every guest reset and no
 * slot is ever read before this run wrote it, so what reaches the card after a
 * crash is not a property anything depends on.
 *
 * The file lives next to the .dsk, the one directory this core has demonstrated
 * it can write (the disk write-back path opens the image there "r+b" and the
 * NOR snapshot places its placeholder there). It is TRUNCATED at every guest
 * reset: slots are guest page numbers, so a previous title's page 37 would sit
 * exactly where this title's page 37 goes. Nothing can read it -- a page is
 * only fetched from FILE tier after this run wrote it -- but a stale 640 KB of
 * another game's memory on the card is not a thing to leave lying around.
 */
volatile uint32_t pgf_ready  = 0;   /* 1 once the file exists and is writable  */
volatile uint32_t pgf_result = 0;   /* why not, if not; see PGF_* below        */
volatile uint32_t pgf_reads  = 0;   /* slots read back                         */
volatile uint32_t pgf_writes = 0;   /* slots written                           */
volatile uint32_t pgf_errors = 0;   /* I/O that did not land                   */

#define PGF_OK          1
#define PGF_NO_PATH     2
#define PGF_NO_CREATE   3

static char pgf_path[sizeof(dsk_path) + 16];
/* XMS's own file, beside the pagefile (see xms_file()). */
static char xms_path[sizeof(dsk_path) + 16];
static FILE *xms_fp;
static uint32_t xms_high;           /* bytes: the largest offset+len written */

/*
 * THE one handle on x86page.swp. The pager and XMS share it; see the header
 * above for why there is exactly one and not two, and why it is held.
 * `xms_opens` counts the fopen and is the witness that it stayed at one.
 */
static FILE *pgf_fp;
extern volatile uint32_t xms_opens;
extern volatile uint32_t xms_file_errors;
static void pgf_close_file(void);
static void ft_open(void);
static void ft_bar(unsigned pct);    /* below fb_single */

/*
 * WHERE A PAGEFILE WRITE ACTUALLY SPENDS ITS TIME.
 *
 * x86_pg_wb_us_worst measured 433,509 us for ONE 4 KB write on silicon, against
 * 23,531 us for an ordinary sector read -- 20-80x, and GROWING over a session.
 * A single number cannot say which of fopen / fseek / fwrite that is, and the
 * three have completely different fixes (a held handle, the cluster-chain walk,
 * the card itself). These split it, so the next run localises it instead of
 * arguing about it.
 *
 * fseek is the one to read first: the firmware builds FF_USE_FASTSEEK 0, so
 * f_lseek walks the cluster chain from byte zero on EVERY call, and a seek past
 * EOF in write mode ALLOCATES the intervening clusters -- which is the only
 * candidate on the list that grows with offset and with session length.
 *
 * _total is what attribution needs (a worst-case cannot be divided into a frame
 * budget); _worst is what says whether the cost is a tail or a constant.
 */
volatile uint32_t pgf_us_open  = 0;
volatile uint32_t pgf_us_seek  = 0;
volatile uint32_t pgf_us_write = 0;
volatile uint32_t pgf_us_read  = 0;
volatile uint32_t pgf_seek_us_worst  = 0;
volatile uint32_t pgf_write_us_worst = 0;

/*
 * ALLOCATING vs IN-PLACE -- the split that says WHICH of the two candidate
 * stories is true, and it is the only one the totals above cannot separate.
 *
 * A write whose offset is at or past the file's high-water mark has to make the
 * cluster chain longer: create_chain() searches the FAT for a free cluster and
 * writes the FAT back, and when the offset is far past EOF f_lseek stretches
 * the chain over the WHOLE hole first. A write below the high-water mark
 * touches an already-allocated cluster and is just data.
 *
 * If the allocating writes are the expensive ones, the fix is to stop making
 * holes (a dense, append-ordered slot map). If both cost the same, the cost is
 * the card's random-write behaviour and no amount of layout will move it.
 */
volatile uint32_t pgf_ext_writes    = 0;   /* at/past the high-water mark */
volatile uint32_t pgf_inp_writes    = 0;   /* below it -- pure data */
volatile uint32_t pgf_high_water    = 0;   /* bytes, the largest offset+len */

extern volatile uint32_t x86_disk_cycles_per_us;

/* Cycles -> us against the SAME calibration x86_pg_wb_us_worst uses, so the
   split adds up to the total the pager reports rather than to a second scale. */
static uint32_t pgf_us(uint32_t cycles)
{
    uint32_t per_us = x86_disk_cycles_per_us;
    return per_us ? (cycles / per_us) : 0u;
}

/*
 * EVERY BLOCKING SD ROUND TRIP, in one number. pgf_acc() is already the place
 * the pagefile, the .dsk and (since this) XMS charge their time, so it is the
 * one place to add it up. The slice regulator subtracts the part that fell
 * inside the guest's slice -- see io_block_us_at_exec in the frame loop.
 */
volatile uint32_t io_block_us = 0;

static void pgf_acc(volatile uint32_t *total, volatile uint32_t *worst,
                    uint32_t cycles)
{
    uint32_t us = pgf_us(cycles);
    *total += us;
    io_block_us += us;
    if (worst && us > *worst)
        *worst = us;
}

/* The shared handle, opened on first use. NULL means the file is not usable;
   every caller must check, exactly as they checked the per-call fopen. */
static FILE *pgf_file(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    if (!pgf_ready)
        return NULL;
    if (pgf_fp)
        return pgf_fp;
    X86_ZONE_ENTER(X86_ZONE_DISK);
    uint32_t t0 = DWT_CYCCNT;
    pgf_fp = abi->fopen(pgf_path, "r+b");
    pgf_acc(&pgf_us_open, NULL, DWT_CYCCNT - t0);
    X86_ZONE_EXIT();
    if (!pgf_fp) { xms_file_errors++; return NULL; }
    xms_opens++;
    return pgf_fp;
}

#if X86_PGF_BENCH
/*
 * WHAT A 4 KB PAGEFILE WRITE IS MADE OF, measured against the card itself.
 *
 * The counters above already settled that it is NOT the cluster-chain walk:
 * KEEN4 on silicon wrote 86 pages of which 85 landed in already-allocated
 * clusters, and those still cost 47 ms mean / 405 ms worst while every seek
 * together came to 340 ms. So the cost is in f_write, and the only things that
 * can be varied from THIS side of the ABI are how many bytes per call and
 * where they land. These arms vary exactly that and nothing else.
 *
 * Source bytes come from intflash (0x08000000): 32 KB of guaranteed-readable
 * memory at a point in the boot where no buffer that big exists yet.
 *
 * ~1 s at title load, and it TRUNCATES the file again afterwards, so it can
 * only ever be a build flag.
 */
volatile uint32_t pgfb_grow4k    = 0;   /* 8 x 4 KB, each extending the file  */
volatile uint32_t pgfb_inplace4k = 0;   /* 8 x 4 KB, sequential, allocated    */
volatile uint32_t pgfb_inplace1k = 0;   /* 32 x 1 KB over the same 32 KB      */
volatile uint32_t pgfb_inplace512= 0;   /* 64 x 512 B over the same 32 KB     */
volatile uint32_t pgfb_inplace32k= 0;   /* 1 x 32 KB -- the batching question */
volatile uint32_t pgfb_random4k  = 0;   /* 8 x 4 KB, scattered, allocated     */
volatile uint32_t pgfb_read4k    = 0;   /* 8 x 4 KB reads, for scale          */
/* ORDERING CONTROLS. The first arm runs on a freshly truncated file with an
   idle card, so "extending is cheaper" could just as well be "first is
   cheaper". These repeat both shapes at the END, after ~2 s of traffic. */
volatile uint32_t pgfb_grow4k_late = 0;   /* 24 x 4 KB extending, run LAST    */
volatile uint32_t pgfb_inplace_late = 0;  /* 8 x 4 KB in-place, run last-1    */

#define PGFB_SRC ((const void *)0x08000000u)

static uint32_t pgf_bench_run(FILE *f, uint32_t off, uint32_t chunk,
                              uint32_t count, uint32_t stride, int read)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    static uint8_t sink[1024];
    uint32_t t0 = DWT_CYCCNT;
    for (uint32_t i = 0; i < count; i++) {
        if (abi->fseek(f, (long)(off + i * stride), SEEK_SET) != 0)
            break;
        if (read) {
            uint32_t left = chunk;
            while (left) {
                uint32_t n = left > sizeof(sink) ? sizeof(sink) : left;
                if (abi->fread(sink, 1, n, f) != n) break;
                left -= n;
            }
        } else if (abi->fwrite(PGFB_SRC, 1, chunk, f) != chunk) {
            break;
        }
    }
    return pgf_us(DWT_CYCCNT - t0);
}

static void pgf_bench(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE *f = pgf_file();
    if (!f)
        return;
    X86_ZONE_ENTER(X86_ZONE_DISK);
    /* Grow to 96 KB first: every later arm then writes into allocated
       clusters, which is the case the KEEN4 measurement showed the pager is
       actually in, and the scattered arm has somewhere to scatter. */
    pgfb_grow4k     = pgf_bench_run(f, 0, 4096, 24, 4096, 0);
    pgfb_inplace4k  = pgf_bench_run(f, 0, 4096,  8, 4096, 0);
    pgfb_inplace1k  = pgf_bench_run(f, 0, 1024, 32, 1024, 0);
    pgfb_inplace512 = pgf_bench_run(f, 0,  512, 64,  512, 0);
    pgfb_inplace32k = pgf_bench_run(f, 0, 32768, 1, 32768, 0);
    pgfb_random4k   = pgf_bench_run(f, 0, 4096,  8, 4096u * 3u, 0);
    pgfb_read4k     = pgf_bench_run(f, 0, 4096,  8, 4096, 1);
    pgfb_inplace_late = pgf_bench_run(f, 0, 4096, 8, 4096, 0);
    pgfb_grow4k_late  = pgf_bench_run(f, 98304, 4096, 24, 4096, 0);
    X86_ZONE_EXIT();

    /* Put the file back to empty -- the guest must not inherit any of this. */
    pgf_close_file();
    FILE *t = abi->fopen(pgf_path, "wb");
    if (t) abi->fclose(t);
    pgf_reads = pgf_writes = pgf_errors = 0;
    pgf_us_open = pgf_us_seek = pgf_us_write = pgf_us_read = 0;
    pgf_seek_us_worst = pgf_write_us_worst = 0;
    pgf_ext_writes = pgf_inp_writes = 0;
    pgf_high_water = 0;
    x86_pgf_map_reset();
    xms_opens = 0;
}
#endif  /* X86_PGF_BENCH */

static int pgf_open_file(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    size_t dir = 0;

    pgf_ready = 0;
    /* The shared handle must go before this truncates the file under it. */
    pgf_close_file();
    if (!SIDE_PATH[0]) { pgf_result = PGF_NO_PATH; return -1; }
    for (size_t i = 0; SIDE_PATH[i]; i++)
        if (SIDE_PATH[i] == '/')
            dir = i + 1;
    if (dir + 13 >= sizeof(pgf_path)) { pgf_result = PGF_NO_PATH; return -1; }
    memcpy(pgf_path, SIDE_PATH, dir);
    strcpy(pgf_path + dir, "x86page.swp");

    /* "wb" creates it and truncates whatever was there. Zero length is the
       right starting state: a slot that has never been written is never read,
       so the file only has to grow as far as the highest evicted page. */
    FILE *f = abi->fopen(pgf_path, "wb");
    if (!f) { pgf_result = PGF_NO_CREATE; return -1; }
    abi->fclose(f);
    memcpy(xms_path, SIDE_PATH, dir);
    strcpy(xms_path + dir, "x86xms.swp");
    f = abi->fopen(xms_path, "wb");
    if (!f) { pgf_result = PGF_NO_CREATE; return -1; }
    abi->fclose(f);
    xms_high = 0;
#if X86_FLASH_TIER
    ft_open();
#endif

    pgf_reads = pgf_writes = pgf_errors = 0;
    pgf_us_open = pgf_us_seek = pgf_us_write = pgf_us_read = 0;
    pgf_seek_us_worst = pgf_write_us_worst = 0;
    pgf_ext_writes = pgf_inp_writes = 0;
    pgf_high_water = 0;
    x86_pgf_map_reset();
    pgf_result = PGF_OK;
    pgf_ready = 1;
#if X86_PGF_BENCH
    pgf_bench();
#endif
    return 0;
}

/*
 * THE SLOT RING lives in x86_pgfile.c, and the measurement that forced it is
 * in x86_pgfile.h. Short version: on this card a 4 KB append past EOF costs
 * 12-14 ms and a 4 KB rewrite of recently-written sectors costs 60-67 ms, so a
 * page's slot is no longer its page number -- it comes from a cursor sweeping
 * a ring, and the map remembers where each page's copy went. It is a separate
 * file because this one cannot be driven at tier 1 and that allocator is the
 * part that decides where a guest's bytes end up.
 */

/*
 * Both of these do an ABSOLUTE fseek before every access, which is not
 * decoration: the pager's handle is shared by its own reads and writes (and
 * the savestate), so the file position on entry belongs to whoever ran last.
 * It is also what C requires between a read and a write on the same
 * update-mode stream. XMS has its own file and handle (xms_file()).
 */
/* A LOCKED XMS BLOCK'S ALIAS PAGES (8..16 MB) PAGE TO THE XMS STORE ITSELF.
   Their offset from 8 MB is their byte offset in the store (XMS_LINEAR_BASE ==
   offset 0 of x86xms.swp), which is what makes the alias coherent with AH=0Bh moves.
   The slot ring (x86_pgfile) maps only the low 8 MB and the EMS window, so
   these used to come back "unpageable": the writeback failed, the frame was
   reused anyway, and the page refilled as ZEROES. DOS/4GW keeps its GDT/LDT
   in such a block -- Dark Forces lost descriptors to it and took #GP on a
   zero descriptor (445 x86_pgf_unpageable in one run, 2026-11-05). */
#define XMS_ALIAS_FIRST_PAGE ((8u * 1024u * 1024u) / X86_PG_SIZE)  /* linear 8 MB: XMS offset 0 */
static int xms_read(uint32_t off, void *dst, uint32_t bytes);
static int xms_write(uint32_t off, const void *src, uint32_t bytes);

#if X86_SDW_STRESS
#include "sdw_stress.inc"
#endif
#ifdef X86_GW_STORE
/* TIER 2 ONLY, a test build's (EXTRA_CFLAGS=-DX86_GW_STORE=0x92000000u): gwemu
   takes ~0.1 s for a page of its card, and a DOS/4GW title that swaps never got
   as far as its first picture there. Its external flash is ordinary memory: the
   pagefile and the XMS file go into it. On the console it would be a fault. */
static uint8_t *gw_store(uint32_t off)
{
    static uint8_t clean;
    if (!clean) {
        clean = 1;
        memset((void *)X86_GW_STORE, 0, 10u << 20);
    }
    return (uint8_t *)X86_GW_STORE + off;
}
#define GW_PGF_BASE (8u << 20)          /* the pagefile, behind 8 MB of XMS */
#endif
static int pgf_write(uint32_t page, const void *src)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    int rc = -1;
    FILE *f = pgf_file();

    if (!f)
        return -1;
#if X86_SDW_STRESS
    sdw_stress();
#endif
    if (page >= XMS_ALIAS_FIRST_PAGE)
        return xms_write((page - XMS_ALIAS_FIRST_PAGE) * X86_PG_SIZE, src,
                         X86_PG_SIZE);
    uint32_t slot = x86_pgf_slot_claim(page);
    if (slot == X86_PGF_NO_SLOT) { pgf_errors++; return -1; }

    uint32_t off = slot * X86_PG_SIZE;
    int extending = (off + X86_PG_SIZE > pgf_high_water);
    X86_ZONE_ENTER(X86_ZONE_DISK);          /* ZONES: the card round trip only */
    uint32_t t0 = DWT_CYCCNT;
#ifdef X86_GW_STORE
    uint32_t t1 = t0;
    memcpy(gw_store(GW_PGF_BASE + off), src, X86_PG_SIZE);
    rc = 0;
    (void)abi;
#else
    int sought = abi->fseek(f, (long)off, SEEK_SET);
    uint32_t t1 = DWT_CYCCNT;
    pgf_acc(&pgf_us_seek, &pgf_seek_us_worst, t1 - t0);
    if (sought == 0 && sd_fwrite(src, X86_PG_SIZE, f) == X86_PG_SIZE)
        rc = 0;
#endif
    pgf_acc(&pgf_us_write, &pgf_write_us_worst, DWT_CYCCNT - t1);
    if (extending) pgf_ext_writes++; else pgf_inp_writes++;
    X86_ZONE_EXIT();

    /* The map moves ONLY on success -- see rule 1 in x86_pgfile.h. A failed
       writeback now leaves the page on its previous copy instead of on a slot
       that was half-written over the only one it had. */
    x86_pgf_commit(page, slot, rc == 0);
    if (rc == 0) {
        if (off + X86_PG_SIZE > pgf_high_water)
            pgf_high_water = off + X86_PG_SIZE;
        pgf_writes++;
    } else {
        pgf_errors++;
    }
    return rc;
}

static int pgf_read(uint32_t page, void *dst)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    int rc = -1;
    FILE *f = pgf_file();

    if (!f)
        return -1;
    if (page >= XMS_ALIAS_FIRST_PAGE)
        return xms_read((page - XMS_ALIAS_FIRST_PAGE) * X86_PG_SIZE, dst,
                        X86_PG_SIZE);
    uint32_t slot = x86_pgf_slot_of(page);
    if (slot == X86_PGF_NO_SLOT) {
        /* FILE tier with no slot. The pager only sets FILE tier after a write
           SUCCEEDED, so this is unreachable by construction -- and it is
           counted rather than papered over with zeros, because "the page was
           never written" and "the card failed" must not read the same. */
        pgf_errors++;
        return -1;
    }
    X86_ZONE_ENTER(X86_ZONE_DISK);
    uint32_t t0 = DWT_CYCCNT;
#ifdef X86_GW_STORE
    uint32_t t1 = t0;
    memcpy(dst, gw_store(GW_PGF_BASE + slot * X86_PG_SIZE), X86_PG_SIZE);
    rc = 0;
    (void)abi;
#else
    int sought = abi->fseek(f, (long)(slot * X86_PG_SIZE), SEEK_SET);
    uint32_t t1 = DWT_CYCCNT;
    pgf_acc(&pgf_us_seek, &pgf_seek_us_worst, t1 - t0);
    if (sought == 0 && sd_fread(dst, X86_PG_SIZE, f) == X86_PG_SIZE)
        rc = 0;
#endif
    pgf_acc(&pgf_us_read, NULL, DWT_CYCCNT - t1);
    X86_ZONE_EXIT();
    if (rc == 0) pgf_reads++; else pgf_errors++;
    return rc;
}

/* ===========================================================================
 * THE XMS STORE -- the same file, a range the pager provably cannot reach.
 *
 * x86_xms.h explains why XMS memory is NOT a pager frame and costs the
 * interpreter nothing. What is decided HERE is only where the bytes physically
 * are, and the one property that has to hold is that a guest page and an XMS
 * byte cannot land on the same byte of x86page.swp.
 *
 * Ordinary pager slots stop at 8 MB. Locked XMS linear aliases use the
 * separately-owned 8..16 MB page range, where each page offset matches the
 * same bytes in the XMS store. Nothing has to be copied when guest code writes
 * through an alias.
 *
 * The file is sparse in practice: a slot that was never written is never read,
 * and the same holds for the XMS range -- an unwritten region reads back as a
 * short fread, which xms_read() turns into zeros (that IS what freshly
 * allocated extended memory contains as far as any guest can tell) and counts.
 *
 * ONE OPEN PER TITLE, and it is the SAME open the pager uses -- pgf_file()
 * above. There used to be a second handle here, on this same file, while the
 * pager opened and closed a third per evicted page; see the pagefile header for
 * why that was both slow and, with FF_FS_LOCK 0, unsound.
 */
/*
 * XMS LIVES IN ITS OWN FILE, AT OFFSET 0 (2026-12-02). It used to be the
 * pagefile from byte 8 MB on. The firmware builds FatFs with
 * FF_USE_FASTSEEK 0, so a seek that is not forward of the handle's current
 * cluster walks the cluster chain from the START of the file -- and every XMS
 * move began with one, over at least the 8 MB in front of it. Doom in its
 * demo, console: 617 ms of every second in XMS, 258 ms of it in fseek alone
 * (xms_us_seek). The chain in front of an XMS offset is now the XMS offset.
 */


/* XMS's SD time, through pgf_acc() like every other round trip. It was the
   one blocking path with no timing at all, and WOLF3D's level load is 605 XMS
   moves writing 1,154 KB (console, 2026-11-20). */
volatile uint32_t xms_us_read = 0;     /* fread / fwrite only ...   */
volatile uint32_t xms_us_write = 0;
volatile uint32_t xms_us_seek = 0;     /* ... and the fseek in front */
volatile uint32_t xms_bytes_read = 0;
volatile uint32_t xms_bytes_written = 0;
volatile uint32_t xms_holes = 0;        /* reads of a region never written */
volatile uint32_t xms_file_errors = 0;
volatile uint32_t xms_opens = 0;    /* file opens -- ONE per title, not per move */

/*
 * THE HANDLE IS HELD OPEN ACROSS MOVES, and that is a MEASURED decision, not a
 * preference. A title's moves arrive in bursts at level load.
 *
 * MEASURED, WOLF3D driven into gameplay under gwemu, same timeline both ways:
 *
 *   XMS absent (the tree before this)      1,104 frames / 194.5 M insns
 *   XMS, fopen+fclose per move               766 frames / 132.7 M insns  -31%
 *   XMS, this -- the handle held open      1,057 frames / 171.9 M insns   -4%
 *
 * Wolf3D takes the XMS path the moment it is offered and moves 430,636 bytes
 * through it in 278 moves at level load; at ~25 ms per open (docs/12 §1a) the
 * per-move open ALONE was a third of the title's frame rate. Nothing about the
 * interpreter changed between those rows -- XMS costs nothing per access by
 * construction -- the whole difference is fopen. `xms_opens` is 1 for the run,
 * and it is the witness: if it ever climbs with the move count, this reverted.
 *
 * The price is one FIL for the life of the title -- and NOT a sector buffer:
 * the firmware builds FatFs with FF_FS_TINY 1, so a FIL has no private window.
 * It is closed at guest reset, before pgf_open_file() truncates the file.
 */
/* The XMS handle, opened on first use like the pagefile's. */
static FILE *xms_file(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    if (!pgf_ready || !xms_path[0])
        return NULL;
    if (xms_fp)
        return xms_fp;
    X86_ZONE_ENTER(X86_ZONE_DISK);
    uint32_t t0 = DWT_CYCCNT;
    xms_fp = abi->fopen(xms_path, "r+b");
    pgf_acc(&pgf_us_open, NULL, DWT_CYCCNT - t0);
    X86_ZONE_EXIT();
    if (!xms_fp) { xms_file_errors++; return NULL; }
    xms_opens++;
    return xms_fp;
}

static int xms_open(int write)
{
    (void)write;
    return xms_file() ? 0 : -1;
}

/* End of one move. The handle stays; see above. */
static void xms_close(void)
{
}

/* The real close: at guest reset, and only there. */
static void pgf_close_file(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    if (pgf_fp) {
        X86_ZONE_ENTER(X86_ZONE_DISK);
        abi->fclose(pgf_fp);
        X86_ZONE_EXIT();
        pgf_fp = NULL;
    }
    if (xms_fp) {
        X86_ZONE_ENTER(X86_ZONE_DISK);
        abi->fclose(xms_fp);
        X86_ZONE_EXIT();
        xms_fp = NULL;
    }
}


/* ---------------------------------------------------------------------------
 * THE FLASH TIER -- XMS pages that never change, served from external flash.
 *
 * MEASURED FIRST (console, Doom E1M1 walking, 2026-12-03): every one of the
 * 17,967 XMS-file reads in 138 s fell on 178 distinct pages, the hottest 100
 * took 94.5%, and 91-95% of those reads were on pages byte-identical in two
 * other launches. The title's working set is ~180 pages larger than the pool,
 * read-only in play, and the same every time.
 *
 * So: a blob in the firmware's flash cache -- uint16 map[2048] (index + 1, the
 * map itself being block 0), then the pages. NOTHING in it is trusted until
 * proven: a page becomes `valid` only when the guest's own bytes, on their way
 * to the card, compare equal to the flash copy; a later store that differs
 * clears it. A valid page is then read with one memcpy instead of a card
 * command. The file is still written, so it stays the authority (savestates
 * read it).
 * ------------------------------------------------------------------------- */
#if X86_FLASH_TIER
#include <stddef.h>
#define FT_PAGES   2048u
#define FT_GENS    16u         /* blobs per title: one per capture               */
#define FT_HOT_MIN 2u          /* card reads with no store between: worth a place */
#define FT_NEW_MIN 32u         /* new pages that make a write worth its pause (128 left Doom reading 60 hot pages from the card for good) */
#define FT_BIG_MIN 64u         /* this many at once do not wait for the doubled gap */
#define FT_HEAT_PAGES 8u       /* ...or this few, once they have cost            */
#define FT_HEAT_MIN 512u       /* this many card reads between them              */
#define FT_CARD_WIN 16u        /* seconds of XMS card time looked at ...          */
#define FT_CARD_MIN_MS 800u    /* ... and how much of it makes a write worth it   */
#define FT_GAP_MS  15000u      /* and no two writes closer than this              */
#define FT_CARD_HEAVY_MS 3200u /* a fifth of the window on the card: no doubling  */
#define FT_NOW_WIN 4u          /* the last seconds of that window ...             */
#define FT_NOW_MS  1200u       /* ... 30% of them on the card: the title crawls   */
#define FT_GAP_NOW_MS 5000u    /* and that write does not wait FT_GAP_MS          */
#define FT_NOW_MIN_MS 200u     /* under 5% of them, none is made                  */
/* Each blob: uint16 map[2048] (block index, 0 = not here; the map is block 0),
   then its pages. A capture writes ONLY the pages no blob serves yet, so a new
   level costs its own pages and never a rewrite of the earlier ones. */
static const uint8_t *ft_blob[FT_GENS];      /* NULL: the slot is free           */
static uint16_t ft_id[FT_GENS];              /* its key (ft_key); 0 none         */
static uint16_t ft_npg[FT_GENS];             /* its blocks, the map included     */
static uint16_t ft_next_id;                  /* never used twice: see ft_capture */
static uint8_t ft_valid[FT_PAGES / 8u];
volatile uint32_t x86_ft_ss_pages;           /* last load: XMS pages looked at / proved again */
volatile uint32_t x86_ft_ss_proved;
static uint8_t ft_hot[FT_PAGES];             /* not valid: card reads since the
                                                last store. valid: its blob.    */
static uint32_t ft_gap_ms, ft_look_ms;
static uint8_t ft_caps_n;                    /* writes this launch: each doubles the wait for the next */
volatile uint32_t ft_us_read;                /* time in those reads (in io_block_us too) */
volatile uint32_t x86_ft_reads;              /* pages served from flash         */
volatile uint32_t x86_ft_matched;            /* stores that proved a flash page */
volatile uint32_t x86_ft_pages;              /* pages in all blobs in use       */
volatile uint32_t x86_ft_capture_req;        /* probe: write 1 to capture now   */
volatile uint32_t x86_ft_result;             /* last capture: 0x10000+n, or 1..6 */
volatile uint32_t x86_ft_capture_ms;         /* how long the last capture took  */
volatile uint32_t x86_ft_captures;
volatile uint32_t x86_ft_card_ms;            /* XMS card time over the last FT_CARD_WIN s */
volatile uint32_t x86_ft_refused;            /* looks with enough pages and too little card */
#if X86_ZONES
/* Why a capture did or did not happen (instrument builds only): the last look
   past the gap, and the XMS pages the card served most recently. */
volatile uint32_t x86_ft_look_n, x86_ft_look_heat, x86_ft_look_gap, x86_ft_looks;
volatile uint32_t x86_ft_look_caps, x86_ft_look_card;
volatile uint32_t x86_ft_look_h1, x86_ft_look_valid;   /* not valid read once; valid */
volatile uint32_t x86_ft_rd_pg[16], x86_ft_rd_i;
#endif

static inline const uint8_t *ft_page(unsigned g, uint32_t pg)
{
    const uint8_t *b = ft_blob[g];
    uint16_t i = b ? ((const uint16_t *)(const void *)b)[pg] : 0u;
    /* Never past the blob: its map is flash the cache CLAIMS is ours, and a
       map that is not one (gwemu boots each run on a fresh extflash.bin under
       the card's cache index) would send a read anywhere in the window. */
    return (i && i < ft_npg[g]) ? b + ((uint32_t)i << 12) : NULL;
}
static inline int ft_is_valid(uint32_t pg) { return (ft_valid[pg >> 3] >> (pg & 7u)) & 1; }

/* Page pg now holds these 4,096 bytes (NULL: part of it, unknown): valid again
   only if some blob has exactly them. The one way a page becomes valid besides
   a capture -- a store on its way to the card, or a savestate's XMS bytes on
   theirs (ss_load). */
static void ft_prove(uint32_t pg, const uint8_t *bytes)
{
    ft_valid[pg >> 3] &= (uint8_t)~(1u << (pg & 7u));
    ft_hot[pg] = 0;
    for (unsigned g = 0; bytes && g < FT_GENS; g++) {
        const uint8_t *f = ft_page(g, pg);
        if (f && memcmp(bytes, f, 4096u) == 0) {
            ft_valid[pg >> 3] |= (uint8_t)(1u << (pg & 7u));
            ft_hot[pg] = (uint8_t)g;
            x86_ft_matched++;
            return;
        }
    }
}

/* ft_prove for bytes arriving in pieces of any size, in order from a page
   boundary (a savestate's XMS store, ss_load): a page is valid again when all
   4,096 of its bytes have matched one blob. The candidate is the first blob
   whose copy matches the page's first piece. */
static uint32_t ft_piece_pg = 0xFFFFFFFFu;
static int ft_piece_g = -1;
static void ft_prove_pieces(uint32_t off, const uint8_t *p, uint32_t n)
{
    while (n) {
        const uint32_t pg = off >> 12, sub = off & 4095u;
        const uint32_t len = n < 4096u - sub ? n : 4096u - sub;
        if (pg >= FT_PAGES)
            return;
        if (!sub) {
            ft_valid[pg >> 3] &= (uint8_t)~(1u << (pg & 7u));
            ft_hot[pg] = 0;
            ft_piece_pg = pg;
            ft_piece_g = -1;
            for (unsigned g = 0; g < FT_GENS; g++) {
                const uint8_t *f = ft_page(g, pg);
                if (f && memcmp(p, f, len) == 0) { ft_piece_g = (int)g; break; }
            }
        } else if (ft_piece_pg != pg || ft_piece_g < 0
                   || memcmp(p, ft_page((unsigned)ft_piece_g, pg) + sub, len) != 0) {
            ft_piece_g = -1;
        }
        if (sub + len == 4096u && ft_piece_pg == pg && ft_piece_g >= 0) {
            ft_valid[pg >> 3] |= (uint8_t)(1u << (pg & 7u));
            ft_hot[pg] = (uint8_t)ft_piece_g;
            x86_ft_matched++;
            x86_ft_ss_proved++;
        }
        x86_ft_ss_pages += sub + len == 4096u;
        off += len; p += len; n -= len;
    }
}

/* Where a pager page's bytes are in the flash, for a read in place
   (x86_pager.c, DIRECT PAGES); NULL when no blob vouches for it. */
static const uint8_t *pgf_direct(uint32_t page)
{
    const uint32_t pg = page - ((8u * 1024u * 1024u) / X86_PG_SIZE);   /* XMS_ALIAS_FIRST_PAGE */
    if (pg >= FT_PAGES || !x86_ft_pages || !ft_is_valid(pg))
        return NULL;
    return ft_page(ft_hot[pg], pg);
}

/*
 * THE FIRMWARE'S FLASH INDEX: 4,132 BYTES OF THE AHB HEAP, OR A BLUE SCREEN.
 * It takes them for as long as a lookup or a capture lasts and asserts when the
 * heap has none (gw_flash_alloc.c, initialize_metadata). That heap is what the
 * sector cache's claim left over, less the sound cards' buffers and a 1 KB one
 * for each open file: Dark Forces, loading, had 3,632 when its first capture
 * came (gwemu with the firmware of December 2026, 2026-12-24). So they are held
 * from before that claim and given back for as long as the firmware wants them;
 * with none to give there is no capture, and a later look tries again.
 */
#define FT_INDEX_BYTES 4160u
static void *ft_index;
static __attribute__((noinline)) void ft_index_hold(const gw_firmware_abi_t *abi)
{
    if (!ft_index)
        ft_index = (void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_AHB, 1, FT_INDEX_BYTES);
}
static __attribute__((noinline)) int ft_index_give(const gw_firmware_abi_t *abi)
{
    ft_index_hold(abi);
    if (!ft_index)
        return 0;
    abi->free(ft_index);
    ft_index = NULL;
    return 1;
}

static int ft_abi_ok(const gw_firmware_abi_t *abi)
{
    return abi->size >= offsetof(gw_firmware_abi_t, store_data_abort) + sizeof(void *)
        && abi->lookup_data_in_flash && abi->store_data_begin && abi->store_data_append
        && abi->store_data_finish && abi->store_data_abort;
}

/* "dosat/<image name>/z<a..p>" for ids 1..16 (the first sixteen blobs of a
   title, and all there were before blobs could be replaced), then
   "dosat/<image name>/y<id>". AN ID IS NEVER USED TWICE: the firmware's cache
   has no delete, a second store under a key leaves two entries and a lookup
   answers with either. */
X86_UC_TEXT(ft_key) static void ft_key(char *k, unsigned cap, uint32_t id)
{
    unsigned n = 0, dir = 0, i;
    static const char pre[] = "dosat/";
    for (i = 0; dsk_path[i]; i++)
        if (dsk_path[i] == '/') dir = i + 1;
    for (i = 0; pre[i]; i++) k[n++] = pre[i];
    for (i = dir; dsk_path[i] && n < cap - 14u; i++) k[n++] = dsk_path[i];
    k[n++] = '/';
    if (id <= FT_GENS) {
        k[n++] = 'z'; k[n++] = (char)('a' + id - 1u);
    } else {
        char d[10]; unsigned m = 0;
        k[n++] = 'y';
        do { d[m++] = (char)('0' + id % 10u); id /= 10u; } while (id);
        while (m) k[n++] = d[--m];
    }
    k[n] = 0;
}

/* Which blobs are this title's NOW: "<image>.ftd" beside the image, 40 bytes.
   Without it a replaced blob could not be told from its replacement at the
   next launch. A lost or damaged file costs nothing but the replacements --
   no page is served before the guest's own bytes have matched it. */
#define FT_DIR_MAGIC 0x31445446u             /* "FTD1" */
X86_UC_TEXT(ft_dir_path) static void ft_dir_path(char *p)
{
    unsigned i, dot = 0;
    for (i = 0; SIDE_PATH[i]; i++) {
        p[i] = SIDE_PATH[i];
        if (SIDE_PATH[i] == '.') dot = i;
        else if (SIDE_PATH[i] == '/') dot = 0;
    }
    if (!dot) dot = i;
    memcpy(p + dot, ".ftd", 5);
}

X86_UC_TEXT(ft_dir_save) static void ft_dir_save(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char path[sizeof(dsk_path) + 8];
    uint32_t d[2u + FT_GENS / 2u];
    FILE *f;
    ft_dir_path(path);
    d[0] = FT_DIR_MAGIC; d[1] = ft_next_id;
    memcpy(d + 2, ft_id, sizeof(ft_id));
    f = abi->fopen(path, "wb");
    if (!f) return;
    abi->fwrite(d, 1, sizeof(d), f);
    abi->fclose(f);
}

/* At launch: the blobs the list names and the cache still holds. With no list
   (a card from before there was one) the letters in order, to the first gap. */
X86_UC_TEXT(ft_open) static void ft_open(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char key[sizeof(dsk_path) + 24];
    uint32_t d[2u + FT_GENS / 2u];
    int listed = 0;
    x86_ft_pages = 0;
    memset(ft_valid, 0, sizeof(ft_valid));
    memset(ft_hot, 0, sizeof(ft_hot));
    memset(ft_blob, 0, sizeof(ft_blob));
    memset(ft_id, 0, sizeof(ft_id));
    memset(ft_npg, 0, sizeof(ft_npg));
    ft_next_id = FT_GENS + 1u;
    ft_gap_ms = ft_look_ms = 0;
    ft_caps_n = 0;
    if (!ft_abi_ok(abi))
        return;
    {
        FILE *f;
        ft_dir_path(key);
        f = abi->fopen(key, "rb");
        if (f) {
            if (abi->fread(d, 1, sizeof(d), f) == sizeof(d) && d[0] == FT_DIR_MAGIC
                && d[1] > FT_GENS && d[1] < 0xFFFFu)
                listed = 1;
            abi->fclose(f);
        }
    }
    if (listed)
        ft_next_id = (uint16_t)d[1];
    if (!ft_index_give(abi))        /* after the list: its next id holds anyway */
        return;
    for (unsigned g = 0; g < FT_GENS; g++) {
        uint32_t size = 0, id = listed ? ((const uint16_t *)(const void *)(d + 2))[g] : g + 1u;
        const uint8_t *b;
        if (!id || id >= ft_next_id)
            continue;
        ft_key(key, sizeof(key), id);
        b = abi->lookup_data_in_flash(key, &size);
        if (!b || size < 8192u || (size & 4095u)) {
            if (listed) continue;
            break;
        }
        ft_blob[g] = b; ft_id[g] = (uint16_t)id;
        ft_npg[g] = (uint16_t)(size >> 12);
        x86_ft_pages += (size >> 12) - 1u;
    }
    ft_index_hold(abi);
}

/* The pages a capture would take, and in *heat the card reads they have cost
   since their last store. */
static uint32_t ft_new_pages(uint32_t *heat)
{
    uint32_t n = 0, h = 0;
    for (uint32_t pg = 0; pg < FT_PAGES; pg++)
        if (!ft_is_valid(pg) && ft_hot[pg] >= FT_HOT_MIN) { n++; h += ft_hot[pg]; }
    *heat = h;
    return n;
}

/* Write one more blob: every page read from the card FT_HOT_MIN times with no
   store between that no blob serves. The source is RAM, in 256-byte multiples,
   as the firmware's programmer requires; the flash is unreadable meanwhile, so
   nothing here may touch another blob between begin and finish.

   WITH NO SLOT FREE the blob that serves the fewest pages is REPLACED, if it
   serves fewer than half of what is waiting: its live pages go into the new
   blob with the new ones. Measured on the console, 2026-12-04: after a night
   of launches Doom's sixteen blobs held 1,443 pages and three of them served
   869; the other thirteen served 2 between them -- pages that were steady
   within one launch and different in the next -- and with every slot taken
   nothing could be learnt: 100 card reads a second, 19% of the wall, for good. */
X86_UC_TEXT(ft_capture) static void ft_capture(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    struct { uint32_t w[8]; bool active; } st;       /* flash_stream_t, caller-owned */
    char key[sizeof(dsk_path) + 24];
    uint8_t buf[512];
#ifdef X86_GW_STORE
    FILE *xf = (FILE *)1;               /* not opened: gw_store() below */
#else
    FILE *xf = xms_file();
#endif
    uint32_t i, n = ft_new_pages(&i), pg, done = 0, id;
    unsigned gen = 0, keep = 0;
    const uint32_t t0 = abi->HAL_GetTick();

    if (!ft_abi_ok(abi) || !xf) { x86_ft_result = 1; return; }
    if (n < FT_HEAT_PAGES) { x86_ft_result = 2; return; }
    x86_pager_direct_drop_all();    /* the flash is unreadable, then rearranged */
    while (gen < FT_GENS && ft_blob[gen]) gen++;
    if (gen >= FT_GENS) {
        uint16_t live[FT_GENS];
        memset(live, 0, sizeof(live));
        for (pg = 0; pg < FT_PAGES; pg++)
            if (ft_is_valid(pg)) live[ft_hot[pg] & (FT_GENS - 1u)]++;
        for (gen = 0, i = 1; i < FT_GENS; i++)
            if (live[i] < live[gen]) gen = i;
        if ((uint32_t)live[gen] * 2u >= n) { x86_ft_result = 5; return; }
        keep = 1;
        n += live[gen];
    }
#define FT_WANT(p) (ft_is_valid(p) ? (keep && ft_hot[p] == gen) : ft_hot[p] >= FT_HOT_MIN)
    memset(&st, 0, sizeof(st));
    id = ft_next_id;        /* never a letter again: one may still be in the cache */
    ft_key(key, sizeof(key), id);
    x86_ahb_free = (uint32_t)abi->mem_ctl(GW_MEM_OP_FREE_SIZE, GW_MEM_AHB, 0, 0);
    if (!ft_index_give(abi)) { x86_ft_result = 6; return; }
    /* AN ID THE CACHE ALREADY HAS IS NOT NEW. A list put back from a copy of the card
       names ids that later blobs took: the store left two entries under one key, the
       next launch was answered with the older, and the pages just written were read off
       the card again, launch after launch -- Hexen's first level, on the console
       (2026-12-28, after a tool of ours had put the list back). */
    for (i = 0; i < 64u && abi->lookup_data_in_flash(key, NULL); i++)
        ft_key(key, sizeof(key), ++id);
    abi->audio_clear_buffers();     /* or the DMA replays its last half all along */
    ft_bar(0);
    if (!abi->store_data_begin(&st, key, (n + 1u) << 12)) { x86_ft_result = 3; goto out; }
    for (pg = 0, i = 0; pg < FT_PAGES; pg += 256u) {            /* the map */
        uint16_t *m = (uint16_t *)(void *)buf;
        for (uint32_t j = 0; j < 256u; j++)
            m[j] = FT_WANT(pg + j) ? (uint16_t)(++i) : 0u;
        if (!abi->store_data_append(&st, buf, 512u)) goto fail;
    }
    for (pg = 0; pg < FT_PAGES; pg++) {                         /* the pages */
        if (!FT_WANT(pg)) continue;
#ifndef X86_GW_STORE
        if (abi->fseek(xf, (long)(pg << 12), SEEK_SET) != 0) goto fail;
#endif
        for (uint32_t o = 0; o < 4096u; o += 512u) {
#ifdef X86_GW_STORE
            const size_t got = 512u;
            memcpy(buf, gw_store((pg << 12) + o), 512u);
#else
            size_t got = abi->fread(buf, 1, 512u, xf);
#endif
            if (got < 512u) memset(buf + got, 0, 512u - got);
            if (!abi->store_data_append(&st, buf, 512u)) goto fail;
        }
        if (!(++done & 7u))
            ft_bar(done * 100u / n);
    }
    {
        const uint8_t *b = abi->store_data_finish(&st);
        if (!b) { x86_ft_result = 4; goto out; }
        /* The window is D-cacheable and may still hold the previous occupant. */
        for (uint32_t a = (uint32_t)b & ~31u; a < (uint32_t)b + ((n + 1u) << 12); a += 32u)
            *(volatile uint32_t *)0xE000EF5Cu = a;              /* SCB->DCIMVAC */
        __asm volatile ("dsb\n isb");
        /* The file was the source one line ago: file == flash for each of them. */
        for (pg = 0; pg < FT_PAGES; pg++)
            if (FT_WANT(pg)) {
                ft_valid[pg >> 3] |= (uint8_t)(1u << (pg & 7u));
                ft_hot[pg] = (uint8_t)gen;
            }
        if (keep && ft_npg[gen])    /* the pages the old blob held */
            x86_ft_pages -= ft_npg[gen] - 1u;
        ft_blob[gen] = b; ft_id[gen] = (uint16_t)id;
        ft_npg[gen] = (uint16_t)(n + 1u);
        if (id < 0xFFFEu) ft_next_id = (uint16_t)(id + 1u);
        x86_ft_pages += n;
        x86_ft_result = 0x10000u + n;
        x86_ft_captures++;
        ft_dir_save();
        x86_ft_capture_ms = abi->HAL_GetTick() - t0;
    }
    goto out;
fail:
    abi->store_data_abort(&st);
    x86_ft_result = 4;
out:
    ft_index_hold(abi);
#undef FT_WANT
}

/* Once a frame-loop pass. A capture is wanted when FT_NEW_MIN pages have been
   read from the card twice with no store between and no blob serves them: the
   title is thrashing on them NOW. Measured first with the .dsk going quiet as
   the trigger: Doom loads a level out of memory it already holds, so that fired
   once at start-up (85 pages) and never in the level. FT_GAP_MS keeps a load
   from being cut into many short writes. */
/* A capture with the guest's clocks stopped. The flash is unreadable while it
   writes and the guest does not run: ~25 ms a page, one to two seconds, that
   would otherwise reach the tick clocks as one step at the next pass -- time
   the guest did not live, re-based away as after the benchmark. It is NOT
   the cure for Dark Forces arriving hurt at a mission start: that predates
   it (hold-all entries 100 100 100 070 093 / 075 100 100 089 100 100) and a
   first-launch entry with this in place still arrived at 089 (console,
   2026-12-22; 097 without it). */
static void ft_capture_held(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    const uint32_t t0 = abi->HAL_GetTick();
    ft_capture();
    const uint32_t ms = abi->HAL_GetTick() - t0;
    tick_last_ms += ms;
    x86_clock_held_ms += ms;
}

static void ft_poll(uint32_t dt)
{
    if (x86_ft_capture_req) { x86_ft_capture_req = 0; ft_capture_held(); return; }
    ft_gap_ms += dt;
    ft_look_ms += dt;
    if (ft_look_ms < 1000u)
        return;
    ft_look_ms = 0;
    /* ...or a FEW pages read over and over: Doom in E1M1 was left with 24 of
       them, 40 card reads a second between them and ~10% of the wall, for good
       -- under FT_NEW_MIN, so never written (console, 2026-12-04). */
    uint32_t heat, n;
    int now_heavy, now_quiet;
    /* FEWER AND BIGGER AS THE LAUNCH GOES ON: the wait doubles with every
       write (15 s, 30, 60, ... 8 min). A launch of Doom made five of them, two
       inside the level for 20 and 10 pages, and made them again on the next
       launch -- the owner: "lo hacen en muchas ocasiones durante la partida y
       es molesto" (2026-12-04). What a title needs it reads in its first
       minutes; later pages wait and go together. */
    /* ...BUT NOT A BIG ONE. Dark Forces, first launch of the evening
       (console, 2026-12-04): minutes into its level it was still reading 175
       pages a second from the card, 40% of the wall and 1.2 M insns/s, with
       the doubled wait holding the write back; the next launch, the pages in
       flash, ran at 1.77 M. FT_BIG_MIN pages waiting at once is a level's
       worth, and that write keeps the plain FT_GAP_MS. */
    /* ...AND ONLY FOR A TITLE THE CARD IS ACTUALLY COSTING. The rules above
       count pages; they cannot tell Doom, reading the card for a third of the
       wall, from Wolfenstein 3D, which fetches a death sound and its sprites
       out of XMS once and is back at 60 fps -- 0-2% of the wall on the card
       (console, 2026-12-05). There the write is all pause and no gain, and the
       owner met it ten seconds into the first level (2026-12-06: "sería un
       fastidio tener eso jugando"). So the XMS file's card time over the last
       FT_CARD_WIN seconds has to reach FT_CARD_MIN_MS, 5% of the window: Doom's
       24 leftover pages (40 reads a second, ~10% of the wall) pass, a burst of
       32 pages at ~1.6 ms each (51 ms) does not. Refusals are counted. */
    {
        static uint32_t win[FT_CARD_WIN], wi, last_us;
        const uint32_t now_us = xms_us_read;
        win[wi] = now_us - last_us;
        last_us = now_us;
        wi = (wi + 1u) % FT_CARD_WIN;
        uint32_t sum = 0;
        for (uint32_t i = 0; i < FT_CARD_WIN; i++) sum += win[i];
        x86_ft_card_ms = sum / 1000u;
        sum = 0;
        for (uint32_t i = 1; i <= FT_NOW_WIN; i++)
            sum += win[(wi + FT_CARD_WIN - i) % FT_CARD_WIN];
        now_heavy = sum >= FT_NOW_MS * 1000u;
        now_quiet = sum < FT_NOW_MIN_MS * 1000u;
    }
    /* ...AND SOONER WHEN THE TITLE CRAWLS NOW. Dark Forces reaches the first
       room of a mission two or three seconds after a write its load made, and
       plays it off the card until the next one: 18 s at 2 frames/s with 40-50%
       of the wall on the card, then 4-5 frames/s (console, 2026-12-24 to 26,
       three first loads of mission 1). The owner: "va bastante mas lento que
       segun sales de la celda". The wait was FT_GAP_MS, no more. */
    if (ft_gap_ms < (now_heavy ? FT_GAP_NOW_MS : FT_GAP_MS))
        return;
    n = ft_new_pages(&heat);
#if X86_ZONES
    x86_ft_look_n = n; x86_ft_look_heat = heat; x86_ft_look_gap = ft_gap_ms;
    x86_ft_look_caps = ft_caps_n; x86_ft_look_card = x86_ft_card_ms; x86_ft_looks++;
    {
        uint32_t h1 = 0, v = 0;
        for (uint32_t pg = 0; pg < FT_PAGES; pg++) {
            if (ft_is_valid(pg)) v++;
            else if (ft_hot[pg] == 1u) h1++;
        }
        x86_ft_look_h1 = h1; x86_ft_look_valid = v;
    }
#endif
    /* ...NOR ONE THAT HAS STOPPED COSTING IT. The window of FT_CARD_WIN seconds
       still holds the load of a table when the gap ends: Pinball Illusions was
       cut in the middle of a ball ("en medio del juego sale la carga de flash",
       the owner, 2026-12-27) for pages it no longer asked for. They keep their
       marks, and go in the next time the card is the one that waits. */
    if (x86_ft_card_ms < FT_CARD_MIN_MS || now_quiet) {
        if (n >= FT_NEW_MIN) x86_ft_refused++;
        return;
    }
    /* ...AND NOT WHILE THE CARD IS EATING THE TITLE ALIVE. Dark Forces'
       first mission load (console, 2026-12-22) never ended in nine minutes:
       a loop over ~45 pages more than the pool held them for ~120 card reads
       each in 25 s, the card took a quarter of the wall and more, and with
       under FT_BIG_MIN of them the write waited for the doubled gap -- 8
       minutes after the sixth. The next launch, those pages in flash, loaded
       in ~150 s. From a fifth of the window a write's pause (~25 ms a page) is
       paid back in seconds, and play never gets there: DF walking was 7.6%
       of the wall on the card, Doom ~5-10%. */
    if (n >= FT_BIG_MIN
        || (x86_ft_card_ms >= FT_CARD_HEAVY_MS && n >= FT_HEAT_PAGES
            && heat >= FT_HEAT_MIN)
        || (ft_gap_ms >= (FT_GAP_MS << (ft_caps_n < 5u ? ft_caps_n : 5u))
            && (n >= FT_NEW_MIN
                || (n >= FT_HEAT_PAGES && heat >= FT_HEAT_MIN)))) {
        const uint32_t c0 = x86_ft_captures;
        ft_capture_held();
        ft_gap_ms = 0;
        if (x86_ft_captures != c0 && ft_caps_n != 255u)
            ft_caps_n++;
    }
}
#endif /* X86_FLASH_TIER */

static int xms_read(uint32_t off, void *dst, uint32_t bytes)
{
#if X86_FLASH_TIER
    {
        const uint32_t pg = off >> 12, np = (off + bytes + 4095u - (off & ~4095u)) >> 12;
        if (x86_ft_pages && !((off | bytes) & 4095u) && bytes && pg + np <= FT_PAGES) {
            uint32_t i = 0;
            while (i < np && ft_is_valid(pg + i)) i++;
            if (i == np) {
                /* TIMED, AND CHARGED AS BLOCKED TIME like a card read. A page
                   out of the flash is ~60 k cycles of memcpy the guest did not
                   live, and a mission start pulls ~2,000 of them a second:
                   Dark Forces ran at a tenth of its speed there with the tick
                   clocks held for the card's share only, integrated gravity
                   over the difference and arrived at health 068/000, shield
                   untouched (console, 2026-12-05, 4 entries of 5). */
                const uint32_t t0 = DWT_CYCCNT;
                for (i = 0; i < np; i++)
                    x86_pager_copy_page((uint8_t *)dst + (i << 12), ft_page(ft_hot[pg + i], pg + i));
                x86_ft_reads += np;
                pgf_acc(&ft_us_read, NULL, DWT_CYCCNT - t0);
                return 0;
            }
        }
        for (uint32_t i = 0; i < np && pg + i < FT_PAGES; i++)
            if (!ft_is_valid(pg + i) && ft_hot[pg + i] != 255u) ft_hot[pg + i]++;
#if X86_ZONES
        x86_ft_rd_pg[x86_ft_rd_i++ & 15u] = off >> 12;
#endif
    }
#endif
#ifdef X86_GW_STORE
    memcpy(dst, gw_store(off), bytes);
    xms_bytes_read += bytes;
    xms_us_read += 1600u * ((bytes + 4095u) >> 12);     /* the console's price: ft_poll() goes by it */
    return 0;
#endif
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE *xf = xms_file();
    if (!xf)
        return -1;
    X86_ZONE_ENTER(X86_ZONE_DISK);
    size_t got = 0;
    int rc = -1;
    uint32_t t0 = DWT_CYCCNT;
    int sk = abi->fseek(xf, (long)off, SEEK_SET);
    uint32_t t1 = DWT_CYCCNT;
    pgf_acc(&xms_us_seek, NULL, t1 - t0);
    if (sk == 0) {
        got = sd_fread(dst, bytes, xf);
        rc = 0;
    }
    pgf_acc(&xms_us_read, NULL, DWT_CYCCNT - t1);
    X86_ZONE_EXIT();
    if (rc != 0) { xms_file_errors++; return -1; }
    if (got < bytes) {
        /* Never written. Zero is the honest content of extended memory the
           guest has not stored to, and it is COUNTED so that "the read was
           short" is never mistaken for "the card failed". */
        memset((uint8_t *)dst + got, 0, bytes - got);
        xms_holes++;
    }
    xms_bytes_read += bytes;
    return 0;
}

static int xms_write(uint32_t off, const void *src, uint32_t bytes)
{
#if X86_FLASH_TIER
    if (bytes) {
        const uint32_t pg = off >> 12, np = (off + bytes + 4095u - (off & ~4095u)) >> 12;
        const int whole = !((off | bytes) & 4095u);
        for (uint32_t i = 0; i < np && pg + i < FT_PAGES; i++) {
            x86_pager_direct_drop(pg + i + XMS_ALIAS_FIRST_PAGE);
            ft_prove(pg + i, whole ? (const uint8_t *)src + (i << 12) : NULL);
        }
    }
#endif
#ifdef X86_GW_STORE
    memcpy(gw_store(off), src, bytes);
    if (off + bytes > xms_high)
        xms_high = off + bytes;
    xms_bytes_written += bytes;
    return 0;
#endif
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE *xf = xms_file();
    if (!xf)
        return -1;
    X86_ZONE_ENTER(X86_ZONE_DISK);
    int rc = -1;
    uint32_t t0 = DWT_CYCCNT;
    int sk = abi->fseek(xf, (long)off, SEEK_SET);
    uint32_t t1 = DWT_CYCCNT;
    pgf_acc(&xms_us_seek, NULL, t1 - t0);
    if (sk == 0 && sd_fwrite(src, bytes, xf) == bytes)
        rc = 0;
    pgf_acc(&xms_us_write, NULL, DWT_CYCCNT - t1);
    X86_ZONE_EXIT();
    if (rc != 0) { xms_file_errors++; return -1; }
    if (off + bytes > xms_high)
        xms_high = off + bytes;
    xms_bytes_written += bytes;
    return 0;
}

/*
 * Work out what to run. The disk images are built to boot FreeDOS, so the
 * program to launch is named in AUTOEXEC.BAT rather than being guessable from
 * the .dsk name -- ALLEYCAT.dsk runs CAT.EXE. Reading it keeps this working
 * for the other images too instead of hardcoding one game.
 */
/* "DF" + "DF.EXE" -> "DF/DF.EXE". snprintf pulls in ~600 B of newlib for this. */
static void path_join(char *dst, unsigned max, const char *dir, const char *name)
{
    unsigned i = 0;
    if (dir && dir[0]) {
        while (dir[i] && i < max - 2) { dst[i] = dir[i]; i++; }
        dst[i++] = '/';
    }
    unsigned j = 0;
    while (name[j] && i < max - 1) dst[i++] = name[j++];
    dst[i] = 0;
}

X86_UC_TEXT(parse_batch) static int parse_batch(const char *batpath, char *out, unsigned max,
                       char *tail, unsigned tail_max, int depth)
{
    FIL f;
    if (f_open(&f, batpath, FA_READ) != FR_OK)
        return -1;

    /* Read it whole and split by hand: f_gets needs FF_USE_STRFUNC, which this
       FatFs build does not enable, and AUTOEXEC.BAT is never large.
       ON THE STACK, not static: this runs once at launch (two levels at most,
       depth < 1), and as .bss these 1,024 B were RAM_EMU -- the guest's pager
       pool, claimed in 4 KB steps, so a kilobyte there is what decides whether
       the OSK disk menu costs the guest a frame (it did: 151 -> 150). */
    char buf[1024];
    UINT got = 0;
    FRESULT rc = f_read(&f, buf, sizeof(buf) - 1, &got);
    f_close(&f);
    if (rc != FR_OK || got == 0)
        return -1;
    buf[got] = 0;
    /* Ctrl-Z ends a DOS text file. Duke Nukem 1's DUKE1.BAT is the four bytes
       "dn1\x1A", and the program to run came out as "dn1\x1A": not found. */
    {
        char *z = memchr(buf, 0x1A, got);
        if (z)
            *z = 0;
    }

    char *p = buf;
    while (*p) {
        char *line = p;
        while (*p && *p != '\r' && *p != '\n') p++;
        while (*p == '\r' || *p == '\n') *p++ = 0;

        char *q = line;
        while (*q == ' ' || *q == '\t') q++;
        if (*q == '@') q++;
        while (*q == ' ' || *q == '\t') q++;
        if (!*q || *q == ';' || *q == ':')
            continue;
        /*
         * `CD` is not scaffolding. STAR_WARS_DARKFORCES.dsk's AUTOEXEC.BAT is
         * `CD \DF` then `DFDEMO.BAT`, and skipping the CD left us opening
         * "DFDEMO.BAT" in the ROOT -- which does not exist. Record the
         * directory instead: it is both where the next name is looked up and
         * the CWD the program's own relative opens must resolve against.
         */
        if (!strncasecmp(q, "CD", 2) &&
            (q[2] == ' ' || q[2] == '\t' || q[2] == '\\')) {
            const char *d = q + 2;
            while (*d == ' ' || *d == '\t') d++;
            if (*d && strcmp(d, "\\") != 0 && strcmp(d, "/") != 0)
                x86_dos_set_cwd(d);
            continue;
        }
        /* `MD`/`MKDIR` is carried out, not skipped: a title folder copied
           over the probe (scripts/dsk2dir.py) cannot be given directories
           any other way -- the probe's helper only writes files. */
        if ((!strncasecmp(q, "MD", 2) && (q[2] == ' ' || q[2] == '\t')) ||
            (!strncasecmp(q, "MKDIR", 5) && (q[5] == ' ' || q[5] == '\t'))) {
            char *d = q + (q[1] == 'D' || q[1] == 'd' ? 2 : 5);
            while (*d == ' ' || *d == '\t') d++;
            for (char *c = d; *c; c++)
                if (*c == '\\') *c = '/';
            if (*d)
                (void)f_mkdir(d);
            continue;
        }
        /* Skip the rest of the scaffolding; the first real command is it. */
        if (!strncasecmp(q, "REM", 3) || !strncasecmp(q, "ECHO", 4) ||
            !strncasecmp(q, "PROMPT", 6) || !strncasecmp(q, "SET", 3) ||
            !strncasecmp(q, "PATH", 4) || !strncasecmp(q, "CD", 2) ||
            !strncasecmp(q, "CLS", 3) || !strncasecmp(q, "VERIFY", 6))
            continue;

        unsigned i = 0;
        while (q[i] && q[i] != ' ' && q[i] != '\t' && i < max - 1) {
            out[i] = q[i];
            i++;
        }
        out[i] = 0;
        /* The COMMAND TAIL, which was silently dropped. TOPBENCH.EXE -l and
           TOPBENCH.EXE are different programs -- one scores and exits, the
           other draws a menu and waits for a key that a headless run never
           sends -- so throwing away everything after the first token quietly
           changed what the disk was asked to do. */
        const char *rest = q + i;
        while (*rest == ' ' || *rest == '\t') rest++;
        unsigned j = 0;
        while (rest[j] && j < tail_max - 1) {
            tail[j] = rest[j];
            j++;
        }
        tail[j] = 0;
        if (!i)
            return -1;

        /*
         * A .BAT is not a program. DFDEMO.BAT is a two-line wrapper around
         * `df.exe %1 %2 ...`; handed to the MZ loader it fails the signature
         * check. Follow it ONCE -- one level is what these generated disks
         * use, and unbounded recursion on a guest-authored file is not
         * something a loader should offer. The %n placeholders expand to
         * nothing, which is what COMMAND.COM does with no arguments.
         */
        unsigned n = 0;
        while (out[n]) n++;
        if (depth < 1 && n > 4 && !strncasecmp(out + n - 4, ".BAT", 4)) {
            char sub[96];
            path_join(sub, sizeof(sub), x86_dos_get_cwd(), out);
            return parse_batch(sub, out, max, tail, tail_max, depth + 1);
        }
        /* Strip the unexpanded %n placeholders a wrapper .BAT passes on. */
        for (unsigned k = 0; tail[k]; k++)
            if (tail[k] == '%') { tail[k] = 0; break; }
        return 0;
    }
    return -1;
}

/*
 * Work out what to run. The disk images are built to boot FreeDOS, so the
 * program to launch is named in AUTOEXEC.BAT rather than being guessable from
 * the .dsk name -- ALLEYCAT.dsk runs CAT.EXE.
 */
static int find_startup_program(char *out, unsigned max,
                                char *tail, unsigned tail_max)
{
    x86_dos_set_cwd("");
    return parse_batch("AUTOEXEC.BAT", out, max, tail, tail_max, 0);
}

/*
 * The [autoexec] chain: the ';'-separated command lines of `pre`, then the
 * game (`entry`/`args`). chain_off is how far through `pre` the machine is.
 * Consumed by launch_chain_next(), which the DOS layer also calls each time
 * the root program ends (x86_dos_set_chain()).
 */
static int16_t chain_off = -1;
static void resolve_program_ext(char *full, size_t cap);
/* Run one program: relative to the CWD unless rooted, with COMMAND.COM's
   .COM/.EXE search. The first program is entered outright, like any root; the
   rest from inside the previous one's terminating INT 21h. */
static int exec_program(const char *cmd, const char *tail, int first)
{
    char full[96];
    int rooted = 0;
    for (const char *c = cmd; *c; c++)
        if (*c == '/' || *c == '\\') rooted = 1;
    /* The current drive's own CWD, or the letter the line names: "D:/SETUP"
       off the CD, "A:/INSTALL" off the floppy folder (x86_dos.c). */
    (void)rooted;
    x86_dos_path_conv(cmd, full, sizeof(full));
    /* A .BAT NAMED BY THE .cfg is followed once, as AUTOEXEC.BAT's own target
       already was (parse_batch). The imager writes `DUKE1.BAT` in [autoexec]
       for Duke Nukem 1, whose DUKE1.BAT is the one line `dn1`: handed to the
       MZ loader the four bytes failed as a header and the title came up as
       the built-in demo pattern (console, 2026-12-04). */
    char bprog[64], btail[64];
    {
        size_t n = strlen(full);
        if (n > 4 && !strncasecmp(full + n - 4, ".BAT", 4)) {
            if (parse_batch(full, bprog, sizeof(bprog), btail, sizeof(btail), 1) != 0)
                return -1;
            path_join(full, sizeof(full), x86_dos_get_cwd(), bprog);
            if (!*tail)
                tail = btail;
        }
    }
    resolve_program_ext(full, sizeof(full));
    return first ? x86_dos_exec(full, tail) : x86_dos_exec_next(full, tail);
}

static int launch_chain_next(void)
{
    char cmd[X86_SETTINGS_STR_MAX];
    const char *src, *tail = "";
    int first = (chain_off == 0);
    /* A program that is not there is SKIPPED, not the end of the chain: a
       missing driver must not cost the game its launch. */
again:
    if (chain_off < 0)
        return 0;
    tail = "";
    src = x86_settings_str(X86_STR_PRE) + chain_off;
    while (*src == ' ' || *src == ';')
        src++;
    if (*src) {
        unsigned n = 0;
        while (src[n] && src[n] != ';' && n < sizeof(cmd) - 1)
            n++;
        memcpy(cmd, src, n);
        cmd[n] = 0;
        chain_off = (int16_t)(src + n - x86_settings_str(X86_STR_PRE));
        char *t = strchr(cmd, ' ');
        if (t) { *t = 0; tail = t + 1; }
    } else {                            /* `pre` is done: the game, last */
        snprintf(cmd, sizeof(cmd), "%s", x86_settings_str(X86_STR_ENTRY));
        tail = x86_settings_str(X86_STR_ARGS);
        chain_off = -1;
    }
    if (exec_program(cmd, tail, first) == 0)
        return 1;
    goto again;
}

/* All of a FATFS but its last field, the 512-byte sector window: x86_hostfs.c
   answers from the card's files and has no sectors. */
static uint32_t dsk_fs_mem[offsetof(FATFS, win) / 4u];
_Static_assert(offsetof(FATFS, win) % 4u == 0, "dsk_fs_mem");
#define dsk_fs (*(FATFS *)dsk_fs_mem)

/*
 * COMMAND.COM's search order for a program named WITHOUT an extension:
 * NAME.COM, then NAME.EXE. AUTOEXEC.BAT files written for real DOS say `CAT`,
 * not `CAT.EXE` -- Alley Cat's own does -- and x86_dos_exec() takes the name
 * literally, so such a disk fell back to the built-in demo with rc -1 and no
 * other symptom. A name that already has an extension is left alone, and so is
 * one where neither file exists (the exec then fails exactly as before).
 */
static void resolve_program_ext(char *full, size_t cap)
{
    static const char *const ext[2] = { ".COM", ".EXE" };
    const char *base = full;
    size_t n;
    unsigned i;
    for (const char *c = full; *c; c++)
        if (*c == '/' || *c == '\\')
            base = c + 1;
    if (strchr(base, '.'))
        return;
    n = strlen(full);
    if (n + 5 > cap)
        return;
    for (i = 0; i < 2; i++) {
        FILINFO fi;
        memcpy(full + n, ext[i], 5);
        if (f_stat(full, &fi) == FR_OK)
            return;
    }
    full[n] = 0;
}

static int mount_guest_disk(void)
{
    if (!ACTIVE_FILE || !ACTIVE_FILE->path[0])
        return -1;
    strncpy(dsk_path, ACTIVE_FILE->path, sizeof(dsk_path) - 1);
    {
        /* /roms/dos/DOOM.dos -> C: is /dos/DOOM (x86_hostfs.c). */
        char root[48];
        const char *b0 = strrchr(dsk_path, '/');
        b0 = b0 ? b0 + 1 : dsk_path;
        title_root(root, sizeof(root));
        /* A launcher whose folder is missing gets an empty C: rather than no
           game: the probe's helper cannot create directories, so this is how
           a title's folder first reaches a card over the probe. */
        if (hostio_stat(root, NULL) != 2)
            hostio_mkdir(root);
        x86_hostfs_set_root(root);
        x86_hostfs_set_a("");
        /* What the core writes goes to the data folder, out of /dos (the
           games' folders only): /roms/dos/DOOM.dos ->
           /data/dos/dosat/DOOM.ftd. The same folder as the titles'
           .cfg files, which never share a name with these. */
        hostio_mkdir(X86_DATA_DIR);
        snprintf(side_path, sizeof(side_path), X86_DATA_DIR "/%s", b0);
    }
    if (f_mount(&dsk_fs, "", 1) != FR_OK)
        return -1;
    /* A partitioned image is a hard disk: the guest runs from C:. */
    x86_dos_cur_drive = dsk_fs.volbase ? 2 : 0;
    dsk_mounted = 1;
    return 0;
}

/* ---------------------------------------------------------------------------
 * The OSK's disk menu (x86_osk.h): the folders beside A:'s (a_walk, below).
 *
 * Listed through the FIRMWARE's FatFs (the ABI's f_opendir/f_readdir; this
 * file sees the firmware's ff.h, so DIR and FILINFO are its layout), in
 * directory order. Names are kept truncated for display only; inserting
 * re-reads the directory for the full name.
 *
 * THE TABLE LIVES IN THE AHB HEAP, allocated the first time the menu opens,
 * NOT in .bss: RAM_EMU is the guest's pager pool, and as .bss this table and
 * its path buffer measured one 4 KB guest frame at tier 2 (150 instead of 151).
 * A refused allocation just shows an empty list.
 * ------------------------------------------------------------------------- */
#define DSK_MENU_MAX  24
#define DSK_MENU_NAME 24      /* 23 chars shown; the insert re-reads the full name */
typedef struct {
    char path[160];           /* A:'s folder after a swap; longer refuses */
    char name[DSK_MENU_MAX][DSK_MENU_NAME];
} dsk_menu_t;
static dsk_menu_t *dsk_menu;
static uint8_t dsk_menu_n;
static int8_t  dsk_menu_cur = -1;
volatile uint32_t dsk_swaps = 0;              /* host-readable: menu inserts done */

/* Host buffers for the I/O layer (the SB direct-DAC FIFO): the AHB heap, like
   the disk cache and the OSK's disk table -- never RAM_EMU, which is guest
   frames. Asked for lazily, so a title that never needs one costs nothing. */
X86_UC_TEXT(io_alloc_ahb) static void *io_alloc_ahb(uint32_t bytes)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    void *p = (void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_AHB, 1, bytes);
#if X86_FLASH_TIER
    if (!p && ft_index_give(abi))       /* a sound buffer goes before a later capture */
        p = (void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_AHB, 1, bytes);
#endif
    return p;
}

/*
 * THE FOLDER CORE'S DISK KEY: drive A: is a folder inside C: (`mount a
 * DISCOS\DISCO1`, x86_hostfs.c), and "changing the disk" is moving it to
 * another folder BESIDE that one -- DISCOS\DISCO2, DISCOS\DISCO3. So the menu
 * lists the folders next to A:'s, and a title without `mount a` has none.
 * Open files are left alone: an installer closes them before it asks.
 */
static int a_walk(int want, char *name, unsigned cap)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    DIR dir;                  /* on the stack: .bss is guest frames */
    FILINFO fi;
    char path[96];
    const char *a = x86_hostfs_a();
    const char *slash = strrchr(a, '/');
    unsigned pl = slash ? (unsigned)(slash - a) : 0;
    int seen = 0, rc = -1;

    if (!a[0])
        return -1;
    title_root(path, sizeof(path));
    size_t n = strlen(path);
    if (pl) {
        if (n + 1 + pl >= sizeof(path))
            return -1;
        path[n++] = '/';
        memcpy(path + n, a, pl);
        path[n + pl] = 0;
    }
    if (abi->f_opendir(&dir, path) != FR_OK)
        return -1;
    while (abi->f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
        if (!(fi.fattrib & AM_DIR) || (fi.fattrib & (AM_HID | AM_SYS)) || fi.fname[0] == '.')
            continue;
        if (want >= 0) {
            if (seen++ == want) {
                strncpy(name, fi.fname, cap - 1);
                name[cap - 1] = 0;
                rc = (int)pl;
                break;
            }
            continue;
        }
        if (seen >= DSK_MENU_MAX)
            break;
        strncpy(dsk_menu->name[seen], fi.fname, DSK_MENU_NAME - 1);
        if (!strcasecmp(fi.fname, slash ? slash + 1 : a))
            dsk_menu_cur = (int8_t)seen;
        seen++;
    }
    abi->f_closedir(&dir);
    return want >= 0 ? rc : seen;
}

int x86_osk_disk_scan(void)
{
    if (!dsk_menu)
        dsk_menu = (dsk_menu_t *)gw_firmware_abi()->mem_ctl(GW_MEM_OP_ALLOC,
                                                    GW_MEM_AHB, 1, sizeof(dsk_menu_t));
    dsk_menu_cur = -1;
    int n = dsk_menu ? a_walk(-1, NULL, 0) : 0;
    dsk_menu_n = (uint8_t)(n < 0 ? 0 : n);
    return dsk_menu_n;
}

const char *x86_osk_disk_name(int i)
{
    return (i >= 0 && i < dsk_menu_n) ? dsk_menu->name[i] : "";
}

int x86_osk_disk_current(void) { return dsk_menu_cur; }

int x86_osk_disk_insert(int i)
{
    char name[64];
    if (i == dsk_menu_cur)
        return 0;
    if (i < 0 || i >= dsk_menu_n)
        return -1;
    int pl = a_walk(i, name, sizeof(name));
    if (pl < 0 || (size_t)pl + 1 + strlen(name) >= sizeof(dsk_menu->path))
        return -1;
    char *p = dsk_menu->path;
    memcpy(p, x86_hostfs_a(), (size_t)pl);
    p[pl] = pl ? '/' : 0;
    strcpy(p + (pl ? pl + 1 : 0), name);
    x86_hostfs_set_a(p);
    dsk_menu_cur = (int8_t)i;
    dsk_swaps++;
    return 0;
}

/* x86_mod.c's reader: X86_MOD_DIR/<NAME>.BIN (/cores/dosat) through the firmware's stdio. */
static int mod_read_card(const char *name, void *dst, uint32_t off, uint32_t n)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char path[32] = X86_MOD_DIR "/";
    size_t len = strlen(path);
    for (size_t i = 0; name[i] && len < sizeof(path) - 5; i++)
        path[len++] = name[i];
    memcpy(path + len, ".BIN", 5);
    FILE *f = abi->fopen(path, "rb");
    if (!f)
        return -1;
    int ok = abi->fseek(f, (long)off, SEEK_SET) == 0
             && abi->fread(dst, 1, n, f) == n;
    abi->fclose(f);
    return ok ? 0 : -1;
}

static void ahb_lend(void);

/* Once a launch: in RAM_UC, whose room the hot pieces of x86_nor.c left when
   they moved to RAM_EMU (dos_core.ld). */
volatile uint32_t guest_restarts;
static void arena_loan_reclaim(void);
static uint8_t guest_again;             /* 1: reset the machine before the next frame */
extern volatile uint32_t x86_ss_loads;
X86_UC_TEXT(guest_reset) static void guest_reset(void)
{
    memset(cpu_state_ptr, 0, sizeof(X86CPUState));
    if (x86_mod_jit)
        x86_jit_flush();            /* its table of blocks was in there */
    cpu_state_ptr->sp_wrap = X86_SP_WRAP_16;
    /* A reset machine's system timer is at its boot divisor again. Leaving a
       previous guest's 140 Hz in place would run the next one's clock 7.7x
       fast, which is the same defect in the opposite direction. */
    x86_io.pit0_reload = 0;
    x86_io.pit0_access = 0;
    x86_io.pit0_latched = 0;
    for (int i = 0; i < 6; i++)
        cpu_state_ptr->segs[i].limit = 0xFFFF;   /* real mode: 64 KB segments */
    /* CS.D stays clear: real mode is 16-bit, which is now genuinely different
       from 32-bit rather than the same handlers under another name. */

    x86_unmap_all();

    /*
     * Guest RAM is DEMAND PAGED now, not mapped 1:1 up front.
     *
     * The pager gets exactly the same AXI the eager mapping used, so at this
     * size nothing can be evicted and the guest sees identical memory -- the
     * pages simply bind on first touch instead of at reset. That is the point
     * of doing it at this size first: the whole fault path is exercised by
     * every title, under conditions where a shortage is impossible, before the
     * pool is ever made smaller than the working set.
     *
     * The window is [0, 640 KB). Everything above it -- VRAM, the mode 13h
     * aperture, the open-bus filler, the BIOS id page -- is a FIXED mapping to
     * real hardware storage and must never be paged, which is expressed by
     * simply not giving those pages to the pager.
     */
    x86_pager_reset();
    x86_pager_own(0, GUEST_RAM_SIZE / 4096u);
    /* The slot map covers exactly the pages the pager can hand to a
       backing-store callback -- the same two windows, and nothing else. */
    x86_pgf_map_init(GUEST_RAM_SIZE / 4096u,
                     X86_EMS_BACK_PAGE, X86_EMS_BACK_PAGES);
    x86_pgf_map_add(X86_HMA_FIRST_PAGE, X86_HMA_PAGES);   /* see x86_pgfile.h */
    x86_pgf_map_add(X86_UMB_FIRST_PAGE, X86_UMB_PAGES);   /* XMS AH=10h, x86_xms.c */
    /*
     * The SECOND window: EMS's logical pages, at linear 4 MB.
     *
     * They have to be pager pages rather than a byte range of the file the way
     * XMS is, because an EMS page mapped into the page frame is read by
     * ORDINARY GUEST INSTRUCTIONS and therefore has to be able to occupy a
     * frame (x86_ems.h). No real-mode segment:offset can name linear 4 MB --
     * FFFF:FFFF is 0x10FFEF -- so nothing but x86_ems.c ever reaches it, and
     * its pagefile slots (4 MB..5 MB of x86page.swp) sit below the XMS store at
     * 8 MB by the same arithmetic that keeps XMS off the pager's slots.
     */
    x86_pager_own_aux(X86_EMS_BACK_PAGE, X86_EMS_BACK_PAGES);
    if (guest_ram)
        /* POOL BYTES, not guest bytes. A frame is 4,104 bytes now -- 4,096 of
           guest space plus the eight the seam writes into (x86_pager.h). Handing
           this GUEST_RAM_SIZE would yield 159 frames for 160 pages and quietly
           turn a pool that cannot evict into one that must. */
        /* guest_ram_pages, NOT GUEST_RAM_SIZE/4096: the pool is sized to the
           RAM_EMU that was actually free (see the claim). Handing this the
           nominal count would describe frames that do not exist. */
#ifdef X86_DBG_FRAMES_LESS      /* measurement only: how fault rate scales with the pool */
        x86_pager_add_frames(guest_ram, X86_PG_POOL_BYTES(guest_ram_pages - X86_DBG_FRAMES_LESS));
#else
        x86_pager_add_frames(guest_ram, X86_PG_POOL_BYTES(guest_ram_pages));
#endif
    /* The module slot is two more guest frames until a module needs it. */
    x86_mod_reset();
    x86_mod_set_reader(mod_read_card);
    x86_mod_set_slot(mod_slot, mod_slot ? X86_MOD_SLOT_BYTES : 0,
                     mod_slot && x86_pager_lend_slot(2, mod_slot, X86_MOD_SLOT_BYTES) == 0);
    ahb_lend();
    /*
     * The FILE tier. Without this call there is no backing store at all: the
     * victim picker may then only ever evict a page it can DROP, donation is
     * refused outright (x86_pager.h: "SAFE ONLY BECAUSE EVICTION EXISTS"), and
     * a pool smaller than the working set is a hard X86_EXIT_MEM_FAULT. This is
     * the one call the whole mechanism was waiting on.
     *
     * If the file cannot be made the pager is left with no backing store, which
     * is the SAME state the tree was in before -- donation refuses, nothing is
     * lost, and pgf_result says why.
     */
    {
        extern void (*x86_dos_io_yield)(void);
        x86_dos_io_yield = xms_audio_yield;     /* AH=3Fh, between pages */
    }
    if (pgf_open_file() == 0) {
        x86_pager_set_backing(pgf_read, pgf_write);
        x86_pager_set_clean_first(XMS_ALIAS_FIRST_PAGE);
#if X86_FLASH_TIER
        x86_pager_set_direct(pgf_direct);
#endif
        /* And XMS, out of the same file above every slot the pager owns.
           X86_XMS_DEFAULT_KB is what AH=08h will advertise; it is bounded by
           the card and by transfer time, NOT by the AXI pool -- no XMS byte is
           ever in a frame. See x86_xms.h. */
        /* PER TITLE, when the .cfg says so. `[dos] xms = false` or
           `xms_kb = N`. "Unspecified" is base_is_set() answering 0, NOT the
           value 0 -- which is exactly what lets `xms = false` mean "advertise
           none" and still be distinguishable from saying nothing at all. So a
           title with no .cfg gets X86_XMS_DEFAULT_KB, unchanged, as it does
           today. The pagefile still has the final veto: no file, no XMS,
           whatever a .cfg asked for (the else branch below). */
        if (x86_mod_xms) {
        x86_xms_set_backing(xms_open, xms_close, xms_read, xms_write,
                            x86_settings_base_is_set(X86_SET_XMS_KB)
                                ? (uint32_t)x86_settings_get(X86_SET_XMS_KB)
                                : X86_XMS_DEFAULT_KB);
        x86_xms_set_yield(xms_audio_yield);
        x86_xms_set_pause(xms_pause_due);
        }
    } else {
        x86_pager_set_backing(NULL, NULL);
        x86_pager_set_direct(NULL);
        /* No file, no extended memory, and INT 2Fh AX=4300h then answers
           "absent". Advertising XMS with nowhere to put a byte is the failure
           this project keeps hitting: the guest believes it, allocates, moves,
           and dies somewhere unrelated. */
        if (x86_mod_xms)
            x86_xms_set_backing(NULL, NULL, NULL, NULL, 0);
    }
    x86_video_map();

    /* What INT 12h and 0040:0013 will report, taken from the allocation that
       actually happened rather than from a constant that can drift away from
       it. */
    x86_bios_conv_kb = GUEST_RAM_SIZE / 1024u;
    x86_bios_init();
    /* Take over the vectors we serve. The guest reaches us through a planted
       0F 0B stub, so a program that hooks or chains one still works.
       0x11/0x12/0x15 are the machine-description calls: they were reaching the
       bare IRET, which hands the guest back its own AX and reads as a
       successful answer -- see x86_bios.c and tests/test_sysinfo.py. */
    static const uint8_t hle_vectors[] = {
        0x08, 0x09, 0x10, 0x11, 0x12, 0x15, 0x16, 0x1A, 0x20, 0x21, 0x2F,
        0x33,   /* answers only under `mouse = on` -- x86_mouse.h */
        0x27,   /* .COM TSR exit (Rick 2's SOUND.COM): a bare IRET ran on
                   into the bytes after it */
        0x29,   /* DOS fast console output: a 1 KB Sokoban draws its whole
                   board through it, and the bare IRET drew nothing */
        0x70,   /* the clock chip's interrupt, for one nobody hooked */
    };
    x86_hle_install(hle_vectors, sizeof(hle_vectors));

    /*
     * Upper memory. A real machine has ROM and adapter space from 0xA0000 up,
     * and a system tool scans it looking for option-ROM signatures. Leaving it
     * unmapped makes every one of those probes fault.
     *
     * Backing it properly would cost 384 KB of pool. Instead one page of 0xFF
     * -- open bus, which is what unpopulated memory reads as -- is ALIASED
     * across the whole region: the fold maps each granule independently, so 96
     * entries can share one page for 4 KB total. A scan reads 0xFF, finds no
     * signature, and moves on.
     */
    if (upper_filler) {
        memset(upper_filler, 0xFF, 4096);
        for (uint32_t lin = 0xA0000u; lin < 0x100000u; lin += 4096u)
            x86_map_fixed(lin, upper_filler, 4096u);
    }
    x86_video_map();                 /* VRAM overlays its part of that range */

    /* The identification bytes need their own page: they must persist, and
       everything else in the region is a shared alias. */
    if (bios_id_page) {
        memset(bios_id_page, 0xFF, 4096);
        x86_map_fixed(0xFF000u, bios_id_page, 4096u);
        /* Only when the filler really is the next byte: the fallback
           allocations put them anywhere. */
        if (upper_filler && upper_filler == bios_id_page + 4096)
            x86_seam_fixed_slack(0xFFu, upper_filler);
    }
    x86_bios_rom_install();
    x86_rom_protect(upper_filler, bios_id_page);    /* F0000-FFFFF: no stores */

    /*
     * EMS, and it is set up HERE rather than beside XMS above for one reason:
     * it CHECKS that its page frame is free before it claims it, and the upper
     * megabyte is not mapped until the block just above. Moving this call back
     * up would make the check read sixteen FOLD_INVALID entries and refuse the
     * interface on a machine where the frame is perfectly free.
     *
     * The size is honest the same way X86_XMS_DEFAULT_KB is: EMS pages are
     * pager pages, and with no pagefile the pager cannot evict, so every page
     * EMS handed out would have to stay resident forever out of a 160-frame
     * pool. So no pagefile means ZERO pages, which means EMMXXXX0 does not
     * open and the INT 67h vector is left on the bare IRET -- absent, rather
     * than present and about to lose the guest's memory.
     */
    /* PER TITLE, same rule and same reason as XMS above: `[dos] ems = false`
       or `ems_kb = N`, in 16 KB logical pages. The .cfg parser has already
       refused anything that is not a whole number of pages -- a reservation
       that cannot hold one leaves a physical frame page pointing at scratch,
       which is the silent-discard failure x86_ems.c is written around. Capped
       at X86_EMS_PAGES because that is the aux window the pager was actually
       given at reset; asking for more could only be honoured by giving less. */
    {
        uint32_t pages = X86_EMS_PAGES;
        if (x86_settings_base_is_set(X86_SET_EMS_KB)) {
            pages = (uint32_t)x86_settings_get(X86_SET_EMS_KB) / 16u;
            if (pages > X86_EMS_PAGES)
                pages = X86_EMS_PAGES;
        }
        if (x86_mod_ems)
            x86_ems_set_backing(pgf_ready ? pages : 0u);
    }

    /* Everything above 1 MB wraps to the bottom, as it does with A20 masked. */
    x86_mem_wrap_1mb();

    x86_dos_arena_init();
    x86_dos_arena_limit((unsigned)x86_settings_get(X86_SET_CONV_KB));
    x86_clock_hold_all = x86_settings_get(X86_SET_HOLD_CLOCK) ? 1u : 2u;
    /* x86_ems.c lives above __MOD_EMS_START__: with `ems = false` that code
       is guest RAM by now, and calling into it is a jump into the guest
       (Lemmings BSODed here). Every EMS call from here is behind the flag. */
    if (x86_mod_ems)
        x86_ems_set_version(x86_settings_get(X86_SET_EMS_VERSION) == 40 ? 0x40u : 0x32u);

    /* Load the real program if the disk mounted; fall back to the built-in
       demo so a missing or unreadable .dsk shows a picture rather than a black
       screen with no explanation. */
    char startup[64];
    char cmdtail[64];
    dsk_startup_ok = 0;
    dsk_exec_rc = 0xFFFFFFFF;

    /*
     * ---- THE .cfg's LAUNCH PARAMETERS ---------------------------------------
     *
     * `[autoexec]` (or `entry`/`args`/`cwd` written out) OVERRIDES what the
     * guest's own AUTOEXEC.BAT names. Applied here, between the mount and the
     * exec, because that is the only point where both the disk is readable and
     * nothing has been launched yet.
     *
     * `use_cmdtail` is the pre-existing knob and keeps its pre-existing meaning
     * -- it decides whether the GUEST's tail is passed on. It is deliberately
     * NOT consulted for a tail this file named: an `args` line is somebody
     * stating the whole launch, and making it conditional on a second setting
     * would mean a .cfg that reads as complete and silently is not.
     */
    if (dsk_mounted && x86_settings_str_is_set(X86_STR_ENTRY)) {
        const char *e = x86_settings_str(X86_STR_ENTRY);
        const char *a = x86_settings_str(X86_STR_ARGS);
        const char *d = x86_settings_str(X86_STR_CWD);

        /* The .cfg names the program, so AUTOEXEC.BAT is not followed -- but
           its MD lines still are: they are how scripts/dsk2dir.py gives a
           title folder its directories over the probe. Its CD is undone by
           the set_cwd below. */
        {
            char bp[16], bt[4];
            (void)parse_batch("AUTOEXEC.BAT", bp, sizeof(bp), bt, sizeof(bt), 0);
        }
        /* find_startup_program() would otherwise set the CWD itself, so the
           .cfg's has to be installed instead of it, not before it. */
        if (x86_settings_str_is_set(X86_STR_FLOPPY))
            x86_hostfs_set_a(x86_settings_str(X86_STR_FLOPPY));
        /* `d:` / `a:` in [autoexec] (x86_cfg.c): the launch starts on that
           drive -- an installer run from its CD or its floppies. */
        if (d[0] && d[1] == ':' && (d[0] | 32) != 'c') {
            unsigned l = (unsigned)((d[0] & ~32) - 'A');
            if (x86_cd_letter && l == x86_cd_letter)
                x86_cd_chdir(d + 2);
            else if (l < 2u && x86_hostfs_a()[0])
                x86_dos_cur_drive = 0;
            x86_dos_set_cwd("");
        } else
            x86_dos_set_cwd(d[0] && d[1] == ':' ? d + 2 : d);
        snprintf(startup, sizeof(startup), "%s", e);
        snprintf(cmdtail, sizeof(cmdtail), "%s", a);
        dsk_startup_ok = 1;
        /* A tail this file named is passed WHATEVER use_cmdtail says -- see
           above -- so force the flag the exec below reads rather than adding a
           second branch to the call. */
        guest_use_cmdtail = 1;
        printf("DOS: cfg launch '%s' '%s' in '%s'\n", startup, cmdtail, d);
    } else if (dsk_mounted && find_startup_program(startup, sizeof(startup),
                                            cmdtail, sizeof(cmdtail)) == 0) {
        dsk_startup_ok = 1;
        /* PER TITLE now, as well as host-overridable: `use_cmdtail` in the
           .cfg reaches the same flag the debug backend writes. A .cfg that
           says nothing leaves it exactly where it was. */
        if (x86_settings_base_is_set(X86_SET_USE_CMDTAIL))
            guest_use_cmdtail = (uint32_t)x86_settings_get(X86_SET_USE_CMDTAIL);
        /* Host-overridable command tail. AUTOEXEC.BAT decides by default --
           TOPBENCH.dsk asks for "-l", its continuous scoring loop. Clear
           guest_use_cmdtail (over the debug backend, or here) to launch the
           program bare, which for TOPBENCH is its interactive menu UI. */
    }
    if (dsk_startup_ok) {
        /*
         * THE [autoexec] LAUNCH NEVER RAN. This exec used to sit inside the
         * AUTOEXEC.BAT branch alone, so a .cfg that named its program -- the
         * documented way -- set everything up and then exec'd nothing: rc
         * stayed -1 and the built-in demo pattern came up instead. It is
         * reached from both branches now.
         *
         * `pre` (the earlier [autoexec] lines) runs FIRST, one program after
         * another, and the game last: x86_dos.c asks launch_chain_next() for
         * the next one whenever the root program exits or stays resident.
         */
        if (dsk_mounted && x86_settings_str_is_set(X86_STR_PRE)
            && x86_settings_str_is_set(X86_STR_ENTRY)) {
            chain_off = 0;
            x86_dos_set_chain(launch_chain_next);
            dsk_exec_rc = launch_chain_next() ? 0u : 0xFFFFFFFFu;
        } else {
            /* The program lives in the CWD the batch file changed to, and
               x86_dos_exec takes a FatFs path rather than a guest one, so the
               prefix is applied here rather than in dos_path_from_guest(). */
            dsk_exec_rc = (uint32_t)exec_program(startup,
                                                 guest_use_cmdtail ? cmdtail : "", 1);
        }
    }
    if (dsk_exec_rc != 0) {
        /*
         * guest_ram is a page POOL, not a flat image of the low megabyte, so
         * `guest_ram + 0x100` was the pool's first frame and NOT guest linear
         * 0x100. The demo was written somewhere the guest never executes, and
         * the guest instead started at 0000:0100 -- inside the IVT -- and ran
         * table bytes as code. Write it through the pager like everything
         * else, and pin CS to 0 so 0000:0100 is where the bytes actually are.
         */
        x86_guest_copy_in(0x100, demo_guest, sizeof(demo_guest));
        cpu_state_ptr->segs[1].sel = 0;
        cpu_state_ptr->segs[1].base = 0;
        cpu_state_ptr->eip = 0x100;
        cpu_state_ptr->regs[4] = 0xFFFE;
    }
    cpu_state_ptr->eflags = 0x0202;              /* IF set, bit 1 reserved-1 */
    cpu_state_ptr->hle_enabled = 1;

    /* A first slice, replaced on the very next iteration by the wall-clock
       budget (see the three-clock block). The PIT exit is what ends a slice.
       It is NOT the clock -- the BIOS tick comes from real time -- it is how
       often we come up for air to render, poll and feed audio. The CGA
       retrace bit is derived from how far this counter has run down, so a
       slice is also the emulated machine's notion of a display frame. */
    x86_osk_reset();
    cpu_state_ptr->pit_reload = guest_slice_now ? guest_slice_now : 20000u;
    x86_pit_counter_forced(cpu_state_ptr->pit_reload);
}

/* The reset button: the devices as the BIOS leaves them, by their own ports, and the
   launch again. The title's files are closed first, or the card keeps them open. */
__attribute__((cold, noinline, optimize("Os"))) static void guest_restart(void)
{
    static const uint16_t post[][2] = {
        { 0x20, 0x20 }, { 0x20, 0x20 }, { 0x20, 0x20 },     /* end whatever was in service */
        { 0x21, 0xB8 }, { 0xA1, 0xFF }, { 0x20, 0x0A },
        { 0x61, 0 }, { 0x92, 0 },
        { 0x226, 1 }, { 0x226, 0 }, { 0x0D, 0 }, { 0xDA, 0 }, { 0x0F, 0x0F }, { 0xDE, 0x0F },
    };

    guest_again = 0;
    guest_restarts++;
    x86_dos_disk_changed();
    /* The card gives back the frames it borrowed BEFORE the pager counts its pool again:
       kept, they were guest RAM and video memory at once (UGH's logo came out cut). */
    arena_loan_reclaim();
    x86_video_set_mode(3);
    if (x86_pg_donated)
        gw_firmware_abi()->odroid_system_switch_app(0);     /* never seen: the list, then */
    for (unsigned i = 0; i < sizeof(post) / sizeof(post[0]); i++)
        x86_port_write(post[i][0], post[i][1], 1);
    if (x86_opl_present())
        x86_opl_reset();
    x86_mouse_reset_state();
    x86_seam_reset();
    x86_io.kbd_head = x86_io.kbd_tail = 0;
    guest_halted = 0;
    hlt_wait = 0;
    guest_reset();
}

/*
 * Gamepad -> scancodes.
 *
 * Edge-triggered: a make code when a button goes down, a break code when it
 * comes up, exactly as a keyboard controller reports. Level-triggering would
 * flood the queue and leave a game seeing an endless key repeat.
 *
 * Modelled at this level on purpose: ports and IRQs behave identically in real
 * and protected mode, so nothing here has to be revisited for protected mode,
 * and a game that installs its own INT 09h and reads port 0x60 directly -- as
 * most action games do -- needs no BIOS layer at all.
 */
/*
 * The machine has SIX buttons a guest may use: the d-pad, A, B, GAME and TIME.
 * The firmware reports GAME as ODROID_INPUT_START and TIME as
 * ODROID_INPUT_SELECT (odroid_input.c), so "Start" and "Game" are one physical
 * button and so are "Select" and "Time" -- there is no fourth face button to
 * give away.
 *
 * Which key each one sends is not cosmetic. Alley Cat opens with
 * "Do you want to use a joystick (Y/N)?" and reads port 0x60 for the answer:
 * with the previous table (Ctrl / Enter / Esc) NO button could produce a Y or
 * an N, so the game sat on that prompt forever and every later press went to a
 * program that had not started. That is the whole of "the guest ignores the
 * keyboard" -- the delivery chain underneath was already working.
 *
 * N, not Y, on the shared TIME/SELECT button: answering "no joystick" is what
 * puts the game on the keyboard we actually emulate. Y is unreachable until
 * the GAME button's on-screen keyboard exists.
 */
/* Indexed by the bit numbering poll_input builds below from the ODROID_INPUT_*
   enum -- the compiler resolves the enum, so this order is ours and is correct
   by construction. Do NOT "fix" it against odroid_input.h.
   0 means the button is deliberately bound to nothing.
   THIS IS THE DEFAULT, not the binding: a title's .cfg can replace any entry
   but GAME with a [gamepad] section (x86_pad.h), keys and combos alike. */
static const uint8_t pad_scancode[10] = {
    X86_PAD_EXT | 0x48,  /* UP    -> Up arrow, the grey one (E0 48) */
    X86_PAD_EXT | 0x50,  /* DOWN  -> Down arrow  */
    X86_PAD_EXT | 0x4B,  /* LEFT  -> Left arrow  */
    X86_PAD_EXT | 0x4D,  /* RIGHT -> Right arrow */
    0x39,  /* A                       -> Space       */
    0x1C,  /* B                       -> Return (owner's layout, 2026-10-22:
              A Space, B Return, START Y, SELECT N, TIME Esc) */
    0x00,  /* ODROID_INPUT_START = GAME button: reserved for the on-screen
              keyboard toggle (8086tiny docs/input/02 decided this deliberately:
              PAUSE belongs to retro-go, so GAME is the only usable door) */
    0x01,  /* ODROID_INPUT_SELECT = TIME button -> Esc */
    0x15,  /* ODROID_INPUT_X = physical START   -> Y. Zelda-only in
              8086tiny's notes, but THIS unit reports it (raw pad bit 11). */
    0x31,  /* ODROID_INPUT_Y = physical SELECT  -> N   */
};

/*
 * ===========================================================================
 * The emulated CPU's speed, as a Retro-Go game-options entry.
 * ===========================================================================
 *
 * common_emu_input_loop() takes an options array and shows it in the PAUSE/SET
 * menu; we used to pass NULL, so guest_kips was reachable only over the debug
 * probe. The rungs are the KIPS_* profiles above, MAX first because that is the
 * default.
 *
 * Three things here are load-bearing, each of them a hardfault or a wrong
 * reading if got wrong:
 *
 *   - `value` must point at MUTABLE, caller-owned storage. The callback writes
 *     the rendered value into option->value, so a string literal there is a
 *     write to flash. It is static rather than automatic so it also outlives
 *     the dialog, which keeps the pointer.
 *   - the array is terminated with ODROID_DIALOG_CHOICE_LAST, and the repaint
 *     callback is NEVER NULL (see core_repaint).
 *   - the value is re-rendered on EVERY event, including the plain repaint,
 *     because the dialog draws from the buffer rather than from our state.
 */
#define CPU_OPTION_ID     100
#define NOR_OPTION_ID     101
#define BASS_OPTION_ID    102
#define HISS_OPTION_ID    103

/*
 * The label carries the rung's OWN kips number, because the name alone cannot
 * be compared against anything. "386DX 25" says nothing about whether the
 * silicon can serve it; "386DX 25 (4.5k)" sits next to a measured
 * guest_ips_achieved of ~5500k and the answer is immediate. Max has no number
 * because it has no target -- that is the whole meaning of unthrottled.
 */
static const uint16_t cpu_profile_kips[] = {
    KIPS_MAX, KIPS_8088_477, KIPS_286_8, KIPS_286_12, KIPS_386SX_16, KIPS_386DX_25,
};
static const char *const cpu_profile_name[] = {
    "Max", "8088 4.77 (330)", "286 8MHz (800)", "286 12MHz (1.2k)",
    "386SX 16 (2.5k)", "386DX 25 (4.5k)",
};
#define CPU_PROFILE_COUNT ((int)(sizeof(cpu_profile_kips) / sizeof(cpu_profile_kips[0])))
/* The two arrays are indexed by the same variable; a mismatch reads off the
   end of one of them and the menu shows a wild pointer. */
_Static_assert(sizeof(cpu_profile_name) / sizeof(cpu_profile_name[0])
               == (size_t)CPU_PROFILE_COUNT,
               "cpu_profile_name and cpu_profile_kips must stay the same length");

/*
 * ===========================================================================
 * PER-TITLE SETTINGS -- the retro-go binding. The other half is x86_settings.c
 * (the format and the policy) and x86_cfg.c (the DOSBox-syntax text parser),
 * neither of which does any I/O at all.
 * ===========================================================================
 *
 * Brought over from the prior DOS port, whose split this keeps: THAT is what
 * lets tests/test_settings.py grade the whole format natively, with no target,
 * while this file stays small enough to read in one sitting. All of it is COLD
 * PATH -- once at launch, once per menu change.
 *
 * ---- FILE HANDLES. OPEN, READ, CLOSE. NEVER HELD. -------------------------
 *
 * MAX_OPEN_FILES is 8 across the WHOLE firmware. This core already holds the
 * pagefile's handle for its entire run (pgf_fp, and the comment above it says
 * what re-opening it cost), the launcher holds its own, and EXHAUSTION IS
 * SILENT: every other fopen() starts returning NULL and the UI degrades with
 * nothing logged. The prior port records its whole launcher rendering as
 * DIAMONDS because of exactly this. Each of the three functions below takes at
 * most ONE handle and gives it back before it returns, and none of them runs
 * while the pagefile is open -- the two loads happen before guest_reset().
 *
 * ---- WHICH FILE IS WHICH ---------------------------------------------------
 *
 *   <TITLE>.cfg      HUMAN-AUTHORED, never written by the device. DOSBox
 *                    syntax. Sits beside the .dsk in /roms/dos, which is where
 *                    scripts/common/sdcard.py's compose() already copies it.
 *                    It sets this title's DEFAULTS.
 *   <TITLE>.dosset   THE DEVICE'S, written when the PAUSE/SET menu changes a
 *                    row. Binary, CRC'd, and it records ONLY what differs from
 *                    the default above.
 *
 * NOT /CONFIG. That is retro-go's own global config -- it holds the preselected
 * title and the overclock level and a compose rewrites it wholesale. Per-title
 * settings are a different file with a different lifetime and a different
 * owner, and putting one in the other is how a repack silently eats a user's
 * choices.
 */

/* Read a whole small file into `buf`, and CLOSE IT. Returns the byte count, 0
   for "no file" -- which is not an error and is the common case. */
static size_t settings_slurp(const char *path, unsigned char *buf, size_t cap)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE *f = abi->fopen(path, "rb");
    size_t n = 0;

    if (!f)
        return 0;
    n = abi->fread(buf, 1, cap, f);
    abi->fclose(f);                 /* OPEN, READ, CLOSE -- never held */
    return n;
}

/*
 * `<TITLE>.dsk` -> `<TITLE><suffix>`, in the same directory (a .cfg in its
 * own folder instead: /data/dos/dosat/KEEN4.cfg). The extension is
 * REPLACED, not appended, which is the derivation the prior port used and the
 * one the sidecars already on the card were named by: "KEEN4.dsk" -> "KEEN4.cfg".
 * Deliberately the same, so the files a title can have have names a user can
 * predict.
 *
 * KEYED ON THE PATH AND NOTHING ELSE -- no size, no CRC. The .dosmeta sidecar
 * next door is keyed on the image's bytes so that regenerating a .dsk
 * INVALIDATES it, which is correct for a MEASUREMENT and catastrophic for a
 * PREFERENCE: rebuilding the disk image must not throw away what the user
 * chose. The prior port lost a day to that failure in the other direction.
 *
 * The cost of the choice, stated honestly: rename a .dsk and the settings do
 * not follow it. That is what its savestates and its cover art already do.
 */
#ifndef X86_CFG_DIR
#define X86_CFG_DIR "/data/dos/dosat"
#endif
X86_UC_TEXT(settings_path) static int settings_path(char *out, size_t cap, const char *suffix,
                                                    const char *cfg_dir)
{
    size_t n = 0, cut, dir = 0;
    const char *src = cfg_dir ? dsk_path : SIDE_PATH;

    if (!src[0])
        return -1;
    while (src[n])
        n++;
    cut = n;
    for (size_t i = n; i > 0; i--) {
        if (src[i - 1] == '/') { dir = i; break; }
        if (src[i - 1] == '.' && cut == n) cut = i - 1;
    }
    {
        /* The .cfg lives in `cfg_dir` (X86_CFG_DIR, /data/dos/dosat/), out of
           /roms so the game menu does not list it, and apart from the
           XTulator core's /data/dos/dosxt/ so each core keeps its own .cfg
           for the same image.
           The .dosset the menu writes stays beside the image (cfg_dir NULL). */
        const char *pre = cfg_dir ? cfg_dir : src;
        size_t pl = cfg_dir ? strlen(cfg_dir) : dir;
        size_t sl = 0;
        while (suffix[sl])
            sl++;
        if (pl + 1 + (cut - dir) + sl + 1 > cap)
            return -1;
        memcpy(out, pre, pl);
        if (cfg_dir)
            out[pl++] = '/';
        memcpy(out + pl, src + dir, cut - dir);
        memcpy(out + pl + (cut - dir), suffix, sl + 1);
    }
    return 0;
}

/*
 * THE SOUND CARDS THE TITLE HAS -- decided BEFORE the guest's frame pool is
 * claimed, because one of them is memory the pool can have instead.
 *
 * The FM chip (emu8950's OPL instance, its scratch and x86_opl.c's chunk) is
 * not .bss any more on the main build (X86_OPL_DYNAMIC, Makefile.core): it is
 * allocated here, from the same firmware RAM pool the frames come out of, and
 * ONLY if the title's .cfg did not say `[sblaster] oplmode = none`. So a title
 * that runs on the PC speaker gives those bytes to the guest. `sbtype = none`
 * costs nothing either way; it is read here only so both keys are applied in
 * one place.
 *
 * This is a PEEK: it parses the .cfg into the settings base and reads the two
 * values back, and settings_load() parses it again, for real, after the disk
 * is mounted. Parsing twice is harmless -- x86_cfg_parse(NULL, ...) clears the
 * base first -- and the alternative, moving settings_load() above the pool,
 * would drag the pad, the mouse and the .dosset with it.
 *
 * With no .cfg, or one that does not say, both cards are present: today's
 * machine.
 */
volatile uint32_t sound_opl_bytes = 0;    /* bytes the FM chip was given, 0 = none */

/*
 * OPTIONAL MODULES (x86_modules.h). The .cfg is read here for `[dos] xms` and
 * `ems` alone, before the pool is claimed; settings_load() parses it for real.
 * The pool starts at the first module the title does not want -- unless
 * something has already been taken from it, in which case nothing is given
 * back (the code is simply left there, unused).
 */

X86_UC_BSS(x86_mods_freed) volatile uint32_t x86_mods_freed;   /* bytes */
extern uint8_t __MOD_XMS_START__[], __MOD_FPU_START__[], __MOD_SB_START__[], __MOD_EMS_START__[],
               __MOD_CD_START__[], __MOD_JIT_START__[], __MOD_ONCE_START__[];

/*
 * THE .cfg IS READ HERE, ONCE, AND ONLY HERE (2026-12-02). It used to be
 * parsed three times -- here for the modules, in sound_cards_claim() for the
 * FM chip, and in settings_load() for real -- which kept the parser (x86_cfg.o
 * and x86_pad_parse, ~4.5 KB) resident in RAM_UC for the whole session. Now
 * this parse is the real one: the base, the strings, the [gamepad] table and
 * the mouse driver stay in force, and the parser lives in the ONCE section
 * with this function, given to the guest with it.
 */
extern volatile uint32_t settings_cfg_status, settings_cfg_bytes, settings_cfg_applied,
                         settings_pad_applied, settings_pad_bad;
X86_ONCE_TEXT static int cfg_read_once(void)
{
    char path[sizeof(dsk_path) + 24];
    unsigned char cfgbuf[X86_CFG_MAX_BYTES + 1];   /* stack: see settings_load */
    x86_cfg_result_t res;
    x86_cfg_status_t st = X86_CFG_EABSENT;

    /* No .cfg in force, and the compiled-in buttons, until one says otherwise. */
    x86_cfg_parse(NULL, 0, &res);
    x86_pad_defaults(pad_scancode);
    x86_mouse_reset_state();
    x86_mouse_enabled = 0;
    if (!ACTIVE_FILE || !ACTIVE_FILE->path[0])
        return 0;
    strncpy(dsk_path, ACTIVE_FILE->path, sizeof(dsk_path) - 1);
    /* The folder core's launcher IS the .cfg: /roms/dos/<T>.dos holds the
       same DOSBox-syntax text, and nothing else is looked at -- the folder
       core is meant to stand alone, so /data/dos/dosat stays the .dsk
       core's. An empty .dos is a title with no settings. */
    strncpy(path, dsk_path, sizeof(path) - 1);
    path[sizeof(path) - 1] = 0;
    {
        /* ONE BYTE MORE than the cap: a file exactly one byte too long is
           reported TOOBIG rather than silently read as the largest legal one. */
        size_t n = settings_slurp(path, cfgbuf, sizeof(cfgbuf));
        settings_cfg_bytes = (uint32_t)n;
        st = x86_cfg_parse(cfgbuf, (unsigned long)n, &res);
        if (st == X86_CFG_OK) {
            /* Same bytes, one more section: [gamepad] (x86_pad.h). */
            x86_pad_result_t pr;
            x86_pad_parse(cfgbuf, (unsigned long)n, &pr);
            settings_pad_applied = pr.applied;
            settings_pad_bad = pr.bad;
            /* The driver answers INT 33h only for a title that asks. */
            x86_mouse_enabled = x86_pad_mouse_driver;
        }
    }
    settings_cfg_status = (uint32_t)st;
    settings_cfg_applied = res.applied;
    {
        const char *base = path, *p;
        for (p = path; *p; p++)
            if (*p == '/') base = p + 1;
        x86_cfg_report(base, st, &res);
    }
    return st == X86_CFG_OK;
}

/*
 * `[cpu] overclock` (x86_settings.h). SystemClock_Config() writes all three PLLs,
 * so the panel is back at 60 Hz and the sound's clock at its default: at start-up
 * both are set later anyway (sound_cards_apply, odroid_audio_init), after a POWER
 * sleep overclock_wake() sets them again, because the firmware wakes at its own
 * menu's level. Leaving the title resets the console, and with it the clock.
 */
X86_UC_BSS(x86_overclock) uint8_t x86_overclock;    /* the level this title runs at; 0 = the menu's */
X86_ONCE_TEXT static void overclock_start(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    const uint32_t want = (uint32_t)x86_settings_get(X86_SET_OVERCLOCK);

    if (want <= abi->odroid_settings_cpu_oc_level_get())
        return;
    x86_overclock = (uint8_t)want;
    abi->SystemClock_Config(x86_overclock);
    dwt_calibrate(abi);
}

/*
 * `[cpu] flash_fast` (x86_settings.h): THE FLASH'S CLOCK, AND NOTHING ELSE'S.
 * RETRO-GO reads the flash at the HSI's 64 MHz, or at PLL1's Q output when the
 * console is overclocked (97, 104). At stock the PLL gives 560 MHz to be divided:
 *   1: Q = 7, 80 MHz: inside what the makers promise for the read RETRO-GO uses
 *      (84 the plain MX25U51245G, 104 a W25Q512NW: docs/09 section 14);
 *   2: Q = 2 as it was, and the controller's own divider by three: 93.3. Low two
 *      thirds of the time, so the data has 7.1 ns to arrive; it has 7.8 at 64,
 *      6.2 at 80 and 4.8 at 104.
 * Not where the card hangs from the flash's pins: there the firmware sets the
 * controller up again at every access to the card. After a POWER sleep the
 * firmware leaves the flash on the HSI until x86_sleep_wake() comes here.
 */
#ifndef X86_FLASH_FAST
#define X86_FLASH_FAST 1                /* 2: whatever the card hangs from, gwemu included (X86_RCC_APB2ENR) */
#endif
#define OSPI1_REG(off) (*(volatile uint32_t *)(0x52005000u + (off)))
#define RCC_REG(off)   (*(volatile uint32_t *)(0x58024400u + (off)))
#define FLASH_SOURCE   (RCC_REG(0x4C) >> 4 & 3u)        /* CDCCIPR.OCTOSPISEL: 1 PLL1 Q, 3 the HSI */
#define PLL1_NQ        (RCC_REG(0x30) & 0x007F01FFu)    /* PLL1DIVR: the multiplier and Q, less one */
#define PLL1_STOCK(q)  (((q) - 1u) << 16 | 139u)        /* 4 MHz x 140 */
X86_UC_BSS(x86_flash_fast) uint8_t x86_flash_fast;      /* the step it runs at; 0: RETRO-GO's own */

/* The flash cannot be read meanwhile: no interrupts, and none of our code is
   there. 0: it could not be done, and it is at RETRO-GO's 64. */
X86_UC_TEXT(flash_clock) static uint8_t flash_clock(uint32_t step)
{
    const uint32_t q = step == 1u ? 7u : 2u, div = step == 2u ? 2u : 0u;
    uint32_t pm, n = 100000u;

    __asm volatile ("mrs %0, primask\n\tcpsid i\n\tdsb" : "=r" (pm) : : "memory");
    OSPI1_REG(0x00) |= 1u << 1;                         /* CR.ABORT: out of the read it never ends */
    while ((OSPI1_REG(0x20) & 1u << 5) && --n) { }      /* SR.BUSY */
    if (n) {
        OSPI1_REG(0x24) = 1u << 1;                      /* FCR.CTCF: that was no transfer's end */
        OSPI1_REG(0x00) &= ~(3u << 28);                 /* CR.FMODE: a speculative read starts nothing */
        RCC_REG(0x4C) |= 3u << 4;                       /* the HSI first, whatever comes after */
        if (PLL1_NQ != PLL1_STOCK(q)) {                 /* Q changes with the PLL off, and we run on it */
            RCC_REG(0x10) &= ~7u;                       /* CFGR.SW: on the HSI meanwhile, 0.1 ms */
            while (RCC_REG(0x10) & 7u << 3) { }
            RCC_REG(0x00) &= ~(1u << 24);               /* CR.PLL1ON, and PLL1RDY */
            while (RCC_REG(0x00) & 1u << 25) { }
            RCC_REG(0x30) = (RCC_REG(0x30) & ~(0x7Fu << 16)) | (q - 1u) << 16;
            RCC_REG(0x00) |= 1u << 24;
            while (!(RCC_REG(0x00) & 1u << 25)) { }
            RCC_REG(0x10) |= 3u;
            while ((RCC_REG(0x10) & 7u << 3) != 3u << 3) { }
        }
        OSPI1_REG(0x0C) = (OSPI1_REG(0x0C) & ~0xFFu) | div;                     /* DCR2.PRESCALER */
        if (step && (OSPI1_REG(0x0C) & 0xFFu) == div && PLL1_NQ == PLL1_STOCK(q))
            RCC_REG(0x4C) = (RCC_REG(0x4C) & ~(3u << 4)) | 1u << 4;
        (void)RCC_REG(0x4C);
        OSPI1_REG(0x00) |= 3u << 28;                    /* memory-mapped again, as the firmware set it up */
    }
    __asm volatile ("dsb\n\tisb\n\tmsr primask, %0" : : "r" (pm) : "memory");
    return FLASH_SOURCE == 1u ? (uint8_t)step : 0;
}

/* The firmware's stock clocks and no others: the flash on the HSI and PLL1 at 560
   by two. With the console overclocked the flash is fast already. */
X86_UC_TEXT(flash_stock) static int flash_stock(void)
{
    return FLASH_SOURCE == 3u && PLL1_NQ == PLL1_STOCK(2u);
}

/* 64 pieces of 1 KB from all over the flash, as the bus gives them now. `mixed`:
   how many are not one word repeated, or this would prove nothing. */
X86_ONCE_TEXT static uint32_t flash_sum(uint32_t size, uint32_t *mixed)
{
    uint32_t h = 0;

    *mixed = 0;
    for (uint32_t i = 0; i < 64u; i++) {
        const volatile uint32_t *w = (const volatile uint32_t *)(0x90000000u + i * (size >> 6 & ~0x3FFu));
        uint32_t same = 1;

        for (uint32_t j = 0; j < 256u; j += 8u)
            *(volatile uint32_t *)0xE000EF5Cu = (uint32_t)(uintptr_t)(w + j);   /* SCB->DCIMVAC */
        __asm volatile ("dsb");
        for (uint32_t j = 0; j < 256u; j++) {
            const uint32_t v = w[j];
            same &= v == w[0];
            h = ((h << 5 | h >> 27) ^ v) * 0x9E3779B1u;
        }
        *mixed += !same;
    }
    return h;
}

X86_ONCE_TEXT static void flash_fast_start(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    const uint32_t step = (uint32_t)x86_settings_get(X86_SET_FLASH_FAST);
    uint32_t size, slow, mixed, ok;

    if (!step || !flash_stock()
        || abi->size < offsetof(gw_firmware_abi_t, flash_cache_usable_size) + sizeof(void *)
        || !abi->flash_cache_usable_size)
        return;
#if X86_FLASH_FAST == 1
    if (!(X86_RCC_APB2ENR & X86_RCC_SPI1EN))
        return;
#endif
    size = abi->flash_cache_usable_size();
    slow = flash_sum(size, &mixed);
#if X86_FLASH_FAST == 1
    if (mixed < 8u)
        return;
#endif
    x86_flash_fast = flash_clock(step);
    ok = x86_flash_fast;
    for (uint32_t i = 0; ok && i < 3u; i++)
        ok = flash_sum(size, &mixed) == slow;
    if (!ok)
        x86_flash_fast = flash_clock(0);
}

X86_ONCE_TEXT static void mods_claim(void)
{
    uint32_t end = (uint32_t)__MOD_ONCE_START__;
    const int cfg_ok = cfg_read_once();

    x86_overclock = 0;                  /* RAM_UC .bss is NOLOAD */
    x86_flash_fast = 0;

    if (ram_start != (uint32_t)&__CORE_BSS_END__)
        return;
    ram_start = end;
    if (!ACTIVE_FILE || !ACTIVE_FILE->path[0])
        return;
    /* No CD image named, no CD code: the default here is OFF, unlike the
       others -- a title with no .cfg has no disc. */
    x86_mod_cd = 0;
    end = (uint32_t)__MOD_CD_START__;
    if (cfg_ok) {
        /* Only a key the .cfg actually SETS can drop a module: an absent key
           keeps the default, which is on for all three. */
        const int xms_said = x86_settings_base_is_set(X86_SET_XMS_KB);
        const int sb_said  = x86_settings_base_is_set(X86_SET_SB);
        const int fpu_said = x86_settings_base_is_set(X86_SET_FPU);
        const int ems_said = x86_settings_base_is_set(X86_SET_EMS_KB);
        const int cd_said  = x86_settings_str(X86_STR_CD)[0] != 0;
        const int jit_said = X86_JIT && x86_settings_base_is_set(X86_SET_JIT);
        int jit;

        x86_settings_reset();
        overclock_start();
        flash_fast_start();
        jit = jit_said && x86_settings_get(X86_SET_JIT);
        /* Tail first: a module goes only when every one after it has gone.
           The translator is the tail, and off unless asked for; the CD is next.
           A title with either keeps every module in front of it. */
        if (cd_said) {
            x86_mod_cd = 1;
            end = (uint32_t)__MOD_JIT_START__;
        }
        if (jit) {
            x86_mod_jit = 1;
            end = (uint32_t)__MOD_ONCE_START__;
        }
        if (!cd_said && !jit && ems_said && !x86_settings_get(X86_SET_EMS_KB)) {
            x86_mod_ems = 0;
            end = (uint32_t)__MOD_EMS_START__;
            if (sb_said && !x86_settings_get(X86_SET_SB)) {
                x86_mod_sb = 0;
                end = (uint32_t)__MOD_SB_START__;
                if (fpu_said && !x86_settings_get(X86_SET_FPU)) {
                    x86_mod_fpu = 0;
                    end = (uint32_t)__MOD_FPU_START__;
                    if (xms_said && !x86_settings_get(X86_SET_XMS_KB)) {
                        x86_mod_xms = 0;
                        end = (uint32_t)__MOD_XMS_START__;
                    }
                }
            }
        }
    }
    x86_mods_freed = (uint32_t)&__CORE_BSS_END__ - end;
    ram_start = end;
}

#if X86_JIT
/*
 * THE TRANSLATOR'S MEMORY (x86_jit.h): the AHB block of the .dsk sector cache,
 * 48 KB on the console. The folder core reads no sector, so nothing else uses
 * it but a savestate, as its transfer buffer (ss_borrow): the translator is off
 * meanwhile. `[cpu] jit_kb` asks for KB of RAM_EMU instead, claimed in front of
 * the guest's frames. Both are ordinary cached memory that may be executed.
 * No room, no translator.
 */
X86_UC_BSS(jit_mem) static void *jit_mem;
X86_UC_BSS(jit_bytes) static uint32_t jit_bytes;
X86_UC_TEXT(jit_claim) static void jit_claim(const gw_firmware_abi_t *abi)
{
    if (!x86_mod_jit)
        return;
    const uint32_t kb = (uint32_t)x86_settings_get(X86_SET_JIT_KB);
    if (!kb)
        return;
    jit_bytes = (kb < 24u ? 24u : kb) * 1024u;
    jit_mem = (void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM, 1, jit_bytes);
    if (!jit_mem)
        x86_mod_jit = 0;
}
/* Is the AHB block the translator's? */
#define AHB_IS_JITS (x86_mod_jit && !jit_bytes)
/* The guest and the mode records are ready: the translator may take its entries
   in the 32-bit one. Again after every savestate. */
X86_UC_TEXT(jit_start) static void jit_start(void)
{
    if (x86_mod_jit
        && (jit_bytes ? x86_jit_init(jit_mem, jit_bytes)
                      : x86_jit_init((void *)(uintptr_t)disk_cache_mem, x86_disk_cache_bytes)) != 0)
        x86_mod_jit = 0;
}
X86_UC_TEXT(jit_pause) static void jit_pause(void)
{
    if (x86_mod_jit)
        x86_jit_off();
}
#else
#define AHB_IS_JITS 0
#endif

/*
 * THE SECTOR CACHE'S MEMORY IS THE GUEST'S. The folder core reads no sector:
 * the AHB block claimed for the .dsk cache (app_main) -- 48 KB, 64 with the
 * firmware of December 2026 -- served a savestate as its transfer buffer and
 * nothing else. Lent to the pager (slot 3) it is 12 or 16 more guest frames, in
 * every title. A savestate has it back for as long as it takes (ss_save,
 * ss_load), and the translator keeps it when its cache is there.
 */
X86_UC_TEXT(ahb_lend) static void ahb_lend(void)
{
#ifndef X86_NO_AHB_FRAMES               /* the arm it is measured against */
    if (disk_cache_mem && !AHB_IS_JITS)
        x86_pager_lend_slot(3, (void *)(uintptr_t)disk_cache_mem, disk_cache_got);
#endif
}

static void sound_cards_claim(const gw_firmware_abi_t *abi)
{
#if !X86_OPL_DYNAMIC
    /* The chip's memory is static here (the overlays build keeps it in RAM_UC,
       where it costs the guest nothing), so there is nothing to decide before
       the pool: sound_cards_apply() does it all from settings_load(). */
    (void)abi;
#else
    int opl_on = 1, sb_on = 1;

    /* The .cfg is already in force (mods_claim, cfg_read_once). */
    if (x86_settings_base_is_set(X86_SET_OPL) || x86_settings_base_is_set(X86_SET_SB)) {
        opl_on = x86_settings_get(X86_SET_OPL) != 0;
        sb_on = x86_settings_get(X86_SET_SB) != 0;
    }

    x86_sb_enabled = (uint8_t)(sb_on && x86_mod_sb);   /* module gone: no SB */
    if (opl_on) {
        void *m = x86_opl_static_mem();
        if (!m)
            m = (void *)abi->mem_ctl(GW_MEM_OP_ALLOC, GW_MEM_RAM, 1,
                                     x86_opl_mem_bytes());
        x86_opl_set_mem(m);             /* NULL here = no room = no chip */
        sound_opl_bytes = m ? x86_opl_mem_bytes() : 0;
    } else {
        x86_opl_set_mem(NULL);
    }
    printf("DOS: sound: FM %s (%u B), Sound Blaster %s\n",
           sound_opl_bytes ? "on" : "off", (unsigned)sound_opl_bytes,
           sb_on ? "on" : "off");
#endif
}

/* The same two keys, applied from settings_load() once the .cfg is parsed for
   real. On the dynamic build this only confirms what sound_cards_claim()
   already did; on the static one it is the whole job. */
/* `[video] vsync_lock` (x86_settings.h). Host-writable, so the effect can be
   A/B'd live with probe.py --set on a running title. In RAM_UC with the cold
   logs: 8 B more of RAM_EMU is over tests/budgets.json, and a once-a-frame
   read does not need the cached segment. */
X86_UC_BSS(x86_vsync_lock) volatile uint32_t x86_vsync_lock;
X86_UC_BSS(x86_vsync_lock_slices) volatile uint32_t x86_vsync_lock_slices;

X86_UC_BSS(fb_single_never) static uint8_t fb_single_never;   /* vsync_lock = 4 */

/* `[video] vsync_lock`, applied once per launch: cold, so in RAM_UC. */
X86_UC_TEXT(vsync_lock_apply) static void vsync_lock_apply(void)
{
    {
        /* 1 = the lock at the end of the retrace, 3 = the same lock ending 14/64
           of a frame earlier (x86_vga_lock_early), 2 = exact cycles only */
        extern uint8_t x86_vga_lock_early;
        unsigned v = (unsigned)x86_settings_get(X86_SET_VSYNC_LOCK);
        /* 4 = 3 keeping BOTH screen buffers: no loan of the second to the
           pager. For a title that changes its palette every few frames, where
           one buffer costs a refresh per palette; giving the loan back in the
           middle of the game is a 0.3 s freeze (Pinball Dreams, console,
           2026-12-08: 18 pages written back, a 299 ms frame). */
        fb_single_never = (uint8_t)(v == 4u);
        extern uint8_t x86_vga_hold_0d;
        x86_vga_hold_0d = (uint8_t)(v == 1u || v == 3u);
        if (v == 4u)
            v = 3u;
        x86_vsync_lock = v & 1u;
        x86_vga_lock_early = (uint8_t)((v >> 1) * 14u);
    }
    /* vsync_lock = 1: the PANEL runs at the guest's retrace rate, so a title at
       70 Hz gets one panel frame per guest frame at full speed instead of being
       slowed to 60 (Pinball Fantasies: at 70 against 60 one panel frame in six
       carried two guest frames, the ball's ten jumps a second; measured on the
       console 2026-11-30). The firmware puts the panel back to 60 at the next
       boot, which is how leaving a title works. */
    if (x86_vsync_lock)
        gw_firmware_abi()->lcd_set_refresh_rate(
            (uint32_t)x86_settings_get(X86_SET_VGA_HZ));
}

static void sound_cards_apply(void)
{
    x86_vga_set_hz((unsigned)x86_settings_get(X86_SET_VGA_HZ));
    /* 2 = the exact `cycles` (cpu profile code below) without the lock */
    vsync_lock_apply();
    x86_retrace_skip = (uint32_t)x86_settings_get(X86_SET_RETRACE_SKIP);
    {
        extern uint8_t x86_mscdex_stub_on;          /* x86_hle.c: `[dos] mscdex` */
        x86_mscdex_stub_on = (uint8_t)(x86_settings_get(X86_SET_MSCDEX) != 0);
    }
    x86_sb_enabled = (uint8_t)(x86_settings_get(X86_SET_SB) != 0 && x86_mod_sb);
    x86_opl_set_rate((unsigned)x86_settings_get(X86_SET_OPL_RATE));
    if (!x86_settings_get(X86_SET_OPL))
        x86_opl_set_mem(NULL);
}

/* Instrumentation. The whole point of a settings layer is that it is invisible
   when it works, which is exactly what makes a broken one indistinguishable
   from a working one -- so what it did is readable over the probe. */
volatile uint32_t settings_cfg_status  = 0xFF; /* x86_cfg_status_t             */
volatile uint32_t settings_cfg_bytes   = 0;    /* .cfg bytes read              */
volatile uint32_t settings_pad_applied = 0;    /* [gamepad] bindings taken     */
volatile uint32_t settings_pad_bad     = 0;    /* [gamepad] lines refused      */
volatile uint32_t settings_cfg_applied = 0;    /* keys it applied              */
volatile uint32_t settings_dset_status = 0xFF; /* x86_settings_status_t        */
volatile uint32_t settings_dset_bytes  = 0;    /* .dosset bytes read           */
volatile uint32_t settings_saves       = 0;    /* files written                */
volatile uint32_t settings_save_errors = 0;    /* writes that failed           */

/*
 * Read this title's two files and bring them into force, in THIS order.
 *
 * The .cfg FIRST because it sets the DEFAULTS, and the .dosset second because
 * x86_settings_load() resets onto those defaults and then overlays only what
 * the user changed. The other order would make a file on the card overrule the
 * user's own menu choices, which is backwards.
 *
 * MUST RUN BEFORE guest_reset(). xms/ems backing is chosen inside it, and the
 * CPU profile feeds guest_kips before the first slice -- a setting applied
 * after the machine is up takes effect at some later, unpredictable moment,
 * which is the kind of half-applied state that makes a feature look
 * intermittent rather than broken. That is the prior port's warning, and it
 * cost it a session.
 *
 * CANNOT FAIL IN A WAY THAT MATTERS, so there is no return value: a missing
 * file, an unreadable card, a corrupt header and a truncated write all mean
 * "defaults", and none of them is a reason not to start the title.
 */
static void settings_load(void)
{
    /* Both buffers are on THIS frame and nowhere else: .overlay/RAM_EMU
       headroom is the tightest budget in this core (STATUS.md's Budgets), and
       2 KB that lives for the length of one cold call has no business being
       static. */
    char path[sizeof(dsk_path) + 24];

    /* The .cfg was read before the pool was claimed and is in force
       (cfg_read_once, beside mods_claim): its parser is gone by now. */
    {
        unsigned char dbuf[X86_SETTINGS_MAX_BYTES];
        size_t n = 0;

        if (settings_path(path, sizeof(path), ".dosset", NULL) == 0)
            n = settings_slurp(path, dbuf, sizeof(dbuf));
        settings_dset_bytes = (uint32_t)n;
        /* n == 0 covers both "no file" and "empty file", and load() treats that
           as ABSENT and prints nothing -- a title nobody has configured is the
           common case, not an event worth a line in a wrapping log ring. */
        settings_dset_status = (uint32_t)x86_settings_load(dbuf, (unsigned long)n);
        /* Learnt (pages_learn), and then somebody wrote the line: the .cfg's. */
        if (x86_settings_base_is_set(X86_SET_VGA_PAGES))
            x86_settings_set(X86_SET_VGA_PAGES, x86_settings_default(X86_SET_VGA_PAGES));
    }
    sound_cards_apply();
}

/*
 * Write the .dosset, but ONLY if something actually differs from what was
 * loaded.
 *
 * THE `dirty` GUARD IS NOT AN OPTIMISATION. Without it every title anyone ever
 * launched would grow a .dosset recording nothing, and -- worse -- a title that
 * had merely been LAUNCHED would be pinned to today's defaults for ever, since
 * a written default is indistinguishable from a chosen one. Changing a default
 * in firmware has to keep moving every title that never overrode it.
 */
static void settings_save(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char path[sizeof(dsk_path) + 24];
    unsigned char buf[X86_SETTINGS_MAX_BYTES];
    unsigned long n;
    FILE *f;

    /* Always: every caller is a row that has just changed. x86_settings_dirty()
       compares with what was LOADED, so a row put back in the same session was
       not written, and the file kept the value in between. */
    n = x86_settings_save(buf, sizeof(buf));
    if (!n || settings_path(path, sizeof(path), ".dosset", NULL) != 0)
        return;

    f = abi->fopen(path, "wb");
    if (!f) {
        /* LOUD. This is the one failure a user can actually observe -- they
           changed a setting and it did not stick -- so it must not be silent,
           and the likely cause is worth naming at the point of failure rather
           than in a document nobody is reading at the time. */
        settings_save_errors++;
        printf("DOS: settings -- cannot write %s"
               " (card full, or out of file handles?)\n", path);
        return;
    }
    if (abi->fwrite(buf, 1, n, f) != n) {
        settings_save_errors++;
        printf("DOS: settings -- short write to %s\n", path);
    } else {
        settings_saves++;
    }
    abi->fclose(f);                 /* one handle, and it goes back here */
}

volatile uint32_t cpu_profile_persisted = 0xFF;  /* the rung last chosen in the menu */
volatile uint32_t cpu_profile_events = 0;        /* dialog callbacks seen      */
volatile uint32_t cpu_profile_last_event = 0xFF; /* last odroid_dialog_event_t */
static int  cpu_profile_idx;
/* Sized for the LONGEST name plus its NUL, and asserted rather than eyeballed:
   cpu_profile_apply() strcpy()s into this, so a name that outgrows it is a
   silent stack smash in the menu path. "286 12MHz (1.2k)" is 16 + NUL. */
#define CPU_PROFILE_VALUE_MAX 24
static char cpu_profile_value[CPU_PROFILE_VALUE_MAX];

/* Changing the emulated CPU's speed invalidates every number measured against
   the old one. Clearing them is what keeps "am I getting what I asked for?"
   answerable straight after a change instead of a minute later. */
/* The .cfg's own rate, when the title runs at it EXACTLY (vsync_lock), and the
   rung the menu shows for it: that rung means "as the .cfg says". 0 = none. */
static uint16_t cpu_exact_kips;
static uint8_t cpu_exact_rung;
/* What the .dosset holds for a Max chosen against a .cfg with `cycles`: 0 is
   the default, which is not written. An older core reads it as Max too. */
#define CPU_PROFILE_MAX_CHOSEN 15

static void cpu_profile_apply(int idx)
{
    if (idx < 0 || idx >= CPU_PROFILE_COUNT)
        idx = 0;
    cpu_profile_idx = idx;
    guest_kips = cpu_exact_kips && idx == cpu_exact_rung ? cpu_exact_kips : cpu_profile_kips[idx];
    guest_insn_debt = 0;
    guest_insn_deficit = 0;
    /* Bounded: the buffer is sized and asserted above, but a truncating copy
       is a wrong menu label rather than a smashed stack if a name ever grows
       past it. */
    snprintf(cpu_profile_value, sizeof(cpu_profile_value), "%s",
             cpu_profile_name[idx]);
}

static bool cpu_profile_cb(odroid_dialog_choice_t *option,
                           odroid_dialog_event_t event, uint32_t repeat)
{
    (void)repeat;
    /* The menu path has no other witness: a malformed array simply never
       reaches us, which looks identical to a menu that never opened. */
    cpu_profile_events++;
    cpu_profile_last_event = (uint32_t)event;

    int idx = cpu_profile_idx;
    int max = CPU_PROFILE_COUNT - 1;

    if (event == ODROID_DIALOG_PREV) idx = idx > 0 ? idx - 1 : max;
    if (event == ODROID_DIALOG_NEXT) idx = idx < max ? idx + 1 : 0;

    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) {
        cpu_profile_apply(idx);

        /*
         * PER TITLE, and this is the change the whole feature exists for. The
         * app-scoped store below keys on "%.12s.%d" % (key, app->id) -- the
         * APP, not the ROM -- so it held ONE CPU speed shared by every DOS
         * title on the card. Setting Wolf3D to 386SX 16 set it for Alley Cat
         * too. The .dosset is keyed on the title's path and does not.
         *
         * PERSIST IMMEDIATELY, in the callback, rather than at exit. There is
         * no core-exit hook this core reliably reaches -- the launcher can tear
         * a core down through a savestate, a sleep or a reset -- and a setting
         * that survives one of those three exits is WORSE than one that
         * survives none, because it is intermittent. One fopen/fwrite/fclose
         * per keypress on a menu row is affordable on a cold path.
         */
        x86_settings_set(X86_SET_CPU_PROFILE,
                         cpu_exact_kips && idx == cpu_exact_rung
                             ? x86_settings_default(X86_SET_CPU_PROFILE)
                         : !idx && x86_settings_base_is_set(X86_SET_CPU_CYCLES)
                             ? CPU_PROFILE_MAX_CHOSEN : idx);
        settings_save();

        /* NOT the firmware's store any more (until v0.5.0 it was written here and
           read below the .dosset): it is one value for the core, so a speed chosen
           in one title became the speed of every title without `cycles` -- 91 of
           the 116 on the owner's card. */
        cpu_profile_persisted = (uint32_t)idx;
    }
    strcpy(option->value, cpu_profile_name[cpu_profile_idx]);
    return event == ODROID_DIALOG_ENTER;
}

/* `[sblaster] lowcut` and `hiss_filter` as rows of PAUSE/SET, under the speed: they
   are a matter of ear, so they are changed while the title is heard. Kept per
   title, like the speed. */
static char ear_value[2][4];

X86_UC_TEXT(ear_cb) static bool ear_cb(odroid_dialog_choice_t *option,
                                                        odroid_dialog_event_t event, uint32_t repeat)
{
    (void)repeat;
    const int bass = option->id == BASS_OPTION_ID;
    const x86_setting_id_t id = bass ? X86_SET_LOWCUT : X86_SET_HISS;
    int on = x86_settings_get(id);
    if (event == ODROID_DIALOG_PREV || event == ODROID_DIALOG_NEXT) {
        x86_settings_set(id, on = !on);
        settings_save();
    }
    strcpy(option->value, on == bass ? "Off" : "On");      /* the cut on = the bass off */
    return event == ODROID_DIALOG_ENTER;
}

/*
 * `cycles` -> the nearest rung, and WHY THE RESOLUTION LIVES HERE.
 *
 * x86_settings.c is forbidden to carry a copy of cpu_profile_kips[] -- a second
 * copy of another file's table is a second thing to keep in step, and a table
 * that gains or reorders a row turns a stored INDEX into a different answer
 * with no way for the user to tell. So the .cfg stores a self-describing RATE
 * and this file, which owns the table, picks the rung. That is the one place
 * this design departs from the prior port's, and its header flagged the
 * question and left it open.
 *
 * The units line up with DOSBox by luck and it is worth using: DOSBox counts
 * `cycles` as guest instructions per MILLISECOND and guest_kips is thousands
 * per SECOND, which is the same number. So a figure copied out of somebody's
 * dosbox.conf means what its author meant.
 *
 * KIPS_MAX is 0 = unthrottled, so index 0 is excluded from the search: it would
 * otherwise be "nearest" to everything by being infinitely far in the wrong
 * direction. `cycles = max` does not come through here at all -- x86_cfg.c
 * writes it to the PROFILE as rung 0, because "as fast as it goes" is a rung.
 */
static int cpu_profile_from_kips(int kips)
{
    if (kips >= (int)KIPS_CEILING)
        return 0;                   /* unservable: Max is what it would get */
    int best = 1;
    uint32_t best_d = 0xFFFFFFFFu;

    for (int i = 1; i < CPU_PROFILE_COUNT; i++) {
        int k = (int)cpu_profile_kips[i];
        uint32_t d = (uint32_t)(k > kips ? k - kips : kips - k);
        if (d < best_d) { best_d = d; best = i; }
    }
    return best;
}

/*
 * `[cpu] cycles_for = NAME KIPS` -- a second speed for ONE program the guest
 * starts itself (AH=4Bh, any depth), put back when that program exits.
 *
 * Pinball Fantasies Deluxe is one launcher for two games: Pinball Fantasies
 * (\PFD\FANTASY\PINBALL.EXE) holds steady only at `cycles = 2000`, and
 * Pinball Mania (\PFD\MANIA\PINBALL.COM) wants more than the console has:
 * Tarantula in play, console 2026-12-09 -- 2000: game clock 67/70 ticks a
 * second, ~16 frames painted; 3000: 64 ticks, ~20 frames; 4000: the host
 * tops out near 2.9 M insns/s and the whole game slows to 50 ticks.
 * `cycles = 3000` + `cycles_for = PINBALL.EXE 2000` gives each its own.
 *
 * Only the program named and its own children run at the second speed; the
 * match is on the file name, case-insensitive, extension optional. The
 * PAUSE/SET menu's CPU row still works -- choosing a rung there while the
 * program runs lasts until it exits.
 */
X86_UC_BSS(x86_cycles_for_kips) volatile uint32_t x86_cycles_for_kips;
X86_UC_BSS(x86_cycles_for_hits) volatile uint32_t x86_cycles_for_hits;
X86_UC_BSS(cycles_for_name) static char cycles_for_name[13];
X86_UC_BSS(cycles_for_depth) static unsigned cycles_for_depth;
X86_UC_BSS(cycles_for_saved) static uint32_t cycles_for_saved;

X86_UC_TEXT(cycles_for_hook)
static void cycles_for_hook(const char *path, unsigned depth)
{
    if (!path) {                         /* a program ended */
        if (cycles_for_depth && depth < cycles_for_depth) {
            cycles_for_depth = 0;
            guest_kips = cycles_for_saved;
            guest_insn_debt = 0;
            guest_insn_deficit = 0;
        }
        return;
    }
    if (cycles_for_depth)                /* already inside it: a child */
        return;
    const char *b = path;
    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/' || *p == ':')
            b = p + 1;
    unsigned i = 0;
    for (; cycles_for_name[i]; i++) {
        char c = b[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if (c != cycles_for_name[i])
            return;
    }
    if (b[i] && b[i] != '.')
        return;
    if (b[i] == '.' && strchr(cycles_for_name, '.'))
        return;                          /* NAME.EXE given, more follows */
    cycles_for_saved = guest_kips;
    cycles_for_depth = depth;
    guest_kips = x86_cycles_for_kips;
    guest_insn_debt = 0;
    guest_insn_deficit = 0;
    x86_cycles_for_hits++;
}

X86_UC_TEXT(cycles_for_init)
static void cycles_for_init(void)
{
    const char *s = x86_settings_str(X86_STR_CYCLES_FOR);
    unsigned n = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s && *s != ' ' && *s != '\t' && n < sizeof(cycles_for_name) - 1) {
        char c = *s++;
        cycles_for_name[n++] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    cycles_for_name[n] = 0;
    uint32_t k = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9')
        k = k * 10u + (uint32_t)(*s++ - '0');
    if (!n || k < 100 || k >= KIPS_CEILING) {
        x86_cycles_for_kips = 0;
        x86_dos_set_exec_hook(NULL);
        return;
    }
    x86_cycles_for_kips = k;
    x86_dos_set_exec_hook(cycles_for_hook);
}

static void cpu_profile_init(void)
{
    /*
     * THE FOUR LAYERS, lowest first, and each only speaks when the one above it
     * did not:
     *
     *   1. Max;
     *   2. `[cpu] cycles` in the .cfg, resolved to a rung here;
     *   3. `[cpu] cpu_profile` in the .cfg, which names a rung outright and so
     *      beats a rate that had to be approximated;
     *   4. the .dosset -- what the user actually chose on the device.
     *
     * Layers 2-4 all arrive through x86_settings_get(), because the .cfg is
     * expressed as a DEFAULT rather than as a value; that is the whole design
     * and it is why there is no precedence code here for 3 over 4.
     */
    int idx = 0;
    const int v = x86_settings_get(X86_SET_CPU_PROFILE);

    cpu_exact_kips = 0;
    if (x86_settings_base_is_set(X86_SET_CPU_CYCLES)
        && !x86_settings_base_is_set(X86_SET_CPU_PROFILE)) {
        const int k = x86_settings_get(X86_SET_CPU_CYCLES);
        idx = cpu_profile_from_kips(k);
        /* vsync_lock titles get the .cfg's `cycles` EXACTLY, not the nearest
           rung: the lock sizes every slice from this number, and the rate that
           fits a title in one panel frame is rarely a rung (Pinball Dreams 2:
           1200 leaves it short, 2500 drops 30% of frames, 1800 fits; silicon,
           2026-11-10). `vsync_lock = 2` is the exact rate alone, no lock: Pinball
           Fantasies is short of host time at 2500 with a ball in play (43-53 fps)
           and holds 60 at 1800 (console, 2026-11-25). The menu shows the nearest
           rung. Only with the lock, so no existing .cfg changes speed. */
        if (x86_settings_get(X86_SET_VSYNC_LOCK) && idx != 0 && k >= 100) {
            cpu_exact_kips = (uint16_t)k;       /* < KIPS_CEILING: idx != 0 */
            cpu_exact_rung = (uint8_t)idx;
        }
    }
    if (x86_settings_base_is_set(X86_SET_CPU_PROFILE)
        || v != x86_settings_builtin(X86_SET_CPU_PROFILE))
        idx = v == CPU_PROFILE_MAX_CHOSEN ? 0 : v;
    /* THE RUNG THAT STANDS FOR THE .cfg's OWN RATE IS NOT A CHOICE. v0.5.0 put
       it in the settings table here, and it went into the .dosset with the next
       row that was changed: `cycles = 2000` became 2500 for good the moment
       "Speaker bass" was toggled (Pinball Illusions, 2026-12-27). So such a
       file means the .cfg's rate, and the next save leaves the rung out. Never
       write the table from here: the menu row reads cpu_profile_idx. */
    if (cpu_exact_kips && idx == cpu_exact_rung)
        x86_settings_set(X86_SET_CPU_PROFILE, x86_settings_default(X86_SET_CPU_PROFILE));

    /* VALIDATED AGAINST THIS TABLE, not against the settings range -- which is
       deliberately looser (0..15) so that x86_settings.c need not know how many
       rungs there are. cpu_profile_apply() clamps a bad index to 0 rather than
       indexing off the end of two arrays. */
    cpu_profile_apply(idx);

    cycles_for_init();
}

/* ====================================================================== *
 * Moving guest RAM into NOR.
 *
 * x86_nor.c owns the mechanism and knows nothing about flash; this is the
 * transport that gets the bytes there, and it is the only part that needs the
 * firmware ABI. Splitting it this way is what keeps the mechanism testable at
 * tier 1 with no flash at all (tests/test_nor.py), and it leaves
 * x86_nor_attach() as the seam a real savestate system would reuse.
 *
 * ---- The one door the firmware gives us ------------------------------------
 *
 * There is exactly ONE flash-write entry in the ABI:
 * odroid_overlay_cache_file_in_flash_relocate(). It is the ROM cache -- it
 * takes a PATH, erases, programs, and hands back the XIP address. There is no
 * buffer-to-flash call, no OSPI_Erase, no OSPI_Program and no way to query the
 * flash size or invalidate the cache.
 *
 * So the snapshot goes in through the RELOCATE CALLBACK. That callback gets
 * each 16 KB chunk in RAM, after the final flash address is known and before
 * anything is programmed, and is explicitly allowed to modify it in place. We
 * overwrite it with live guest RAM. The file on the SD card therefore only has
 * to be the right SIZE -- its contents never reach flash, so there is no
 * 640 KB dump of guest memory to the card and no window where the card holds a
 * half-written copy of the guest.
 *
 * ---- The stale-hit hazard, and the two things that close it ---------------
 *
 * The cache keys on crc32(path) + crc32(mtime). ON A HIT NOTHING IS
 * PROGRAMMED AND THE CALLBACK NEVER RUNS -- and the call still returns a
 * perfectly valid-looking address, pointing at whatever an earlier snapshot
 * left there. Remapping onto that would corrupt the guest with no error
 * anywhere, which is the worst failure shape this whole feature has.
 *
 * Two independent guards, either of which alone would be enough:
 *   1. a fresh filename per snapshot, so a hit cannot be reached; and
 *   2. the callback's coverage is COUNTED. If it did not fill the whole file
 *      we refuse, whatever the returned address looks like.
 * And behind both, x86_nor_attach() reads the flash back and byte-compares it
 * against guest RAM before it moves a single fold entry.
 * ====================================================================== */
volatile uint32_t nor_snap_events   = 0;  /* menu presses that reached us     */
volatile uint32_t nor_snap_result   = 0;  /* 0 = never run, 1 = ok, else why  */
volatile uint32_t nor_snap_cb_bytes = 0;  /* bytes the relocate cb filled     */
volatile uint32_t nor_snap_ms       = 0;  /* wall time the whole thing took   */
volatile uint32_t nor_snap_addr     = 0;  /* XIP address the firmware chose   */

#define NOR_SNAP_OK            1
#define NOR_SNAP_NO_RAM        2
#define NOR_SNAP_NO_PATH       3
#define NOR_SNAP_PLACEHOLDER   4
#define NOR_SNAP_CACHE_NULL    5
#define NOR_SNAP_NOT_NOR       6
#define NOR_SNAP_SIZE          7
#define NOR_SNAP_STALE_HIT     8
#define NOR_SNAP_ATTACH        9
#define NOR_SNAP_ALREADY      10

/*
 * X86_NOR_SNAP (Makefile.core, default 0): the "Cold RAM->NOR" menu entry and
 * everything under it. It needs the FULL 160-frame guest pool
 * (guest_ram_pages == 160, else nor_snap_result = NOR_SNAP_NO_RAM) and no
 * tree since 2026-10 has had one -- 157 on the speed branch, 156 when it was
 * merged with vsync-lock. So it could never run, while its ~1 KB of RAM_EMU
 * was the margin that merge needed to stay under the 0x24062000 step and
 * keep the 157th frame. (That frame was NOT what made WOLF3D catch on fast
 * turns -- 156 and 157 frames measured the same ~2 evictions/s on the
 * console; the cause is the 34 frames Mode Y's pages take. It is kept back on
 * principle, not on a measured gain.) The counters above stay, reading 0.
 * Build with X86_NOR_SNAP=1 once the pool can reach 160 again.
 */
#if X86_NOR_SNAP
/* nor_snap_path is a LOCAL of nor_snapshot_run() now: it is built, used and
   removed inside that one call, and 288 B of RAM_EMU bss bought the EGA
   virtual card's page management (2026-10-26). */

/*
 * The watchdog heartbeat for the whole snapshot, and the instrument that says
 * whether it was needed.
 *
 * nor_snap_wdog_gap_ms is the WORST interval between two kicks over one
 * snapshot. That is the measurement the watchdog question actually turns on:
 * with the kicks in, it reports the longest stretch that WOULD have been
 * un-kicked without them, so it is read against the ~472 ms WWDG window
 * directly. Anything approaching that window says this path can only run
 * chunked, and says which chunk is the offender.
 *
 * The frame loop is not running while any of this happens -- the snapshot is a
 * menu callback -- so its once-per-frame abi->wdog_refresh() is not covering
 * us here.
 */
volatile uint32_t nor_snap_wdog_gap_ms = 0;   /* worst gap between kicks, ms */
static uint32_t   nor_snap_last_kick_ms;

static void nor_snap_kick(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint32_t now = abi->HAL_GetTick();
    uint32_t gap = now - nor_snap_last_kick_ms;
    if (gap > nor_snap_wdog_gap_ms)
        nor_snap_wdog_gap_ms = gap;
    nor_snap_last_kick_ms = now;
    abi->wdog_refresh();
}

static void nor_snap_fill(uint8_t *buf, uint32_t len, uint32_t off,
                          uint8_t *file_addr, uint32_t file_size)
{
    (void)file_addr;
    (void)file_size;
    if (!guest_ram || off >= GUEST_RAM_SIZE)
        return;
    uint32_t n = len;
    if (off + n > GUEST_RAM_SIZE)
        n = GUEST_RAM_SIZE - off;
    /* Through the FOLD, not `guest_ram + off`.
     *
     * That shortcut was correct only while guest RAM was mapped 1:1, and it is
     * not any more: a demand-paged page lives in whichever frame was free when
     * it was first touched, so `guest_ram + off` names an unrelated page's
     * contents. It would have snapshotted a shuffled image of guest memory and
     * then VERIFIED it against itself successfully, because the readback
     * compares flash against the same wrong pointer. x86_guest_copy_out()
     * resolves each granule properly and faults in anything not resident. */
    nor_snap_cb_bytes += x86_guest_copy_out(buf, off, n);
    /* This callback is NOT the cheap in-place transform the relocate contract
       has in mind (gw_flash_alloc.c: "last look at the data while it is still
       in RAM"): resolving 16 KB through the fold can fault pages in, and a
       fault can evict one, and an eviction is a pagefile write measured at up
       to 433 ms on silicon. That is a whole WWDG window inside one callback,
       between two of OSPI_Program()'s kicks. */
    nor_snap_kick();
}

/* Installed as x86_nor_heartbeat for the duration of the attach: see x86_nor.c
   on why that file takes a hook instead of calling the ABI itself. */
static void nor_snap_wdog(void)
{
    nor_snap_kick();
}

/* A file of the right length and nothing else, pushed 512 bytes at a time:
   the contents are irrelevant (the callback replaces every byte on the way to
   flash), so the source is whatever the guest pool holds. It used to be a
   static 512-byte block of zeros, which in RAM_EMU is an eighth of a guest
   frame spent on nothing. */
static int nor_snap_make_placeholder(const gw_firmware_abi_t *abi,
                                     const char *path)
{
    const uint8_t *zeros = guest_ram;
    if (!zeros)
        return -1;
    FILE *f = abi->fopen(path, "wb");
    if (!f)
        return -1;
    for (uint32_t off = 0; off < GUEST_RAM_SIZE; off += 512u) {
        /* 1,280 writes, and the frame loop -- the only thing that normally
           kicks the watchdog -- is not running: this is a menu callback. The
           SD driver does refresh inside its own busy-waits, so this loop is
           probably survivable on its own, but "probably" is not a property to
           rest a reset on and the kick costs nothing on a path that already
           writes 640 KB. */
        nor_snap_kick();
        if (abi->fwrite(zeros, 1, 512u, f) != 512u) {
            abi->fclose(f);
            abi->remove(path);
            return -1;
        }
    }
    abi->fclose(f);
    return 0;
}

static void nor_snapshot_run(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char nor_snap_path[sizeof(dsk_path) + 32];
    uint32_t t0 = abi->HAL_GetTick();

    nor_snap_wdog_gap_ms = 0;
    nor_snap_last_kick_ms = t0;

    if (x86_nor_attached)  { nor_snap_result = NOR_SNAP_ALREADY;  return; }
    if (!guest_ram)        { nor_snap_result = NOR_SNAP_NO_RAM;   return; }
    if (!SIDE_PATH[0])     { nor_snap_result = NOR_SNAP_NO_PATH;  return; }

    /* Next to the .dsk: that directory demonstrably exists and is writable
       (the disk write-back path opens the image there "r+b"). The name carries
       the millisecond tick so no two snapshots in a session can collide, which
       is what keeps the ROM cache from serving a hit. */
    size_t dir = 0;
    for (size_t i = 0; SIDE_PATH[i]; i++)
        if (SIDE_PATH[i] == '/')
            dir = i + 1;
    if (dir + 24 >= sizeof(nor_snap_path)) { nor_snap_result = NOR_SNAP_NO_PATH; return; }
    memcpy(nor_snap_path, SIDE_PATH, dir);
    {
        static const char hex[] = "0123456789ABCDEF";
        uint32_t tag = abi->HAL_GetTick();
        char *p = nor_snap_path + dir;
        const char *pre = "norsnap";
        while (*pre) *p++ = *pre++;
        for (int i = 28; i >= 0; i -= 4)
            *p++ = hex[(tag >> i) & 0xF];
        *p++ = '.'; *p++ = 'b'; *p++ = 'i'; *p++ = 'n'; *p = 0;
    }

    if (nor_snap_make_placeholder(abi, nor_snap_path) != 0) {
        nor_snap_result = NOR_SNAP_PLACEHOLDER;
        return;
    }

    nor_snap_cb_bytes = 0;
    uint32_t size = 0;
    uint8_t *xip = abi->odroid_overlay_cache_file_in_flash_relocate(
        nor_snap_path, &size, false, nor_snap_fill);

    /* The placeholder has done its job either way; leaving 640 KB files behind
       on the card would be its own bug. */
    abi->remove(nor_snap_path);

    if (!xip)                        { nor_snap_result = NOR_SNAP_CACHE_NULL; return; }
    nor_snap_addr = (uint32_t)xip;
    if ((uint32_t)xip < 0x90000000u || (uint32_t)xip >= 0x94000000u)
                                     { nor_snap_result = NOR_SNAP_NOT_NOR;   return; }
    if (size != GUEST_RAM_SIZE)      { nor_snap_result = NOR_SNAP_SIZE;      return; }
    /* The cache-hit guard: a hit programs nothing and never calls us back. */
    if (nor_snap_cb_bytes != GUEST_RAM_SIZE)
                                     { nor_snap_result = NOR_SNAP_STALE_HIT; return; }

    /* Only now, and x86_nor_attach() still reads the flash back and compares
       it byte for byte before it touches the fold table. If anything above was
       wrong the guest is still running, unchanged, out of AXI. */
    /* The COW pool x86_nor_attach() takes over is the AXI block itself, so it
       must BE GUEST_RAM_SIZE bytes. A runtime-shortened pool (see the claim)
       is not, and handing it the nominal size would walk off the end. Refuse,
       loudly, rather than attach to memory we do not own. */
    if (guest_ram_pages != GUEST_RAM_SIZE / 4096u) {
        nor_snap_result = NOR_SNAP_NO_RAM;
        return;
    }
    x86_nor_heartbeat = nor_snap_wdog;
    int attached = x86_nor_attach(xip, size, guest_ram, GUEST_RAM_SIZE, 0);
    x86_nor_heartbeat = NULL;
    if (attached != 0) {
        nor_snap_result = NOR_SNAP_ATTACH;
        return;
    }
    /* The AXI block has changed hands: x86_nor.c has taken it over as its COW
       pool, one page at a time as writes demand. The pager must let go of it
       in the same breath or two owners would hand out the same page. Its state
       is dropped rather than migrated because after an attach there is nothing
       left for it to own -- every guest page is served from NOR. */
    x86_pager_reset();

    /*
     * Hand the slice regulator back to its floor, and forget the debt.
     *
     * THIS is the half of the watchdog story that survives the snapshot. The
     * regulator (see max_slice, above) is an integrator: it moves max_slice by
     * one eighth per frame to keep guest_exec_ms near 85% of the panel period,
     * and MAX_SLICE_CEIL's own comment sizes it against the watchdog window.
     * That works because the cost of an instruction changes slowly.
     *
     * An attach changes it in ONE STEP and by a large factor: every guest page
     * is in NOR the instant this returns, so every access -- data AND
     * instruction fetch -- fails the fold check, traps to C, and is served out
     * of OCTOSPI instead of AXI. The first slice after the menu closes would
     * otherwise run the max_slice that was tuned for AXI at the new NOR price,
     * and an integrator that corrects by an eighth per frame cannot help with
     * a frame it does not survive. Same for the debt: the menu blocked the
     * frame loop for the whole snapshot, so dt on resume is enormous and the
     * throttled path would ask for a GUEST_DEBT_MAX_MS catch-up burst as its
     * opening move.
     *
     * Starting from the floor costs a few frames of ramp and lets the
     * regulator discover what an instruction now costs, which is the number
     * nobody has measured. It does not paper over a hang: the floor is a
     * SMALLER slice, so the interpreter still has to return.
     */
    max_slice = MAX_SLICE_FLOOR;
    guest_max_slice = max_slice;
    guest_insn_debt = 0;

    /* Closes the last interval, so nor_snap_wdog_gap_ms covers the tail after
       the readback (the repoint pass and x86_pager_reset()) too. */
    nor_snap_kick();

    nor_snap_result = NOR_SNAP_OK;
    nor_snap_ms = abi->HAL_GetTick() - t0;
}

/* The menu entry, next to CPU Speed. The value buffer must be static: the
   options array lives on poll_input's stack but the firmware keeps the value
   pointer, and it is what the entry shows after our callback returns. */
static char nor_snap_value[20] = "Off";

static bool nor_snap_cb(odroid_dialog_choice_t *option,
                        odroid_dialog_event_t event, uint32_t repeat)
{
    (void)repeat;
    nor_snap_events++;

    if (event == ODROID_DIALOG_ENTER && !x86_nor_attached)
        nor_snapshot_run();

    if (x86_nor_attached) {
        /* Pages still in NOR is the number worth showing: it is the answer to
           "how much of this guest is genuinely read-only". */
        strcpy(nor_snap_value, "NOR ");
        uint32_t n = x86_nor_pages_nor, i = 4;
        if (n >= 100) nor_snap_value[i++] = '0' + (n / 100) % 10;
        if (n >= 10)  nor_snap_value[i++] = '0' + (n / 10) % 10;
        nor_snap_value[i++] = '0' + n % 10;
        nor_snap_value[i++] = 'p';
        nor_snap_value[i] = 0;
    } else if (nor_snap_result && nor_snap_result != NOR_SNAP_OK) {
        strcpy(nor_snap_value, "Failed");
    } else {
        strcpy(nor_snap_value, "Off");
    }
    strcpy(option->value, nor_snap_value);
    return event == ODROID_DIALOG_ENTER;
}
#endif /* X86_NOR_SNAP */

X86_UC_BSS(fb_single) static uint8_t fb_single;   /* single_enter(), below */
X86_UC_BSS(fb_single_clut) static uint8_t fb_single_clut; /* a palette was staged this frame */

/*
 * 256 COLOURS WITHOUT THE FIRMWARE'S DARKEN MAP.
 *
 * lcd_set_clut(clut, 256) looks up, for each of the 256 entries, the entry
 * nearest to it darkened by 40%: 65,536 distances, ~3.3 ms, for a menu that is
 * not open. Jazz Jackrabbit running through a level spent 7% of the wall there
 * (console, 2026-12-27: its palette moves ~20 times a second), and each one is
 * a fifth of a frame.
 *
 * With 128 entries it has room for the darkened twins at 128..255, needs no
 * search, and still sends the panel all 256. So: 128 entries through the
 * firmware, and the guest's own upper half written over the twins, in its
 * table, before its vblank interrupt can read it. Where that table is, the core
 * finds out: the only 256 words of the firmware's RAM equal to a palette it was
 * just given, and again after the next, different, one; and the twins must be
 * where and what they should be. Anything else, and it is 256 entries for good.
 *
 * NOT while the bars or the menu may be drawn (hud_hold): those darken the
 * picture through that map, so clut_whole() goes first.
 */
#define FW_RAM_LO  0x30000000u          /* AHB SRAM1 + SRAM2: the firmware's .bss */
#define FW_RAM_HI  0x30020000u
X86_UC_BSS(clut_fw) static uint32_t *clut_fw;
X86_UC_BSS(clut_fw_state) static uint8_t clut_fw_state;   /* 0 looking, 1 seen once, 2 proven, 3 never */
X86_UC_BSS(clut_fw_short) static uint8_t clut_fw_short;   /* the firmware's count is 128 now */
X86_UC_BSS(hud_hold) static uint8_t hud_hold;             /* hud_slots_poll(), below */
volatile uint32_t x86_clut_short, x86_clut_long;          /* pushes of each kind */

X86_UC_TEXT(clut_same) static int clut_same(const uint32_t *a, const uint32_t *b)
{
    unsigned i = 0;
    while (i < 256u && a[i] == b[i])
        i++;
    return i == 256u;
}

X86_UC_TEXT(clut_find) static void clut_find(const uint32_t *ext)
{
    unsigned moved = 0;
    if (clut_fw_state == 1u) {
        clut_fw_state = clut_same(clut_fw, ext) ? 2u : 3u;
        return;
    }
    for (unsigned i = 1; i < 256u; i++)
        moved += ext[i] != ext[i - 1u];
    if (moved < 64u)                    /* a fade's black is everywhere */
        return;
    clut_fw = NULL;
    for (uint32_t a = FW_RAM_LO; a <= FW_RAM_HI - 1024u; a += 4u) {
        const uint32_t *p = (const uint32_t *)(uintptr_t)a;
        if (p[0] != ext[0] || p == ext || !clut_same(p, ext))
            continue;
        if (clut_fw) {                  /* two of them: which? */
            clut_fw_state = 3u;
            return;
        }
        clut_fw = (uint32_t *)(uintptr_t)a;
    }
    clut_fw_state = clut_fw ? 1u : 3u;
}

X86_UC_TEXT(clut_push256) static void clut_push256(const gw_firmware_abi_t *abi,
                                                   const uint32_t *ext)
{
    if (clut_fw_state == 2u && !hud_hold) {
        uint32_t pm, bad = 0;
        __asm volatile ("mrs %0, primask\n\tcpsid i" : "=r" (pm) : : "memory");
        abi->lcd_set_clut(ext, 128);
        if (!clut_fw_short)             /* the first of a run says it is as we think */
            for (unsigned i = 0; i < 128u; i++) {
                const uint32_t e = ext[i];
                bad |= clut_fw[i] ^ e;
                bad |= clut_fw[128u + i] ^ ((((e >> 16) & 255u) * 60u / 100u) << 16
                       | (((e >> 8) & 255u) * 60u / 100u) << 8 | (e & 255u) * 60u / 100u);
            }
        if (!bad)
            memcpy(clut_fw + 128, ext + 128, 512);
        __asm volatile ("dsb\n\tmsr primask, %0" : : "r" (pm) : "memory");
        if (!bad) {
            clut_fw_short = 1;
            x86_clut_short++;
            return;
        }
        clut_fw_state = 3u;
    }
    abi->lcd_set_clut(ext, 256);
    clut_fw_short = 0;
    x86_clut_long++;
    if (clut_fw_state < 2u && !hud_hold)
        clut_find(ext);
}

/* The bars or the menu are coming: give the firmware its darken map back. */
X86_UC_TEXT(clut_whole) static void clut_whole(const gw_firmware_abi_t *abi)
{
    const uint32_t *ext = x86_video_clut256();
    if (clut_fw_short && ext && ext == clut256_pushed)
        abi->lcd_set_clut(ext, 256);
    clut_fw_short = 0;
}

/* The panel's table, when the guest's has moved: see "A guest write to 0x3D9"
   in emulator_loop(). It lands with the next lcd_swap(). */
X86_UC_TEXT(clut_sync) static void clut_sync(const gw_firmware_abi_t *abi)
{
    const uint32_t *ext = x86_video_clut256();
    /* What the 256-entry table last pushed looked like (FNV-1a over its
       words). A guest that swaps palettes inside a frame and ends on the
       one already in the LTDC (cga_clut_dirty == 2, x86_vga_dac_write)
       is not re-pushed: the push costs the firmware its darken map. */
    static uint32_t clut256_hash;
    uint32_t h = 2166136261u;
    if (ext && (cga_clut_dirty || ext != clut256_pushed))
        for (unsigned i = 0; i < 256u; i++)
            h = (h ^ ext[i]) * 16777619u;
    if (ext != clut256_pushed) {
        /* Entering or leaving a 256-colour mode. */
        if (ext)
            fb_single_clut = 1, clut_push256(abi, ext);
        else
            fb_single_clut = 1, clut_fw_short = 0, abi->lcd_set_clut(core_clut, CORE_CLUT_ENTRIES);
        clut256_pushed = ext;
        clut256_hash = h;
        cga_clut_dirty = 0;
    } else if (cga_clut_dirty) {
        if (!ext)
            fb_single_clut = 1, abi->lcd_set_clut(core_clut, CORE_CLUT_ENTRIES);
        else if (cga_clut_dirty != 2u || h != clut256_hash)
            fb_single_clut = 1, clut_push256(abi, ext);
        clut256_hash = h;
        cga_clut_dirty = 0;
    }
}

/*
 * RETRO-GO'S NINE COLOURS: WHEN THE PICTURE'S OWN MOVE (what and why are at
 * hud_pick(), x86_video.c). While anything of the firmware's can be drawn, and
 * HUD_HOLD_TURNS of the loop more: past single_enter(), which may still have
 * to call lcd_setup_framebuffers(), and that stamps the theme; and so that the
 * volume keys do not turn it on and off. Costs ~0.7 ms a paint while it is on (tier 3 to be
 * measured), nothing when it is not.
 */
#define HUD_HOLD_TURNS 45u              /* > fb_single_hold's 35 */
X86_UC_BSS(hud_unflushed) static uint8_t hud_unflushed;

/* Once a loop turn, before common_emu_input_loop(): PAUSE/SET and POWER raise
   the bars and the menu, and the battery's blink stamps the theme by itself
   (common_ingame_overlay(), which a Mode Y screen only calls for the bars). */
X86_UC_TEXT(hud_slots_poll) static void hud_slots_poll(const gw_firmware_abi_t *abi,
                                                       const odroid_gamepad_state_t *pad)
{
    if (common_emu_state.overlay && fb_single)
        hud_unflushed = 1;
    /* A second after the key the firmware takes the bar down and BLACKENS the
       draw buffer, twice: with one buffer that is the panel, and a Mode Y page
       is not painted again until it flips. So it goes a moment before, from
       here: every paint is of the whole screen, bands and all, and
       modey_hud_frame() owes one. */
    if (fb_single || x86_vga_is_unchained()) {
        common_emu_state.clear_frames = 0;
        if (common_emu_state.overlay
            && !pad->values[ODROID_INPUT_VOLUME] && !pad->values[ODROID_INPUT_POWER]
            && abi->HAL_GetTick() - common_emu_state.last_overlay_time > 900u)
            common_emu_state.overlay = 0;
    }
    if (pad->values[ODROID_INPUT_VOLUME] || pad->values[ODROID_INPUT_POWER]
        || common_emu_state.overlay || common_emu_state.pause_after_frames > 0
        || (!x86_vga_is_unchained() && abi->odroid_input_read_battery().percentage <= 15))
        hud_hold = HUD_HOLD_TURNS;
    else if (hud_hold && --hud_hold == 8u && hud_unflushed) {
        /* One buffer and no swap: the panel still has the theme that the
           firmware gave back when the bars went. */
        hud_unflushed = 0;
        cga_clut_dirty = 1;
    }
    if (hud_hold && clut_fw_short)
        clut_whole(abi);
}

/* One rung towards what hud_hold asks for, each on top of a paint made in the
   last (X86_HUD_*, x86_cpu.h). 1 = paint this turn, whatever the schedule. */
X86_UC_TEXT(hud_slots_step) static int hud_slots_step(void)
{
    const uint8_t now = x86_hud_state;

    if (common_emu_state.overlay) {     /* the bar is up already: no time to climb */
        if (now == X86_HUD_ON)
            return 0;
        x86_video_hud_set(X86_HUD_ON, 0);
        return 1;
    }
    if (x86_hud_drawn == now && now != (hud_hold ? X86_HUD_ON : X86_HUD_OFF))
        x86_video_hud_set(hud_hold ? now + 1u : now - 1u, 0);
    return 0;
}

/* All of it at once, table first: before the menu's picture is drawn, and
   before lcd_setup_framebuffers(). */
X86_UC_TEXT(hud_slots_now) static void hud_slots_now(const gw_firmware_abi_t *abi)
{
    hud_hold = HUD_HOLD_TURNS;
    if (clut_fw_short)
        clut_whole(abi);
    x86_video_hud_set(X86_HUD_ON, 1);
    if (cga_clut_dirty && x86_video_clut256())
        clut_sync(abi);
}

/*
 * Repaint the guest frame under the overlay.
 *
 * NOT optional. Retro-Go's repaint_overlay() calls this callback
 * UNCONDITIONALLY -- `repaint()` with no NULL test -- so passing NULL to
 * common_emu_input_loop() branches to address 0 the moment PAUSE/SET opens the
 * menu: CFSR INVSTATE, HardFault, BSOD. (The save/load-state handlers ARE
 * NULL-guarded by odroid_system_emu_save_state/load_state; this one is not.)
 *
 * The menu draws into the ACTIVE buffer and calls us whenever it needs the
 * game picture back underneath, so render into the active buffer and do not
 * swap -- the menu owns the swap.
 */
static void dma2d_sync(void);       /* defined with the hook, below */

static void core_repaint(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint8_t *fb = (uint8_t *)abi->lcd_get_active_buffer();
    hud_slots_now(abi);
    if (fb) {
        x86_video_render(fb, FRAME_W);
        /* We are inside the retro-go overlay here, which is also the ONLY other
           user of DMA2D on this device (the JPEG cover-art path). Never leave a
           transfer in flight across the return into it. */
        dma2d_sync();
        /* The OSK coexists with retro-go's overlay rather than fighting it:
           the overlay draws ON TOP of whatever we leave in the active buffer
           and asks us for the picture back underneath, so the keyboard is part
           of that picture. */
        x86_osk_draw(fb, FRAME_W);
    }
}

/* ---------------------------------------------------------------------------
 * PRESENT ON THE GUEST'S PAGE FLIP.
 *
 * Mode Y aliases every page into one page's worth of storage (there is no room
 * for a second: x86_video_planar.c), so at any instant that storage holds
 * whatever the guest is drawing RIGHT NOW. Painting at the emulator's own frame
 * boundary composites a finished frame with a half-drawn one -- measured on the
 * reference port against a 256 KB card, and reported as "vertical slabs from
 * different frames". A display-start change is the guest stating that the page
 * it just left is COMPLETE, which is the only instant an aliased page is known
 * good, so that is when the screen is painted.
 *
 * It costs NO MEMORY -- the alternative, a second real page, is 66,560 bytes
 * that do not exist -- and FEWER blits than before whenever the guest runs
 * below the panel rate, which on this device it does.
 *
 * BOTH BUFFERS ARE PAINTED, and that is not belt and braces. The firmware
 * double-buffers and the swap alternates between them, so painting only the
 * active one makes the panel flip between this frame and the one before it --
 * the failure the previous port documented for its letterbox bars.
 *
 * We are called from inside an OUT instruction, i.e. from inside the guest
 * slice, so we do NOT swap: the frame loop's own swap presents what we leave.
 */
#ifndef X86_MODEY_PRESENT_ON_FLIP
#define X86_MODEY_PRESENT_ON_FLIP 1     /* 0 takes it back to the tearing model */
#endif
/* When the frame loop may paint a Mode Y screen itself is decided by
   x86_video_modey_paint_due() in x86_video_planar.c -- a QUIET aperture, not a
   timer. A timer is what caught the page mid-redraw; the reasoning is there. */

volatile uint32_t x86_modey_presents;   /* host-visible: flips actually painted */

#ifndef X86_SWAP_WAIT_LATE
#define X86_SWAP_WAIT_LATE 1
#endif
/*
 * THE WAIT FOR THE PANEL, AND WHERE IN THE LOOP IT IS TAKEN.
 *
 * lcd_swap() queues the flip for the next vblank and turns the firmware's
 * "active" (draw) buffer over at once, so until that vblank the draw buffer is
 * the one ON THE GLASS and must not be painted. The loop used to wait right
 * after the swap, with nothing else to do: a frame whose guest slice ran a
 * millisecond past the vblank then idled a whole display period for the next
 * one. Another World, console 2026-11-21: 47 host fps, ~30% of the wall in
 * this wait, while the guest was too slow to take its 4,992 Hz music timer
 * (ticks dropped at up to 600/s, the music audibly slowing).
 *
 * X86_SWAP_WAIT_LATE takes the wait just before the frame is DRAWN instead, so
 * the next guest slice runs while the flip is pending. The loop is still paced
 * by the panel -- one vblank per iteration -- but a late frame costs only its
 * own lateness.
 *
 * cpumon_sleep() closes the busy interval (which is what the overlay's busy%
 * reads) and WFIs until the next interrupt. A WFI can rest until the next
 * SysTick, so the bound is wall clock rather than a spin count: a swap that
 * never completes must cost one frame, not 100000 sleeps.
 *
 * panel_ms_min CAN NO LONGER LEARN FROM THE ITERATION'S LENGTH. With the wait
 * at the end every iteration ended ON a vblank; now a late frame is followed
 * by a short iteration (its vblank comes early), and even two that both waited
 * differ by whatever their paints differed. The learner took those for the
 * panel: the period read 14 ms, the regulator's target fell with it, and
 * Wolfenstein 3D lost 12% of its slice (console, 2026-11-21). So the period
 * is measured here instead, between the ends of two waits running.
 */
static uint8_t swap_waited;
static uint32_t swap_period_ms;         /* vblank to vblank, 0 = not known */
static uint32_t audio_dma_last;
static void audio_pump(const gw_firmware_abi_t *abi, int frame_end);
static void swap_wait(const gw_firmware_abi_t *abi)
{
    static uint32_t end_ms;
    uint32_t wait_start = abi->HAL_GetTick(), now = wait_start;
    uint32_t half = audio_dma_last;
    swap_waited = (uint8_t)(swap_waited << 1);
    while (abi->lcd_is_swap_pending()) {
        if ((uint32_t)(now - wait_start) > 100u)
            break;   /* never trade a black screen for a hang */
        swap_waited |= 1u;
        abi->cpumon_sleep();
        now = abi->HAL_GetTick();
        /* A wait is up to a whole refresh, and with the paint after it the
           sound went without its next half: Jazz Jackrabbit lost one a second
           while it scrolled (console, 2026-12-27). */
        half = audio_dma_last;
        audio_pump(abi, 0);
    }
    if (half != audio_dma_last)         /* it ended with a half being made: */
        swap_waited = 0;                /* not on the vblank */
    /* Two waits running end on two vblanks: that is the period. */
    swap_period_ms = (swap_waited & 3u) == 3u ? now - end_ms : 0u;
    end_ms = now;
}

/*
 * Paint BOTH buffers. This is the whole of Mode Y's presentation and it is not
 * belt and braces.
 *
 * The frame loop calls lcd_swap() unconditionally, every iteration, whether or
 * not it painted -- and it must, because the swap is also the loop's pacing.
 * So the panel alternates between the two buffers at the panel rate, and any
 * Mode Y paint that touched only the ACTIVE one leaves the two holding
 * DIFFERENT PICTURES. That is the reported "the selection appears doubled and
 * pops back and forth before settling": not a compositing artefact at all, but
 * two buffers disagreeing and the swap showing each in turn. The flip path
 * always painted both; the frame loop's fallback painted one, which is the bug.
 */
/* ---------------------------------------------------------------------------
 * CHROM-ART (DMA2D) FOR THE CHAINED 13h BLIT.  DEFAULT OFF -- UNVERIFIED.
 *
 * WHY THIS IS WORTH ANYTHING AT ALL, AND IT IS NOT THE WORD "PARALLEL".
 *
 * The LCD framebuffer is mapped by the firmware's MPU regions 3-6 as TEX level
 * 0, NOT cacheable, NOT bufferable (references/game-and-watch-retro-go-sd/
 * Core/Src/main.c:1358-1366). On ARMv7-M that encoding -- TEX=000, C=0, B=0 --
 * is STRONGLY-ORDERED memory: no line fills, no write merging, and no store
 * buffer, so every store the blit issues stalls until AXI SRAM acknowledges it.
 * The 64,000-byte identity copy is therefore not a memcpy at memcpy speed; it
 * is 16,000 serialised round trips to the bus. That is why the `video` zone
 * reads 0.32-0.51% under gwemu (STATUS.md:404) and cannot possibly read that on
 * silicon: gwemu charges one cycle for a strongly-ordered store.
 *
 * DMA2D is a separate AXI master. It does not care that the destination is
 * strongly-ordered -- that attribute is the CPU's view through the MPU, not a
 * property of the memory -- so the same 64,000 bytes move at engine speed. The
 * saving is the SUBSTITUTION, and it is roughly an order of magnitude. The
 * overlap with the audio refill below is worth a few microseconds and is taken
 * because it is free, but it is NOT the reason this exists. If the wait had to
 * happen immediately the change would still pay; if the framebuffer were merely
 * Normal-non-cacheable instead of strongly-ordered, it largely would not.
 *
 * WHAT IS AND IS NOT VERIFIED. gwemu models DMA2D (references/gwemu/hw/display/
 * gnw_h7b0_dma2d.c) and its M2M path is a raw byte move with the foreground
 * bpp, OPFCCR ignored, exactly as the reference manual says (:415-434) -- so
 * tier 2 can prove the PIXELS. It runs the transfer SYNCHRONOUSLY (:307), so
 * tier 2 can prove neither the timing nor that the wait below is correctly
 * placed: a missing poll would tear on silicon and be invisible under gwemu.
 * And CLAUDE.md's rule applies in full -- peripheral setup is not modelled.
 * Hence default 0. Flip it to 1 to measure on hardware; nothing else changes.
 *
 * RGB565 IS A LIE WE ARE ALLOWED TO TELL. The firmware's op hardcodes RGB565
 * in and out (gw_firmware_abi.c:95,104) and DMA2D has no L8 OUTPUT format at
 * all (sdk/include/Drivers/STM32H7xx_HAL_Driver/Inc/stm32h7xx_hal_dma2d.h:
 * 222-226). But DMA2D_M2M does no conversion -- it moves bytes -- so two L8
 * pixels are declared as one RGB565 pixel and 320x200 L8 becomes 160x200. This
 * only works because both offsets are hardcoded 0, which is only correct when
 * the rows abut; the hook contract in x86_video.c enforces that.
 */
#if X86_VIDEO_DMA2D
/* Same raw-SCS idiom as DWT_CYCCNT above: the core does not link CMSIS. */
#define SCB_DCCMVAC     (*(volatile uint32_t *)0xE000EF68)

volatile uint32_t x86_dma2d_blits;     /* host-visible: transfers started */
volatile uint32_t x86_dma2d_fallback;  /* host-visible: START refused     */
volatile uint32_t x86_dma2d_waits;     /* host-visible: polls that waited */
static int dma2d_pending;

/*
 * The aperture is CACHEABLE write-back -- the bonus pool above the framebuffer
 * footprint is left Normal cacheable on purpose (main.c:734-740, and the
 * firmware's own comment at Core/Src/main.c:1378-1380). The guest wrote those
 * pixels through the D-cache, so an engine reading AXI directly sees STALE
 * bytes unless they are cleaned out first. Clean, not clean-and-invalidate:
 * invalidating would throw away the guest's own working set for nothing.
 */
static void dcache_clean_range(const void *p, uint32_t bytes)
{
    uint32_t a = (uint32_t)(uintptr_t)p & ~31u;
    uint32_t end = (uint32_t)(uintptr_t)p + bytes;
    __asm volatile ("dsb 0xF" ::: "memory");
    for (; a < end; a += 32u)
        SCB_DCCMVAC = a;
    __asm volatile ("dsb 0xF" ::: "memory");
}

static int dma2d_blit_hook(uint8_t *dst, const uint8_t *src, uint32_t bytes)
{
    /* Two L8 pixels per declared RGB565 pixel, so an odd width has no honest
       encoding. It cannot happen at 320, but the fallback is one branch. */
    if (dma2d_pending || (bytes % (2u * X86_VGA13_HEIGHT)) != 0)
        return -1;
    /* DMA2D fetches halfwords here; both ends must be even. The aperture is
       page-aligned and the framebuffer row offset is 20*320, but assert it
       rather than inherit it. */
    if ((((uint32_t)(uintptr_t)dst | (uint32_t)(uintptr_t)src) & 1u) != 0)
        return -1;

    dcache_clean_range(src, bytes);

    uint32_t px = bytes / (2u * X86_VGA13_HEIGHT);   /* 160 */
    if (gw_firmware_abi()->dma2d_m2m_rgb565_start((uint32_t)(uintptr_t)src,
                                                  (uint32_t)(uintptr_t)dst,
                                                  (uint16_t)px,
                                                  X86_VGA13_HEIGHT) != 0) {
        x86_dma2d_fallback++;
        return -1;                       /* caller does the row loop instead */
    }
    dma2d_pending = 1;
    x86_dma2d_blits++;
    return 0;
}

/*
 * NOTHING may read or write the framebuffer between the start above and this.
 * The engine owns those 64,000 bytes until it says otherwise, and the SWAP is
 * the hard deadline: presenting a buffer with a transfer still in it is the
 * mid-draw artefact docs/08 spent four rounds removing, arriving by a new road.
 *
 * The timeout is not belt and braces either. gwemu completes synchronously, so
 * this returns immediately there and the bound is only ever load-bearing on
 * silicon -- where a wedged engine must cost one frame, not the machine.
 */
static void dma2d_sync(void)
{
    if (!dma2d_pending)
        return;
    dma2d_pending = 0;
    x86_dma2d_waits++;
    (void)gw_firmware_abi()->dma2d_poll(20u);
}

/*
 * ONE 64-BYTE TRANSFER AT INIT, BECAUSE THE REAL ONE IS NOT REACHABLE TO TEST.
 *
 * Measured, not assumed: with this built and the counters watched under gwemu,
 * WOLF3D reaches Mode Y within one second (x86_modey_presents=2 at t+1.0s) and
 * PRINCE_OF_PERSIA never leaves text (x86_video_mode_byte=0x0F03), so
 * x86_dma2d_blits stayed 0 for the whole window on both. There is no workload
 * in this tree that puts a CHAINED 13h screen up long enough to sample, which
 * means an A/B of the rendered picture proves only that the FALLBACK still
 * works -- it never exercised the engine at all.
 *
 * So the wiring gets its own witness. This proves the ABI call is reachable,
 * that START accepts the two-L8-pixels-as-one-RGB565 encoding, that POLL
 * returns, and that the bytes actually move -- on gwemu AND on silicon, with no
 * guest and no video mode involved. It does NOT prove the timing, and it does
 * not prove the wait below is placed correctly against the swap; nothing short
 * of hardware can. x86_dma2d_selftest: 0 = not run, 1 = pass, 2 = START
 * refused, 3 = bytes wrong.
 */
volatile uint32_t x86_dma2d_selftest;
static uint8_t dma2d_st_src[64];
static uint8_t dma2d_st_dst[64];

static void dma2d_selftest(void)
{
    for (unsigned i = 0; i < sizeof dma2d_st_src; i++) {
        dma2d_st_src[i] = (uint8_t)(i * 7u + 1u);
        dma2d_st_dst[i] = 0;
    }
    dcache_clean_range(dma2d_st_src, sizeof dma2d_st_src);
    if (gw_firmware_abi()->dma2d_m2m_rgb565_start(
            (uint32_t)(uintptr_t)dma2d_st_src,
            (uint32_t)(uintptr_t)dma2d_st_dst, 32u, 1u) != 0) {
        x86_dma2d_selftest = 2;
        return;
    }
    (void)gw_firmware_abi()->dma2d_poll(20u);
    /* The engine wrote AXI behind the D-cache, so this core's view of the
       destination is stale until it is invalidated. DCIMVAC, same raw-SCS
       idiom; the buffer is ours and was never dirty, so nothing is lost. */
    {
        uint32_t a = (uint32_t)(uintptr_t)dma2d_st_dst & ~31u;
        uint32_t end = (uint32_t)(uintptr_t)dma2d_st_dst + sizeof dma2d_st_dst;
        __asm volatile ("dsb 0xF" ::: "memory");
        for (; a < end; a += 32u)
            *(volatile uint32_t *)0xE000EF5C = a;      /* SCB->DCIMVAC */
        __asm volatile ("dsb 0xF" ::: "memory");
    }
    for (unsigned i = 0; i < sizeof dma2d_st_src; i++)
        if (dma2d_st_dst[i] != dma2d_st_src[i]) {
            x86_dma2d_selftest = 3;
            return;
        }
    x86_dma2d_selftest = 1;
}
#else
static void dma2d_sync(void) { }
#endif

/*
 * RETRO-GO'S HUD ON A MODE Y SCREEN (owner, 2026-11-06: "in Epic Pinball the
 * volume and brightness bars do not show"). The firmware draws the bars into
 * the ACTIVE buffer only, and a Mode Y title paints BOTH buffers itself, on
 * its own flips -- so the HUD was simply never drawn there. While it is up it
 * is now drawn after each paint into the active buffer and its corner copied
 * to the other one (the panel shows either); 60 x 140 bytes, not the frame,
 * because the framebuffers are uncached and a full read-back costs
 * milliseconds. When it goes, one more call lets the firmware give back the
 * CLUT slots it borrowed, and a repaint wipes the bars.
 */
X86_UC_BSS(x86_single_clut_swaps) volatile uint32_t x86_single_clut_swaps; /* double lcd_swap() for a palette, one buffer */
X86_UC_BSS(x86_single_clut_offs) volatile uint32_t x86_single_clut_offs;   /* runs that gave up one buffer for it */
X86_UC_BSS(fb_single_off) static uint8_t fb_single_off;       /* palette-heavy title: two buffers from now on */
X86_UC_BSS(single_clut_frames) static uint8_t single_clut_frames;
X86_UC_BSS(single_clut_window) static uint8_t single_clut_window;
X86_UC_BSS(single_clut_busy) static uint8_t single_clut_busy;   /* bad windows, net of good ones */
X86_UC_BSS(single_clut_late0) static uint32_t single_clut_late0; /* frame_overruns at the window's start */
#ifndef X86_SINGLE_CLUT_LATE
#define X86_SINGLE_CLUT_LATE 2u     /* late frames in 64 (PD1 at 2600: ~6) */
#endif
#ifndef X86_SINGLE_CLUT_WINDOWS
#define X86_SINGLE_CLUT_WINDOWS 4u  /* bad windows of 64 frames, net of good ones */
#endif
#ifndef X86_SINGLE_CLUT_MAX
#define X86_SINGLE_CLUT_MAX 8u      /* palettes in 64 frames that send a title back to two buffers */
#endif

#if X86_FLASH_TIER
/* The flash tier's progress box, on whatever the panel is showing: both
   buffers, unless the second one is guest memory (fb_single). */
X86_UC_TEXT(ft_bar) static void ft_bar(unsigned pct)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    for (unsigned which = 0; which < (fb_single ? 1u : 2u); which++) {
        uint8_t *fb = (uint8_t *)(which ? abi->lcd_get_inactive_buffer()
                                        : abi->lcd_get_active_buffer());
        if (fb)
            x86_osk_progress(fb, FRAME_W, "Guardando en la flash...", pct);
    }
}
#endif
X86_UC_BSS(fb_single_hold) static uint8_t fb_single_hold; /* frames before single_enter may run again */
#define HUD_COPY_X 260u
#define HUD_COPY_W (FRAME_W - HUD_COPY_X)
#define HUD_COPY_H 142u
static uint8_t modey_hud_was;

static void modey_hud_draw(const gw_firmware_abi_t *abi)
{
    uint8_t *a = (uint8_t *)abi->lcd_get_active_buffer();
    uint8_t *b = (uint8_t *)abi->lcd_get_inactive_buffer();
    abi->common_ingame_overlay();
    if (!a || !b || fb_single)
        return;
    for (unsigned y = 0; y < HUD_COPY_H; y++)
        memcpy(b + y * FRAME_W + HUD_COPY_X, a + y * FRAME_W + HUD_COPY_X,
               HUD_COPY_W);
}

#ifdef X86_DBG_BEAM
uint32_t x86_dbg_beam[32];   /* beam line/16 at paint start [0..15] and end [16..31], single buffer */
#endif
static void modey_paint_both(const gw_firmware_abi_t *abi);

/* Once a frame while the screen is unchained, painted or not. */
static void modey_hud_frame(const gw_firmware_abi_t *abi)
{
    int vis = common_emu_state.overlay != 0;
    if (vis && !modey_hud_was)
        modey_hud_draw(abi);           /* raised between two paints */
    else if (!vis && modey_hud_was) {
        abi->common_ingame_overlay();  /* releases the HUD's CLUT slots */
        modey_hud_was = 0;
        modey_paint_both(abi);         /* and wipes the bars */
    }
    modey_hud_was = (uint8_t)vis;
}

/* 2, except for the frame loop's own paint of mode 12h: that one repaints
   every frame, so the active buffer alone is enough and the swap carries it
   -- the rule every non-aliased mode already follows. Painting both cost the
   640x480 title half its CPU. */
static uint8_t modey_paint_bufs = 2;

static void modey_paint_both(const gw_firmware_abi_t *abi)
{
    /* VPROF: the PARENT bracket. x86_video_render() and x86_osk_draw() carry
       their own, so `paint - 2*(render + osk)` is the buffer-address and
       mode-check work around them. See x86_vprof.h on why these three are
       deliberately not exclusive. */
    X86_VPROF_BEGIN(pt);
#ifdef X86_DBG_BEAM
    if (fb_single) x86_dbg_beam[((*(volatile uint32_t *)0x50001044u) & 0xFFFFu) >> 4 & 15u]++;
#endif
    /* SOMETHING OF OURS OVER THE PICTURE: render into the buffer the panel is NOT on
       and copy the finished picture to the other. Rendered in its turn, that one showed
       the bare picture until the keys were back on it, at every page flip: The
       Incredible Machine's mouse help blinked (the owner's video, 2026-12-30). The
       "active" one can be the one on the glass -- lcd_swap() changes the name at once
       and the panel only at its vblank, with the guest running in between -- so the
       panel is asked (L1CFBAR). */
    /* fb_single: the second buffer is guest memory (single_enter) */
    const unsigned bufs = fb_single ? 1u : modey_paint_bufs;
    const int over = bufs > 1u && x86_osk_over();
    uint8_t *two[2] = { abi->lcd_get_active_buffer(), abi->lcd_get_inactive_buffer() };
    const unsigned turn = over && *(volatile uint32_t *)0x500010ACu == (uint32_t)(uintptr_t)two[0];
    for (unsigned which = 0; which < bufs; which++) {
        uint8_t *fb = two[which ^ turn];
        if (!fb)
            continue;
        if (over && which) {
            memcpy(fb, two[turn], FRAME_W * FRAME_H);
            continue;
        }
        x86_video_render(fb, FRAME_W);
        /* Unchained only, so the hook cannot have fired -- but a mode change
           between the two paints is the guest's to make, not ours to assume. */
        dma2d_sync();
        {
            X86_VPROF_BEGIN(ok);
            x86_osk_draw(fb, FRAME_W);
            X86_VPROF_END(ok, osk);
        }
    }
    if (common_emu_state.overlay)
        modey_hud_draw(abi);
#ifdef X86_DBG_BEAM
    if (fb_single) x86_dbg_beam[16u + (((*(volatile uint32_t *)0x50001044u) & 0xFFFFu) >> 4 & 15u)]++;
#endif
    X86_VPROF_END(pt, paint);
}

/* The title's `[video] vga_pages`, or the build's default when the .cfg does
   not name it. See X86_SET_VGA_PAGES in x86_settings.h. */
/*
 * A TITLE THAT DRAWS WHERE THE CARD HAS NO MEMORY GETS THE WHOLE CARD, BY ITSELF.
 *
 * Epic Pinball, Jazz Jackrabbit, Pinball Illusions, The Incredible Machine: each
 * came up doubled, striped or with half its picture until somebody wrote
 * `vga_pages = 3` in its settings. The stores that found no storage say it as well
 * (x86_vga_modey_lost_drawn), so the setting is written here, once, as if chosen: the
 * next 256-colour mode set takes the flat card, and every launch from then on starts
 * with it. A .cfg that names `vga_pages` has decided, and nothing is learnt.
 *
 * NOT A 32-BIT TITLE. The card is 50 of the guest's frames, for good, and those are
 * the titles that do not fit in what is left: Dark Forces draws off its pages, shows
 * a right picture all the same, and once it had learnt went from 147 frames to 97 and
 * from 5.0 pictures a second to 1.45 in its first mission (console, 2026-12-29).
 */
#define PAGES_LEARN 1024u               /* UGH loses 1,400 in its title and is unreadable */
#define PAGES_WAIT  360u                /* six seconds of frames for a mode set to put it right */
#define PAGES_EARLY 5400u               /* a minute and a half: nothing played yet */
static int pages_told(void)
{
    return x86_settings_base_is_set(X86_SET_VGA_PAGES)
        || x86_settings_get(X86_SET_VGA_PAGES) != x86_settings_builtin(X86_SET_VGA_PAGES);
}

/* What was not stored is gone, and only the title can draw it again. If its next mode
   set has not done so by itself, the user is told; early on the machine is reset
   too, and the title starts again with the whole card. */
volatile uint32_t x86_pages_said;
static uint8_t x86_pages_flat32;        /* a 32-bit title: it keeps its frames */
static void say_box(const char (*say)[25], unsigned tenths);
__attribute__((cold, noinline, optimize("Os"))) static void pages_learn(void)
{
    static const char said[2][2][2][25] = {
        {{ "MEMORIA DE VIDEO LISTA", "El juego se reinicia" },
         { "VIDEO MEMORY IS SET", "Starting the game again" }},
        {{ "MEMORIA DE VIDEO LISTA", "Al salir y volver, bien" },
         { "VIDEO MEMORY IS SET", "Right from the next start" }},
    };
    static uint32_t at;                 /* frame of the lesson + 1; ~0: nothing left to say */

    if (!at) {
        at = pages_told() ? ~0u : frames_rendered + 1u;
        if (at == ~0u)
            return;
        x86_settings_set(X86_SET_VGA_PAGES, 3);
        settings_save();
        printf("DOS: this title draws in all of video memory: vga_pages = 3 from now on\n");
    } else if (at != ~0u && frames_rendered - at >= PAGES_WAIT) {
        const gw_firmware_abi_t *abi = gw_firmware_abi();
        const char *lang = abi->i18n_lang_code();
        /* ...or a saved game was resumed, or memory is lent that a reset would lose. */
        const int late = at > PAGES_EARLY || x86_ss_loads || fb_single || x86_mod_jit;

        at = ~0u;
        if (x86_vga_modey_flat || !x86_vga_is_unchained())
            return;
        x86_pages_said++;
        say_box(said[late][lang[0] != 'e' || lang[1] != 's'], late ? 30u : 50u);
        if (!late)
            guest_again = 1;
    }
}

/*
 * "THIS GAME NEEDS X". A title that stops within ten seconds of asking for something
 * this machine has not got is told on the screen what it was, in place of a dead picture.
 * Only then: many ask for VESA or VCPI, take no for an answer and play.
 */
#define NEED_FRAMES 600u
volatile uint32_t x86_need_said;        /* what the box said; 4: an instruction */
static uint32_t need_was, need_at;
__attribute__((cold, noinline, optimize("Os"))) static void need_say(void)
{
    static const char said[4][2][25] = {
        { "NECESITA SVGA (VESA)", "NEEDS SVGA (VESA)" },
        { "NECESITA VCPI (EMM386)", "NEEDS VCPI (EMM386)" },
        { "NECESITA PAGINACION 386", "NEEDS 386 PAGING" },
        { "INSTRUCCION SIN HACER", "MISSING INSTRUCTION" },
    };
    const char *lang = gw_firmware_abi()->i18n_lang_code();
    const int en = lang[0] != 'e' || lang[1] != 's';
    char box[2][25];
    uint32_t n = x86_need;

    if (cpu_state_ptr->cr0 >> 31)
        n = X86_NEED_PAGING;
    else if (n && n == need_was && frames_rendered - need_at > NEED_FRAMES)
        n = 0;
    if (!n && guest_exit_reason == X86_EXIT_UNIMPLEMENTED)
        n = 4;
    if (!n)
        return;
    x86_need_said = n;
    memcpy(box[0], said[n - 1u][en], 25);
    if (n == 4u)
        snprintf(box[1], 25, "%04lX", (unsigned long)(cpu_state_ptr->exit_info & 0xFFFFu));
    else
        memcpy(box[1], en ? "DosAT does not have it  " : "DosAT aun no lo tiene   ", 25);
    say_box((const char (*)[25])box, 10u);
}

int x86_video_modey_layout_flat(void)
{
    /* `vga_pages = 3`, or `vga_stride = 16384`: pages of exactly one 16 K
       chunk ARE the flat card's layout, so a title that says so gets it --
       with the off-screen cache as its fourth chunk when there is no page 3.
       Doom keeps its status bar's background at 0xC000, which the three-page
       model has no storage for (docs/08 §8). */
    /* 1 = the card, read fix-up and all; 2 = its layout only (the stride
       alone): stores keep the trap and the leaf, x86_vga_modey_set_flat(). */
    if (pages_told()
            && x86_settings_get(X86_SET_VGA_PAGES) == 3)
        return 1;
    return x86_settings_get(X86_SET_VGA_STRIDE) == 16384 ? 2 : 0;
}

int x86_video_modey_pages_pinned(void)
{
    return pages_told();
}

/* `[video] vga_stride`, when it names a stride the Mode Y model can store
   (X86_SET_VGA_STRIDE in x86_settings.h); WOLF3D's otherwise. */
uint32_t x86_video_modey_page0(void)
{
    uint32_t v = (uint32_t)x86_settings_get(X86_SET_VGA_STRIDE);
    return (v >= 16000u && v <= 20480u) ? v : 16640u;
}

unsigned x86_video_modey_extra_pages(void)
{
    if (pages_told())
        return (unsigned)x86_settings_get(X86_SET_VGA_PAGES);
    return X86_MODEY_EXTRA_PAGES;
}

void x86_video_page_flip(void)
{
#if X86_MODEY_PRESENT_ON_FLIP
    /* `vsync_lock = 3` ends every slice in the part of the guest's frame where
       it draws nothing, so the frame loop's own paint -- at the panel's vblank
       -- already shows a complete picture (0 of 2,497 mid-draw, measured). A
       present here instead lands wherever the beam happens to be: on Pinball
       Fantasies' table 383 of 2,659 paints started on lines 48-143 of the
       panel, each one a frame cut in two, and the policy then skips the loop's
       paint for the frames after it. frame_owes_paint() paints every frame. */
    {
        extern uint8_t x86_vga_lock_early;
        if (x86_vga_lock_early || x86_vsync_lock)
            return;
    }
    /* VPROF: this call is reached from INSIDE x86_cpu_interp_asm(), so every
       cycle it costs is charged to the GUEST zone by x86_zones.h. That is the
       whole reason this instrument exists -- see x86_vprof.h. */
    X86_VPROF_COUNT(x86_vprof_paint_flip);
    modey_paint_both(gw_firmware_abi());
    x86_modey_presents++;
#endif
}

/* Does the frame loop still owe this frame a paint? The DECISION lives in the
   core (x86_video_modey_paint_due), beside the store counter it reads and where
   tests/test_video.py can drive it without an LCD; this is only the switch that
   takes the whole scheme back to the tearing model. */
/*
 * ONE BUFFER, A SLOW MODE Y TITLE: PAINT WHEN IT FLIPPED (2026-12-03).
 *
 * With `vsync_lock = 2` the frame loop waited for the panel's vblank and
 * repainted the Mode Y page on EVERY iteration -- 35 a second in Doom, whose
 * picture changes on its own page flips, twice a second. Zones, Doom in play
 * on the console: 11-13% of the wall waiting for the panel, for nothing.
 * Now an iteration with no new flip (and no palette to load) owes no paint and
 * no wait, except every X86_SLOW_PAINT_EVERY-th one, which keeps a title that
 * draws onto its shown page without flipping from looking frozen.
 */
#ifndef X86_SLOW_PAINT_EVERY
#define X86_SLOW_PAINT_EVERY 4u
#endif
#ifndef X86_SLOW_PAINT_QUIET
#define X86_SLOW_PAINT_QUIET 16u     /* iterations with no flip before the every-Nth paint */
#endif
static uint32_t slow_paint_flips, slow_paint_n;
static int slow_paint_skip(void)
{
    extern uint8_t x86_vga_lock_early;
    if (!X86_SLOW_PAINT_EVERY || !fb_single || !x86_vga_lock_early || !x86_vga_is_unchained()
        || fb_single_clut || x86_osk_visible())
        return 0;
    /* NOT UNDER A LOCK (1, 3). A locked title owes the panel a picture every
       refresh -- that is what the lock is. Pinball Fantasies (`vsync_lock = 3`,
       which also lends fb2, so fb_single) scrolls by moving the display start
       and draws its ball onto the shown page: with the view still there is no
       flip, and three refreshes in four went unpainted -- the ball at 17 a
       second. The owner saw it (2026-12-04) when the quiet run below made it
       sixteen in a row. This scheme is for the title too slow to fill a
       refresh: `vsync_lock = 2` or none, where x86_vsync_lock is 0. */
    if (x86_vsync_lock)
        return 0;
    if (x86_vga_modey_flips != slow_paint_flips) {
        slow_paint_flips = x86_vga_modey_flips;
        slow_paint_n = 0;
        return 0;
    }
    /* A title that flipped a moment ago is one that flips: nothing is owed
       between its flips. The every-Nth paint is for the one that stopped. */
    if (++slow_paint_n < X86_SLOW_PAINT_QUIET)
        return 1;
    return (slow_paint_n % X86_SLOW_PAINT_EVERY) != 0u;
}
static uint8_t slow_paint_skipping;
volatile uint32_t x86_slow_paint_skips;
#ifndef X86_PAINT_DEFER
#define X86_PAINT_DEFER 1
#endif
X86_UC_BSS(paint_defer_ms) static uint8_t paint_defer_ms;   /* frame_vsync(): the next slice ends at the vblank */
X86_UC_BSS(paint_vb_line) static uint16_t paint_vb_line;    /* LTDC line at which lcd_wait_for_vblank() returns */
X86_UC_BSS(paint_defer_n) static uint8_t paint_defer_n;     /* slices this paint has waited */
#define PAINT_DEFER_MAX  4u
#define PAINT_LATE_LINES 10u    /* of the ~254 of a refresh: the vertical blank */
X86_UC_BSS(x86_paint_defers) volatile uint32_t x86_paint_defers;
X86_UC_BSS(paint_slice_cut) static uint8_t paint_slice_cut; /* the last slice was cut short on purpose */
/* 1 = the waits for the panel as they were until 2026-12-24, in mode 13h with one
   buffer and in Mode Y with two (swap_free()): to compare, by probe. */
X86_UC_BSS(x86_wait_old) volatile uint32_t x86_wait_old;
static int slow_paint_can_defer(void)
{
    extern uint8_t x86_vga_lock_early;
    /* Only at Max and with no lock: a fixed `cycles` owes exact slices, and a
       lock (1, 3) has already put the slice's end where it wants it.
       MODE 13h TOO (Heretic, Hexen): it has one page, that a title fills in one
       go from its own buffer, and a paint that finds it half filled shows the
       same half whenever it comes. With new colours owed it does not wait: they
       go out with the picture they belong to. */
    return X86_SLOW_PAINT_EVERY && fb_single && x86_vga_lock_early && !x86_vsync_lock
        && guest_kips == 0u && !fb_single_clut && !x86_osk_visible()
        && (x86_vga_is_unchained()
            || (x86_video_mode_byte == 0x13u && !cga_clut_dirty && !x86_wait_old));
}

/*
 * TWO BUFFERS AND A MODE Y TITLE THAT FLIPS: NOTHING TO WAIT FOR (2026-12-24).
 *
 * Such a title is painted by its own page flips, into both buffers, and between
 * them the frame loop paints nothing (x86_video_modey_paint_due()). It still
 * queued a swap of two equal pictures every iteration and waited for the last
 * one: pacing, for a title that at Max wants every cycle. Wolfenstein 3D on the
 * console (zones, 2026-12-21): 10.4% of the wall. Not for a guest that is idle
 * (HLT): there the wait is what keeps the loop from spinning.
 *
 * The panel takes a palette only at a swap, so an iteration that sends one swaps
 * (fb_single_clut, at the swap itself: the paint that owes it can come after this
 * was asked), and so do all of them while the nine colours are away or on their
 * way (hud_slots_step): the firmware stamps its own by itself then.
 */
X86_UC_BSS(x86_swap_frees) volatile uint32_t x86_swap_frees;
X86_UC_BSS(swap_freed) static uint8_t swap_freed;           /* this iteration queues no swap */
X86_UC_TEXT(swap_free) static int swap_free(void)
{
    extern uint8_t x86_vga_lock_early;          /* the loop paints every frame then */
    return !x86_wait_old && guest_kips == 0u && !x86_vsync_lock && !x86_vga_lock_early
        && x86_video_modey_quiet() && !last_slice_halted && !cga_clut_dirty && !x86_osk_visible()
        && !(hud_hold | x86_hud_state | x86_hud_drawn);
}

static int frame_owes_paint(const gw_firmware_abi_t *abi)
{
#if X86_MODEY_PRESENT_ON_FLIP
    {
        extern uint8_t x86_vga_lock_early;
        const int due = x86_video_modey_paint_due();   /* keeps the policy's state */
        if (slow_paint_skipping)
            return 0;
        if (x86_vga_ega_unfinished()) {     /* the panel keeps the last one */
            if (!fb_single)                 /* ...which the swap is about to put away */
                memcpy(abi->lcd_get_active_buffer(), abi->lcd_get_inactive_buffer(),
                       FRAME_W * FRAME_H);
            return 0;
        }
        /* A lock owes a picture every refresh. Until 2026-12-28 `vsync_lock = 1` left
           Mode Y to the flips, and paint_due() then owes nothing for the eight
           frames after the last one: Pinball Illusions' table stops scrolling with
           the ball still moving, and the ball stood still for 114 ms. */
        return (x86_vga_lock_early || x86_vsync_lock) ? 1 : due;
    }
#else
    return 1;
#endif
}

/*
 * BUTTONS BETWEEN FRAMES.
 *
 * poll_input() runs once per frame, and a frame of a heavy title is long --
 * up to GUEST_SLICE_WALL_MS of guest work before anything is drawn. A tap
 * shorter than that was never seen at all, and a press waited for the next
 * frame: Epic Pinball's flippers "react late, and sometimes not at all".
 * So the guest's runs also look at the buttons, every few ms. Only the game
 * keys: GAME (bit 6, the on-screen keyboard's door) and PAUSE/the menu stay
 * with poll_input(), and nothing is read while the OSK or the pad-mouse owns
 * the buttons. The codes go through the same table and the same controller
 * queue, and the frame's own poll then sees nothing changed.
 */
#ifndef PAD_MID_POLL_MS
#define PAD_MID_POLL_MS 4u
#endif
volatile uint32_t input_mid_polls = 0;
volatile uint32_t input_mid_edges = 0;

static void poll_buttons_mid(const gw_firmware_abi_t *abi)
{
    static uint32_t last_ms;
    uint32_t now = abi->HAL_GetTick();
    odroid_gamepad_state_t pad;

    if ((uint32_t)(now - last_ms) < PAD_MID_POLL_MS)
        return;
    last_ms = now;
    if (x86_osk_visible() || x86_pad_mouse_on)
        return;
    memset(&pad, 0, sizeof(pad));
    abi->odroid_input_read_gamepad(&pad);
    input_mid_polls++;

    uint32_t keys = 0;
    if (pad.values[ODROID_INPUT_UP])     keys |= 1u << 0;
    if (pad.values[ODROID_INPUT_DOWN])   keys |= 1u << 1;
    if (pad.values[ODROID_INPUT_LEFT])   keys |= 1u << 2;
    if (pad.values[ODROID_INPUT_RIGHT])  keys |= 1u << 3;
    if (pad.values[ODROID_INPUT_A])      keys |= 1u << 4;
    if (pad.values[ODROID_INPUT_B])      keys |= 1u << 5;
    if (pad.values[ODROID_INPUT_SELECT]) keys |= 1u << 7;
    if (pad.values[ODROID_INPUT_X])      keys |= 1u << 8;
    if (pad.values[ODROID_INPUT_Y])      keys |= 1u << 9;

    const uint32_t mask = 0x3FFu & ~(1u << 6);
    uint32_t prev = x86_io.input_keys;
    uint32_t changed = (keys ^ prev) & mask;
    if (!changed)
        return;
    x86_io.input_keys = (prev & ~mask) | (keys & mask);
    for (unsigned i = 0; i < 10; i++)
        if (changed & (1u << i)) {
            x86_pad_button(i, (keys & (1u << i)) != 0, pad_emit);
            input_mid_edges++;
        }
}


/*
 * ONE FRAMEBUFFER, AND THE OTHER LENT TO THE GUEST (`vsync_lock = 3`).
 *
 * Pinball Fantasies' table touches 70-86 pages a window but a few more than
 * the 107 frames the flat card leaves it over a minute, and every page the
 * pager then writes to the card is 20-47 ms: the whole picture stops for one
 * to three refreshes, about once a second for the first minute (console,
 * 2026-11-30). The LUT8 framebuffer pair is 2 x 76,800 B; under the lock the
 * paint lands right after the vblank and outruns the beam, so ONE buffer is
 * enough and the second is 18 pager frames.
 *
 *  - entering: fb1 is left both shown and "active" (single_enter()),
 *    and with no lcd_swap() it stays so -- the firmware's own HUD draws into
 *    fb1 as well. fb2 is made cacheable (MPU regions 3-6 cover fb1 alone:
 *    64+8+2+1 KB) and lent to the pager.
 *  - every frame: lcd_wait_for_vblank() instead of the swap and its wait.
 *  - PAUSE/SET or POWER pressed: the pager takes its frames back (written to
 *    the pagefile), fb2's cache lines are cleaned out and single_leave()
 *    restores the firmware's layout BEFORE common_emu_input_loop() can open
 *    the menu, which draws into fb2. The next frame lends it again.
 */
#define FB_LUT8_BYTES (320u * 240u)

X86_UC_BSS(mpu_fb_both) static uint32_t mpu_fb_both[4][2]; /* the firmware's own regions 3-6 */

X86_UC_TEXT(mpu_fb1_only) static void mpu_fb1_only(void)
{
    static const uint32_t base[4] = { 0x24000000u, 0x24010000u, 0x24012000u, 0x24012800u };
    static const uint8_t  size[4] = { 15u, 12u, 10u, 9u };    /* 64K 8K 2K 1K */
    volatile uint32_t *const mpu = (volatile uint32_t *)0xE000ED94u;  /* CTRL */
    uint32_t ctrl;

    __asm volatile ("dmb" ::: "memory");
    ctrl = mpu[0];
    mpu[0] = 0;
    for (uint32_t i = 0; i < 4u; i++) {
        mpu[1] = 3u + i;                                       /* RNR  */
        mpu_fb_both[i][0] = mpu[2] & ~0x1Fu;
        mpu_fb_both[i][1] = mpu[3];
        mpu[2] = base[i];                                      /* RBAR */
        mpu[3] = (3u << 24) | ((uint32_t)size[i] << 1) | 1u;   /* RASR: RW, strongly ordered */
    }
    mpu[0] = ctrl;
    __asm volatile ("dsb\n isb" ::: "memory");
}

/* And back to the firmware's: both buffers uncached. */
X86_UC_TEXT(mpu_fb_back) static void mpu_fb_back(void)
{
    volatile uint32_t *const mpu = (volatile uint32_t *)0xE000ED94u;  /* CTRL */
    uint32_t ctrl;

    __asm volatile ("dmb" ::: "memory");
    ctrl = mpu[0];
    mpu[0] = 0;
    for (uint32_t i = 0; i < 4u; i++) {
        mpu[1] = 3u + i;
        mpu[3] = 0;                         /* off while its base moves */
        mpu[2] = mpu_fb_both[i][0];
        mpu[3] = mpu_fb_both[i][1];
    }
    mpu[0] = ctrl;
    __asm volatile ("dsb\n isb" ::: "memory");
}

#define FB_LOW 0x24000000u          /* the buffer mpu_fb1_only() covers */

X86_UC_TEXT(fb_single_clean) static void fb_single_clean(uint32_t a)
{
    const uint32_t end = a + FB_LUT8_BYTES;
    __asm volatile ("dsb" ::: "memory");
    for (a &= ~31u; a < end; a += 32u)
        *(volatile uint32_t *)0xE000EF70u = a;                 /* DCCIMVAC */
    __asm volatile ("dsb\n isb" ::: "memory");
}

/* The picture as it is now, bars and all, into a buffer: every switch between
   one buffer and two puts it there before the panel is pointed at it. */
X86_UC_TEXT(single_repaint) static void single_repaint(uint8_t *fb)
{
    if (!fb)
        return;
    x86_video_render(fb, FRAME_W);
    dma2d_sync();
    x86_osk_draw(fb, FRAME_W);
    if (common_emu_state.overlay && fb == (uint8_t *)gw_firmware_abi()->lcd_get_active_buffer())
        gw_firmware_abi()->common_ingame_overlay();
}

X86_UC_TEXT(single_enter) static void single_enter(const gw_firmware_abi_t *abi)
{
    extern uint8_t x86_vga_lock_early;
    uint8_t *fb2;

    if (fb_single || !x86_vga_lock_early || fb_single_off || fb_single_never)
        return;
    if (fb_single_hold) {
        fb_single_hold--;
        return;
    }
    /* The firmware's wait and not our own loop: it gives up after 100 ms, and a
       clock change can leave the reload flag stuck (gw_lcd.c). */
    abi->lcd_sleep_while_swap_pending();
    /* mpu_fb1_only() is hard-wired to the LOW buffer, so that one must be the
       buffer we draw in AND the one on the panel. lcd_setup_framebuffers()
       used to see to it, and it blackens both buffers and loses the table: a
       dark frame or two each time PAUSE/SET was let go (the owner,
       2026-12-25). The layout is that of two buffers already, so swaps do:
       the picture into the back buffer and that one on the panel, which also
       puts in the panel's table whatever the firmware had waiting; then the
       draw buffer to the low one, and the panel after it. */
    if ((uintptr_t)abi->lcd_get_active_buffer() != FB_LOW
        && (uintptr_t)abi->lcd_get_inactive_buffer() != FB_LOW)
        return;                              /* not the layout we know: stay double */
    single_repaint((uint8_t *)abi->lcd_get_active_buffer());
    abi->lcd_swap();
    abi->lcd_sleep_while_swap_pending();
    if ((uintptr_t)abi->lcd_get_active_buffer() == FB_LOW)
        single_repaint((uint8_t *)FB_LOW);
    else
        abi->lcd_swap();                     /* the low one is on the panel, and stays: below */
    /* The panel goes on scanning whichever buffer the last swap left it on;
       point it at the low one and let the reload land at the next vblank,
       as lcd_swap() does. */
    *(volatile uint32_t *)0x500010ACu = FB_LOW;                                           /* L1CFBAR */
    *(volatile uint32_t *)0x50001024u = 2u;                                               /* SRCR: VBR */
    abi->lcd_wait_for_vblank();
    abi->lcd_wait_for_vblank();
    fb2 = (uint8_t *)abi->lcd_get_inactive_buffer();
    mpu_fb1_only();
    if (x86_pager_lend(fb2, FB_LUT8_BYTES) != 0)
        abi->lcd_setup_framebuffers(1);     /* the MPU's; and the panel's CLUT is lost */
    else
        fb_single = 1;
    cga_clut_dirty = 1;
    clut256_pushed = (const uint32_t *)1;
}

X86_UC_TEXT(single_leave) static void single_leave(const gw_firmware_abi_t *abi)
{
    uint32_t a;

    if (!fb_single)
        return;
    /* Taking the frames back writes the lent pages to the pagefile -- ~0.4 s
       with nothing feeding the audio DMA, which then replays its last half
       over and over: the buzz on every PAUSE/SET. Silence it first. */
    abi->audio_clear_buffers();
    x86_pager_unlend();
    /* The lent buffer is whichever of the pair is NOT the low one (single_enter
       guarantees that); asking the firmware which is "inactive" here is not. */
    a = (uint32_t)(uintptr_t)abi->lcd_get_inactive_buffer();
    if (a == FB_LOW)
        a = (uint32_t)(uintptr_t)abi->lcd_get_active_buffer();
    fb_single_clean(a);                 /* pager's dirty lines out, before the MPU flips */
    fb_single = 0;
    /* frame_vsync() decides these with one buffer only. Left as they were, a
       title caught between two flips was never painted again until the second
       buffer was lent once more: PAUSE/SET held and the volume pressed twice,
       and Doom and the bar stood still (the owner, 2026-12-25). */
    slow_paint_skipping = 0;
    paint_defer_ms = 0;
    mpu_fb_back();
    fb_single_clean(a);                 /* and what was fetched ahead meanwhile */
    /* The panel shows the low buffer and draws in it. Not through
       lcd_setup_framebuffers(), which blackens both (single_enter()): the draw
       buffer goes to the high one, the picture into it in the colours the
       menu's need, and picture and table reach the panel in one swap. */
    if ((uintptr_t)abi->lcd_get_active_buffer() == FB_LOW)
        abi->lcd_swap();
    abi->lcd_sleep_while_swap_pending();
    hud_slots_now(abi);
    single_repaint((uint8_t *)a);
    abi->lcd_swap();
    abi->lcd_sleep_while_swap_pending();
    memcpy((void *)FB_LOW, (const void *)a, FB_LUT8_BYTES);
    cga_clut_dirty = 1;
    clut256_pushed = (const uint32_t *)1;
}

/*
 * THE ARENA'S LOAN (x86_arena.h): the video arena's idle top, lent to the pager
 * as guest frames while the mode does not need it. Dark Forces in a level
 * holds only mode 13h's 64 KB of ~36 arena pages; its card time is the
 * shortage of frames (console, 2026-12-02: 18 more frames, 40% less card).
 *
 * Taken back BEFORE any arena claim (the hook), so a mode change never fails
 * or shrinks because of it: the guest's pages in those frames are written out
 * first, the cost of one mode change. Re-lent from the frame loop once the
 * same top pages are free again -- checked every 64 frames, a compare when a
 * loan is already out.
 */
X86_UC_BSS(x86_arena_loans) volatile uint32_t x86_arena_loans;   /* loans made */

X86_UC_TEXT(arena_loan_reclaim) static void arena_loan_reclaim(void)
{
    x86_pager_unlend_slot(1);
    x86_arena_loan_return();
    x86_arena_loan_reclaims++;
}

X86_UC_TEXT(arena_loan_tick) static void arena_loan_tick(void)
{
    static uint8_t n;
    uint32_t pages;
    void *base;

    if (x86_arena_loaned || (++n & 63u) || !core_ready)
        return;
    pages = x86_arena_loan_max();
    if (pages < 2u || !(base = x86_arena_loan_take(pages)))
        return;
    if (x86_pager_lend_slot(1, base, pages * X86_ARENA_PAGE) != 0) {
        x86_arena_loan_return();
        return;
    }
    x86_arena_loans++;
}

/* The frame's vsync: the swap's own wait, or the panel's vblank with one buffer. */
X86_UC_TEXT(frame_vsync) static void frame_vsync(const gw_firmware_abi_t *abi)
{
    swap_freed = 0;
    single_enter(abi);
    if (fb_single) {
        /* A frame whose slice already ran past a panel period is late: waiting
           for the next vblank on top only adds idle. Dark Forces in a level
           (console, 2026-12-02): 14.7 ms of card per frame instead of 24 with
           fb2 lent -- and 8.8 ms of this wait took nearly all of it back. */
        const int was_deferred = paint_defer_ms != 0u;
        const volatile uint32_t *const lt = (const volatile uint32_t *)0x50001000u;
        slow_paint_skipping = (uint8_t)slow_paint_skip();
        paint_defer_ms = 0;
        if (was_deferred)
            slow_paint_skipping = 0;            /* the paint put off last time */
        if (slow_paint_skipping)
            x86_slow_paint_skips++;
        else if (guest_exec_ms < 17u) {
#if X86_PAINT_DEFER
            /* THE GUEST RUNS UNTIL THE VBLANK INSTEAD OF THE CORE SLEEPING TO
               IT. A flipped page is whole and stays whole while the title
               draws the next one elsewhere, so its paint can wait a slice: the
               next slice is cut to end where the vblank is (paint_defer_ms,
               read where the slice is set), and only the last millisecond or
               so is slept here. Console, Doom E1M1 walking, 400 PC samples
               (2026-12-04): 13% of them in lcd_wait_for_vblank's WFI. */
            int on_time = 0;
            if (paint_vb_line && slow_paint_can_defer()) {
                const uint32_t total = (lt[0x14 / 4] & 0x7FFu) + 1u;
                const uint32_t y = lt[0x44 / 4] & 0xFFFFu;
                const uint32_t lines = (paint_vb_line + total - y) % total;
                const uint32_t ms = lines * 17u / total;
                /* A slice that ends just past the vblank paints at once: the
                   beam is still above the picture. One that missed it, or
                   ended early, runs on instead of sleeping a refresh away
                   (Heretic and Hexen: 14 and 18% of the wall in that WFI,
                   console, 2026-12-28), three times at most. */
                if (was_deferred && (total - lines) % total <= PAINT_LATE_LINES)
                    on_time = 1;
                else if (ms >= 4u && paint_defer_n < PAINT_DEFER_MAX) {
                    paint_defer_n++;
                    paint_defer_ms = (uint8_t)(ms - 1u);
                    slow_paint_skipping = 1;
                    x86_paint_defers++;
                }
            }
            if (!paint_defer_ms)
                paint_defer_n = 0;
            if (!paint_defer_ms && !on_time)
#endif
            {
                abi->lcd_wait_for_vblank();
                paint_vb_line = (uint16_t)(lt[0x44 / 4] & 0xFFFFu);  /* where the firmware's vblank is */
            }
        }
        /* The on-screen keyboard's TOP band never showed (owner's photo of
           Pinball Fantasies, 2026-12-01): the paint below outruns the beam
           with the GAME picture, the keyboard is drawn over it only after the
           whole render, and by then the beam has scanned rows 0-19 -- every
           refresh. With the keyboard up, start the paint once the beam is
           past that band instead: the render then lands BEHIND the beam
           there and the keyboard is back before the next refresh reaches it,
           and the bottom band is still drawn before the beam gets down to it.
           LTDC CPSR.CYPOS counts from the vsync; BPCR.AVBP is where the
           active area starts. The spin is bounded: a stalled LTDC must not
           hang the core. */
        if (x86_osk_visible()) {
            const volatile uint32_t *ltdc = (const volatile uint32_t *)0x50001000u;
            const uint32_t from = (ltdc[0x0C / 4] & 0x7FFu) + 1u + 24u;
            uint32_t n = 0;
            /* the vblank may be reported at the bottom of the frame: let the
               line wrap first, then reach the band's end */
            while (n++ < 2000000u && (ltdc[0x44 / 4] & 0xFFFFu) >= from)
                ;
            while (n++ < 4000000u && (ltdc[0x44 / 4] & 0xFFFFu) < from)
                ;
        }
    }
    else if ((swap_freed = (uint8_t)swap_free()) != 0u) {
        x86_swap_frees++;
        swap_waited = 0;                        /* no two waits running: */
        swap_period_ms = 0;                     /* the period is not measured */
    } else
        swap_wait(abi);
}

/* The menu (PAUSE/SET) and POWER draw into fb2: take it back first. 1 = one of
   them may run inside this poll's common_emu_input_loop(), on the key's
   RELEASE: the flash index's reserve (ft_index_hold) is then lent to it -- the
   list of saves takes 2.1 KB of the AHB heap and every file 1 KB. */
X86_UC_TEXT(single_before_menu) static int single_before_menu(const gw_firmware_abi_t *abi,
                                                              const odroid_gamepad_state_t *pad)
{
    /* The firmware opens its menu on the RELEASE of PAUSE/SET (common.c,
       `pause_pressed && !VOLUME`), not on the press. Leaving on the press and
       re-entering on the next frame put the menu, drawn on the panel's other
       buffer, straight onto guest memory. Stay out while either key is down
       and for half a second after. */
    if (pad->values[ODROID_INPUT_VOLUME] || pad->values[ODROID_INPUT_POWER]
        || common_emu_state.pause_after_frames > 0) {
        fb_single_hold = 35;
        if (fb_single)
            single_leave(abi);
    }
    else if (!(input_pad_raw & (1u << ODROID_INPUT_VOLUME | 1u << ODROID_INPUT_POWER)))
        return 0;
#if X86_FLASH_TIER
    ft_index_give(abi);
#endif
    return 1;
}

static void poll_input(const gw_firmware_abi_t *abi)
{
    odroid_gamepad_state_t pad;
    memset(&pad, 0, sizeof(pad));
    abi->odroid_input_read_gamepad(&pad);

    /* Hand the frame to the firmware before consuming it ourselves. This is
       what makes PAUSE/SET open the Retro-Go overlay, and it owns save states,
       brightness, volume and exit. Reading the gamepad directly and stopping
       there -- which is what this did -- leaves the core running inside
       Retro-Go with no way to get back out of it. */
    /* The array lives on this stack frame and the menu runs INSIDE the call,
       so it is alive for exactly as long as it is used; only the value buffer
       has to outlive the call, and it is static. */
    odroid_dialog_choice_t options[] = {
        {CPU_OPTION_ID, "CPU Speed", cpu_profile_value, 1, &cpu_profile_cb},
        {BASS_OPTION_ID, "Speaker bass", ear_value[0], x86_mod_sb, &ear_cb},
        {HISS_OPTION_ID, "Hiss filter", ear_value[1], x86_mod_sb, &ear_cb},
#if X86_NOR_SNAP
        {NOR_OPTION_ID, "Cold RAM->NOR", nor_snap_value, 1, &nor_snap_cb},
#endif
        ODROID_DIALOG_CHOICE_LAST,
    };
    hud_slots_poll(abi, &pad);
    const int menu = single_before_menu(abi, &pad);
    abi->common_emu_input_loop(&pad, options, core_repaint);
#if X86_FLASH_TIER
    if (menu) ft_index_hold(abi);
#endif

    input_polls++;
    {
        uint32_t raw = 0;
        for (unsigned i = 0; i < ODROID_INPUT_MAX && i < 32; i++)
            if (pad.values[i]) raw |= 1u << i;
        input_pad_raw = raw;
        input_pad_seen |= raw;
    }

    uint32_t keys = 0;
    if (pad.values[ODROID_INPUT_UP])     keys |= 1u << 0;
    if (pad.values[ODROID_INPUT_DOWN])   keys |= 1u << 1;
    if (pad.values[ODROID_INPUT_LEFT])   keys |= 1u << 2;
    if (pad.values[ODROID_INPUT_RIGHT])  keys |= 1u << 3;
    if (pad.values[ODROID_INPUT_A])      keys |= 1u << 4;
    if (pad.values[ODROID_INPUT_B])      keys |= 1u << 5;
    if (pad.values[ODROID_INPUT_START])  keys |= 1u << 6;
    if (pad.values[ODROID_INPUT_SELECT]) keys |= 1u << 7;
    if (pad.values[ODROID_INPUT_X])      keys |= 1u << 8;
    if (pad.values[ODROID_INPUT_Y])      keys |= 1u << 9;

    uint32_t prev = x86_io.input_keys;
    uint32_t changed = keys ^ prev;
    x86_io.input_keys = keys;
    input_keys_now = keys;

    /*
     * ---- The on-screen keyboard's door -------------------------------------
     *
     * GAME cycles OFF -> keyboard -> mouse -> OFF (x86_osk.c). This function
     * does not know that: it asks x86_osk_visible() whether the OSK owns the
     * buttons and routes on that alone, so growing the cycle changes nothing
     * here. GAME is bound to nothing in pad_scancode[] for exactly this.
     *
     * The frame the OSK OPENS on and the frame it CLOSES on both belong to the
     * OSK, and neither emits a guest key: a button still held across the
     * transition must not read as a fresh press on either side of it.
     *
     * Anything the guest still has DOWN is released first. Our controller is
     * edge-driven from this table, so a key whose button is "let go" by a mode
     * switch rather than by the user would stay down inside the guest forever
     * -- a break code is the only thing that can clear it.
     */
    {
        const uint32_t game = 1u << 6;
        const int was_up = x86_osk_visible();

        /* Real host time, every frame: held-direction repeat runs at a fixed
           rate, and the help and the notices leave on time with it closed. */
        x86_osk_set_now_ms(abi->HAL_GetTick());

        if ((changed & game) && (keys & game)) {
            if (!was_up) {
                for (unsigned i = 0; i < 10; i++)
                    if (prev & (1u << i))
                        x86_pad_button(i, 0, pad_emit);   /* breaks, combo in reverse */
            }
            x86_osk_cycle();
        }

        if (x86_osk_visible() || was_up) {
            /* The OSK owns the buttons: forget every hold, so one held across
               it does not come back already past the repeat delay. */
            x86_pad_repeat(0, 0, pad_emit);
            if (x86_osk_visible() && was_up) {
                x86_osk_input(keys);
            }
            goto deliver;
        }
    }

    /* Typematic repeat for buttons held past the delay (x86_pad.h). Before the
       early return: a held button is exactly the case where nothing CHANGED. */
    unsigned repeated = x86_pad_repeat(keys, abi->HAL_GetTick(), pad_emit);

    /* `mouse = on`: the d-pad is the pointer while the OSK is closed. Level-
       driven like the OSK's mouse mode (same ramp, same code), so it runs every
       frame -- before the early return, because a held direction changes
       nothing. x86_pad_button() skips buttons 0..3 for the same reason. */
    if (x86_pad_mouse_on)
        x86_osk_mouse_drive(keys);

    if (!changed && !repeated)
        return;

    /* The title's [gamepad] table, or pad_scancode[] when it has none. An
       unbound button (or GAME, which is never bound) emits nothing. */
    for (unsigned i = 0; i < 10; i++)
        if (changed & (1u << i))
            x86_pad_button(i, (keys & (1u << i)) != 0, pad_emit);
deliver:
    input_kbd_ht = (uint32_t)x86_io.kbd_head | ((uint32_t)x86_io.kbd_tail << 8);

    /* Raise IRQ 1 for anything the controller is holding. The OSK reaches the
       guest through this SAME path a button does -- x86_kbd_scancode() then
       IRQ 1 -- which is the whole point of porting only the front end.

       The decision lives in x86_kbd_raise_irq() because this site and the one
       in the slice loop below used to disagree about it, and the unguarded
       version here is what made an OSK keypress invisible until the keyboard
       was closed: it re-armed the one-deep pending slot and forced
       pit_counter to 1 every frame, including while the guest was inside its
       own INT 09h handler with IF clear and could not take the interrupt at
       all -- which does not deliver anything, it just ends the slice after one
       instruction. */
    input_irqs += (uint32_t)x86_kbd_raise_irq(cpu_state_ptr);
}

/*
 * Hand the guest one IRQ 0, if one is owed. The one-deep hard_int_pending slot
 * is the emulated 8259A's whole model of priority: a keyboard IRQ already in it
 * wins and the tick is COUNTED as lost rather than silently dropped, because a
 * guest whose music or movement runs off INT 08h loses a beat here and how
 * often that happens is exactly what nobody could see before.
 */
static uint32_t tick_isr_mark;          /* guest_ticks_dropped+1 when IRQ 0 got stuck */
extern volatile uint32_t x86_tick_ctx_active, x86_tick_arm_mark;
static uint32_t tick_ctx_held;
volatile uint32_t x86_tick_ctx_forced;  /* holds released by the bound          */
volatile uint32_t x86_tick_isr_forced;  /* in-service IRQ 0 cleared by the bound   */
static void arm_tick_irq(void)
{
    if (!tick_irqs_owed)
        return;
    if (x86_oneshot_block) {    /* x86_io.c, x86_pic_eoi_nonspecific() */
        if (x86_pit_ch_mode[0] != 0u)
            tick_irqs_owed = 0;
        return;
    }
    if (cpu_state_ptr->hard_int_pending) {
        guest_tick_irq_lost++;
        return;
    }
    /* NOT WHILE THE LAST ONE IS IN SERVICE. An 8259 holds a level off until
       its EOI, and a handler that re-enables IF before it EOIs (DOS/16M does,
       to reflect the tick to real mode) relies on exactly that. The tick stays
       OWED and goes in at the next arm after the EOI (Dark Forces, docs/13). */
    if (x86_pic_in_service(0)) {
        /* ...BOUNDED, like the keyboard's and the Sound Blaster's. A tick
           whose handler returns without an EOI otherwise holds IRQ 0 off for
           good, and every guest clock stops with it. Doom under DOS/4GW, once
           DMX's timer runs at 140 Hz: three EOIs, then a tick that never got
           one, and I_StartupTimer waited forever on a tick counter that no
           longer moved (gwemu, 2026-11-07, about one run in two; which path
           drops the EOI is not yet known -- docs/13). Eight ticks' worth of
           guest time with the level held is not a handler still running. */
        if (!tick_isr_mark) {
            tick_isr_mark = guest_ticks_dropped + 1u;
            return;
        }
        if (x86_pit_ch_mode[0] == 0u)
            guest_ticks_dropped++;      /* a one-shot offered again: it counts here */
        if (guest_ticks_dropped + 1u - tick_isr_mark < 8u)
            return;
#ifdef X86_DIAG_EVR
        x86_evr_frozen = 1;
#endif
        x86_pic_eoi_level(0);
        x86_tick_isr_forced++;
    }
    /* ...AND NOT WHILE ITS HANDLER IS STILL RUNNING (x86_pmode.c, "one timer
       tick at a time"), bounded the same way: 32 refused arms is several
       frames, not a handler. */
    if (x86_tick_ctx_active) {
        if (++tick_ctx_held < 32u)
            return;
        x86_tick_ctx_active = 0;
        x86_tick_ctx_forced++;
    }
    tick_ctx_held = 0;
    tick_isr_mark = 0;
    x86_tick_arm_mark = 1;
    cpu_state_ptr->hard_int_pending = 0x08;
    EVR('A', guest_ticks, cpu_state_ptr->eflags);
    x86_pic_mark_in_service(0);
    x86_pit_counter_forced(1);       /* NOT a raw store: see x86_pit_sync() */
    tick_irqs_owed--;
    guest_ticks++;
}

/*
 * A FAST TIMER ON A LOCKED FRAME IS COUNTED IN GUEST TIME. The ticks owed come
 * from whole milliseconds of wall time: a 14.3 ms frame reads 14 or 15, which
 * at 140 Hz is nothing and at 11 kHz is 154 or 165 ticks where the PIT gives
 * 157.8. Pinball Dreams 2's AdLib driver keeps its music on the vertical
 * retrace by counting those ticks and aiming 5 of them early; with 11 of jitter
 * it never locks: it holds the game up to half a frame spinning on 0x3DA, or
 * misses the retrace and loses a whole one.
 * So a frame gets the ticks its own slice is worth. The wall clock still rules
 * in the long run: what it owes beyond two carries' worth is paid as before.
 * Only for a timer of 1.1 kHz and up. Once a frame, hence RAM_UC.
 */
#define TICK_EVEN_DIV   1065u
X86_UC_BSS(tick_even_acc)  static uint32_t tick_even_acc;   /* part of a tick */
X86_UC_BSS(tick_even_bank) static int32_t  tick_even_bank;  /* owed, not given */
X86_UC_TEXT(tick_frame_cold) static void tick_frame_cold(uint32_t slice, uint32_t div)
{
    /* The one-shot block is bounded in frames (x86_pic_eoi_nonspecific()). */
    if (!x86_oneshot_block)
        oneshot_block_frames = 0;
    else if (++oneshot_block_frames >= ONESHOT_BLOCK_FRAMES) {
        x86_oneshot_block = 0;
        oneshot_block_frames = 0;
        x86_oneshot_forced++;
    }

    /* At Max there is no guest rate to count in. */
    if (!x86_vsync_lock || !x86_pit_kips || tick_phase_on || div > TICK_EVEN_DIV)
        return;
    const uint32_t den = x86_pit_kips * div;
    const int32_t cap = (int32_t)(TICK_CARRY_MS * 1193u / div);
    tick_even_acc += slice * 1193u;
    uint32_t n = tick_even_acc / den;
    tick_even_acc -= n * den;
    tick_even_bank += (int32_t)tick_irqs_owed - (int32_t)n;
    /* The panel and the wall clock differ by a little, so the bank fills in a
       minute: past one carry it is worked off a tick a frame. Paying the whole
       excess let the jitter through again (gwemu: 57 steps a second, not 68). */
    if (tick_even_bank > cap) {
        uint32_t more = tick_even_bank > 2 * cap ? (uint32_t)(tick_even_bank - 2 * cap) : 1u;
        n += more;
        tick_even_bank -= (int32_t)more;
    } else if (tick_even_bank < -cap) {
        tick_even_bank = -cap;
    }
    tick_irqs_owed = n > TICK_IRQ_MAX ? TICK_IRQ_MAX : n;
}

/* Stage identifiers for x86_frame_phase. Kept dense and in body order so a
   sample reads as a position in the iteration, not as a bare tag. */
#define X86_PHASE_FWLOOP   1
#define X86_PHASE_INPUT    2
#define X86_PHASE_PACING   3
#define X86_PHASE_GUEST    4
#define X86_PHASE_VIDEO    5
#define X86_PHASE_AUDIO    6
#define X86_PHASE_SWAP     7
#define X86_PHASE_TAIL     8

/*
 * Enter a stage: publish it, and REFRESH THE WATCHDOG.
 *
 * The refresh is the host-side guard, and it is deliberately here rather than
 * only at the bottom of the body. One refresh per iteration means the window
 * bounds the WHOLE frame, so a stage that overruns takes the device down with
 * a reset -- which destroys the evidence and, on a title that does it every
 * run, makes the machine unusable. Refreshing per stage bounds each STAGE
 * instead: a slow stage becomes a slow frame (visible in
 * x86_frame_phase_worst), and only a stage that genuinely never returns still
 * resets. That is the difference between a hang we can read and a reboot loop.
 */
#define FRAME_PHASE(id)                                                       \
    do {                                                                      \
        uint32_t now__ = abi->HAL_GetTick();                                  \
        uint32_t took__ = now__ - x86_frame_phase_ms;                         \
        if (took__ > x86_frame_phase_worst) {                                 \
            x86_frame_phase_worst = took__;                                   \
            x86_frame_phase_worst_id = x86_frame_phase;                       \
        }                                                                     \
        x86_frame_phase = (id);                                               \
        x86_frame_phase_ms = now__;                                           \
        x86_frame_phase_seq++;                                                \
        if (X86_PHASE_WDOG)                                                   \
            abi->wdog_refresh();                                              \
    } while (0)

/*
 * The guest slice's WALL-CLOCK escape.
 *
 * MAX_SLICE_CEIL bounds a slice in INSTRUCTIONS, and that bound is sound --
 * pit_counter is decremented once per instruction and the interpreter exits
 * when it reaches zero. What it cannot bound is TIME: an instruction is 55
 * cycles or, through the planar aperture with a shadow rebuild behind it, tens
 * of thousands, so a budget that finishes in 12 ms of ordinary code can take a
 * second of that. This turns the worst case into a dropped frame rather than a
 * stage that outlives the watchdog window.
 */
#ifndef GUEST_SLICE_WALL_MS
#define GUEST_SLICE_WALL_MS 120u
#endif

/* The per-stage refresh, separable so the two halves of the guard can be
   graded independently. X86_PHASE_WDOG=0 leaves the single bottom-of-body
   refresh master had, which is the negative control for the refresh half. */
#ifndef X86_PHASE_WDOG
#define X86_PHASE_WDOG 1
#endif

/* Wall-clock ceiling on ONE uninterruptible interpreter call. Well under the
   ~472 ms watchdog window, and above the 65-100 ms whole FRAMES a healthy
   title produces, so it fires on the pathological mix and nothing else. */
/* Audio chunks per regulated slice: max_slice targets GUEST_EXEC_PCT of a
   frame, so 4 puts an audio_pump() boundary every ~3.5 ms of guest work. */
#ifndef AUDIO_CHUNK_DIV
#define AUDIO_CHUNK_DIV 4u
#endif
/* ...and shorter ones while the card costs the title (FT_CARD_MIN_MS): the page
   faults of a run are served inside it, and a burst of them outlives a half.
   Doom's first minutes, none of its pages in the flash yet, simulated from
   recordings (tests/pager, 2026-12-24): 12-18 halves a second played twice with
   4 runs a slice, 3-5 with 16. */
#ifndef AUDIO_CHUNK_DIV_CARD
#define AUDIO_CHUNK_DIV_CARD 16u
#endif

#ifndef GUEST_ASM_MS_MAX
#define GUEST_ASM_MS_MAX 60u
#endif


/*
 * THE AUDIO REFILL RUNS ON THE DMA'S CLOCK, NOT THE FRAME'S.
 *
 * The SAI DMA plays two 800-sample halves at exactly 60 Hz and bumps the
 * firmware's dma_counter as each one finishes; audio_get_active_buffer() is
 * the half it just let go of. This used to be refilled once per FRAME, at the
 * audio phase -- and the frame loop is paced by the PANEL and stretched by the
 * guest, so nothing tied the two together. Measured on two console recordings
 * of Monkey Island (EGA and VGA, AdLib): at 386SX 16, 17-20% of 8 ms windows
 * repeated at exactly two halves' lag (1598 samples) -- a half the DMA played
 * again because the frame that should have rewritten it ran long, heard as a
 * click -- falling to under 1% at 286 8 MHz. The owner also heard the music
 * SPEED UP with the CPU: a short frame after a long one refilled the same
 * half twice, so a block was overwritten unheard and the tune skipped ahead.
 *
 * So the refill is called from every guest sub-slice boundary as well as from
 * the audio phase, and it renders ONLY when dma_counter has moved since the
 * last refill: exactly one block per half played, whatever the frames do, and
 * a block written within a sub-slice (AUDIO_CHUNK_DIV) of the half freeing up
 * instead of up to a frame later. XTulator met the same defect on the same
 * game (its a8dcb4e / 3e55a17) and paced its whole loop off the DMA; this
 * core keeps the panel pacing and moves only the refill.
 *
 * A firmware without dma_counter_ptr gets the old once-per-frame refill.
 */
static uint32_t audio_frames;       /* samples per half, set at audio start */
static uint32_t audio_half_cyc;     /* DWT when it was seen to move */
static int      audio_dma_seen;

/* ====================================================================== *
 * SAVESTATES -- the whole machine, as the bytes it lives in.
 *
 * Retro-Go owns the menu, the slots and the file names; it calls
 * ss_save()/ss_load() with a path (odroid_system_emu_init below). What a slot
 * holds is not a list of devices: it is every byte of core-owned RAM, taken
 * while the guest is stopped between frames, plus the pagefile pages and the
 * XMS store that only exist on the card.
 *
 *   B  RAM_EMU .data+.bss         core statics: every device, the DOS HLE,
 *                                 the pager's books, FatFs over the .dsk
 *   C  RAM_EMU above the bss      guest frames, OPL state, the pool's tenants
 *   A  RAM_UC bss + bonus pool    the arena (VGA planes, CGA, DAC), UC state
 *   D  DTCM, ours                 CPU state, fold table, pager table, aperture
 *   P  live pagefile slots        guest pages that were evicted to the card
 *   X  the XMS store (8 MB+)      extended memory, which is ONLY on the card
 *
 * THE SAME BUILD, THE SAME LAYOUT, OR NOTHING. Pointers inside the image are
 * absolute; the header carries the region table and the ITCM checksum, and a
 * load that does not match both is refused before a byte is written. A .cfg
 * that changes an allocation (vga_pages, sound cards) changes the layout and
 * is refused the same way.
 *
 * A FEW BYTES ARE THIS SESSION'S, NOT THE MACHINE'S: host FILE *s, pointers
 * into the AHB heap, HAL millisecond stamps. They register with x86_ss_keep()
 * and keep their live value across the load. The disk cache and the FatFs
 * window are then invalidated, because the .dsk on the card is newer than
 * neither (guest files are synced before every save).
 *
 * Refused while the Cold RAM->NOR snapshot is attached: those guest pages live
 * in external flash, which is not saved.
 */
extern char __CORE_DATA_START__[], __RAM_EMU_END__[];
extern char __CORE_RAM_UC_CODE_END__[], __RAM_UC_CORE_END__[];

#define SS_MAGIC     "DOSATSS1"
#define SS_VERSION   1u
#define SS_NREG      4u
#define SS_KEEP_MAX  24u
#define SS_KEEP_BYTES 192u

typedef struct { uint32_t addr, len; } ss_region_t;
typedef struct {
    char        magic[8];
    uint32_t    version, hdr_bytes;
    uint32_t    sig_itcm, sig_code_end;
    ss_region_t reg[SS_NREG];
    uint32_t    pgf_slots;          /* (u32 slot, 4 KB) records after the regions */
    uint32_t    xms_bytes;          /* then the XMS store from 8 MB             */
    uint32_t    hostfs_bytes;       /* then the folder's open files (hf[]); 0 in
                                       the .dsk build and in states before
                                       2026-12-18, which then cannot resume a
                                       folder title's open files */
    uint32_t    title;              /* ss_title() */
    uint32_t    reserved[4];
} ss_hdr_t;

X86_UC_BSS(ss_keep) static struct { void *p; uint32_t n; } ss_keep_tab[SS_KEEP_MAX];
X86_UC_BSS(ss_keep_n) static uint32_t ss_keep_n;
X86_UC_BSS(ss_boot) static int8_t ss_boot_slot;
X86_UC_BSS(ss_boot_pending) static uint8_t ss_boot_pending;
X86_UC_BSS(x86_ss_counters) volatile uint32_t x86_ss_saves, x86_ss_loads, x86_ss_refused, x86_ss_errors;
/* Where the last save [0] and load [1] spent their milliseconds: the regions,
   the pagefile records, the XMS store, and the rest (open files, the close).
   A save took ~41 s on the console and a load ~26 s (2026-12-18), and which
   part is which had never been measured. */
X86_UC_BSS(x86_ss_ms) volatile uint32_t x86_ss_ms[2][4];
/* Saves and loads that got no SS_BIG buffer from the heap and went 2 KB at a
   time (gwemu's load did, 2026-12-19). */
X86_UC_BSS(x86_ss_nobig) volatile uint32_t x86_ss_nobig;

X86_UC_TEXT(x86_ss_keep) void x86_ss_keep(void *p, uint32_t bytes)
{
    if (ss_keep_n < SS_KEEP_MAX)
        ss_keep_tab[ss_keep_n++] = (typeof(ss_keep_tab[0])){ p, bytes };
}

X86_UC_TEXT(ss_regions) static void ss_regions(ss_region_t *r)
{
    r[0].addr = (uint32_t)__CORE_DATA_START__;
    r[0].len  = (uint32_t)&__CORE_BSS_END__ - r[0].addr;
    r[1].addr = (uint32_t)&__CORE_BSS_END__;
    r[1].len  = (uint32_t)__RAM_EMU_END__ - r[1].addr;
    r[2].addr = (uint32_t)__CORE_RAM_UC_CODE_END__;
    r[2].len  = (uint32_t)__RAM_UC_CORE_END__ - r[2].addr;
    r[3].addr = ss_dtcm_lo;
    r[3].len  = (ss_dtcm_lo && core_dtcm_next > ss_dtcm_lo)
              ? core_dtcm_next + 4u - ss_dtcm_lo : 0u;
}

/* Position the live pagefile handle (opening it if the pager has not yet). */
X86_UC_TEXT(ss_pgf_seek) static int ss_pgf_seek(uint32_t off)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE *f = pgf_file();
    abi->wdog_refresh();
    return (f && abi->fseek(f, (long)off, SEEK_SET) == 0) ? 0 : -1;
}

X86_UC_TEXT(ss_xms_seek0) static int ss_xms_seek0(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE *f = xms_file();
    abi->wdog_refresh();
    return (f && abi->fseek(f, 0L, SEEK_SET) == 0) ? 0 : -1;
}

/* In 8 KB pieces with the watchdog fed between them: the WWDG window is
   ~470 ms and a 650 KB region in one call is seconds on the card. */
/*
 * ONE CARD COMMAND PER PIECE (2026-12-19). A state is the whole machine --
 * Doom's off.sav is 9.4 MB -- and every byte of it went through stdio's 1 KB
 * buffer: one card command per KB written, and the XMS and pagefile copies
 * one per KB READ as well. POWER in Doom sat about a minute with the panel
 * dark before the console slept (console, 2026-12-18). So for the length of a
 * save or a load the core borrows SS_BIG bytes of the firmware's heap and
 * moves the state through it in pieces that are one command each way
 * (sd_fread/sd_fwrite, above). The heap is where stdio's own buffers live, so
 * the card driver sees the same kind of memory it always did, whatever region
 * (DTCM included) the piece came from. (The SPI driver bounces every block
 * through its own DMA buffer anyway -- user_diskio_spi.c -- but the other
 * mount's driver is not ours to read.) No heap, no change: the 2 KB stack
 * buffer and stdio, as before. The file's format is the same either way.
 */
#define SS_BIG   (32u * 1024u)
#define SS_REC   (4u + X86_PG_SIZE)         /* a pagefile record: slot, page */

/*
 * ...AND WHEN THE HEAP SAYS NO, THE SECTOR CACHE. On the console the heap
 * never had 32 KB at a save or a load (x86_ss_nobig 1 every time,
 * 2026-12-19): the sector cache took all of it at boot but 12 KB (see its
 * claim in app_main), so a Doom save moved its 8 MB XMS store 2 KB per
 * command each way -- 17-20 s of a 21 s save, 13.5 s of a 15 s load. That
 * cache is the same AHB heap memory, and it is a READ cache: a guest write
 * goes to the card and invalidates (x86_disk.c), so nothing in it is
 * unwritten and emptying it loses only hits. It is emptied before the borrow
 * and again after, since the piece bytes are left in its windows; a load
 * empties it anyway. 8 KB at least, so a pagefile record fits.
 */
X86_UC_TEXT(ss_borrow) static uint8_t *ss_borrow(const gw_firmware_abi_t *abi,
                                                 uint32_t *bsz, bool *heap)
{
    uint8_t *p = (uint8_t *)abi->malloc(SS_BIG);
    *bsz = SS_BIG;
    *heap = p != NULL;
    if (!p && disk_cache_mem && x86_disk_cache_bytes >= 8192u) {
        p = (uint8_t *)(uintptr_t)disk_cache_mem;
        *bsz = x86_disk_cache_bytes < SS_BIG ? x86_disk_cache_bytes & ~4095u : SS_BIG;
    }
    return p;
}

X86_UC_TEXT(ss_return) static void ss_return(const gw_firmware_abi_t *abi,
                                             uint8_t *p, bool heap)
{
    if (heap)
        abi->free(p);
}

/* What stdio still buffers goes first, so the stream is empty and
   sd_fwrite() can hand each page to the card as one command. A page, not the
   whole piece: 4 KB writes are the size proven on the console (5,600 read
   back intact, 2026-12-17); a savestate written or loaded in 32 KB writes
   broke Doom after the load there (2026-12-18), while reads of 32 KB are
   the size every .dsk read has used since v0.1.0. */
X86_UC_TEXT(ss_wr) static bool ss_wr(FILE *f, const void *p, uint32_t n)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    const uint8_t *q = (const uint8_t *)p;
    if (f->_bf._base && f->_p != f->_bf._base && abi->fflush(f) != 0)
        return false;
    while (n) {
        uint32_t k = n > X86_PG_SIZE ? X86_PG_SIZE : n;
        if (sd_fwrite(q, k, f) != k)
            return false;
        q += k;
        n -= k;
    }
    return true;
}

/* `big` (bsz bytes, from the heap) or NULL: then stdio, 8 KB at a time. */
X86_UC_TEXT(ss_xfer) static bool ss_xfer(FILE *f, void *p, uint32_t n, int wr,
                                         uint8_t *big, uint32_t bsz)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint8_t *b = (uint8_t *)p;
    while (n) {
        uint32_t k = n < (big ? bsz : 8192u) ? n : (big ? bsz : 8192u);
        abi->wdog_refresh();
        if (big) {
            if (wr) {
                memcpy(big, b, k);
                if (!ss_wr(f, big, k))
                    return false;
            } else {
                if (sd_fread(big, k, f) != k)
                    return false;
                memcpy(b, big, k);
            }
        } else if ((wr ? abi->fwrite(b, 1, k, f) : abi->fread(b, 1, k, f)) != k)
            return false;
        b += k;
        n -= k;
    }
    return true;
}

/* What there is to say of a save or a load that did not go (ss_say): in Spanish,
   and in English for every other language of RETRO-GO's. 24 letters a line. */
enum { SS_NOT_SAVED = 1, SS_OTHER, SS_NO_ROOM, SS_HALF };
X86_UC_BSS(ss_why) static uint8_t ss_why;
X86_UC_BSS(x86_ss_said) volatile uint32_t x86_ss_said;
#define SS_PATH 256u                    /* RETRO-GO's own limit, 255 */
__attribute__((section(".text.__uc.ss_said"))) static const char ss_said[5][2][2][25] = {
    [SS_NOT_SAVED] = {{ "NO SE HA GUARDADO", "Tarjeta llena?" },
                      { "NOT SAVED", "Is the card full?" }},
    [SS_OTHER]     = {{ "NO SE ABRE LA PARTIDA", "Otra version o ajustes" },
                      { "THIS SAVE DOES NOT OPEN", "Other version or setup" }},
    [SS_NO_ROOM]   = {{ "NO SE ABRE LA PARTIDA", "Tarjeta llena?" },
                      { "THIS SAVE DOES NOT OPEN", "Is the card full?" }},
    [SS_HALF]      = {{ "LA TARJETA HA FALLADO", "Sal y entra otra vez" },
                      { "THE CARD FAILED", "Quit and start again" }},
};

/* Whose state it is. POWER's file is one for every title, /data/off.sav, and a save
   that does not finish leaves there the one before it. */
X86_UC_TEXT(ss_title) static uint32_t ss_title(void)
{
    uint32_t h = 2166136261u;                                   /* FNV-1a */
    for (const char *p = dsk_path; *p; p++)
        h = (h ^ (uint8_t)*p) * 16777619u;
    return h;
}

/* In RAM_EMU, not X86_UC_TEXT (2026-12-21): the FM renderers' registers-in-
   locals rewrite grew RAM_UC past the 4 KB step the video arena pays for, and
   RAM_EMU had ~2 KB before its next pager frame. Cold either way. */
__attribute__((noinline)) static bool ss_save_run(const char *path)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    ss_hdr_t h;
    uint8_t buf[2048];
    FILE *f;
    bool ok = false;

    if (!path || !core_ready || x86_nor_attached) {
        x86_ss_refused++;
        return false;
    }
    x86_pager_direct_drop_all();         /* no pointer into the flash in a state */
    /* Guest pages in the LENT panel buffer (vsync_lock 2/3, single_enter) live
       outside every region below: take the buffer back first, which writes
       them to the pagefile. The PAUSE/SET menu did this before every save;
       a save from anywhere else (x86_ss_request) left them out, and Doom's
       state then loaded into DOS/4GW faults in a new launch (console,
       2026-12-19: 2 of 2 such states). */
    single_leave(abi);
    x86_dos_ss_sync();                   /* the .dsk on the card is current */

    memset(&h, 0, sizeof h);
    memcpy(h.magic, SS_MAGIC, 8);
    h.version = SS_VERSION;
    h.hdr_bytes = sizeof h;
    h.sig_itcm = itcm_sum_entry;
    h.sig_code_end = (uint32_t)__CORE_DATA_START__;
    h.title = ss_title();
    ss_regions(h.reg);
    for (uint32_t s = 0; s < X86_PGF_RING_SLOTS; s++)
        if (x86_pgf_slot_live(s))
            h.pgf_slots++;
    h.xms_bytes = xms_high;
#ifdef X86_GW_STORE                     /* its card would take minutes: the copy stays in the flash */
    h.pgf_slots = h.xms_bytes = 0;
    memcpy((uint8_t *)X86_GW_STORE + (10u << 20), gw_store(0), 10u << 20);
#define x86_pgf_slot_live(s) 0
#endif
    void *hfs = x86_hostfs_ss_block(&h.hostfs_bytes, 0);

    uint32_t bsz;
    bool heap;
    uint8_t *big = ss_borrow(abi, &bsz, &heap);
    uint8_t *io = big ? big : buf;
    uint32_t iosz = big ? bsz : (uint32_t)sizeof buf;

    uint32_t tm = abi->HAL_GetTick(), tn;
    memset((void *)x86_ss_ms[0], 0, sizeof x86_ss_ms[0]);
#define SS_LAP(d, k) (tn = abi->HAL_GetTick(), x86_ss_ms[d][k] = tn - tm, tm = tn)
    /* The firmware has six files for everybody. The guest's three are let go (they
       open again by themselves): with a CD and both swap files there was none left. */
    x86_hostfs_wake();
    f = abi->fopen(path, "wb");
    if (!f) { x86_ss_errors++; ss_return(abi, big, heap); return false; }
    if (abi->fwrite(&h, 1, sizeof h, f) != sizeof h)
        goto out;
    for (unsigned i = 0; i < SS_NREG; i++)
        if (h.reg[i].len && !ss_xfer(f, (void *)h.reg[i].addr, h.reg[i].len, 1, big, bsz))
            goto out;
    SS_LAP(0, 0);
    if (big) {
        /* Records gathered in the heap buffer, several per command. */
        uint32_t used = 0;
        for (uint32_t s = 0; s < X86_PGF_RING_SLOTS; s++) {
            if (!x86_pgf_slot_live(s))
                continue;
            if (used + SS_REC > bsz) {
                if (!ss_wr(f, big, used))
                    goto out;
                used = 0;
            }
            memcpy(big + used, &s, 4);
            abi->wdog_refresh();
            if (ss_pgf_seek(s * X86_PG_SIZE) != 0
                || sd_fread(big + used + 4, X86_PG_SIZE, pgf_fp) != X86_PG_SIZE)
                goto out;
            used += SS_REC;
        }
        if (used && !ss_wr(f, big, used))
            goto out;
    } else {
        for (uint32_t s = 0; s < X86_PGF_RING_SLOTS; s++) {
            if (!x86_pgf_slot_live(s))
                continue;
            if (abi->fwrite(&s, 1, 4, f) != 4 || ss_pgf_seek(s * X86_PG_SIZE) != 0)
                goto out;
            for (uint32_t o = 0; o < X86_PG_SIZE; o += sizeof buf)
                if (abi->fread(buf, 1, sizeof buf, pgf_fp) != sizeof buf
                    || abi->fwrite(buf, 1, sizeof buf, f) != sizeof buf)
                    goto out;
        }
    }
    SS_LAP(0, 1);
    /* The XMS store in one sequential pass: with FF_USE_FASTSEEK 0 every
       seek walks the cluster chain from byte zero. */
    if (h.xms_bytes && ss_xms_seek0() != 0)
        goto out;
    for (uint32_t o = 0; o < h.xms_bytes; o += iosz) {
        uint32_t n = h.xms_bytes - o < iosz ? h.xms_bytes - o : iosz;
        uint32_t got = (uint32_t)sd_fread(io, n, xms_fp);
        if (got < n)
            memset(io + got, 0, n - got);       /* sparse: unwritten = 0s */
        abi->wdog_refresh();
        if (!ss_wr(f, io, n))
            goto out;
    }
    SS_LAP(0, 2);
    if (h.hostfs_bytes && !ss_xfer(f, hfs, h.hostfs_bytes, 1, NULL, 0))
        goto out;
    ok = true;
out:
    if (abi->fclose(f) != 0)             /* the last of it was still in memory */
        ok = false;
    SS_LAP(0, 3);
    if (!big) x86_ss_nobig++;
    ss_return(abi, big, heap);
    if (!ok) {
        abi->remove(path);              /* half a state is worth nothing, and takes the room */
        x86_ss_errors++;
    }
    return ok;
}

/* Is the file as long as its header says? One cut short (a full card, the power
   gone) would leave half a machine: PAST THIS POINT, below. */
X86_UC_TEXT(ss_whole) static bool ss_whole(FILE *f, const ss_hdr_t *h)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint32_t n = sizeof *h + h->pgf_slots * SS_REC + h->xms_bytes + h->hostfs_bytes;
    for (unsigned i = 0; i < SS_NREG; i++)
        n += h->reg[i].len;
    return abi->fseek(f, 0L, SEEK_END) == 0 && (uint32_t)abi->ftell(f) >= n
        && abi->fseek(f, (long)sizeof *h, SEEK_SET) == 0;
}

X86_UC_TEXT(ss_load_run) static bool ss_load_run(const char *path)
{
    if (x86_mod_xms)                    /* the module's code may be guest RAM */
        x86_xms_pause_clear();          /* a paused move is redone whole */
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    ss_hdr_t h;
    ss_region_t cur[SS_NREG];
    struct { void *p; uint32_t n; } keep[SS_KEEP_MAX];
    uint8_t kept[SS_KEEP_BYTES];
    uint8_t buf[2048];
    uint32_t nkeep, used = 0;
    FILE *f;

    if (!path || !core_ready || x86_nor_attached) {
        x86_ss_refused++;
        return false;
    }
    x86_pager_direct_drop_all();
    single_leave(abi);                   /* the image's fb_single is 0: so is the panel */
    x86_hostfs_wake();                   /* as in ss_save_run */
    f = abi->fopen(path, "rb");
    if (!f) { x86_ss_errors++; return false; }
    ss_regions(cur);
    if (abi->fread(&h, 1, sizeof h, f) != sizeof h
        || memcmp(h.magic, SS_MAGIC, 8) != 0 || h.version != SS_VERSION
        || h.hdr_bytes != sizeof h || h.sig_itcm != itcm_sum_entry
        || h.sig_code_end != (uint32_t)__CORE_DATA_START__
        || memcmp(h.reg, cur, sizeof cur) != 0 || !ss_whole(f, &h)) {
        /* Another build, another .cfg, half a file: nothing has been touched yet. */
        abi->fclose(f);
        x86_ss_refused++;
        ss_why = SS_OTHER;
        return false;
    }
    if (h.title != ss_title() && strstr(path, "/off.sav")) {
        abi->fclose(f);                 /* another title's: this one starts afresh */
        x86_ss_refused++;
        return false;
    }

    /* This session's values, onto the stack before the image lands. */
    nkeep = ss_keep_n;
    memcpy(keep, ss_keep_tab, sizeof keep);
    for (uint32_t i = 0; i < nkeep; i++) {
        if (used + keep[i].n > sizeof kept) { nkeep = i; break; }
        memcpy(kept + used, keep[i].p, keep[i].n);
        used += keep[i].n;
    }
    FILE *live_pgf = pgf_fp, *live_cd = cd_fp;
    FILE *live_xms = xms_fp;            /* the image's would be another session's */
    dsk_menu_t *live_menu = dsk_menu;
    uint32_t live_tick = tick_last_ms, live_rate = rate_window_ms;
    uint32_t live_adma = audio_dma_last, live_frames = audio_frames;
    int live_aseen = audio_dma_seen;
#if X86_FLASH_TIER
    /* The flash is this BOOT's: the image's blob pointers name what the cache
       held when it was saved -- another launch, maybe another title's bytes
       since -- and its next id may already be in the cache. Keep ours; which
       page each serves is proven again below, from the XMS bytes themselves. */
    const uint8_t *live_blob[FT_GENS];
    uint16_t live_id[FT_GENS], live_npg[FT_GENS], live_next = ft_next_id;
    uint32_t live_ftp = x86_ft_pages, live_gap = ft_gap_ms, live_look = ft_look_ms;
    uint8_t live_caps = ft_caps_n;
    memcpy(live_blob, ft_blob, sizeof live_blob);
    memcpy(live_id, ft_id, sizeof live_id);
    memcpy(live_npg, ft_npg, sizeof live_npg);
#endif

    /* PAST THIS POINT A SHORT READ LEAVES A HALF-LOADED MACHINE. The header
       matched, so the file is ours and whole unless the card failed. */
    bool ok = true;
    uint32_t tm = abi->HAL_GetTick(), tn, live_ms[4];
    memcpy(live_ms, (const void *)x86_ss_ms[0], sizeof live_ms);    /* the last save's */
    uint32_t bsz;
    bool heap;
    uint8_t *big = ss_borrow(abi, &bsz, &heap);     /* see ss_xfer */
    uint8_t *io = big ? big : buf;
    uint32_t iosz = big ? bsz : (uint32_t)sizeof buf;
    for (unsigned i = 0; i < SS_NREG && ok; i++)
        if (h.reg[i].len && !ss_xfer(f, (void *)h.reg[i].addr, h.reg[i].len, 0, big, bsz))
            ok = false;
    memcpy((void *)x86_ss_ms[0], live_ms, sizeof live_ms);  /* the image's, gone */
    memset((void *)x86_ss_ms[1], 0, sizeof x86_ss_ms[1]);
    SS_LAP(1, 0);

    pgf_fp = live_pgf; xms_fp = live_xms;
    cd_fp = live_cd;                    /* this session's handle on the image */
    cd_fpos = 0xFFFFFFFFu;
    if (x86_mod_cd)
        x86_cd_ss_loaded();             /* its sector cache is this session's too */
    dsk_menu = live_menu;
    /* The image's count names ITS session's list. A session that has not
       opened the disk menu yet has no list at all (dsk_menu NULL): with the
       image's count the OSK draws names out of address 0 and an insert copies
       a path there, over the interpreter (review, 2026-12-23). Empty, the menu
       shows nothing until it is opened again, which scans this session's. */
    if (!dsk_menu)
        dsk_menu_n = 0;
    tick_last_ms = live_tick; rate_window_ms = live_rate;
    audio_dma_last = live_adma; audio_frames = live_frames; audio_dma_seen = live_aseen;
#if X86_FLASH_TIER
    memcpy(ft_blob, live_blob, sizeof live_blob);
    memcpy(ft_id, live_id, sizeof live_id);
    memcpy(ft_npg, live_npg, sizeof live_npg);
    ft_next_id = live_next; x86_ft_pages = live_ftp;
    ft_gap_ms = live_gap; ft_look_ms = live_look; ft_caps_n = live_caps;
    memset(ft_valid, 0, sizeof(ft_valid));      /* nothing trusted until proven */
    memset(ft_hot, 0, sizeof(ft_hot));
    x86_ft_ss_pages = x86_ft_ss_proved = 0;
    ft_piece_pg = 0xFFFFFFFFu;
#endif
    used = 0;
    for (uint32_t i = 0; i < nkeep; i++) {
        memcpy(keep[i].p, kept + used, keep[i].n);
        used += keep[i].n;
    }

    if (big) {
        /* Several records per command, then each page to its slot. */
        for (uint32_t k = 0; k < h.pgf_slots && ok; ) {
            uint32_t m = h.pgf_slots - k < bsz / SS_REC ? h.pgf_slots - k : bsz / SS_REC;
            abi->wdog_refresh();
            if (sd_fread(big, m * SS_REC, f) != m * SS_REC) { ok = false; break; }
            for (uint32_t r = 0; r < m && ok; r++) {
                uint32_t s;
                memcpy(&s, big + r * SS_REC, 4);
                if (s >= X86_PGF_RING_SLOTS || ss_pgf_seek(s * X86_PG_SIZE) != 0
                    || !ss_wr(pgf_fp, big + r * SS_REC + 4, X86_PG_SIZE))
                    ok = false;
            }
            k += m;
        }
    } else {
        for (uint32_t k = 0; k < h.pgf_slots && ok; k++) {
            uint32_t s;
            if (abi->fread(&s, 1, 4, f) != 4 || s >= X86_PGF_RING_SLOTS
                || ss_pgf_seek(s * X86_PG_SIZE) != 0) { ok = false; break; }
            for (uint32_t o = 0; o < X86_PG_SIZE && ok; o += sizeof buf)
                if (abi->fread(buf, 1, sizeof buf, f) != sizeof buf
                    || abi->fwrite(buf, 1, sizeof buf, pgf_fp) != sizeof buf)
                    ok = false;
        }
    }
#ifdef X86_GW_STORE
    memcpy(gw_store(0), (const uint8_t *)X86_GW_STORE + (10u << 20), 10u << 20);
#endif
    SS_LAP(1, 1);
    if (ok && h.xms_bytes && ss_xms_seek0() != 0)
        ok = false;
    for (uint32_t o = 0; o < h.xms_bytes && ok; o += iosz) {
        uint32_t n = h.xms_bytes - o < iosz ? h.xms_bytes - o : iosz;
        abi->wdog_refresh();
        if (sd_fread(io, n, f) != n || !ss_wr(xms_fp, io, n))
            ok = false;
#if X86_FLASH_TIER
        if (ok && x86_ft_pages)         /* 32 KB pieces, or 2 KB without the heap */
            ft_prove_pieces(o, io, n);
#endif
    }
    SS_LAP(1, 2);
    if (ok && h.xms_bytes > xms_high)
        xms_high = h.xms_bytes;
    if (ok && h.hostfs_bytes) {
        uint32_t n;
        void *hfs = x86_hostfs_ss_block(&n, 1);
        if (!hfs || n != h.hostfs_bytes || !ss_xfer(f, hfs, n, 0, NULL, 0))
            ok = false;
    }
    abi->fclose(f);
    SS_LAP(1, 3);
#undef SS_LAP
    if (!big) x86_ss_nobig++;           /* after the image's value landed */
    ss_return(abi, big, heap);
    x86_hostfs_ss_loaded();             /* no restored handle owns a pool FILE */

    x86_io_ss_loaded();
    /* The card is the truth: what the image knew of its free room is old. */
    dsk_fs.free_clst = 0xFFFFFFFFu;
    /* What the panel and the LTDC hold is this session's too. */
    x86_video_refresh_palette();
    cga_clut_dirty = 1;
    tick_acc = 0;
    tick_irqs_owed = 0;
#if X86_JIT
    /* The modules came with the image, and it may hold more of them than this
       session did (the .cfg has changed since): their code was written as data. */
    x86_mod_sync_caches(__MOD_XMS_START__,
                        (uint32_t)(__MOD_ONCE_START__ - __MOD_XMS_START__));
#endif

    if (ok) x86_ss_loads++; else x86_ss_errors++, ss_why = SS_HALF;
    return ok;
}

/* RETRO-GO says nothing of a save or a load that did not go, and after "Save & Quit"
   there is no title left to tell: a box for two seconds, over whatever is up. */
X86_UC_TEXT(say_box) static void say_box(const char (*say)[25], unsigned tenths)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();

    abi->audio_clear_buffers();          /* or the DMA replays its last half all along */
    x86_osk_message(abi->lcd_get_active_buffer(), FRAME_W, say[0], say[1]);
    if (!fb_single)                      /* the other one is guest memory then */
        x86_osk_message(abi->lcd_get_inactive_buffer(), FRAME_W, say[0], say[1]);
    while (tenths--) {
        abi->wdog_refresh();
        abi->HAL_Delay(100);
    }
}
X86_UC_TEXT(ss_say) static void ss_say(void)
{
    const char *lang = gw_firmware_abi()->i18n_lang_code();

    say_box(ss_said[ss_why][lang[0] != 'e' || lang[1] != 's'], 20u);
    x86_ss_said++;
}

/*
 * THE SAME PICTURE FOR BOTH LISTS. The firmware writes a slot's picture as
 * 76,800 indices and 32 colours, and only the launcher, whose panel is RGB565,
 * can draw that: the list Reload opens inside the game drew nothing and stayed
 * black (the owner, 2026-12-26). 153,600 bytes of RGB565 are drawn by both. The
 * firmware writes after ss_save() has returned, so it is made over here: a frame
 * after the menu that saved, and at the start of a title for what is still the
 * old way -- "Save & Quit" never comes back here, and there are saves of before.
 *
 * ON THE STACK, a row's worth at a time. ss_borrow() is for a save and a load
 * only: they take the AHB block back from the pager first. Here the guest is
 * running and that block is 12 of its frames again, and the first version of
 * this (2a52529) wrote 6 KB of picture over them: Prince of Persia stood still
 * after every save (the owner, 2026-12-26).
 */
#define THUMB_LUT8 (FB_LUT8_BYTES + 64u)
X86_UC_BSS(ss_thumbs) static uint8_t ss_thumbs;         /* slots to look at, one bit each */
X86_UC_BSS(x86_thumbs_made) volatile uint32_t x86_thumbs_made;
X86_UC_BSS(x86_thumbs_ms) volatile uint32_t x86_thumbs_ms;      /* the last one */

X86_UC_TEXT(thumb_565) __attribute__((optimize("Os"))) static bool thumb_565(FILE *f, FILE *to)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint16_t lut[64], out[256];
    uint8_t b[256];

    if (abi->fseek(f, (long)FB_LUT8_BYTES, SEEK_SET) || abi->fread(lut, 1, 64, f) != 64u
        || abi->fseek(f, 0L, SEEK_SET))
        return false;
    for (unsigned i = 0; i < 32u; i++) {        /* the shades, as darken_rgb565() makes them */
        const uint32_t c = lut[i];
        lut[32u + i] = (uint16_t)((c >> 11) * 60u / 100u << 11 | (c >> 5 & 63u) * 60u / 100u << 5
                                  | (c & 31u) * 60u / 100u);
    }
    for (uint32_t left = FB_LUT8_BYTES; left; ) {
        const uint32_t k = left < sizeof b ? left : (uint32_t)sizeof b;
        abi->wdog_refresh();
        if (abi->fread(b, 1, k, f) != k)
            return false;
        for (uint32_t i = 0; i < k; i++)
            out[i] = b[i] < 64u ? lut[b[i]] : 0u;
        if (abi->fwrite(out, 1, 2u * k, to) != 2u * k)
            return false;
        left -= k;
    }
    return true;
}

X86_UC_TEXT(ss_thumbs_fix) __attribute__((optimize("Os"))) static void ss_thumbs_fix(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    char part[SS_PATH];

    for (unsigned i = 0; i < 4u; i++) {
        char *path;
        const uint32_t t = abi->HAL_GetTick();
        bool ok = false;
        FILE *f, *to;

        if (!(ss_thumbs >> i & 1u) || !(path = abi->odroid_system_get_path(ODROID_PATH_SCREENSHOT + (int)i, dsk_path)))
            continue;
        abi->wdog_refresh();
        if ((f = abi->fopen(path, "rb"))) {
            if (!abi->fseek(f, 0L, SEEK_END) && abi->ftell(f) == (long)THUMB_LUT8) {
                abi->audio_clear_buffers();
                snprintf(part, sizeof part, "%s~", path);
                if ((to = abi->fopen(part, "wb"))) {
                    ok = thumb_565(f, to);
                    ok = abi->fclose(to) == 0 && ok;
                }
            } else
                part[0] = 0;
            abi->fclose(f);
            /* No room on the card, or a file that does not read: the slot keeps the picture it had. */
            if (ok && hostio_rename(part, path) == 0) {
                x86_thumbs_made++;
                x86_thumbs_ms = abi->HAL_GetTick() - t;
            } else if (part[0])
                (void)hostio_remove(part);
        }
        abi->free(path);
    }
    ss_thumbs = 0;
}

/* The AHB block is the transfer buffer: the guest's pages leave it first and it
   is lent again at the end, wherever it is in this launch. The translator is off
   from end to end: its cache may be that block, the pages it watches are ordinary
   again in the image, and what it translated is of the memory before a load. */
X86_UC_TEXT(ss_save) static bool ss_save(const char *path)
{
#if X86_JIT
    jit_pause();
#endif
    bool ok = false;
    char part[SS_PATH];                  /* the slot keeps its save until this one is whole */
    snprintf(part, sizeof part, "%s~", path);
    if (x86_pager_flush_slot(3) == 0) {
        x86_pager_unlend_slot(3);
        ok = ss_save_run(part);
        if (ok && hostio_rename(part, path) != 0) {
            x86_ss_errors++;
            ok = false;
        }
        ahb_lend();
    } else {
        x86_ss_refused++;                /* a full card: the game goes on as it was */
    }
#if X86_JIT
    jit_start();
#endif
    if (ok) {
        const char *const e = strrchr(path, '-');       /* "NAME.dos-2.sav"; a Power off's has no picture */
        x86_ss_saves++;
        if (e && e[1] >= '0' && e[1] <= '3' && !strcmp(e + 2, ".sav"))
            ss_thumbs |= (uint8_t)(1u << (e[1] - '0'));
    } else {
        ss_why = SS_NOT_SAVED;
        ss_say();
    }
    return ok;
}
X86_UC_TEXT(ss_load) static bool ss_load(const char *path)
{
#if X86_JIT
    jit_pause();
#endif
    bool ok = false;
    ss_why = 0;                          /* no such file: a start with nothing to resume */
    if (x86_pager_flush_slot(3) == 0) {
        x86_pager_unlend_slot(3);
        ok = ss_load_run(path);
        ahb_lend();
    } else {
        x86_ss_refused++;                /* a full card: the game goes on as it was */
        ss_why = SS_NO_ROOM;
    }
#if X86_JIT
    jit_start();
#endif
    if (!ok && ss_why)
        ss_say();
    return ok;
}

/* Probe hook: a harness writes 1 (save) or 2 (load) and a path index; the
   frame loop runs it at the top of the next frame. */
X86_UC_BSS(x86_ss_request) volatile uint32_t x86_ss_request;
X86_UC_BSS(ss_test_load_at) static uint32_t ss_test_load_at;
__attribute__((section(".text.__uc.ss_test_path"))) static const char ss_test_path[] = "/roms/dos/dosat_ss_test.sav";

X86_UC_TEXT(ss_frame) static void ss_frame(void)
{
    if (ss_thumbs && frames_rendered > 0u)
        ss_thumbs_fix();                 /* before the load: the image has its own ss_thumbs */
    if (ss_boot_pending && frames_rendered > 0u) {
        ss_boot_pending = 0;
        (void)gw_firmware_abi()->odroid_system_emu_load_state(ss_boot_slot);
    }
    if (x86_ss_request) {
        uint32_t r = x86_ss_request;
        x86_ss_request = 0;
        if (r == 1u || r == 3u) (void)ss_save(ss_test_path);
        else if (r == 2u) (void)ss_load(ss_test_path);
        if (r == 3u)                    /* save, then load it 120 frames on */
            ss_test_load_at = frames_rendered + 120u;
    }
    if (ss_test_load_at && frames_rendered >= ss_test_load_at) {
        ss_test_load_at = 0;
        (void)ss_load(ss_test_path);
    }
}


/* ===========================================================================
 * POWER IN A GAME: THE CONSOLE SLEEPS, AND EVERY FILE IS CLOSED UNDER US.
 *
 * A short POWER press saves the state and puts the console in STOP mode; the
 * game resumes in place when it wakes. On the way down the firmware powers the
 * card off, and before that sdcard_deinit() -> file_table_close_all() closes
 * EVERY file in its table (gw_sdcard.c / syscalls.c, since 2026-10-02). Our
 * FILEs stay alive in newlib but point at closed slots: on waking every read,
 * write and seek through them fails with EBADF, and the next fopen() reuses a
 * slot, so a dead handle's write would land in SOMEONE ELSE's file. Nothing is
 * reopened by the firmware; that is the core's sleep_post_wakeup callback.
 *
 * The firmware calls, in this order (odroid_system.c, gw_sleep.c):
 *   sram_save          -> x86_sleep_flush: what newlib still buffers goes to the
 *                         card while the files are open. f_close() flushes
 *                         FatFs's buffer, not newlib's.
 *   sdcard_deinit, STOP, wake, sdcard_init
 *   sleep_post_wakeup  -> x86_sleep_wake: let every dead FILE go (fclose frees
 *                         it; the close itself answers EBADF and touches no
 *                         slot) and forget it. It runs before anything else
 *                         can fopen, so no slot is reused under a dead handle.
 * Every handle but the CD's is opened on first use (pgf_file, xms_file,
 * the folder's pool), and every caller seeks before it
 * reads or writes, so NULL is all they need. The CD image is opened when it is
 * mounted, so it is opened again here.
 *
 * sram_save also runs when the firmware leaves the core for the menu; a flush
 * there is harmless. Not covered: a FindFirst/FindNext search open across the
 * sleep -- the remount makes FatFs refuse its DIR, so the guest's next
 * FindNext says "no more files".
 * ======================================================================== */
volatile uint32_t x86_sleep_flushes, x86_sleep_wakes, x86_sleep_dropped;

static void x86_sleep_flush(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    if (pgf_fp) abi->fflush(pgf_fp);
    if (xms_fp) abi->fflush(xms_fp);
    x86_hostfs_sleep_flush();
    x86_sleep_flushes++;
}

/* The firmware wakes at its own menu's clock: put the title's back, and with it
   what SystemClock_Config() undoes (overclock_start). */
X86_UC_TEXT(overclock_wake) static void overclock_wake(const gw_firmware_abi_t *abi)
{
    if (!x86_overclock)
        return;
    abi->audio_stop_playing();          /* the firmware's own order around a sleep */
    abi->SystemClock_Config(x86_overclock);
    if (x86_vsync_lock)
        abi->lcd_set_refresh_rate((uint32_t)x86_settings_get(X86_SET_VGA_HZ));
    abi->odroid_audio_init(SAMPLE_RATE);
    abi->audio_start_playing_full_length(abi->audio_get_buffer_full_length());
}

static void x86_sleep_wake(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    FILE **held[] = { &pgf_fp, &xms_fp, &cd_fp };
    int had_cd = cd_fp != NULL;
    for (unsigned i = 0; i < sizeof(held) / sizeof(held[0]); i++)
        if (*held[i]) {
            abi->fclose(*held[i]);
            *held[i] = NULL;
            x86_sleep_dropped++;
        }
    x86_hostfs_wake();
    if (had_cd && x86_mod_cd)
        cd_reopen();
    overclock_wake(abi);
    if (x86_flash_fast)
        x86_flash_fast = flash_stock() ? flash_clock(x86_flash_fast) : 0;
    x86_sleep_wakes++;
}

/*
 * THE PICTURE BESIDE A SAVE (`<title>-<slot>.raw`). The firmware writes the one
 * we hand it and then 32 COLOURS, all its format has room for; the launcher
 * draws an index under 32 with its colour, one under 64 with that colour at
 * 60 %, and anything above BLACK. Of Doom's 256 that left blues and holes (the
 * owner, 2026-12-25). So a 256-colour picture is drawn again in 32 colours and
 * their shades: picked by error times area, then moved to the middle of what
 * each one stands for. The table goes back to the panel with the next picture
 * (cga_clut_dirty), before any swap.
 */
X86_UC_TEXT(thumb_err) static uint32_t thumb_err(uint32_t a, uint32_t b)
{
    const int dr = (int)(a >> 16 & 255u) - (int)(b >> 16 & 255u);
    const int dg = (int)(a >> 8 & 255u) - (int)(b >> 8 & 255u);
    const int db = (int)(a & 255u) - (int)(b & 255u);
    return (uint32_t)(3 * dr * dr + 6 * dg * dg + db * db);
}
static inline uint32_t thumb_dark(uint32_t c)
{
    return ((c >> 16 & 255u) * 60u / 100u) << 16 | ((c >> 8 & 255u) * 60u / 100u) << 8
         | (c & 255u) * 60u / 100u;
}
X86_UC_TEXT(ss_picture) __attribute__((optimize("Os"))) static void *ss_picture(void)
{
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    uint8_t *fb = (uint8_t *)abi->lcd_get_active_buffer();
    const uint32_t *pal;
    uint32_t area[256], pick[64], sum[32][4];   /* pick: 32 colours, then their shades */
    uint8_t to[256];

    if (!fb || fb_single)
        return NULL;                        /* the firmware takes what the panel shows */
    abi->lcd_sleep_while_swap_pending();
    x86_video_render(fb, FRAME_W);
    dma2d_sync();
    if (!(pal = x86_video_clut256()))
        return fb;                          /* its 32 colours are all there are */
    memset(area, 0, sizeof area);
    for (uint32_t i = 0; i < FB_LUT8_BYTES; i++)
        area[fb[i]]++;
    abi->wdog_refresh();
    memset(pick, 0, sizeof pick);
    for (unsigned n = 0; n < 32u + 4u; n++) {   /* 32 picks, 3 rounds of moving them, a last look */
        const unsigned have = n < 32u ? n : 32u;
        uint32_t worst = 0, at = 0;
        memset(sum, 0, sizeof sum);
        for (unsigned c = 0; c < 256u; c++) {
            uint32_t least = thumb_err(pal[c], 0) + 1u;
            if (!area[c])
                continue;
            to[c] = 0;
            for (unsigned k = 0; k < 64u; k++) {
                const uint32_t e = (k & 31u) < have ? thumb_err(pal[c], pick[k]) : 0xFFFFFFFFu;
                if (e < least)
                    least = e, to[c] = (uint8_t)k;
            }
            /* >> 6: 76,800 pixels times an error of 650,250 needs 36 bits */
            if ((least >> 6) * (area[c] + 32u) >= worst)
                worst = (least >> 6) * (area[c] + 32u), at = c;
            if (have) {
                uint32_t *const m = sum[to[c] & 31u];
                const uint32_t up = to[c] < 32u ? 60u : 100u;   /* a shade stands for a lighter one */
                m[0] += (pal[c] >> 16 & 255u) * up / 60u * area[c];
                m[1] += (pal[c] >> 8 & 255u) * up / 60u * area[c];
                m[2] += (pal[c] & 255u) * up / 60u * area[c];
                m[3] += area[c];
            }
        }
        if (n < 32u)
            pick[n] = pal[at];
        else if (n < 35u)
            for (unsigned k = 0; k < 32u; k++)
                if (sum[k][3]) {
                    const uint32_t a = sum[k][3], h = a / 2u;
                    const uint32_t red = (sum[k][0] + h) / a, grn = (sum[k][1] + h) / a, blu = (sum[k][2] + h) / a;
                    pick[k] = (red > 255u ? 255u : red) << 16 | (grn > 255u ? 255u : grn) << 8 | (blu > 255u ? 255u : blu);
                }
        for (unsigned k = 0; k < 32u; k++)
            pick[32u + k] = thumb_dark(pick[k]);
    }
    for (uint32_t i = 0; i < FB_LUT8_BYTES; i++)
        fb[i] = to[fb[i]];
    abi->lcd_set_clut(pick, 32);
    cga_clut_dirty = 1;
    clut256_pushed = (const uint32_t *)1;
    return fb;
}

/* Once, from app_main: the callbacks, the per-module keep lists, and a state
   to load after the first frame when the launcher asked to resume. */
/* Once, from app_init_once(): the ONCE section (2026-12-03, room for slow_paint_skip). */
X86_ONCE_TEXT static void ss_init(uint8_t load_state, int8_t save_slot)
{
    /* RAM_UC .bss is NOLOAD and nothing promises it is zeroed. */
    ss_keep_n = 0;
    ss_boot_pending = 0;
    ss_test_load_at = 0;
    x86_ss_request = 0;
    x86_ss_saves = x86_ss_loads = x86_ss_refused = x86_ss_errors = x86_ss_said = 0;
    ss_thumbs = 15;                      /* the four slots, once */
    x86_thumbs_made = x86_thumbs_ms = 0;
    odroid_system_emu_init(ss_load, ss_save, ss_picture, NULL,
                           x86_sleep_wake, x86_sleep_flush, NULL);
    x86_io_ss_keep();
    x86_ss_keep((void *)&x86_disk_cache_bytes, sizeof x86_disk_cache_bytes);
    x86_hostfs_ss_keep();
    /* WHAT THE FIRMWARE HANDED OUT AT THIS BOOT, NOT THE SAVED MACHINE'S
       (gwemu, 2026-12-23). The AHB heap is laid out by the firmware, and the
       layout moves: fw-nuevo put every AHB block 40 bytes higher than the
       console's firmware, and the console's firmware alone puts them ~2.2 KB
       lower when a game is resumed straight after a Power off than when it
       was opened from the launcher. The region table cannot see the AHB, so
       such a state was ACCEPTED with the image's pointers: CGA drew through
       an expansion table that was not there (Alley Cat striped after a load
       across firmwares, black after Power off -> power on), and the save
       buffer borrowed from the sector cache pointed 40 bytes outside its
       block. _impure_ptr is the firmware's reent (gw_core_bridge.c): the
       same address in both firmwares today, kept so a third need not be. */
    {
        extern struct _reent *_impure_ptr;
        x86_ss_keep((void *)&disk_cache_mem, sizeof disk_cache_mem);
        x86_ss_keep((void *)&disk_cache_got, sizeof disk_cache_got);
#if X86_FLASH_TIER
        x86_ss_keep(&ft_index, sizeof ft_index);
#endif
        x86_ss_keep(&x86_cga_expand, sizeof x86_cga_expand);
        x86_ss_keep(&_impure_ptr, sizeof _impure_ptr);
        /* The clock this session runs at: a slot saved at another would have
           the pager hold the guest's time by the wrong microsecond. */
        x86_ss_keep(&x86_overclock, sizeof x86_overclock);
        x86_ss_keep(&x86_flash_fast, sizeof x86_flash_fast);
        x86_ss_keep((void *)&x86_disk_cycles_per_us, sizeof x86_disk_cycles_per_us);
    }
    if (load_state) {
        ss_boot_slot = save_slot;
        ss_boot_pending = 1;
    }
}

/* Between the pieces of an XMS move (x86_xms_set_yield): refill the audio
   half the DMA has finished, if it has. A no-op when it has not, which is
   most calls -- one counter read. */
static void audio_pump(const gw_firmware_abi_t *abi, int frame_end);
static void xms_audio_yield(void)
{
    xms_audio_yields++;
    audio_pump(gw_firmware_abi(), 0);
}

/* Between the pieces of an XMS move (x86_xms_set_pause): stop the move so the
   guest takes its timer interrupt, if this frame still owes it one or a whole
   frame has gone by. Only for a title whose clocks run through card waits
   ([dos] hold_clock = false): with the clocks held there is no tick to give,
   and the move runs whole as before. x86_xms.c, "A MOVE THAT LETS THE MUSIC
   PLAY". */
static int xms_pause_due(void)
{
    if (x86_clock_hold_all != 2u)
        return 0;
    return tick_irqs_owed
        || gw_firmware_abi()->HAL_GetTick() - frame_t0_ms >= 16u;
}

#if X86_ZONES
/* The audio zone split by source, in cycles since boot: speaker, FM
   (x86_opl_render_mix), high-pass, Sound Blaster. Read two samples apart
   against DWT_CYCCNT; zones say how big `audio` is, this says what it is. */
volatile uint32_t x86_audio_cyc[4];
#define AUD_T(i, stmt) do { uint32_t t0_ = DWT_CYCCNT; stmt; \
                            x86_audio_cyc[i] += DWT_CYCCNT - t0_; } while (0)
#else
#define AUD_T(i, stmt) do { stmt; } while (0)
#endif
static void audio_pump(const gw_firmware_abi_t *abi, int frame_end)
{
    if (abi->dma_counter_ptr) {
        uint32_t now = *(volatile uint32_t *)abi->dma_counter_ptr;
        uint32_t d = now - audio_dma_last;
        if (audio_dma_seen && d == 0u) {        /* this half is written */
            if (x86_mod_sb && audio_frames)     /* ...and a card goes on (x86_sb_tick) */
                x86_sb_tick((DWT_CYCCNT - audio_half_cyc) / (x86_disk_cycles_per_us * 1000u / (SAMPLE_RATE / 1000u)),
                            audio_frames, SAMPLE_RATE);
            return;
        }
        audio_half_cyc = DWT_CYCCNT;
        if (audio_dma_seen && d > 1u && d < 64u) /* a pause is not a miss */
            x86_audio_blocks_missed += d - 1u;
        audio_dma_last = now;
        audio_dma_seen = 1;
    } else if (!frame_end) {
        return;
    }
    int16_t *abuf = abi->audio_get_active_buffer();
    if (abuf && audio_frames) {
        /*
         * THE OUTPUT LEVEL (2026-10-26). The firmware's volume is 0..255
         * (volume_tbl, porting/common.c), and `>> 10` made the top of the
         * dial a QUARTER of full scale: a full-scale Sound Blaster sample
         * peaked at ~8,000 and a nine-voice FM chord at ~2,000, against cores
         * like gw that reach full scale -- "AdLib and Sound Blaster are quiet
         * at full volume" on the device. `amp` is now full scale at the top
         * of the dial and feeds the two CARDS; the PC speaker, a full-swing
         * square wave and far louder per unit than either, gets half of it --
         * twice what it had, but still under the cards. Everything clamps in
         * the mix, as before.
         */
        int16_t amp = (int16_t)(((int32_t)abi->common_emu_sound_get_volume()
                                 * INT16_MAX) >> 8);
        int16_t amp_spk = (int16_t)(amp >> 1);
#if X86_AUDIO_TONE
        /* THE PARTITION TEST. Every emulated source is bypassed: a 440 Hz
           square at the launcher's own volume, written straight into the
           half-buffer the SAI DMA is reading. Nothing downstream of here
           is ours, so this separates "the guest never played anything"
           from "nothing we write is ever heard". */
        {
            static uint32_t phase;              /* 16.16, survives frames */
            uint32_t step = (uint32_t)(((uint64_t)440u << 16) / SAMPLE_RATE);
            for (unsigned i = 0; i < audio_frames; i++) {
                abuf[i] = (phase & 0x8000u) ? amp : (int16_t)-amp;
                phase = (phase + step) & 0xFFFFu;
            }
        }
#else
        AUD_T(0, x86_speaker_render(abuf, audio_frames, SAMPLE_RATE, amp_spk));
        /* THE SOUND BLASTER IS MIXED ON TOP, AND THIS CALL IS ALSO WHAT
           ADVANCES THE DMA TRANSFER -- there is no per-instruction engine
           anywhere (x86_io.c's engine block says why). It pulls exactly the
           guest bytes this frame's samples needed, so the transfer runs at
           the sample clock, which is what the hardware does. A card at half
           amplitude against the speaker keeps a beep audible under music
           rather than being swamped by it.

           THE >> 1 THAT WAS HERE IS GONE, and the reason it was here is
           the reason it had to go: it ducked the card under the music, and
           at the time THERE WAS NO MUSIC. There is now -- x86_opl.c --
           so the collision it guarded against is real again; it is still
           not reinstated, because the measurement that removed it stands
           (silicon, PRINCE OF PERSIA: x86_audio_peak_max 495 -> 991 for
           the same 18 transfers) and the FM gain below was chosen against
           THIS card level rather than against the ducked one. The mix
           clamps either way. It is called below, AFTER the high-pass. */
#endif
        /* AND THE FM SYNTHESISER ON TOP OF BOTH, on the same clock and for
           the same reason: a title can play a digitised effect over its
           AdLib music and the three must SUM, not replace one another.
           It early-outs to nothing when no voice is sounding, so a title
           with no music pays one load and a test. Placed BEFORE the peak
           scan below on purpose -- x86_audio_peak_max is meant to answer
           "did anything reach the DMA", and FM is now one of the things
           that can. */
#if X86_OPL_FM
#if X86_OPL_BENCH
        /* MEASUREMENT ONLY. The cost of the synthesis in the REAL core --
           its code in RAM_EMU, the caches on, the frame loop around it --
           which is the only environment whose cycle count describes what
           the owner will feel. x86_opl_bench_all_on() holds all nine
           channels sounding so this is the chip's worst case. */
        {
            uint32_t t0 = DWT_CYCCNT;
            x86_opl_render_mix(abuf, audio_frames, SAMPLE_RATE, amp);
            x86_opl_frame_cycles = DWT_CYCCNT - t0;
        }
#else
        AUD_T(1, x86_opl_render_mix(abuf, audio_frames, SAMPLE_RATE, amp));
#endif
#endif
        /* WHAT WE ACTUALLY SUBMITTED, on every tier and every build. One
           pass over the buffer we just wrote: how many frames were handed
           to the DMA, and the loudest sample in the newest of them. A peak
           of 0 with submits climbing says the chain runs and the sources
           are silent; submits stuck at 0 says the frame loop never reaches
           the audio phase at all. Neither is inferable from the SB
           counters, and the difference is the whole question. */
        const int lowcut = x86_settings_get(X86_SET_LOWCUT) != 0;
        if (!lowcut)
            AUD_T(2, x86_audio_highpass(abuf, audio_frames));
#if !X86_AUDIO_TONE
        /* The card goes in AFTER the high-pass: the filter is for the FM
           music's sub-bass, and speech kept its body without it -- the owner
           heard the MI2 talkie voices better in a build that had no filter
           (2026-11-04). `[sblaster] lowcut` puts it before, for a title whose
           music is digitised. */
        x86_sb_soft = (uint8_t)x86_settings_get(X86_SET_HISS);
        if (x86_mod_sb)
            AUD_T(3, x86_sb_render_mix(abuf, audio_frames, SAMPLE_RATE, amp));
#endif
        if (lowcut)
            AUD_T(2, x86_audio_highpass(abuf, audio_frames));
        x86_audio_submits++;
        int32_t pk = 0;
        for (unsigned i = 0; i < audio_frames; i++) {
            int32_t s = abuf[i];
            if (s < 0) s = -s;
            if (s > pk) pk = s;
        }
        x86_audio_peak_last = (uint32_t)pk;
        if ((uint32_t)pk > x86_audio_peak_max)
            x86_audio_peak_max = (uint32_t)pk;
        x86_audio_volume = (uint32_t)abi->common_emu_sound_get_volume();
    }
}

static void emulator_loop(const gw_firmware_abi_t *abi)
{
    /* Give the I/O layer the clock that timestamps speaker events BEFORE the
       guest runs -- without one every beep collapses onto the start of its
       buffer (the old point-sampled behaviour).
       IT IS THE GUEST'S CLOCK (PIT ticks, 1.193182 MHz, x86_pit_ticks), NOT
       HAL_GetTick. The guest runs a frame's instructions in one burst and then
       waits for the panel; under a CPU profile that burst is a few ms of a
       16.7 ms frame. Stamped in host ms, every note of the frame landed in the
       first few ms of the buffer and the last one droned on for the rest:
       Alley Cat's tunes came out chopped into per-frame chirps at 286 and XT
       speed (owner's videos, 2026-10-17). In guest time a note lasts what the
       guest timed it to last, whatever the burst looked like on the host. */
    x86_io_time_ms = x86_pit_ticks;
    x86_io_alloc = io_alloc_ahb;

    cpu_profile_init();

    guest_reset();
    guest_halted = 0;
    hlt_wait = 0;
#if X86_JIT
    jit_start();
#endif
    tick_last_ms = abi->HAL_GetTick();
    tick_acc = 0;
    bda_acc = 0;
    tick_irqs_owed = 0;
    x86_io.spk_window_ms = x86_pit_ticks();
    rate_window_ms = tick_last_ms;
    rate_window_insns = guest_insns_total;
    rate_window_frames = frames_rendered;

    abi->odroid_audio_init(SAMPLE_RATE);
    /* START sets the half-buffer length; GET_LENGTH only reports whatever it
       was last set to (1077 by default), so asking first and starting with the
       answer is how the mismatch above stayed invisible. Start with the length
       we want, then read it back so the number we render is the firmware's. */
    abi->audio_start_playing(SPEAKER_FRAMES);
    audio_frames = (uint32_t)abi->audio_get_buffer_length();
    if (audio_frames > SPEAKER_FRAMES)
        audio_frames = SPEAKER_FRAMES;

    /*
     * =======================================================================
     * WHO PACES THE DISPLAY -- one answer, deliberately.
     * =======================================================================
     *
     * CLOCK 1 (the panel's swap signal, at the bottom of this loop) OWNS
     * display pacing. It is the hardware's own period, it is what the learned
     * panel_ms_min is measured from, and it is what sizes the unthrottled
     * slice. Nothing here replaces it.
     *
     * The firmware's common_emu_frame_loop() is a full pacer too -- it decides
     * draw/skip from its own frame_time_10us integrator. Running both would be
     * exactly the two-driver bug that wrecked the BIOS tick. So it DEFERS:
     *
     *   - we call it once per iteration for its BOOKKEEPING half, which is the
     *     only reason the overlay's fps and busy% readouts exist at all
     *     (odroid_system_tick(!draw_frame, 0, cpumon_stats.busy_ms)). Never
     *     calling it is why they read 0.0 (0.0) fps and busy 0.0%.
     *   - we IGNORE its draw_frame verdict; we always draw, and the panel wait
     *     is what regulates us.
     *   - we feed it the MEASURED display period, so its integrator agrees
     *     with the pacer that is actually running and it does not report
     *     phantom skipped frames into the fps the user reads.
     *
     * busy%: cpumon_stats.busy_ms must accumulate BETWEEN frame_loop calls
     * (frame_loop cpumon_reset()s immediately after reading it). cpumon_sleep()
     * is the idle marker -- it closes the busy interval, WFIs, and opens a
     * sleep interval -- so it goes in the panel wait, the only place this loop
     * is genuinely idle. Calling neither leaves busy_ms 0 forever.
     */
    abi->common_emu_frame_loop_reset();

    while (1) {
        /* ZONES: open the frame. The root zone IS the unaccounted residual --
           see x86_zones.h. Everything from here to X86_ZONE_FRAME_END() that
           is not inside a named zone lands there, on purpose. */
        X86_ZONE_FRAME_BEGIN();
        /* VPROF: the DENOMINATOR. Every share this instrument reports is a
           share of MEASURED frame cycles, not of an assumed core clock -- the
           device is overclocked to a level the core is not told. Honouring the
           host's reset here, at the boundary, is what keeps a window from
           opening across a half-open bracket. */
        x86_vprof_frame_boundary();
        X86_VPROF_BEGIN(fr);

        /* Feed the observer the period we are ACTUALLY running at, smoothed.
           NOT panel_ms_min: that is the shortest iteration ever completed, and
           handing the firmware a period shorter than the real one makes its
           integrator saturate and mark three frames in four as skipped -- which
           we then render anyway, so the overlay's skipped-fps figure was pure
           fiction (measured: 768 "skipped" of 1032 drawn). */
        common_emu_state.frame_time_10us = (int16_t)(frame_10us_avg / 8u);
        /* Bookkeeping only -- see above. The verdict is deliberately unused. */
        FRAME_PHASE(X86_PHASE_FWLOOP);
        X86_ZONE_ENTER(X86_ZONE_FWLOOP);            /* ZONES */
        (void)abi->common_emu_frame_loop();
        X86_ZONE_EXIT();                            /* ZONES */

        /* The host can still ask for the CPU benchmark: it is how tiers 2 and
         * 3 stay comparable with tier 1, and it must not disappear just
         * because there is now a frame loop around it. It reprograms guest
         * state, so put the guest back afterwards. */
        if (run_benchmark_flag && core_ready) {
            run_benchmark();
            itcm_sum_post_bench = itcm_sum();
            itcm_byte_120_post = itcm_byte_120();
            run_benchmark_flag = 0;
            guest_reset();
            /* The benchmark is seconds of wall clock the guest did not live
               through. Re-base rather than let it read as owed ticks. */
            tick_last_ms = abi->HAL_GetTick();
            tick_acc = 0;
            bda_acc = 0;
            tick_irqs_owed = 0;
        }

        if (guest_again) {
            guest_restart();
            tick_last_ms = abi->HAL_GetTick();
            tick_acc = 0;
            bda_acc = 0;
            tick_irqs_owed = 0;
        }

        ss_frame();
        uint32_t frame_start_ms = abi->HAL_GetTick();
        frame_t0_ms = frame_start_ms;

        FRAME_PHASE(X86_PHASE_INPUT);
        X86_ZONE_ENTER(X86_ZONE_INPUT);             /* ZONES */
        poll_input(abi);
        x86_mouse_events();
        arena_loan_tick();
        /* A display start whose high byte came alone last frame (CRTC 0x0C
           with no 0x0D) is complete now: present it. */
        x86_vga_planar_start_flush();
        X86_ZONE_EXIT();                            /* ZONES */
        X86_ZONE_ENTER(X86_ZONE_PACE);              /* ZONES */

        /*
         * CLOCKS 2 AND 3, both off the same reading of the host millisecond
         * counter: the 18.2065 Hz PIT/BIOS tick, and the guest's instruction
         * budget. See the three-clock block near the top of this file.
         *
         * The BDA count is advanced HERE rather than inside the INT 08h
         * service, because a game that hooks INT 08h (most do) replaces our
         * stub and the count would stop dead. IRQ 0 is raised alongside it so
         * a hooked handler still runs, and the instruction boundary is pulled
         * in so it lands now instead of at the end of the slice.
         */
        uint32_t slice;
        uint32_t plan_ms = 16u;          /* the frame time the plan covers... */
        uint32_t plan_div = 65536u;      /* ...and the divisor it assumed     */
        {
            uint32_t now = abi->HAL_GetTick();
            uint32_t dt  = now - tick_last_ms;      /* wraps correctly */
            tick_last_ms = now;
            guest_uptime_ms += dt;
#if X86_FLASH_TIER
            ft_poll(dt);
#endif

            uint32_t stalled_ms = 0;
            if (dt > TICK_STALL_MS) {
                stalled_ms = dt - TICK_STALL_MS;
                dt = TICK_STALL_MS;   /* keeps dt * TICK_NUM inside 32 bits */
            }

            /* THE GUEST'S CLOCK DOES NOT OUTRUN THE GUEST. Time the last slice
               spent blocked on the card (pager, XMS file) beyond its own CPU
               time is time the guest did not live: handing it over as ticks
               makes the title see one enormous step. Dark Forces integrates
               gravity over that step -- the first frames of a mission page
               half the level in, the player "fell" for a second in one frame
               and died on the spot, shield untouched (console, 2026-12-03:
               health 000 with the wall clock, 100 with it slowed). So when
               the card took MORE than the slice's CPU time, twice the excess
               is kept off the tick clocks, up to all of the card time: a slice
               that is two thirds card or more runs its clocks on what is left,
               one that is half card or less is untouched, and so is a
               throttled or idle guest. Held time is counted
               (x86_clock_held_ms). Not the whole story: some entries still
               arrive at health 071-073. */
            uint32_t tdt = dt, tstall = stalled_ms;
            {
                uint32_t io_ms = guest_io_us / 1000u;
                uint32_t cpu_ms = guest_cpu_us() / 1000u;
                uint32_t cut = x86_clock_hold_all == 2u ? 0u      /* [dos] hold_clock = false */
                             : x86_clock_hold_all ? io_ms
                             : io_ms > cpu_ms ? 2u * (io_ms - cpu_ms) : 0u;
                if (cut > io_ms)
                    cut = io_ms;
                if (cut > tdt + tstall)
                    cut = tdt + tstall;
                x86_clock_held_ms += cut;
                if (cut > tstall) { tdt -= cut - tstall; tstall = 0; }
                else              tstall -= cut;
            }

            /* --- clock 3: how many instructions this iteration may run. */
            uint32_t kips = guest_kips;
            if (kips > 100000u)
                kips = 100000u;                /* keeps dt*kips in 32 bits */
            /* The PIT counters convert instructions into 1.193182 MHz
               ticks at exactly this rate, so the machine's clock and the
               speed it claims to run at are one number. Unthrottled there is
               no claimed speed: the fine clock keeps the 5,500 k nominal and a
               second, REAL-TIME clock runs at the rate measured over the last
               frame -- x86_io.c says which reads use which. */
            {
                static uint32_t pit_insns_last;
                /* EXECUTED, not budgeted: guest_insns_total adds the slice
                   budget, and a run cut short by a port 0x40 reload or an
                   IRQ never runs its tail -- Ironman, reloading in every
                   INT 08h, ran ~45% of its budget and a rate taken from the
                   budget ran its retrace at 43% of real time. */
                x86_pit_sync();
                uint32_t ran = x86_pit_insns - pit_insns_last;
                pit_insns_last = x86_pit_insns;
                x86_pit_kips = kips;
                x86_pit_rt_kips = kips ? kips : ran / (dt ? dt : 1u);
            }

            /*
             * How many instructions FIT in one display period, regulated from
             * measurement. This runs in both modes: unthrottled uses it as the
             * slice, paced uses it as a ceiling so an impossible target
             * degrades into a deficit instead of into a slideshow.
             *
             * It regulates on the time spent EXECUTING, not on the iteration
             * period: at 60 fps with idle to spare the iteration period equals
             * the display period whatever the slice is, so a controller
             * watching that has no gradient and hunts between its rails --
             * which it did, swinging the slice 20x frame to frame.
             *
             * The target is GUEST_EXEC_PCT of a display period, the remainder
             * being the render, the audio refill and the input poll.
             * panel_ms_min is the shortest iteration the hardware has ever let
             * us finish, i.e. the panel's own period -- learned, so an
             * overclocked or differently-timed display needs no constant here.
             *
             * IT WAS 75%, AND THAT WAS LEAVING A QUARTER OF THE MACHINE IDLE.
             * Measured on silicon: ~54% busy, 0 dropped frames, 60 fps, with
             * max_slice PINNED at the old 50,000 ceiling -- the controller's
             * "under target" arm firing every frame against a clamp it could
             * not pass. One iteration is one frame (the loop swaps
             * unconditionally and the swap paces to the panel), so throughput
             * was 50,000 x 60 = 3.0 M insn/s however fast the core really is.
             * That is also why 386SX 16 / 386DX 33 / Max scored alike: an
             * effective ~3000 cycles sits between the 2500 and 6000 rungs.
             *
             * The regulator is on TIME, not instruction count, which is what
             * makes raising this safe: it settles wherever GUEST_EXEC_PCT of a
             * frame actually lands, so a guest on a slow path (a planar store
             * storm, a REP through the fold) shrinks the slice by itself. The
             * instruction ceiling is the backstop for the pathological case
             * only -- see MAX_SLICE_CEIL.
             */
            {
                /*
                 * THE REFERENCE IS THE DISPLAY PERIOD, AND AN UNFLOORED
                 * panel_ms_min IS NOT IT. Measured on silicon during TOPBENCH:
                 * panel_ms_min read 6 ms and leaked up to 11 over 42 s, while
                 * guest_fps_achieved sat at 59 -- a real period of ~16.9 ms.
                 * It is a MINIMUM with
                 * a decay (`panel_ms_min++` every 512 frames), so it latches
                 * on the shortest iteration ever completed -- which happens
                 * during boot, in menus, and any frame the guest spent halted
                 * -- and then crawls back at 1 ms per ~8.5 s.
                 *
                 * The consequence was invisible because the controller was
                 * working perfectly: it drove guest_exec_ms to 10 ms against a
                 * 10 ms target and held it there. The target was simply 40%
                 * short, so the machine sat ~56% busy with zero dropped frames
                 * and the score crept upward as the leak raised the budget.
                 * That crawl is what looked "uncanny" from outside.
                 *
                 * DERIVING IT FROM guest_fps_achieved WAS TRIED AND IS WRONG.
                 * The measured rate is corrupted by the very overrun it would
                 * be used to correct: budget too big -> frames dropped -> fps
                 * falls -> the "period" reads longer -> budget grows again.
                 * Measured on silicon: fps 59 -> 43, guest_panel_ms_used
                 * pinned at its 20 ms clamp, exec 20 ms against a 16.9 ms
                 * frame. The clamp bounded the runaway; it did not stop it.
                 *
                 * panel_ms_min is the right source after all -- its ONLY fault
                 * was latching 6 ms during boot, when iterations really are
                 * short. A sane floor fixes that completely, and it does not
                 * feed back on anything we are regulating. Measured reading
                 * once the guest is running: 16 ms, which is the panel.
                 */
                uint32_t panel = panel_ms_min ? panel_ms_min : 16u;
                if (panel < PANEL_MS_MIN_SANE) panel = PANEL_MS_MIN_SANE;
                if (panel > PANEL_MS_MAX_SANE) panel = PANEL_MS_MAX_SANE;
                uint32_t target = panel * GUEST_EXEC_PCT;   /* x100 */
                guest_panel_ms_used = panel;
                if (last_slice_halted || paint_slice_cut) {
                    /* Idle is not headroom: leave max_slice alone. Nor is a
                       slice cut to end at the vblank (frame_vsync). */
                    paint_slice_cut = 0;
                    guest_grow_blocked++;
                } else if (guest_io_us > guest_cpu_us()) {
                    /* Mostly WAITING FOR THE CARD: this frame says nothing
                       about the CPU either way. Shrinking was the old bug (the
                       slice collapsed through WOLF3D's level load); growing
                       is the opposite one -- such a frame is usually cut by
                       the wall-clock escape before its slice is spent, so its
                       CPU time reads low whatever the slice is, and the slice
                       ran to MAX_SLICE_CEIL at tier 2 and would have to come
                       back down through overrun frames at the first frame of
                       gameplay. Leave it where the CPU last put it. */
                    guest_io_frames++;
                } else if (guest_exec_ms * 100u < target) {
                    max_slice += max_slice / 8u;
                    if (max_slice > MAX_SLICE_CEIL)
                        max_slice = MAX_SLICE_CEIL;
                } else if (guest_exec_ms * 100u > target) {
                    max_slice -= max_slice / 8u;
                    if (max_slice < MAX_SLICE_FLOOR)
                        max_slice = MAX_SLICE_FLOOR;
                }
                guest_max_slice = max_slice;
            }

            if (kips == 0u) {
                slice = max_slice;
                guest_insn_debt = 0;           /* no target, so nothing owed */
                /* And nothing CAN be owed, so the deficit is not merely
                   uninteresting here, it is undefined. Held at zero so the
                   readout means the same thing in both modes: in MAX the
                   number to read is guest_ips_achieved. */
                guest_insn_deficit = 0;
            } else {
                uint32_t debt = guest_insn_debt + dt * kips;
                uint32_t debt_max = kips * GUEST_DEBT_MAX_MS;
                if (debt > debt_max) {
                    /* Written off, and COUNTED. This is the emulated CPU
                       running slower than it was asked to, which is otherwise
                       completely invisible. */
                    guest_insn_deficit += debt - debt_max;
                    debt = debt_max;
                }
                slice = debt;
                uint32_t slice_max = kips * GUEST_SLICE_MAX_MS;
                if (slice > slice_max)
                    slice = slice_max;
                if (slice < kips)
                    slice = kips;              /* always make a millisecond's
                                                  worth of progress */
                guest_insn_debt = debt;

                /* vsync_lock: run to the end of the next retrace instead of
                   kips x whole ms. Aimed at a PHASE, not a count, so a slice
                   cut short (a PIT reload, an IRQ) is made up next frame
                   rather than drifting. Under half a frame away means this
                   iteration's retrace is already behind us: take the next.
                   Paced only -- at Max the real-time clock is the rate of the
                   frame before, so there is no phase to aim at. The debt is
                   cleared: the panel paces this mode, and a backlog paid out
                   would be a second guest frame in one panel frame. */
                if (x86_vsync_lock) {
                    uint32_t frame;
                    uint32_t ticks = x86_vga_ticks_to_frame_end(&frame);
                    if (ticks < frame / 2u)
                        ticks += frame;
                    /* pit_rt runs 1193 ticks per kips instructions; ticks <=
                       1.5 x 23,864 and kips <= 100,000 keep this in 32 bits. */
                    slice = (ticks * kips + 1192u) / 1193u;
                    guest_insn_debt = 0;
                    x86_vsync_lock_slices++;
                }
            }
            /* The ceiling is what actually FITS in a display period.
               GUEST_SLICE_MAX_MS bounds the slice in the EMULATED machine's
               milliseconds, and ask for a 100 MIPS CPU and 33 of those are
               3.3 M instructions -- a quarter of a second here, with no
               render, no input and no audio in it. */
            if (slice > max_slice)
                slice = max_slice;
            if (paint_defer_ms) {
                /* A paint is waiting for the vblank (frame_vsync): run that
                   long and no longer, at the rate the last slice made (the
                   slice that was given: max_slice, after a cut one, asked for
                   twice the time and overshot the vblank). */
                uint32_t s = guest_slice_now / (guest_exec_ms ? guest_exec_ms : 1u) * paint_defer_ms;
                if (s < MAX_SLICE_FLOOR) s = MAX_SLICE_FLOOR;
                if (slice > s) { slice = s; paint_slice_cut = 1; }
            }
            guest_slice_now = slice;

            /* --- clock 2: the BIOS tick, at the divisor the GUEST programmed.
             *
             * Channel 0 of the PIT is the system timer and the guest owns its
             * divisor. 65536 (18.2065 Hz) is the boot value and what every
             * guest that never touches port 0x40 keeps; a title that wants
             * finer time programs its own and drives everything it paces --
             * animation, movement, menu key-repeat -- off the resulting ISR.
             * Wolfenstein 3D writes 0x214B, i.e. 140 Hz, which is 7.7x the
             * boot rate: with the write dropped its whole sense of time ran at
             * 13% of real, which is what "rotating is slow and the menu is
             * sluggish" was. It is not a keyboard defect and not raw MIPS.
             *
             * The BDA 0x46C count stays on the 18.2065 Hz clock regardless --
             * it is DOS's time of day, and it must not accelerate because a
             * game reprogrammed the timer for itself. */
            uint32_t div = x86_pit0_divisor();
            guest_tick_divisor = div;
            plan_div = div;
            plan_ms = dt ? dt : 1u;

            bda_acc += tdt * TICK_NUM;
            uint32_t bda_owed = bda_acc / TICK_DEN_MS;
            bda_acc -= bda_owed * TICK_DEN_MS;
            bda_owed += (tstall * TICK_NUM) / TICK_DEN_MS;
            if (bda_owed > TICK_CATCHUP_MAX)
                bda_owed = TICK_CATCHUP_MAX;
            for (uint32_t i = 0; i < bda_owed; i++)
                x86_bios_tick();

            uint32_t den = div * 1000u;         /* <= 65,536,000: fits */
            /* After a mid-frame restart (below) the period started THERE:
               the part of the frame before it is not time towards a tick, and
               the ticks already planned after it are paid. */
            tick_acc += tdt * TICK_NUM;
            uint32_t owed = tick_acc / den;
            tick_acc -= owed * den;
            if (tick_phase_on) {          /* the phase plans this frame's ticks */
                owed = 0;
                tick_irqs_owed = 0;
                if (++tick_phase_quiet > 120u) {
                    tick_phase_quiet = 120u;
                    if (x86_pit_ch_mode[0] != 0u)       /* ONESHOT_RETRY */
                        tick_phase_on = 0;
                }
            }
            /* Time lost to a stall is still time: count it as dropped rather
               than pretending the target was never away. */
            owed += (tstall * TICK_NUM) / den;

            /* The arrears cap is a TIME, not a count: 4 ticks was ~220 ms at
               the boot divisor, and holding it at 4 while the guest asks for
               140 Hz would throw away three quarters of its clock. */
            uint32_t cap = (TICK_CATCHUP_MAX * 65536u) / div;
            if (cap < TICK_CATCHUP_MAX)
                cap = TICK_CATCHUP_MAX;
            if (cap > TICK_IRQ_MAX)
                cap = TICK_IRQ_MAX;
            /* What last frame could not place (the one-deep slot was held by
               the keyboard) is CARRIED, up to two ticks: a held button repeats
               its scancode all the time, and dropping every tick it collided
               with slowed Rick 2's music and movement by a quarter. Beyond two
               it is a stall, not a collision -- counted as dropped, so a long
               CLI does not come back as a burst. */
            /* ...AND TWO IS A TIME TOO, at a fast clock: a frame's worth of
               ticks (16 ms) where that is more. Another World mixes its music
               in a 4,992 Hz handler, 83 ticks a frame; the few a frame that
               found the last one still in service were thrown away at up to
               220 a second, and the music ran that much slow. 4 ms was tried
               first and still lost bursts of ~30 where the elevator scene's
               planar copies start -- no disk, no paging in that second -- which
               the owner heard; 16 loses none (console, 2026-11-21). */
            uint32_t carry = (TICK_CARRY_MS * 1193u) / div;
            if (carry < 2u)
                carry = 2u;
            if (tick_irqs_owed > carry) {
                guest_ticks_dropped += tick_irqs_owed - carry;
                tick_irqs_owed = carry;
            }
            owed += tick_irqs_owed;
            tick_irqs_owed = owed > cap ? cap : owed;
            guest_ticks_dropped += owed - tick_irqs_owed;
        }

        /*
         * Run guest instructions until the slice's PIT budget expires. Other
         * exits are real events: a memory fault or an unimplemented opcode
         * stops the guest rather than looping on the same instruction forever,
         * which would look exactly like a hang.
         */
        /*
         * ONE IRQ 0 PER FRAME IS A CEILING ON THE GUEST'S CLOCK, and at the
         * boot divisor it was invisible: 18.2 Hz against a 60 Hz panel never
         * needs two in a frame. A guest asking for 140 Hz needs two to eight,
         * and the hard_int_pending slot is one deep -- so the frame's budget is
         * cut into that many sub-slices and one interrupt is armed before each.
         * The guest exits at every sub-slice boundary, which costs a handful of
         * host cycles and nothing in the interpreter (delivery itself still
         * happens IN-GUEST, see .handle_pit_or_irq).
         */
        tick_frame_cold(slice, plan_div);
        uint32_t subs, sub_slice, sub_left, phase_tail = 0;
        if (tick_phase_on) {
            uint32_t per = tick_plan_rate(slice, plan_ms) * plan_div / 1193u;
            if (tick_cal_frames)
                tick_cal_frames--;
            /* A FLOOR ON THE TICK SPACING, in guest instructions. per is the
               frame's budget shared out by wall time, so a frame the host
               spent paging (or a host as slow as gwemu) packs a 140 Hz clock
               into a few thousand instructions -- a guest whose timer handler
               re-enables interrupts and runs services then NESTS in it. DMX
               under Doom nested four deep and the innermost returned without
               its EOI (gwemu, 2026-11-07). A machine that slow simply gets
               fewer ticks: the guest's clock runs slow, which is what a slow
               386 would have shown it anyway.
               PROTECTED MODE ONLY. A real-mode title's handler is direct and
               short, and the floor only cost it: Wolfenstein 3D's 700 Hz
               AdLib clock lost ticks whenever a frame went to disk, and its
               music hung notes at "Get Psyched!" (owner, 2026-11-08). The
               nesting needs an extender's reflection to make the handler
               long. */
            if (per < TICK_MIN_INSNS && (cpu_state_ptr->cr0 & 1u))
                per = TICK_MIN_INSNS;
            if (x86_pit_ch_mode[0] == 0u)
                per = 0x7FFFFFFFu;      /* one-shot: nothing after the first */
            uint32_t first = tick_phase_left ? tick_phase_left : 1u;
            uint32_t n = tick_phase_plan(first, slice, per, &phase_tail);
            tick_irqs_owed = n;
            subs = n + 1u;          /* a tick-less run up to the first tick */
            sub_slice = per;
            sub_left = n ? first : slice;
        } else {
            subs = tick_irqs_owed ? tick_irqs_owed : 1u;
            if (subs > TICK_IRQ_MAX)
                subs = TICK_IRQ_MAX;
            sub_slice = slice / subs;
            if (sub_slice < TICK_MIN_INSNS && subs > 1u && (cpu_state_ptr->cr0 & 1u)) {
                /* Same floor as the phase plan's (TICK_MIN_INSNS). */
                subs = slice / TICK_MIN_INSNS;
                if (subs < 1u)
                    subs = 1u;
                if (tick_irqs_owed > subs) {
                    guest_ticks_dropped += tick_irqs_owed - subs;
                    tick_irqs_owed = subs;
                }
                sub_slice = slice / subs;
            }
            if (sub_slice == 0)
                sub_slice = slice;
            sub_left = sub_slice;
        }
        /* The PIT clock is charged for everything run under the OLD reload
           before the new one lands, and the emulated CPU's declared speed is
           what converts instructions into 1.193182 MHz ticks. */
        x86_pit_sync();
        /* AUDIO CHUNKS. A sub-slice is the unit of the guest's timer plan and
           at the boot divisor it is the whole frame, so it is cut further into
           runs of at most chunk instructions purely to give audio_pump() a
           boundary every few ms. A run that ends inside its sub-slice changes
           nothing about the tick plan: no interrupt is armed and subs does not
           move. */
        uint32_t chunk = max_slice / AUDIO_CHUNK_DIV;
#if X86_FLASH_TIER
        if (x86_ft_card_ms >= FT_CARD_MIN_MS)
            chunk = max_slice / AUDIO_CHUNK_DIV_CARD;
#endif
        if (chunk < MAX_SLICE_FLOOR)
            chunk = MAX_SLICE_FLOOR;
        if (x86_rtc_on) {                   /* IRQ 8: a boundary for each */
            const uint32_t q = x86_rtc_on * (x86_pit_rt_kips / 16u) / 75u;
            if (q < chunk)
                chunk = q < 256u ? 256u : q;
        }
        uint32_t run = sub_left < chunk ? sub_left : chunk;
        uint32_t kbd_retries = 0;           /* see KBD_RETRY_RUN */
        uint32_t oneshot_retry = ONESHOT_RETRY;
        cpu_state_ptr->pit_reload = run;
        if (!tick_phase_on)
            arm_tick_irq();
        if (cpu_state_ptr->pit_counter != 1u)
            x86_pit_counter_forced(run);

        X86_ZONE_EXIT();                            /* ZONES: end PACE */
        FRAME_PHASE(X86_PHASE_GUEST);
        uint32_t exec_start_ms = abi->HAL_GetTick();
        uint32_t io_block_us_at_exec = io_block_us;
        X86_ZONE_ENTER(X86_ZONE_SLICE);             /* ZONES */
        while (!guest_halted) {
            /* THE WALL-CLOCK ESCAPE. See GUEST_SLICE_WALL_MS. Checked at the
               sub-slice boundary, which costs one tick read per boundary and
               nothing per instruction. */
            if ((uint32_t)(abi->HAL_GetTick() - exec_start_ms)
                    > GUEST_SLICE_WALL_MS) {
                guest_slice_overruns++;
                break;
            }
            /*
             * Keep the controller draining. A BUTTON produces at most two
             * codes, so one IRQ per frame was enough; an OSK keypress produces
             * up to six (Ctrl/Alt/Shift makes, the key, and their breaks) and
             * the BIOS handler takes exactly ONE code per interrupt. At one
             * IRQ per frame a shifted keystroke would take 100 ms to arrive.
             *
             * Re-raising here costs nothing: delivery happens IN-GUEST at the
             * next boundary (cpu_exec.S .handle_pit_or_irq reloads the PIT and
             * dispatches without exiting), so it does not shorten the slice. A
             * pending tick keeps priority -- the one-deep slot is the emulated
             * 8259A's whole model of one.
             */
            /* The audio half the DMA just freed, if it freed one. */
            X86_ZONE_ENTER(X86_ZONE_AUDIO);         /* ZONES: the mid-frame top-up */
            audio_pump(abi, 0);
            X86_ZONE_EXIT();
            poll_buttons_mid(abi);
            {
                int got = x86_kbd_raise_irq(cpu_state_ptr);
                input_irqs += (uint32_t)got;
                /*
                 * THE TICK MUST NOT STARVE THE KEYBOARD. The slot is one deep
                 * and every sub-slice boundary arms the next tick BEFORE this
                 * retry runs, so with a fast guest timer the keyboard found it
                 * taken almost every time: Ironman reprograms IRQ 0 to ~1.6
                 * kHz, the frame is all sub-slices, and a press needed many
                 * tries to land while a lost-in-the-queue break left the key
                 * "held" for seconds. So when a code is waiting behind a tick,
                 * this run is cut short: the tick is delivered at once, the run
                 * ends KBD_RETRY_RUN instructions later INSIDE the same
                 * sub-slice (no new tick is armed on that path), and the
                 * keyboard gets the slot at the top of the loop.
                 */
                /* A RUN SHORTER THAN KBD_RETRY_RUN IS THE CASE THAT NEEDS THIS
                   MOST, and `run > KBD_RETRY_RUN` used to exclude it. Pinball
                   Dreams 2's ADLIB.SDR runs IRQ 0 at ~11 kHz: 163 instructions
                   a tick at 1800 kips, so the retry never fired (0 in 20 s,
                   console, 2026-11-11), 26 of 54 codes were delivered and a
                   break code stuck behind a tick left a flipper up. Such a
                   run is cut at three quarters: the tick's handler still has
                   most of the gap to send its EOI before the keyboard asks. */
                uint32_t kbd_run = run > KBD_RETRY_RUN ? KBD_RETRY_RUN
                                                       : run - run / 4u;
                if (!got && cpu_state_ptr->hard_int_pending && x86_kbd_pending()
                    && kbd_retries < KBD_RETRY_MAX && kbd_run >= 16u
                    && kbd_run < run) {
                    kbd_retries++;
                    guest_kbd_retries++;
                    run = kbd_run;
                    cpu_state_ptr->pit_reload = run;
                    if (cpu_state_ptr->pit_counter != 1u)
                        x86_pit_counter_forced(run);
                }
            }
            /* IRQ 5, on the same terms and in the same place. A sound driver
               that starts a transfer and waits for the completion interrupt is
               the failure mode this whole path exists to remove, and the wait
               happens INSIDE a slice -- so the retry has to be here, at every
               sub-slice boundary, and not once per frame. The card's line stays
               asserted until the guest reads 0x22E, so a refusal costs nothing
               but a retry. */
            if (x86_rtc_on)
                x86_rtc_raise_irq(cpu_state_ptr);
            if (x86_mod_sb)
                x86_sb_raise_irq(cpu_state_ptr);
            /* Re-entering the guest is the one moment at which no host pointer
               into guest memory can still be live: every HLE service that took
               one has returned. Clearing the ring here is what keeps it from
               growing stale and vetoing evictions forever. */
            x86_livemap_clear();
            if (hlt_wait) {
                if (!cpu_state_ptr->hard_int_pending
                    && abi->HAL_GetTick() - hlt_wait_ms < HLT_WAIT_MAX_MS) {
                    last_slice_halted = 1;
                    guest_slice_halted++;
                    break;
                }
                hlt_wait = 0;
                if (cpu_state_ptr->hard_int_pending)
                    x86_pit_counter_forced(1);
            }
            X86_ZONE_ENTER(X86_ZONE_GUEST);         /* ZONES */
            /* THE WATCHDOG WINDOW IS PER FRAME, AND ONE CALL CAN OUTLIVE IT.
             * Refresh here as well: this loop can run several sub-slices and
             * each is bounded only in INSTRUCTIONS. Measured on KEEN4 --
             * without the per-stage refreshes the device BSODs with
             * BSOD_WATCHDOG (boot_magic 0xbad00005) inside this stage. */
            uint32_t asm_start_ms = abi->HAL_GetTick();
            uint32_t asm_io_us0 = io_block_us;
            abi->wdog_refresh();
            /* The page faults of the run end it when the DMA frees a half
               (x86_run_cut): the refill is at the top of this loop. */
            x86_run_clock_seen = audio_dma_last;
            x86_run_clock = audio_dma_seen
                          ? (const volatile uint32_t *)abi->dma_counter_ptr : 0;
            x86_cpu_interp_asm();
            x86_run_clock = 0;
            X86_ZONE_EXIT();                        /* ZONES */
            /*
             * WHAT ONE CALL COST IN TIME, and the only bound on it.
             *
             * The instruction budget is not a time budget: an ordinary opcode
             * is ~55 cycles and one that lands on the EGA aperture behind a
             * shadow rebuild is 846,000 (docs/13), so the same 50,000-insn
             * budget is 18 ms of one mix and most of a second of another. The
             * interpreter cannot be interrupted mid-call, so the only lever is
             * the budget the NEXT call gets: halve it whenever a call overran,
             * and let the frame-loop regulator grow it back when it stops.
             */
            uint32_t asm_ms = abi->HAL_GetTick() - asm_start_ms;
            if (asm_ms > guest_asm_ms_worst)
                guest_asm_ms_worst = asm_ms;
            if (asm_ms > GUEST_ASM_MS_MAX) {
                guest_asm_overruns++;
                /* ...BUT A CALL THAT WAS LONG BECAUSE IT WAITED FOR THE CARD
                   SAYS NOTHING ABOUT THE FRAME'S BUDGET. Its page faults are
                   served inside the call, so a RAM-starved title (Doom under
                   DOS/4GW, 60% of the wall in the card) overran on nearly
                   every call and the frame's whole slice sat at the floor:
                   a sliver of guest, then the paint and a wait for the panel
                   -- 13% of its wall idle (zones, console, 2026-12-02). The
                   call itself is still cut (sub_slice, chunk: the watchdog is
                   fed between calls), the frame's budget only for CPU. */
                const uint32_t asm_io_ms = (io_block_us - asm_io_us0) / 1000u;
                if (asm_ms - (asm_io_ms < asm_ms ? asm_io_ms : asm_ms) > GUEST_ASM_MS_MAX
                    && max_slice > MAX_SLICE_FLOOR) {
                    max_slice /= 2u;
                    if (max_slice < MAX_SLICE_FLOOR)
                        max_slice = MAX_SLICE_FLOOR;
                    guest_max_slice = max_slice;
                }
                if (sub_slice > MAX_SLICE_FLOOR) {
                    sub_slice /= 2u;
                    if (sub_slice < MAX_SLICE_FLOOR)
                        sub_slice = MAX_SLICE_FLOOR;
                }
                if (chunk > MAX_SLICE_FLOOR) {
                    chunk /= 2u;
                    if (chunk < MAX_SLICE_FLOOR)
                        chunk = MAX_SLICE_FLOOR;
                }
                if (sub_left > sub_slice)
                    sub_left = sub_slice;
                if (run > chunk)
                    run = chunk;
                cpu_state_ptr->pit_reload = run;
            }
            /* Bank the slice's guest time while pit_counter still holds what
               the guest left it at -- every host store to it below is a
               forced one and would otherwise be charged as elapsed time.
               A TIMER exit means the count RAN OUT: the interpreter has put
               pit_reload back in it on the way out, which x86_pit_sync()
               would read as "nothing ran since the last sync" and drop the
               whole run -- guest time only advanced between port reads. */
            if (cpu_state_ptr->exit_reason == X86_EXIT_TIMER)
                cpu_state_ptr->pit_counter = 0;
            x86_pit_sync();
            uint32_t reason = cpu_state_ptr->exit_reason;
            last_slice_halted = (reason == X86_EXIT_HALT);
            if (last_slice_halted)
                guest_slice_halted++;
            guest_exit_reason = reason;
            if (reason == X86_EXIT_TIMER) {
                cpu_state_ptr->exit_reason = 0;
                /* WHAT RAN, NOT WHAT WAS PLANNED. A load of channel 0 ends the
                   run at once (x86_io.c forces the count to 1 so the rest of
                   the frame can be re-planned), and charging the whole `run`
                   then threw the unexecuted part of the frame away. Pinball
                   Fantasies loads a one-shot from its INT 08h every tick: at
                   `cycles = 2200` it executed 1.07 M instructions a second
                   instead of 2.5 M, one IRQ 0 per panel frame, and its logos
                   took 15 s each against 6 s on a PC (owner's recording,
                   2026-11-24).
                   x86_pit_cut_left is what the count still held at that load.
                   NOT "instructions since this call began": a run is many
                   calls when the guest makes HLE requests, and counting only
                   the last one left a DOS key wait (INT 21h AH=07h spins in
                   its stub) with a budget that never ran out -- 120 ms a
                   frame, 8 fps, on Lemmings' first screen. */
                if (x86_pit_cut_left) {
                    uint32_t left = x86_pit_cut_left;
                    x86_pit_cut_left = 0;
                    if (left > 1u && left <= run)
                        run -= left - 1u;
                }
                /* The budget was spent, so that much of the debt is paid. */
                guest_insn_debt -= (guest_insn_debt < run)
                                 ? guest_insn_debt : run;
                sub_left = sub_left > run ? sub_left - run : 0u;
                /*
                 * THE GUEST REPROGRAMMED THE SYSTEM TIMER MID-FRAME (the port
                 * 0x40 write ended this sub-slice early, x86_io.c). The rest of
                 * the frame was planned at the OLD rate -- at the boot divisor
                 * that is zero or one tick for a whole frame -- so re-plan what
                 * is left at the new one, evenly spaced. Without this the first
                 * gap after a speed-up was up to a frame of instructions, and a
                 * title that calibrates on exactly that gap counts too far:
                 * Monkey Island (EGA) divides its count by 12 into a byte, and
                 * died of "integer divide by 0" (a #DE overflow) on roughly
                 * half its boots, depending only on where in the frame its
                 * `OUT 40h` landed.
                 */
                if (x86_pit0_restarts != pit_restarts_seen) {
                    uint32_t nd = x86_pit0_divisor();
                    pit_restarts_seen = x86_pit0_restarts;
                    /* what is left of this sub-slice, and the rest */
                    uint32_t left = sub_left + sub_slice * (subs - 1u);
                    /* instructions per tick at this rate: this frame's
                       instructions per ms, times the divisor, over the 1,193
                       PIT counts in a ms. 32-bit on purpose -- a 64-bit divide
                       links __aeabi_uldivmod into RAM_EMU, which is guest
                       frames. */
                    if (!tick_phase_on || tick_phase_quiet > TICK_CAL_QUIET)
                        tick_cal_frames = TICK_CAL_FRAMES;
                    uint32_t per = tick_plan_rate(slice, plan_ms) * nd / 1193u;
                    uint32_t per_next = per;
                    /* MODE 0 IS A ONE-SHOT, timed on the guest's own clock.
                       Pinball Fantasies calibrates a raster split by loading
                       a mode 0 count right after the retrace and counting
                       0x3DA hsync edges until its INT 08h lands; it wants the
                       same answer ten times. The edges are on the NOMINAL
                       clock (x86_pit_kips), the periodic plan above on this
                       frame's measured rate: the count wandered 160..720 for
                       one reload and the intro never got past the logo. So
                       the one interrupt comes `nd` ticks of that same clock
                       after the load, and no other follows until the next
                       load. k/16 over 75 for 1,193 is 0.5% slow, and a steady error is harmless
                       here: the calibration wants the SAME answer, not a true one. */
                    if (x86_pit_ch_mode[0] == 0u) {
                        per = nd * ((x86_pit_kips ? x86_pit_kips : 5500u) >> 4) / 75u;
                        per_next = 0x7FFFFFFFu;
                        /* ...BUT NEVER IN THE NEXT FEW INSTRUCTIONS. A handler
                           that runs late loads a SHORT count to catch up, and
                           a real PIT then fires within a microsecond -- a
                           few instructions on the chip, several times more
                           here, where the guest runs far slower against the
                           PIT. Pinball Fantasies Deluxe's sound driver reads
                           its event pointer, reloads the one-shot, and only
                           then advances the pointer; when its main loop had
                           already run INT 08h by hand because the IRQ was late
                           (driver 02D7), the next one landed in that gap, the
                           pointer moved twice past the wrap test, and the next
                           event was a far call to 0000:0000 -- PINBALL.EXE
                           ended through a PSP's INT 20h, or ran the vector
                           table into an unimplemented opcode (console,
                           2026-12-13; the after-the-fact stack looked like an
                           overflow and was the vector table's own garbage). */
                        if (per < ONESHOT_MIN_INSNS)
                            per = ONESHOT_MIN_INSNS;
                    }
                    /* The phase plan's protected-mode floor, here too: this
                       frame's rate is what a load just left behind, and the
                       title is calibrating on exactly these first ticks. */
                    else if (per < TICK_MIN_INSNS && (cpu_state_ptr->cr0 & 1u))
                        per = per_next = TICK_MIN_INSNS;
                    if (!per)
                        per = 1u;
                    plan_div = nd;
                    guest_tick_divisor = nd;
                    guest_tick_replans++;
                    /* THE COUNT WAS LOADED: the period restarts now. A tick
                       armed but not yet taken belongs to the old period and
                       goes; the first new one is a whole period away, then
                       one every period, ON THAT PHASE across the following
                       frames (tick_phase_plan). Ironman reloads
                       the count in its INT 08h at each retrace; ticks on the
                       old phase arrived while it waited for the next retrace,
                       queued, and ran its handler back to back -- music that
                       sped up and slowed down, and no time left for the game. */
                    if (cpu_state_ptr->hard_int_pending == 0x08u) {
                        cpu_state_ptr->hard_int_pending = 0;
                        x86_pic_eoi_level(0);
                        x86_pit_irq_withdrawn();   /* not taken: no reload */
                    }
                    tick_acc = 0;
                    tick_phase_on = 1;
                    tick_phase_quiet = 0;
                    uint32_t n = tick_phase_plan(per, left, per_next, &phase_tail);
                    tick_irqs_owed = n;
                    subs = n + 1u;      /* a tick-less first sub-slice, then n */
                    sub_slice = per_next;
                    sub_left = n ? per : left;
                }
                /* An audio chunk inside the sub-slice: go straight back in,
                   with no interrupt and no change to the tick plan. */
                if (sub_left) {
                    run = sub_left < chunk ? sub_left : chunk;
                    cpu_state_ptr->pit_reload = run;
                    x86_pit_counter_forced(run);
                    continue;
                }
                if (--subs == 0)
                    break;
                /* Another sub-slice: arm the next timer interrupt and go back
                   in. Nothing else about the frame changes. */
                sub_left = (subs == 1u && phase_tail) ? phase_tail : sub_slice;
                run = sub_left < chunk ? sub_left : chunk;
                cpu_state_ptr->pit_reload = run;
                arm_tick_irq();
                if (tick_irqs_owed && x86_pit_ch_mode[0] == 0u
                    && cpu_state_ptr->hard_int_pending && sub_left > oneshot_retry) {
                    phase_tail = sub_left - oneshot_retry;      /* ONESHOT_RETRY */
                    sub_left = oneshot_retry;
                    subs = 2u;
                    if (run > sub_left)
                        cpu_state_ptr->pit_reload = run = sub_left;
                    if (oneshot_retry < ONESHOT_RETRY_MAX)
                        oneshot_retry *= 2u;
                }
                if (cpu_state_ptr->pit_counter != 1u)
                    x86_pit_counter_forced(run);
                continue;
            }
            if (reason == X86_EXIT_HLE_INT) {
                cpu_state_ptr->exit_reason = 0;
                X86_ZONE_ENTER(X86_ZONE_HLE);       /* ZONES */
                x86_hle_service();
                X86_ZONE_EXIT();                    /* ZONES */
                /* The ROOT program ended (INT 21h AH=4Ch with no parent and
                   no [autoexec] line left). There is no shell to return to,
                   so the guest stops here, like a fault: the last picture
                   stays up and PAUSE still works. The reason used to be
                   cleared above and never looked at again, so the guest
                   carried on into whatever followed its exit call --
                   California Games ran into its own data and filled memory
                   with FFh; Master of Orion kept polling ports after printing
                   its error (2026-12-12). */
                if (cpu_state_ptr->exit_reason == X86_EXIT_TERMINATE) {
                    guest_exit_reason = X86_EXIT_TERMINATE;
                    guest_halted = 1;
                    need_say();
                    break;
                }
                /* An XMS move stopped for a timer tick (xms_pause_due): the
                   guest waits in the stub with IF set, as on a HLT. Give it
                   the tick this frame owes, or end the frame so the next one
                   plans the ticks the move's time has earned. */
                if (x86_xms_yield_req) {
                    x86_xms_yield_req = 0;
                    arm_tick_irq();
                    if (cpu_state_ptr->hard_int_pending) {
                        x86_pit_counter_forced(1);
                        continue;
                    }
                    break;
                }
                continue;
            }
            /*
             * HLT means "idle until the next interrupt", which is how a timing
             * loop waits for the periodic tick -- not "this machine is dead".
             * Latching it stopped TOPBENCH the moment it started benchmarking.
             * Raise the tick the guest is waiting for and pull the boundary
             * check forward so it lands immediately; EIP is already past the
             * HLT, which is where the handler's IRET belongs.
             */
            if (reason == X86_EXIT_HALT) {
                /* WHERE the guest halts decides whether the idle is real.
                   A benchmark's timing loop and a DOS keyboard wait produce
                   the same counter and mean completely different things: the
                   first is work we cannot have, the second is the guest
                   sitting at a prompt and nothing to do with throughput.
                   One ring of (CS<<16 | IP), plus a linear EIP, answers it. */
                x86_hlt_log[x86_hlt_log_idx & 3u] =
                    ((uint32_t)cpu_state_ptr->segs[1].sel << 16)
                    | (cpu_state_ptr->eip & 0xFFFFu);
                x86_hlt_log_idx++;
                x86_hlt_last_eip = cpu_state_ptr->eip;
                cpu_state_ptr->exit_reason = 0;
                if (!(cpu_state_ptr->eflags & 0x200u))
                    break;            /* interrupts masked: nothing can wake it */
                /* A tick still owed for this frame is exactly what a HLT is
                   waiting for, so give it one now rather than making it wait
                   for the next frame -- at 140 Hz the frame is several ticks
                   long and idling through them is time the guest never gets. */
                arm_tick_irq();
                if (cpu_state_ptr->hard_int_pending) {
                    /* Something is genuinely waiting. Pull the boundary in so
                       it lands now; EIP is already past the HLT, which is
                       where the handler's IRET belongs. */
                    x86_pit_counter_forced(1);
                    continue;
                }
                /* Nothing is due YET. This used to fabricate an INT 08h on
                   the spot, which is the frame-rate bug in its purest form: a
                   guest that HLTs in a wait loop got a timer interrupt every
                   time it asked, so its music ran at our loop rate instead of
                   at 18.2 Hz. Go and draw a frame instead; the real-time
                   driver raises the tick when it is actually owed. */
                hlt_wait = 1;
                hlt_wait_ms = abi->HAL_GetTick();
                break;
            }
            if ((reason == X86_EXIT_UNIMPLEMENTED && x86_invalid_opcode(cpu_state_ptr)) ||
                (reason == X86_EXIT_GPF && x86_fault_exit(cpu_state_ptr))) {
                cpu_state_ptr->exit_reason = 0;
                continue;
            }
            /* Fault, HLT or unimplemented: latch it. Re-entering re-executes
               the same faulting instruction forever, spinning the frame loop
               thousands of times a second and telling us nothing new. */
            guest_halted = 1;
            need_say();
            break;
        }

        /* A one-shot this frame did not deliver goes to the next (ONESHOT_RETRY): at
           its own time if the frame was cut before it, at once if it was refused. */
        if (tick_phase_on && tick_irqs_owed && x86_pit_ch_mode[0] == 0u)
            tick_phase_left = subs > 1u && sub_left ? sub_left : 1u;

        X86_ZONE_EXIT();                            /* ZONES: end SLICE */
        guest_exec_ms = abi->HAL_GetTick() - exec_start_ms;
        guest_io_us = io_block_us - io_block_us_at_exec;
        /* Reference ageing for the pager's victim picker (x86_pager_age). */
#ifndef X86_PG_AGE_FRAMES
#define X86_PG_AGE_FRAMES 30   /* ~0.5 s of panel frames */
#endif
        {
            static uint8_t age_frames;
            uint32_t now = abi->HAL_GetTick();
#ifdef X86_GW_STORE
            /* TIER 2: the pager's clock by what the console would have spent,
               in cycles / 1024: 62 for an instruction, 45 k for a page out of
               the flash, 450 k for one out of the card, 980 k for one written.
               By gwemu's own a picture lasts ten times as long, and which page
               is "not used lately" is another question. */
            static uint32_t gw_at, gw_ms;
            const uint32_t spent = (uint32_t)((62ull * guest_insns_total + 45000ull * x86_ft_reads
                                               + 450000ull * (x86_pg_fill_file - x86_ft_reads)
                                               + 980000ull * x86_pg_wb_file) >> 10);
            if (spent - gw_at < 4557u) {
                now = gw_ms;                /* the same millisecond: no look */
                age_frames--;
            } else {                        /* one pass of the loop, 60 a second */
                gw_at = spent - gw_at < 4u * 4557u ? gw_at + 4557u : spent;
                now = gw_ms += 17u;
            }
#endif
            if (++age_frames >= X86_PG_AGE_FRAMES) {
                age_frames = 0;
                X86_ZONE_ENTER(X86_ZONE_PGAGE);   /* ZONES */
                x86_pager_age();
                X86_ZONE_EXIT();
            } else {
                x86_pager_look(now);
            }
        }
#if X86_PG_WSS
        /* Working-set sampler (diagnostic build only): every X86_PG_WSS_FRAMES
           frames, count the pages touched and unmap them again. Here, after
           the guest has stopped and its seam slack is flushed. */
        {
            static uint32_t wss_frames;
            if (++wss_frames >= X86_PG_WSS_FRAMES) {
                wss_frames = 0;
                x86_pager_wss_sample();
            }
        }
#endif

        /* Video. The beam fraction drives the CGA status register, so a guest
           polling for vertical retrace sees it arrive about once per frame. */
#if X86_SWAP_WAIT_LATE
        /* THE GUEST RAN WHILE THE LAST SWAP WAITED FOR ITS VBLANK; only now,
           before anything is drawn, does the loop wait for it. See
           swap_wait(). */
        X86_ZONE_ENTER(X86_ZONE_SWAP);
        frame_vsync(abi);
        X86_ZONE_EXIT();
#endif
        FRAME_PHASE(X86_PHASE_VIDEO);
        X86_ZONE_ENTER(X86_ZONE_VIDEO);             /* ZONES */
        x86_video_set_beam(0xE000);
        uint8_t *fb = (uint8_t *)abi->lcd_get_active_buffer();
        fb_addr = (uint32_t)fb;
        if (fb) {
            /* A Mode Y title paints itself on its own page flips, so the frame
               boundary owes it nothing until the guest goes quiet -- which is
               the only moment the ONE aliased page is a complete picture, and
               is what keeps a title that STOPS flipping from being a frozen
               screen. Every other mode owes a paint every frame.
               When we do paint a Mode Y screen we paint BOTH buffers, for the
               reason on modey_paint_both(); every other mode paints the active
               one and lets the swap carry it, which is correct because it
               repaints unconditionally every frame. */
            const int hud_paint = hud_slots_step();
            if (frame_owes_paint(abi) || hud_paint) {
                if (x86_vga_is_unchained()) {
                    /* VPROF: the FALLBACK paint. x86_modey_presents counts
                       only the guest's own flips, so this is the half of the
                       paint budget no counter has ever shown. */
                    X86_VPROF_COUNT(x86_vprof_paint_loop);
                    if (fb_single || x86_vsync_lock || x86_video_mode_byte == 0x12
                        || x86_vga_planar16())
                        modey_paint_bufs = 1;
                    modey_paint_both(abi);
                    modey_paint_bufs = 2;
                    x86_video_modey_presented(0);
                } else {
                    x86_video_render(fb, FRAME_W);
                    /* x86_osk_draw() writes the framebuffer even with the
                       keyboard closed -- the toast band -- so this cannot be
                       conditioned on x86_osk_visible(). Correctness over the
                       few microseconds of overlap that would buy: the win here
                       is the SUBSTITUTION, not the parallelism (see the block
                       on dma2d_blit_hook). */
                    dma2d_sync();
                    x86_osk_draw(fb, FRAME_W);
                    /* Retro-go's in-game HUD: the volume / brightness bars that
                       PAUSE/SET + a direction raises (common_emu_input_loop()
                       already changes the level; this is only the picture),
                       plus the low-battery blink and the save/load icons. It
                       draws into the ACTIVE buffer, so it belongs right here,
                       after everything of ours and before the swap. The Mode
                       Y arm above paints BOTH buffers on its own schedule and
                       draws it there (modey_hud_draw), into both. */
                    abi->common_ingame_overlay();
                }
            }
            if (x86_vga_is_unchained())
                modey_hud_frame(abi);  /* the Mode Y arm's HUD: modey_hud_draw() */
            fb_sample = *(volatile uint32_t *)(fb + 20 * FRAME_W);
        }
        clut_sample = core_clut[1];
        hle_calls_seen = x86_hle_calls;
        hle_bad_vector = x86_hle_unhandled_vector;
        hle_bad_func = x86_hle_unhandled_func;
        guest_ax = cpu_state_ptr->regs[0] & 0xFFFF;
        x86_video_set_beam(0x0000);

        /* A guest write to 0x3D9 (or to the VGA DAC) changes the palette; the
         * firmware holds its own copy, so push ours again when it moves.
         *
         * WHICH op is not a count argument, it is a different firmware path.
         * lcd_set_clut() stages into a 68-entry cache and writes a 40%
         * darkened TWIN of entry i at count+i, which is how retro-go's overlay
         * dims the screen (it ORs LCD_DARKEN_BIT = 0x20 into every pixel). 256
         * entries would need 512 hardware slots against the LTDC's 256, so a
         * 256-colour mode has to own the whole table: lcd_set_clut_ext()
         * takes a CALLER-OWNED array and bypasses the cache entirely.
         *
         * Accepted cost, and it is visible: while a 256-colour mode is up the
         * darken does nothing useful -- OR-ing 0x20 picks an unrelated guest
         * colour -- so retro-go's menu backdrop SHIFTS COLOUR instead of
         * dimming. The menu box and its text are drawn after the darken pass
         * and stay readable. lcd_pack_color() searches the 256 entries, so
         * menu colours still resolve to a real nearest match.
         *
         * The array must stay valid until we hand the table back, which the
         * mode change below does by pushing the 32-entry path again.
         *
         * THIS FIRMWARE HAS NO lcd_set_clut_ext(). retro-go-sd's external_cores
         * branch (the firmware the SDK is synced from, see SDK_VERSION) never
         * grew that slot, and its lcd_set_clut() takes all 256 entries itself:
         * at count > 128 there is no room for darkened twins, so it stores the
         * table as given and the overlay falls back to a nearest-match darken.
         * Calling the old slot index against this ABI called whatever function
         * now sits there -- the symptom was a Hardfault in printf() on launch. */
        clut_sync(abi);
        X86_ZONE_EXIT();                            /* ZONES: end VIDEO */

        /* Audio: one buffer of speaker output per frame.
         *
         * Amplitude follows the launcher's volume rather than a fixed 6000, so
         * the user's volume keys reach the speaker at all.
         *
         * >> 10 IS THE REFERENCE CORE'S SHIFT, AND THE >> 11 THAT WAS HERE WAS
         * 6 dB BELOW EVERY OTHER CORE ON THE DEVICE. The argument for the
         * extra halving -- "a PC-speaker square is full-swing, so it carries
         * more energy" -- ignored what common_emu_sound_get_volume() actually
         * returns: it is volume_tbl[level], ALREADY a fraction of full scale,
         * and the launcher's DEFAULT level is 4 of 9, i.e. 31. The two
         * attenuations compounded to 31/2048 = 1.5% of full scale at the
         * setting the device ships on, about -36 dBFS into a tiny mono
         * speaker. tama's main_tama.c uses >> 10 with the comment "adjust max
         * volume to 25% as 100% is REALLY, REALLY loud", and it is the core
         * that documented the choice, so match it rather than second-guess it.
         * MEASURED, not argued: x86_audio_peak_max reads 495 at >> 11 and 991
         * at >> 10 for the same PRINCE OF PERSIA speaker workload. */
        FRAME_PHASE(X86_PHASE_AUDIO);
        X86_ZONE_ENTER(X86_ZONE_AUDIO);             /* ZONES */
        audio_pump(abi, 1);
        X86_ZONE_EXIT();                            /* ZONES: end AUDIO */

        /* Pace the loop. lcd_wait_for_vblank() is NOT usable here: gwemu does
           not model vblank, so it never returns and the core never draws --
           the screen stays black and nothing reaches the host. Wait on the
           swap the firmware has already queued instead, which is modelled and
           bounds the loop to the panel rate on both targets. */
        /* CLOCK 1: the DISPLAY rate, and it is the panel's, not a constant.
           Whether we had to wait here is also the only honest measure of
           headroom, so it is what sizes the unthrottled slice. */
        /* ZONES: SWAP is the loop's only genuine IDLE. A big number here is
           HEADROOM, not a cost -- which is why it must be its own zone and not
           part of the residual. */
        FRAME_PHASE(X86_PHASE_SWAP);
        X86_ZONE_ENTER(X86_ZONE_SWAP);
        if (!fb_single) {
            if (!swap_freed || fb_single_clut)
                abi->lcd_swap();
        } else if (fb_single_clut) {
            x86_single_clut_swaps++;
            single_clut_window++;
            /* THE PALETTE, with one buffer. The LTDC takes a CLUT only from
               the firmware's own flush, in the reload interrupt lcd_swap()
               arms -- the owner's photos of sfb11: every new screen wore the
               PREVIOUS screen's colours until PAUSE/SET made the firmware
               reload, and CLUTWR stores of ours (in the blanking, paced or
               not) changed nothing. So swap twice: the first reload flushes
               the staged CLUT and leaves the draw buffer on the lent one, the
               second puts it back, and the panel address the second one
               staged (the lent buffer) is replaced before its vblank. */
            abi->lcd_swap();
            abi->lcd_swap();
            *(volatile uint32_t *)0x500010ACu = FB_LOW;         /* L1CFBAR */
        }
        fb_single_clut = 0;
        /* A PALETTE EVERY FEW FRAMES AND ONE BUFFER DO NOT MIX: each palette
           costs the pair of swaps above, and the second waits for the first
           one's vblank -- a whole refresh. Pinball Dreams changes its palette
           ~23 times a second (console, 2026-12-08: vsync_lock = 3 at 2600
           cycles, 62 fps and 6.3 overruns/s). Such a title keeps both buffers
           for the rest of the run; the lock's early slice end, which is what
           keeps its ball whole, does not need the loan. */
        if (fb_single && ++single_clut_frames >= 64u) {
            /* Only when it BITES, and only a STEADY habit. Pinball Fantasies
               changes its palette 14-36 times a second on its table too, and
               holds 70 fps with room to spare, so it keeps the loan it needs;
               a fade is a second or two. Late frames are what sets PD apart. */
            const uint32_t late = frame_overruns >= single_clut_late0
                                ? frame_overruns - single_clut_late0 : frame_overruns;
            single_clut_late0 = frame_overruns;
            /* A score, not a run: PD1's late frames come and go with the
               table's scroll, and a run of six took it 16 s to give up. */
            if (single_clut_window < X86_SINGLE_CLUT_MAX || late < X86_SINGLE_CLUT_LATE) {
                if (single_clut_busy)
                    single_clut_busy--;
            } else if (++single_clut_busy >= X86_SINGLE_CLUT_WINDOWS) {
                single_leave(abi);
                fb_single_off = 1;
                x86_single_clut_offs++;
            }
            single_clut_frames = 0;
            single_clut_window = 0;
        }
#if !X86_SWAP_WAIT_LATE
        swap_wait(abi);
#endif
        X86_ZONE_EXIT();                            /* ZONES: end SWAP */
        X86_ZONE_ENTER(X86_ZONE_TAIL);              /* ZONES */
        frames_rendered++;
        if (x86_need != need_was) {
            need_was = x86_need;
            need_at = frames_rendered;
        }
        /* One frame seen in 32-bit code is enough: DOS/4GW goes to real mode and back. */
        if (cpu_state_ptr->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG)
            x86_pages_flat32 = 1;
        if (x86_vga_modey_lost_drawn >= PAGES_LEARN && !x86_pages_flat32)
            pages_learn();
        /* Only if the guest actually ran. This is the slice BUDGET, not a
         * retired-instruction count, and it used to be added every frame
         * unconditionally -- so a guest latched at X86_EXIT_UNIMPLEMENTED went
         * on "executing" 3.0 M insn/s forever, and guest_ips_achieved (which is
         * derived from it) agreed. Measured on Commander Keen 4: guest_halted=1,
         * guest_exit_reason=4 and guest_ips_achieved=2,982,107 in the same
         * sample. An instrument that reports full speed for a dead guest is
         * worse than no instrument; the rate now falls to 0, which is the
         * signal. */
        if (!guest_halted)
            guest_insns_total += slice;
#if X86_JIT
        if (x86_mod_jit)
            x86_jit_tick(guest_insns_total);
#endif
        FRAME_PHASE(X86_PHASE_TAIL);
        /* Master's ONE refresh per iteration. Unconditional, so
           X86_PHASE_WDOG=0 is a control on the EXTRA refreshes and not a build
           with no watchdog service at all. */
        abi->wdog_refresh();

        /* What this iteration really cost. */
        uint32_t frame_end_ms = abi->HAL_GetTick();
        frame_ms_last = frame_end_ms - frame_start_ms;

        /* The AVERAGE period, 8x oversampled, for the frame-loop observer. A
           mean, unlike panel_ms_min, is what an integrator comparing elapsed
           time against a period needs to sit at zero. */
        frame_10us_avg += (frame_ms_last * 100u) - (frame_10us_avg / 8u);
        if (frame_10us_avg > 8u * 30000u)
            frame_10us_avg = 8u * 30000u;   /* int16_t 10us units: 300 ms cap */

        /* The display period, learned rather than declared. It creeps upward
           so a panel that slows down (or an overclock that goes away) is
           re-learned instead of pinning us to a number that was true once. */
        /* The TAIL, which is what "stutter" means. Recorded against the panel
           period as learned SO FAR, and resettable from the host so a window
           can be opened around a specific event (the database load) instead of
           being diluted by everything since boot. */
        if (frame_stats_reset) {
            frame_stats_reset = 0;
            for (unsigned i = 0; i < 8; i++)
                frame_hist[i] = 0;
            frame_ms_worst = frame_ms_worst2 = frame_overruns = 0;
            frame_hist_from = frames_rendered;
        }
        frame_hist_add(frame_ms_last, panel_ms_min);

        /*
         * FLOORED AT THE LATCH, not just where the budget reads it.
         *
         * This is "the shortest iteration ever completed" standing in for the
         * PANEL PERIOD, and during boot -- and any frame the guest spent
         * halted, or a mode with nothing to draw -- an iteration genuinely
         * finishes in 6-9 ms. It then leaks back up at 1 ms per 512 frames and
         * everything derived from it is wrong in the meantime.
         *
         * Measured on silicon: a fresh boot re-latched 7 ms, so frame_overruns
         * (iterations over 1.5x this) counted 1,733 "overruns" in 20 s while
         * guest_fps_achieved sat at a steady 59 -- ordinary 16.7 ms frames
         * being reported as dropped. frame_hist's buckets are in units of this
         * value too, so the whole tail was skewed by the same factor.
         *
         * Flooring it here fixes the statistic AND the budget at once, and the
         * floor is safe because no panel this firmware drives runs faster than
         * PANEL_MS_MIN_SANE.
         */
        uint32_t period_ms = X86_SWAP_WAIT_LATE ? swap_period_ms : frame_ms_last;
        /* A wake one millisecond late makes one reading long and the next
           short -- 14 and 15 ms were read off the 16.7 ms panel -- and this
           is a MINIMUM, so the short ones are what it would keep. */
        if (X86_SWAP_WAIT_LATE && period_ms && period_ms < PANEL_MS_LATE_FLOOR)
            period_ms = PANEL_MS_LATE_FLOOR;
        if (X86_SWAP_WAIT_LATE
            && (!period_ms || period_ms > PANEL_MS_MAX_SANE))
            ;   /* no vblank-to-vblank measurement this time: swap_wait() */
        else if (!panel_ms_min || period_ms < panel_ms_min)
            panel_ms_min = period_ms < PANEL_MS_MIN_SANE
                         ? PANEL_MS_MIN_SANE : period_ms;
        else if ((frames_rendered & 511u) == 0u)
            panel_ms_min++;

        /* Achieved rates, over a one-second window. In unthrottled mode this
           is THE number -- there is no target to be short of, so "what did we
           actually get" is the only report that means anything. */
        if ((uint32_t)(frame_end_ms - rate_window_ms) >= 1000u) {
            uint32_t elapsed = frame_end_ms - rate_window_ms;
            guest_ips_achieved =
                (uint32_t)(((uint64_t)(guest_insns_total - rate_window_insns)
                            * 1000u) / elapsed);
            guest_fps_achieved =
                ((frames_rendered - rate_window_frames) * 1000u) / elapsed;
            rate_window_ms = frame_end_ms;
            rate_window_insns = guest_insns_total;
            rate_window_frames = frames_rendered;
        }

        /* ZONES: close the frame. Charges the last stretch to the root, which
           is the residual, and closes the frame occurrence. */
        X86_VPROF_END(fr, frame);
        X86_ZONE_EXIT();                            /* ZONES: end TAIL */
        X86_ZONE_FRAME_END();
    }
}
