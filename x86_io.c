/*
 * Guest I/O ports.
 *
 * This replaces a dispatch that indexed three function-pointer tables at
 * HARDCODED AXI addresses (0x2402C000/D000/E000) which nothing in the tree
 * ever initialised -- so an OUT to any port below 1024 loaded a pointer from
 * uninitialised RAM and BLX'd it. The null guard only helped if the RAM
 * happened to be zero. Ports are rare enough in DOS code that a plain C
 * dispatch costs nothing measurable and removes 12 KB of phantom tables.
 */
#include <stdint.h>
#include <string.h>

#include "cutils.h"   /* x86_cpu.h leans on BOOL/TRUE from here */
#include "x86_cpu.h"
#include "x86_probe.h"
#include "x86_video_planar.h"
#include "x86_opl.h"
#include "x86_audio_wave.h"   /* the generator; <stdint.h> only, host-testable */
#include "x86_pad.h"

/* ---------------------------------------------------------------------------
 * PIT (8253) channel 2 and the PC speaker.
 *
 * Channel 2's gate is port 0x61 bit 0 and the speaker's data line is bit 1;
 * sound comes out only when both are set. The tone is the channel's reload
 * divisor against the 1.193182 MHz PIT input.
 */
#define PIT_HZ X86_PIT_HZ

X86IOState x86_io;

/* ---------------------------------------------------------------------------
 * A PIT WHOSE COUNTERS CAN BE READ BACK, AND WHICH ARE COUNTING.
 *
 * Until this existed, `IN 0x40` was not in the read switch at all (it fell
 * through to the open-bus 0xFF) and `IN 0x42` returned the static reload byte.
 * A clock that never moves is not a small inaccuracy: Michael Abrash's
 * Precision Zen Timer -- which is what TOPBENCH times every one of its five
 * suites with (references/TOPBENCH/_MBLOCK.INC:13, _EA.INC:8,
 * _OPCODES.INC:27, _VIDMEM.INC:14, _3DGAMES.INC:107) -- programs CHANNEL 0 to
 * mode 2 with a count of 0, latches it with `OUT 43h,00h`, and reads the two
 * bytes back off port 0x40 (references/TOPBENCH/ZTIMER11/PZTIMER.ASM:246-266).
 * Alley Cat reads port 0x40 two million times in 28 seconds for the same
 * reason. This is a general gap, not a benchmark's quirk.
 *
 * WHAT TIME IS, HERE. The interpreter has no cycle counter; what it has is
 * `pit_counter`, the per-slice INSTRUCTION budget it decrements once per
 * instruction. So guest time is instructions converted at the emulated CPU's
 * declared speed -- guest_kips, the same knob the pacing loop uses (main.c
 * "TWO PACING MODES"). In a paced profile that is exact by construction: the
 * machine claims to be a 386DX-33 and its PIT agrees. Unthrottled there is no
 * declared speed, so a fixed nominal stands in; see below. The vertical
 * retrace alone runs on a second, real-time clock (x86_pit_sync).
 *
 * The alternative -- driving the counter off HOST wall-clock time -- was
 * rejected. The Zen Timer overflows past 54.9 ms and reports a sentinel, and
 * an emulated suite that takes a real 386 two milliseconds takes this machine
 * far longer than that. Wall-clock would have been "honest" only in the sense
 * of reporting how slow the EMULATOR is, which is not what a guest benchmark
 * is asking. What it asks is how fast the machine it is running on claims to
 * be, and guest_kips is that number.
 */
#define PIT_NOMINAL_KIPS 5500u  /* measured silicon rate; see main.c KIPS_* */

uint32_t x86_pit_kips = 0;      /* published by main.c from guest_kips      */

static uint64_t pit_frac;           /* insns*PIT_HZ not yet worth a tick    */
static uint32_t pit_rt_frac;        /* the same, for the real-time clock    */
static uint32_t pit_rt;             /* real-time clock, PIT ticks           */
uint32_t x86_pit_rt_kips = 0;       /* measured rate at Max, else = kips    */
uint32_t x86_pit_insns;             /* instructions executed, as counted here */
static uint32_t pit_now;            /* free-running 1.193182 MHz tick count */
static uint32_t pit_last_counter;   /* pit_counter at the last accounting   */
static uint8_t  pit_irq_armed;      /* forced to 1 with an IRQ waiting      */

/*
 * Fold everything the guest has executed since the last call into `pit_now`.
 *
 * The delta has to tolerate a RELOAD, because the interpreter reloads
 * pit_counter from pit_reload in-guest when it delivers an IRQ
 * (cpu_exec.S .handle_pit_or_irq) and carries on inside the same slice. A
 * counter that went UP therefore means "it wrapped", and the instructions run
 * are what was left before the wrap plus what has gone since it.
 *
 * Every host write to pit_counter that is NOT the guest spending its budget --
 * arming an IRQ drops it to 1 -- must go through x86_pit_counter_forced(),
 * or that drop is counted as a whole slice of guest time that never ran.
 */
/* ALIGNED TO A CACHE LINE, AND MEASURED. Freeing 888 B ahead of this in
   RAM_EMU (x86_x87.c, 2026-11-21) moved every function after it by 24 mod 32
   and Another World's intro lost 2.4% (2.50 -> 2.45 M insns/s, console, runs
   repeat within 0.3%); pinning this one -- which also puts x86_port_read and
   x86_port_write back on their old phase -- returned it (2.49 M). The code in
   RAM_EMU runs from AXI SRAM through the I-cache, so WHERE a hot function
   starts is part of its cost. If a later change costs a couple of percent
   for no visible reason, look here first. */
__attribute__((aligned(32))) void x86_pit_sync(void)
{
    uint32_t cur    = cpu_state_ptr->pit_counter;
    uint32_t reload = cpu_state_ptr->pit_reload;
    uint32_t d;

    /* AN IRQ ARMED BY A FORCED COUNT OF 1 AND SINCE TAKEN means the guest
       reloaded pit_counter from pit_reload once in between: a wrap, even when
       the counter has come back down below where it was forced (it was
       charging 1 instruction for a whole run). */
    int wrapped = cur > pit_last_counter
               || (pit_irq_armed && !cpu_state_ptr->hard_int_pending);
    if (!cpu_state_ptr->hard_int_pending)
        pit_irq_armed = 0;
    if (!wrapped)
        d = pit_last_counter - cur;
    else if (reload >= cur)
        d = pit_last_counter + (reload - cur);
    else
        d = 0;                       /* incoherent: charge nothing */
    pit_last_counter = cur;
    if (!d)
        return;
    /* A slice is bounded (main.c's MAX_SLICE_CEIL); this bound only stops a
       stale reload of 0xFFFFFFFF at reset banking an hour of guest time. */
    if (d > 1000000u)
        d = 1000000u;
    x86_pit_insns += d;             /* what really ran: main.c's real-time rate */

    uint32_t kips = x86_pit_kips ? x86_pit_kips : PIT_NOMINAL_KIPS;
    if (kips < 100u)     kips = 100u;
    if (kips > 100000u)  kips = 100000u;

    /* THE SAME ARITHMETIC IN 32 BITS WHEN IT FITS, and it nearly always does.
       This runs on every port access that reads guest time -- Pinball Dreams
       2's AdLib driver alone makes ~33,000 a second (11 kHz of IRQ 0, three
       OUTs each) -- and a 64-bit divide is a library call on this core where
       a 32-bit one is an instruction. den <= 1e8 (kips <= 100,000), the
       carried fraction is below den, and d <= 3,000 keeps d * PIT_HZ under
       3.58e9, so the sum stays under 2^32 and the quotient and remainder are
       bit for bit what the 64-bit path produces. Anything larger, or a
       fraction carried over a change of rate, takes that path as before. */
    {
        uint32_t den32 = kips * 1000u;
        if (d <= 3000u && pit_frac < den32) {
            uint32_t f = (uint32_t)pit_frac + d * (uint32_t)PIT_HZ;
            pit_now += f / den32;
            pit_frac = f % den32;
        } else {
            pit_frac += (uint64_t)d * (uint64_t)PIT_HZ;
            uint64_t den = (uint64_t)kips * 1000u;
            pit_now += (uint32_t)(pit_frac / den);
            pit_frac %= den;
        }
    }

    /* THE REAL-TIME CLOCK: the vertical retrace (0x3DA bit 3) and the PIT
       counters. Paced it is the same clock; at Max it runs at the rate
       MEASURED over the last frame, so a 70 Hz retrace is 70 Hz of the
       panel's time whatever the title costs us, and the IRQ 0 the frame loop
       delivers in real time agrees with the counter a guest reads. Ironman
       times its game and music off the retrace (it crawled on the nominal
       clock) and CALIBRATES its timer reload by reading the PIT counter across
       a frame -- with the counter on the nominal clock it computed a reload a
       quarter of the real one and its IRQ came 1 ms after each retrace.
       Horizontal blanking (bit 0) and the OPL timers stay on the nominal
       clock: Keen 4 times five or ten 0x3DA reads against one 5 us blank, and
       on the slower real-time clock each read cost more than the blank lasts,
       so its wait timed out every frame with interrupts off. */
    /* 32-bit on purpose (d <= 1e6, so d * 1193 fits): 1,193 counts per ms. */
    if (x86_pit_rt_kips)
        kips = x86_pit_rt_kips < 100u ? 100u : x86_pit_rt_kips;
    pit_rt_frac += d * 1193u;
    pit_rt += pit_rt_frac / kips;
    pit_rt_frac %= kips;
}

/* A tick the host armed and then took back (a PIT reload restarted the
   period): it was never taken, so the guest never reloaded the counter. */
void x86_pit_irq_withdrawn(void) { pit_irq_armed = 0; }

void x86_pit_counter_forced(uint32_t v)
{
    x86_pit_sync();
    cpu_state_ptr->pit_counter = v;
    pit_last_counter = v;
    pit_irq_armed = (v == 1u && cpu_state_ptr->hard_int_pending) ? 1u : 0u;
}

/*
 * A BIOS WAIT (INT 15h AH=86h) that the HLE answers at once: advance the guest
 * clock by the time the guest asked to wait, so everything that reads time off
 * it -- the PIT counter, the OPL timers, the speaker's event stamps -- sees the
 * wait as having happened. Monkey Island (VGA) times its AdLib detection with
 * three of these (976 us each); answered "unsupported" with no time passing,
 * timer 1 never expired, the card was "absent" and the game ran silent.
 */
/* Returns the real-time clock, in PIT counts. */
uint32_t x86_pit_advance_us(uint32_t us)
{
    if (us > 1000000u)
        us = 1000000u;                /* a second; nobody waits longer here */
    x86_pit_sync();
    {
        uint32_t t = (uint32_t)(((uint64_t)us * PIT_HZ) / 1000000u);
        pit_now += t;
        pit_rt += t;
    }
    return pit_rt;
}

uint32_t x86_pit_ticks(void)
{
    x86_pit_sync();
    return pit_now;
}

/*
 * ISA BUS TIME, AND WHY A PORT ACCESS CANNOT COST WHAT AN ADD COSTS.
 *
 * Every clock above converts INSTRUCTIONS into guest time at one rate, which
 * is right for code that computes and wrong for code that talks to a card. An
 * 8-bit I/O cycle on the ISA bus is four bus clocks at 8.33 MHz plus the
 * command-delay wait states -- ~1 us, one PIT tick -- and it does NOT get
 * faster when the CPU does. That is why every DOS-era short delay is written
 * as a run of `IN`s against a port nobody wants the value of: the loop is
 * calibrated in BUS cycles, and a 286 and a 486 both take about a microsecond
 * per access.
 *
 * Charging those accesses at the instruction rate is WHAT BROKE THE ADLIB
 * PROBE, and through it the whole Sound Blaster path. Wolfenstein 3D's
 * SDL_DetectAdLib() starts timer 1 at preset FFh -- 80 us, 96 PIT ticks -- and
 * then waits by reading the FM status port ~135 times (id's alOut() alone
 * spends 6 reads after the address byte and 35 after the data byte, and the
 * detect adds a loop of 100 on top). On the real part that is ~135 us and the
 * flag is up. Charged as 135 ordinary instructions at ~5,500 kips it is 24 us,
 * the flag never comes up, WOLF3D and KEEN4 conclude "no AdLib", and WOLF3D's
 * SB probe is DOWNSTREAM of that conclusion -- which is the whole reason it
 * touched no 0x22x port at all (docs/03 4a/4e). MEASURED ON SILICON, so the
 * "silicon is slower, it should get there" prediction in 4e is now disproved
 * rather than outstanding: x86_opl_timer_expiry read 0 on the device too.
 *
 * WHY THIS IS THE OPL'S OWN CLOCK AND NOT THE MACHINE'S. Charging every port
 * access into pit_now is the more general model and it was measured: it is
 * physically right, costs nothing on the non-I/O path, and moves the machine's
 * clock by +11% on WOLF3D (1.16 M of 10.4 M ticks over 48 M instructions),
 * because a retrace spin on 0x3DA really does cost bus time. An 11% faster
 * clock retimes every title's intro -- the WOLF3D golden lands on the title
 * screen instead of the credits -- so it is a MACHINE-PACING change that has
 * to be graded as one, not a rider on a sound fix. What the OPL timer needs is
 * only the time spent on ITS bus, so that is what it counts: the FM ports are
 * the ones the delay loop hammers, the timer runs off its own crystal, and no
 * other device's pacing moves at all.
 */
#ifndef X86_ISA_IO_TICKS
#define X86_ISA_IO_TICKS 1u
#endif
volatile uint32_t x86_io_isa_ticks;     /* bus ticks charged on the FM ports */

/* Game-port accesses. Reads are the interesting number -- WOLF3D issues 2.35 M
   of them -- and writes say whether the title is calibrating axes (it will not
   get anywhere; nothing is attached) or only reading the button bits. */

/* Per-channel counter state. Channel 1 (DRAM refresh) is carried so the array
   indexes by channel number and nothing has to remember that 2 is really 1. */
static uint32_t pit_ch_start[3];    /* pit_rt when the count was loaded    */
static uint16_t pit_ch_latch[3];    /* the frozen count from OUT 43h,xx00b */
static uint8_t  pit_ch_latched[3];  /* a latch is pending                  */
static uint8_t  pit_ch_rdphase[3];  /* lo/hi READ phase (its own, not the
                                       write phase -- a guest may be part way
                                       through a write pair and still latch) */
/*
 * A BOOTED MACHINE, not a blank one. These defaults are load-bearing: a guest
 * that never writes a control word -- Alley Cat reads port 0x40 six million
 * times in one run and programs it never -- still expects the counter the BIOS
 * left running. Zeroed, x86_pit_ch_mode[0] would be mode 0, the one-shot: the
 * count would reach terminal count after one period and read 0 forever after,
 * which is a clock that stopped rather than one that never started, and just
 * as useless. Channel 0 is mode 3 at 65536, channel 1 is the mode 2 refresh
 * counter, and channel 2 is stopped because its gate is (port 0x61 bit 0).
 */
uint8_t  x86_pit_ch_mode[3] = { 3, 2, 3 };   /* main.c: mode 0 is a one-shot IRQ */
static uint8_t  pit_ch_running[3] = { 1, 1, 0 };
static uint16_t pit_ch_frozen[3]  = { 0xFFFF, 0xFFFF, 0xFFFF };

static uint32_t pit_ch_reload(unsigned ch)
{
    if (ch == 0)
        return x86_io.pit0_reload ? x86_io.pit0_reload : 65536u;
    return x86_io.pit2_reload ? x86_io.pit2_reload : 65536u;
}

/*
 * The counter as the guest would read it right now.
 *
 * Modes 0 and 1 are one-shots: they are not RELOADED at terminal count, but
 * the count keeps running down through zero (see below). Everything else is treated as
 * periodic (mode 2/3), which is what a divisor is for -- the count wraps back
 * to the reload value and keeps going.
 *
 * THE RANGE IS R-1 DOWN TO 0, not R down to 1, and that is not a rounding
 * choice. A reload of 0 means 65536, so "R" is 0x0000 in sixteen bits -- and
 * a guest that latches immediately after loading the count would read 0x0000
 * and then, a few instructions later, 0xFC9A. To software the counter appears
 * to have jumped UP by 64666, which is precisely the "counter going backwards"
 * a Zen Timer cannot survive. The part loads the count on the first CLK after
 * the write and the first value software can observe is already one below it,
 * so R-1 is both what hardware shows and the value that has no wrap artefact.
 */
static uint16_t pit_count(unsigned ch)
{
    uint32_t R = pit_ch_reload(ch);

    if (!pit_ch_running[ch])
        return pit_ch_frozen[ch];

    uint32_t el = pit_rt - pit_ch_start[ch];
    if (x86_pit_ch_mode[ch] == 0 || x86_pit_ch_mode[ch] == 1) {
        /* THE COUNT DOES NOT STOP AT TERMINAL COUNT. OUT changes there and
           no further interrupt comes, but the 8254's counting element keeps
           decrementing: 0, then 0xFFFF, and on down, with no reload. It used
           to read 0 for ever, and a delay loop that subtracts two reads of a
           channel left in mode 0 never ended: Pinball Dreams 2 runs its
           INT 08h off mode 0 one-shots, and its Adlib driver waits, with
           interrupts off, for the count to fall 3050 -- the title hung on
           reaching the table (console, 2026-11-10). Its scheduler's later
           entries also read the count past zero to subtract the overshoot. */
        return (uint16_t)((R - 1u) - el);
    }
    return (uint16_t)((R - 1u) - (el % R));
}

/* The channel's output pin: high for the first half in mode 3, low until the end in
   modes 0 and 1, high in the others (their low pulse is one clock long). */
X86_UC_TEXT(pit_out) static unsigned pit_out(unsigned ch)
{
    const unsigned mode = x86_pit_ch_mode[ch];
    if (mode == 3u)
        return pit_count(ch) >= (pit_ch_reload(ch) >> 1);
    return mode > 1u || pit_rt - pit_ch_start[ch] >= pit_ch_reload(ch);
}

/* A completed count load restarts the channel. */
static void pit_ch_loaded(unsigned ch)
{
    x86_pit_sync();
    pit_ch_start[ch] = pit_rt;
    pit_ch_frozen[ch] = (uint16_t)((pit_ch_reload(ch) - 1u) & 0xFFFFu);
    pit_ch_running[ch] = (ch == 2) ? (uint8_t)(x86_io.port61 & 1u) : 1u;
}

static uint8_t pit_ch_status[3];       /* latched by a read-back, 0 = none */

static uint32_t pit_read_data(unsigned ch)
{
    x86_pit_sync();
    if (pit_ch_status[ch]) {
        const uint8_t st = pit_ch_status[ch];
        pit_ch_status[ch] = 0;
        return st;
    }
    if (ch == 1u)                      /* memory refresh: 18 clocks, over and over */
        return 17u - pit_rt % 18u;
    uint16_t c = pit_ch_latched[ch] ? pit_ch_latch[ch] : pit_count(ch);
    uint8_t acc = (ch == 0) ? x86_io.pit0_access : x86_io.pit2_access;
    uint8_t v;
    int done;

    if (acc == 1) {
        v = (uint8_t)(c & 0xFFu); done = 1;
    } else if (acc == 2) {
        v = (uint8_t)(c >> 8); done = 1;
    } else if (!pit_ch_rdphase[ch]) {
        v = (uint8_t)(c & 0xFFu); pit_ch_rdphase[ch] = 1; done = 0;
    } else {
        v = (uint8_t)(c >> 8); pit_ch_rdphase[ch] = 0; done = 1;
    }
    if (done)
        pit_ch_latched[ch] = 0;
    return v;
}

/* Channel 2's gate, driven by port 0x61 bit 0. A rising edge restarts the
   count (which is what a real 8253 does in the modes a speaker uses); a
   falling edge freezes it where it stands, so a guest that gates the channel
   off and reads it back sees a stable value rather than a running one. */
static void pit_ch2_gate(unsigned on)
{
    on = on ? 1u : 0u;
    if (on == pit_ch_running[2])
        return;
    x86_pit_sync();
    if (on) {
        pit_ch_start[2] = pit_rt;
        pit_ch_running[2] = 1;
    } else {
        pit_ch_frozen[2] = pit_count(2);
        pit_ch_running[2] = 0;
    }
}

/*
 * The 8259A, as far as a READ of it is concerned.
 *
 * This is the other half of the 65535 story and, on its own, the whole of it.
 * PZTimerOff decides whether the timed interval OVERFLOWED by asking the PIC
 * whether IRQ 0 is pending: `OUT 20h,0Ah` selects the Interrupt Request
 * register and `IN AL,20h` reads it (PZTIMER.ASM:238-247). Port 0x20 was not
 * in the read switch, so it floated to 0xFF, bit 0 came back set, and
 * PZTimerCount() took its overflow path and returned 0xFFFFFFFF
 * (PZTIMER.ASM:488-493) -- which TOPBENCH stores into a `word`
 * (TOPB_DAT.PAS:31-35) and prints as 65535, for every suite, always.
 *
 * The IMR at 0x21 is stored and returned for a different reason: code that
 * saves the mask, masks an IRQ and restores it reads 0x21 first, and 0xFF told
 * it every line was already masked -- which it then wrote back. It is NOT
 * enforced here; delivery is still the one-deep hard_int_pending slot.
 */
static uint8_t pic_ocw3_read = 2;   /* 2 = IRR, 3 = ISR */
static uint8_t pic_imr = 0xB8;      /* the mask a booted PC/AT BIOS leaves  */
static uint8_t pic_imr2 = 0xFF;     /* the SLAVE's, stored and read back    */
/* The two 8259s' VECTOR BASES (ICW2). The rest of the core raises IRQs by
   their AT vectors (08h-0Fh, 70h-77h); .handle_pit_or_irq moves them by
   cpu->pic_delta at delivery, so a guest that reprograms the PICs -- a DOS
   extender entering protected mode, where 08h-0Fh are CPU exceptions -- gets
   its IRQs where it put them. pic_icw counts the ICW2..ICW4 writes still owed
   after an ICW1, during which the data port is NOT the mask. */
static uint8_t pic_icw[2], pic_icw1[2];
static const uint8_t pic_at_base[2] = { 0x08, 0x70 };

/* One write to a PIC's DATA port while its initialisation is in progress. */
X86_UC_TEXT(pic_icw_write) static void pic_icw_write(unsigned n, uint32_t value)
{
    unsigned left = pic_icw[n];
    unsigned need3 = !(pic_icw1[n] & 2u), need4 = pic_icw1[n] & 1u;
    unsigned total = 1u + need3 + need4, k = total - left;   /* 0 = ICW2 */
    if (k == 0)
        cpu_state_ptr->pic_delta[n] = (uint8_t)((value & 0xF8u) - pic_at_base[n]);
    pic_icw[n] = (uint8_t)(left - 1u);
}

/* INT 15h AH=89h programs the PICs the way the BIOS would. */
X86_UC_TEXT(x86_pic_set_bases) void x86_pic_set_bases(uint8_t master, uint8_t slave)
{
    cpu_state_ptr->pic_delta[0] = (uint8_t)((master & 0xF8u) - pic_at_base[0]);
    cpu_state_ptr->pic_delta[1] = (uint8_t)((slave & 0xF8u) - pic_at_base[1]);
}
/* The 8259's in-service register. Levels 0 (timer), 1 (keyboard) and 5 (Sound
   Blaster) are tracked. A non-specific EOI clears the HIGHEST-PRIORITY set bit
   -- the lowest-numbered one -- exactly as the chip does, so a timer handler's
   EOI cannot release the keyboard. Levels 0 and 1 are set when the frame loop
   arms the interrupt (x86_pic_mark_in_service / x86_kbd_raise_irq) and the
   BIOS HLE stubs clear their own level, because a real BIOS handler EOIs. */
static uint8_t pic_isr;

static uint32_t sb_tick_n;              /* timer ticks handed over: sb_ticked() */
void x86_pic_mark_in_service(unsigned level) { pic_isr |= (uint8_t)(1u << level); sb_tick_n += !level; }
void x86_pic_eoi_level(unsigned level)       { pic_isr &= (uint8_t)~(1u << level); }
int  x86_pic_in_service(unsigned level)       { return (pic_isr >> level) & 1u; }

/* A NON-SPECIFIC EOI: the highest-priority level the CPU has actually TAKEN.
   A level armed into the one-deep slot is marked in service early (see the
   port 0x20 arm), so it is skipped here -- on the chip it is only requested
   until INTA. Shared by the guest's OUT 20h,20h and the BIOS INT 08h stub,
   which must not differ: the stub clearing level 0 outright took the bit of
   a tick ARMED behind it (DMX chains its 140 Hz handler to the BIOS's every
   eighth tick, under DOS/16M), that tick then reached DOS/16M's vector-8
   dispatcher with the ISR reading 0, was taken for a CPU exception with an
   error code, and its frame was unwound four bytes off: #GP at the IRETD
   (Doom, I_StartupTimer, gwemu 2026-11-07). */
/* Set by an EOI that found NO level taken while channel 0 is a one-shot, and
   cleared by the next channel 0 load: no IRQ 0 in between. See below. */
uint8_t x86_oneshot_block;

X86_UC_TEXT(x86_pic_eoi_nonspecific) void x86_pic_eoi_nonspecific(void)
{
    uint8_t eff = pic_isr;
    switch (cpu_state_ptr->hard_int_pending) {
    case 0x08u: eff &= (uint8_t)~0x01u; break;
    case 0x09u: eff &= (uint8_t)~0x02u; break;
    case 0x0Du: eff &= (uint8_t)~0x20u; break;
    case 0x70u: eff &= (uint8_t)~0x04u; break;
    default: break;
    }
    /* AN EOI WITH NOTHING IN SERVICE IS A HANDLER SOMEBODY CALLED. Pinball
       Fantasies' driver watches for its raster IRQ 0: when the retrace has
       come and INT 08h has not run, its main loop issues `int 8` itself
       (driver:02D7). The handler sends its EOI first and re-enables
       interrupts -- and our real IRQ 0 for the same event, armed a few
       hundred instructions late, was taken right there, inside it: the
       handler ran twice for one event, its pointer left the event table and
       the next interrupt called a null handler (console, 2026-11-24: the
       pointer sampled at every entry read 6F09, 6F09, 6F1B on all four dead
       launches). A real 8259 has the same race and a real PC never loses it,
       because there the IRQ is microseconds late, not hundreds of
       instructions. So: the one-shot the game has just serviced by hand is
       not delivered as well; the handler's own load starts the next. */
    if (!eff && x86_pit_ch_mode[0] == 0u) {
        x86_oneshot_block = 1;
        if (cpu_state_ptr->hard_int_pending == 0x08u) {
            cpu_state_ptr->hard_int_pending = 0;
            pic_isr &= (uint8_t)~0x01u;
            pit_irq_armed = 0;
        }
    }
    pic_isr &= (uint8_t)~(eff & (uint8_t)(0u - eff));
}

static uint8_t sb_irq_pending_line(void);   /* the SB's line; see the sound block */
static uint8_t pic_isr_bits(void);

static uint32_t pic_read_irr(void)
{
    uint32_t pending = cpu_state_ptr->hard_int_pending;
    uint32_t r = 0;
    if (pending == 0x08u) r |= 1u;
    if (pending == 0x09u) r |= 2u;
    /* IRQ 5 is REQUESTED while the Sound Blaster's line is up and the interrupt
       has not yet been taken. A driver's handler reads the IRR to decide whose
       interrupt this was when several devices share a level. */
    if (sb_irq_pending_line() && !(pic_isr_bits() & 0x20u)) r |= 0x20u;
    return r;
}

/*
 * Every port access, as (dir << 28) | (port << 12) | count, with the byte in
 * the low 12 bits of the NEXT word. dir 1 = IN, 2 = OUT.
 *
 * Consecutive accesses to the SAME port in the same direction are COALESCED
 * into one slot with a count, which is the only thing that makes a 32-slot
 * ring useful here: a mode-13h palette upload is 768 consecutive writes to
 * 0x3C9 and would otherwise flush every other port out of the log. What the
 * log is for is the SHAPE of a guest's hardware conversation -- which register
 * files it programs and in what order -- and that is exactly what coalescing
 * preserves. x86_spk_log answers a different question (the tone) and stays.
 *
 * scripts/probe.py --io-log
 */
#ifndef X86_IO_LOG_SLOTS
/* 32 -> 16 (2026-10-24): RAM_EMU for the PIT phase; 16 -> 8 (2026-11-03): the
   SB ring; 8 -> 4 -> 2 (2026-11-04): the AHB reserve, the partial disk cache;
   2 -> 0 (2026-12-03): OFF by default. Two runs had stopped being a
   diagnostic, and the 132 bytes it cost on every IN and OUT paid for
   `[video] vga_stride`. A diagnostic build turns it on:
   make -f Makefile.core pack EXTRA_CFLAGS=-DX86_IO_LOG_SLOTS=512 */
#define X86_IO_LOG_SLOTS 0
#endif
#if X86_IO_LOG_SLOTS
volatile uint32_t x86_io_log[X86_IO_LOG_SLOTS * 2];
/* The ring's length, published so the decoder follows a diagnostic build
   (EXTRA_CFLAGS=-DX86_IO_LOG_SLOTS=512) instead of assuming 16. */
/* Nothing in the core reads it, so --gc-sections dropped it and the decoder
   fell back to 16 -- reading 14 slots of whatever follows a 2-slot ring, which
   is the garbage --io-log printed. `.keep.*` is KEEP()t in dos_core.ld. */
__attribute__((used, section(".keep.x86_io_log_slots")))
const uint32_t x86_io_log_slots = X86_IO_LOG_SLOTS;
volatile uint32_t x86_io_log_idx = 0;
volatile uint32_t x86_io_log_total = 0;

static void io_log(unsigned dir, uint32_t port, uint32_t value)
{
    x86_io_log_total++;
    unsigned prev = (x86_io_log_idx - 1u) & (X86_IO_LOG_SLOTS - 1u);
    uint32_t head = x86_io_log[prev * 2];
    if (x86_io_log_idx && (head >> 28) == dir &&
        ((head >> 12) & 0xFFFFu) == port && (head & 0xFFFu) != 0xFFFu) {
        x86_io_log[prev * 2] = head + 1u;       /* same port again: just count */
        x86_io_log[prev * 2 + 1] = value & 0xFFFu;
        return;
    }
    unsigned slot = x86_io_log_idx & (X86_IO_LOG_SLOTS - 1u);
    x86_io_log[slot * 2] = (dir << 28) | ((port & 0xFFFFu) << 12) | 1u;
    x86_io_log[slot * 2 + 1] = value & 0xFFFu;
    x86_io_log_idx++;
}
#else
#define io_log(dir, port, value) ((void)0)
#endif


/* ---------------------------------------------------------------------------
 * The VGA register FILES: CRTC, Sequencer, Graphics Controller, Attribute.
 *
 * These were not modelled at all -- writes vanished and reads fell through to
 * the 0xFF default. That is not a missing feature a guest degrades around, it
 * is a missing DEVICE, and the way a DOS program finds its display is to WRITE
 * a register and READ IT BACK. WOLF3D does exactly that: `OUT 3D4,0F / OUT
 * 3D5,66 / IN 3D5` and then the same against the mono alias 3B4/3B5
 * (measured, x86_io_log). Both readbacks came back 0xFF, its detection
 * concluded nothing was there, and the engine walked off into its own heap and
 * halted on 0xFF filler -- three subsystems away from anything that looked
 * like video.
 *
 * So this is deliberately a STORE, not an emulation: index latch plus an array
 * per file, written and read back faithfully. That is the whole contract a
 * detection probe tests, and it is honest about what it is -- nothing here
 * changes what the renderer draws. Unchained (Mode Y) addressing, the CRTC
 * start address at 0x0C/0x0D and split-screen still do nothing; they now do
 * nothing VISIBLY, with the values a probe can read, instead of invisibly.
 *
 * 0x3B4/0x3B5 is the mono alias of the CRTC pair and reaches the same file:
 * on a real card the Misc Output register's bit 0 selects which address the
 * CRTC decodes, and a program that probes both must see one of them answer.
 */
/* The 0x3DA beam, in 1.193182 MHz PIT ticks: a 70 Hz frame, a 31.47 kHz line,
   vertical retrace over the last sixteenth of the frame (~0.9 ms) and the
   horizontal blank over the last ~5 us of each line. */
#define VGA_FRAME_TICKS_70  17045u
/* The frame, settable per title (`[video] vga_hz`, x86_vga_set_hz). */
static uint32_t vga_frame_ticks = VGA_FRAME_TICKS_70;
#define VGA_FRAME_TICKS     vga_frame_ticks
#define VGA_VBLANK_TICKS    (VGA_FRAME_TICKS / 16u)     /* retrace to the first line */
#define VGA_FRONT_TICKS     (12u * 38u)                 /* the last line to the retrace */
/* How long the retrace BIT stays up. On a VGA it is two lines, 64 us, and the rest of
   the blanking shows in bit 0 alone. A loop that waits only for "bit up" and does its
   turn in less than the bit lasts runs several times a frame: Supaplex's menu pointer
   went 3.6 times too fast with the whole blanking for a retrace.
   THE 64 us COUNT FROM THE GUEST'S FIRST LOOK IN THE BLANKING. An interrupt that mixes
   sound can last longer than the bit, and a loop waiting for it would lose a whole frame.
   Console, Epic Pinball, pictures in 10 s: 604, 660, 647 without this, 660, 660, 661, 648
   with it, 661, 667, 658 in v0.7.1. The 604 was seen once; its cause was not proved. */
#define VGA_VRETRACE_TICKS  76u
static uint32_t vga_vr_frame, vga_vr_from;  /* the frame of that look, and how far into the blanking */

/* Lines of guest time since 0x3DA last read "in vertical retrace": on the same
   clock the hblank bit runs on, so it is what a guest counting hblanks counts. */
static uint32_t vga_retrace_seen;
__attribute__((section(".itcram_hot.vga_lines"), noinline)) uint32_t x86_vga_lines_since_retrace(void)
{
    return (uint32_t)(x86_pit_ticks() - vga_retrace_seen) / 38u;   /* VGA_LINE_TICKS */
}

static uint8_t vga_hz_own;                  /* the title's file says the rate */
void x86_vga_set_hz(unsigned hz)
{
    vga_hz_own = hz >= 50u && hz <= 75u;
    if (vga_hz_own)
        vga_frame_ticks = hz == 70u ? VGA_FRAME_TICKS_70 : 1193182u / hz;
}

/* `vsync_lock` (x86_settings.h): real-time PIT ticks from now to the END of
   the next vertical retrace, 1..VGA_FRAME_TICKS, and the frame length. The
   frame loop sizes a paced slice to land there, so every iteration closes on
   the same beam phase however its slices were cut short. Syncs pit_rt. */
/* `vsync_lock = 3`: aim this many 64ths of a frame BEFORE the end of the
   retrace. A title that erases and redraws its sprites in place right after
   the retrace (Pinball Fantasies: its stores fall in 60..14 and 26..36 of 64,
   none in 38..59) is otherwise painted at the one moment its ball is gone --
   the owner's photo of the left flipper, 2026-11-30. */
X86_UC_BSS(x86_vga_lock_early) uint8_t x86_vga_lock_early;

/*
 * 0Dh DRAWN IN THE OPEN (`vsync_lock = 3` with `retrace_skip`). Pinball
 * Illusions' credits move the display start right after the retrace and THEN
 * draw into the page they have just shown -- a row of cubes, the text, the
 * frame round it -- until .57 to .93 of the frame, and wait for the next
 * retrace. A paint at .78 found the text missing or in two places (the owner's
 * video, 2026-12-27). The end of the wait for the retrace opens a picture (it
 * draws before it writes the start: one capture in four on the console), the start
 * pair too, and the next wait closes it: a paint waits for the close, and the
 * slice aims at the retrace itself (LOCK_EARLY_0D). At most three paints running
 * are held, so a
 * title that never waits this way is still shown, and none with two buffers
 * (frame_owes_paint()): the older picture would come back. Not under
 * `vsync_lock = 4` (x86_vga_hold_0d, set by src/main.c): Pinball Dreams' ball
 * is timed on its own phase.
 *
 * AND THE START IT SHOWS IS THE ONE BEFORE (2026-12-28). A VGA takes the start at
 * the retrace, and these are written just after it: they are the NEXT picture's, and
 * what the title has just drawn is in the one on the glass. Read from the register,
 * the text came 32 pixels to the left and without the frame's top line in two
 * pictures of three (memory dumped at every wait, gwemu). A picture it has not ready
 * writes the same start again and leaves the text where it was: still the one before.
 * Four paints without a new start and the register is right again (x86_vga_crtc_start()).
 */
#define LOCK_EARLY_0D 6u
extern uint8_t x86_video_mode_byte;
X86_UC_BSS(x86_vga_hold_0d) uint8_t x86_vga_hold_0d;
X86_UC_BSS(x86_vga_drawing) static uint8_t x86_vga_drawing;
X86_UC_BSS(ega_held) static uint8_t ega_held;
X86_UC_BSS(ega_same) static uint8_t ega_same;                /* paints since the start moved */
X86_UC_BSS(ega_before) static uint16_t ega_before;           /* the start before this one */
X86_UC_BSS(ega_now) static uint16_t ega_now;

int x86_vga_ega_unfinished(void)
{
    if (x86_vga_hold_0d && x86_video_mode_byte == 0x0Du && x86_retrace_skip
        && x86_vga_drawing && ega_held < 3u) {
        ega_held++;
        return 1;
    }
    ega_held = 0;
    if (ega_same < 5u)
        ega_same++;
    return 0;
}

/*
 * `vsync_lock = 1` in Mode Y: HALF A FRAME before the end. Pinball Illusions' table
 * redraws its ball in place at both ends of the frame and at no fixed point: at
 * 14/64 (2026-12-28, morning) one picture in fifteen had it gone or in vertical
 * stripes, a plane or two of the four written (the owner's video). Every paint
 * hashed, ball in the launcher, console: 28 % wrong with the slice aimed 6/64
 * before the end, 20 % at 10, 9 % at 14, 6 to 7 % at 18 and 22, 0 of 507 at 26..38,
 * 1 % at 42, 13 % at 46, 10 % at 50. Waiting for the title's own wait for the
 * retrace is no better (34 %): it has already erased the ball by then.
 */
#define LOCK_EARLY_MODEY 32u

uint32_t x86_vga_ticks_to_frame_end(uint32_t *frame)
{
    uint32_t early = x86_vga_lock_early;

    if (x86_vga_hold_0d && x86_video_mode_byte == 0x0Du && x86_retrace_skip)
        early = LOCK_EARLY_0D;
    else if (!early && x86_vga_is_unchained())
        early = LOCK_EARLY_MODEY;
    x86_pit_sync();
    *frame = VGA_FRAME_TICKS;
    return VGA_FRAME_TICKS - (pit_rt + early * (VGA_FRAME_TICKS / 64u)) % VGA_FRAME_TICKS;
}

/*
 * `[video] retrace_skip` (x86_settings.h): a guest spinning on the vertical
 * retrace bit is fast-forwarded to the edge it waits for, instead of paying
 * for every turn of the loop. Pinball Dreams 2's INT 08h waits for the retrace
 * START inside the handler, interrupts on, for ~70% of each frame (measured on
 * silicon 2026-11-10): at a paced 1000 kips that left its game ~4,300
 * instructions a frame, and no affordable rate gave it a 386's ~19,500.
 *
 * ONLY the exact loop `in al,dx / test al,8 (or and al,8) / jz|jnz back` --
 * read off the bytes after the IN, through the opcode granule's code_k -- so
 * a loop counting HORIZONTAL blanks (Pinball Fantasies' raster calibration,
 * Keen's hblank waits) is never touched.
 *
 * The skip CONSUMES the instructions the loop would have run, from
 * pit_counter, exactly as if they had executed: x86_pit_sync() then advances
 * every clock that hangs off it (PIT counters, the beam, OPL timers, speaker
 * stamps) together, and the frame loop sees its budget spent. It never goes
 * past the next planned stop (pit_counter is left at 1 at least), so an IRQ
 * or a sub-slice end lands exactly where it would have. Paced only: at Max
 * the real-time clock IS the measured instruction rate, so instructions that
 * were never run would inflate it.
 */
X86_UC_BSS(x86_retrace_skip) volatile uint32_t x86_retrace_skip;

X86_UC_TEXT(retrace_skip_run) static void retrace_skip_run(void)
{
    if (!x86_pit_kips || !x86_pit_rt_kips)
        return;                                   /* Max: see above */
    const uint8_t *p = (const uint8_t *)x86_fold_ptr(cpu_state_ptr->io_eip,
                                                     cpu_state_ptr->code_k);
    uint32_t loop;
    __builtin_memcpy(&loop, p + 1, 4);            /* 08 74|75 FB */
    if ((p[0] != 0xA8u && p[0] != 0x24u) || ((loop ^ 0xFB7408u) & 0xFFFEFFu))
        return;                                   /* not THE retrace spin */
    const uint32_t starts = !(loop & 0x100u);     /* jz waits for the START, jnz for the END */
    if (starts)
        x86_vga_drawing = 0;                      /* x86_vga_ega_unfinished() */
    uint32_t cnt = cpu_state_ptr->pit_counter;
    if (cnt <= 1u)
        return;                                   /* a stop is due now */
    x86_pit_sync();
    uint32_t frame = VGA_FRAME_TICKS;
    uint32_t vr0 = frame - VGA_VBLANK_TICKS;
    uint32_t pos = pit_rt % frame;
    uint32_t up = vr0 + vga_vr_from;
    if (pos >= vr0 && pit_rt / frame != vga_vr_frame)
        return;                                   /* this read is the first look: the bit is up */
    if ((pos - up < VGA_VRETRACE_TICKS) == starts)
        return;                                   /* what it waits for is here */
    int32_t ticks = (int32_t)((starts ? vr0 : up + VGA_VRETRACE_TICKS) - pos);
    if (ticks < 0)
        ticks += (int32_t)frame;
    /* pit_rt runs 1193 ticks per x86_pit_rt_kips instructions; rounded UP so
       the next read is past the edge. ticks <= 23,864 and kips <= 100,000
       keep this in 32 bits. */
    uint32_t k = ((uint32_t)ticks * x86_pit_rt_kips + 1192u) / 1193u;
    if (k > cnt - 1u)
        k = cnt - 1u;
    cpu_state_ptr->pit_counter = cnt - k;
}
/*
 * THE WAIT-FOR-AN-INTERRUPT SPIN (2026-11-20), retrace_skip's sibling.
 *
 *     c6 06 c4 87 00    mov  byte [87c4h], 0
 *     f6 06 c4 87 ff    test byte [87c4h], 0ffh     <- lin
 *     74 f9             jz   $-5
 *
 * Pinball Dreams 2's main loop parks here until its timer ISR sets the byte.
 * Measured on the console (X86_PROFILE, on the table, cycles = 1800): F6 and
 * 74 are 5.5 M and 6.1 M of 33.7 M instructions in 20 s, 28% of the guest's
 * cycles -- the title has processor to spare and the host spends it spinning,
 * then drops 2-4% of its frames.
 *
 * Nothing in the loop has a side effect and only an INTERRUPT can end it, and
 * interrupts are delivered at the slice's planned stops. So the rest of the
 * run is taken off pit_counter exactly as retrace_skip_run() does: guest time
 * moves, every clock with it, and no host time is spent. Called by
 * L(JCC_TAKEN) (cpu_exec_handlers.S) for a short jump back by exactly seven
 * bytes under 16-bit addressing; `lin` is where it landed.
 *
 * The same switch as the retrace spin (`[video] retrace_skip`), paced titles
 * only. Accepts TEST m8,imm8 (F6 06) and CMP m8,imm8 (80 3E) under JZ or JNZ.
 */
X86_UC_BSS(x86_idle_skips) volatile uint32_t x86_idle_skips;
X86_UC_BSS(x86_idle_skip_insns) volatile uint32_t x86_idle_skip_insns;

void x86_idle_spin(uint32_t lin)
{
    if (!x86_retrace_skip || !x86_pit_kips || !x86_pit_rt_kips)
        return;
    /* The jump is at lin+5 and code_k is ITS granule's k, unless the dispatch
       staged it (granule offset > 0xFF0): keep all seven bytes below that. */
    if ((lin & 0xFFFu) > 0xFEBu)
        return;
    /* The caller has already turned R10 into the linear EIP (code_k is 0 by
       then), so fold `lin` here. Plain RAM or a flash page read in place; an
       unmapped page or the aperture is simply not this loop. */
    uint32_t hp = lin + guest_page_table_ptr[(lin >> FOLD_SHIFT) & 0xFFFu];
    if (hp >= 0x80000000u && (hp < 0x90000000u || hp >= 0xA0000000u))
        return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)hp;
    if (!(((p[0] == 0xF6u && p[1] == 0x06u) || (p[0] == 0x80u && p[1] == 0x3Eu))
          && (p[5] == 0x74u || p[5] == 0x75u) && p[6] == 0xF9u))
        return;
    uint32_t cnt = cpu_state_ptr->pit_counter;
    if (cnt <= 3u)
        return;                                   /* a stop is due now */
    uint32_t k = (cnt - 1u) & ~1u;                /* whole passes of the loop */
    cpu_state_ptr->pit_counter = cnt - k;
    x86_idle_skips++;
    x86_idle_skip_insns += k;
}

/*
 * A MIXER'S UNROLLED LOOP, ALL BUT ITS LAST TURN AT ONCE.
 *
 * Jazz Jackrabbit running through a level spends 20% of the wall (console, PC
 * and EIP samples, 2026-12-27) in Epic's sound system: five little bodies, each
 * written out 32 times and closed by a jump back over all of them.
 *
 *   0  mov bl,es:[si] / mov ax,[ebx+ebx] / add [di],ax / add edi,edx / adc esi,ebp
 *   1  ... / add [di],ax / add [di+2],ax / ...       both sides alike
 *   2  ... / add [di],ax / sub [di+2],ax / ...       "surround"
 *   3  ... / mov cl,bl / ... / mov ax,[ecx+ecx] / add [di+2],ax / ...
 *   4  mov bx,[si] / mov al,[bx+table] / mov [di],al / inc di / add si,2
 *
 * Called for a taken near Jcc of 16-bit code that goes back 384 bytes or more
 * (.op_0f_jcc_rel32); `lin` is where it lands, and what comes back is where to
 * go on. It is the guest's own code that is read, every byte, every time: only
 * copies of the first body are done here, each instruction of them charged to
 * pit_counter as if it had run. The LAST copy is left to the interpreter, and
 * with it the flags: no body reads them before it has set them all.
 *
 * Plain RAM, and flash pages read in place. Anything else -- a page that is not
 * there, the aperture, an access across a page or the segment's end -- stops it
 * at that body with nothing of it done, and the interpreter goes on from there.
 */
volatile uint32_t x86_unrolled_off;     /* the tests': 1 = the interpreter does it all */
X86_UC_BSS(x86_unrolled_insns) volatile uint32_t x86_unrolled_insns;

typedef struct { uint32_t tag, k; } unr_win_t;      /* one page, resolved */
typedef uint32_t __attribute__((may_alias, aligned(1))) unr_u32;
typedef uint16_t __attribute__((may_alias, aligned(1))) unr_u16;

static __attribute__((noinline)) int unr_fill(unr_win_t *w, uint32_t lin, uint32_t top)
{
    const uint32_t k = guest_page_table_ptr[(lin >> FOLD_SHIFT) & 0xFFFu], h = lin + k;
    if ((lin >> 24) || (h >= 0x80000000u && (h < 0x90000000u || h >= top)))
        return 0;
    w->tag = lin >> FOLD_SHIFT;
    w->k = k;
    return 1;
}
#define UNR_READ   0xA0000000u
#define UNR_WRITE  0x80000000u
/* `n` bytes at `lin`, all in one page, or out of the loop */
#define UNR_AT(p, w, lin, n, top) \
    do { const uint32_t l_ = (lin); \
         if ((l_ & 0xFFFu) > 0x1000u - (n) \
             || ((l_ >> FOLD_SHIFT) != (w).tag && !unr_fill(&(w), l_, top))) \
             goto out; \
         (p) = (void *)(uintptr_t)(l_ + (w).k); } while (0)

static const uint8_t unr_len[5] = { 15, 18, 18, 24, 12 }, unr_insns[5] = { 5, 6, 6, 8, 5 };
static const uint8_t unr_body[4][24] = {
    { 0x26,0x8A,0x1C, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x66,0x03,0xFA, 0x66,0x13,0xF5 },
    { 0x26,0x8A,0x1C, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x01,0x45,0x02, 0x66,0x03,0xFA, 0x66,0x13,0xF5 },
    { 0x26,0x8A,0x1C, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x29,0x45,0x02, 0x66,0x03,0xFA, 0x66,0x13,0xF5 },
    { 0x26,0x8A,0x1C, 0x8A,0xCB, 0x67,0x8B,0x04,0x1B, 0x01,0x05, 0x67,0x8B,0x04,0x09, 0x01,0x45,0x02,
      0x66,0x03,0xFA, 0x66,0x13,0xF5 },
};

/* How many of the first `bytes` bytes at `c` equal the ones `len` further on. */
static __attribute__((noinline)) uint32_t unr_match(const uint8_t *c, uint32_t len, uint32_t bytes)
{
    const uint8_t *p = c, *const e = c + (bytes & ~7u);
    while (p < e) {
        const unr_u32 *a = (const unr_u32 *)p, *b = (const unr_u32 *)(p + len);
        if ((a[0] ^ b[0]) | (a[1] ^ b[1]))
            break;
        p += 8;
    }
    while (p < c + bytes && *p == p[len])
        p++;
    return (uint32_t)(p - c);
}

__attribute__((optimize("Os"))) uint32_t x86_unrolled(uint32_t lin)
{
    X86CPUState *cpu = cpu_state_ptr;
    uint32_t *const r = cpu->regs;
    unr_win_t code = { ~0u, 0 }, src = code, tab = code, dst = code;
    const uint8_t *c;
    uint32_t kind, len, n, i = 0;

    if (x86_unrolled_off || (cpu->segs[X86_CPU_SEG_CS].flags & X86_DESC_D_FLAG))
        return lin;
    UNR_AT(c, code, lin, 48u, UNR_READ);
    switch (*(const unr_u32 *)c) {
    case 0x671C8A26u: kind = c[9] == 0x66u ? 0u : c[9] == 0x01u ? 1u : 2u; break;
    case 0x8A1C8A26u: kind = 3u; break;
    case 0x878A1C8Bu: kind = 4u; break;
    default: return lin;
    }
    len = unr_len[kind];
    if (kind == 4u ? (c[6] != 0x88u || c[7] != 0x05u || *(const unr_u32 *)(c + 8) != 0x02C68347u)
                   : memcmp(c, unr_body[kind], len) != 0)
        return lin;
    {   /* what is left of the run, of the page and of the segment */
        const uint32_t ip = (lin - cpu->segs[X86_CPU_SEG_CS].base) & 0xFFFFu;
        uint32_t room = 0x1000u - (lin & 0xFFFu);
        if (room > 0x10000u - ip)
            room = 0x10000u - ip;
        n = cpu->pit_counter ? (cpu->pit_counter - 1u) / unr_insns[kind] : 0u;
        if (n > room / len)
            n = room / len;
        if (n < 2u)
            return lin;
        n = unr_match(c, len, (n - 1u) * len) / len;    /* the last one is the interpreter's */
    }
    const uint32_t ds = cpu->segs[X86_CPU_SEG_DS].base, es = cpu->segs[X86_CPU_SEG_ES].base;
    uint32_t ax = r[0], cx = r[1], bx = r[3], si = r[6], di = r[7];
    const uint32_t dx = r[2], bp = r[5];

    if (kind == 4u) {
        const uint32_t disp = *(const unr_u16 *)(c + 4);
        for (; i < n; i++) {
            const unr_u16 *s;
            const uint8_t *t;
            uint8_t *d;
            if ((si & 0xFFFFu) == 0xFFFFu)
                break;
            UNR_AT(s, src, ds + (si & 0xFFFFu), 2u, UNR_READ);
            const uint32_t w = *s;
            UNR_AT(t, tab, ds + ((w + disp) & 0xFFFFu), 1u, UNR_READ);
            UNR_AT(d, dst, ds + (di & 0xFFFFu), 1u, UNR_WRITE);
            bx = (bx & 0xFFFF0000u) | w;
            ax = (ax & 0xFFFFFF00u) | *t;
            *d = (uint8_t)ax;
            di = (di & 0xFFFF0000u) | ((di + 1u) & 0xFFFFu);
            si = (si & 0xFFFF0000u) | ((si + 2u) & 0xFFFFu);
        }
    } else {
        for (; i < n; i++) {
            const uint8_t *s;
            const unr_u16 *t, *t2 = 0;
            unr_u16 *d;
            if ((di & 0xFFFFu) > 0xFFFCu)
                break;
            UNR_AT(s, src, es + (si & 0xFFFFu), 1u, UNR_READ);
            const uint32_t b = *s, nbx = (bx & 0xFFFFFF00u) | b, ncx = (cx & 0xFFFFFF00u) | b;
            UNR_AT(d, dst, ds + (di & 0xFFFFu), 4u, UNR_WRITE);
            if (kind == 3u) {
                unr_win_t two = tab;
                UNR_AT(t2, two, ds + 2u * ncx, 2u, UNR_READ);
            }
            UNR_AT(t, tab, ds + 2u * nbx, 2u, UNR_READ);
            uint32_t v = *t;
            d[0] = (uint16_t)(d[0] + v);
            if (kind == 1u) {
                d[1] = (uint16_t)(d[1] + v);
            } else if (kind == 2u) {
                d[1] = (uint16_t)(d[1] - v);
            } else if (kind == 3u) {
                v = *t2;
                d[1] = (uint16_t)(d[1] + v);
                cx = ncx;
            }
            bx = nbx;
            ax = (ax & 0xFFFF0000u) | v;
            di += dx;
            si += bp + (di < dx);
        }
    }
out:
    if (!i)
        return lin;
    r[0] = ax; r[1] = cx; r[3] = bx; r[6] = si; r[7] = di;
    n = i * unr_insns[kind];
    cpu->pit_counter -= n;
    x86_unrolled_insns += n;
    return lin + i * len;
}

#define VGA_LINE_TICKS      38u
#define VGA_HBLANK_TICKS    6u
#define VGA_CRTC_REGS  32
#define VGA_SEQ_REGS    8
#define VGA_GC_REGS    16
#define VGA_ATTR_REGS  32
/* THE LAST INDEX A PLAIN VGA HAS, in each group. A write past it goes nowhere and
   a read past it is 0: that is how a program finds out which SVGA it runs on. Ours
   kept them, so writing 20h to Graphics 0Fh and reading 20h back made an Ahead V5000
   of us -- Car and Driver then asked for its mode 61h (640x400x256), did not get it,
   and drew its two 640-pixel halves on alternate rows. And index 33h, which it tries
   for a Genoa, fell on 13h, the row pitch. */
#define VGA_CRTC_LAST  0x18u
#define VGA_SEQ_LAST   4u
#define VGA_GC_LAST    8u
#define VGA_ATTR_LAST  0x14u

static struct {
    uint8_t crtc[VGA_CRTC_REGS], crtc_idx;
    uint8_t seq[VGA_SEQ_REGS],   seq_idx;
    uint8_t gc[VGA_GC_REGS],     gc_idx;
    uint8_t attr[VGA_ATTR_REGS], attr_idx;
    uint8_t attr_flipflop;               /* 0 = next 0x3C0 write is the INDEX */
    uint8_t misc;
} vga_regs = { .misc = 0x67 };

/*
 * Misc Output bit 0 is the I/O ADDRESS SELECT, and it is not decoration: it
 * decides whether the CRTC answers at the colour addresses (0x3D4/0x3D5,
 * status 0x3DA) or the mono ones (0x3B4/0x3B5, status 0x3BA). A card decodes
 * ONE pair; the other is silent.
 *
 * That silence carries information, and answering both is worse than answering
 * neither. WOLF3D probes 0x3D5 and then 0x3B5 to decide which display it has;
 * with both replying it concluded MONO and then polled 0x3BA 32,000 times
 * waiting for a retrace on a card that is not there. Measured -- the first
 * version of this register file did exactly that.
 *
 * 0x67 is what a VGA BIOS leaves after a colour mode set, and it is the reset
 * value here so a guest that never writes 0x3C2 still sees a colour card.
 */
/* 480 lines (Misc Output bits 6-7, 12h and the 240-line Mode X) are 525 in all: 60 Hz. */
X86_UC_TEXT(vga_misc_write) static void vga_misc_write(uint8_t v)
{
    vga_regs.misc = v;
    if (!vga_hz_own)
        vga_frame_ticks = v >= 0xC0u ? 19907u : VGA_FRAME_TICKS_70;
}

static int vga_mono_decoded(void) { return (vga_regs.misc & 1u) == 0u; }

/*
 * The Attribute controller is one PORT for both halves, sequenced by a
 * flip-flop that a READ OF THE INPUT STATUS REGISTER (0x3DA) resets to
 * "index". A program that is interrupted mid-pair re-syncs by reading 0x3DA,
 * so the reset has to live in the 0x3DA path or the two halves swap roles
 * permanently and every subsequent write lands in the wrong register.
 */
void x86_vga_attr_reset_flipflop(void) { vga_regs.attr_flipflop = 0; }

/* The two switches that turn a VGA's screen off: b0 Clocking Mode bit 5, b1 the
   attribute index without bit 5. b7: a paint has already met it off
   (video_render_body()); turning anything on takes it down. */
uint8_t x86_vga_off;
void x86_vga_screen_off(unsigned bit, int off)
{
    x86_vga_off = (uint8_t)(off ? x86_vga_off | bit : x86_vga_off & 3u & ~bit);
}

/* ---------------------------------------------------------------------------
 * WHAT THE RENDERER AND THE PLANAR ADAPTER READ OUT OF THESE FILES.
 *
 * Accessors, not copies. The whole reason the register file is a faithful store
 * is that ONE place holds each value; a blit that kept its own idea of the row
 * pitch is how a write path and a renderer come to disagree about the same
 * screen (references/8086tiny/docs/video/11-ega-planar.md).
 */

/* Display start, CRTC 0x0C (high) / 0x0D (low), in PLANE OFFSETS. */
unsigned x86_vga_crtc_start(void)
{
    if (x86_vga_hold_0d && x86_video_mode_byte == 0x0Du && x86_retrace_skip && ega_same < 5u)
        return ega_before;                      /* LOCK_EARLY_0D */
    return ((unsigned)vga_regs.crtc[0x0C] << 8) | vga_regs.crtc[0x0D];
}

/*
 * ROW PITCH = 2 x CRTC OFFSET, because the Offset register counts WORDS.
 *
 * A real EGA BIOS writes 0x14 (20) for mode 0Dh and 0Dh is 40 bytes per plane
 * per row; it writes 0x28 (40) for a Mode Y page whose row is 80 plane offsets.
 * This has been got wrong before, in a way that was self-consistent (Offset as
 * BYTES in the C with a compensating value in the BIOS) and was settled only by
 * rendering a frame and looking at it -- an autocorrelation "measurement" had
 * confidently agreed with the mistake. See 11-ega-planar.md, "The Offset unit".
 *
 * A zero Offset would collapse the picture to one row, so a guest that never
 * programs it gets the mode's default rather than nothing; x86_vga_crtc_preset()
 * plants that at the mode set and this is the belt-and-braces half.
 */
unsigned x86_vga_row_pitch(void)
{
    unsigned off = vga_regs.crtc[0x13];
    return off ? off * 2u : 80u;
}

/*
 * WHICH BITS OF THE DISPLAY ADDRESS REACH THE MEMORY. CRTC Mode Control (17h)
 * bit 0 clear puts the row scan counter on bit 13 -- CGA's two banks. With one
 * scan line to a row that counter is always 0 and the picture wraps at 8 KB,
 * which Prehistorik 2 scrolls round (ega16_window, x86_video.c). A taller row
 * would interleave two banks instead; nothing seen does that in a planar mode,
 * and it is left alone.
 */
X86_UC_TEXT(x86_vga_display_mask) unsigned x86_vga_display_mask(void)
{
    return (vga_regs.crtc[0x17] & 1u) || (vga_regs.crtc[0x09] & 0x1Fu)
         ? 0xFFFFu : 0xDFFFu;
}

/*
 * PIXELS OF A 320-PIXEL ROW THE DISPLAY SHOWS: CRTC Horizontal Display End
 * (01h) + 1 characters. A title that scrolls sideways shows one character less
 * and draws the next column in the one that is not shown (Prehistorik 2's map,
 * 26h). Wider than the panel is the panel's width; under half of it is not a
 * picture but a register file halfway through being programmed.
 */
X86_UC_TEXT(x86_vga_display_width) unsigned x86_vga_display_width(void)
{
    unsigned w = 8u * (vga_regs.crtc[0x01] + 1u);

    return w < 160u || w > 320u ? 320u : w;
}

/* Where that picture starts: a title that narrows it brings the horizontal sync
   (04h, 2Bh in 0Dh) forward by half as much, and the monitor centres it --
   Pinball Illusions' menus, 304 pixels. Prehistorik 2 hides the column it is
   drawing with 01h alone, and stays at the left edge as on a monitor. */
X86_UC_TEXT(x86_vga_display_left) unsigned x86_vga_display_left(void)
{
    const unsigned sync = vga_regs.crtc[0x04], room = 320u - x86_vga_display_width();
    const unsigned left = sync && sync < 0x2Bu ? 8u * (0x2Bu - sync) : 0u;

    return left < room ? left : room;
}

/* Mode X WIDER than the panel: 336 pixels is Pinball Illusions' tables, whose
   right edge was never shown. Up to 400; 320 for anything else. */
X86_UC_TEXT(x86_vga_modex_cols) unsigned x86_vga_modex_cols(void)
{
    const unsigned w = 4u * (vga_regs.crtc[0x01] + 1u);

    return w < 320u || w > 400u ? 320u : w;
}

/*
 * MODE X: 240 ROWS AND THE SPLIT SCREEN.
 *
 * A title that reprograms the vertical timing for 480 scanlines (Vertical
 * Display End 0x1DF, bits 8/9 in Overflow 0x07) with every row scanned twice
 * is showing 320x240, which is exactly this panel -- Epic Pinball does, and
 * at 200 rows its bottom 40 were never shown. Anything else stays 200.
 *
 * Line Compare (0x18, bit 8 in 0x07 bit 4, bit 9 in 0x09 bit 6) is the
 * split screen: from that scanline down the card restarts at offset 0. Epic
 * keeps its dot-matrix score board there, under the scrolling table; without
 * it the board was drawn into the table and the table scrolled through it.
 */
static unsigned vga_scan_per_row(void)
{
    unsigned s = (vga_regs.crtc[0x09] & 0x1Fu) + 1u;
    return (vga_regs.crtc[0x09] & 0x80u) ? 2u * s : s;
}

/* Rows of picture the guest's vertical timing shows. Pinball Fantasies' tables
   are 350 (Vertical Display End 0x15D, no doubling): 317 of table over a
   33-row score board. */
unsigned x86_vga_guest_rows(void)
{
    unsigned ov = vga_regs.crtc[0x07];
    unsigned vde = vga_regs.crtc[0x12] | ((ov >> 1) & 1u) << 8
                 | ((ov >> 6) & 1u) << 9;
    /* Vertical Blank Start (0x15, bit 8 in 0x07 bit 3, bit 9 in 0x09 bit 5)
       ahead of the display end blanks the rest: The Incredible Machine keeps
       mode 12h's 480 lines and sets it to 399, a 640x400 picture with its
       second page at 0x8200 -- painted under the first one until this. */
    unsigned vbs = vga_regs.crtc[0x15] | ((ov >> 3) & 1u) << 8
                 | ((vga_regs.crtc[0x09] >> 5) & 1u) << 9;
    unsigned lines = vde + 1u;
    if (vbs && vbs < lines)
        lines = vbs;
    return lines / vga_scan_per_row();
}

/* Rows the PANEL gives the picture, in Mode X and in 0Dh: all 240 for a
   picture of 240 rows or more (a taller one is squashed into them by the
   blit), as many as it has from 200 up -- 224 in Pinball Illusions' menus. */
unsigned x86_vga_modex_rows(void)
{
    const unsigned rows = x86_vga_guest_rows();

    return rows >= 240u ? 240u : rows > 200u ? rows : 200u;
}

unsigned x86_vga_split_row(void)
{
    unsigned lc = vga_regs.crtc[0x18] | ((vga_regs.crtc[0x07] >> 4) & 1u) << 8
                | ((vga_regs.crtc[0x09] >> 6) & 1u) << 9;
    unsigned row = (lc + 1u) / vga_scan_per_row();
    unsigned rows = x86_vga_guest_rows();
    if (rows < 200u)
        rows = 200u;
    return row < rows ? row : 0xFFFFu;
}

/* THE UNCHAINED CARD IS SHOWING 16 COLOURS, NOT 256: Graphics Mode bit 6 (the
   256-colour shift) is clear. Mode 12h by the BIOS leaves it clear; so does a
   title that builds 640x480x16 out of mode 13h by hand (and clears the
   Attribute Controller's 8-bit-colour bit with it). Pinball Fantasies
   does exactly that when a key cuts its logos short -- it never asks for 12h
   on that path -- and the menu was drawn as Mode X: dots on black (owner's
   photo, 2026-11-24). Mode X keeps the bit set, as the 13h preset leaves it. */
X86_UC_TEXT(x86_vga_planar16) int x86_vga_planar16(void)
{
    /* BOTH bits, the Attribute Controller's 8-bit-colour one as well: Mode X
       code that sets a write mode with `mov ax,0105h` drops Graphics Mode
       bit 6 in passing (tests/test_video.py's Mode Y guest does, and a real
       VGA forgives it for as long as nothing is scanned out that way), but
       nobody running 256 colours clears the attribute bit. */
    return x86_vga_is_unchained() && !(vga_regs.gc[5] & 0x40u)
        && !(vga_regs.attr[0x10] & 0x40u);
}

/* Scanlines per row of the picture: 2 when the CRTC doubles (bit 7 of the
   Maximum Scan Line register, or a cell two scanlines high). */
unsigned x86_vga_scan_per_row(void) { return vga_scan_per_row(); }


/*
 * COLOUR SELECT MOVED MID-FRAME: two sixteen-colour banks in one picture.
 * Pinball Fantasies' table menu (640x480x16) sets bank 1 at the retrace and
 * bank 0 at line 231 of 449, from its raster IRQ 0, every frame: each of the
 * two tables shown has its own colours. The paint reads the register once, so
 * the whole menu took whichever bank was in at that moment and flipped between
 * the two. `cs_age` counts paints since a mid-frame write; eight without one
 * and the register alone rules again.
 */
X86_UC_BSS(cs_split) static uint8_t cs_top, cs_bot, cs_age;
X86_UC_BSS(cs_split) static uint16_t cs_line;

X86_UC_TEXT(cs_split_note) static void cs_split_note(uint8_t v)
{
    uint32_t line;

    x86_pit_sync();
    line = (pit_rt % VGA_FRAME_TICKS) / VGA_LINE_TICKS;
    if (line >= 400u || line < 8u) {
        cs_top = v;
    } else {
        cs_bot = v;
        cs_line = (uint16_t)line;
        cs_age = 9;
    }
}

/* For one paint of `rows` rows: the first row of the second bank (or `rows`)
   and the Colour Select values of the two parts. */
X86_UC_TEXT(x86_vga_cs_split) unsigned x86_vga_cs_split(unsigned rows, unsigned *top, unsigned *bot)
{
    *top = *bot = vga_regs.attr[0x14];
    if (!cs_age)
        return rows;
    cs_age--;
    *top = cs_top;
    *bot = cs_bot;
    return (unsigned)cs_line * VGA_LINE_TICKS * rows / VGA_FRAME_TICKS;
}

/* Pixel value n of a 16-colour mode as a DAC index: the attribute palette,
   with Colour Select supplying bits 7-6 always and bits 5-4 when the Mode
   Control register says so (bit 7). */
unsigned x86_vga_attr16(unsigned n, unsigned cs)
{
    /* Color Plane Enable: a plane left out counts as 0. */
    unsigned v = vga_regs.attr[n & vga_regs.attr[0x12] & 15u] & 0x3Fu;

    if (vga_regs.attr[0x10] & 0x80u)
        v = (v & 0x0Fu) | ((cs & 3u) << 4);
    return v | ((cs & 0x0Cu) << 4);
}

/* Attribute Controller index 0x13, low 3 bits: the horizontal pel pan, in
   pixels. A scrolling EGA title reprograms it every frame. */
unsigned x86_vga_pel_panning(void) { return vga_regs.attr[0x13] & 7u; }

/* ATC palette registers 0x00-0x0F: pixel value -> DAC entry. */
const uint8_t *x86_vga_attr_palette(void) { return vga_regs.attr; }
/* For a text screen with a character set of the program's own (text_card_render,
   x86_video.c), which is drawn from most of these. */
X86_UC_TEXT(x86_vga_crtc_file) uint8_t *x86_vga_crtc_file(void) { return vga_regs.crtc; }
X86_UC_TEXT(x86_vga_seq_file) uint8_t *x86_vga_seq_file(void) { return vga_regs.seq; }
/* The attribute controller as INT 10h AH=10h AL=00-03/07-09 drives it. */
uint8_t *x86_vga_attr_regs(void) { return vga_regs.attr; }

/*
 * Plant the CRTC geometry a real VGA BIOS writes for `mode`.
 *
 * Chained 13h does not need it -- its blit is a straight copy. A title that
 * unchains without programming the Offset itself does, or it inherits mode
 * 0Dh's 20 and renders at half the stride. Values are the ones a VGA BIOS
 * leaves behind: 0x28 (40 words = 80 bytes) for 13h, 0x14 (20 words = 40
 * bytes) for 0Dh, and a display start of zero for both.
 */
/*
 * A CGA MODE SET WITHOUT THE BIOS (2026-12-27). The 1983 Digger never calls INT 10h:
 * it writes the 6845's fourteen registers and port 3D8h itself, and drew its four
 * colours into what was still text for us -- the BIOS's byte is what says the mode
 * (x86_video.c, rule 1). The mode bits of 3D8h alone are not to be believed, that is
 * the rest of the rule; a 6845 with the table of that same mode in it is. The byte is
 * then put right, as the program's own BIOS call would have left it.
 */
X86_UC_TEXT(cga_by_hand) static void cga_by_hand(uint8_t v)
{
    const uint8_t *c = vga_regs.crtc;

    if ((v & 0x0Au) == 0x0Au && c[1] == 0x28u && c[6] == 0x64u && (c[9] & 31u) == 1u)
        x86_bios_bda_video_set(v & 0x10u ? 6u : 4u, v & 0x10u ? 80u : 40u);
    else if ((v & 0x0Au) == 0x08u && c[6] == 0x19u && (c[9] & 31u) == 7u
             && (c[1] == 0x28u || c[1] == 0x50u))
        x86_bios_bda_video_set(c[1] == 0x50u ? 3u : 1u, c[1]);
}

X86_UC_TEXT(x86_vga_crtc_preset) void x86_vga_crtc_preset(uint8_t mode)
{
    vga_misc_write(mode == 0x12u ? 0xE7u : 0x67u);
    vga_regs.crtc[0x0C] = 0;
    vga_regs.crtc[0x0D] = 0;
    vga_regs.crtc[0x13] = (mode == 0x13 || mode == 0x0E || mode == 0x12
                           || mode == 0x10) ? 0x28 : 0x14;
    /* The vertical registers the Mode X geometry reads (x86_vga_modex_rows,
       x86_vga_split_row), at a VGA BIOS's values: 400 scanlines, every row
       twice (0Dh: 0xC0 doubles too), Line Compare 0x3FF = no split. Left at
       0 they would read as a split at the top of the screen. */
    vga_regs.crtc[0x07] = 0x1F;
    vga_regs.crtc[0x09] = (mode == 0x13) ? 0x41 : 0xC0;
    vga_regs.crtc[0x12] = 0x8F;
    vga_regs.crtc[0x18] = 0xFF;
    vga_regs.crtc[0x15] = 0x96;          /* Vertical Blank Start 0x196 */
    vga_regs.crtc[0x17] = 0xE3;          /* Mode Control: no 8 KB wrap (see
                                            x86_vga_display_mask); 13h: A3 below */
    vga_regs.crtc[0x01] = (mode == 0x0D) ? 0x27 : 0x4F; /* 40 or 80 characters
                                            (x86_vga_display_width) */
    vga_regs.crtc[0x04] = (mode == 0x0D) ? 0x2B : 0x54; /* the sync after them
                                            (x86_vga_display_left) */
    vga_regs.attr[0x12] = 0x0F;          /* the four planes shown */
    if (mode <= 0x03) {
        /* Text: rows of 16 scan lines, 80 (40) cells apart, the first one
           whole; character set 0 for both values of attribute bit 3, and
           attribute bit 7 blinks (Mode Control 0Ch). */
        vga_regs.crtc[0x13] = (mode >= 0x02) ? 0x28 : 0x14;
        vga_regs.crtc[0x09] = 0x4F;
        vga_regs.crtc[0x08] = 0;
        vga_regs.seq[3] = 0;
        vga_regs.attr[0x10] = 0x0C;
    }
    if (mode == 0x10) {
        /* 350 scanlines, one per row (Vertical Display End 0x15D). */
        vga_regs.crtc[0x09] = 0x40;
        vga_regs.crtc[0x12] = 0x5D;
        vga_regs.crtc[0x15] = 0x63;      /* 0x163 */
    }
    if (mode == 0x12) {
        /* 480 scanlines, one per row, as the VGA BIOS sets them. blit_vga12
           reads the doubling bit: a title that turns it on wants 640x240. */
        vga_regs.crtc[0x07] = 0x3E;
        vga_regs.crtc[0x09] = 0x40;
        vga_regs.crtc[0x12] = 0xDF;
        vga_regs.crtc[0x15] = 0xE7;      /* 0x1E7 */
    }
    /* Identity attribute palette. Pixel value n -> DAC entry n, which in a VGA
       DAC IS the sixteen EGA colours -- IBM's 00 01 02 03 04 05 14 07 38.. are
       indices into a 64-entry EGA DAC layout and would recolour every EGA-16
       title against our 256-colour table. A deviation from IBM's NUMBERS, not
       from the hardware; it is also verbatim what a real VGA reads back in
       mode 13h. */
    for (unsigned i = 0; i < 16; i++)
        vga_regs.attr[i] = (uint8_t)i;
    if (mode >= 0x04 && mode <= 0x0E) {
        /* ...and the 200-line graphics modes get IBM's too: 00-07, 10h-17h
           (DAC_EGA200 in x86_video.c). A VGA title that leaves the
           palette alone and programs the DAC writes entries 10h-17h for its
           bright colours, and with the identity those went unread: Lemmings'
           levels came out green and purple (console, 2026-11-24). */
        for (unsigned i = 8; i < 16; i++)
            vga_regs.attr[i] = (uint8_t)(0x08u + i);
    }
    if (mode == 0x10 || mode == 0x12 || mode <= 0x03) {
        /* ...EXCEPT modes 10h, 12h and text, which get IBM's numbers and the 64-colour EGA
           DAC to go with them (x86_video.c, DAC_EGA64): 00-05, 14h, 07,
           38h-3Fh. A VGA title in this mode leaves the palette registers
           alone and programs THOSE DAC entries -- Lemmings does -- so with an
           identity palette colours 6 and 8-15 read entries nobody wrote and
           its wooden signs came out blue, yellow and magenta. In 12h Borland's
           SetRGBPalette writes them too. */
        vga_regs.attr[6] = 0x14;
        for (unsigned i = 8; i < 16; i++)
            vga_regs.attr[i] = (uint8_t)(0x30u + i);
    }
    vga_regs.attr[0x13] = 0;            /* no pel panning until asked */

    /* THE REST OF WHAT A VGA BIOS LEAVES, BECAUSE TITLES READ IT BACK. The
       usual way to enter Mode X is read-modify-write: Sequencer 4 &= ~8,
       CRTC 0x14 &= ~0x40, CRTC 0x17 |= 0x40, GC 5 &= ~0x10, GC 6 &= ~2. With
       these registers reading 0, the read-modify-write produced values a VGA
       never holds -- and Dark Forces, whose code ORs bits into Sequencer 4
       and leaves the rest, read 0, wrote 0x04, and so UNCHAINED mode 13h
       while it went on drawing a chained, linear frame: every byte landed in
       all four planes and the intro came out smeared sideways (owner's
       video, 2026-11-06). Values from the IBM VGA BIOS parameter tables. */
#ifdef X86_NO_VGA_BIOS_PRESET
    return;
#endif
    /* MODE 13h ONLY. The same preset for 0Dh/10h/12h and text left garbage
       in Keen 4's letterbox rows on silicon (owner, 2026-11-07; build with
       X86_NO_VGA_BIOS_PRESET was clean, gwemu clean either way). Only Dark
       Forces' Mode X entry needed it, and that is a 13h read-modify-write. */
    if (mode != 0x13)
        return;
    static const uint8_t __attribute__((section(".text.__uc.vga_bios_regs"))) seq13[5] = { 0x03, 0x01, 0x0F, 0x00, 0x0E };
    static const uint8_t __attribute__((section(".text.__uc.vga_bios_regs"))) gc13[9]  = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x05, 0x0F, 0xFF };
    for (unsigned i = 0; i < 5; i++)
        vga_regs.seq[i] = seq13[i];
    for (unsigned i = 0; i < 9; i++)
        vga_regs.gc[i] = gc13[i];
    vga_regs.attr[0x10] = 0x41;
    vga_regs.crtc[0x14] = 0x40;
    vga_regs.crtc[0x17] = 0xA3;
}

/*
 * The Sequencer's Chain-4 bit may only be believed in mode 13h.
 *
 * Unchaining is something software does to itself long after the BIOS mode set,
 * so it has to be driven off the real register -- but a blind I/O probe walking
 * the Sequencer (FreeDOS does exactly this at boot, writing 0xFF everywhere)
 * would otherwise reinterpret whatever mode is running as planar. The BDA is
 * the authority because it is what the mode set publishes; the renderer's own
 * mode byte is the fallback for a link with no BDA page backed.
 */
static int vga_in_mode13(void)
{
    uint8_t bmode; uint16_t bcols;

    if (x86_bios_bda_video(&bmode, &bcols))
        return bmode == 0x13;
    return x86_video_mode() == 0x13;
}

/*
 * THE READ-BACK COMMAND of the 8254 (C0h-FFh): latch the count and the status of several
 * channels at once. It was dropped, and what followed read a count where a status was
 * expected. The status is OUT, "count loaded" (0), the access and the mode.
 */
X86_UC_TEXT(pit_read_back) __attribute__((cold)) static void pit_read_back(uint8_t v)
{
    x86_pit_sync();
    for (unsigned ch = 0; ch < 3u; ch++) {
        if (!(v & (2u << ch)))
            continue;
        if (!(v & 0x10u) && !pit_ch_status[ch]) {
            const uint8_t acc = ch == 1u ? 1u : ch ? x86_io.pit2_access : x86_io.pit0_access;
            const unsigned mode = ch == 1u ? 2u : x86_pit_ch_mode[ch];
            const unsigned out = ch == 1u || pit_out(ch);
            pit_ch_status[ch] = (uint8_t)(out << 7 | (acc ? acc : 3u) << 4 | mode << 1);
        }
        if (!(v & 0x20u) && ch != 1u && !pit_ch_latched[ch]) {
            pit_ch_latch[ch] = pit_count(ch);
            pit_ch_latched[ch] = 1;
            pit_ch_rdphase[ch] = 0;
        }
    }
}

static void pit_write_control(uint8_t v)
{
    unsigned ch = v >> 6;
    if (ch == 3) {
        pit_read_back(v);
        return;
    }
    if (ch == 1)
        return;                     /* DRAM refresh: port 41h counts by itself */
    unsigned access = (v >> 4) & 3;
    /* Access field 0 is the COUNTER LATCH command, not an access mode: it
       freezes the count for reading and leaves the programmed mode alone.
       Storing it as the mode put the next 0x42 write through the lo/hi path
       with a stale half-pair flag, which is one way a tone comes out an octave
       or more off.

       LATCHING IS WHAT MAKES THE COUNTER READABLE AT ALL. The two reads that
       follow must see ONE consistent 16-bit value, not a counter that moved
       between the low byte and the high byte -- a Zen Timer reading a lo/hi
       pair straddling a borrow computes a count that is off by 256. A second
       latch before the pair has been consumed is ignored, as on the part. */
    if (access == 0) {
        x86_pit_sync();
        if (!pit_ch_latched[ch]) {
            pit_ch_latch[ch] = pit_count(ch);
            pit_ch_latched[ch] = 1;
            pit_ch_rdphase[ch] = 0;
        }
        return;
    }
    /* Modes 6 and 7 alias 2 and 3 on the part. */
    unsigned mode = (v >> 1) & 7u;
    if (mode > 5u)
        mode -= 4u;
    x86_pit_ch_mode[ch] = (uint8_t)mode;
    pit_ch_rdphase[ch] = 0;
    pit_ch_latched[ch] = 0;
    if (ch == 0) {
        x86_io.pit0_access = (uint8_t)access;
        x86_io.pit0_latched = 0;
        return;
    }
    x86_io.pit2_access = (uint8_t)access;
    x86_io.pit2_latched = 0;        /* a control word resets the pair phase */
}

/* Channel 0's data port. Same three access modes as channel 2 and for the same
   reasons; the divisor it leaves behind is read by the frame loop, which is
   where the guest's tick rate actually comes from. */
uint32_t x86_pit_cut_left;          /* see the load below, and src/main.c */

static void pit_write_ch0(uint8_t v)
{
    int loaded = 1;                  /* the count is complete after this byte */
    switch (x86_io.pit0_access) {
    case 1:                          /* lo byte only: the HIGH byte STAYS */
        x86_io.pit0_reload = (uint16_t)((x86_io.pit0_reload & 0xFF00) | v);
        break;
    case 2:                          /* hi byte only: the LOW byte STAYS  */
        x86_io.pit0_reload = (uint16_t)((v << 8) | (x86_io.pit0_reload & 0xFF));
        break;
    default:                         /* lo then hi */
        if (!x86_io.pit0_latched) {
            x86_io.pit0_reload = (uint16_t)((x86_io.pit0_reload & 0xFF00) | v);
            x86_io.pit0_latched = 1;
            loaded = 0;              /* half a count is not a count */
        } else {
            x86_io.pit0_reload = (uint16_t)((v << 8) | (x86_io.pit0_reload & 0xFF));
            x86_io.pit0_latched = 0;
        }
        break;
    }
    if (loaded) {
        x86_oneshot_block = 0;
        pit_ch_loaded(0);
        /* A loaded count RESTARTS the period -- even the same divisor -- and
           ends the sub-slice so the frame loop can re-plan the rest of the
           frame's ticks from here (src/main.c, guest_tick_replans). Waiting
           for the next frame left up to a frame of instructions before the
           first fast tick; ignoring a same-value reload broke Ironman, whose
           INT 08h reloads the count at each vertical retrace so that the next
           tick lands just before the next one. */
        x86_pit0_restarts++;
        /* What the run still had to go, for the frame loop's books (src/main.c,
           "WHAT RAN, NOT WHAT WAS PLANNED"). The first cut of a run is the
           one that counts; a second load before the exit changes nothing. */
        x86_pit_sync();
        if (!x86_pit_cut_left)
            x86_pit_cut_left = cpu_state_ptr->pit_counter;
        x86_pit_counter_forced(1);
    }
    x86_pit0_writes++;
}

/*
 * THE SOUND IS DUE: END THE GUEST'S RUN AT ITS NEXT INSTRUCTION.
 *
 * src/main.c refills the half of the audio DMA just played between two runs of
 * the guest, and a run's page faults are served inside it: a burst of them
 * outlives a half, and the half is played twice. So the pager asks for this when
 * a fault ends and a half is free (x86_run_clock, x86_pager_fault()). Simulated
 * from recordings of Doom (tests/pager): 16 halves a second twice with every page
 * still to come from the card, 0.2 with all of them in the flash; 0 and 0 with it.
 *
 * It is the end a load of channel 0 gives a run, above, with the reload at 1 as
 * well. An interrupt already waiting is taken at that boundary, which starts the
 * count again; and a translated block that gives back what it did not execute
 * must not look like that to x86_pit_sync().
 *
 * The count is in memory at every fault. Whoever runs many elements at once by
 * the budget reads it AFTER its faults: x86_jit_rep_c().
 */
X86_UC_BSS(x86_run_cuts) volatile uint32_t x86_run_cuts;
X86_UC_TEXT(x86_run_cut) void x86_run_cut(void)
{
    if (cpu_state_ptr->pit_counter < 2u)
        return;                      /* it ends there as it is */
    if (!x86_pit_cut_left)
        x86_pit_cut_left = cpu_state_ptr->pit_counter;
    cpu_state_ptr->pit_reload = 1u;
    x86_pit_counter_forced(1);
    x86_run_cuts++;
}

/*
 * The system timer's divisor right now. A reload of 0 means the full 16-bit
 * period, i.e. 65536 -- which is also the boot value, so a guest that never
 * touches channel 0 gets exactly the 18.2065 Hz it always got.
 */
volatile uint32_t x86_pit0_writes = 0;
volatile uint32_t x86_pit0_restarts = 0;

uint32_t x86_pit0_divisor(void)
{
    return x86_io.pit0_reload ? x86_io.pit0_reload : 65536u;
}

static void pit_write_ch2(uint8_t v)
{
    int loaded = 1;
    switch (x86_io.pit2_access) {
    case 1:                          /* lo byte only: the HIGH byte STAYS */
        x86_io.pit2_reload = (uint16_t)((x86_io.pit2_reload & 0xFF00) | v);
        break;
    case 2:                          /* hi byte only: the LOW byte STAYS  */
        x86_io.pit2_reload = (uint16_t)((v << 8) | (x86_io.pit2_reload & 0xFF));
        break;
    default:                         /* lo then hi */
        if (!x86_io.pit2_latched) {
            x86_io.pit2_reload = (x86_io.pit2_reload & 0xFF00) | v;
            x86_io.pit2_latched = 1;
            loaded = 0;
        } else {
            x86_io.pit2_reload = (uint16_t)((v << 8) | (x86_io.pit2_reload & 0xFF));
            x86_io.pit2_latched = 0;
        }
        break;
    }
    if (loaded)
        pit_ch_loaded(2);
}

/*
 * The audible PIT divisor right now, or 0 for silence.
 *
 * This -- not a frequency -- is what the renderer and the event ring carry.
 * An integer `PIT_HZ / divisor` loses the pitch before the generator sees it,
 * and the loss grows as the tone falls: it is what put middle C 4.5 cents flat
 * and the octave below it 12.5 (measured, tests/host_audio.c).
 */
uint32_t x86_speaker_divisor(void)
{
    /* GATE LOW, DATA HIGH: OUT2 of a stopped channel 2 sits high, so the cone
       follows the data bit alone. Pulsing it is the "direct speaker" click,
       and Rick Dangerous's footsteps are exactly that (bit 1 toggled with the
       gate off, 42 pulses a few seconds into a walk); a gate-off write used to
       be silence. Marked rather than rendered as a tone: see
       x86_speaker_render. */
    if ((x86_io.port61 & 3) == 2)
        return X86_SPK_CLICK;
    if ((x86_io.port61 & 3) != 3)
        return 0;                    /* gate or data line off: silence */
    /* A reload of 0 means the full 16-bit period, i.e. 65536 -- not 0, which
       the generator reads as "never programmed". */
    return x86_io.pit2_reload ? x86_io.pit2_reload : 65536u;
}

/* Reporting only (probe.py, logs, tier-1 assertions). Never in the signal
   path; see x86_audio_wave.h. */
uint32_t x86_speaker_hz(void)
{
    uint32_t d = x86_speaker_divisor();
    return d == X86_SPK_CLICK ? 0 : x86_spkr_freq_hz(d);
}

/*
 * THE DATA BIT AS A LEVEL, ON THE GUEST'S OWN CLOCK.
 *
 * With channel 2's gate off the cone follows port 0x61 bit 1 alone, and a
 * title that plays SAMPLES through the speaker does exactly that: it toggles
 * the bit thousands of times a second and the duty cycle is the waveform.
 * Risky Woods plays all of its effects so (1,630 changes in its first second
 * of play, 484 more than the event ring below could even hold). The ring is
 * stamped in HOST milliseconds and its data-bit edges were drawn as fixed
 * decaying clicks, eight a buffer at most -- the "distorted" effects, against
 * a DOSBox recording of the same moment.
 *
 * So every change of the bit with the gate off is also kept here, stamped in
 * PIT ticks (x86_pit_ticks, the clock the guest times its own toggles with),
 * and the render integrates the level over each output sample: the box
 * filter a cone does to a pulse train, which turns the duty cycle back into
 * the sample. A short pulse is energy in proportion to its width rather than a
 * standard click. 4 KB from the host allocator on the first edge, so a title
 * that never does this pays nothing; without an allocator the clicks stay.
 */
#define SPK_LV_RING 1024u                /* power of two; ~70 ms at 16 kHz */
volatile uint32_t x86_spk_lv_edges;      /* data-bit edges recorded (free-running) */
volatile uint32_t x86_spk_lv_dropped;    /* recorded past a full ring */
static uint32_t *spk_lv_buf;             /* (tick << 1) | level */
static uint32_t  spk_lv_head, spk_lv_tail;
static uint32_t  spk_lv_t0;              /* PIT tick the next render starts at */
static uint8_t   spk_lv_level, spk_lv_render_level;

static void spk_lv_put(uint8_t value)
{
    uint8_t lvl = (uint8_t)((value & 3u) == 2u);
    if (lvl == spk_lv_level)
        return;
    spk_lv_level = lvl;
    if (!spk_lv_buf) {
        if (!x86_io_alloc)
            return;
        spk_lv_buf = (uint32_t *)x86_io_alloc(SPK_LV_RING * 4u);
        if (!spk_lv_buf)
            return;
        spk_lv_t0 = x86_pit_ticks();
    }
    if (spk_lv_tail - spk_lv_head >= SPK_LV_RING) {
        x86_spk_lv_dropped++;
        return;
    }
    spk_lv_buf[spk_lv_tail++ & (SPK_LV_RING - 1u)] = (x86_pit_ticks() << 1) | lvl;
    x86_spk_lv_edges++;
}

/* Integrate the data bit over this buffer's guest time and add it in. */
static void spk_lv_render(int16_t *dst, unsigned frames, int16_t amplitude)
{
    uint32_t t0 = spk_lv_t0, t1 = x86_pit_ticks();
    uint32_t span = t1 - t0;
    uint32_t lvl = spk_lv_render_level;

    spk_lv_t0 = t1;
    if (!frames)
        return;
    if (span == 0u || span > 1193182u / 4u) {
        /* No guest time, or a stall: no waveform to rebuild. Settle the
           level and drop what was queued. */
        while (spk_lv_head != spk_lv_tail)
            lvl = spk_lv_buf[spk_lv_head++ & (SPK_LV_RING - 1u)] & 1u;
        spk_lv_render_level = (uint8_t)lvl;
        return;
    }
    if (spk_lv_head == spk_lv_tail && !lvl)
        return;                          /* silent and nothing changed */

    /* No division per sample: the boundaries step by a 16.16 increment and
       the level is normalised by one reciprocal (span <= 298,295 ticks, so
       the products fit in 64 bits). */
    uint32_t step = (uint32_t)(((uint64_t)span << 16) / frames);
    int32_t  gain = (int32_t)(((int64_t)amplitude << 16) / (int32_t)(step >> 16 ? step >> 16 : 1));
    uint64_t pos = 0;
    uint32_t b0 = 0;                     /* tick offset of this sample's start */
    for (unsigned i = 0; i < frames; i++) {
        pos += step;
        uint32_t b1 = (i + 1u == frames) ? span : (uint32_t)(pos >> 16);
        uint32_t acc = 0, at = b0;
        while (spk_lv_head != spk_lv_tail) {
            uint32_t e = spk_lv_buf[spk_lv_head & (SPK_LV_RING - 1u)];
            uint32_t et = ((e >> 1) - t0) & 0x7FFFFFFFu; /* 31-bit stamps: wrap-safe */
            if (et > span)
                et = 0;                      /* stamped before t0: now */
            if (et >= b1)
                break;
            if (et > at) {
                if (lvl) acc += et - at;
                at = et;
            }
            lvl = e & 1u;
            spk_lv_head++;
        }
        if (lvl) acc += b1 - at;
        if (acc && b1 > b0) {
            int32_t v = (int32_t)(((int64_t)acc * gain) >> 16);
            if (v > amplitude) v = amplitude;
            int32_t o = dst[i] + v;
            dst[i] = (int16_t)(o > 32767 ? 32767 : o < -32768 ? -32768 : o);
        }
        b0 = b1;
    }
    spk_lv_render_level = (uint8_t)lvl;
}

uint32_t (*x86_io_time_ms)(void);
volatile uint32_t x86_spk_events = 0;
volatile uint32_t x86_spk_events_dropped = 0;
volatile uint32_t x86_spk_clicks = 0;    /* data-bit clicks actually rendered */

/*
 * Log a change in the audible frequency, stamped with the host clock.
 *
 * Called after every write that can move it (0x42, 0x43, 0x61). Only CHANGES
 * are recorded, so a guest that rewrites the same divisor costs nothing.
 */
static void spk_event(void)
{

    uint32_t div = x86_speaker_divisor();
    if (div == x86_io.spk_last_div)
        return;
    x86_io.spk_last_div = div;

    uint8_t next = (uint8_t)((x86_io.spk_ev_tail + 1u) % X86_SPK_EVENTS);
    if (next == x86_io.spk_ev_head) {
        x86_spk_events_dropped++;    /* loud: the ring is too short for this
                                        guest, and silence would hide it */
        return;
    }
    x86_io.spk_ev_ms[x86_io.spk_ev_tail] = x86_io_time_ms ? x86_io_time_ms() : 0;
    x86_io.spk_ev_div[x86_io.spk_ev_tail] = div;
    x86_io.spk_ev_tail = next;
    x86_spk_events++;
}

/*
 * One constant-divisor run of samples. Phase is carried in x86_io.spk_phase so
 * the waveform does not restart at a buffer or segment boundary, which would
 * put a click at every one.
 *
 * ANTI-CLICK: the phase is zeroed on each RISING edge of the gate -- the
 * transition from "no tone" to "tone" -- so a beep always begins at the same
 * point of the cycle instead of mid-swing. The event ring is exactly where
 * that edge is visible: an event whose divisor goes from 0 (or from a divisor
 * above Nyquist, which is equally silent) to an audible one IS the rising
 * edge, at the sample offset the guest made it. Zeroing on the falling edge
 * instead -- which is what the old renderer did, from inside its silence
 * branch -- gets the same starting phase but only because silence always
 * precedes a beep; it says nothing about the edge and breaks the moment a
 * divisor changes while the gate stays open.
 */
static void spk_run(int16_t *dst, unsigned n, uint32_t divisor,
                    unsigned sample_rate, int16_t amplitude)
{
    if (!n)
        return;
    uint32_t inc = divisor == X86_SPK_CLICK
                 ? 0u : x86_spkr_phase_inc(divisor, sample_rate);
    if (inc == 0) {
        memset(dst, 0, n * sizeof(*dst));
        x86_io.spk_was_on = 0;
        return;                       /* phase deliberately left where it was */
    }
    if (!x86_io.spk_was_on) {
        x86_io.spk_phase = 0;         /* rising edge */
        x86_io.spk_was_on = 1;
    }
    x86_spkr_render(dst, n, inc, amplitude, &x86_io.spk_phase);
}

/*
 * Render `frames` samples covering the real time since the previous call.
 *
 * This used to point-sample the speaker once per frame, which is why beeps
 * went missing: at the measured ~10 fps a tone had to survive 100 ms to be
 * observed at all, and a DOS beep is often 20. Now every frequency change the
 * guest made during the window is placed at its own offset within the buffer,
 * so a 20 ms beep becomes 20 ms of tone in the middle of the buffer instead of
 * either the whole buffer or nothing.
 *
 * With no host clock (the bare-metal harness) every event lands at offset 0
 * and the last one wins, which is the old behaviour exactly.
 */
void x86_speaker_render(int16_t *dst, unsigned frames, unsigned sample_rate,
                        int16_t amplitude)
{
    uint32_t t1 = x86_io_time_ms ? x86_io_time_ms() : 0;
    uint32_t t0 = x86_io.spk_window_ms;
    x86_io.spk_window_ms = t1;
    uint32_t span = t1 - t0;

    unsigned pos = 0, nclick = 0;
    uint16_t click_at[8];
    while (x86_io.spk_ev_head != x86_io.spk_ev_tail) {
        uint32_t ev_ms = x86_io.spk_ev_ms[x86_io.spk_ev_head];
        uint32_t div   = x86_io.spk_ev_div[x86_io.spk_ev_head];
        x86_io.spk_ev_head =
            (uint8_t)((x86_io.spk_ev_head + 1u) % X86_SPK_EVENTS);

        unsigned idx = 0;
        if (span) {
            uint32_t d = ev_ms - t0;            /* wrap-safe */
            if (d > span)
                d = span;                       /* clamp, never index past */
            idx = (unsigned)(((uint64_t)d * frames) / span);
        }
        if (idx < pos)
            idx = pos;                          /* the ring is in order */
        if (idx > frames)
            idx = frames;
        spk_run(dst + pos, idx - pos, x86_io.spk_render_div,
                sample_rate, amplitude);
        pos = idx;
        if (div == X86_SPK_CLICK && nclick < 8u && !spk_lv_buf)
            click_at[nclick++] = (uint16_t)idx;
        x86_io.spk_render_div = div;
    }
    spk_run(dst + pos, frames - pos, x86_io.spk_render_div,
            sample_rate, amplitude);

    /* THE CLICKS. A pulse of the data bit is often shorter than a sample, so
       it is not a segment but an EDGE: a step the cone answers with a short
       decaying swing. Each one restarts the swing at its sample; it decays
       over ~4 ms (1.3 ms time constant at 48 kHz) and carries into the next buffer. */
    {
        int32_t lvl = x86_io.spk_click_lvl;
        unsigned c = 0;
        for (unsigned i = 0; i < frames; i++) {
            while (c < nclick && click_at[c] <= i) {
                lvl = amplitude;
                c++;
                x86_spk_clicks++;
            }
            if (!lvl)
                continue;
            int32_t o = dst[i] + lvl;
            dst[i] = (int16_t)(o > 32767 ? 32767 : o < -32768 ? -32768 : o);
            lvl -= (lvl >> 6) + (lvl > 0);
        }
        x86_io.spk_click_lvl = (int16_t)lvl;
    }
    /* The data bit with the gate off, as a level (spk_lv_render). */
    if (spk_lv_buf)
        spk_lv_render(dst, frames, amplitude);
}

/* ---------------------------------------------------------------------------
 * Keyboard controller.
 *
 * Queue a make or break code and raise IRQ 1. The interpreter delivers it at
 * the next instruction boundary if IF allows; the host drops pit_counter to 1
 * so that boundary arrives immediately rather than at the end of the slice.
 */
void x86_kbd_scancode(uint8_t code)
{
    uint8_t next = (uint8_t)((x86_io.kbd_tail + 1u) & 15u);
    if (next == x86_io.kbd_head)
        return;                      /* full: the controller drops it too */
    x86_io.kbd_queue[x86_io.kbd_tail] = code;
    x86_io.kbd_tail = next;
}

int x86_kbd_pending(void)
{
    return x86_io.kbd_head != x86_io.kbd_tail;
}

/*
 * Arm IRQ 1 for a queued scancode. THE ONE PLACE that decides it, because the
 * two callers in src/main.c disagreeing about it is the defect this exists to
 * close.
 *
 * Two guards, and the second one is the whole point:
 *
 *  - The pending slot is ONE DEEP -- it is the emulated 8259A's entire model of
 *    one. Writing 0x09 over whatever is in it discards the other interrupt: the
 *    frame loop raises the 18.2 Hz tick as 0x08 later in the same iteration, so
 *    an unguarded store here silently ate keyboard IRQs and timer ticks in
 *    turn. Refuse instead; the queue is still there and the next call re-tries.
 *
 *  - pit_counter = 1 pulls the guest's next instruction boundary in so the IRQ
 *    lands NOW rather than at the end of the slice. That is only useful if the
 *    boundary can actually deliver, i.e. if IF is set. With IF CLEAR -- which
 *    is exactly the state a guest is in while it runs its own INT 09h handler
 *    -- the boundary cannot deliver, so it just ENDS THE SLICE, and a caller
 *    doing this once a frame leaves the guest running ONE INSTRUCTION PER
 *    FRAME. Measured under gwemu with the on-screen keyboard up: 60 IRQ arms a
 *    second, the guest 18 seconds inside one INT 09h handler, five queued
 *    codes it could not reach, every BIOS tick refused (guest_tick_irq_lost
 *    +18/s) -- and all five codes delivered at once the moment the OSK closed
 *    and the queue stopped being refilled. That is the "I had to turn off the
 *    keyboard before it would send the keys" report, in full.
 *
 * eflags is authoritative here: the interpreter caches it in R11 and writes it
 * back on exit, and every caller is outside the interpreter.
 *
 * Returns 1 if the IRQ was armed.
 */
static uint8_t  kbd_obf;          /* output buffer holds a byte not yet read */
static uint16_t kbd_isr_stuck;    /* raise attempts refused by an un-EOI'd IRQ 1 */
static uint8_t  kbd_spins;        /* times the handler has read the same E0 */

volatile uint32_t x86_kbd_port60_reads = 0;

/*
 * WHAT THE KEYBOARD AND ITS CONTROLLER ANSWER to the commands a program sends them on
 * 60h and 64h: LEDs, repeat rate, identify, the self tests, the command byte. None got
 * an answer until 2026-12-29, and a program that waits for the FAh with no limit stood
 * still. After DOSBox-X's keyboard.cpp (Copyright (C) 2002-2021 The DOSBox Team, GPL v2
 * or later), without its delays, its mouse port or its scan code sets.
 *
 * An answer goes before the keys that wait. It is there for the next read of the port,
 * and only one that nobody read by the end of the run calls IRQ 1: the program that
 * polls for it with interrupts on is not the one that wants the interrupt.
 */
static uint8_t kbd_rep[4], kbd_rep_n;
static uint8_t kbd_rep_new;            /* the byte in the buffer is an answer, not read */
static uint8_t kbd_dev_cmd;            /* the keyboard waits for this one's argument */
static uint8_t kbd_ctl = 0x65;         /* the controller's command byte */
X86_UC_BSS(x86_kbd_read_log) volatile uint8_t x86_kbd_read_log[32];   /* bytes: a scancode is one (2026-10-24, -96 B RAM_EMU) */
volatile uint32_t x86_kbd_read_log_idx = 0;

/* Move the next queued code into the output buffer. The log records what the
   controller HANDED OUT, once per code, however many times the guest reads it. */
X86_UC_TEXT(kbd_load) __attribute__((cold)) static void kbd_load(void)
{
    if (kbd_rep_n) {                  /* an answer goes before any key */
        x86_io.kbd_last = kbd_rep[0];
        memmove(kbd_rep, kbd_rep + 1, --kbd_rep_n);
        kbd_obf = kbd_rep_new = 1;
        return;
    }
    x86_io.kbd_last = x86_io.kbd_queue[x86_io.kbd_head];
    x86_io.kbd_head = (uint8_t)((x86_io.kbd_head + 1u) & 15u);
    kbd_obf = 1;
    kbd_spins = 0;
    x86_kbd_read_log[x86_kbd_read_log_idx & 31] = x86_io.kbd_last;
    x86_kbd_read_log_idx++;
}

X86_UC_TEXT(kbd_answer) __attribute__((cold)) static void kbd_answer(uint8_t v)
{
    if (kbd_rep_n < sizeof(kbd_rep))
        kbd_rep[kbd_rep_n++] = v;
    if (!kbd_obf)
        kbd_load();
}

/* A byte on port 60h. */
X86_UC_TEXT(kbd_write_data) __attribute__((cold)) static void kbd_write_data(uint8_t v)
{
    const uint8_t ctl = x86_io.kbd_cmd, dev = kbd_dev_cmd;
    x86_io.kbd_cmd = kbd_dev_cmd = 0;
    switch (ctl) {
    case 0xD1u:                       /* the output port: bit 1 is A20 */
        x86_io.kbd_outport = v;
        x86_a20_set((v & 0x02u) != 0u);
        return;
    case 0x60u: kbd_ctl = v; return;
    case 0xD2u: kbd_answer(v); return;         /* back, as if typed */
    case 0xD3u: case 0xD4u: return;            /* the mouse port: nobody there */
    default: break;
    }
    if (dev) {
        kbd_answer(0xFAu);
        if (dev == 0xF0u && v == 0)
            kbd_answer(0x43u);        /* set 2, seen through the translation */
        return;
    }
    switch (v) {
    case 0xEDu: case 0xF0u: case 0xF3u:
        kbd_dev_cmd = v;
        kbd_answer(0xFAu);
        break;
    case 0xEEu: kbd_answer(0xEEu); break;
    case 0xF2u: kbd_answer(0xFAu); kbd_answer(0xABu); kbd_answer(0x83u); break;
    case 0xF4u: case 0xF5u: case 0xF6u: kbd_answer(0xFAu); break;
    case 0xFFu: kbd_answer(0xFAu); kbd_answer(0xAAu); break;
    default:    kbd_answer(0xFEu); break;      /* send it again */
    }
}

/* A command on port 64h. A20's are here because bit 1 of the output port is A20, and
   A20 decides whether this machine has memory above 1 MB. A command that takes no
   argument clears the pending one: a stale D1h would turn the guest's next keyboard
   byte into an output-port write, which masks A20 mid-run. */
X86_UC_TEXT(kbd_write_cmd) __attribute__((cold)) static void kbd_write_cmd(uint8_t v)
{
    x86_io.kbd_cmd = 0;
    switch (v) {
    case 0x60u: case 0xD0u: case 0xD1u: case 0xD2u: case 0xD3u: case 0xD4u:
        x86_io.kbd_cmd = v;           /* D0h: its answer is the read side's */
        break;
    case 0x20u: kbd_answer(kbd_ctl); break;
    case 0xA9u: case 0xABu: kbd_answer(0x00u); break;  /* the two ports: no fault */
    case 0xAAu: kbd_answer(0x55u); break;              /* the controller's own test */
    case 0xDDu: x86_a20_set(0); break;
    case 0xDFu: x86_a20_set(1); break;
    default: break;
    }
}

void x86_kbd_latch_next(void)
{
    if (x86_kbd_pending())
        kbd_load();
}

int x86_kbd_raise_irq(X86CPUState *cpu)
{
    if (!x86_kbd_pending() && !(kbd_rep_n | kbd_rep_new))
        return 0;
    /* IRQ 1 masked, there or in the controller: the guest polls 0x64/0x60 itself. Hand
       it the next code once it has read the last one, and raise nothing. */
    if ((pic_imr & 0x02u) || !(kbd_ctl & 1u)) {
        if (!kbd_obf)
            kbd_load();
        return 0;
    }
    /* Not until the last keyboard interrupt was EOI'd -- a real 8259 will not
       deliver a level again while it is in service. Without this the next
       code was loaded INSIDE the guest's own INT 09h handler, between its
       read of 0x60 and the BIOS's. Bounded, so a guest that never EOIs costs
       a short stall and not a dead keyboard. */
    if (pic_isr & 0x02u) {
        /* Still in the slot: requested, not in service (the guest holds IF off).
           Counting it cleared the bit under it, its handler's EOI then found
           nothing in service, and that is the mark of an INT 08h called by hand
           (x86_oneshot_block): a one-shot IRQ 0 was withdrawn for it. */
        if (cpu->hard_int_pending == 0x09u)
            return 0;
        if (++kbd_isr_stuck < 400u)
            return 0;
        pic_isr &= (uint8_t)~0x02u;
    }
    /* NOT WHILE THE TIMER IS IN SERVICE EITHER. The 8259 is fully nested: IRQ 1
       waits for IRQ 0's EOI. Delivered INSIDE a timer handler that had
       re-enabled IF (Epic Pinball's does), the keyboard's handler then sent
       the first EOI -- which, non-specific, cleared the TIMER's bit -- and
       left IRQ 1 in service until the 400-try fallback above: a flipper
       break code 2.5 s late, the "stays up" flipper (owner, 2026-11-06,
       measured under gwemu: pic_isr 0x03 at the delivery). Same bound, so a
       timer handler that never EOIs costs a stall and not a dead keyboard. */
    if (pic_isr & 0x01u) {
        if (++kbd_isr_stuck < 400u)
            return 0;
    }
    if (cpu->hard_int_pending)
        return 0;
    kbd_isr_stuck = 0;
    if (!kbd_rep_new)
        kbd_load();
    kbd_rep_new = 0;
    pic_isr |= 0x02u;
    cpu->hard_int_pending = 0x09;
    if (cpu->eflags & 0x200u)
        x86_pit_counter_forced(1);   /* NOT a raw store: see x86_pit_sync() */
    return 1;
}

/*
 * What the guest actually got off port 0x60, and how often it asked.
 *
 * The counters upstream of this (input_scancodes, input_irqs, kbd_head/tail)
 * prove a code was QUEUED. They cannot tell you WHICH code the guest read,
 * and "this button does nothing" is exactly the question that turns on which
 * byte arrived -- 0x1C or something else, make or break, once or twice. The
 * log is the last 32 bytes handed out, newest at (idx-1) & 31.
 *
 *   python3 scripts/probe.py --retrogo --wait-magic \
 *       --watch x86_kbd_port60_reads --bytes x86_kbd_read_log:32
 */
/*
 * PORT 0x60 HOLDS ITS BYTE. Reading it does not advance the queue: on the
 * 8042 the output buffer keeps its value until the controller loads the next
 * code, which it does only after the byte was read and the interrupt
 * serviced. This used to pop on every read, and that broke the most common
 * handler shape there is -- a game's INT 09h reads 0x60, decides the key is
 * not its business and chains to the BIOS, which reads 0x60 AGAIN. With the
 * on-screen keyboard's make and break queued back to back, the game got the
 * make and the BIOS the break, so no character was ever buffered: Monkey
 * Island's save-name field stayed empty. The next code is loaded by
 * x86_kbd_raise_irq() instead.
 *
 * ...UNLESS THE HANDLER STANDS AT THE PORT FOR IT (2026-12-27). A grey key is two
 * bytes, E0 and the code, and the controller has the second one there a millisecond
 * after the first is read, interrupt or no interrupt. Turbo Out Run's INT 09h, on an
 * E0, reads the port round and round until it is something else: with an arrow held it
 * stood at the first traffic light for good. Eight reads of the same E0 inside one
 * interrupt are that loop; a handler and the BIOS behind it make two.
 */
static uint8_t kbd_read_data(void)
{
    x86_kbd_port60_reads++;
    if (x86_io.kbd_last == 0xE0u && (pic_isr & 0x02u) && x86_kbd_pending() && ++kbd_spins > 8u)
        kbd_load();
    kbd_obf = kbd_rep_new = 0;
    return x86_io.kbd_last;
}

/* ---------------------------------------------------------------------------
 * SOUND: the OPL2 (AdLib) timer registers, and the Sound Blaster DSP's RESET
 * HANDSHAKE. THIS IS A DETECTION MODEL AND NOTHING ELSE -- IT PRODUCES NO
 * SAMPLES, and every arm below is written so a guest can tell that.
 *
 * WHAT THE TITLES ACTUALLY PROBE (measured, X86_PROBE=1 + probe_report.py,
 * gwemu, this tree -- not inferred from a spec):
 *
 *   WOLF3D   IN 0x388 x348, OUT 0x388/0x389 x6 each.  NOTHING on 0x22x.
 *   KEEN4    IN 0x388 x348, OUT 0x388/0x389 x6 each.  NOTHING on 0x22x.
 *   POP      the full SB BASE SCAN: OUT 0x226 x3 (DSP reset), IN 0x22E x32
 *            (data-available poll), IN 0x22A x33 (the 0xAA), IN 0x228 x94 and
 *            OUT 0x220/0x221/0x228/0x229 (the FM aliases), then 0x240, 0x280
 *            and 0x2C0 in turn when 0x220 does not answer.
 *   ALLEYCAT, SIMCITY, TOPBENCH, JAZZ, TYRIAN, MORTAL_KOMBAT, EPIC_PINBALL
 *            NOTHING -- the last four die before they get anywhere near it.
 *
 * So the shape is: 348 status reads is an AdLib TIMER test spinning on a port
 * that floated 0xFF, and 32 polls plus 33 data reads is a DSP reset handshake
 * that never saw its 0xAA. Both are answered here.
 *
 * THE FM REGISTER FILE IS DELIBERATELY NOT STORED. On a real YM3812 those
 * registers are WRITE-ONLY -- there is no readback -- so dropping them loses
 * nothing a guest can observe, and storing them would only invite someone to
 * believe a synthesiser is implied. The two TIMERS are different: their expiry
 * is readable at 0x388 bit 6/5 and IS the detection test.
 *
 * ONE CARD, AT ONE BASE. 0x240/0x280/0x2C0 stay absent so a scanning title
 * finds exactly one, at 0x220, the address every DOS title defaults to.
 *
 * DIGITISED PLAYBACK IS NOW BUILT, and the header above is the part of the
 * card that finds it; everything from the 8237 block onwards is the part that
 * PLAYS it. The DSP identity is 4.05 (SB16) and that identity is a PROMISE the
 * rest of this file has to keep -- a title told 4.05 will program the 16-bit
 * channel, the mixer and the 0xBx/0xCx command block, so all three are here.
 * Claiming 4.05 with an SB2.0 command set is the specific way this device
 * wedges a guest, which is why the version constant and the command table are
 * changed in the same commit.
 *
 * THE ENGINE IS DRIVEN FROM THE FRAME LOOP, NOT FROM THE INTERPRETER. There is
 * no per-instruction DMA tick anywhere: x86_sb_render_mix() pulls exactly the
 * bytes it needs for the samples it emits, once per rendered frame, out of the
 * audio phase in src/main.c. That is both the cheap arrangement (a port handler
 * here already costs 1,242 cycles on the VGA path -- and an
 * engine that ran per instruction would dwarf it) and the physically honest
 * one: on real hardware the transfer advances at the sample clock, which is
 * precisely what "the bytes this frame's audio needed" means.
 *
 * `BLASTER` IS NOW IN THE ENVIRONMENT (x86_dos.c). It was held back because a
 * transfer could be started and never finish; it can finish now, so it is set.
 */
#define SB_BASE       0x220u
/* The Sound Blaster is an optional module (x86_modules.h): its code goes to
   the tail of the image and is handed to the guest when the title's .cfg says
   `sbtype = none`. Every way in is behind x86_sb_enabled, which is forced to 0
   when the module is gone (x86_mod_sb). noinline so none of it is copied into
   a caller that stays. */
#define X86_SB_TEXT(name) __attribute__((section(".mods_sb." #name), noinline))
#define OPL_T1_STEP   96u    /* 80 us at 1.193182 MHz -- 95.45, rounded  */
#define OPL_T2_STEP   382u   /* 320 us                                   */

/* Published for the tests and for probe.py --watch. */
volatile uint32_t x86_opl_writes;        /* register writes accepted        */
volatile uint32_t x86_opl_status_reads;  /* status-port reads answered      */
volatile uint32_t x86_opl_timer_expiry;  /* times a timer flag came up set  */
volatile uint32_t x86_sb_resets;         /* completed 1-then-0 handshakes   */
volatile uint32_t x86_sb_cmds;           /* DSP command bytes accepted      */
volatile uint32_t x86_pic_imr_now = 0xB8u;
volatile uint32_t x86_pic_imr_ever = 0xFFu;
volatile uint32_t x86_pic_imr_writes;
volatile uint32_t x86_sb_irq_requests;   /* 0xF2/0xF3: IRQ with no transfer */
volatile uint32_t x86_sb_cmds_unknown;   /* accepted, no reply, no effect   */
volatile uint32_t x86_sb_dma_refused;    /* transfers we CANNOT run at all  */
volatile uint32_t x86_sb_reads_empty;    /* data reads with nothing queued  */

/* The playback engine's own numbers. Every one of these answers a question the
   counters above could not: "it asked" is not "it played". */
volatile uint32_t x86_sb_starts;         /* transfers begun                 */
volatile uint32_t x86_sb_blocks;         /* DSP blocks completed (IRQ edge) */
volatile uint32_t x86_sb_dma_bytes;      /* bytes pulled out of guest RAM   */
volatile uint32_t x86_sb_samples;        /* OUTPUT samples the SB produced  */
volatile uint32_t x86_sb_irqs;           /* IRQ 5 asserted at a block end   */
volatile uint32_t x86_sb_irqs_delivered; /* ...and actually handed to the CPU */
volatile uint32_t x86_sb_irqs_masked;    /* refused: IMR bit 5 set          */
volatile uint32_t x86_sb_irqs_lost;      /* refused: the one-deep slot was full */
volatile uint32_t x86_sb_irqs_acked;     /* DSP acks (a 0x22E / 0x22F read) */
volatile uint32_t x86_sb_eois;           /* non-specific EOIs seen at 0x20  */
volatile uint32_t x86_sb_underruns;      /* the source ran dry mid-render   */
volatile uint32_t x86_sb_adpcm_silenced; /* a transfer that ran SILENT.
                                            ADPCM decodes now, so this is a
                                            REGRESSION DETECTOR: only 0x2C
                                            (A/D, no input source) raises it */
volatile uint32_t x86_sb_rate;           /* the rate last programmed, Hz    */
volatile uint32_t x86_sb_dma_maps;       /* granule re-resolves per render  */
volatile uint32_t x86_dma_writes;        /* 8237 register writes accepted   */

static struct {
    uint8_t  idx;             /* the register index latch                 */
    uint8_t  t1_preset, t2_preset;
    uint8_t  ctrl;            /* register 4 as last written (minus 0x80)  */
    uint8_t  t1_run, t2_run;
    uint32_t t1_start;             /* opl_now() when started: preset FFh  */
    uint32_t t1_rt, t2_rt;         /* pit_rt when this period began       */
    uint8_t  status_sticky;   /* flags latched until an IRQ-reset write   */
} opl;

static struct {
    uint8_t  reset_armed;     /* a write with bit 0 set is pending a 0    */
    uint8_t  out[8], out_head, out_tail;
    uint8_t  cmd, args_left, nargs;
    uint8_t  args[3];         /* 0xBx/0xCx take THREE: mode, len lo, hi   */
    uint8_t  test_reg, speaker_on;
    uint8_t  e2_add, e2_xor;  /* command E2h                             */
} dsp;

/* ---------------------------------------------------------------------------
 * THE 8237A DMA CONTROLLER PAIR.
 *
 * Two chips: DMA1 (channels 0-3, 8-bit, registers one port apart at 0x00-0x0F)
 * and DMA2 (channels 4-7, 16-bit, registers TWO ports apart at 0xC0-0xDF
 * because the second controller sits on the high half of a 16-bit bus). The
 * page registers are a separate latch chip at 0x80-0x8F and their channel
 * mapping is NOT sequential -- it is 0x87/0x83/0x81/0x82 for channels 0-3 and
 * 0x8F/0x8B/0x89/0x8A for 4-7, and getting that table wrong points the transfer
 * at a 64 KB block of the guest that has nothing to do with the sound.
 *
 * Two details a half-model gets wrong and a guest notices:
 *
 *  - THE LO/HI FLIP-FLOP IS PER CONTROLLER, NOT PER REGISTER. A driver clears
 *    it (port 0x0C / 0xD8) and then writes address-lo, address-hi, count-lo,
 *    count-hi to two different ports; one flip-flop shared across both ports is
 *    what the chip does and what makes that sequence land correctly.
 *  - THE COUNT IS PROGRAMMED AS LENGTH-1 AND TERMINAL COUNT IS THE BORROW.
 *    The transfer ends on the unit that takes the counter from 0 to 0xFFFF, so
 *    a block of N bytes is N units and the last one is TC. Off by one here is a
 *    click at the end of every buffer.
 *
 * CHANNEL 5 COUNTS WORDS, NOT BYTES. Its address register is a word address:
 * the physical address is (page & 0xFE) << 16 | addr << 1, and one "unit" of
 * the transfer is two bytes. A model that treats it as bytes plays the guest's
 * 16-bit buffer at half speed and an octave down.
 *
 * Only what a sound card uses is modelled: single/block/demand mode all behave
 * the same here (we are the device and we pull on our own clock), cascade is
 * accepted and inert, and a DECREMENTING transfer is refused and counted rather
 * than silently played forwards.
 */
static uint8_t sb_polled;             /* the guest reads where a DMA channel has got to */
typedef struct {
    uint16_t base_addr, base_count;   /* the auto-init RELOAD latches       */
    uint16_t cur_addr,  cur_count;    /* what the running transfer uses     */
    uint8_t  page;
    uint8_t  mode;                    /* b7-6 mode, b5 dec, b4 auto-init    */
    uint8_t  masked;
    uint8_t  tc;                      /* sticky in the status register      */
} dma_chan_t;

static dma_chan_t dma_ch[8];
static uint8_t dma_ff[2];             /* the lo/hi flip-flop, one per chip  */

/* channel -> page port. Not sequential; see the header. */
static const uint8_t dma_page_port[8] = {
    0x87, 0x83, 0x81, 0x82, 0x8F, 0x8B, 0x89, 0x8A
};

static void dma_reset_chip(unsigned chip)
{
    for (unsigned i = 0; i < 4; i++) {
        dma_chan_t *c = &dma_ch[chip * 4 + i];
        c->cur_addr = c->cur_count = c->base_addr = c->base_count = 0;
        c->mode = 0;
        c->masked = 1;                /* master clear MASKS every channel   */
        c->tc = 0;
    }
    dma_ff[chip] = 0;
}

/* A byte written to an address or count register, honouring the flip-flop. */
static uint16_t dma_latch(unsigned chip, uint16_t cur, uint8_t v)
{
    uint16_t r = dma_ff[chip] ? (uint16_t)((cur & 0x00FFu) | ((uint16_t)v << 8))
                              : (uint16_t)((cur & 0xFF00u) | v);
    dma_ff[chip] ^= 1u;
    return r;
}

static uint8_t dma_read_latch(unsigned chip, uint16_t cur)
{
    uint8_t r = dma_ff[chip] ? (uint8_t)(cur >> 8) : (uint8_t)cur;
    dma_ff[chip] ^= 1u;
    return r;
}

/* Writes to a controller's register file. `chip` 0 = 0x00-0x0F, 1 = 0xC0-0xDF;
   `reg` is the register number after the x2 stride of DMA2 is divided out. */
static void dma_write_reg(unsigned chip, unsigned reg, uint8_t v)
{
    x86_dma_writes++;
    if (reg < 8) {
        dma_chan_t *c = &dma_ch[chip * 4 + (reg >> 1)];
        if (reg & 1u) {
            c->base_count = c->cur_count =
                dma_latch(chip, c->base_count, v);
        } else {
            c->base_addr = c->cur_addr = dma_latch(chip, c->base_addr, v);
        }
        return;
    }
    switch (reg) {
    case 0x8: break;                          /* command register: inert    */
    case 0x9:                                 /* software DMA request       */
        break;
    case 0xA: {                               /* single mask bit            */
        dma_chan_t *c = &dma_ch[chip * 4 + (v & 3u)];
        c->masked = (uint8_t)((v & 4u) ? 1u : 0u);
        break;
    }
    case 0xB: {                               /* mode register              */
        dma_chan_t *c = &dma_ch[chip * 4 + (v & 3u)];
        c->mode = v;
        break;
    }
    case 0xC: dma_ff[chip] = 0; break;        /* clear the flip-flop        */
    case 0xD: dma_reset_chip(chip); break;    /* master clear               */
    case 0xE:                                 /* clear mask register        */
        for (unsigned i = 0; i < 4; i++)
            dma_ch[chip * 4 + i].masked = 0;
        break;
    case 0xF:                                 /* write all mask bits        */
        for (unsigned i = 0; i < 4; i++)
            dma_ch[chip * 4 + i].masked = (uint8_t)((v >> i) & 1u);
        break;
    default: break;
    }
}

/* The status register (0x08 / 0xD0) reports TC in the low nibble and an active
   request in the high one, and READING IT CLEARS THE TC BITS. A driver polls
   this instead of taking the interrupt often enough that a sticky-forever TC is
   its own hang. */
static uint32_t dma_read_status(unsigned chip)
{
    uint32_t r = 0;
    for (unsigned i = 0; i < 4; i++) {
        dma_chan_t *c = &dma_ch[chip * 4 + i];
        if (c->tc) { r |= 1u << i; c->tc = 0; }
        if (!c->masked && c->cur_count != 0xFFFFu) r |= 0x10u << i;
    }
    return r;
}

static uint32_t dma_read_reg(unsigned chip, unsigned reg)
{
    if (reg < 8) {
        dma_chan_t *c = &dma_ch[chip * 4 + (reg >> 1)];
        sb_polled = 3u;                /* bit 0: since the last refill */
        return (reg & 1u) ? dma_read_latch(chip, c->cur_count)
                          : dma_read_latch(chip, c->cur_addr);
    }
    if (reg == 8)
        return dma_read_status(chip);
    return 0xFFu;
}

/* Port decode. DMA1 is 0x00-0x0F one-per-register; DMA2 is 0xC0-0xDF at a
   stride of two, so 0xC4 is register 4 and 0xD4 is register 0xA. */
static int dma_decode(uint32_t port, unsigned *chip, unsigned *reg)
{
    if (port <= 0x0Fu) { *chip = 0; *reg = port; return 1; }
    if (port >= 0xC0u && port <= 0xDFu && !(port & 1u)) {
        *chip = 1; *reg = (port - 0xC0u) >> 1; return 1;
    }
    return 0;
}

static int dma_page_decode(uint32_t port, unsigned *ch)
{
    for (unsigned i = 0; i < 8; i++)
        if (dma_page_port[i] == port) { *ch = i; return 1; }
    return 0;
}

/* The FM card's own clock: machine time PLUS the ISA bus time the guest has
   spent talking to this card. See the ISA BUS TIME block above -- the delay a
   detection routine spends is nearly all bus, and none of it is visible in an
   instruction count. */
/*
 * AT MAX, THE CARD'S CLOCK IS A PERIOD MACHINE'S. Unthrottled, guest time is
 * instructions at the nominal 5,500 kips -- a fast 486 -- and an AdLib probe
 * that waits with a bare instruction loop instead of port reads then times
 * out exactly as it did on a fast 486. LEMMINGS starts timer 1 at FFh (80 us,
 * 96 ticks), runs `MOV CX,300 / LOOP $` and reads the status once: 78 ticks,
 * "no AdLib", PC speaker only -- on the console, which really runs ~3,000
 * kips and would have taken ~100 us. So at Max the FM timers alone are
 * charged at OPL_MAX_KIPS = 3,000 (the console's real rate, and DOSBox's
 * `cycles=auto` for real-mode titles): every instruction adds the difference
 * between 1193/3000 and 1193/5500 ticks on top of the machine clock. Waits
 * the HLE answers (INT 15h AH=86h, Monkey Island) still arrive through
 * pit_now. Paced, the declared speed is the truth and nothing is added.
 */
#define OPL_MAX_KIPS 3000u
static uint32_t opl_now(void)
{
    static uint32_t extra, extra_frac, last_insns;
    uint32_t now = x86_pit_ticks();               /* syncs x86_pit_insns */
    uint32_t d = x86_pit_insns - last_insns;
    last_insns = x86_pit_insns;
    if (!x86_pit_kips && d) {
        /* Millionths of a tick per instruction: 397,727 - 216,942. */
        const uint32_t per = (uint32_t)((uint64_t)PIT_HZ * 1000u / OPL_MAX_KIPS
                                      - (uint64_t)PIT_HZ * 1000u / PIT_NOMINAL_KIPS);
        if (d > 1000000u)
            d = 1000000u;
        uint64_t f = (uint64_t)extra_frac + (uint64_t)d * per;
        extra += (uint32_t)(f / 1000000u);
        extra_frac = (uint32_t)(f % 1000000u);
    }
    return now + extra + x86_io_isa_ticks;
}

/* One 8-bit ISA cycle, charged on every access to an FM port -- index write,
   data write and status read alike, because each is one bus cycle. */
static void opl_bus_cycle(void)
{
    x86_io_isa_ticks += X86_ISA_IO_TICKS;
}

static void opl_push_status(void)
{
    uint32_t now = opl_now();
    uint8_t  f   = 0;

    /* A timer's flag comes up when its period has elapsed AND it is unmasked:
       control bit 6 masks timer 1, bit 5 masks timer 2. The flags are STICKY
       -- only a write of 0x80 to register 4 clears them -- because the whole
       detection sequence is "start it, spin, read it back". */
    /* PRESET FFh IS A DETECTION, and its one step comes sooner than 80 us: the chip's
       prescaler runs free, so the first one is anywhere from 0 to 80 us away. Probe's
       drivers (Terminator 2) wait on channel 2 of the PIT, and the bus time that wait
       is mostly made of is not charged: 35 ticks here, never 96, so a title set to
       Sound Blaster or AdLib found "no card" and was silent (2026-12-30). */
    /* ANY OTHER PRESET IS A CLOCK, not a probe: it runs in real time, like the counters
       of the timer (scripts/dosbox_compare.py, `times`: on the card's own clock 20 ms
       were anything from 7 to 60, with the title's mix of instructions and reads). */
    if (opl.t1_run && !(opl.ctrl & 0x40u) &&
        (opl.t1_preset == 0xFFu ? now - opl.t1_start >= OPL_T1_STEP / 4u
                                : pit_rt - opl.t1_rt >= (256u - opl.t1_preset) * OPL_T1_STEP))
        f |= 0x40u;
    if (opl.t2_run && !(opl.ctrl & 0x20u) &&
        pit_rt - opl.t2_rt >= (256u - opl.t2_preset) * OPL_T2_STEP)
        f |= 0x20u;
    if (f && !(opl.status_sticky & f))
        x86_opl_timer_expiry++;
    opl.status_sticky |= f;
}

static uint32_t opl_read_status(void)
{
    x86_opl_status_reads++;
    opl_bus_cycle();
    opl_push_status();
    /* Bit 7 mirrors "some timer fired". The low bits read 0x06 on a YM3812 and
       0x00 on a YMF262 -- that pair IS the OPL2/OPL3 test, and we are an OPL2,
       so 0x06 is the answer that matches what the rest of this claims. */
    return (opl.status_sticky ? (0x80u | opl.status_sticky) : 0u) | 0x06u;
}

/* The timers go on: a flag comes up again when the NEXT period ends. */
__attribute__((section(".itcram_hot.opl_period"), noinline)) static uint32_t opl_period(uint32_t at, uint32_t preset, uint32_t step)
{
    return pit_rt - (pit_rt - at) % ((256u - preset) * step);
}

static void opl_write(uint32_t port, uint8_t v)
{
    opl_bus_cycle();
    if (!(port & 1u)) {              /* 0x388 / 0x220 / 0x228: index latch */
        opl.idx = v;
        return;
    }
    x86_opl_writes++;
    switch (opl.idx) {
    case 0x02: opl.t1_preset = v; break;
    case 0x03: opl.t2_preset = v; break;
    case 0x04:
        if (v & 0x80u) {             /* IRQ RESET: clears the flags, only  */
            x86_pit_sync();
            opl.status_sticky = 0;
            opl.t1_rt = opl_period(opl.t1_rt, opl.t1_preset, OPL_T1_STEP);
            opl.t2_rt = opl_period(opl.t2_rt, opl.t2_preset, OPL_T2_STEP);
            return;
        }
        x86_pit_sync();
        opl.ctrl = v;
        if ((v & 0x01u) && !opl.t1_run) { opl.t1_start = opl_now(); opl.t1_rt = pit_rt; }
        if ((v & 0x02u) && !opl.t2_run) { opl.t2_rt = pit_rt; }
        opl.t1_run = (uint8_t)(v & 0x01u);
        opl.t2_run = (uint8_t)((v >> 1) & 0x01u);
        break;
    default:
        break;
    }
    /* AND THE SYNTHESISER GETS EVERY WRITE. The register file is still not
       stored HERE -- the port is write-only and x86_io.c keeps no copy it
       could hand back -- but x86_opl.c parses each pair into voice state as it
       arrives, which is what turns an accepted-and-discarded write into a
       tone. The timer registers above are forwarded too and x86_opl.c ignores
       them by name; splitting the decode across two files is how the two
       copies of "which register is the timer" drift apart. */
    x86_opl_now = opl_now();
    x86_opl_write(opl.idx, v);
}

/* ---------------------------------------------------------------------------
 * THE PLAYBACK ENGINE, THE MIXER, AND IRQ 5.
 *
 * Three pieces of state, and the split between them is the design:
 *
 *  - the 8237 above owns the ADDRESS and the byte count. Its terminal count
 *    wraps the address (auto-init) or masks the channel (single cycle).
 *  - the DSP owns the BLOCK, in samples, and THE BLOCK BOUNDARY IS WHERE THE
 *    INTERRUPT COMES FROM. These really are separate on the hardware and the
 *    difference is not academic: a double-buffering driver programs the 8237
 *    for the WHOLE buffer and the DSP for HALF of it, and takes an interrupt at
 *    each half so it can refill the one that just played. Driving the IRQ off
 *    the DMA's terminal count instead gives it one interrupt per two blocks and
 *    it plays the same stale half for ever.
 *  - the 8259 owns DELIVERY, and it is one-deep here (see pic_read_irr), so the
 *    line stays asserted and is retried from the frame loop.
 *
 * THE INTERRUPT IS ACKNOWLEDGED IN TWO PLACES AND BOTH ARE REQUIRED. The DSP's
 * line is dropped by READING 0x22E (8-bit) or 0x22F (16-bit) -- a status read
 * with a side effect, which is exactly the sort of thing a detection-only model
 * omits -- and the 8259's in-service bit is dropped by the EOI at 0x20. A guest
 * that does one and not the other gets exactly one interrupt and then silence,
 * which is the failure this comment exists to stop someone re-deriving.
 */
#define SB_DMA_END  0xFFFFFFFFu

static struct {
    uint8_t  active, autoinit, paused, bits16, stereo, sign, silent;   /* silent: 1, or: */
#define SB_NO_DMA 2u                    /* command 80h: time goes by, nothing is fetched */
    uint8_t  dma8, dma16;         /* the channels the mixer has selected   */
    uint32_t rate;                /* sample rate in Hz                     */
    uint32_t blk, blk_left;       /* DSP block length, in SAMPLES          */
    uint32_t frac;                /* 16.16 resampler accumulator           */
    int16_t  last;                /* the sample currently being held       */
    /* Creative ADPCM decoder state. fmt is 0 for PCM and 2/3/4 for the
       2-bit / 2.6-bit / 4-bit formats; it is the ONE flag that switches
       sb_next_sample() from "one DMA unit is one sample" to "one DMA BYTE is
       two, three or four samples". */
    uint8_t  adpcm_fmt;
    uint8_t  adpcm_ref_pending;   /* the next byte is the absolute reference */
    uint8_t  adpcm_ref;           /* the running predictor, unsigned 8-bit  */
    uint8_t  adpcm_step;          /* the adaptive step index, mod 256       */
    uint8_t  adpcm_n, adpcm_i;    /* samples decoded from the current byte  */
    uint8_t  adpcm_out[4];
} sbp = { .dma8 = 1, .dma16 = 5 };

static uint8_t sb_irq_line;       /* the DSP's interrupt output            */
static uint16_t sb_isr_wait;      /* raises held off by a higher level in service */
static uint8_t sb_wstat_reads;    /* 0x22C reads: drives the busy bit      */
static uint8_t sb_irq_kind;       /* mixer 0x82: b0 = 8-bit, b1 = 16-bit   */


static uint8_t sb_irq_pending_line(void) { return sb_irq_line; }
static uint8_t pic_isr_bits(void)        { return pic_isr; }

static uint32_t sb_irq_at;              /* the guest's clock when the line went up */
X86_SB_TEXT(sb_irq_assert) static void sb_irq_assert(void)
{
    sb_irq_kind |= (uint8_t)(sbp.bits16 ? 0x02u : 0x01u);
    if (!sb_irq_line)
        sb_irq_at = x86_pit_ticks();
    sb_irq_line = 1;
    x86_sb_irqs++;
}

/*
 * Hand IRQ 5 to the CPU, if it is owed and can be taken. Called from the frame
 * loop next to x86_kbd_raise_irq(), and written to the SAME contract for the
 * same reasons -- read the comment above that function before changing this.
 *
 * THE IMR IS ENFORCED HERE AND NOWHERE ELSE, deliberately. The boot mask this
 * file models is 0xB8, which masks IRQ 5: a title that never installs a sound
 * handler never unmasks it and must never be given the interrupt, because the
 * vector it would dispatch through is BIOS filler. IRQ 0 and IRQ 1 stay
 * unenforced because they are unmasked in 0xB8 anyway and because changing
 * their delivery is a separate piece of work with its own evidence.
 */
X86_SB_TEXT(x86_sb_raise_irq) int x86_sb_raise_irq(X86CPUState *cpu)
{
    if (!sb_irq_line)
        return 0;
    if (pic_isr & 0x20u)
        return 0;                     /* still in service: not acked yet    */
    /* Fully nested, as for the keyboard: IRQ 5 waits for any of 0..4 in
       service. Delivered inside a timer or keyboard handler, the SB handler's
       non-specific EOI cleared THAT level and left 5 in service for good --
       no SB interrupt ever again, so a driver that waits for the end of its
       block never starts another (Prince of Persia: no more footsteps after
       a collision, owner 2026-11-06). Bounded like the keyboard's. */
    if (pic_isr & 0x1Fu) {
        if (++sb_isr_wait < 2000u)
            return 0;
    }
    sb_isr_wait = 0;
    if (pic_imr & 0x20u) {
        x86_sb_irqs_masked++;
        return 0;
    }
    if (cpu->hard_int_pending) {
        x86_sb_irqs_lost++;           /* the slot is one deep; retried next */
        return 0;
    }
    pic_isr |= 0x20u;
    cpu->hard_int_pending = 0x0Du;    /* IRQ 5 -> vector 0Dh                */
    x86_sb_irqs_delivered++;
    if (cpu->eflags & 0x200u)
        x86_pit_counter_forced(1);    /* NOT a raw store: see x86_pit_sync() */
    return 1;
}

/*
 * THE CLOCK CHIP'S INTERRUPT, IRQ 8 (vector 70h), as in DOSBox-X's cmos.cpp:
 * periodic at 32768 >> (rate - 1) Hz and once a second, each let through by its
 * bit of status B, and none after one until status C is read. INT 15h AH=83h
 * waits on the same clock. x86_rtc_on is the spacing in PIT counts while a
 * program uses any of it and 0 otherwise: the frame loop then cuts its runs to
 * it and calls x86_rtc_raise_irq() before each. Time is the real-time clock's.
 */
uint32_t x86_rtc_on;
uint8_t  x86_rtc_a = 0x26, x86_rtc_b = 0x02;       /* status A and B, as kept */
static uint8_t  rtc_c, rtc_taken;
static uint32_t rtc_last, rtc_second, rtc_wait_at, rtc_wait_lin;

static void rtc_plan(void)
{
    /* 1193182 / 32768 is 4661 / 128; rates 1 and 2 are 8 and 9. */
    const unsigned r = x86_rtc_a & 15u;
    x86_rtc_on = (x86_rtc_b & 0x50u) || rtc_wait_lin
               ? (4661u << (r < 3u ? r + 7u : r)) >> 8 : 0u;
}

/* The flags time has set, whoever looks. Returns the counts since the second. */
static uint32_t rtc_run(void)
{
    x86_pit_sync();
    const uint32_t now = pit_rt, per = x86_rtc_on ? x86_rtc_on : 1165u;
    uint32_t d = now - rtc_last;
    if (d >= per) {
        rtc_last = d < 4u * per ? rtc_last + per : now;
        rtc_c |= 0x40u;
    }
    d = now - rtc_second;
    if (d >= 1193182u) {
        d %= 1193182u;
        rtc_second = now - d;
        rtc_c |= 0x10u;
    }
    return d;
}

uint32_t x86_rtc_status(unsigned reg)
{
    const uint32_t d = rtc_run();
    uint32_t v = rtc_c;
    if (reg == 0x0Au)               /* bit 7: the time is being updated */
        return x86_rtc_a | (d < 292u ? 0x80u : 0u);
    if (v & x86_rtc_b & 0x70u)
        v |= 0x80u;
    rtc_c = rtc_taken = 0;
    return v;
}

/* INT 15h AH=83h: bit 7 of the byte at `lin` in `us`. lin 0 takes it back. */
int x86_rtc_wait(uint32_t lin, uint32_t us)
{
    if (lin && rtc_wait_lin)
        return -1;                  /* one at a time, as the BIOS */
    x86_pit_sync();
    rtc_wait_at = pit_rt + us + us / 5u - us / 146u;      /* x 1.19318 */
    rtc_wait_lin = lin;
    rtc_plan();
    return 0;
}

void x86_rtc_raise_irq(X86CPUState *cpu)
{
    rtc_run();
    if (rtc_wait_lin && (int32_t)(pit_rt - rtc_wait_at) >= 0) {
        uint8_t *p = x86_guest_ptr(rtc_wait_lin, 1);
        if (p)
            *p |= 0x80u;
        rtc_wait_lin = 0;
        rtc_plan();
    }
    if (rtc_taken || !(rtc_c & x86_rtc_b & 0x70u) || (pic_isr & 7u)
        || (pic_imr & 4u) || (pic_imr2 & 1u) || cpu->hard_int_pending)
        return;
    rtc_taken = 1;
    pic_isr |= 4u;                  /* the slave hangs from level 2 */
    cpu->hard_int_pending = 0x70u;
    if (cpu->eflags & 0x200u)
        x86_pit_counter_forced(1);
}

/*
 * The source window.
 *
 * A DMA transfer is a walk up guest LINEAR memory, and the granule seam
 * (docs/10) says a host pointer is only good for the 4 KB page it was
 * resolved in -- guest page N+1 is almost never the host memory after page N.
 * So the walk caches ONE granule and re-resolves at each boundary: at 11 kHz
 * mono that is one x86_guest_ptr() call per 4,096 samples, about one every
 * four frames, instead of one per byte. x86_sb_dma_maps is that rate, published
 * so the claim is checkable rather than asserted.
 *
 * Re-resolving per granule is also what keeps the live-pointer hazard closed:
 * x86_guest_ptr() notes each page in the livemap as it hands it out, so the
 * pager cannot evict the page under a pointer we are still walking.
 */
static const uint8_t *sb_win_p;
static uint32_t sb_win_lin, sb_win_end;

X86_SB_TEXT(sb_map) static const uint8_t *sb_map(uint32_t lin)
{
    if (sb_win_end && lin >= sb_win_lin && lin < sb_win_end)
        return sb_win_p + (lin - sb_win_lin);
    uint32_t run = 0x1000u - (lin & 0xFFFu);
    const uint8_t *p = (const uint8_t *)x86_guest_ptr(lin, run);
    if (!p) {
        sb_win_end = 0;
        return NULL;
    }
    x86_sb_dma_maps++;
    sb_win_p = p;
    sb_win_lin = lin;
    sb_win_end = lin + run;
    return p;
}

X86_SB_TEXT(sb_win_drop) static void sb_win_drop(void) { sb_win_end = 0; }

/* One DMA unit: a byte on an 8-bit channel, a word on a 16-bit one. */
X86_SB_TEXT(sb_dma_unit) static uint32_t sb_dma_unit(void)
{
    dma_chan_t *c = &dma_ch[sbp.bits16 ? sbp.dma16 : sbp.dma8];
    if (c->masked)
        return SB_DMA_END;
    if (c->mode & 0x20u)              /* DECREMENT: refused, not faked      */
        return SB_DMA_END;

    uint32_t lin, v;
    if (sbp.bits16) {
        lin = ((uint32_t)(c->page & 0xFEu) << 16) | ((uint32_t)c->cur_addr << 1);
        const uint8_t *p = sb_map(lin);
        if (!p) return SB_DMA_END;
        v = *p;
        /* The second byte may sit in the next granule -- resolve it in its own
           right rather than reading one past the window. This is the same
           straddle SEAM_CHECK guards in the interpreter. */
        p = sb_map(lin + 1u);
        if (!p) return SB_DMA_END;
        v |= (uint32_t)*p << 8;
        x86_sb_dma_bytes += 2u;
    } else {
        lin = ((uint32_t)c->page << 16) | (uint32_t)c->cur_addr;
        const uint8_t *p = sb_map(lin);
        if (!p) return SB_DMA_END;
        v = *p;
        x86_sb_dma_bytes += 1u;
    }

    c->cur_addr++;
    if (c->cur_count-- == 0u) {        /* the borrow IS terminal count      */
        c->tc = 1;
        if (c->mode & 0x10u) {         /* auto-init: reload from the latches */
            c->cur_addr  = c->base_addr;
            c->cur_count = c->base_count;
        } else {
            c->masked = 1;
        }
        sb_win_drop();                 /* the address just jumped           */
    }
    return v;
}

/* ---------------------------------------------------------------------------
 * CREATIVE ADPCM -- and it is NOT IMA/DVI ADPCM. Three formats, three step
 * tables, three packings, and each has a "with reference byte" variant where
 * the FIRST byte of the transfer is an absolute unsigned 8-bit sample and the
 * rest are deltas against it.
 *
 * THE RULE, and the reference for it: the decoder is a table walk, not a
 * filter. An index is formed by ADDING the raw code to a running step index,
 * clamped to the table; the step table entry is added to the running 8-bit
 * reference (clamped to 0..255) and IS the output sample; the adjust table
 * entry is added to the step index MODULO 256 -- which is why the "shrink"
 * entries are 240 / 248 / 252 rather than -16 / -8 / -4. Checked against
 * DOSBox-X's decode_ADPCM_{2,3,4}_sample() and its table triple in
 * references/dosbox-x/src/hardware/sblaster.cpp.
 *
 * THE PACKING IS OURS TO STATE, not to copy blind: 4-bit is high nibble then
 * low; 2.6-bit is THREE samples in a byte, bits 7:5, then 4:2, then the low
 * TWO bits shifted UP one so a 2-bit code enters a 3-bit table; 2-bit is four
 * codes, 7:6 down to 1:0. A 2.6-bit decoder that reads the last field as three
 * bits, or reads it without the shift, is the classic way to get a stream that
 * decodes and sounds wrong.
 *
 * These tables are `const` in a plain C file: they live in FLASH, not ITCM.
 */
static const int8_t adpcm4_scale[64] = {
    0,  1,  2,  3,  4,  5,  6,  7,  0,  -1,  -2,  -3,  -4,  -5,  -6,  -7,
    1,  3,  5,  7,  9, 11, 13, 15, -1,  -3,  -5,  -7,  -9, -11, -13, -15,
    2,  6, 10, 14, 18, 22, 26, 30, -2,  -6, -10, -14, -18, -22, -26, -30,
    4, 12, 20, 28, 36, 44, 52, 60, -4, -12, -20, -28, -36, -44, -52, -60
};
static const uint8_t adpcm4_adjust[64] = {
      0, 0, 0, 0, 0, 16, 16, 16,
      0, 0, 0, 0, 0, 16, 16, 16,
    240, 0, 0, 0, 0, 16, 16, 16,
    240, 0, 0, 0, 0, 16, 16, 16,
    240, 0, 0, 0, 0, 16, 16, 16,
    240, 0, 0, 0, 0, 16, 16, 16,
    240, 0, 0, 0, 0,  0,  0,  0,
    240, 0, 0, 0, 0,  0,  0,  0
};
static const int8_t adpcm3_scale[40] = {
    0,  1,  2,  3,  0,  -1,  -2,  -3,
    1,  3,  5,  7, -1,  -3,  -5,  -7,
    2,  6, 10, 14, -2,  -6, -10, -14,
    4, 12, 20, 28, -4, -12, -20, -28,
    5, 15, 25, 35, -5, -15, -25, -35
};
static const uint8_t adpcm3_adjust[40] = {
      0, 0, 0, 8,   0, 0, 0, 8,
    248, 0, 0, 8, 248, 0, 0, 8,
    248, 0, 0, 8, 248, 0, 0, 8,
    248, 0, 0, 8, 248, 0, 0, 8,
    248, 0, 0, 0, 248, 0, 0, 0
};
static const int8_t adpcm2_scale[24] = {
    0,  1,  0,  -1,  1,  3,  -1,  -3,
    2,  6, -2,  -6,  4, 12,  -4, -12,
    8, 24, -8, -24, 16, 48, -16, -48
};
static const uint8_t adpcm2_adjust[24] = {
      0, 4,   0, 4,
    252, 4, 252, 4, 252, 4, 252, 4,
    252, 4, 252, 4, 252, 4, 252, 4,
    252, 0, 252, 0
};

X86_SB_TEXT(adpcm_step_one) static uint8_t adpcm_step_one(uint8_t code, const int8_t *scale,
                              const uint8_t *adjust, unsigned top)
{
    int idx = (int)code + (int)sbp.adpcm_step;
    if (idx < 0)
        idx = 0;
    else if (idx > (int)top)
        idx = (int)top;
    int ref = (int)sbp.adpcm_ref + (int)scale[idx];
    sbp.adpcm_ref  = (uint8_t)(ref > 255 ? 255 : (ref < 0 ? 0 : ref));
    sbp.adpcm_step = (uint8_t)((sbp.adpcm_step + adjust[idx]) & 0xFFu);
    return sbp.adpcm_ref;
}

/* One DMA byte -> 2, 3 or 4 decoded unsigned-8 samples in sbp.adpcm_out. */
X86_SB_TEXT(adpcm_expand) static void adpcm_expand(uint8_t b)
{
    switch (sbp.adpcm_fmt) {
    case 4:
        sbp.adpcm_out[0] = adpcm_step_one((uint8_t)(b >> 4),
                                          adpcm4_scale, adpcm4_adjust, 63);
        sbp.adpcm_out[1] = adpcm_step_one((uint8_t)(b & 0x0Fu),
                                          adpcm4_scale, adpcm4_adjust, 63);
        sbp.adpcm_n = 2;
        break;
    case 3:
        sbp.adpcm_out[0] = adpcm_step_one((uint8_t)((b >> 5) & 0x07u),
                                          adpcm3_scale, adpcm3_adjust, 39);
        sbp.adpcm_out[1] = adpcm_step_one((uint8_t)((b >> 2) & 0x07u),
                                          adpcm3_scale, adpcm3_adjust, 39);
        sbp.adpcm_out[2] = adpcm_step_one((uint8_t)((b & 0x03u) << 1),
                                          adpcm3_scale, adpcm3_adjust, 39);
        sbp.adpcm_n = 3;
        break;
    default:
        sbp.adpcm_out[0] = adpcm_step_one((uint8_t)((b >> 6) & 0x03u),
                                          adpcm2_scale, adpcm2_adjust, 23);
        sbp.adpcm_out[1] = adpcm_step_one((uint8_t)((b >> 4) & 0x03u),
                                          adpcm2_scale, adpcm2_adjust, 23);
        sbp.adpcm_out[2] = adpcm_step_one((uint8_t)((b >> 2) & 0x03u),
                                          adpcm2_scale, adpcm2_adjust, 23);
        sbp.adpcm_out[3] = adpcm_step_one((uint8_t)(b & 0x03u),
                                          adpcm2_scale, adpcm2_adjust, 23);
        sbp.adpcm_n = 4;
        break;
    }
    sbp.adpcm_i = 0;
}

X86_SB_TEXT(sb_decode) static int32_t sb_decode(uint32_t u)
{
    if (sbp.bits16)
        return sbp.sign ? (int32_t)(int16_t)(uint16_t)u
                        : (int32_t)u - 32768;
    return sbp.sign ? ((int32_t)(int8_t)(uint8_t)u) << 8
                    : ((int32_t)(uint8_t)u - 128) << 8;
}

/* One unit of the DSP's block length has been consumed: for PCM that is a
   sample frame, for ADPCM it is a DMA BYTE -- the 2.x ADPCM commands carry
   their length in bytes, not in decoded samples, so a decoder that ticked per
   OUTPUT sample would interrupt two to four times too early. */
static uint32_t sb_ended;               /* sb_tick_n when the last block did */
static uint8_t sb_first;                /* no block of this transfer has ended yet */
/* A timer tick has come and gone since the last block ended (sb_make()). */
X86_SB_TEXT(sb_ticked) static int sb_ticked(void)
{
    extern volatile uint32_t x86_tick_ctx_active;
    return sb_tick_n != sb_ended && !x86_pic_in_service(0) && !x86_tick_ctx_active;
}

X86_SB_TEXT(sb_block_tick) static void sb_block_tick(void)
{
    if (sbp.blk_left && --sbp.blk_left == 0u) {
        sb_first = 0;
        sb_ended = sb_tick_n;
        x86_sb_blocks++;
        sb_irq_assert();
        if (sbp.autoinit)
            sbp.blk_left = sbp.blk;    /* the next half is already queued   */
        else
            sbp.active = 0;            /* single cycle: this was the block  */
    }
}

/*
 * NO BYTE TO BE HAD IS A PAUSE, NOT THE END. The channel is masked, or no frame can
 * be found for the page just now: a DSP with its request unanswered waits, and goes
 * on with the next byte. This used to end the transfer. Pinball Illusions masks
 * channel 1 and opens it again at once, now and then in the middle of a game; a
 * refill that landed in there stopped its sound for good, because its blocks are
 * 64 KB long and only the end of one makes it start another (console, 2026-12-27:
 * a table with no sound at all, 0x5740 samples of the block left).
 * x86_sb_underruns counts the pauses.
 */
static uint8_t sb_is_dry;

X86_SB_TEXT(sb_dry) static int sb_dry(void)
{
    if (!sb_is_dry)
        x86_sb_underruns++;
    sb_is_dry = 1;
    return 0;
}

/* Advance the source by one SAMPLE FRAME. Returns 0 when there is none yet. */
X86_SB_TEXT(sb_next_sample) static int sb_next_sample(void)
{
    if (!sbp.active)
        return 0;

    if (sbp.adpcm_fmt) {
        /* ADPCM is mono 8-bit by construction -- there is no stereo or 16-bit
           spelling of these commands -- so this path ignores sbp.stereo. */
        if (sbp.adpcm_i >= sbp.adpcm_n) {
            uint32_t u = sb_dma_unit();
            if (u == SB_DMA_END)
                return sb_dry();
            if (sbp.adpcm_ref_pending) {
                /* THE REFERENCE BYTE. It is an absolute sample, it is NOT a
                   packed set of codes, and it costs one byte of the block --
                   consuming it as data is what collapses the output toward a
                   constant. It also resets the adaptive step to its minimum,
                   which is 0 for all three formats. */
                sbp.adpcm_ref_pending = 0;
                sbp.adpcm_ref  = (uint8_t)u;
                sbp.adpcm_step = 0;
                sb_block_tick();
                u = sb_dma_unit();
                if (u == SB_DMA_END)
                    return sb_dry();
            }
            adpcm_expand((uint8_t)u);
            sb_block_tick();
        }
        sbp.last = (int16_t)((((int32_t)sbp.adpcm_out[sbp.adpcm_i++]) - 128)
                             << 8);
        return 1;
    }

    if (sbp.silent == SB_NO_DMA) {
        sbp.last = 0;
        sb_block_tick();
        return 1;
    }

    unsigned chans = sbp.stereo ? 2u : 1u;
    int32_t sum = 0;
    for (unsigned i = 0; i < chans; i++) {
        uint32_t u = sb_dma_unit();
        if (u == SB_DMA_END)
            return sb_dry();
        if (!sbp.silent)
            sum += sb_decode(u);
    }
    sbp.last = (int16_t)(chans == 2u ? sum / 2 : sum);

    sb_block_tick();
    return 1;
}

/* ---------------------------------------------------------------------------
 * DIRECT DAC (DSP command 10h): one sample per command, no DMA.
 *
 * Another World plays all of its digitised sound this way: a timer interrupt
 * at the sample rate writes 10h and a byte, thousands of times a second. There
 * is no transfer and no rate register, so the rate is whatever the guest's own
 * clock makes it -- and the frame loop already renders each audio buffer for
 * the GUEST time that has passed since the last one (x86_speaker_render, same
 * clock). So the samples written during a window are simply spread evenly over
 * that window's output: N queued bytes become `frames` output samples, each
 * held (zero-order) until the next. A timer-driven stream is evenly spaced, so
 * that recovers its rate to within one window and costs no timestamps.
 *
 * The FIFO comes from the host's allocator (x86_io_alloc, the AHB heap in the
 * core) on the FIRST 10h, so titles that never use the DAC pay nothing. With
 * no allocator (the bare-metal harness) the byte is counted and dropped, which
 * is the old behaviour.
 *
 * A window with no samples adds nothing: the DAC is taken as back at centre.
 * x86_sb_dac_writes counts every sample; a full FIFO keeps the newest.
 */
#define SB_DAC_FIFO 4096u               /* power of two: ~0.37 s at 11 kHz */
void *(*x86_io_alloc)(uint32_t bytes);
volatile uint32_t x86_sb_dac_writes;    /* 10h samples accepted (free-running) */
static uint8_t *sb_dac_buf;
static uint32_t sb_dac_read;            /* render position, same counter base */

X86_SB_TEXT(sb_dac_put) static void sb_dac_put(uint8_t v)
{
    if (!sb_dac_buf && x86_io_alloc)
        sb_dac_buf = (uint8_t *)x86_io_alloc(SB_DAC_FIFO);
    if (sb_dac_buf)
        sb_dac_buf[x86_sb_dac_writes++ & (SB_DAC_FIFO - 1u)] = v;
}

/*
 * THE RENDER IS A RESAMPLER WITH A STEADY RATE (2026-11-21).
 *
 * It used to spread whatever had arrived since the last call evenly over that
 * call's output. But the guest runs in bursts -- its slice, then the wait for
 * the panel -- and the audio is pumped on the DMA's clock, so one window got
 * forty samples and the next a hundred and thirty: every window was played at
 * its own speed. On the console Another World's music came out with the pitch
 * of each note wandering (661-684 Hz for one sustained note on a recording),
 * which is what "the music does not sound right" was.
 *
 * Now the samples wait in the FIFO and are read out at a rate that only moves
 * slowly: the average arrivals per output sample -- an exponential mean, 1/8
 * per window for the first 64 windows so it settles within a second, 1/256
 * after -- nudged in PROPORTION to how far the queue is from two windows'
 * worth, by 3% at most. (Switching the rate in steps was tried first and is
 * its own wobble: +-15 Hz on a 430 Hz note in the model, against +-6 this
 * way and +-149 for the old code.) Output is interpolated between neighbours,
 * not held. Nothing plays until two windows have arrived; an empty FIFO holds
 * the last sample instead of snapping back to centre; eight windows with no
 * arrivals end the stream.
 */
static uint32_t sb_dac_seen;            /* x86_sb_dac_writes at the last render */
static uint32_t sb_dac_avg;             /* arrivals per output sample, 16.16; 0 = stopped */
static uint32_t sb_dac_pos;             /* fraction into the current sample, 0.16 */
static uint32_t sb_dac_idle;
static uint32_t sb_dac_wins;            /* windows since the stream started */

X86_SB_TEXT(sb_dac_render) static void sb_dac_render(int16_t *dst, unsigned frames, int16_t amplitude)
{
    uint32_t wr = x86_sb_dac_writes;
    uint32_t arr = wr - sb_dac_seen, fill = wr - sb_dac_read;
    uint32_t inst, target, step;

    sb_dac_seen = wr;
    if (!sb_dac_buf || !frames)
        return;
    if (arr) {
        sb_dac_idle = 0;
    } else if (++sb_dac_idle > 8u) {
        sb_dac_avg = 0;                 /* the stream is over */
        sb_dac_read = wr;
        return;
    }
    if (fill > SB_DAC_FIFO) {           /* overrun: keep the newest half */
        fill = SB_DAC_FIFO / 2u;
        sb_dac_read = wr - fill;
    }
    inst = (arr << 16) / frames;
    if (!sb_dac_avg) {
        if (fill < 2u * arr || !arr)
            return;                     /* queue two windows before the first */
        sb_dac_avg = inst;
        sb_dac_pos = 0;
        sb_dac_wins = 0;
    } else {
        sb_dac_avg += (uint32_t)(((int32_t)inst - (int32_t)sb_dac_avg)
                                 >> (sb_dac_wins < 64u ? 3 : 8));
        if (!sb_dac_avg)
            sb_dac_avg = 1u;
        sb_dac_wins++;
    }
    /* Two windows' worth queued is the aim; lean on the rate to get there. */
    target = (uint32_t)(((uint64_t)sb_dac_avg * frames) >> 15);
    if (!target)
        target = 1u;
    {
        int32_t err = (int32_t)fill - (int32_t)target;
        if (err > (int32_t)target)
            err = (int32_t)target;
        if (err < -(int32_t)target)
            err = -(int32_t)target;
        step = (uint32_t)((int32_t)sb_dac_avg
                          + ((int32_t)(sb_dac_avg >> 5) * err) / (int32_t)target);
    }

    for (unsigned i = 0; i < frames; i++) {
        uint32_t adv;
        int32_t s0, s1, v, o;
        if (!fill)
            break;                      /* nothing queued at all */
        s0 = sb_dac_buf[sb_dac_read & (SB_DAC_FIFO - 1u)];
        s1 = fill > 1u ? sb_dac_buf[(sb_dac_read + 1u) & (SB_DAC_FIFO - 1u)] : s0;
        v = (s0 << 8) + (((s1 - s0) * (int32_t)(sb_dac_pos >> 8)));
        o = dst[i] + (((v - 32768) * amplitude) >> 15);
        dst[i] = (int16_t)(o > 32767 ? 32767 : (o < -32768 ? -32768 : o));
        sb_dac_pos += step;
        adv = sb_dac_pos >> 16;
        sb_dac_pos &= 0xFFFFu;
        if (adv >= fill) {              /* ran dry: hold the newest sample */
            adv = fill - 1u;
            sb_dac_pos = 0;
        }
        sb_dac_read += adv;
        fill -= adv;
    }
}

/*
 * Render one frame's worth of SB output on top of whatever is already in the
 * buffer, and BY DOING SO advance the transfer. There is no other clock.
 *
 * The resampler is a zero-order hold on a 16.16 accumulator: one add and one
 * compare per output sample, a source fetch only when the accumulator crosses.
 * That is deliberately the cheap one. Linear interpolation would cost one
 * multiply-add per output sample -- 800 of them at 48 kHz/60 fps, which is host
 * C and not the interpreter -- and is affordable if the aliasing is judged
 * audible on silicon; it is a one-line change here and NOT a re-architecture.
 * What ZOH does not do is get the pitch wrong, which is the failure that would
 * matter: the accumulator carries the fraction across frame boundaries, so a
 * 11,025 Hz stream is 11,025 Hz and not 11,025 rounded to a frame's worth.
 *
 * Returns the number of output samples the SB contributed.
 */
/*
 * THE CARD'S OUTPUT GOES THROUGH A SHORT QUEUE, BECAUSE A BLOCK ENDS MID-HALF.
 *
 * The transfer advances only here, at the refill. A single-cycle block (0x14)
 * that ran out half-way through a 16.7 ms half used to leave the REST of that
 * half silent: the guest takes the IRQ and starts the next block only when it
 * runs again, after the half was already written. A talkie streams speech as
 * one such block per chunk, so every chunk boundary was a hole of up to a
 * half -- the micro-cuts in MI2's voices, ~12 ms inside a word against the
 * MONSTER.SOU original (owner's recording, 2026-11-03). So samples are made
 * up to 1.5 halves AHEAD into a ring and the half is mixed from the ring: a
 * block that ends early leaves the queue to cover the gap, and the next block
 * fills it back up on the following refill. The DMA simply runs 1-1.5 halves
 * ahead of the speaker, as a real card's FIFO and buffer do. 4 KB of AHB; if
 * that allocation is refused the card is mute rather than wrong.
 */
#define SB_RING 2048u                   /* int16 samples; >= 2.5 x 800 */
static int16_t *sb_ring;
static uint32_t sb_ring_w, sb_ring_r;
static int16_t  sb_hist[8] __attribute__((aligned(4)));  /* the last eight samples, sbp.last the newest */
static uint8_t  sb_prime;               /* next fetch starts a transfer: no ramp in */

/*
 * AN AUTO-INIT TRANSFER IS SERVED AS TIME GOES BY, NOT A HALF AT A TIME (2026-12-27).
 *
 * A half is 16.7 ms, and Ms. Pac PC's blocks are 256 bytes at 16,129 Hz: 15.9.
 * One refill in twenty ended two of them at once. The line is one line: the
 * second interrupt was lost (650 blocks, 618 interrupts in ten seconds), and a
 * driver that keeps its own "which half" was from then on writing the half that
 * was being played -- old music, over and over, until the next loss put it right.
 * So x86_sb_tick() runs between two refills as well, up to where the card would
 * be by now, and the guest gets its interrupt, and its time to refill, in between.
 *
 * And NEVER THE END OF A SECOND BLOCK WHILE THE FIRST ONE'S INTERRUPT WAITS: a
 * card would go on, but its guest is never held for a page of the card or for the
 * panel. The transfer stands still instead, until the guest has RUN for a tenth of a
 * second without answering (SB_WAIT_TICKS of its clock, and SB_WAIT_HALVES of ours) --
 * a driver that has stopped answering for good gets the card it expects. By our clock
 * alone, a tenth of a second of loading lost Ms. Pac PC one or two. Only for a guest
 * that has answered before and has IRQ 5 open: without a handler there is nobody
 * to wait for.
 *
 * THE FIRST BLOCK IS NOT KEPT WAITING, if the queue holds all of it: its bytes were
 * there when the transfer was started. Ms. Pac PC gives its card 20 vertical
 * retraces to interrupt, 286 ms, and for a frame after a load the guest's clock
 * (x86_pit_rt_kips, measured over the frame before) runs many times too fast: 20
 * retraces went by in some 15 ms, the block was still being served at 16, and the
 * title went on with no sound at all -- three starts out of four on the console.
 */
#define SB_FIRST       (SB_RING - 48u)
#define SB_LEAD        200u             /* samples made ahead of the clock: 4 ms, a late pump */
/*
 * AND A QUEUE BEHIND THE CARD, FOR A GUEST THAT IS LATE (2026-12-28). Doom, Heretic and
 * Hexen are not run while the picture is painted, and the card waits for them (`tick`,
 * sb_make()). So a transfer begins this many samples
 * of silence later than the clock, the card where it always was, and what the guest
 * owes is made up at one and a half times the card's pace: at once, a guest that
 * refills outside its handler would be read before it has.
 */
#define SB_SLACK       1000u            /* 21 ms; with SB_LEAD and a half, under SB_RING */
volatile uint32_t x86_sb_slack = SB_SLACK;
volatile uint32_t x86_sb_dry;           /* output samples with a transfer on and nothing to play */
#define SB_KEEP        320u             /* 7 ms: less than this and the queue comes first */
#define SB_WAIT_HALVES 6u               /* 0.1 s */
#define SB_WAIT_TICKS  119318u          /* 0.1 s of the PIT */
#define SB_MUTE_HALVES 15u              /* 0.25 s with no answer: see the mix */
static uint8_t sb_acked;                /* the guest has read 22Eh / 22Fh */
static uint8_t sb_held;                 /* halves without an answer: the interrupt's, or a look at the ring */
volatile uint32_t x86_sb_waits;         /* refills cut short for it */

static int sb_answers(void) { return sb_acked && sbp.autoinit && !(pic_imr & 0x20u); }

/*
 * FROM THE CARD'S RATE TO OURS: EIGHT TAPS (2026-12-27).
 *
 * A straight line between two samples was the answer to the zero-order hold
 * (2026-11-06), and it leaves its images: a 7.8 kHz tone at 22,222 Hz came with
 * another at 14.4 kHz only 11 dB under it, and lost 4 dB of its own. An 8-bit effect
 * at 11 kHz is all hiss from there up. A windowed sinc (Kaiser, beta 4, cut at .42 of
 * the source's rate) has them 40 dB under up to .4 of the rate. 33 phases, the
 * nearest one; the second half is the first one read backwards. Q14, each row adds
 * up to 16,384: a level goes through as it is. Four source samples of latency.
 */
static const int16_t sb_fir[17][8] __attribute__((aligned(4))) = {
    {   561, -1384,  2236, 13662,  2236, -1384,   561,  -104 },
    {   536, -1268,  1823, 13648,  2665, -1498,   584,  -106 },
    {   507, -1149,  1427, 13602,  3108, -1606,   603,  -108 },
    {   477, -1028,  1049, 13521,  3563, -1709,   619,  -108 },
    {   445,  -907,   689, 13409,  4030, -1805,   630,  -107 },
    {   412,  -786,   349, 13262,  4507, -1892,   637,  -105 },
    {   377,  -666,    29, 13085,  4991, -1970,   638,  -100 },
    {   342,  -549,  -269, 12877,  5480, -2037,   634,   -94 },
    {   307,  -434,  -547, 12637,  5974, -2091,   624,   -86 },
    {   272,  -323,  -802, 12369,  6469, -2133,   608,   -76 },
    {   237,  -216, -1035, 12074,  6963, -2161,   586,   -64 },
    {   204,  -114, -1246, 11751,  7455, -2173,   557,   -50 },
    {   171,   -18, -1434, 11403,  7942, -2168,   521,   -33 },
    {   139,    73, -1600, 11033,  8422, -2146,   478,   -15 },
    {   109,   157, -1744, 10641,  8893, -2106,   428,     6 },
    {    80,   235, -1866, 10229,  9352, -2046,   371,    29 },
    {    54,   307, -1966,  9796,  9798, -1966,   307,    54 },
};

/* Two taps: v += lo * lo + hi * hi (smlad), or crossed (smladx). */
#ifdef X86_SB_HOST
#define SB_MAC(op, v, s, h) ((v) = sb_host_##op((s), (h), (v)))
#else
#define SB_MAC(op, v, s, h) __asm__ (#op " %0, %1, %2, %0" : "+r" (v) : "r" (s), "r" (h))
#endif

X86_SB_TEXT(sb_between) __attribute__((optimize("unroll-loops"))) static int16_t sb_between(uint32_t frac)
{
    typedef uint32_t __attribute__((may_alias)) pair_t;
    const uint32_t p = (frac + 0x400u) >> 11;
    const pair_t *s = (const pair_t *)(const void *)sb_hist;
    int32_t v = 0x2000;

    if (p <= 16u) {
        const pair_t *h = (const pair_t *)(const void *)sb_fir[p];
        for (unsigned i = 0; i < 4u; i++)
            SB_MAC(smlad, v, s[i], h[i]);
    } else {
        const pair_t *h = (const pair_t *)(const void *)sb_fir[32u - p];
        for (unsigned i = 0; i < 4u; i++)
            SB_MAC(smladx, v, s[i], h[3u - i]);
    }
    v >>= 14;
    return (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
}

/*
 * THE SAME, A RUN AT A TIME, for what nearly every title plays: 8-bit PCM, mono or
 * stereo. One output sample was five calls, each reading its state back from memory:
 * 5.4% of the console in Pinball Illusions, 4.9 in Dark Forces (PC samples,
 * 2026-12-27). A run ends before anything that is not a plain sample -- the last
 * one of a block, the DMA's terminal count, the end of the page -- and those go
 * through sb_next_sample() below, so the samples are the same ones, bit for bit
 * (tests/host_sb.c). 0: none could be made this way.
 */
#ifndef X86_SB_RUN
#define X86_SB_RUN 64u
#endif
X86_SB_TEXT(sb_make_run) static unsigned sb_make_run(uint32_t room, uint32_t step)
{
    typedef uint32_t __attribute__((may_alias, aligned(2))) half_pair_t;
    dma_chan_t *const c = &dma_ch[sbp.dma8];
    if (!sbp.active || sbp.bits16 || sbp.adpcm_fmt || sbp.silent || sb_prime
        || sbp.blk_left < 2u || c->masked || (c->mode & 0x20u))
        return 0;

    const unsigned stereo = sbp.stereo != 0;
    const uint32_t at = ((uint32_t)c->page << 16) | (uint32_t)c->cur_addr;
    const uint8_t *p = sb_map(at);
    if (!p)
        return 0;
    uint32_t m = sbp.blk_left - 1u, k = (sb_win_end - at) >> stereo;
    if (m > k) m = k;
    k = (uint32_t)c->cur_count >> stereo;
    if (m > k) m = k;
    if (m > X86_SB_RUN) m = X86_SB_RUN;

    int16_t line[8u + X86_SB_RUN], *h = line;
    for (unsigned i = 0; i < 8u; i++)
        line[i] = sb_hist[i];
    const int32_t flip = sbp.sign ? 0 : 128;
    const uint8_t *const p0 = p;
    const uint32_t w0 = sb_ring_w;
    uint32_t frac = sbp.frac, w = w0;

    for (; room; room--) {
        while (frac >= 0x10000u) {
            if (!m)
                goto out;
            m--;
            int32_t v = sbp.sign ? (int8_t)*p : (int32_t)*p - flip;
            p++;
            if (stereo) {
                v += sbp.sign ? (int8_t)*p : (int32_t)*p - flip;
                p++;
                v *= 128;
            } else
                v *= 256;
            h++;
            h[7] = (int16_t)v;
            frac -= 0x10000u;
        }
        const half_pair_t *const q = (const half_pair_t *)(const void *)h;
        const uint32_t ph = (frac + 0x400u) >> 11;
        int32_t v = 0x2000;
        if (ph <= 16u) {
            const uint32_t *const t = (const uint32_t *)(const void *)sb_fir[ph];
            SB_MAC(smlad, v, q[0], t[0]); SB_MAC(smlad, v, q[1], t[1]);
            SB_MAC(smlad, v, q[2], t[2]); SB_MAC(smlad, v, q[3], t[3]);
        } else {
            const uint32_t *const t = (const uint32_t *)(const void *)sb_fir[32u - ph];
            SB_MAC(smladx, v, q[0], t[3]); SB_MAC(smladx, v, q[1], t[2]);
            SB_MAC(smladx, v, q[2], t[1]); SB_MAC(smladx, v, q[3], t[0]);
        }
        v >>= 14;
        sb_ring[w++ & (SB_RING - 1u)] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
        frac += step;
    }
out:
    k = (uint32_t)(p - p0);
    if (k) {
        c->cur_addr = (uint16_t)(c->cur_addr + k);
        c->cur_count = (uint16_t)(c->cur_count - k);
        x86_sb_dma_bytes += k;
        sbp.blk_left -= k >> stereo;
        sb_is_dry = 0;
        for (unsigned i = 0; i < 8u; i++)
            sb_hist[i] = h[i];
        sbp.last = h[7];
    }
    sbp.frac = frac;
    sb_ring_w = w;
    return w - w0;
}

X86_SB_TEXT(sb_make) static unsigned sb_make(uint32_t want, unsigned sample_rate)
{
    unsigned n = 0;
    const int wait = sb_answers() && (!sb_irq_line || sb_held < SB_WAIT_HALVES
                                      || x86_pit_ticks() - sb_irq_at < SB_WAIT_TICKS);
    const uint32_t step = (uint32_t)(((uint64_t)sbp.rate << 16) / sample_rate);
    /* A BLOCK FOR EVERY TIMER TICK THE GUEST HAS HANDLED. DMX mixes in its 140 Hz task,
       the block after the one the 8237 is in, however many interrupts came since. A
       paint is 8 to 12 ms in which the guest does not run and the card did: two blocks
       ended, the ticks owed came one behind the other and found the same position, and
       a block was played a lap old (Doom, one in five on the console). So the next one
       does not end before a tick has come and gone since the last, as long as the queue
       has something left; a timer too slow for that is no mixer's.
       tests/host_sb_late.c. */
    const int tick = sbp.autoinit && !sb_first
                     && (uint64_t)x86_pit0_divisor() * sbp.rate * 4u <= (uint64_t)sbp.blk * 3579546u;
    const int whole = (uint64_t)sbp.blk * sample_rate < (uint64_t)sbp.rate * (SB_FIRST - 800u);

    for (;;) {
        const uint32_t goal = whole && sb_first ? SB_FIRST : want, have = sb_ring_w - sb_ring_r;
        if (have >= goal)
            break;
        const unsigned run = sb_make_run(goal - have, step ? step : 1u);
        if (run) {
            n += run;
            continue;
        }
        while (sbp.frac >= 0x10000u) {
            if (sbp.blk_left <= 1u && ((wait && sb_irq_line)
                                       || (tick && have > SB_KEEP && !sb_ticked()))) {
                x86_sb_waits++;
                goto done;
            }
            if (!sb_next_sample())
                goto done;
            sb_is_dry = 0;
            sbp.frac -= 0x10000u;
            for (unsigned i = 0; i < 7u; i++)
                sb_hist[i] = sb_prime ? sbp.last : sb_hist[i + 1u];
            sb_hist[7] = sbp.last;
            sb_prime = 0;               /* a transfer's first sample: held, not
                                           ramped in from the last one */
        }
        sb_ring[sb_ring_w++ & (SB_RING - 1u)] = sb_between(sbp.frac);
        n++;
        sbp.frac += step ? step : 1u;
    }
done:
    /* The window must not outlive the render: between two calls the pager is
       free to move any page, and the livemap is cleared on every re-entry to
       the guest. Holding it would be the live-pointer hazard exactly. */
    sb_win_drop();
    x86_sb_samples += n;
    return n;
}

/* A single-cycle block LONGER than its AUTO-INIT DMA channel's count is a ring the
   guest reads the position of (Pinball Illusions: 1,320 to 6,600 bytes, blocks of
   64 KB). */
X86_SB_TEXT(sb_is_ring) static int sb_is_ring(void)
{
    const dma_chan_t *c = &dma_ch[sbp.bits16 ? sbp.dma16 : sbp.dma8];
    return !sbp.autoinit && (c->mode & 0x10u) && sbp.blk > c->base_count + 1u;
}

/* How far ahead of the clock a transfer is served: 0, not by the clock at all. The
   ring is, too, or the position its guest mixes at jumps 370 bytes at a time; a
   whole half ahead, for the gap at the end of its block. */
X86_SB_TEXT(sb_lead) static uint32_t sb_lead(unsigned frames)
{
    return sbp.autoinit ? SB_LEAD + x86_sb_slack : sb_is_ring() ? frames : 0u;
}

static uint32_t sb_paced;               /* output samples of time since the last serving */
/* What an auto-init transfer may be served up to now: all that is due, or less if it
   is making up for a guest that was late. `t`: samples played since the half began. */
X86_SB_TEXT(sb_pace) static uint32_t sb_pace(uint32_t goal, uint32_t t, int half)
{
    const uint32_t have = sb_ring_w - sb_ring_r;
    uint32_t gone = t > sb_paced ? t - sb_paced : 0u;
    sb_paced = half ? 0u : t;
    gone += gone / 2u + 16u;
    return sbp.autoinit && goal > have + gone ? have + gone : goal;
}

/* A transfer served by the clock begins where the clock is: silence up to there, and
   its slack -- as much of it as leaves room for a first block served at once. */
X86_SB_TEXT(sb_begin) static void sb_begin(uint32_t due, unsigned sample_rate)
{
    if (!sb_prime || sb_ring_r != sb_ring_w)
        return;
    if (sbp.autoinit) {
        const uint64_t first = (uint64_t)sbp.blk * sample_rate / sbp.rate + 16u;
        const uint32_t room = SB_FIRST - due;
        due += x86_sb_slack;
        if (sb_first && first < room && due + first > SB_FIRST)
            due = SB_FIRST - (uint32_t)first;
    }
    while (due--)
        sb_ring[sb_ring_w++ & (SB_RING - 1u)] = 0;
}

/* Between two refills. `due`: output samples played since the last one. */
X86_SB_TEXT(x86_sb_tick) void x86_sb_tick(uint32_t due, unsigned frames, unsigned sample_rate)
{
    const uint32_t lead = sb_lead(frames);

    if (!lead || !sbp.active || sbp.paused || !sbp.rate || !sb_ring)
        return;
    if (due > frames)
        due = frames;
    sb_begin(due, sample_rate);
    (void)sb_make(sb_pace(due + lead, due, 0), sample_rate);
}

/* `hiss_filter`: fourth-order Butterworth at 4 kHz for the console's 48 kHz, two
   biquads one after the other (Q 0.5412 and 1.3066), samples in Q8 and
   coefficients in Q28. The second's input history is the first's output. */
static int32_t sb_lp[6];
uint8_t x86_sb_soft;                /* `[sblaster] hiss_filter`, from src/main.c */

X86_SB_TEXT(sb_soften) static int32_t sb_soften(int32_t v)
{
    int32_t *h = sb_lp, x = v * 256;
    int32_t y = (int32_t)((12299936ll * ((int64_t)x + 2ll * h[0] + h[1])
                           + 318032151ll * h[2] - 98796440ll * h[3]) >> 28);
    int32_t z = (int32_t)((15093710ll * ((int64_t)y + 2ll * h[2] + h[3])
                           + 390269091ll * h[4] - 182208473ll * h[5]) >> 28);
    h[1] = h[0]; h[0] = x;
    h[3] = h[2]; h[2] = y;
    h[5] = h[4]; h[4] = z;
    return z >> 8;
}

X86_SB_TEXT(x86_sb_render_mix) unsigned x86_sb_render_mix(int16_t *dst, unsigned frames, unsigned sample_rate,
                           int16_t amplitude)
{
    sb_dac_render(dst, frames, amplitude);
    if (!sb_ring || !frames || frames > (SB_RING * 2u) / 5u)
        return 0;                       /* no ring: the card is mute, not wrong */

    unsigned n = 0;
    const int ring = sb_is_ring();
    sb_held = (ring ? !(sb_polled & 1u) : sb_irq_line) ? (uint8_t)(sb_held + (sb_held < 255u)) : 0;
    sb_polled &= 2u;
    if (sbp.active && !sbp.paused && sbp.rate && sample_rate) {
        /* Ahead ONLY for single-cycle blocks, which are what leave the hole.
           An AUTO-INIT transfer has no gap to cover, and running ahead of it
           is wrong: a double-buffering driver refills the half that just
           played, and a DMA half shorter than the lead (Dune II's intro
           voices) was read before its refill -- stale data, the crackle that
           replaced the narrator (owner, 2026-11-04). */
        /* 2.5 halves for single-cycle (was 1.5, dc73554): the owner's MI2
           talkie recording of 2026-11-04 still had 10-16 ms holes inside
           words (11.6, 15.3, 34.1 s), i.e. the guest's next block came more
           than the half-half margin late -- typically behind a MONSTER.SOU
           read. 2,000 of the ring's 2,048 samples; ~25 ms more latency. */
        const uint32_t lead = sb_lead(frames);
        if (lead)
            sb_begin(frames, sample_rate);
        n = sb_make(lead ? sb_pace(frames + lead, frames, 1) : 2u * frames + (frames >> 1), sample_rate);
    }
    /* THE SAME BLOCKS OVER AND OVER. A guest that stops answering in the middle of
       its music -- a load, seconds of it on a slow card -- leaves the card playing
       its last buffer round and round: a loud buzz of 40 to 100 Hz, which is the
       worst thing to give a speaker this small at full volume. The transfer goes
       on; it is not heard until the guest answers again -- or, with a ring, reads
       the position again. */
    if (sb_held > SB_MUTE_HALVES && (ring ? sb_polled : sb_answers())) {
        for (unsigned i = 0; i < frames && sb_ring_r != sb_ring_w; i++)
            sb_ring_r++;                /* at the card's own pace, not the whole ring */
        return n;
    }
    int32_t v = 0;
    const int soft = x86_sb_soft;
    for (unsigned i = 0; i < frames && (sb_ring_r != sb_ring_w || v || soft); i++) {
        if (sb_ring_r == sb_ring_w) {
            v -= v / 16 + (v > 0) - (v < 0);    /* cut short: down to nothing, not a step */
            x86_sb_dry += sbp.active;
        }
        else v = ((int32_t)sb_ring[sb_ring_r++ & (SB_RING - 1u)]
                     * amplitude) >> 15;
        int32_t o = (int32_t)dst[i] + (soft ? sb_soften(v) : v);
        dst[i] = (int16_t)(o > 32767 ? 32767 : (o < -32768 ? -32768 : o));
    }
    return n;
}

X86_SB_TEXT(x86_sb_playing) int x86_sb_playing(void) { return sbp.active && !sbp.paused; }

X86_SB_TEXT(sb_start_fmt) static void sb_start_fmt(uint8_t bits16, uint8_t autoinit, uint8_t stereo,
                         uint8_t sign, uint8_t silent, uint32_t samples,
                         uint8_t adpcm_fmt, uint8_t ref);

X86_SB_TEXT(sb_start) static void sb_start(uint8_t bits16, uint8_t autoinit, uint8_t stereo,
                     uint8_t sign, uint8_t silent, uint32_t samples)
{
    sb_start_fmt(bits16, autoinit, stereo, sign, silent, samples, 0, 0);
}

/* The full form. adpcm_fmt is 0 / 2 / 3 / 4 and `ref` says the first byte of
   the transfer is the absolute reference sample. */
X86_SB_TEXT(sb_start_fmt) static void sb_start_fmt(uint8_t bits16, uint8_t autoinit, uint8_t stereo,
                         uint8_t sign, uint8_t silent, uint32_t samples,
                         uint8_t adpcm_fmt, uint8_t ref)
{
    sb_prime = 1;
    sb_first = autoinit;
    /* The output ring is taken at the FIRST DMA transfer, not at the first
       refill: the AHB heap is small on the device, and taking it up front
       left the direct-DAC FIFO (sb_dac_put) nothing -- Another World, which
       never starts a DMA transfer, went silent (owner, 2026-11-04). */
    if (!sb_ring && x86_io_alloc)
        sb_ring = (int16_t *)x86_io_alloc(SB_RING * sizeof(int16_t));
    sbp.adpcm_fmt         = adpcm_fmt;
    sbp.adpcm_ref_pending = adpcm_fmt ? ref : 0u;
    sbp.adpcm_n = sbp.adpcm_i = 0;
    if (adpcm_fmt && !ref) {
        /* No reference byte: the predictor and the step carry over from the
           previous block, which is what an auto-init driver that issues 0x75
           once and 0x74 thereafter depends on. On the FIRST such transfer
           there is nothing to carry, and mid-scale is the only defensible
           start -- 0 would open every such stream with a full-scale step. */
        if (!sbp.active)
            sbp.adpcm_ref = 128u, sbp.adpcm_step = 0u;
    }
    sbp.bits16   = bits16;
    sbp.autoinit = autoinit;
    sbp.stereo   = stereo;
    sbp.sign     = sign;
    sbp.silent   = silent;
    if (samples)
        sbp.blk = samples;
    if (!sbp.blk)
        sbp.blk = 1;
    sbp.blk_left = sbp.blk;
    sbp.frac     = 0x10000u;          /* fetch on the first output sample   */
    sbp.paused   = 0;
    sbp.active   = 1;
    sb_win_drop();
    if (silent)
        x86_sb_adpcm_silenced++;
    x86_sb_starts++;
    /* A TINY SINGLE-CYCLE TRANSFER COMPLETES NOW. The engine only runs inside
       the frame's render, so a 1-byte probe -- the iMUSE drivers' IRQ test
       (Monkey Island 2, Indy 4 CD: 40h, 14h len 0) -- got its interrupt up to
       a frame later. A card at 11 kHz takes ~0.1 ms; the driver's wait is a
       short spin, and it timed out and masked IRQ 5 ("Unable to initialize
       SoundDriver") or not, depending on where in the frame it ran. 16
       samples is under 1.5 ms at 11 kHz: nothing audible is dropped. */
    if (!autoinit && sbp.blk <= 16u) {
        while (sb_next_sample())
            ;
        sb_win_drop();
    }
}

X86_SB_TEXT(sb_stop) static void sb_stop(void)
{
    sbp.active = 0;
    sbp.paused = 0;
    sb_win_drop();
}

/* ---------------------------------------------------------------------------
 * THE CT1745 MIXER at 0x224 (index) / 0x225 (data).
 *
 * The volumes (master, voice, FM) are the gains the frame loop mixes the card
 * and the synthesiser with: 2 dB a step of 32, as DOSBox-X's SB16, but counted
 * from the level a card has when it is switched on (24, which is the old pairs'
 * 0xCC) and not from 31. Down from 31, a driver that writes the card's own
 * default in master and voice plays 24 dB down, and this console's speaker has
 * nothing to make up for it. At that level or over it, sound is as it comes.
 * Line, mic, CD and tone stay a register file. Three indices more are NOT a
 * plain store:
 *
 *   0x80  IRQ select   -- bit 1 is IRQ 5, which is what BLASTER advertises
 *   0x81  DMA select   -- bit 1 is DMA 1, bit 5 is DMA 5; HONOURED, so a driver
 *                         that picks a different channel gets that channel
 *   0x82  IRQ status   -- READ ONLY, and derived from the live interrupt. This
 *                         is how an SB16 driver's handler decides whether to
 *                         acknowledge the 8-bit or the 16-bit line, so a
 *                         constant here sends it to acknowledge the wrong one
 *                         and the interrupt is never dropped.
 */
static uint8_t mixer_idx;
static uint8_t mixer_regs[0x48] = {   /* as mixer_reset() leaves them: the card is on before anybody asks */
    [0x04] = 0xCC, [0x22] = 0xCC, [0x26] = 0xCC, [0x30] = 0xC0, [0x31] = 0xC0,
    [0x32] = 0xC0, [0x33] = 0xC0, [0x34] = 0xC0, [0x35] = 0xC0 };

/* Voice and FM, 256 = as they come. In the core: the frame loop reads them. */
volatile uint16_t x86_mix_gain[2] = { 256, 256 };
static uint8_t mix_lv[6] = { 31, 31, 31, 31, 31, 31 };  /* master, voice, FM: L, R */

X86_SB_TEXT(mix_vol) static uint32_t mix_vol(unsigned lv)       /* 65536 = 0 dB */
{
    uint32_t g = 65536u;
    for (unsigned n = lv; n < 24u; n++)
        g = (g * 52057u) >> 16;                   /* -2 dB */
    return g;
}

/* The speaker is one: the mean of the two sides. */
X86_SB_TEXT(mix_update) static void mix_update(void)
{
    for (unsigned s = 0; s < 2u; s++) {
        uint32_t g = 0;
        for (unsigned c = 0; c < 2u; c++)
            g += (mix_vol(mix_lv[c]) >> 8) * (mix_vol(mix_lv[2u + 2u * s + c]) >> 8);
        x86_mix_gain[s] = (uint16_t)(g >> 9);
    }
}

X86_SB_TEXT(mixer_reset) static void mixer_reset(void)
{
    memset(mix_lv, 31, sizeof(mix_lv));
    mix_update();
    memset(mixer_regs, 0, sizeof(mixer_regs));    /* mic, CD, line, tone: 0 */
    mixer_regs[0x04] = mixer_regs[0x22] = mixer_regs[0x26] = 0xCC;  /* voice, master, FM: the old pairs */
    memset(mixer_regs + 0x30, 0xC0, 6);           /* master, voice, MIDI, L and R */
    sbp.dma8 = 1;
    sbp.dma16 = 5;
}

X86_SB_TEXT(mixer_read) static uint32_t mixer_read(void)
{
    switch (mixer_idx) {
    case 0x80: return 0x02u;                       /* IRQ 5                 */
    case 0x81:
        return (uint32_t)((1u << sbp.dma8) |
                          (sbp.dma16 < 8u ? (1u << sbp.dma16) : 0u));
    case 0x82:
        /* Bit 2 is the MPU-401 line and we have no MIDI port, so it is 0 --
           not set "for completeness", which would send a handler looking for a
           UART that is not there. */
        return sb_irq_kind;
    default:
        return mixer_idx < sizeof(mixer_regs) ? mixer_regs[mixer_idx] : 0u;
    }
}

X86_SB_TEXT(mixer_write) static void mixer_write(uint8_t v)
{
    switch (mixer_idx) {
    case 0x00: mixer_reset(); return;
    case 0x82: return;                             /* read only             */
    case 0x81: {
        /* Honour the selection. A driver told 4.05 is entitled to move the
           channel, and a card that ignores that plays from whichever channel we
           assumed -- i.e. from the wrong guest buffer, silently. */
        static const int8_t dma8_of[8]  = { 0, 1, -1, 3, -1, -1, -1, -1 };
        for (unsigned i = 0; i < 4; i++)
            if ((v & (1u << i)) && dma8_of[i] >= 0)
                sbp.dma8 = (uint8_t)dma8_of[i];
        for (unsigned i = 5; i < 8; i++)
            if (v & (1u << i))
                sbp.dma16 = (uint8_t)i;
        return;
    }
    default: {
        const unsigned r = mixer_idx;
        int p = r == 0x22u ? 0 : r == 0x04u ? 2 : r == 0x26u ? 4 : -1;
        if (r >= sizeof(mixer_regs))               /* never folded: 44h, the treble, is not 04h, the voice */
            return;
        mixer_regs[r] = v;
        if (p >= 0) {                              /* a pair of the SB Pro's: four bits a side */
            mix_lv[p] = (uint8_t)(((v & 0xF0u) >> 3) | 1u);
            mix_lv[p + 1] = (uint8_t)(((v & 0x0Fu) << 1) | 1u);
            mixer_regs[0x30 + p] = (uint8_t)(mix_lv[p] << 3);
            mixer_regs[0x31 + p] = (uint8_t)(mix_lv[p + 1] << 3);
        } else if (r - 0x30u < 6u) {               /* one side of the SB16's: five */
            static const uint8_t pair[3] = { 0x22, 0x04, 0x26 };
            p = (int)((r - 0x30u) & ~1u);
            mix_lv[r - 0x30u] = (uint8_t)(v >> 3);
            mixer_regs[pair[p >> 1]] =
                (uint8_t)(((mix_lv[p] & 0x1Eu) << 3) | (mix_lv[p + 1] >> 1));
        } else
            return;
        mix_update();
        return;
    }
    }
}

X86_SB_TEXT(dsp_push) static void dsp_push(uint8_t v)
{
    uint8_t next = (uint8_t)((dsp.out_tail + 1u) & 7u);
    if (next == dsp.out_head)
        return;
    dsp.out[dsp.out_tail] = v;
    dsp.out_tail = next;
}

X86_SB_TEXT(dsp_read_data) static uint32_t dsp_read_data(void)
{
    if (dsp.out_head == dsp.out_tail) {
        x86_sb_reads_empty++;
        return 0xFFu;                /* an empty DSP buffer floats high    */
    }
    uint8_t v = dsp.out[dsp.out_head];
    dsp.out_head = (uint8_t)((dsp.out_head + 1u) & 7u);
    return v;
}

/*
 * How many ARGUMENT bytes follow a command. Getting this wrong is the one way
 * this block can wedge a guest: an argument mistaken for a command makes every
 * later byte a command, and a command mistaken for an argument swallows the
 * next one.
 *
 * THIS TABLE IS PART OF THE 4.05 CLAIM. A DSP that answers E1h with 4.05 and
 * then mis-parses the 0xBx/0xCx block -- which is THREE arguments, not two, and
 * exists on no earlier part -- desynchronises on the very first thing an SB16
 * driver does after detection. The version constant and this table have to move
 * together, and they did.
 */
X86_SB_TEXT(dsp_cmd_args) static uint8_t dsp_cmd_args(uint8_t c)
{
    if (c >= 0xB0u && c <= 0xCFu)
        return 3;                     /* SB16: mode byte, then length-1 LE */
    switch (c) {
    case 0x10:                        /* direct DAC output                 */
    case 0x40:                        /* time constant                     */
    case 0xE0:                        /* DSP identify                      */
    case 0xE2:                        /* DMA identification                */
    case 0xE4:                        /* write test register               */
    case 0x38:                        /* a byte to the MIDI port           */
        return 1;
    case 0x14: case 0x15:             /* 8-bit single-cycle DMA output     */
    case 0x16: case 0x17:             /* 2-bit ADPCM                       */
    case 0x24:                        /* 8-bit DMA input                   */
    case 0x41: case 0x42:             /* SB16 output / input sample rate   */
    case 0x48:                        /* set DMA block size                */
    case 0x80:                        /* silence                           */
    case 0x74: case 0x75:             /* 4-bit ADPCM                       */
    case 0x76: case 0x77:             /* 2.6-bit ADPCM                     */
        return 2;
    default:
        return 0;
    }
}

/* The 8-bit block length, in SAMPLES, from a 2.x transfer command's arguments
   -- or, for an auto-init command that carries none, from the 0x48 block. */
X86_SB_TEXT(dsp_len) static uint32_t dsp_len(void)
{
    return (uint32_t)dsp.args[0] | ((uint32_t)dsp.args[1] << 8);
}

X86_UC_TEXT(dsp_e2) static void dsp_e2(void)
{
    /* The card works out a byte from the argument and what came before and
       writes it to memory by DMA (DOSBox-X's sblaster.cpp, The DOSBox Team, GPL
       v2 or later). It is a LOCK: Creative's CT-VOICE driver keeps the address of
       its "play" routine scrambled and this puts it right. Left out, Supaplex's
       first effect jumped to nowhere (2026-12-30). */
    const dma_chan_t *d = &dma_ch[sbp.dma8];
    uint8_t *p = (uint8_t *)x86_guest_ptr((uint32_t)d->page << 16 | d->cur_addr, 1);
    const uint32_t x = dsp.e2_xor;
    dsp.e2_add += dsp.args[0] ^ x;
    dsp.e2_xor = (uint8_t)((x * 0x101u) >> 2);
    sbp.bits16 = 0;
    if (p && sb_dma_unit() != SB_DMA_END)
        *p = dsp.e2_add;
}

X86_SB_TEXT(dsp_exec) static void dsp_exec(uint8_t c)
{
    /*
     * The SB16 generic block. One command byte encodes the whole transfer:
     *   0xB0 = 16-bit, 0xC0 = 8-bit
     *   bit 3  0 = D/A (playback), 1 = A/D (record)
     *   bit 2  auto-init
     *   bit 1  FIFO (a bus detail; nothing here depends on it)
     * and the MODE byte that follows carries bit 4 = signed, bit 5 = stereo.
     * The length is in SAMPLES minus one, left and right counted apart: 512 bytes of
     * 8-bit stereo are 256 frames, and the driver writes 511. Read as frames, every
     * stereo block was twice as long as asked for. Doom, Heretic and Hexen (DMX, 8-bit
     * stereo) got half their interrupts, mixed every other 256 bytes, and the other
     * half of the ring was the last lap's: their effects came out chopped (owner,
     * 2026-12-28; the ring watched on the console).
     */
    if (c >= 0xB0u && c <= 0xCFu) {
        if (c & 0x08u) {              /* A/D: there is no input source      */
            x86_sb_dma_refused++;
            return;
        }
        uint8_t bits16 = (uint8_t)(c < 0xC0u);
        uint8_t mode   = dsp.args[0];
        uint32_t len   = ((uint32_t)dsp.args[1] |
                          ((uint32_t)dsp.args[2] << 8)) + 1u;
        const uint8_t stereo = (uint8_t)((mode & 0x20u) != 0u);
        sb_start(bits16, (uint8_t)((c & 0x04u) != 0u), stereo,
                 (uint8_t)((mode & 0x10u) != 0u), 0, stereo ? (len + 1u) >> 1 : len);
        return;
    }

    switch (c) {
    case 0xE1:
        /* DSP 4.05. This is the identity a title tests to decide whether it may
           use the 16-bit channel, the mixer and the 0xBx/0xCx block, and all
           three are implemented above -- the number is a claim about this file,
           not a wish. */
        dsp_push(4); dsp_push(5);
        break;
    case 0xE0:                        /* identify: the argument, inverted  */
        dsp_push((uint8_t)~dsp.args[0]);
        break;
    case 0xE2: dsp_e2(); break;       /* DMA identification */
    case 0xE4: dsp.test_reg = dsp.args[0]; break;
    case 0xE8: dsp_push(dsp.test_reg); break;
    case 0xE3:
        /* The copyright string. A reader loops until it sees a NUL and silence
           there is a HANG, so we answer with the terminator and no string.
           Nothing can be computed from an empty string; something can be
           computed from an INVENTED one, which is why there is not one here. */
        dsp_push(0);
        break;
    /*
     * 0xF2 / 0xF3 -- REQUEST AN INTERRUPT, with no transfer behind it. This is
     * how a driver FINDS its IRQ: it hooks several vectors, asks the card to
     * assert its line, and sees which handler runs. Answering "unknown" here
     * is not a missing frill -- the driver concludes the card's interrupt does
     * not work and falls back to the PC speaker, which is exactly what PRINCE
     * OF PERSIA does (its whole DSP conversation is E0 E0 E1 F2 and then it
     * never touches 0x22x again).
     *
     * The line is asserted through sb_irq_assert() so it goes through the same
     * 8259 path, the same IMR enforcement and the same mixer-0x82 kind bits as
     * a real terminal count -- the driver's handler acknowledges it the normal
     * way and nothing here is a special case downstream. 0xF3 is the 16-bit
     * line; sbp.bits16 is what sb_irq_assert() reads, so it is set for the
     * assert and put back, rather than duplicating the function.
     */
    case 0xF2:
    case 0xF3: {
        uint8_t saved = sbp.bits16;
        sbp.bits16 = (uint8_t)(c == 0xF3u);
        sb_irq_assert();
        sbp.bits16 = saved;
        x86_sb_irq_requests++;
        /* AND DELIVER IT NOW, not at the next sub-slice boundary. A detect
           routine unmasks IRQ 5, sends this byte, spins a few hundred
           microseconds and RE-MASKS; a sub-slice is thousands of guest
           instructions, so a retry from the frame loop arrives after the
           window has closed and reads as "the card's interrupt does not
           work". This is the one interrupt whose latency the guest measures,
           so it is taken at the next instruction boundary -- which is what the
           hardware does. Everything else about delivery (the IMR, the ISR
           latch, the mixer kind bits) is x86_sb_raise_irq()'s, unchanged. */
        if (x86_sb_raise_irq(cpu_state_ptr))
            /* AND MAKE THE INTERPRETER LOOK. x86_sb_raise_irq() drops
               pit_counter only when cpu->eflags says IF is set, which is
               right at its usual call site (the frame loop, where the state
               has been saved) and WRONG here: this runs INSIDE an
               instruction, and IF lives in R11 for the whole slice, so
               cpu->eflags is whatever it was at the last exit. The check
               that matters is .handle_pit_or_irq's own TST on R11 -- it
               gates delivery on the live IF and falls through to a timer
               exit if the guest has interrupts off. So arm the boundary
               unconditionally and let the interpreter decide; the cost of
               being wrong is one early slice exit, once per F2h. */
            x86_pit_counter_forced(1);
        break;
    }

    case 0xD1: dsp.speaker_on = 1; break;
    case 0xD3: dsp.speaker_on = 0; break;
    case 0xD8: dsp_push(dsp.speaker_on ? 0xFFu : 0x00u); break;

    /* ---- rate ------------------------------------------------------- */
    case 0x40: {
        /* The time constant is 256 - 1000000/rate, so the rate back out of it
           is 1000000/(256-tc). tc = 0xFF would divide by one and is the
           card's own maximum; anything at or above it is clamped rather than
           dividing by zero. */
        uint32_t tc = dsp.args[0];
        sbp.rate = 1000000u / (256u - (tc > 254u ? 254u : tc));
        x86_sb_rate = sbp.rate;
        break;
    }
    case 0x41:                        /* SB16: the rate outright, big-endian */
        sbp.rate = ((uint32_t)dsp.args[0] << 8) | dsp.args[1];
        if (!sbp.rate)
            sbp.rate = 11025u;
        x86_sb_rate = sbp.rate;
        break;
    case 0x42:                        /* input rate: stored, nothing records */
        break;
    case 0x48:                        /* the auto-init block, in BYTES-1     */
        sbp.blk = dsp_len() + 1u;
        break;

    /* ---- the 2.x transfer commands ---------------------------------- */
    case 0x14: case 0x15:             /* 8-bit PCM, single cycle           */
        sb_start(0, 0, 0, 0, 0, dsp_len() + 1u);
        break;
    case 0x1C:                        /* 8-bit PCM, auto-init, 0x48 block  */
        sb_start(0, 1, 0, 0, 0, 0);
        break;
    case 0x90:                        /* high-speed auto-init  (SB 2.0)    */
        sb_start(0, 1, 0, 0, 0, 0);
        break;
    case 0x91:                        /* high-speed single cycle           */
        sb_start(0, 0, 0, 0, 0, 0);
        break;

    /*
     * ADPCM, DECODED. The ODD command of each pair is the "+reference"
     * spelling and the auto-init forms are all reference forms; the length
     * argument is in BYTES for these, which is why sb_block_tick() ticks per
     * DMA byte here and per sample frame for PCM.
     *
     * x86_sb_adpcm_silenced is no longer reachable from this block. It is kept
     * BECAUSE it is now a regression detector: a non-zero reading means an
     * ADPCM transfer took the silent path again.
     */
    case 0x16:                        /* 2-bit ADPCM                       */
        sb_start_fmt(0, 0, 0, 0, 0, dsp_len() + 1u, 2, 0);
        break;
    case 0x17:                        /* 2-bit ADPCM, +reference           */
        sb_start_fmt(0, 0, 0, 0, 0, dsp_len() + 1u, 2, 1);
        break;
    case 0x74:                        /* 4-bit ADPCM                       */
        sb_start_fmt(0, 0, 0, 0, 0, dsp_len() + 1u, 4, 0);
        break;
    case 0x75:                        /* 4-bit ADPCM, +reference           */
        sb_start_fmt(0, 0, 0, 0, 0, dsp_len() + 1u, 4, 1);
        break;
    case 0x76:                        /* 2.6-bit ADPCM                     */
        sb_start_fmt(0, 0, 0, 0, 0, dsp_len() + 1u, 3, 0);
        break;
    case 0x77:                        /* 2.6-bit ADPCM, +reference         */
        sb_start_fmt(0, 0, 0, 0, 0, dsp_len() + 1u, 3, 1);
        break;
    case 0x1F:                        /* 2-bit ADPCM, auto-init, +ref      */
        sb_start_fmt(0, 1, 0, 0, 0, 0, 2, 1);
        break;
    case 0x7D:                        /* 4-bit ADPCM, auto-init, +ref      */
        sb_start_fmt(0, 1, 0, 0, 0, 0, 4, 1);
        break;
    case 0x7F:                        /* 2.6-bit ADPCM, auto-init, +ref    */
        sb_start_fmt(0, 1, 0, 0, 0, 0, 3, 1);
        break;
    case 0x2C:                        /* auto-init 8-bit A/D (RECORDING).
                                         Not ADPCM on real hardware and there
                                         is no input source here; it keeps the
                                         old silent behaviour deliberately and
                                         is the one thing that can still bump
                                         x86_sb_adpcm_silenced. */
        sb_start(0, 1, 0, 0, 1, 0);
        break;

    /* ---- flow control ------------------------------------------------ */
    case 0xD0:                        /* pause 8-bit DMA                   */
    case 0xD5:                        /* pause 16-bit DMA                  */
        sbp.paused = 1;
        break;
    case 0xD4:                        /* continue 8-bit                    */
    case 0xD6:                        /* continue 16-bit                   */
        sbp.paused = 0;
        break;
    case 0xD9:                        /* exit auto-init, 16-bit            */
    case 0xDA:                        /* exit auto-init, 8-bit             */
        /* NOT a stop: the current block still plays out and still raises its
           interrupt, and only then does the transfer end. A driver calls this
           and then waits for that last interrupt. */
        sbp.autoinit = 0;
        break;

    case 0x10:                        /* direct DAC: a single sample, no DMA */
        /* One sample written straight to the DAC, at the guest's own pace
           (a timer interrupt or a delay loop). Queued for sb_dac_render(). */
        sb_dac_put(dsp.args[0]);
        break;
    case 0x24:                        /* 8-bit DMA INPUT: nothing to record, but it ends */
        x86_sb_dma_refused++;         /* fall through */
    case 0x80:                        /* silence: N samples of it, then the interrupt */
        sb_start(0, 0, 0, 0, SB_NO_DMA, dsp_len() + 1u);
        break;
    case 0x20: dsp_push(0x7Fu); break;             /* one sample in: silence */
    default:
        x86_sb_cmds_unknown++;
        break;
    }
}

X86_SB_TEXT(dsp_write_cmd) static void dsp_write_cmd(uint8_t v)
{
    if (dsp.args_left) {
        unsigned i = (unsigned)(dsp.nargs - dsp.args_left);
        if (i < sizeof(dsp.args))
            dsp.args[i] = v;
        if (--dsp.args_left == 0)
            dsp_exec(dsp.cmd);
        return;
    }
    x86_sb_cmds++;
    dsp.cmd = v;
    dsp.nargs = dsp.args_left = dsp_cmd_args(v);
    if (!dsp.args_left) {
        dsp.args[0] = dsp.args[1] = dsp.args[2] = 0;
        dsp_exec(v);
    }
}

X86_SB_TEXT(dsp_write_reset) static void dsp_write_reset(uint8_t v)
{
    if (v & 1u) {
        dsp.reset_armed = 1;
        return;
    }
    if (!dsp.reset_armed)
        return;                       /* a lone 0 is not a reset           */
    dsp.reset_armed = 0;
    dsp.e2_add = 0xAAu;
    dsp.e2_xor = 0x96u;
    dsp.out_head = dsp.out_tail = 0;
    dsp.args_left = dsp.nargs = 0;
    dsp.speaker_on = 0;
    /* A DSP reset STOPS ANY TRANSFER and drops the interrupt line. Leaving a
       transfer running across a reset would have the previous title's buffer
       playing under the next one's -- and, worse, would keep pulling DMA from
       an address the guest has since freed. */
    sb_stop();
    sb_ring_r = sb_ring_w;            /* ...and what it had queued */
    sb_irq_line = 0;
    if (cpu_state_ptr->hard_int_pending == 0x0Du) {     /* asked for, not yet taken: gone */
        cpu_state_ptr->hard_int_pending = 0;
        pic_isr &= (uint8_t)~0x20u;
    }
    sb_irq_kind = 0;
    sbp.blk = sbp.blk_left = 0;
    dsp_push(0xAAu);                  /* THE handshake: "a card is here"   */
    x86_sb_resets++;
}

/*
 * THE CARDS A TITLE'S .cfg SAID IT HAS (`[sblaster] oplmode` / `sbtype`, read
 * by src/main.c). An absent card is OPEN BUS -- every read 0xFF, every write
 * dropped -- because that is what a game's probe expects to find in an empty
 * slot, and it then falls back to the next device it knows. The FM chip at
 * 0x388 is present exactly when x86_opl.c was given memory for it; the FM
 * aliases at the SB base need both the chip and the card.
 */
uint8_t x86_sb_enabled = 1;

static int sound_port_on(uint32_t p)
{
    if (!x86_opl_present())
        return 0;
    return p == 0x388u || p == 0x389u || x86_sb_enabled;
}

/* 0x388/0x389 is the AdLib pair; 0x2x0/0x2x1 and 0x2x8/0x2x9 are its aliases
   at the SB base, which is why POP probes 0x220, 0x221, 0x228 and 0x229. */
/* --------------------------------------------------------------------------- */

static uint32_t port_read_inner(uint32_t port);

#if X86_PROBE
/* Set by the fall-through arm of port_read_inner, cleared before each call.
   The returned VALUE cannot carry this: 0xFF is both "open bus" and a perfectly
   real answer from the DAC mask register, and conflating the two is how a
   report would claim we model a port we have never heard of. */
static unsigned port_read_unmodelled;
#endif

uint32_t x86_port_read(uint32_t port, uint32_t size)
{
    (void)size;
#if X86_PROBE
    port_read_unmodelled = 0;
#endif
    uint32_t v = port_read_inner(port);
    io_log(1, port, v);
    X86_PROBE_PORT(X86_PROBE_KIND_IN, (uint16_t)port, v,
                   port_read_unmodelled);
    return v;
}

uint8_t x86_joy;                    /* the stick, X86_PAD_JOY_ON and its bits (x86_pad.h) */
static uint8_t joy_n;               /* reads of 201h since the last write, up to 255 */
/* An axis's pulse in reads, from its two bits: 1 = up or left, 2 = down or right. */
static uint32_t joy_width(unsigned d)
{
    return (d & 3u) == 1u ? 8u : (d & 3u) == 2u ? 248u : 128u;
}

static uint32_t port_read_inner(uint32_t port)
{
    switch (port) {
    /*
     * THE GAME PORT, AND WHY IT IS THE FIRST CASE IN THIS SWITCH.
     *
     * WOLF3D issues 2.35 M `IN 0x201` -- more reads than everything
     * sound-related put together, and the single most-read port in the machine
     * after 0x3DA. Until now it was not decoded at all: every one of those
     * reads fell through this entire switch, then through `dma_decode()` and
     * `dma_page_decode()`, and came out of the open-bus arm at the bottom
     * marked "unmodelled". The VALUE was right by accident; the path was the
     * longest in the file. Decoding it here makes the hottest reads the
     * cheapest, and stops 2.35 M reads being reported as a port we have never
     * heard of, which was drowning the unmodelled-port report.
     *
     * Bit layout, and note that every bit is ACTIVE LOW:
     *
     *   7 6 5 4 3 2 1 0
     *   | | | | | | | +-- A X axis one-shot still timing
     *   | | | | | | +---- A Y axis
     *   | | | | | +------ B X axis
     *   | | | | +-------- B Y axis
     *   | | | +---------- A button 1   (0 = PRESSED)
     *   | | +------------ A button 2
     *   | +-------------- B button 1
     *   +---------------- B button 2
     *
     * Without `joystick = on` in the title's file there is NO STICK, a constant
     * 0xFF, and that is the correct answer for both ways of having none: no card
     * (the bus floats high), and a card with nothing plugged in (the four axis
     * lines are 558 one-shots whose width is the stick's resistance, infinite, so
     * a triggering write starts a pulse that never ends). DOSBox-X's `read_p201`
     * (src/hardware/joystick.cpp) starts from 0xff too and only clears the bits of
     * a stick that is enabled.
     *
     * With it, stick A is the d-pad and two buttons, and B is not there. An axis's
     * bit stays up from the write for 8, 128 or 248 READS: left or up, the middle,
     * right or down. Not for a time, which is what a real one does: a title counts
     * its own loops, and those the core spends on sound in the middle of a pulse
     * are missing from the count -- Wolfenstein's player walked up and left by
     * himself. DOSBox's `timed = false` counts reads too. It is also shorter.
     *
     * The active-low layout is why this must be 0xFF and not 0x00. A zero here
     * would read as ALL FOUR BUTTONS HELD DOWN on both sticks, permanently --
     * the "stuck button" failure. Detection code polls the axis bits with a
     * bounded counter and concludes "no joystick" when it times out, which is
     * exactly what a constant 0xFF produces.
     */
    case 0x200:
    case 0x201: {
        const unsigned j = x86_joy;
        if (!j)
            return 0xFFu;
        const uint32_t el = joy_n;
        if (el < 255u)
            joy_n = (uint8_t)(el + 1u);
        return (0xFCu ^ (j & 0x30u))
             | (el < joy_width(j >> 2) ? 1u : 0u) | (el < joy_width(j) ? 2u : 0u);
    }
    case 0x71:
        return x86_cmos_read();
    /* The counters. Not the reload value: see the PIT clock block above. */
    case 0x40:
        return pit_read_data(0);
    case 0x41:
        return pit_read_data(1);
    case 0x42:
        return pit_read_data(2);
    case 0x20:
        /* The ISR arm used to be a constant 0, which was harmless while nothing
           could be in service. IRQ 5 can be, and a handler that reads the ISR
           to confirm the interrupt is its own must see it. */
        /* The ISR the GUEST may see: a level ARMED into the one-deep slot is
           marked in service early (see the EOI arm below), but on the chip it
           is only REQUESTED until INTA -- so it reads in the IRR, not here.
           Reading it here sent DOS/16M (Doom, gwemu 2026-11-07) round an
           IF-clear "read ISR, EOI, until ISR reads 0" flush forever: the EOI
           rightly skipped the armed level and the ISR kept reading 0x01. */
        if (pic_ocw3_read == 3) {
            uint8_t v = pic_isr;
            switch (cpu_state_ptr->hard_int_pending) {
            case 0x08u: v &= (uint8_t)~0x01u; break;
            case 0x09u: v &= (uint8_t)~0x02u; break;
            case 0x0Du: v &= (uint8_t)~0x20u; break;
            default: break;
            }
            return v;
        }
        return pic_read_irr();
    case 0x21:
        return pic_imr;
    case 0xA0:
        /* The SLAVE 8259. Nothing is wired to it here, so its IRR and ISR are
           genuinely 0 -- but 0 and a floating 0xFF are opposite answers, and a
           handler that reads this to decide "was it mine" takes the wrong
           branch on 0xFF. Epic Pinball reads 0xA1 during its sound setup
           (measured, tier 2). */
        return 0u;
    case 0xA1:
        return pic_imr2;
    case 0x60:
        /* 0x64 command 0xD0 is "read output port", and its answer comes back
           HERE, not on 0x64. A guest that reads the port, flips bit 1 and
           writes it back through 0xD1 is the classic A20 sequence; answering
           it with a scancode makes the guest write a scancode into the output
           port and mask A20 by accident. */
        if (x86_io.kbd_cmd == 0xD0u) {
            x86_io.kbd_cmd = 0;
            /* Bit 1 is answered from the GATE, not from the latch, so the
               0xDD/0xDF and port 0x92 doors are visible through this one. Two
               places that can move A20 and one that reports a stale copy of it
               is how a guest concludes its write did not take. */
            return (uint32_t)((x86_io.kbd_outport & (uint32_t)~0x03u) |
                              (x86_io.a20_open ? 0x02u : 0x00u) | 0x01u);
        }
        return kbd_read_data();
    case 0x92:
        /* System Control Port A. Bit 1 IS the fast A20 gate, and it is the
           door most 386-era code uses because it costs two instructions
           instead of an 8042 handshake. */
        return (uint32_t)((x86_io.port92 & (uint32_t)~0x02u) |
                          (x86_io.a20_open ? 0x02u : 0x00u));
    case 0x64:
        /* Status: bit 0 = output buffer full, bit 2 = self-test passed. Polled
           by code that reads the port without using the interrupt. */
        if (kbd_rep_n && !kbd_obf)
            kbd_load();                  /* the rest of an answer */
        return (uint32_t)((kbd_obf || x86_io.kbd_cmd == 0xD0u ? 1u : 0u) | 4u);
    case 0x61: {
        /*
         * The two bits of 0x61 that a real machine DRIVES rather than stores.
         * Returning the stored byte made both of them constants, and each
         * constant is its own hang:
         *
         *   bit 5, PIT channel 2 OUT. This is how a program CONFIRMS there is
         *   a speaker: program ch2 with a short count, ungate it, and watch
         *   bit 5 toggle. A bit that never moves means either "no timer" or an
         *   unbounded wait, and neither is what this machine is -- the PIT ch2
         *   divisor is modelled, it drives the audio generator, and its output
         *   is the one thing we were not exposing.
         *
         *   bit 4, the DRAM refresh toggle. Used as a cheap microsecond clock
         *   by a great deal of DOS code ("read 0x61, wait for bit 4 to flip").
         *   Stuck, that loop never leaves.
         *
         * Both come from the real-time clock, as the counters do. Bit 5 needs the
         * gate and a count: an ungated channel 2 holds its output high.
         */
        uint32_t v = x86_io.port61 & (uint32_t)~0x30u;
        x86_pit_sync();
        if (pit_rt / 18u & 1u)
            v |= 0x10u;                    /* refresh toggle, every 15 us */
        if ((x86_io.port61 & 1u) && x86_io.pit2_reload) {
            /* CHANNEL 2's own output: in mode 3 a routine that waits for the bit to
               turn is watching the counter it can read on 42h; in mode 0 the bit is
               the end of the count, which a delay loop waits for. */
            if (pit_out(2))
                v |= 0x20u;
        } else {
            v |= 0x20u;                    /* gate low: OUT idles high */
        }
        return v;
    }

    /*
     * CGA status (0x3DA). A program polls this to sync to the display, and a
     * benchmark TIMES against it -- counting how much work fits between two
     * retraces and then dividing by the count.
     *
     * That is why the position has to come from the PIT counter rather than
     * from a value the frame loop pokes. The frame loop only moves cga_beam
     * while the guest is STOPPED, so from inside the guest the vertical
     * retrace bit was a constant zero: a wait for vsync-begin never fired, the
     * count came out zero, and TOPBENCH divided by it and took a #DE.
     *
     * The PIT slice IS the frame here, so how far the counter has run down is
     * how far the beam has swept. Vertical retrace covers the last sixteenth,
     * horizontal is a bit of the same counter, and neither costs a divide.
     * Bit 3 is vertical retrace; bit 0 is "display disabled", true during
     * either.
     */
    /* ---- sound: see the block above. -------------------------------- */
    case 0x388: case 0x220: case 0x228:
        if (!sound_port_on(port))
            return 0xFFu;            /* no such card: open bus */
        return opl_read_status();
    case 0x389: case 0x221: case 0x229:
        return 0xFFu;                /* FM data is WRITE-ONLY on a YM3812 */
    case SB_BASE + 5:                /* mixer data                        */
        if (!x86_sb_enabled) return 0xFFu;
        return mixer_read();
    case SB_BASE + 0xA:              /* DSP read data                     */
        if (!x86_sb_enabled) return 0xFFu;
        return dsp_read_data();
    case SB_BASE + 0xC:              /* write-buffer status: b7=0 = ready */
        if (!x86_sb_enabled) return 0xFFu;
        /*
         * BUSY SOME OF THE TIME, NOT NEVER. A real DSP's write buffer reads
         * busy (bit 7 set) for a while after each byte it takes, so polling
         * this port sees bit 7 come and go. It used to read ready for ever,
         * and that froze Prince of Persia: to cut off a playing sound before
         * starting the next (a jump while running), its driver loops until it
         * sees the port go BUSY, then waits for ready and sends 0xD0 -- and
         * the only other way out of that loop is the end-of-sound interrupt.
         * Measured at tier 2: the guest spent 5-7 s at a time in that loop
         * (CS:0151-015C, polling 0x22C with interrupts on between reads), and
         * the whole game stood still for the rest of each sound. `sbtype =
         * none` made it go away on the device, which is what pointed here.
         *
         * Eight reads busy, eight ready, in turn: a driver waiting for ready
         * waits at most eight reads, one waiting for busy at most eight.
         *
         * THE COUNT RESTARTS ON EVERY WRITE, so the first seven reads after a
         * byte say ready. A driver that writes, polls ready, writes again --
         * every direct-DAC sample, two bytes each -- now passes on its first
         * read; with a free-running count half of those polls landed in the
         * busy half and spun up to eight more reads. Another World does that
         * 10,000 times a second. A driver that polls WITHOUT writing (Prince's
         * wait for busy) still sees busy within eight reads.
         */
        return (++sb_wstat_reads & 8u) ? 0xFFu : 0x7Fu;
    case SB_BASE + 0xE:
        if (!x86_sb_enabled) return 0xFFu;
        /*
         * Read-buffer status AND THE 8-BIT DMA INTERRUPT ACKNOWLEDGE. The two
         * live on the same port on the real part, and the acknowledge is the
         * half a detection-only model leaves out: without it the DSP's line
         * stays up, the 8259 never re-arms, and the guest gets exactly one
         * interrupt and then plays the same block for ever.
         */
        if (sb_irq_kind & 0x01u) {
            sb_irq_kind &= (uint8_t)~0x01u;
            if (!sb_irq_kind)
                sb_irq_line = 0;
            sb_acked = 1;
            x86_sb_irqs_acked++;
        }
        return (dsp.out_head != dsp.out_tail) ? 0xFFu : 0x7Fu;
    case SB_BASE + 0xF:              /* 16-bit DMA interrupt acknowledge  */
        if (!x86_sb_enabled) return 0xFFu;
        if (sb_irq_kind & 0x02u) {
            sb_irq_kind &= (uint8_t)~0x02u;
            if (!sb_irq_kind)
                sb_irq_line = 0;
            sb_acked = 1;
            x86_sb_irqs_acked++;
        }
        return 0xFFu;

    case 0x3BA:
        if (!vga_mono_decoded()) return 0xFFu;
        /* fall through */
    case 0x3DA: {
        unsigned v = 0;
        vga_regs.attr_flipflop = 0;      /* the documented re-sync */
        /*
         * THE BEAM RUNS ON GUEST TIME, AT 70 Hz. It used to be the position
         * inside the current PIT run, on the reasoning that the run IS the
         * frame -- true at the boot divisor, false the moment a guest speeds
         * the timer up and the frame is cut into sub-slices. Ironman
         * reprograms IRQ 0 every tick and its handler waits for vertical
         * retrace before reloading the PIT (a raster-synced timer): with the
         * retrace at the end of EVERY ~0.6 ms run, the handler spun on 0x3DA
         * for ~94% of each run (2,604 reads in one io-log run) and the race
         * crawled at any CPU speed. A VGA scans every 200/400-line mode at
         * 70 Hz; the PIT clock (x86_pit_ticks, synced mid-run) is guest time,
         * so the retrace now comes when a real card's would.
         */
        if (cpu_state_ptr->pit_reload) {
            if (x86_retrace_skip)
                retrace_skip_run();
            uint32_t t = x86_pit_ticks();       /* also syncs pit_rt */
            const uint32_t left = VGA_FRAME_TICKS - pit_rt % VGA_FRAME_TICKS;
            if (left <= VGA_VBLANK_TICKS) {
                const uint32_t in = VGA_VBLANK_TICKS - left, frame = pit_rt / VGA_FRAME_TICKS;
                vga_retrace_seen = t;
                if (frame != vga_vr_frame) {
                    vga_vr_frame = frame;
                    vga_vr_from = in;
                }
                if (in - vga_vr_from >= VGA_VRETRACE_TICKS)
                    return 0x01u;               /* blank, the retrace over */
                x86_vga_drawing = 1;            /* its wait is over: x86_vga_ega_unfinished() */
                return 0x08u | 0x01u;           /* vertical retrace */
            }
            if (left <= VGA_VBLANK_TICKS + VGA_FRONT_TICKS)
                return 0x01u;                   /* blank, the retrace to come */
            if (t % VGA_LINE_TICKS >= VGA_LINE_TICKS - VGA_HBLANK_TICKS)
                v |= 0x01u;                     /* horizontal retrace */
            return v;
        }
        /* No slice running (the bare-metal harness drives the beam directly). */
        if (x86_io.cga_beam >= 0xD000u)
            v |= 0x08u | 0x01u;
        else if (++x86_io.cga_status_reads & 8u)
            v |= 0x01u;
        return v;
    }
    case 0x3B4:
        if (!vga_mono_decoded()) return 0xFFu;
        /* fall through */
    case 0x3D4:
        return vga_regs.crtc_idx;
    case 0x3B5:
        if (!vga_mono_decoded()) return 0xFFu;
        /* fall through */
    case 0x3D5:
        return vga_regs.crtc_idx > VGA_CRTC_LAST ? 0u : vga_regs.crtc[vga_regs.crtc_idx];
    case 0x3C4:
        return vga_regs.seq_idx;
    case 0x3C5:
        return vga_regs.seq_idx > VGA_SEQ_LAST ? 0u : vga_regs.seq[vga_regs.seq_idx];
    case 0x3CE:
        return vga_regs.gc_idx;
    case 0x3CF:
        return vga_regs.gc_idx > VGA_GC_LAST ? 0u : vga_regs.gc[vga_regs.gc_idx];
    case 0x3C0:             /* bit 5 is whether the screen is on, also after a mode set: The
                               Incredible Machine reads it, turns it off and puts it back */
        return (vga_regs.attr_idx & 0x1Fu) | (x86_vga_off & 2u ? 0u : 0x20u);
    case 0x3C1:
        return (vga_regs.attr_idx & 0x1Fu) > VGA_ATTR_LAST
             ? 0u : vga_regs.attr[vga_regs.attr_idx & 0x1Fu];
    case 0x3CC:
        return vga_regs.misc;
    case 0x3CA:                          /* feature control */
        return 0;
    case 0x3C2:
        /* Input status 0. Bit 4 is the DAC comparator ("switch sense"), which
           a detection routine reads; 0 is the safe answer. */
        return 0x00u;
    case 0x3D8:
        return x86_io.cga_mode;
    case 0x3D9:
        return x86_io.cga_color_select;

    /* VGA DAC. 0x3C9 is read back by fade loops, which read-modify-write the
       palette, so this has to return what the guest last wrote and not a
       constant. */
    case 0x3C6:
        return x86_vga_dac_get_mask();
    case 0x3C7: case 0x3C8:
        return x86_vga_dac_state(port & 0xFu);
    case 0x3C9:
        return x86_vga_dac_read();
    }
    /* The 8237 pair and the page latches. Decoded HERE rather than as switch
       cases so the hot ports above -- 0x3DA, 0x60, 0x40, one of which a title
       reads millions of times -- never pay for the range tests. */
    {
        unsigned chip, reg, ch;
        if (dma_decode(port, &chip, &reg))
            return dma_read_reg(chip, reg);
        if (dma_page_decode(port, &ch))
            return dma_ch[ch].page;
    }
    /* An unassigned port floats high, which is what a real bus does and what
       DOS code probing for hardware expects to see. */
#if X86_PROBE
    port_read_unmodelled = 1;
#endif
    return 0xFFFFFFFFu;
}

/*
 * A WORD `OUT dx, ax` TO AN INDEX/DATA PAIR IS TWO WRITES, AND DROPPING AH IS
 * THE SINGLE MOST EXPENSIVE BUG THIS FILE CAN HAVE.
 *
 * Real software almost never writes these registers as two byte OUTs. It writes
 * `mov ax,0x0604 / out dx,ax` -- index in AL, data in AH, one instruction. The
 * reference port shipped a byte-only path and measured the cost when it finally
 * built a test that drove the adapter the way software does: dropping AH failed
 * 56,767 of 64,000 pixels. Wolfenstein 3-D unchains with exactly this form.
 *
 * Only the four index/data pairs are split. The DAC stream at 0x3C9 must NOT
 * be, and neither must 0x3C0, which is one port sequenced by a flip-flop rather
 * than two ports.
 */
static int vga_index_port(uint32_t port)
{
    return port == 0x3C4u || port == 0x3CEu || port == 0x3D4u || port == 0x3B4u;
}

void x86_port_write(uint32_t port, uint32_t value, uint32_t size)
{
    if (size >= 2u && vga_index_port(port)) {
        x86_port_write(port, value & 0xFFu, 1);
        x86_port_write(port + 1u, (value >> 8) & 0xFFu, 1);
        return;
    }
    (void)size;
    io_log(2, port, value);
#if X86_PROBE
    unsigned unmodelled = 0;
#endif
    switch (port) {
    case 0x200:
    case 0x201:
        /* The trigger write: it fires the four axis one-shots (the read side). */
        joy_n = 0;
        break;
    case 0x40:
        pit_write_ch0((uint8_t)value);
        break;
    case 0x42:
        pit_write_ch2((uint8_t)value);
        spk_event();
        break;
    case 0x70:
        x86_cmos_index = (uint8_t)value;
        break;
    case 0x71:
        if ((x86_cmos_index & 0x7Fu) == 0x0Au)
            x86_rtc_a = value & 0x7Fu;
        else if ((x86_cmos_index & 0x7Fu) == 0x0Bu)
            x86_rtc_b = (uint8_t)value;
        rtc_plan();
        break;
    case 0x43:
        pit_write_control((uint8_t)value);
        spk_event();
        break;
    case 0x61:
        x86_io.port61 = (uint8_t)value;
        pit_ch2_gate(value & 1u);    /* bit 0 IS channel 2's gate */
        spk_event();
        spk_lv_put((uint8_t)value);
        break;
    case 0x20:
        if (value & 0x10u) {            /* ICW1: initialisation begins */
            pic_icw1[0] = (uint8_t)value;
            pic_icw[0] = (uint8_t)(1u + !(value & 2u) + (value & 1u));
            break;
        }
        /* OCW3: bit 3 set with bit 4 clear selects which register the NEXT read
           of this port returns, and reading the IRR is how the Zen Timer
           detects overflow.
           OCW2: an EOI, which NOW HAS SOMETHING TO MODEL -- IRQ 5 keeps an
           in-service bit, and without clearing it here the guest's handler
           returns and no second Sound Blaster interrupt is ever delivered. The
           whole EOI group (0x20 non-specific, 0x60|n specific, 0xA0 rotate) is
           accepted; only level 5 is tracked. */
        if ((value & 0x18u) == 0x08u) {
            pic_ocw3_read = (uint8_t)(value & 3u);
        } else if (value & 0x20u) {
            if ((value & 0xF8u) == 0x60u)
                pic_isr &= (uint8_t)~(1u << (value & 7u));   /* specific */
            else {
                /* Highest priority only -- among the levels the CPU has
                   actually TAKEN. A level is marked in service when it is
                   ARMED into the one-deep slot, i.e. before the CPU accepts
                   it; on the chip the bit is set at INTA. So a tick armed
                   while a keyboard or SB handler runs with IF clear was
                   "in service" before that handler's EOI, which then
                   cleared the TIMER's bit and left its own set for good:
                   no IRQ 5 ever again (Prince of Persia's footsteps gone
                   after a collision; any later sound only once) and IRQ 1
                   held for the 400-try fallback (Epic Pinball's flipper
                   break 2.5 s late). Measured under gwemu, 2026-11-06:
                   KBD armed isr=02, TMR armed isr=03, guest OUT 20h. */
                x86_pic_eoi_nonspecific();
            }
            EVR('E', value, pic_isr | (cpu_state_ptr->hard_int_pending << 8));
            x86_sb_eois++;
        }
        break;
    case 0xA0:                       /* the slave 8259: EOI accepted, inert */
        if (value & 0x10u) {
            pic_icw1[1] = (uint8_t)value;
            pic_icw[1] = (uint8_t)(1u + !(value & 2u) + (value & 1u));
        }
        break;
    case 0xA1:
        if (pic_icw[1]) {
            pic_icw_write(1, value);
            break;
        }
        pic_imr2 = (uint8_t)value;   /* stored and read back, not enforced  */
        break;
    case 0x21:                       /* IMR: stored and read back, not enforced */
        if (pic_icw[0]) {
            pic_icw_write(0, value);
            break;
        }
        pic_imr = (uint8_t)value;
        /* WHAT THE GUEST EVER UNMASKED. x86_pic_imr_now is the live value;
           x86_pic_imr_ever is every value ANDed together, so a zero bit there
           means that line was unmasked at least once in the session. "IRQ 5
           was never delivered" has two causes -- the guest never unmasked it,
           or it unmasked it and we were too slow -- and only this separates
           them. Two stores on a port written a handful of times. */
        x86_pic_imr_now = (uint32_t)(uint8_t)value;
        x86_pic_imr_ever &= (uint32_t)(uint8_t)value;
        x86_pic_imr_writes++;
        break;

    /* The keyboard's controller. */
    case 0x64:
        kbd_write_cmd((uint8_t)value);
        break;
    case 0x60:
        kbd_write_data((uint8_t)value);
        break;

    case 0x92:
        /* The fast A20 gate. Bit 0 is FAST RESET and is deliberately NOT
           modelled as a reset -- a guest that pulses it expects to reboot, and
           silently rebooting the emulator is a far worse answer than ignoring
           it. It is stored so a read-back sees what was written. */
        x86_io.port92 = (uint8_t)value;
        x86_a20_set((value & 0x02u) != 0u);
        break;

    /* ---- sound: see the block above. -------------------------------- */
    case 0x388: case 0x389:
    case 0x220: case 0x221: case 0x228: case 0x229:
        if (sound_port_on(port))
            opl_write(port, (uint8_t)value);
        break;
    case SB_BASE + 4:                /* mixer index                       */
        if (x86_sb_enabled) mixer_idx = (uint8_t)value;
        break;
    case SB_BASE + 5:                /* mixer data                        */
        if (x86_sb_enabled) mixer_write((uint8_t)value);
        break;
    case SB_BASE + 6:                /* DSP reset: 1 then 0 -> 0xAA       */
        if (x86_sb_enabled) dsp_write_reset((uint8_t)value);
        break;
    case SB_BASE + 0xC:              /* DSP command / data                */
        if (x86_sb_enabled) dsp_write_cmd((uint8_t)value);
        sb_wstat_reads = 0;          /* the next 7 status reads say ready */
        break;

    case 0x3B4:
        if (!vga_mono_decoded()) break;
        /* fall through */
    case 0x3D4:
        vga_regs.crtc_idx = (uint8_t)value;
        break;
    case 0x3B5:
        if (!vga_mono_decoded()) break;
        /* fall through */
    case 0x3D5: {
        unsigned idx = vga_regs.crtc_idx;
        if (idx > VGA_CRTC_LAST)
            break;
        /* Bit 7 of 11h locks 0-7, but for the line compare bit in 7. */
        if (idx <= 7u && (vga_regs.crtc[0x11] & 0x80u)) {
            if (idx != 7u)
                break;
            value = (vga_regs.crtc[7] & ~0x10u) | (value & 0x10u);
        }
        vga_regs.crtc[idx] = (uint8_t)value;
        if (idx == 0x0Du) {
            const uint16_t st = (uint16_t)(vga_regs.crtc[0x0C] << 8 | value);
            x86_vga_drawing = 1;                    /* x86_vga_ega_unfinished() */
            if (st != ega_now) {
                ega_before = ega_now;
                ega_now = st;
                ega_same = 0;
            }
        }
        /* The display start pair is the only CRTC write with a side effect: it
           feeds the Mode Y page-stride learning and it is the present edge. */
        /* The HIGH byte alone is half a display start: presenting on it
           painted a frame at the wrong address, which the panel shows as a
           band of shifted rows (Epic Pinball's table scroll). It is held
           until the low byte, or the next frame, completes it. */
        if (idx == 0x0Cu)
            x86_vga_planar_start_hi();
        else if (idx == 0x0Du)
            x86_vga_planar_start_write();
        break;
    }
    case 0x3C4:
        vga_regs.seq_idx = (uint8_t)value;
        break;
    case 0x3C5: {
        unsigned idx = vga_regs.seq_idx;
        if (idx > VGA_SEQ_LAST)
            break;
        vga_regs.seq[idx] = (uint8_t)value;
        if (idx == 1u)
            x86_vga_screen_off(1u, value & 0x20u);
        /* Index 2 is the Map Mask and index 4 bit 3 is Chain-4. The adapter
           keeps no second copy of either -- it is fed from here. */
        if (idx == 2u || (idx == 4u && vga_in_mode13()))
            x86_vga_planar_seq_write(idx, (uint8_t)value);
        break;
    }
    case 0x3CE:
        vga_regs.gc_idx = (uint8_t)value;
        break;
    case 0x3CF: {
        unsigned idx = vga_regs.gc_idx;
        if (idx > VGA_GC_LAST)
            break;
        vga_regs.gc[idx] = (uint8_t)value;
        x86_vga_planar_gc_write(idx, (uint8_t)value);
        break;
    }
    case 0x3C0:
        if (!vga_regs.attr_flipflop) {
            vga_regs.attr_idx = (uint8_t)value;
            x86_vga_screen_off(2u, !(value & 0x20u));
        } else if ((vga_regs.attr_idx & 0x1Fu) <= VGA_ATTR_LAST)
            vga_regs.attr[vga_regs.attr_idx & 0x1Fu] = (uint8_t)value;
        if (vga_regs.attr_flipflop && (vga_regs.attr_idx & 31u) == 0x14u)
            cs_split_note((uint8_t)value);
        vga_regs.attr_flipflop ^= 1u;
        break;
    case 0x3C2:
        vga_misc_write((uint8_t)value);
        break;
    case 0x3D8:
        x86_io.cga_mode = (uint8_t)value;
        cga_by_hand((uint8_t)value);
        x86_video_log_event(2, 0, value);
        x86_video_refresh_palette();
        break;
    case 0x3D9:
        x86_io.cga_color_select = (uint8_t)value;
        x86_video_refresh_palette();
        break;

    /*
     * VGA DAC. A hook on the OUT path and not an io_ports[] latch: 0x3C9 is a
     * STREAM. The guest writes the index once to 0x3C8 and then 768
     * consecutive bytes here, three per entry, against a counter that
     * auto-increments. Modelled as a latch, 767 of those 768 are lost and the
     * whole screen comes out one colour.
     */
    case 0x3C6:
        x86_vga_dac_set_mask((uint8_t)value);
        break;
    case 0x3C7:
        x86_vga_dac_set_read_index((uint8_t)value);
        break;
    case 0x3C8:
        x86_vga_dac_set_write_index((uint8_t)value);
        break;
    case 0x3C9:
        x86_vga_dac_write((uint8_t)value);
        break;
    default: {
        /* The 8237 pair and the page latches, decoded here for the same reason
           as on the read side: the hot ports above must not pay for it. */
        unsigned chip, reg, ch;
        if (dma_decode(port, &chip, &reg)) {
            dma_write_reg(chip, reg, (uint8_t)value);
            break;
        }
        if (dma_page_decode(port, &ch)) {
            dma_ch[ch].page = (uint8_t)value;
            x86_dma_writes++;
            break;
        }
        /* A write to a port nothing models is DROPPED. That is usually right,
           but it is not nothing: a guest programming a sound card or a mouse
           gets silence and no error, and the report has to be able to name it.*/
#if X86_PROBE
        unmodelled = 1;
#endif
        break;
    }
    }
    X86_PROBE_PORT(X86_PROBE_KIND_OUT, (uint16_t)port, value, unmodelled);
}

/* The core build registers for real (src/main.c); the bare-metal harness has
   no savestates and links this. */
__attribute__((weak, section(".text.__uc.x86_ss_keep_weak")))
void x86_ss_keep(void *p, uint32_t bytes) { (void)p; (void)bytes; }

/* SAVESTATES: the audio rings are AHB heap of THIS session (src/main.c). A
   NULL kept here is simply re-allocated on first use. */
X86_UC_TEXT(x86_io_ss_keep) void x86_io_ss_keep(void)
{
    x86_ss_keep(&spk_lv_buf, sizeof spk_lv_buf);
    x86_ss_keep(&sb_dac_buf, sizeof sb_dac_buf);
    x86_ss_keep(&sb_ring, sizeof sb_ring);
}

/* SAVESTATES, after a load: the image may have a transfer running that this
   session never started, so the render ring it feeds from was never
   allocated here -- a resumed auto-init transfer then played to a NULL ring,
   silently, for good (Epic Pinball, resumed from the launcher). Allocate it
   now and start it empty. */
X86_UC_TEXT(x86_io_ss_loaded) void x86_io_ss_loaded(void)
{
    if (!sb_ring && x86_io_alloc)
        sb_ring = (int16_t *)x86_io_alloc(SB_RING * sizeof(int16_t));
    sb_ring_r = sb_ring_w;
    x86_vga_ega_ss_loaded();        /* the virtual card's table: x86_video_planar.c */
}
